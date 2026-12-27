/* Functions of the CQL front end (cql.c), callable from SQL as well:
 *
 *   cql_token(types, v, ...)          Cassandra's Murmur3Partitioner token of a partition key whose
 *                                     columns have the CQL types listed in types ('int,text')
 *   cql_timeuuid()                    a new version 1 (time-based) UUID, increasing within the database
 *   cql_uuid_timestamp(u)             a version 1 UUID's time
 *   cql_uuid_order(u)                 text that sorts version 1 UUIDs as Cassandra's timeuuid does
 *   cql_min_timeuuid(t), cql_max_timeuuid(t)   the first and last timeuuid of t's millisecond
 *   cql_add(c, items, mode)           a list with items appended ('a') or prepended ('p'), or a
 *                                     set (a multiset kept sorted) with them added ('s')
 *   cql_remove(c, items)              c without the elements equal to one of items
 *   cql_list_set(l, i, v)             l with element i (from 0) replaced, or taken out for NULL
 *   cql_list_delete(l, i)             l without element i
 *   cql_map(m, numeric)               a map (a JSON object) with its keys sorted, the last of equal
 *                                     keys kept; numeric: the keys are numbers
 *   cql_map_put(m, k, v, numeric)     m with key k set to v, or taken out for NULL
 *   cql_map_merge(m, other, numeric)  m with other's entries set
 *   cql_map_remove(m, keys, numeric)  m without keys (a collection, or a JSON array)
 *   cql_to_json(v, type)              v as Cassandra's toJson() writes a value of the CQL type
 *   cql_json_members(name, v, type, ...)   "name": toJson(v), ...: a row of SELECT JSON, without
 *                                     its braces
 *   cql_from_json(typed, json, type)  fromJson(): the JSON text read as a value of the CQL type,
 *                                     of typed's SQL type (a typed NULL)
 *   cql_json_field(typed, json, column, type, key)   INSERT JSON: the object's member for the
 *                                     column (NULL when there is none), read as fromJson reads;
 *                                     key 1 or 2 for a partition or clustering column, which
 *                                     cannot be null
 *   cql_json_has(json, column)        whether the object has a member for the column
 *   cql_json_columns(json, names)     TRUE, or an error naming a member that is no column of the
 *                                     newline-separated names
 *
 * Write times and TTLs (write_times.c keeps the columns): a table that
 * keeps write times has the system columns ".cql", each written cell's
 * write time, and ".ttl", the expiry of each cell written with a TTL,
 * NULL when none has one. Cells are known by a 32-bit id, a hash of the
 * column's name (cql_id), 0 for the row marker an INSERT writes; entries
 * are the id then a big-endian time: 8 bytes of microseconds in ".cql",
 * 4 bytes of seconds since 1970 in ".ttl". A deletion is a write whose
 * expiry has passed. Ids are lists of decimal numbers: '0,1234,987'.
 *
 *   cql_stamp(ids, time)              ids written at time (microseconds)
 *   cql_expire(ids, ttl)              ids expiring in ttl seconds; NULL for 0
 *   cql_dead(ids)                     ids expired already
 *   cql_write_time()                  the write's time: the client's, else the clock's
 *   cql_merge(old, new)               each id's later write; new's on a tie
 *   cql_merge_ttl(old_ttl, old, new_ttl, new [, added])   the expiries of the writes cql_merge
 *                                     keeps; a collection added to (ids added) lives as long as
 *                                     the longer of its old and new expiries
 *   cql_newer(old, new, id)           whether new's write of id is kept
 *   cql_live(ttl, id)                 whether id's cell has not expired
 *   cql_cell(ttl, id, value [, times])   value while id's cell has not expired, then NULL;
 *                                     with times, a collection without its expired elements
 *   cql_alive(ttl, times, id, value, ...)   whether the row is there: its marker live, or a
 *                                     value not NULL whose cell is live
 *   cql_writetime(times, ttl, id, value)   the cell's write time; NULL when it is NULL
 *   cql_ttl(ttl, id, value)           the seconds the cell has left; NULL for none
 *   cql_before(times, time)           whether no cell was written after time
 *   cql_expired(ttl [, times])        whether a cell (or, with times, an element) has expired
 *   cql_prune(times, ttl)             times without the expired cells; cql_prune_ttl(ttl [, times])
 *   cql_element_value(times, ttl, stamps, expiries, id, form, value, code, index, operand, ...)
 *                                     a non-frozen collection after its element writes, each
 *                                     element a cell of its own: the elements' functions below
 *   cql_element_cells(cells, times, ttl, stamps, ...)   cells with those elements' cells
 *   cql_writetimes(times, ttl, id, value), cql_ttls(...)   its live elements' write times and the
 *                                     seconds their TTLs have left, as lists
 *   cql_maxwritetime(...), cql_minwritetime(...)   the latest and the earliest of them
 *   cql_json_ids(json, names, ids)    '0' and the ids of the names (a line each) the JSON object
 *                                     has members for: what INSERT JSON ... DEFAULT UNSET writes
 *
 * Indexes of a collection's elements (cql.c's CREATE INDEX on keys(m),
 * values(c) and entries(m)): a JSON array of strings, one for each element,
 * which an index of CAST(... AS JSONB) keeps and ? finds (jsonb_index.c).
 * mode 1 a value, 2 a key, 3 an entry, 4 added when the values are JSON
 * already (tuples and user types):
 *
 *   cql_terms(c, mode)                a list's or set's elements, or a map's values, keys or entries,
 *                                     each as one string: an element as a map keeps its value, a
 *                                     key as the map keeps it, an entry as [key, value]
 *   cql_term(v, mode [, value])       the string the element v (the key v, with value: the entry)
 *                                     is among them
 *
 * Durations and vectors:
 *
 *   cql_duration(text)                a duration's canonical text, as Cassandra writes it
 *                                     (1y2mo3d4h5m6s7ms8us9ns), from any form CQL reads
 *   cql_duration_add(datetime, d, sign)   a timestamp or date moved by the duration (sign -1: back)
 *   cql_vector(v, dimension, float)   v (an array or [1, 2, 3]) checked to have the dimension, its
 *                                     elements floats when float is TRUE
 *
 * As in CQL, an empty collection is NULL. Members name columns as INSERT
 * JSON reads them: "\"Name\"" exactly, other names in lower case. */
#define _POSIX_C_SOURCE 200809L
#include "internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include <dsa/algorithms/hash.h>

enum {
    CQLF_TOKEN, CQLF_TIMEUUID, CQLF_UUID_TIMESTAMP, CQLF_UUID_ORDER, CQLF_MIN_TIMEUUID, CQLF_MAX_TIMEUUID,
    CQLF_ADD, CQLF_REMOVE, CQLF_LIST_SET, CQLF_LIST_DELETE, CQLF_MAP, CQLF_MAP_PUT, CQLF_MAP_MERGE,
    CQLF_MAP_REMOVE, CQLF_TO_JSON, CQLF_JSON_MEMBERS, CQLF_FROM_JSON, CQLF_JSON_FIELD, CQLF_JSON_HAS,
    CQLF_JSON_COLUMNS, CQLF_STAMP, CQLF_EXPIRE, CQLF_DEAD, CQLF_WRITE_TIME, CQLF_MERGE, CQLF_MERGE_TTL,
    CQLF_NEWER, CQLF_LIVE, CQLF_ALIVE, CQLF_WRITETIME, CQLF_TTL, CQLF_BEFORE, CQLF_EXPIRED, CQLF_PRUNE,
    CQLF_PRUNE_TTL, CQLF_JSON_IDS, CQLF_CELL, CQLF_COMPOSE, CQLF_CANONICAL, CQLF_PART, CQLF_PART_SET, CQLF_UDT,
    CQLF_TYPED, CQLF_ELEMENT_VALUE, CQLF_ELEMENT_CELLS, CQLF_WRITETIMES, CQLF_TTLS, CQLF_MAXWRITETIME,
    CQLF_MINWRITETIME, CQLF_TERMS, CQLF_TERM, CQLF_DURATION, CQLF_DURATION_ADD, CQLF_VECTOR,
    CQLF_COLLECTION_COUNT, CQLF_COLLECTION_AGG, CQLF_MAP_PART, CQLF_AS_BLOB, CQLF_FROM_BLOB, CQLF_MASK_PART,
    CQLF_MASK_HASH, CQLF_EMPTY_NULL
};

static const struct {
    const char *name;
    int code;
    size_t min, max;
} functions[] = {
    { "cql_token", CQLF_TOKEN, 2, 33 }, { "cql_timeuuid", CQLF_TIMEUUID, 0, 0 },
    { "cql_uuid_timestamp", CQLF_UUID_TIMESTAMP, 1, 1 }, { "cql_uuid_order", CQLF_UUID_ORDER, 1, 1 },
    { "cql_min_timeuuid", CQLF_MIN_TIMEUUID, 1, 1 }, { "cql_max_timeuuid", CQLF_MAX_TIMEUUID, 1, 1 },
    { "cql_add", CQLF_ADD, 3, 3 }, { "cql_remove", CQLF_REMOVE, 2, 2 }, { "cql_list_set", CQLF_LIST_SET, 3, 3 },
    { "cql_list_delete", CQLF_LIST_DELETE, 2, 2 }, { "cql_map", CQLF_MAP, 2, 2 },
    { "cql_map_put", CQLF_MAP_PUT, 4, 4 }, { "cql_map_merge", CQLF_MAP_MERGE, 3, 3 },
    { "cql_map_remove", CQLF_MAP_REMOVE, 3, 3 }, { "cql_to_json", CQLF_TO_JSON, 2, 2 },
    { "cql_json_members", CQLF_JSON_MEMBERS, 3, 63 }, { "cql_from_json", CQLF_FROM_JSON, 3, 3 },
    { "cql_json_field", CQLF_JSON_FIELD, 5, 5 }, { "cql_json_has", CQLF_JSON_HAS, 2, 2 },
    { "cql_json_columns", CQLF_JSON_COLUMNS, 2, 2 }, { "cql_stamp", CQLF_STAMP, 2, 2 },
    { "cql_expire", CQLF_EXPIRE, 2, 2 }, { "cql_dead", CQLF_DEAD, 1, 1 }, { "cql_write_time", CQLF_WRITE_TIME, 0, 0 },
    { "cql_merge", CQLF_MERGE, 2, 2 }, { "cql_merge_ttl", CQLF_MERGE_TTL, 4, 5 }, { "cql_newer", CQLF_NEWER, 3, 3 },
    { "cql_live", CQLF_LIVE, 2, 2 }, { "cql_alive", CQLF_ALIVE, 2, 2 + 2 * DB_MAX_COLUMNS },
    { "cql_writetime", CQLF_WRITETIME, 4, 4 }, { "cql_ttl", CQLF_TTL, 3, 3 }, { "cql_before", CQLF_BEFORE, 2, 2 },
    { "cql_expired", CQLF_EXPIRED, 1, 2 }, { "cql_prune", CQLF_PRUNE, 2, 2 }, { "cql_prune_ttl", CQLF_PRUNE_TTL, 1, 2 },
    { "cql_json_ids", CQLF_JSON_IDS, 3, 3 }, { "cql_cell", CQLF_CELL, 3, 4 },
    { "cql_compose", CQLF_COMPOSE, 1, DB_CQL_PARTS }, { "cql_canonical", CQLF_CANONICAL, 2, 2 },
    { "cql_part", CQLF_PART, 4, 4 }, { "cql_part_set", CQLF_PART_SET, 4, 4 }, { "cql_udt", CQLF_UDT, 2, 2 },
    { "cql_typed", CQLF_TYPED, 2, 2 },
    { "cql_element_value", CQLF_ELEMENT_VALUE, 7, 7 + 3 * DB_MAX_COLUMNS },
    { "cql_element_cells", CQLF_ELEMENT_CELLS, 8, 8 + 3 * DB_MAX_COLUMNS },
    { "cql_writetimes", CQLF_WRITETIMES, 4, 4 }, { "cql_ttls", CQLF_TTLS, 4, 4 },
    { "cql_maxwritetime", CQLF_MAXWRITETIME, 4, 4 }, { "cql_minwritetime", CQLF_MINWRITETIME, 4, 4 },
    { "cql_terms", CQLF_TERMS, 2, 2 }, { "cql_term", CQLF_TERM, 2, 3 }, { "cql_duration", CQLF_DURATION, 1, 1 },
    { "cql_duration_add", CQLF_DURATION_ADD, 3, 3 }, { "cql_vector", CQLF_VECTOR, 3, 3 },
    { "cql_collection_count", CQLF_COLLECTION_COUNT, 1, 1 }, { "cql_collection_agg", CQLF_COLLECTION_AGG, 3, 3 },
    { "cql_map_part", CQLF_MAP_PART, 4, 4 }, { "cql_as_blob", CQLF_AS_BLOB, 2, 2 },
    { "cql_from_blob", CQLF_FROM_BLOB, 3, 3 }, { "cql_mask_part", CQLF_MASK_PART, 5, 5 },
    { "cql_mask_hash", CQLF_MASK_HASH, 2, 2 }, { "cql_empty_null", CQLF_EMPTY_NULL, 1, 1 }
};

/* The function's code for count arguments; -2 for a CQL function name
 * with another count, -1 for another name. */
int db_cql_function(const char *name, size_t count)
{
    size_t i;
    for (i = 0; i < sizeof(functions) / sizeof(functions[0]); i++)
        if (!strcmp(functions[i].name, name))
            return count >= functions[i].min && count <= functions[i].max ? functions[i].code : -2;
    return -1;
}

/* Whether the function may give another value for the same arguments. */
int db_cql_volatile(int code)
{
    return code == CQLF_TIMEUUID || code == CQLF_EXPIRE || code == CQLF_DEAD || code == CQLF_WRITE_TIME ||
           code == CQLF_LIVE || code == CQLF_CELL || code == CQLF_ALIVE || code == CQLF_WRITETIME || code == CQLF_TTL ||
           code == CQLF_EXPIRED || code == CQLF_PRUNE || code == CQLF_PRUNE_TTL || code == CQLF_ELEMENT_VALUE ||
           code == CQLF_ELEMENT_CELLS || code == CQLF_WRITETIMES || code == CQLF_TTLS || code == CQLF_MAXWRITETIME ||
           code == CQLF_MINWRITETIME;
}

db_status_t db_cql_function_type(db_t *db, int code, const db_value_t *args, size_t count, size_t offset, int *out)
{
    int type;
    switch (code) {
    case CQLF_TOKEN: *out = DB_BIGINT; return DB_OK;
    case CQLF_UUID_TIMESTAMP: *out = DB_TIMESTAMP_TZ; return DB_OK;
    case CQLF_ADD: case CQLF_REMOVE: case CQLF_LIST_SET: case CQLF_LIST_DELETE:
        type = (int)args[0].u.basic.integer;
        if (!db_is_collection(type) && count > 1 && code != CQLF_LIST_SET && code != CQLF_LIST_DELETE)
            type = (int)args[1].u.basic.integer;
        if (!db_is_collection(type))
            return db_fail(db, DB_TYPE, offset, "a CQL collection function needs a typed list or set");
        *out = type;
        return DB_OK;
    case CQLF_CANONICAL: case CQLF_PART:
        /* The value's, or the typed NULL's, type. */
        *out = (int)args[0].u.basic.integer;
        if (*out == DB_NULL) *out = DB_TEXT;
        return DB_OK;
    case CQLF_UDT: case CQLF_TYPED:
        *out = DB_BOOLEAN;
        return DB_OK;
    case CQLF_FROM_JSON: case CQLF_JSON_FIELD:
        /* The typed NULL's type. */
        type = (int)args[0].u.basic.integer;
        if (type == DB_NULL) return db_fail(db, DB_TYPE, offset, "fromJson needs the type it reads");
        *out = type;
        return DB_OK;
    case CQLF_JSON_HAS: case CQLF_JSON_COLUMNS: case CQLF_NEWER: case CQLF_LIVE: case CQLF_ALIVE:
    case CQLF_BEFORE: case CQLF_EXPIRED:
        *out = DB_BOOLEAN;
        return DB_OK;
    case CQLF_STAMP: case CQLF_EXPIRE: case CQLF_DEAD: case CQLF_MERGE: case CQLF_MERGE_TTL: case CQLF_PRUNE:
    case CQLF_PRUNE_TTL: case CQLF_ELEMENT_CELLS:
        *out = DB_BINARY;
        return DB_OK;
    case CQLF_ELEMENT_VALUE:
        /* The collection's type, the column's. */
        *out = (int)args[6].u.basic.integer;
        if (*out == DB_NULL) *out = DB_TEXT;
        return DB_OK;
    case CQLF_WRITETIMES:
        *out = DB_ARRAY + DB_BIGINT;
        return DB_OK;
    case CQLF_TTLS:
        *out = DB_ARRAY + DB_INTEGER;
        return DB_OK;
    case CQLF_MAXWRITETIME: case CQLF_MINWRITETIME:
        *out = DB_BIGINT;
        return DB_OK;
    case CQLF_JSON_IDS:
        *out = DB_TEXT;
        return DB_OK;
    case CQLF_CELL:
        *out = (int)args[2].u.basic.integer;
        return DB_OK;
    case CQLF_DURATION:
        /* Text, or an array of durations' texts. */
        *out = db_is_collection((db_type_t)args[0].u.basic.integer) ? (int)args[0].u.basic.integer : DB_TEXT;
        return DB_OK;
    case CQLF_DURATION_ADD:
        /* The datetime's type. */
        *out = (int)args[0].u.basic.integer;
        if (*out == DB_NULL) *out = DB_TIMESTAMP_TZ;
        return DB_OK;
    case CQLF_COLLECTION_COUNT:
        *out = DB_INTEGER;
        return DB_OK;
    case CQLF_EMPTY_NULL:
        /* The collection's type. */
        *out = (int)args[0].u.basic.integer;
        if (!db_is_collection((db_type_t)*out))
            return db_fail(db, DB_TYPE, offset, "cql_empty_null takes a list or a set");
        return DB_OK;
    case CQLF_COLLECTION_AGG:
        /* An element's type. */
        *out = db_is_collection((db_type_t)args[0].u.basic.integer) ?
               db_element_type((db_type_t)args[0].u.basic.integer) : DB_TEXT;
        return DB_OK;
    case CQLF_MAP_PART:
        /* The witness's: a set of the keys, a list of the values. */
        *out = (int)args[3].u.basic.integer;
        return DB_OK;
    case CQLF_AS_BLOB: case CQLF_MASK_HASH:
        *out = DB_BINARY;
        return DB_OK;
    case CQLF_FROM_BLOB:
        /* The witness's type. */
        *out = (int)args[2].u.basic.integer;
        return DB_OK;
    case CQLF_MASK_PART:
        *out = DB_TEXT;
        return DB_OK;
    case CQLF_VECTOR:
        /* A VECTOR's doubles; another vector's own array. */
        *out = (int)args[2].u.basic.integer == DB_BOOLEAN ? DB_ARRAY + DB_DOUBLE : (int)args[0].u.basic.integer;
        return DB_OK;
    case CQLF_WRITETIME: case CQLF_WRITE_TIME:
        *out = DB_BIGINT;
        return DB_OK;
    case CQLF_TTL:
        *out = DB_INTEGER;
        return DB_OK;
    default:
        *out = DB_TEXT;
        return DB_OK;
    }
}

/* ---- 64-bit arithmetic in two 32-bit halves (C89 has no long long) ---- */

#define M32 0xFFFFFFFFUL

typedef struct { unsigned long hi, lo; } u64_t;

static u64_t u64(unsigned long hi, unsigned long lo)
{
    u64_t r;
    r.hi = hi & M32;
    r.lo = lo & M32;
    return r;
}

static u64_t add64(u64_t a, u64_t b)
{
    u64_t r;
    r.lo = (a.lo + b.lo) & M32;
    r.hi = (a.hi + b.hi + (r.lo < a.lo ? 1UL : 0UL)) & M32;
    return r;
}

static u64_t xor64(u64_t a, u64_t b)
{
    return u64(a.hi ^ b.hi, a.lo ^ b.lo);
}

static u64_t shl64(u64_t a, int n)
{
    if (n == 0) return a;
    if (n >= 64) return u64(0, 0);
    if (n >= 32) return u64(a.lo << (n - 32), 0);
    return u64((a.hi << n) | (a.lo >> (32 - n)), a.lo << n);
}

static u64_t shr64(u64_t a, int n)
{
    if (n == 0) return a;
    if (n >= 64) return u64(0, 0);
    if (n >= 32) return u64(0, a.hi >> (n - 32));
    return u64(a.hi >> n, (a.lo >> n) | (a.hi << (32 - n)));
}

static u64_t rotl64(u64_t a, int n)
{
    u64_t l, r;
    l = shl64(a, n);
    r = shr64(a, 64 - n);
    return u64(l.hi | r.hi, l.lo | r.lo);
}

/* The 64-bit product of two 32-bit values, in 16-bit pieces. */
static u64_t mul32(unsigned long x, unsigned long y)
{
    unsigned long x0, x1, y0, y1, p01, p10;
    u64_t r;
    x0 = x & 0xFFFFUL;
    x1 = (x >> 16) & 0xFFFFUL;
    y0 = y & 0xFFFFUL;
    y1 = (y >> 16) & 0xFFFFUL;
    p01 = x0 * y1;
    p10 = x1 * y0;
    r = u64(x1 * y1, x0 * y0);
    r = add64(r, u64(p01 >> 16, (p01 << 16) & M32));
    return add64(r, u64(p10 >> 16, (p10 << 16) & M32));
}

static u64_t mul64(u64_t a, u64_t b)
{
    u64_t r;
    r = mul32(a.lo, b.lo);
    r.hi = (r.hi + ((a.hi * b.lo) & M32) + ((a.lo * b.hi) & M32)) & M32;
    return r;
}

static u64_t fmix(u64_t k)
{
    k = xor64(k, shr64(k, 33));
    k = mul64(k, u64(0xff51afd7UL, 0xed558ccdUL));
    k = xor64(k, shr64(k, 33));
    k = mul64(k, u64(0xc4ceb9feUL, 0x1a85ec53UL));
    return xor64(k, shr64(k, 33));
}

static u64_t block(const unsigned char *p)
{
    return u64((unsigned long)p[4] | ((unsigned long)p[5] << 8) | ((unsigned long)p[6] << 16) |
               ((unsigned long)p[7] << 24),
               (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
               ((unsigned long)p[3] << 24));
}

/* A byte as Java's (long) key.get(i) has it: sign-extended. */
static u64_t signed_byte(unsigned char b)
{
    return b < 128 ? u64(0, b) : u64(M32, (M32 & ~0xFFUL) | b);
}

/* Cassandra's MurmurHash.hash3_x64_128 with seed 0: the first half. Its
 * tail reads bytes as signed, which the token keeps. */
static u64_t murmur3(const unsigned char *key, size_t length)
{
    static const unsigned long c1hi = 0x87c37b91UL, c1lo = 0x114253d5UL, c2hi = 0x4cf5ad43UL, c2lo = 0x2745937fUL;
    u64_t h1, h2, k1, k2, c1, c2;
    size_t blocks, i, tail;
    c1 = u64(c1hi, c1lo);
    c2 = u64(c2hi, c2lo);
    h1 = h2 = u64(0, 0);
    blocks = length / 16;
    for (i = 0; i < blocks; i++) {
        k1 = block(key + i * 16);
        k2 = block(key + i * 16 + 8);
        k1 = mul64(k1, c1); k1 = rotl64(k1, 31); k1 = mul64(k1, c2); h1 = xor64(h1, k1);
        h1 = rotl64(h1, 27); h1 = add64(h1, h2);
        h1 = add64(mul64(h1, u64(0, 5)), u64(0, 0x52dce729UL));
        k2 = mul64(k2, c2); k2 = rotl64(k2, 33); k2 = mul64(k2, c1); h2 = xor64(h2, k2);
        h2 = rotl64(h2, 31); h2 = add64(h2, h1);
        h2 = add64(mul64(h2, u64(0, 5)), u64(0, 0x38495ab5UL));
    }
    key += blocks * 16;
    tail = length & 15;
    k1 = k2 = u64(0, 0);
    for (i = tail; i > 8; i--) k2 = xor64(k2, shl64(signed_byte(key[i - 1]), (int)(8 * (i - 9))));
    if (tail > 8) {
        k2 = mul64(k2, c2); k2 = rotl64(k2, 33); k2 = mul64(k2, c1); h2 = xor64(h2, k2);
    }
    for (i = tail < 8 ? tail : 8; i > 0; i--) k1 = xor64(k1, shl64(signed_byte(key[i - 1]), (int)(8 * (i - 1))));
    if (tail) {
        k1 = mul64(k1, c1); k1 = rotl64(k1, 31); k1 = mul64(k1, c2); h1 = xor64(h1, k1);
    }
    h1 = xor64(h1, u64(0, (unsigned long)length));
    h2 = xor64(h2, u64(0, (unsigned long)length));
    h1 = add64(h1, h2);
    h2 = add64(h2, h1);
    h1 = fmix(h1);
    h2 = fmix(h2);
    return add64(h1, h2);
}

/* A BIGINT from a 64-bit two's complement value. */
static void bigint_value(u64_t v, db_value_t *out)
{
    db_key_t key;
    int i;
    for (i = 0; i < 4; i++) {
        key.bytes[i] = (unsigned char)((v.lo >> (8 * i)) & 255UL);
        key.bytes[4 + i] = (unsigned char)((v.hi >> (8 * i)) & 255UL);
    }
    db_decode_bigint(&key, out);
}

/* An integral value as 64-bit two's complement; 0 when it is none. */
static int integer64(const db_value_t *v, u64_t *out)
{
    db_key_t key;
    if (v->type == DB_INTEGER) {
        unsigned long u;
        u = (unsigned long)v->u.basic.integer;
        out->lo = u & 0xFFFFFFFFUL;
        /* A long of 32 bits extends its sign; >> 16 >> 16, as one shift of
         * 32 would not be C there. */
        out->hi = sizeof(long) > 4 ? (u >> 16 >> 16) & 0xFFFFFFFFUL : v->u.basic.integer < 0 ? 0xFFFFFFFFUL : 0;
        return 1;
    }
    if (!db_primary_key(v, &key)) return 0;
    *out = u64((unsigned long)key.bytes[4] | ((unsigned long)key.bytes[5] << 8) | ((unsigned long)key.bytes[6] << 16) |
               ((unsigned long)key.bytes[7] << 24),
               (unsigned long)key.bytes[0] | ((unsigned long)key.bytes[1] << 8) | ((unsigned long)key.bytes[2] << 16) |
               ((unsigned long)key.bytes[3] << 24));
    return 1;
}

/* A whole number of at most 2^53 in magnitude as 64-bit two's complement. */
static u64_t from_double(double x)
{
    double hi;
    u64_t r;
    int negative;
    negative = x < 0;
    if (negative) x = -x;
    hi = (double)(unsigned long)(x / 4294967296.0);
    r = u64((unsigned long)hi, (unsigned long)(x - hi * 4294967296.0));
    if (negative) r = add64(u64(~r.hi, ~r.lo), u64(0, 1));
    return r;
}

static void put_be(unsigned char *p, u64_t v, int bytes)
{
    int i;
    for (i = 0; i < bytes; i++) {
        int shift;
        shift = 8 * (bytes - 1 - i);
        p[i] = (unsigned char)((shift >= 32 ? v.hi >> (shift - 32) : v.lo >> shift) & 255UL);
    }
}

static int hex_digit(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* A UUID's 16 bytes from its text; 0 when it is no UUID. */
static int uuid_bytes(const db_text_t *t, unsigned char *out)
{
    size_t i, n;
    int hi, lo;
    if (t->size != 36) return 0;
    for (i = 0, n = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (t->data[i] != '-') return 0;
            continue;
        }
        hi = hex_digit((unsigned char)t->data[i]);
        lo = i + 1 < 36 ? hex_digit((unsigned char)t->data[i + 1]) : -1;
        if (hi < 0 || lo < 0) return 0;
        out[n++] = (unsigned char)(hi * 16 + lo);
        i++;
    }
    return n == 16;
}

static long floor_div(long a, long b)
{
    return a >= 0 ? a / b : -((-a + b - 1) / b);
}

#define EPOCH_DAY 719162L

static double epoch_ms(const db_value_t *v)
{
    return ((double)(v->u.temporal.day - EPOCH_DAY) * 86400.0 + (double)v->u.temporal.second) * 1000.0 +
           (double)floor_div(v->u.temporal.microsecond, 1000);
}

static int type_is(const char *types, size_t n, const char *name)
{
    return strlen(name) == n && !memcmp(types, name, n);
}

/* One partition key column's value as Cassandra serializes it. */
static db_status_t serialize(db_t *db, const char *type, size_t tn, const db_value_t *v, unsigned char *buffer,
                             const unsigned char **bytes, size_t *size, size_t offset)
{
    u64_t n;
    *bytes = buffer;
    if (type_is(type, tn, "int") || type_is(type, tn, "bigint") || type_is(type, tn, "counter") ||
        type_is(type, tn, "smallint") || type_is(type, tn, "tinyint")) {
        int width;
        if (!integer64(v, &n)) return db_fail(db, DB_TYPE, offset, "cql_token: expected an integer");
        width = type_is(type, tn, "int") ? 4 : type_is(type, tn, "smallint") ? 2 : type_is(type, tn, "tinyint") ? 1 : 8;
        put_be(buffer, n, width);
        *size = (size_t)width;
        return DB_OK;
    }
    if (type_is(type, tn, "text") || type_is(type, tn, "varchar") || type_is(type, tn, "ascii") ||
        type_is(type, tn, "blob") || type_is(type, tn, "inet_text")) {
        if (!db_is_string(v->type) || db_is_collection(v->type))
            return db_fail(db, DB_TYPE, offset, "cql_token: expected a string");
        *bytes = (const unsigned char *)v->u.basic.text.data;
        *size = v->u.basic.text.size;
        return DB_OK;
    }
    if (type_is(type, tn, "uuid") || type_is(type, tn, "timeuuid")) {
        if (v->type != DB_TEXT || !uuid_bytes(&v->u.basic.text, buffer))
            return db_fail(db, DB_TYPE, offset, "cql_token: expected a UUID");
        *size = 16;
        return DB_OK;
    }
    if (type_is(type, tn, "boolean")) {
        if (v->type != DB_BOOLEAN) return db_fail(db, DB_TYPE, offset, "cql_token: expected a Boolean");
        buffer[0] = (unsigned char)(v->u.basic.integer != 0);
        *size = 1;
        return DB_OK;
    }
    if (type_is(type, tn, "double") || type_is(type, tn, "float")) {
        unsigned char raw[8];
        unsigned int one;
        int i, little, width;
        double d;
        float f;
        if (!db_is_numeric(v->type)) return db_fail(db, DB_TYPE, offset, "cql_token: expected a number");
        d = db_to_double(v);
        one = 1;
        little = *(unsigned char *)&one == 1;
        width = type_is(type, tn, "double") ? 8 : 4;
        if (width == 8) memcpy(raw, &d, 8);
        else {
            f = (float)d;
            memcpy(raw, &f, 4);
        }
        for (i = 0; i < width; i++) buffer[i] = raw[little ? width - 1 - i : i];
        *size = (size_t)width;
        return DB_OK;
    }
    if (type_is(type, tn, "timestamp")) {
        if (v->type != DB_TIMESTAMP && v->type != DB_TIMESTAMP_TZ)
            return db_fail(db, DB_TYPE, offset, "cql_token: expected a timestamp");
        put_be(buffer, from_double(epoch_ms(v)), 8);
        *size = 8;
        return DB_OK;
    }
    if (type_is(type, tn, "date")) {
        if (v->type != DB_DATE) return db_fail(db, DB_TYPE, offset, "cql_token: expected a date");
        put_be(buffer, add64(from_double((double)(v->u.temporal.day - EPOCH_DAY)), u64(0, 0x80000000UL)), 4);
        *size = 4;
        return DB_OK;
    }
    if (type_is(type, tn, "time")) {
        if (v->type != DB_TIME) return db_fail(db, DB_TYPE, offset, "cql_token: expected a time");
        put_be(buffer, from_double(((double)v->u.temporal.second * 1000000.0 + (double)v->u.temporal.microsecond) *
                                   1000.0), 8);
        *size = 8;
        return DB_OK;
    }
    return db_fail_state(db, "0A000", DB_UNSUPPORTED, offset, "cql_token: a partition key of this type");
}

static db_status_t token(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    unsigned char *key, buffer[16];
    const unsigned char *bytes;
    const char *types, *end, *comma;
    size_t i, n, size, used, room;
    db_status_t status;
    u64_t h;
    if (args[0].type != DB_TEXT) return db_fail(s->db, DB_TYPE, ins->offset, "cql_token: expected the key's types");
    n = ins->index - 1;
    for (i = 1; i <= n; i++) if (args[i].type == DB_NULL) return DB_OK;
    room = 0;
    for (i = 1; i <= n; i++) room += 3 + (db_is_string(args[i].type) ? args[i].u.basic.text.size : 16);
    key = (unsigned char *)db_alloc(s->db, room + 1);
    if (!key) return db_alloc_error(s->db);
    types = args[0].u.basic.text.data;
    end = types + args[0].u.basic.text.size;
    used = size = 0;
    bytes = NULL;
    status = DB_OK;
    for (i = 1; i <= n && status == DB_OK; i++) {
        comma = (const char *)memchr(types, ',', (size_t)(end - types));
        if (!comma) comma = end;
        status = serialize(s->db, types, (size_t)(comma - types), &args[i], buffer, &bytes, &size, ins->offset);
        if (status != DB_OK) break;
        if (n == 1) {
            memcpy(key, bytes, size);
            used = size;
        } else {
            if (size > 65535) {
                status = db_fail(s->db, DB_RANGE, ins->offset, "cql_token: a key component exceeds 65535 bytes");
                break;
            }
            key[used++] = (unsigned char)(size >> 8);
            key[used++] = (unsigned char)(size & 255);
            memcpy(key + used, bytes, size);
            used += size;
            key[used++] = 0;
        }
        types = comma < end ? comma + 1 : end;
    }
    if (status == DB_OK) {
        h = murmur3(key, used);
        /* Long.MIN_VALUE is no token: Cassandra takes Long.MAX_VALUE. */
        if (h.hi == 0x80000000UL && h.lo == 0) h = u64(0x7FFFFFFFUL, M32);
        bigint_value(h, out);
    }
    db_free(s->db, key);
    return status;
}

/* ---- time-based UUIDs ------------------------------------------------- */

/* 100-nanosecond intervals from 1582-10-15 to 1970-01-01. */
#define GREGORIAN_HI 0x01B21DD2UL
#define GREGORIAN_LO 0x13814000UL

static u64_t ticks_of_ms(double ms)
{
    return add64(mul64(from_double(ms), u64(0, 10000)), u64(GREGORIAN_HI, GREGORIAN_LO));
}

static void format_uuid(u64_t ticks, const unsigned char *rest, char *out)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char b[16];
    size_t i, k;
    /* time_low, time_mid, version 1 and time_high. */
    put_be(b, u64(0, ticks.lo), 4);
    b[4] = (unsigned char)((ticks.hi >> 8) & 255UL);
    b[5] = (unsigned char)(ticks.hi & 255UL);
    b[6] = (unsigned char)(0x10 | ((ticks.hi >> 24) & 0x0F));
    b[7] = (unsigned char)((ticks.hi >> 16) & 255UL);
    memcpy(b + 8, rest, 8);
    for (i = 0, k = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[k++] = '-';
        out[k++] = hex[b[i] >> 4];
        out[k++] = hex[b[i] & 15];
    }
    out[36] = '\0';
}

static db_status_t text_result(db_stmt_t *s, const char *text, size_t n, db_value_t *out)
{
    char *copy;
    copy = (char *)db_text_alloc(s, n + 1);
    if (!copy) return db_alloc_error(s->db);
    memcpy(copy, text, n);
    copy[n] = '\0';
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = n;
    return DB_OK;
}

static db_status_t timeuuid(db_stmt_t *s, db_value_t *out)
{
    db_t *db;
    struct timeval now;
    u64_t ticks, last;
    char text[40];
    db = s->db;
    if (!db->cql_uuid_ready) {
        /* A random clock sequence and node, the node marked multicast
         * as RFC 9562 has random nodes. */
        char random[37];
        size_t i, k;
        db_uuid_format(db, random);
        for (i = 0, k = 0; i < 36 && k < 8; i++) {
            if (random[i] == '-' || hex_digit((unsigned char)random[i]) < 0) continue;
            db->cql_uuid_rest[k] = (unsigned char)(hex_digit((unsigned char)random[i]) * 16 +
                                                    hex_digit((unsigned char)random[i + 1]));
            k++;
            i++;
        }
        db->cql_uuid_rest[0] = (unsigned char)(0x80 | (db->cql_uuid_rest[0] & 0x3F));
        db->cql_uuid_rest[2] |= 0x01;
        db->cql_uuid_ready = 1;
    }
    if (gettimeofday(&now, NULL)) return db_fail(db, DB_RANGE, 0, "could not read the clock");
    ticks = add64(add64(mul64(from_double((double)now.tv_sec), u64(0, 10000000UL)),
                        mul64(u64(0, (unsigned long)now.tv_usec), u64(0, 10))),
                  u64(GREGORIAN_HI, GREGORIAN_LO));
    last = u64(db->cql_ticks_hi, db->cql_ticks_lo);
    /* Increasing even when the clock is not. */
    if (ticks.hi < last.hi || (ticks.hi == last.hi && ticks.lo <= last.lo)) ticks = add64(last, u64(0, 1));
    db->cql_ticks_hi = ticks.hi;
    db->cql_ticks_lo = ticks.lo;
    format_uuid(ticks, db->cql_uuid_rest, text);
    return text_result(s, text, 36, out);
}

/* A version 1 UUID's timestamp (its 60 bits) and its other eight bytes. */
static int v1_parts(const db_value_t *v, u64_t *ticks, unsigned char *rest)
{
    unsigned char b[16];
    if (v->type != DB_TEXT || !uuid_bytes(&v->u.basic.text, b) || (b[6] >> 4) != 1) return 0;
    *ticks = u64(((unsigned long)(b[6] & 0x0F) << 24) | ((unsigned long)b[7] << 16) | ((unsigned long)b[4] << 8) | b[5],
                 ((unsigned long)b[0] << 24) | ((unsigned long)b[1] << 16) | ((unsigned long)b[2] << 8) | b[3]);
    memcpy(rest, b + 8, 8);
    return 1;
}

/* The millisecond of a tick count since 1582, from 1970. */
static double ms_of_ticks(u64_t ticks)
{
    u64_t since;
    since = add64(ticks, add64(u64(~GREGORIAN_HI & M32, ~GREGORIAN_LO & M32), u64(0, 1)));
    if (since.hi & 0x80000000UL) {
        u64_t back;
        back = add64(u64(~since.hi & M32, ~since.lo & M32), u64(0, 1));
        return -((double)back.hi * 4294967296.0 + (double)back.lo) / 10000.0;
    }
    return ((double)since.hi * 4294967296.0 + (double)since.lo) / 10000.0;
}

static db_status_t uuid_timestamp(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *v, db_value_t *out)
{
    u64_t ticks;
    unsigned char rest[8];
    double ms, day, in_day;
    if (!v1_parts(v, &ticks, rest)) return db_fail(s->db, DB_TYPE, ins->offset, "expected a version 1 UUID");
    ms = floor(ms_of_ticks(ticks));
    day = floor(ms / 86400000.0);
    in_day = ms - day * 86400000.0;
    db_value_clear(out);
    out->type = DB_TIMESTAMP_TZ;
    out->u.temporal.day = (long)day + EPOCH_DAY;
    out->u.temporal.second = (long)(in_day / 1000.0);
    out->u.temporal.microsecond = ((long)in_day % 1000L) * 1000L;
    return DB_OK;
}

static db_status_t uuid_order(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *v, db_value_t *out)
{
    static const char hex[] = "0123456789abcdef";
    u64_t ticks;
    unsigned char rest[8];
    char text[32];
    int i;
    if (!v1_parts(v, &ticks, rest)) {
        if (v->type == DB_TEXT) return text_result(s, v->u.basic.text.data, v->u.basic.text.size, out);
        return db_fail(s->db, DB_TYPE, ins->offset, "expected a UUID");
    }
    /* Fifteen digits of the time, then the rest as signed bytes compare. */
    for (i = 0; i < 15; i++) {
        int shift;
        shift = 4 * (14 - i);
        text[i] = hex[(shift >= 32 ? ticks.hi >> (shift - 32) : ticks.lo >> shift) & 15];
    }
    for (i = 0; i < 8; i++) {
        text[15 + 2 * i] = hex[(rest[i] ^ 0x80) >> 4];
        text[16 + 2 * i] = hex[(rest[i] ^ 0x80) & 15];
    }
    return text_result(s, text, 31, out);
}

static db_status_t bound_timeuuid(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *v, int last,
                                  db_value_t *out)
{
    static const unsigned char low[8] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
    static const unsigned char high[8] = {0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f, 0x7f};
    u64_t ticks;
    char text[40];
    if (v->type != DB_TIMESTAMP && v->type != DB_TIMESTAMP_TZ)
        return db_fail(s->db, DB_TYPE, ins->offset, "expected a timestamp");
    ticks = ticks_of_ms(epoch_ms(v));
    if (last) ticks = add64(ticks, u64(0, 9999));
    format_uuid(ticks, last ? high : low, text);
    return text_result(s, text, 36, out);
}

/* ---- lists and sets ----------------------------------------------------- */

static db_status_t finish_collection(db_stmt_t *s, const db_instruction_t *ins, int type, db_value_t *elements,
                                     size_t count, db_value_t *out)
{
    if (!count) {
        db_value_clear(out);
        return DB_OK;
    }
    return db_collection_build(s, ins->offset, type, elements, count, out);
}

static int compare_values(const void *a, const void *b)
{
    return db_compare_values((const db_value_t *)a, (const db_value_t *)b);
}

static db_status_t collection_op(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    db_value_t *a, *b, *all;
    size_t na, nb, n, i, k;
    int code, type;
    db_status_t status;
    db = s->db;
    code = (int)ins->value.u.basic.integer;
    type = ins->result_type;
    a = b = all = NULL;
    na = nb = 0;
    status = db_collection_unpack(db, &args[0], &a, &na);
    if (status == DB_OK && (code == CQLF_ADD || code == CQLF_REMOVE))
        status = db_collection_unpack(db, &args[1], &b, &nb);
    if (status != DB_OK) goto done;
    all = (db_value_t *)db_alloc(db, (na + nb + 1) * sizeof(*all));
    if (!all) { status = db_alloc_error(db); goto done; }
    n = 0;
    if (code == CQLF_ADD) {
        const char *mode;
        mode = args[2].type == DB_TEXT && args[2].u.basic.text.size ? args[2].u.basic.text.data : "a";
        if (*mode == 'p') {
            for (i = 0; i < nb; i++) all[n++] = b[i];
            for (i = 0; i < na; i++) all[n++] = a[i];
        } else {
            for (i = 0; i < na; i++) all[n++] = a[i];
            for (i = 0; i < nb; i++) all[n++] = b[i];
        }
        if (*mode == 's' && n > 1) {
            qsort(all, n, sizeof(*all), compare_values);
            for (i = 1, k = 1; i < n; i++)
                if (db_compare_values(&all[i], &all[k - 1])) all[k++] = all[i];
            n = k;
        }
    } else if (code == CQLF_REMOVE) {
        for (i = 0; i < na; i++) {
            for (k = 0; k < nb && db_compare_values(&a[i], &b[k]); k++) {}
            if (k == nb) all[n++] = a[i];
        }
    } else {
        long at;
        at = args[1].type == DB_INTEGER ? args[1].u.basic.integer : 0;
        if (args[1].type != DB_INTEGER) {
            status = db_fail(db, DB_TYPE, ins->offset, "a list index is an integer");
            goto done;
        }
        if (args[0].type == DB_NULL) {
            status = db_fail(db, DB_RANGE, ins->offset, code == CQLF_LIST_SET ?
                             "attempted to set an element on a list which is null" :
                             "attempted to delete an element from a list which is null");
            goto done;
        }
        if (at < 0 || (unsigned long)at >= (unsigned long)na) {
            char message[96];
            sprintf(message, "list index %ld out of bound, list has size %lu", at, (unsigned long)na);
            status = db_fail(db, DB_RANGE, ins->offset, message);
            goto done;
        }
        for (i = 0; i < na; i++) {
            if (i != (size_t)at) all[n++] = a[i];
            else if (code == CQLF_LIST_SET && args[2].type != DB_NULL) all[n++] = args[2];
        }
    }
    status = finish_collection(s, ins, type, all, n, out);
done:
    db_free(db, a);
    db_free(db, b);
    db_free(db, all);
    return status;
}

/* ---- maps: JSON objects with sorted keys -------------------------------- */

/* An element's cell (the elements' functions, below): its write time, its
 * expiry in seconds since 1970 (0 for none) and the hash of the element as
 * the collection keeps it, by which the collection's elements are known. */
typedef struct meta {
    u64_t time;
    unsigned long expiry, hash;
} meta_t;

typedef struct entry {
    char *key;                     /* Decoded, owned. */
    size_t key_size;
    const char *value;             /* Raw JSON, borrowed. */
    size_t value_size;
    char *owned;                   /* A value made here, or NULL. */
    size_t order;
    meta_t meta;                   /* Its cell, in the elements' functions. */
} entry_t;

typedef struct entries {
    db_t *db;
    entry_t *items;
    size_t count, capacity;
    int numeric;
} entries_t;

static void entries_free(entries_t *e)
{
    size_t i;
    for (i = 0; i < e->count; i++) {
        db_free(e->db, e->items[i].key);
        db_free(e->db, e->items[i].owned);
    }
    db_free(e->db, e->items);
    e->items = NULL;
    e->count = e->capacity = 0;
}

static db_status_t entries_add(entries_t *e, char *key, size_t key_size, const char *value, size_t value_size,
                               char *owned)
{
    if (e->count == e->capacity) {
        entry_t *grown;
        size_t room;
        room = e->capacity ? e->capacity * 2 : 8;
        grown = (entry_t *)db_alloc(e->db, room * sizeof(*grown));
        if (!grown) {
            db_free(e->db, key);
            db_free(e->db, owned);
            return db_alloc_error(e->db);
        }
        if (e->count) memcpy(grown, e->items, e->count * sizeof(*grown));
        db_free(e->db, e->items);
        e->items = grown;
        e->capacity = room;
    }
    e->items[e->count].key = key;
    e->items[e->count].key_size = key_size;
    e->items[e->count].value = value;
    e->items[e->count].value_size = value_size;
    e->items[e->count].owned = owned;
    e->items[e->count].order = e->count;
    e->count++;
    return DB_OK;
}

static size_t skip_space(const char *t, size_t at, size_t n)
{
    while (at < n && (t[at] == ' ' || t[at] == '\t' || t[at] == '\n' || t[at] == '\r')) at++;
    return at;
}

static void put_utf8(char *out, size_t *n, unsigned long c)
{
    if (c < 0x80) out[(*n)++] = (char)c;
    else if (c < 0x800) {
        out[(*n)++] = (char)(0xC0 | (c >> 6));
        out[(*n)++] = (char)(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out[(*n)++] = (char)(0xE0 | (c >> 12));
        out[(*n)++] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[(*n)++] = (char)(0x80 | (c & 0x3F));
    } else {
        out[(*n)++] = (char)(0xF0 | (c >> 18));
        out[(*n)++] = (char)(0x80 | ((c >> 12) & 0x3F));
        out[(*n)++] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[(*n)++] = (char)(0x80 | (c & 0x3F));
    }
}

static int hex4(const char *t, size_t at, size_t n, unsigned long *out)
{
    size_t i;
    int d;
    if (at + 4 > n) return 0;
    *out = 0;
    for (i = 0; i < 4; i++) {
        d = hex_digit((unsigned char)t[at + i]);
        if (d < 0) return 0;
        *out = *out * 16 + (unsigned long)d;
    }
    return 1;
}

/* A JSON string at t[*at] ('"' there), decoded into a new buffer. */
static int read_string(db_t *db, const char *t, size_t *at, size_t n, char **out, size_t *size)
{
    size_t i, k;
    char *s;
    i = *at + 1;
    s = (char *)db_alloc(db, n - *at + 1);
    if (!s) return -1;
    k = 0;
    while (i < n && t[i] != '"') {
        if ((unsigned char)t[i] < 0x20) break;
        if (t[i] != '\\') { s[k++] = t[i++]; continue; }
        if (++i >= n) break;
        switch (t[i]) {
        case '"': case '\\': case '/': s[k++] = t[i]; break;
        case 'b': s[k++] = '\b'; break;
        case 'f': s[k++] = '\f'; break;
        case 'n': s[k++] = '\n'; break;
        case 'r': s[k++] = '\r'; break;
        case 't': s[k++] = '\t'; break;
        case 'u': {
            unsigned long c, low;
            if (!hex4(t, i + 1, n, &c)) goto bad;
            i += 4;
            if (c >= 0xD800 && c < 0xDC00) {
                if (i + 6 >= n || t[i + 1] != '\\' || t[i + 2] != 'u' || !hex4(t, i + 3, n, &low) ||
                    low < 0xDC00 || low > 0xDFFF) goto bad;
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                i += 6;
            } else if (c >= 0xDC00 && c < 0xE000) goto bad;
            put_utf8(s, &k, c);
            break;
        }
        default: goto bad;
        }
        i++;
    }
    if (i >= n) goto bad;
    *at = i + 1;
    s[k] = '\0';
    *out = s;
    *size = k;
    return 1;
bad:
    db_free(db, s);
    return 0;
}

/* Past one JSON value at t[at]; 0 when there is none. */
static size_t skip_value(const char *t, size_t at, size_t n, int depth)
{
    if (at >= n || depth > 64) return 0;
    if (t[at] == '"') {
        for (at++; at < n && t[at] != '"'; at++)
            if (t[at] == '\\') at++;
        return at < n ? at + 1 : 0;
    }
    if (t[at] == '{' || t[at] == '[') {
        char close;
        close = t[at] == '{' ? '}' : ']';
        at = skip_space(t, at + 1, n);
        if (at < n && t[at] == close) return at + 1;
        for (;;) {
            if (close == '}') {
                at = skip_value(t, at, n, depth + 1);
                if (!at || t[at - 1] != '"') return 0;
                at = skip_space(t, at, n);
                if (at >= n || t[at] != ':') return 0;
                at = skip_space(t, at + 1, n);
            }
            at = skip_value(t, at, n, depth + 1);
            if (!at) return 0;
            at = skip_space(t, at, n);
            if (at < n && t[at] == ',') { at = skip_space(t, at + 1, n); continue; }
            return at < n && t[at] == close ? at + 1 : 0;
        }
    }
    if (n - at >= 4 && (!memcmp(t + at, "true", 4) || !memcmp(t + at, "null", 4))) return at + 4;
    if (n - at >= 5 && !memcmp(t + at, "false", 5)) return at + 5;
    if (t[at] == '-' || (t[at] >= '0' && t[at] <= '9')) {
        size_t start;
        start = at;
        if (t[at] == '-') at++;
        while (at < n && ((t[at] >= '0' && t[at] <= '9') || t[at] == '.' || t[at] == 'e' || t[at] == 'E' ||
                          t[at] == '+' || t[at] == '-')) at++;
        return at > start + (t[start] == '-') ? at : 0;
    }
    return 0;
}

static db_status_t read_object(entries_t *e, const db_text_t *text, size_t offset)
{
    const char *t;
    size_t n, at, end;
    char *key;
    size_t key_size;
    int got;
    t = text->data;
    n = text->size;
    at = skip_space(t, 0, n);
    if (at >= n || t[at] != '{') goto bad;
    at = skip_space(t, at + 1, n);
    if (at < n && t[at] == '}') return skip_space(t, at + 1, n) == n ? DB_OK : db_fail(e->db, DB_TYPE, offset,
                                                                                         "a map is a JSON object");
    for (;;) {
        if (at >= n || t[at] != '"') goto bad;
        got = read_string(e->db, t, &at, n, &key, &key_size);
        if (got < 0) return db_alloc_error(e->db);
        if (!got) goto bad;
        at = skip_space(t, at, n);
        if (at >= n || t[at] != ':') { db_free(e->db, key); goto bad; }
        at = skip_space(t, at + 1, n);
        end = skip_value(t, at, n, 0);
        if (!end) { db_free(e->db, key); goto bad; }
        {
            db_status_t status;
            status = entries_add(e, key, key_size, t + at, end - at, NULL);
            if (status != DB_OK) return status;
        }
        at = skip_space(t, end, n);
        if (at < n && t[at] == ',') { at = skip_space(t, at + 1, n); continue; }
        if (at < n && t[at] == '}' && skip_space(t, at + 1, n) == n) return DB_OK;
        goto bad;
    }
bad:
    return db_fail_state(e->db, "22032", DB_TYPE, offset, "a map is a JSON object");
}

static int integer_text(const char *k, size_t n)
{
    size_t i;
    i = n && k[0] == '-' ? 1 : 0;
    if (i == n) return 0;
    for (; i < n; i++) if (k[i] < '0' || k[i] > '9') return 0;
    return 1;
}

static int compare_keys(const entry_t *a, const entry_t *b, int numeric)
{
    size_t n;
    int c;
    if (numeric) {
        if (integer_text(a->key, a->key_size) && integer_text(b->key, b->key_size)) {
            int na, nb;
            const char *x, *y;
            size_t lx, ly;
            na = a->key[0] == '-';
            nb = b->key[0] == '-';
            if (na != nb) return na ? -1 : 1;
            x = a->key + na;
            y = b->key + nb;
            lx = a->key_size - (size_t)na;
            ly = b->key_size - (size_t)nb;
            while (lx > 1 && *x == '0') { x++; lx--; }
            while (ly > 1 && *y == '0') { y++; ly--; }
            c = lx != ly ? (lx < ly ? -1 : 1) : memcmp(x, y, lx);
            return na ? -c : c;
        } else {
            double x, y;
            x = strtod(a->key, NULL);
            y = strtod(b->key, NULL);
            if (x != y) return x < y ? -1 : 1;
        }
    }
    n = a->key_size < b->key_size ? a->key_size : b->key_size;
    c = memcmp(a->key, b->key, n);
    if (c) return c;
    return a->key_size < b->key_size ? -1 : a->key_size > b->key_size;
}

/* Insertion sort, stable: maps are small. */
static void sort_entries(entries_t *e)
{
    size_t i, j;
    entry_t item;
    for (i = 1; i < e->count; i++) {
        item = e->items[i];
        for (j = i; j > 0 && compare_keys(&e->items[j - 1], &item, e->numeric) > 0; j--) e->items[j] = e->items[j - 1];
        e->items[j] = item;
    }
}

static void put_json_string(db_sql_text_t *b, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    db_sql_add(b, "\"", 1);
    for (i = 0; i < n; i++) {
        unsigned char c;
        c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            db_sql_add(b, "\\", 1);
            db_sql_add(b, s + i, 1);
        } else if (c < 0x20) {
            char esc[7];
            esc[0] = '\\'; esc[1] = 'u'; esc[2] = '0'; esc[3] = '0';
            esc[4] = hex[c >> 4]; esc[5] = hex[c & 15]; esc[6] = '\0';
            db_sql_add(b, esc, 6);
        } else db_sql_add(b, s + i, 1);
    }
    db_sql_add(b, "\"", 1);
}

static db_status_t write_entries(db_stmt_t *s, const entries_t *e, db_value_t *out);

/* The entries, the last of equal keys kept, as a JSON object; NULL when none. */
static db_status_t write_object(db_stmt_t *s, entries_t *e, db_value_t *out)
{
    size_t i, k;
    sort_entries(e);
    for (i = 0, k = 0; i < e->count; i++) {
        if (k && !compare_keys(&e->items[k - 1], &e->items[i], e->numeric)) {
            db_free(e->db, e->items[k - 1].key);
            db_free(e->db, e->items[k - 1].owned);
            e->items[k - 1] = e->items[i];
        } else e->items[k++] = e->items[i];
    }
    e->count = k;
    for (i = 0, k = 0; i < e->count; i++) {
        /* A NULL value takes its key out. */
        if (e->items[i].value_size == 4 && !memcmp(e->items[i].value, "null", 4)) {
            db_free(e->db, e->items[i].key);
            db_free(e->db, e->items[i].owned);
        } else e->items[k++] = e->items[i];
    }
    e->count = k;
    return write_entries(s, e, out);
}

/* The entries in their order as a JSON object; NULL when there are none. */
static db_status_t write_entries(db_stmt_t *s, const entries_t *e, db_value_t *out)
{
    db_sql_text_t b;
    size_t i;
    db_status_t status;
    db_value_clear(out);
    if (!e->count) return DB_OK;
    memset(&b, 0, sizeof(b));
    b.db = e->db;
    db_sql_add(&b, "{", 1);
    for (i = 0; i < e->count; i++) {
        if (i) db_sql_add(&b, ",", 1);
        put_json_string(&b, e->items[i].key, e->items[i].key_size);
        db_sql_add(&b, ":", 1);
        db_sql_add(&b, e->items[i].value, e->items[i].value_size);
    }
    db_sql_add(&b, "}", 1);
    status = b.failed ? db_alloc_error(e->db) : text_result(s, b.data, b.size, out);
    db_free(e->db, b.data);
    return status;
}

/* A value as a map key's text: strings as they are, others as printed. */
static db_status_t key_text(db_t *db, const db_value_t *v, size_t offset, char **out, size_t *size)
{
    char buffer[96];
    const char *text;
    size_t n;
    if (v->type == DB_TEXT) {
        text = v->u.basic.text.data;
        n = v->u.basic.text.size;
    } else if (v->type == DB_INTEGER) {
        sprintf(buffer, "%ld", v->u.basic.integer);
        text = buffer;
        n = strlen(buffer);
    } else if (db_is_wide(v->type)) {
        n = db_format_number(v, buffer);
        text = buffer;
    } else if (v->type == DB_DOUBLE) {
        n = db_format_double(v->u.real, buffer);
        text = buffer;
    } else if (v->type == DB_BOOLEAN) {
        text = v->u.basic.integer ? "true" : "false";
        n = strlen(text);
    } else if (v->type == DB_DATE || v->type == DB_TIME || v->type == DB_TIMESTAMP || db_has_zone(v->type)) {
        n = db_format_temporal(v, buffer);
        text = buffer;
    } else return db_fail(db, DB_TYPE, offset, "a map key of this type");
    *out = db_copy(db, text, n);
    if (!*out) return db_alloc_error(db);
    *size = n;
    return DB_OK;
}

/* A value as JSON text, owned. */
static db_status_t json_text(db_t *db, const db_value_t *v, size_t offset, char **out, size_t *size)
{
    db_sql_text_t b;
    char buffer[96];
    memset(&b, 0, sizeof(b));
    b.db = db;
    if (v->type == DB_NULL) db_sql_put(&b, "null");
    else if (v->type == DB_TEXT) put_json_string(&b, v->u.basic.text.data, v->u.basic.text.size);
    else if (v->type == DB_INTEGER) {
        sprintf(buffer, "%ld", v->u.basic.integer);
        db_sql_put(&b, buffer);
    } else if (db_is_wide(v->type)) db_sql_add(&b, buffer, db_format_number(v, buffer));
    else if (v->type == DB_DOUBLE) db_sql_add(&b, buffer, db_format_double(v->u.real, buffer));
    else if (v->type == DB_BOOLEAN) db_sql_put(&b, v->u.basic.integer ? "true" : "false");
    else if (v->type == DB_DATE || v->type == DB_TIME || v->type == DB_TIMESTAMP || db_has_zone(v->type))
        put_json_string(&b, buffer, db_format_temporal(v, buffer));
    else if (v->type == DB_BINARY) {
        static const char hex[] = "0123456789abcdef";
        size_t i;
        db_sql_put(&b, "\"0x");
        for (i = 0; i < v->u.basic.text.size; i++) {
            char pair[2];
            pair[0] = hex[(unsigned char)v->u.basic.text.data[i] >> 4];
            pair[1] = hex[(unsigned char)v->u.basic.text.data[i] & 15];
            db_sql_add(&b, pair, 2);
        }
        db_sql_put(&b, "\"");
    } else return db_fail(db, DB_TYPE, offset, "a map value of this type");
    if (b.failed) return db_alloc_error(db);
    *out = b.data;
    *size = b.size;
    return DB_OK;
}

/* The keys to take out of a map: a collection's elements, or a JSON array's. */
static db_status_t read_keys(db_stmt_t *s, const db_value_t *v, size_t offset, entries_t *gone)
{
    db_status_t status;
    size_t i;
    status = DB_OK;
    if (db_is_collection(v->type)) {
        db_value_t *items;
        size_t n;
        status = db_collection_unpack(s->db, v, &items, &n);
        for (i = 0; status == DB_OK && i < n; i++) {
            char *key;
            size_t key_size;
            if (items[i].type == DB_NULL) continue;
            status = key_text(s->db, &items[i], offset, &key, &key_size);
            if (status == DB_OK) status = entries_add(gone, key, key_size, "", 0, NULL);
        }
        db_free(s->db, items);
    } else if (v->type == DB_TEXT) {
        const char *t;
        size_t n, at, end;
        t = v->u.basic.text.data;
        n = v->u.basic.text.size;
        at = skip_space(t, 0, n);
        if (at >= n || t[at] != '[') status = db_fail(s->db, DB_TYPE, offset, "expected a JSON array of keys");
        else at = skip_space(t, at + 1, n);
        while (status == DB_OK && at < n && t[at] != ']') {
            char *key;
            size_t key_size;
            int got;
            key = NULL;
            key_size = 0;
            end = at;
            if (t[at] == '"') {
                got = read_string(s->db, t, &at, n, &key, &key_size);
                if (got < 0) status = db_alloc_error(s->db);
                else if (!got) status = db_fail(s->db, DB_TYPE, offset, "expected a JSON array of keys");
                end = at;
            } else {
                end = skip_value(t, at, n, 0);
                if (!end) status = db_fail(s->db, DB_TYPE, offset, "expected a JSON array of keys");
                else {
                    key = db_copy(s->db, t + at, end - at);
                    key_size = end - at;
                    if (!key) status = db_alloc_error(s->db);
                }
            }
            if (status == DB_OK) status = entries_add(gone, key, key_size, "", 0, NULL);
            at = skip_space(t, end, n);
            if (at < n && t[at] == ',') at = skip_space(t, at + 1, n);
        }
    } else status = db_fail(s->db, DB_TYPE, offset, "expected the keys to take out");
    return status;
}

static db_status_t map_op(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    entries_t e;
    db_status_t status;
    int code, raw;
    size_t last;
    code = (int)ins->value.u.basic.integer;
    memset(&e, 0, sizeof(e));
    e.db = s->db;
    last = ins->index - 1;
    /* The last argument: TRUE, or 1, for numeric keys; 2 added when the
     * values are kept JSON (tuples and user types, cql_compose's). */
    e.numeric = args[last].type != DB_NULL && (args[last].type == DB_BOOLEAN || args[last].type == DB_INTEGER) &&
                (args[last].u.basic.integer & 1) != 0;
    raw = args[last].type == DB_INTEGER && (args[last].u.basic.integer & 2) != 0;
    status = DB_OK;
    if (args[0].type == DB_TEXT) status = read_object(&e, &args[0].u.basic.text, ins->offset);
    else if (args[0].type != DB_NULL) status = db_fail(s->db, DB_TYPE, ins->offset, "a map is a JSON object");
    if (status == DB_OK && code == CQLF_MAP_PUT) {
        char *key, *value;
        size_t key_size, value_size;
        key = value = NULL;
        key_size = value_size = 0;
        if (args[1].type == DB_NULL) status = db_fail(s->db, DB_TYPE, ins->offset, "a map key cannot be null");
        else {
            status = key_text(s->db, &args[1], ins->offset, &key, &key_size);
            if (status == DB_OK && raw && args[2].type == DB_TEXT) {
                value_size = args[2].u.basic.text.size;
                value = db_copy(s->db, args[2].u.basic.text.data, value_size);
                if (!value) {
                    db_free(s->db, key);
                    status = db_alloc_error(s->db);
                } else status = entries_add(&e, key, key_size, value, value_size, value);
            } else if (status == DB_OK) {
                status = json_text(s->db, &args[2], ins->offset, &value, &value_size);
                if (status != DB_OK) db_free(s->db, key);
                else status = entries_add(&e, key, key_size, value, value_size, value);
            }
        }
    } else if (status == DB_OK && code == CQLF_MAP_MERGE && args[1].type != DB_NULL) {
        if (args[1].type != DB_TEXT) status = db_fail(s->db, DB_TYPE, ins->offset, "a map is a JSON object");
        else status = read_object(&e, &args[1].u.basic.text, ins->offset);
    } else if (status == DB_OK && code == CQLF_MAP_REMOVE && args[1].type != DB_NULL) {
        entries_t gone;
        size_t i, k;
        memset(&gone, 0, sizeof(gone));
        gone.db = s->db;
        gone.numeric = e.numeric;
        status = read_keys(s, &args[1], ins->offset, &gone);
        for (i = 0; status == DB_OK && i < e.count; i++)
            for (k = 0; k < gone.count; k++)
                if (!compare_keys(&e.items[i], &gone.items[k], e.numeric)) {
                    e.items[i].value = "null";
                    e.items[i].value_size = 4;
                    break;
                }
        entries_free(&gone);
    }
    if (status == DB_OK) status = write_object(s, &e, out);
    entries_free(&e);
    return status;
}

/* ---- durations: Cassandra's months, days and nanoseconds -------------------- */

/* A duration as Cassandra keeps one: months, days and nanoseconds, all of
 * one sign; their magnitudes here, and the sign. */
typedef struct duration {
    unsigned long months, days;
    u64_t nanos;
    int negative;
} duration_t;

#define INT_LIMIT 2147483647UL

static int below64(u64_t a, u64_t b) { return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo); }

static u64_t sub64(u64_t a, u64_t b)
{
    u64_t r;
    r.lo = (a.lo - b.lo) & M32;
    r.hi = (a.hi - b.hi - (a.lo < b.lo ? 1UL : 0UL)) & M32;
    return r;
}

/* n / d, and the remainder; d is not 0. */
static u64_t divmod64(u64_t n, u64_t d, u64_t *rest)
{
    u64_t q, r;
    int i;
    q = r = u64(0, 0);
    for (i = 63; i >= 0; i--) {
        r = shl64(r, 1);
        if (i >= 32 ? (n.hi >> (i - 32)) & 1UL : (n.lo >> i) & 1UL) r.lo |= 1UL;
        if (!below64(r, d)) {
            r = sub64(r, d);
            if (i >= 32) q.hi |= 1UL << (i - 32);
            else q.lo |= 1UL << i;
        }
    }
    *rest = r;
    return q;
}

/* The nanoseconds in one of a unit: hours down to nanoseconds. */
static u64_t unit_nanos(int unit)
{
    switch (unit) {
    case 4: return u64(0x346UL, 0x30B8A000UL);      /* 3,600,000,000,000 */
    case 5: return u64(0xDUL, 0xF8475800UL);        /* 60,000,000,000 */
    case 6: return u64(0, 1000000000UL);
    case 7: return u64(0, 1000000UL);
    case 8: return u64(0, 1000UL);
    default: return u64(0, 1);
    }
}

/* nanos + n * unit's, within a signed 64-bit value; 0 past it. */
static int add_nanos(duration_t *d, u64_t n, int unit)
{
    u64_t per, sum, limit, most, rest;
    per = unit_nanos(unit);
    limit = u64(0x7FFFFFFFUL, M32);
    most = divmod64(limit, per, &rest);
    if (below64(most, n)) return 0;
    sum = add64(d->nanos, mul64(n, per));
    if (below64(limit, sum)) return 0;
    d->nanos = sum;
    return 1;
}

static int add_count(unsigned long *field, unsigned long n, unsigned long times)
{
    if (n > INT_LIMIT / times || *field > INT_LIMIT - n * times) return 0;
    *field += n * times;
    return 1;
}

/* A run of digits at t[*at] as a 64-bit magnitude; 0 for none or more. */
static int read_count(const char *t, size_t n, size_t *at, u64_t *out)
{
    size_t start;
    *out = u64(0, 0);
    start = *at;
    while (*at < n && t[*at] >= '0' && t[*at] <= '9') {
        u64_t ten;
        ten = mul64(*out, u64(0, 10));
        if (out->hi > 0x0CCCCCCCUL) return 0;
        *out = add64(ten, u64(0, (unsigned long)(t[*at] - '0')));
        (*at)++;
    }
    return *at > start;
}

static int lower_at(const char *t, size_t n, size_t at)
{
    return at < n ? (t[at] >= 'A' && t[at] <= 'Z' ? t[at] + 32 : (unsigned char)t[at]) : 0;
}

static const char *const unit_names[10] = {
    "years", "months", "weeks", "days", "hours", "minutes", "seconds", "milliseconds", "microseconds",
    "nanoseconds"
};

/* Cassandra's message when a total is past its limit. */
static int too_many(int unit, char *why)
{
    if (why)
        sprintf(why, "Invalid duration. The total number of %s must be less or equal to %s",
                unit <= 1 ? "months" : unit <= 3 ? "days" : "nanoseconds",
                unit <= 3 ? "2147483647" : "9223372036854775807");
    return 0;
}

/* One component of a duration: the count of a unit (0 years, 1 months, 2
 * weeks, 3 days, 4 hours ... 9 nanoseconds) added to d. */
static int add_unit(duration_t *d, u64_t count, int unit, char *why)
{
    int fits;
    if (unit <= 3 && count.hi) return too_many(unit, why);
    switch (unit) {
    case 0: fits = add_count(&d->months, count.lo, 12); break;
    case 1: fits = add_count(&d->months, count.lo, 1); break;
    case 2: fits = add_count(&d->days, count.lo, 7); break;
    case 3: fits = add_count(&d->days, count.lo, 1); break;
    default: fits = add_nanos(d, count, unit); break;
    }
    return fits ? 1 : too_many(unit, why);
}

/* Cassandra's message for text that is no duration: the text without its
 * sign. */
static int not_duration(const char *t, size_t n, char *why)
{
    if (why) {
        size_t k;
        k = n && t[0] == '-' ? 1 : 0;
        sprintf(why, "Unable to convert '%.*s' to a duration", (int)(n - k < 80 ? n - k : 80), t + k);
    }
    return 0;
}

/* Cassandra's forms: 1y2mo3w4d5h6m7s8ms9us10ns (each unit once, in that
 * order, µs for us too), ISO 8601's P1Y2M3DT4H5M6S and P2W, and its
 * alternative P0001-02-03T04:05:06; a leading - for a negative one; ""
 * for none, as Cassandra writes it. Cassandra's message in why (room for
 * 160, or NULL) when it is no duration. */
static int duration_read(const char *t, size_t n, duration_t *d, char *why)
{
    size_t at;
    u64_t count;
    int last, unit;
    memset(d, 0, sizeof(*d));
    at = 0;
    if (!n) return 1;
    if (at < n && t[at] == '-') {
        d->negative = 1;
        at++;
    }
    if (at >= n) return not_duration(t, n, why);
    if (lower_at(t, n, at) == 'p') {
        at++;
        if (at + 19 == n && t[at + 4] == '-' && t[at + 7] == '-' && lower_at(t, n, at + 10) == 't' &&
            t[at + 13] == ':' && t[at + 16] == ':') {
            /* P0001-02-03T04:05:06 */
            static const int places[6] = {0, 5, 8, 11, 14, 17}, widths[6] = {4, 2, 2, 2, 2, 2};
            static const int units[6] = {0, 1, 3, 4, 5, 6};
            int k;
            for (k = 0; k < 6; k++) {
                size_t from;
                from = at + (size_t)places[k];
                if (!read_count(t, from + (size_t)widths[k], &from, &count) ||
                    from != at + (size_t)places[k] + (size_t)widths[k]) return not_duration(t, n, why);
                if (!add_unit(d, count, units[k], why)) return 0;
            }
            return 1;
        }
        {
            /* P2W */
            size_t w;
            w = at;
            if (read_count(t, n, &w, &count) && lower_at(t, n, w) == 'w')
                return w + 1 == n ? add_unit(d, count, 2, why) : not_duration(t, n, why);
        }
        {
            /* P[nY][nM][nD][T[nH][nM][nS]], each part as ISO 8601's
             * pattern in Cassandra leaves it out ("P" and "PT" for none). */
            static const char date_units[3] = {'y', 'm', 'd'}, time_units[3] = {'h', 'm', 's'};
            static const int date_codes[3] = {0, 1, 3}, time_codes[3] = {4, 5, 6};
            int k;
            k = 0;
            while (at < n && lower_at(t, n, at) != 't') {
                if (!read_count(t, n, &at, &count)) return not_duration(t, n, why);
                while (k < 3 && lower_at(t, n, at) != date_units[k]) k++;
                if (k == 3) return not_duration(t, n, why);
                if (!add_unit(d, count, date_codes[k], why)) return 0;
                at++;
                k++;
            }
            if (at < n) {
                at++;
                k = 0;
                while (at < n) {
                    if (!read_count(t, n, &at, &count)) return not_duration(t, n, why);
                    while (k < 3 && lower_at(t, n, at) != time_units[k]) k++;
                    if (k == 3) return not_duration(t, n, why);
                    if (!add_unit(d, count, time_codes[k], why)) return 0;
                    at++;
                    k++;
                }
            }
            return 1;
        }
    }
    last = -1;
    while (at < n) {
        int c0, c1;
        if (!read_count(t, n, &at, &count)) return not_duration(t, n, why);
        c0 = lower_at(t, n, at);
        c1 = lower_at(t, n, at + 1);
        if (c0 == 'm' && c1 == 'o') unit = 1;
        else if (c0 == 'm' && c1 == 's') unit = 7;
        else if (c0 == 'u' && c1 == 's') unit = 8;
        else if ((unsigned char)t[at] == 0xC2 && at + 2 < n && (unsigned char)t[at + 1] == 0xB5 &&
                 lower_at(t, n, at + 2) == 's') unit = 8;
        else if (c0 == 'n' && c1 == 's') unit = 9;
        else if (c0 == 'y') unit = 0;
        else if (c0 == 'w') unit = 2;
        else if (c0 == 'd') unit = 3;
        else if (c0 == 'h') unit = 4;
        else if (c0 == 'm') unit = 5;
        else if (c0 == 's') unit = 6;
        else return not_duration(t, n, why);
        if (unit <= last && why) {
            if (unit == last) sprintf(why, "Invalid duration. The %s are specified multiple times", unit_names[unit]);
            else sprintf(why, "Invalid duration. The %s should be after %s", unit_names[last], unit_names[unit]);
        }
        if (unit <= last || !add_unit(d, count, unit, why)) return 0;
        last = unit;
        at += unit == 1 || unit == 7 || unit == 9 ? 2 : unit == 8 ? ((unsigned char)t[at] == 0xC2 ? 3 : 2) : 1;
    }
    return last >= 0 ? 1 : not_duration(t, n, why);
}

static void put_count(char *out, size_t *n, u64_t v, const char *unit)
{
    char digits[24];
    size_t k;
    k = 0;
    do {
        u64_t rest;
        v = divmod64(v, u64(0, 10), &rest);
        digits[k++] = (char)('0' + rest.lo);
    } while (v.hi || v.lo);
    while (k) out[(*n)++] = digits[--k];
    while (*unit) out[(*n)++] = *unit++;
}

/* Cassandra's text of a duration (Duration.toString): years and months,
 * days, then hours down to nanoseconds, each when not 0; "" for none.
 * Room for 80 bytes. */
static void duration_write(const duration_t *d, char *out)
{
    static const char *const units[] = {"h", "m", "s", "ms", "us", "ns"};
    size_t n;
    int k;
    u64_t rest;
    n = 0;
    if (d->negative && (d->months || d->days || d->nanos.hi || d->nanos.lo)) out[n++] = '-';
    if (d->months >= 12) put_count(out, &n, u64(0, d->months / 12), "y");
    if (d->months % 12) put_count(out, &n, u64(0, d->months % 12), "mo");
    if (d->days) put_count(out, &n, u64(0, d->days), "d");
    rest = d->nanos;
    for (k = 0; k < 6 && (rest.hi || rest.lo); k++) {
        u64_t per, count;
        per = unit_nanos(4 + k);
        if (below64(rest, per)) continue;
        count = divmod64(rest, per, &rest);
        put_count(out, &n, count, units[k]);
    }
    out[n] = '\0';
}

/* The canonical text of any duration text (room for 80); 0 when it is
 * none, with Cassandra's message in why (room for 160, or NULL). */
int db_cql_duration_canonical(const char *t, size_t n, char *out, char *why)
{
    duration_t d;
    if (!duration_read(t, n, &d, why)) return 0;
    duration_write(&d, out);
    return 1;
}

/* A duration's fields as the protocol sends them, each a signed 64-bit
 * value big-endian (two's complement). */
int db_cql_duration_fields(const char *t, size_t n, unsigned char months[8], unsigned char days[8],
                           unsigned char nanos[8])
{
    duration_t d;
    u64_t v[3];
    int k, i;
    if (!duration_read(t, n, &d, NULL)) return 0;
    v[0] = u64(0, d.months);
    v[1] = u64(0, d.days);
    v[2] = d.nanos;
    for (k = 0; k < 3; k++) {
        unsigned char *out;
        out = k == 0 ? months : k == 1 ? days : nanos;
        if (d.negative) v[k] = add64(xor64(v[k], u64(M32, M32)), u64(0, 1));
        for (i = 0; i < 4; i++) {
            out[i] = (unsigned char)((v[k].hi >> (24 - 8 * i)) & 0xFFUL);
            out[4 + i] = (unsigned char)((v[k].lo >> (24 - 8 * i)) & 0xFFUL);
        }
    }
    return 1;
}

/* The canonical text of the protocol's fields (room for 80); 0 when they
 * are of more than one sign or out of range. */
int db_cql_duration_from_fields(const unsigned char months[8], const unsigned char days[8],
                                const unsigned char nanos[8], char *out)
{
    duration_t d;
    u64_t v[3];
    int k, i, negative[3], any_negative, any_positive;
    any_negative = any_positive = 0;
    for (k = 0; k < 3; k++) {
        const unsigned char *in;
        in = k == 0 ? months : k == 1 ? days : nanos;
        v[k] = u64(0, 0);
        for (i = 0; i < 4; i++) {
            v[k].hi = (v[k].hi << 8) | in[i];
            v[k].lo = (v[k].lo << 8) | in[4 + i];
        }
        negative[k] = (v[k].hi & 0x80000000UL) != 0;
        if (negative[k]) v[k] = add64(xor64(v[k], u64(M32, M32)), u64(0, 1));
        if (negative[k]) any_negative = 1;
        else if (v[k].hi || v[k].lo) any_positive = 1;
    }
    /* One sign, and totals text can hold (as Cassandra's parser does). */
    if (any_negative && any_positive) return 0;
    if (v[0].hi || v[0].lo > INT_LIMIT || v[1].hi || v[1].lo > INT_LIMIT || (v[2].hi & 0x80000000UL)) return 0;
    d.months = v[0].lo;
    d.days = v[1].lo;
    d.nanos = v[2];
    d.negative = any_negative;
    duration_write(&d, out);
    return 1;
}


/* cql_duration(text): its canonical text. cql_duration_add(datetime,
 * duration, sign): a timestamp (or date) moved by the duration, as
 * Cassandra moves one: months on the calendar in UTC (the day kept within
 * the month), then days, then the nanoseconds as whole milliseconds; a
 * date by months and days alone. */
static db_status_t duration_op(db_stmt_t *s, const db_instruction_t *ins, int code, const db_value_t *args,
                               db_value_t *out)
{
    char text[96], why[160];
    duration_t d;
    if (args[0].type == DB_NULL || args[code == CQLF_DURATION ? 0 : 1].type == DB_NULL) return DB_OK;
    if (code == CQLF_DURATION && db_is_collection(args[0].type) && db_base_type(args[0].type) == DB_TEXT) {
        /* A list's or vector's durations, each in its one text. */
        db_value_t *items;
        size_t count, i;
        char (*texts)[96];
        db_status_t status;
        status = db_collection_unpack(s->db, &args[0], &items, &count);
        if (status != DB_OK) return status;
        texts = (char (*)[96])db_alloc(s->db, (count + 1) * sizeof(*texts));
        if (!texts) {
            db_free(s->db, items);
            return db_alloc_error(s->db);
        }
        for (i = 0; i < count && status == DB_OK; i++) {
            if (items[i].type == DB_NULL) continue;
            if (!db_cql_duration_canonical(items[i].u.basic.text.data, items[i].u.basic.text.size, texts[i], why))
                status = db_fail_state(s->db, "22007", DB_TYPE, ins->offset, why);
            else {
                items[i].u.basic.text.data = texts[i];
                items[i].u.basic.text.size = strlen(texts[i]);
            }
        }
        if (status == DB_OK) status = db_collection_build(s, ins->offset, args[0].type, items, count, out);
        db_free(s->db, texts);
        db_free(s->db, items);
        return status;
    }
    if (code == CQLF_DURATION) {
        if (db_base_type(args[0].type) != DB_TEXT) return db_fail(s->db, DB_TYPE, ins->offset, "a duration is text");
        if (!db_cql_duration_canonical(args[0].u.basic.text.data, args[0].u.basic.text.size, text, why))
            return db_fail_state(s->db, "22007", DB_TYPE, ins->offset, why);
        return text_result(s, text, strlen(text), out);
    }
    if (db_base_type(args[1].type) != DB_TEXT ||
        !duration_read(args[1].u.basic.text.data, args[1].u.basic.text.size, &d, NULL))
        return db_fail(s->db, DB_TYPE, ins->offset, "a duration is text of a duration");
    if (args[2].type == DB_INTEGER && args[2].u.basic.integer < 0) d.negative = !d.negative;
    *out = args[0];
    if (args[0].type == DB_DATE || args[0].type == DB_TIMESTAMP || args[0].type == DB_TIMESTAMP_TZ) {
        long months, days, ordinal;
        if (args[0].type == DB_DATE && (d.nanos.hi || d.nanos.lo))
            return db_fail_state(s->db, "22008", DB_RANGE, ins->offset,
                                 "The duration must have a day precision. Durations with hours, minutes, "
                                 "seconds, milliseconds, microseconds or nanoseconds cannot be added to a date");
        months = (long)d.months;
        days = (long)d.days;
        if (d.negative) {
            months = -months;
            days = -days;
        }
        if (months) {
            if (!db_add_months(out->u.temporal.day, (double)months, &ordinal))
                return db_fail_state(s->db, "22008", DB_RANGE, ins->offset, "date out of range");
            out->u.temporal.day = ordinal;
        }
        out->u.temporal.day += days;
        if (args[0].type != DB_DATE && (d.nanos.hi || d.nanos.lo)) {
            /* Whole milliseconds, toward zero; the time within its day. */
            u64_t rest, ms;
            long millis_day, ms_low, carry_days, second, micro;
            ms = divmod64(d.nanos, u64(0, 1000000UL), &rest);
            /* ms below 2^63 / 10^6, so days below 2^37: split by days. */
            carry_days = 0;
            {
                u64_t whole_days, in_day;
                whole_days = divmod64(ms, u64(0, 86400000UL), &in_day);
                carry_days = (long)whole_days.lo;
                ms_low = (long)in_day.lo;
            }
            if (d.negative) {
                carry_days = -carry_days;
                ms_low = -ms_low;
            }
            millis_day = out->u.temporal.second * 1000L + out->u.temporal.microsecond / 1000L + ms_low;
            micro = out->u.temporal.microsecond % 1000L;
            carry_days += floor_div(millis_day, 86400000L);
            millis_day -= floor_div(millis_day, 86400000L) * 86400000L;
            second = millis_day / 1000L;
            out->u.temporal.day += carry_days;
            out->u.temporal.second = second;
            out->u.temporal.microsecond = (millis_day % 1000L) * 1000L + micro;
        }
        return DB_OK;
    }
    return db_fail(s->db, DB_TYPE, ins->offset, "a duration moves a timestamp or a date");
}

/* cql_vector(v, dimension, float): a vector of the dimension, its
 * elements rounded to floats when float is TRUE; an array, a list or the
 * text [1, 2, 3]. */
static db_status_t vector_op(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_value_t *items, *rounded;
    size_t count, i;
    long dimension;
    db_status_t status;
    if (args[0].type == DB_NULL) return DB_OK;
    dimension = args[1].type == DB_INTEGER ? args[1].u.basic.integer : -1;
    items = NULL;
    count = 0;
    if (!db_is_collection(args[0].type) && db_base_type(args[0].type) == DB_TEXT) {
        /* [1, 2.5, 3] or {1, 2.5, 3}. */
        const char *t;
        size_t n, at, room;
        t = args[0].u.basic.text.data;
        n = args[0].u.basic.text.size;
        at = skip_space(t, 0, n);
        if (at >= n || (t[at] != '[' && t[at] != '{')) return db_fail(s->db, DB_TYPE, ins->offset, "a vector");
        room = 8;
        items = (db_value_t *)db_alloc(s->db, room * sizeof(*items));
        if (!items) return db_alloc_error(s->db);
        at = skip_space(t, at + 1, n);
        while (at < n && t[at] != ']' && t[at] != '}') {
            char number[64], *end;
            size_t k;
            for (k = 0; at < n && k < sizeof(number) - 1 && t[at] != ',' && t[at] != ']' && t[at] != '}'; at++)
                if (t[at] != ' ') number[k++] = t[at];
            number[k] = '\0';
            if (count == room) {
                db_value_t *grown;
                grown = (db_value_t *)db_alloc(s->db, room * 2 * sizeof(*items));
                if (!grown) {
                    db_free(s->db, items);
                    return db_alloc_error(s->db);
                }
                memcpy(grown, items, count * sizeof(*items));
                db_free(s->db, items);
                items = grown;
                room *= 2;
            }
            db_value_clear(&items[count]);
            items[count].type = DB_DOUBLE;
            items[count].u.real = strtod(number, &end);
            if (!k || *end) {
                db_free(s->db, items);
                return db_fail(s->db, DB_TYPE, ins->offset, "a vector's element is a number");
            }
            count++;
            if (at < n && t[at] == ',') at = skip_space(t, at + 1, n);
        }
        status = DB_OK;
    } else status = db_collection_unpack(s->db, &args[0], &items, &count);
    if (status != DB_OK) return status;
    if ((long)count != dimension) {
        char message[160];
        sprintf(message, "Invalid vector literal: expected %ld elements, but given %lu", dimension,
                (unsigned long)count);
        db_free(s->db, items);
        return db_fail_state(s->db, "22000", DB_TYPE, ins->offset, message);
    }
    if (args[2].type != DB_BOOLEAN) {
        /* A vector of another scalar: its array, of no nulls. */
        for (i = 0; i < count; i++)
            if (items[i].type == DB_NULL) {
                db_free(s->db, items);
                return db_fail_state(s->db, "22004", DB_TYPE, ins->offset, "a vector's element cannot be null");
            }
        status = !db_is_collection(args[0].type) ? db_fail(s->db, DB_TYPE, ins->offset, "a vector") :
                 db_collection_build(s, ins->offset, args[0].type, items, count, out);
        db_free(s->db, items);
        return status;
    }
    rounded = (db_value_t *)db_alloc(s->db, (count + 1) * sizeof(*rounded));
    if (!rounded) {
        db_free(s->db, items);
        return db_alloc_error(s->db);
    }
    for (i = 0; i < count; i++) {
        double x;
        if (items[i].type == DB_NULL) {
            db_free(s->db, items);
            db_free(s->db, rounded);
            return db_fail_state(s->db, "22004", DB_TYPE, ins->offset, "a vector's element cannot be null");
        }
        if (!db_is_numeric(items[i].type)) {
            db_free(s->db, items);
            db_free(s->db, rounded);
            return db_fail(s->db, DB_TYPE, ins->offset, "a vector's element is a number");
        }
        x = db_to_double(&items[i]);
        if (args[2].type == DB_BOOLEAN && args[2].u.basic.integer) x = (double)(float)x;
        db_value_clear(&rounded[i]);
        rounded[i].type = DB_DOUBLE;
        rounded[i].u.real = x;
    }
    status = db_collection_build(s, ins->offset, DB_ARRAY + DB_DOUBLE, rounded, count, out);
    db_free(s->db, items);
    db_free(s->db, rounded);
    return status;
}

/* ---- Cassandra 5's collection functions ---------------------------------- */

/* The members of a map's JSON object, each key's text (owned) and its
 * value's [at, end) in t; count and the arrays owned by the caller. */
typedef struct {
    char **keys;
    size_t *keys_size, *at, *end;
    size_t count;
} members_t;

static void members_free(db_t *db, members_t *m)
{
    size_t i;
    for (i = 0; m->keys && i < m->count; i++) db_free(db, m->keys[i]);
    db_free(db, m->keys);
    db_free(db, m->keys_size);
    db_free(db, m->at);
    db_free(db, m->end);
    memset(m, 0, sizeof(*m));
}

static db_status_t map_members(db_stmt_t *s, size_t offset, const char *t, size_t n, members_t *m)
{
    size_t i, room;
    memset(m, 0, sizeof(*m));
    i = skip_space(t, 0, n);
    if (i >= n || t[i] != '{') return db_fail(s->db, DB_TYPE, offset, "a map is a JSON object");
    i = skip_space(t, i + 1, n);
    room = 0;
    while (i < n && t[i] != '}') {
        char *key;
        size_t key_size, end;
        int got;
        if (m->count == room) {
            size_t grown_room;
            char **keys;
            size_t *sizes, *ats, *ends;
            grown_room = room ? room * 2 : 8;
            keys = (char **)db_alloc(s->db, grown_room * sizeof(char *));
            sizes = (size_t *)db_alloc(s->db, grown_room * sizeof(size_t));
            ats = (size_t *)db_alloc(s->db, grown_room * sizeof(size_t));
            ends = (size_t *)db_alloc(s->db, grown_room * sizeof(size_t));
            if (!keys || !sizes || !ats || !ends) {
                db_free(s->db, keys);
                db_free(s->db, sizes);
                db_free(s->db, ats);
                db_free(s->db, ends);
                members_free(s->db, m);
                return db_alloc_error(s->db);
            }
            if (m->count) {
                memcpy(keys, m->keys, m->count * sizeof(char *));
                memcpy(sizes, m->keys_size, m->count * sizeof(size_t));
                memcpy(ats, m->at, m->count * sizeof(size_t));
                memcpy(ends, m->end, m->count * sizeof(size_t));
            }
            db_free(s->db, m->keys);
            db_free(s->db, m->keys_size);
            db_free(s->db, m->at);
            db_free(s->db, m->end);
            m->keys = keys;
            m->keys_size = sizes;
            m->at = ats;
            m->end = ends;
            room = grown_room;
        }
        got = t[i] == '"' ? read_string(s->db, t, &i, n, &key, &key_size) : 0;
        if (got < 0) {
            members_free(s->db, m);
            return db_alloc_error(s->db);
        }
        i = got ? skip_space(t, i, n) : n;
        end = i < n && t[i] == ':' ? skip_value(t, skip_space(t, i + 1, n), n, 0) : 0;
        if (!got || !end) {
            if (got) db_free(s->db, key);
            members_free(s->db, m);
            return db_fail(s->db, DB_TYPE, offset, "a map is a JSON object");
        }
        m->keys[m->count] = key;
        m->keys_size[m->count] = key_size;
        m->at[m->count] = skip_space(t, i + 1, n);
        m->end[m->count] = end;
        m->count++;
        i = skip_space(t, end, n);
        if (i < n && t[i] == ',') i = skip_space(t, i + 1, n);
    }
    return DB_OK;
}

/* cql_collection_count(c): collection_count, the elements of a list or
 * set, the members of a map. */
static db_status_t collection_count(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                    db_value_t *out)
{
    size_t count;
    db_status_t status;
    if (args[0].type == DB_NULL) return DB_OK;
    if (db_is_collection(args[0].type)) {
        db_value_t *items;
        status = db_collection_unpack(s->db, &args[0], &items, &count);
        if (status != DB_OK) return status;
        db_free(s->db, items);
    } else if (db_base_type(args[0].type) == DB_TEXT) {
        members_t m;
        status = map_members(s, ins->offset, args[0].u.basic.text.data, args[0].u.basic.text.size, &m);
        if (status != DB_OK) return status;
        count = m.count;
        members_free(s->db, &m);
    } else return db_fail(s->db, DB_TYPE, ins->offset, "collection_count takes a collection");
    db_value_clear(out);
    out->type = DB_INTEGER;
    out->u.basic.integer = (long)count;
    return DB_OK;
}

/* A two's complement value cut to bits (8, 16, 32 or 64) and signed, as
 * Java's arithmetic of a byte, short, int or long leaves it. */
static u64_t wrapped(u64_t v, int bits)
{
    unsigned long low;
    if (bits == 64) return v;
    low = v.lo & (bits == 32 ? M32 : bits == 16 ? 0xFFFFUL : 0xFFUL);
    if (low & (1UL << (bits - 1))) return u64(M32, bits == 32 ? low : low | (M32 & ~((1UL << bits) - 1)));
    return u64(0, low);
}

/* cql_collection_agg(c, op, element): collection_min (op 1), _max (2),
 * _sum (3) and _avg (4) of a list's or set's elements, element their CQL
 * type. A sum and an average are of the type, as Cassandra computes them
 * with Java's arithmetic: an int's sum wraps around and its average
 * truncates, a float's adds in floats; of no elements, 0. */
static db_status_t collection_agg(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                  db_value_t *out)
{
    db_value_t *items;
    size_t count, i, used;
    long op;
    int type;
    char element[16];
    db_status_t status;
    if (args[0].type == DB_NULL) return DB_OK;
    if (!db_is_collection(args[0].type)) return db_fail(s->db, DB_TYPE, ins->offset, "a list or a set");
    op = args[1].type == DB_INTEGER ? args[1].u.basic.integer : 0;
    element[0] = '\0';
    if (db_base_type(args[2].type) == DB_TEXT && args[2].u.basic.text.size < sizeof(element)) {
        memcpy(element, args[2].u.basic.text.data, args[2].u.basic.text.size);
        element[args[2].u.basic.text.size] = '\0';
    }
    type = db_element_type(args[0].type);
    status = db_collection_unpack(s->db, &args[0], &items, &count);
    if (status != DB_OK) return status;
    db_value_clear(out);
    if (op == 1 || op == 2) {
        size_t best;
        best = count;
        for (i = 0; i < count; i++) {
            int order;
            if (items[i].type == DB_NULL) continue;
            order = best == count ? 0 : db_compare_values(&items[i], &items[best]);
            if (best == count || (op == 1 ? order < 0 : order > 0)) best = i;
        }
        if (best < count) {
            if (db_base_type(items[best].type) == DB_TEXT || db_base_type(items[best].type) == DB_BINARY) {
                status = text_result(s, items[best].u.basic.text.data, items[best].u.basic.text.size, out);
                out->type = items[best].type;
                out->u.basic.integer = items[best].u.basic.integer;
            } else *out = items[best];
        }
        db_free(s->db, items);
        return status;
    }
    for (used = 0, i = 0; i < count; i++)
        if (items[i].type != DB_NULL) items[used++] = items[i];
    if (type == DB_DOUBLE) {
        /* float adds in floats, double in doubles. */
        double sum;
        int narrow;
        narrow = !strcmp(element, "float");
        sum = 0.0;
        for (i = 0; i < used; i++) {
            sum += db_to_double(&items[i]);
            if (narrow) sum = (double)(float)sum;
        }
        if (op == 4 && used) sum /= (double)used;
        if (narrow) sum = (double)(float)sum;
        out->type = DB_DOUBLE;
        out->u.real = sum;
    } else if (type == DB_DECIMAL) {
        /* varint and decimal: exact; a varint's average toward zero. */
        db_value_t sum, n, rest;
        db_value_clear(&sum);
        sum.type = DB_INTEGER;
        sum.u.basic.integer = 0;
        for (i = 0; status == DB_OK && i < used; i++) status = db_numeric_op(s->db, OP_ADD, &sum, &items[i],
                                                                             ins->offset, &sum);
        if (status == DB_OK && op == 4 && used) {
            db_value_clear(&n);
            n.type = DB_INTEGER;
            n.u.basic.integer = (long)used;
            if (!strcmp(element, "varint")) {
                status = db_numeric_op(s->db, OP_REM, &sum, &n, ins->offset, &rest);
                if (status == DB_OK) status = db_numeric_op(s->db, OP_SUB, &sum, &rest, ins->offset, &sum);
            }
            if (status == DB_OK) status = db_numeric_op(s->db, OP_DIV, &sum, &n, ins->offset, &sum);
        }
        if (status == DB_OK) *out = sum;
    } else {
        /* tinyint, smallint, int, bigint and counter: Java's wrapping
         * sum of the width, an average truncated toward zero. */
        u64_t sum, v;
        int bits, negative;
        bits = !strcmp(element, "tinyint") ? 8 : !strcmp(element, "smallint") ? 16 :
               !strcmp(element, "int") ? 32 : 64;
        sum = u64(0, 0);
        for (i = 0; i < used; i++) {
            if (!integer64(&items[i], &v)) {
                db_free(s->db, items);
                return db_fail(s->db, DB_TYPE, ins->offset, "collection_sum and collection_avg take numbers");
            }
            sum = wrapped(add64(sum, v), bits);
        }
        if (op == 4 && used) {
            u64_t magnitude, rest;
            negative = (sum.hi & 0x80000000UL) != 0;
            magnitude = negative ? add64(xor64(sum, u64(M32, M32)), u64(0, 1)) : sum;
            magnitude = divmod64(magnitude, u64(0, (unsigned long)used), &rest);
            sum = negative ? add64(xor64(magnitude, u64(M32, M32)), u64(0, 1)) : magnitude;
        }
        if (bits == 64) bigint_value(sum, out);
        else {
            out->type = DB_INTEGER;
            out->u.basic.integer = (sum.hi & 0x80000000UL) ? -(long)(((~sum.lo) & M32) + 1) : (long)sum.lo;
        }
    }
    db_free(s->db, items);
    return status;
}

static int json_type_parts(const char *type, char *bare, char *first, char *second);
static int json_sql_type(const char *t);
static db_status_t json_from_string(db_stmt_t *s, size_t offset, const char *type, int sql, const char *t,
                                    size_t n, db_value_t *out);
static db_status_t json_scalar(db_stmt_t *s, size_t offset, const char *type, int sql, const char *t, size_t at,
                               size_t end, db_value_t *out);

/* cql_map_part(m, part, type, witness): map_keys (part 1), the set of a
 * map's keys, and map_values (2), the list of its values in their keys'
 * order, each of the map type's key or value type, as witness's type. */
static db_status_t map_part(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    char type[96], bare[96], first[96], second[96];
    const char *part_type;
    members_t m;
    db_value_t *items;
    size_t i, n;
    db_status_t status;
    if (args[0].type == DB_NULL) return DB_OK;
    if (db_base_type(args[0].type) != DB_TEXT || db_base_type(args[2].type) != DB_TEXT ||
        args[2].u.basic.text.size >= sizeof(type))
        return db_fail(s->db, DB_TYPE, ins->offset, "map_keys and map_values take a map");
    memcpy(type, args[2].u.basic.text.data, args[2].u.basic.text.size);
    type[args[2].u.basic.text.size] = '\0';
    if (json_type_parts(type, bare, first, second) != 'm')
        return db_fail(s->db, DB_TYPE, ins->offset, "map_keys and map_values take a map");
    part_type = args[1].type == DB_INTEGER && args[1].u.basic.integer == 2 ? second : first;
    status = map_members(s, ins->offset, args[0].u.basic.text.data, args[0].u.basic.text.size, &m);
    if (status != DB_OK) return status;
    n = m.count;
    items = (db_value_t *)db_alloc(s->db, (n + 1) * sizeof(*items));
    if (!items) {
        members_free(s->db, &m);
        return db_alloc_error(s->db);
    }
    for (i = 0; status == DB_OK && i < n; i++) {
        if (part_type == first)
            status = json_from_string(s, ins->offset, first, json_sql_type(first), m.keys[i], m.keys_size[i],
                                      &items[i]);
        else status = json_scalar(s, ins->offset, second, json_sql_type(second), args[0].u.basic.text.data,
                                  m.at[i], m.end[i], &items[i]);
    }
    if (status == DB_OK) {
        if (n) status = db_collection_build(s, ins->offset, ins->result_type, items, n, out);
        else db_value_clear(out);
    }
    db_free(s->db, items);
    members_free(s->db, &m);
    return status;
}

/* ---- blob conversions and masking ----------------------------------------- */

/* A decimal's or varint's value as Cassandra serializes it: (a decimal's
 * four-byte scale, then) the unscaled value's shortest two's complement,
 * big-endian. A decimal's scale is its fewest digits after the point. */
static int number_bytes(const db_value_t *v, int scaled, unsigned char *out, size_t *size)
{
    char text[DB_NUMBER_BUFFER];
    unsigned char mag[40];
    size_t n, i, k, first;
    long scale;
    int negative, seen_point;
    if (v->type != DB_DECIMAL && v->type != DB_INTEGER && v->type != DB_BIGINT) return 0;
    n = db_format_number(v, text);
    negative = n && text[0] == '-';
    /* The digits after the point, less the trailing zeros. */
    if (memchr(text, '.', n)) {
        while (n && text[n - 1] == '0') n--;
        if (n && text[n - 1] == '.') n--;
    }
    if (!scaled && memchr(text, '.', n)) return 0;
    memset(mag, 0, sizeof(mag));
    scale = 0;
    seen_point = 0;
    for (i = negative ? 1 : 0; i < n; i++) {
        unsigned carry;
        if (text[i] == '.') {
            seen_point = 1;
            continue;
        }
        if (text[i] < '0' || text[i] > '9') return 0;
        if (seen_point) scale++;
        carry = (unsigned)(text[i] - '0');
        for (k = sizeof(mag); k-- > 0;) {
            carry += mag[k] * 10U;
            mag[k] = (unsigned char)(carry & 0xFF);
            carry >>= 8;
        }
        if (carry) return 0;
    }
    if (negative) {
        unsigned carry;
        carry = 1;
        for (k = sizeof(mag); k-- > 0;) {
            carry += (unsigned char)~mag[k];
            mag[k] = (unsigned char)(carry & 0xFF);
            carry >>= 8;
        }
    }
    /* The shortest form: a leading byte that only repeats the sign goes. */
    first = 0;
    while (first + 1 < sizeof(mag) && ((mag[first] == 0 && !(mag[first + 1] & 0x80)) ||
                                       (mag[first] == 0xFF && (mag[first + 1] & 0x80))))
        first++;
    *size = 0;
    if (scaled) {
        put_be(out, u64(0, (unsigned long)scale), 4);
        *size = 4;
    }
    memcpy(out + *size, mag + first, sizeof(mag) - first);
    *size += sizeof(mag) - first;
    return 1;
}

/* The digits of a two's complement big-endian integer (n bytes, at most
 * 32), with a point scale digits from the end; 0 when it is too long. */
static int bytes_number(const unsigned char *b, size_t n, long scale, char *out)
{
    unsigned char mag[32];
    char digits[100];
    size_t k, count, i;
    int negative;
    if (!n || n > sizeof(mag) || scale < 0 || scale > 60) return 0;
    negative = (b[0] & 0x80) != 0;
    for (k = 0; k < n; k++) mag[k] = (unsigned char)(negative ? ~b[k] : b[k]);
    if (negative) {
        unsigned carry;
        carry = 1;
        for (k = n; k-- > 0;) {
            carry += mag[k];
            mag[k] = (unsigned char)(carry & 0xFF);
            carry >>= 8;
        }
    }
    count = 0;
    for (;;) {
        unsigned rest;
        int zero;
        rest = 0;
        zero = 1;
        for (k = 0; k < n; k++) {
            unsigned cur;
            cur = (rest << 8) | mag[k];
            mag[k] = (unsigned char)(cur / 10);
            rest = cur % 10;
            if (mag[k]) zero = 0;
        }
        digits[count++] = (char)('0' + rest);
        if (zero || count >= sizeof(digits) - 1) break;
    }
    while (count <= (size_t)scale) digits[count++] = '0';
    i = 0;
    if (negative) out[i++] = '-';
    while (count) {
        out[i++] = digits[--count];
        if (scale && count == (size_t)scale) out[i++] = '.';
    }
    out[i] = '\0';
    return 1;
}

/* An IPv4 or IPv6 address's text, as 4 or 16 bytes; 0 for none. */
static size_t inet_bytes(const char *t, size_t n, unsigned char *out)
{
    size_t i, groups, gap;
    unsigned long parts[8];
    int k, dots;
    for (dots = 0, i = 0; i < n; i++) if (t[i] == '.') dots++;
    if (!memchr(t, ':', n)) {
        /* a.b.c.d */
        unsigned long v;
        size_t digits;
        if (dots != 3) return 0;
        for (k = 0, v = 0, digits = 0, i = 0; i <= n; i++) {
            if (i == n || t[i] == '.') {
                if (!digits || v > 255) return 0;
                out[k++] = (unsigned char)v;
                v = 0;
                digits = 0;
            } else if (t[i] >= '0' && t[i] <= '9' && digits < 3) {
                v = v * 10 + (unsigned long)(t[i] - '0');
                digits++;
            } else return 0;
        }
        return 4;
    }
    /* Groups of hex, one :: for the zeros, perhaps a.b.c.d at the end. */
    groups = 0;
    gap = 8;
    i = 0;
    if (n >= 2 && t[0] == ':' && t[1] == ':') {
        gap = 0;
        i = 2;
    } else if (n && t[0] == ':') return 0;
    while (i < n) {
        size_t start;
        unsigned long v;
        start = i;
        v = 0;
        while (i < n && hex_digit((unsigned char)t[i]) >= 0 && i - start < 4) v = v * 16 + (unsigned long)hex_digit(
                                                                                        (unsigned char)t[i++]);
        if (i < n && t[i] == '.') {
            unsigned char four[4];
            size_t end;
            for (end = start; end < n && (t[end] == '.' || (t[end] >= '0' && t[end] <= '9')); end++) {}
            if (end != n || groups > 6 || inet_bytes(t + start, n - start, four) != 4) return 0;
            parts[groups++] = ((unsigned long)four[0] << 8) | four[1];
            parts[groups++] = ((unsigned long)four[2] << 8) | four[3];
            break;
        }
        if (i == start || groups == 8) return 0;
        parts[groups++] = v;
        if (i == n) break;
        if (t[i] != ':') return 0;
        i++;
        if (i < n && t[i] == ':') {
            if (gap != 8) return 0;
            gap = groups;
            i++;
        } else if (i == n) return 0;
    }
    if (gap == 8 ? groups != 8 : groups > 7) return 0;
    memset(out, 0, 16);
    for (k = 0; k < (int)groups; k++) {
        size_t at;
        at = (size_t)k < gap ? (size_t)k : 8 - groups + (size_t)k;
        out[2 * at] = (unsigned char)(parts[k] >> 8);
        out[2 * at + 1] = (unsigned char)(parts[k] & 0xFF);
    }
    return 16;
}

/* An address's text as inet_ntop writes it: an IPv6 address's longest
 * run of zero groups as ::, and an IPv4 address mapped (::ffff:) or kept
 * (::) in it as a.b.c.d. */
static void inet_text(const unsigned char *b, size_t n, char *out)
{
    unsigned long words[8];
    int best, best_len, cur, cur_len, i;
    size_t k;
    if (n == 4) {
        sprintf(out, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        return;
    }
    for (i = 0; i < 8; i++) words[i] = ((unsigned long)b[2 * i] << 8) | b[2 * i + 1];
    best = cur = -1;
    best_len = cur_len = 0;
    for (i = 0; i < 8; i++) {
        if (!words[i]) {
            if (cur < 0) {
                cur = i;
                cur_len = 0;
            }
            cur_len++;
            if (cur_len > best_len) {
                best = cur;
                best_len = cur_len;
            }
        } else cur = -1;
    }
    if (best_len < 2) best = -1;
    k = 0;
    for (i = 0; i < 8; i++) {
        if (best >= 0 && i >= best && i < best + best_len) {
            if (i == best) {
                out[k++] = ':';
                if (i == 0) out[k++] = ':';
            }
            continue;
        }
        if (i == 6 && best == 0 && (best_len == 6 || (best_len == 5 && words[5] == 0xFFFF))) {
            sprintf(out + k, "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
            return;
        }
        sprintf(out + k, "%lx", words[i]);
        k += strlen(out + k);
        if (i < 7) out[k++] = ':';
    }
    if (best >= 0 && best + best_len == 8 && k && out[k - 1] != ':') out[k++] = ':';
    out[k] = '\0';
}

/* A signed vint of a 64-bit two's complement value (8 big-endian bytes),
 * as Cassandra writes a duration's fields. */
static size_t put_vint(unsigned char *out, const unsigned char v[8])
{
    unsigned char z[8];
    int i, zeros, size, negative;
    negative = (v[0] & 0x80) != 0;
    for (i = 0; i < 8; i++) {
        unsigned char shifted;
        shifted = (unsigned char)(((v[i] << 1) | (i < 7 ? v[i + 1] >> 7 : 0)) & 0xFF);
        z[i] = (unsigned char)(negative ? ~shifted & 0xFF : shifted);
    }
    for (zeros = 0; zeros < 63; zeros++)
        if (z[zeros / 8] & (0x80 >> (zeros % 8))) break;
    size = (639 - zeros * 9) >> 6;
    if (size == 9) {
        out[0] = 0xFF;
        memcpy(out + 1, z, 8);
    } else {
        memcpy(out, z + 8 - size, (size_t)size);
        out[0] = (unsigned char)(out[0] | (~(0xFF >> (size - 1)) & 0xFF));
    }
    return (size_t)size;
}

static int read_vint(const unsigned char *data, size_t n, size_t *at, unsigned char v[8])
{
    unsigned char z[8];
    int extra, i, negative;
    if (*at >= n) return 0;
    for (extra = 0; extra < 8 && (data[*at] & (0x80 >> extra)); extra++) {}
    if (*at + 1 + (size_t)extra > n) return 0;
    memset(z, 0, 8);
    if (extra == 8) memcpy(z, data + *at + 1, 8);
    else {
        z[7 - extra] = (unsigned char)(data[*at] & (0xFF >> extra));
        for (i = 0; i < extra; i++) z[8 - extra + i] = data[*at + 1 + i];
    }
    *at += 1 + (size_t)extra;
    negative = z[7] & 1;
    for (i = 7; i >= 0; i--) {
        unsigned char shifted;
        shifted = (unsigned char)((z[i] >> 1) | (i > 0 ? (z[i - 1] << 7) & 0x80 : 0));
        v[i] = (unsigned char)(negative ? ~shifted & 0xFF : shifted);
    }
    return 1;
}

static db_status_t binary_result(db_stmt_t *s, const unsigned char *bytes, size_t n, db_value_t *out)
{
    db_status_t status;
    status = text_result(s, (const char *)bytes, n, out);
    if (status == DB_OK) out->type = DB_BINARY;
    return status;
}

/* A value of the CQL type as Cassandra serializes it, into buffer (room
 * for 64) or, for text, at *bytes. */
static db_status_t value_bytes(db_stmt_t *s, size_t offset, const char *type, const db_value_t *v,
                               unsigned char *buffer, const unsigned char **bytes, size_t *size)
{
    *bytes = buffer;
    if (!strcmp(type, "varint") || !strcmp(type, "decimal")) {
        if (!number_bytes(v, type[0] == 'd', buffer, size)) return db_fail(s->db, DB_TYPE, offset, "a number");
        return DB_OK;
    }
    if (!strcmp(type, "inet")) {
        if (!db_is_string(v->type) || db_is_collection(v->type) || v->u.basic.text.size > 64 ||
            !(*size = inet_bytes(v->u.basic.text.data, v->u.basic.text.size, buffer)))
            return db_fail(s->db, DB_TYPE, offset, "an inet address");
        return DB_OK;
    }
    if (!strcmp(type, "duration")) {
        unsigned char fields[3][8];
        int k;
        if (!db_is_string(v->type) || db_is_collection(v->type) ||
            !db_cql_duration_fields(v->u.basic.text.data, v->u.basic.text.size, fields[0], fields[1], fields[2]))
            return db_fail(s->db, DB_TYPE, offset, "a duration");
        *size = 0;
        for (k = 0; k < 3; k++) *size += put_vint(buffer + *size, fields[k]);
        return DB_OK;
    }
    if (!strcmp(type, "blob")) {
        if (db_base_type(v->type) != DB_BINARY && db_base_type(v->type) != DB_TEXT)
            return db_fail(s->db, DB_TYPE, offset, "a blob");
        *bytes = (const unsigned char *)v->u.basic.text.data;
        *size = v->u.basic.text.size;
        return DB_OK;
    }
    return serialize(s->db, type, strlen(type), v, buffer, bytes, size, offset);
}

/* cql_as_blob(v, type): typeAsBlob, a value's bytes as Cassandra's. */
static db_status_t as_blob(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    char type[24];
    unsigned char buffer[64];
    const unsigned char *bytes;
    size_t size;
    db_status_t status;
    if (args[0].type == DB_NULL) return DB_OK;
    if (db_base_type(args[1].type) != DB_TEXT || args[1].u.basic.text.size >= sizeof(type))
        return db_fail(s->db, DB_TYPE, ins->offset, "cql_as_blob: a CQL type");
    memcpy(type, args[1].u.basic.text.data, args[1].u.basic.text.size);
    type[args[1].u.basic.text.size] = '\0';
    status = value_bytes(s, ins->offset, type, &args[0], buffer, &bytes, &size);
    return status == DB_OK ? binary_result(s, bytes, size, out) : status;
}

static db_status_t json_cast(db_stmt_t *s, size_t offset, int type, const char *cql, const db_value_t *in,
                             db_value_t *out);

/* Text that is UTF-8, as Cassandra's text type checks it. */
static int utf8_valid(const unsigned char *t, size_t n)
{
    size_t i;
    for (i = 0; i < n;) {
        size_t more, k;
        unsigned long c;
        if (t[i] < 0x80) {
            i++;
            continue;
        }
        more = t[i] >= 0xF0 && t[i] <= 0xF4 ? 3 : t[i] >= 0xE0 && t[i] < 0xF0 ? 2 : t[i] >= 0xC2 && t[i] < 0xE0 ?
               1 : 0;
        if (!more || i + more >= n) return 0;
        c = t[i] & (0x3F >> more);
        for (k = 1; k <= more; k++) {
            if (i + k >= n || (t[i + k] & 0xC0) != 0x80) return 0;
            c = (c << 6) | (t[i + k] & 0x3F);
        }
        if ((more == 2 && (c < 0x800 || (c >= 0xD800 && c <= 0xDFFF))) || (more == 3 && (c < 0x10000 || c > 0x10FFFF)))
            return 0;
        i += more + 1;
    }
    return 1;
}

/* cql_from_blob(b, type, witness): blobAsType, the value of the type the
 * bytes serialize; Cassandra's error for bytes that are none. */
static db_status_t from_blob(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    char type[24], text[160];
    const unsigned char *b;
    size_t n;
    int ok;
    db_status_t status;
    if (args[0].type == DB_NULL) return DB_OK;
    if (db_base_type(args[1].type) != DB_TEXT || args[1].u.basic.text.size >= sizeof(type) ||
        (db_base_type(args[0].type) != DB_BINARY && db_base_type(args[0].type) != DB_TEXT))
        return db_fail(s->db, DB_TYPE, ins->offset, "cql_from_blob: a blob and a CQL type");
    memcpy(type, args[1].u.basic.text.data, args[1].u.basic.text.size);
    type[args[1].u.basic.text.size] = '\0';
    b = (const unsigned char *)args[0].u.basic.text.data;
    n = args[0].u.basic.text.size;
    db_value_clear(out);
    if (!n && strcmp(type, "text") && strcmp(type, "varchar") && strcmp(type, "ascii")) return DB_OK;
    ok = 0;
    status = DB_OK;
    if (!strcmp(type, "int") || !strcmp(type, "smallint") || !strcmp(type, "tinyint") || !strcmp(type, "bigint") ||
        !strcmp(type, "counter")) {
        size_t width, k;
        u64_t v;
        width = type[0] == 'i' ? 4 : type[0] == 's' ? 2 : type[0] == 't' ? 1 : 8;
        if (n == width) {
            v = u64((b[0] & 0x80) ? M32 : 0, (b[0] & 0x80) ? M32 : 0);
            for (k = 0; k < n; k++) {
                v.hi = ((v.hi << 8) | (v.lo >> 24)) & M32;
                v.lo = ((v.lo << 8) | b[k]) & M32;
            }
            if (width == 8) bigint_value(v, out);
            else {
                out->type = DB_INTEGER;
                out->u.basic.integer = (v.hi & 0x80000000UL) ? -(long)(((~v.lo) & M32) + 1) : (long)v.lo;
            }
            ok = 1;
        }
    } else if (!strcmp(type, "boolean")) {
        if (n == 1) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = b[0] != 0;
            ok = 1;
        }
    } else if (!strcmp(type, "float") || !strcmp(type, "double")) {
        unsigned char raw[8];
        unsigned int one;
        size_t k, width;
        int little;
        width = type[0] == 'f' ? 4 : 8;
        if (n == width) {
            one = 1;
            little = *(unsigned char *)&one == 1;
            for (k = 0; k < width; k++) raw[little ? width - 1 - k : k] = b[k];
            out->type = DB_DOUBLE;
            if (width == 4) {
                float f;
                memcpy(&f, raw, 4);
                out->u.real = f;
            } else memcpy(&out->u.real, raw, 8);
            ok = out->u.real - out->u.real == 0.0;    /* finite: SQL's doubles are */
        }
    } else if (!strcmp(type, "text") || !strcmp(type, "varchar") || !strcmp(type, "ascii")) {
        size_t k;
        ok = 1;
        if (type[0] == 'a') {
            for (k = 0; k < n; k++) if (b[k] >= 0x80) ok = 0;
        } else ok = utf8_valid(b, n);
        if (ok) status = text_result(s, (const char *)b, n, out);
    } else if (!strcmp(type, "uuid") || !strcmp(type, "timeuuid")) {
        if (n == 16 && (type[0] == 'u' || (b[6] >> 4) == 1)) {
            static const char hex[] = "0123456789abcdef";
            size_t k, j;
            for (j = 0, k = 0; k < 16; k++) {
                if (k == 4 || k == 6 || k == 8 || k == 10) text[j++] = '-';
                text[j++] = hex[b[k] >> 4];
                text[j++] = hex[b[k] & 15];
            }
            status = text_result(s, text, 36, out);
            ok = 1;
        }
    } else if (!strcmp(type, "timestamp") || !strcmp(type, "date") || !strcmp(type, "time")) {
        size_t width, k;
        double v;
        width = type[1] == 'a' ? 4 : 8;
        if (n == width) {
            int negative;
            negative = type[1] != 'a' && (b[0] & 0x80);
            for (v = 0.0, k = 0; k < n; k++) v = v * 256.0 + (double)(negative ? (unsigned char)~b[k] : b[k]);
            if (negative) v = -v - 1.0;
            if (type[1] == 'a') {
                /* Days since 1970 and 2^31. */
                out->type = DB_DATE;
                out->u.temporal.day = (long)(v - 2147483648.0) + EPOCH_DAY;
                ok = 1;
            } else if (type[1] == 'i' && type[2] == 'm' && type[4] == 's') {
                /* Milliseconds since 1970. */
                double days;
                days = v >= 0 ? (double)(long)(v / 86400000.0) : -(double)(long)((-v + 86399999.0) / 86400000.0);
                out->type = DB_TIMESTAMP_TZ;
                out->u.temporal.day = (long)days + EPOCH_DAY;
                v -= days * 86400000.0;
                out->u.temporal.second = (long)(v / 1000.0);
                out->u.temporal.microsecond = (long)(v - (double)out->u.temporal.second * 1000.0) * 1000L;
                ok = days > -3000000.0 && days < 3000000.0;
            } else if (v >= 0.0 && v < 86400.0 * 1e9) {
                /* Nanoseconds since midnight. */
                out->type = DB_TIME;
                out->u.temporal.day = 0;
                out->u.temporal.second = (long)(v / 1e9);
                out->u.temporal.microsecond = (long)((v - (double)out->u.temporal.second * 1e9) / 1000.0);
                ok = 1;
            }
        }
    } else if (!strcmp(type, "varint") || !strcmp(type, "decimal")) {
        long scale;
        scale = 0;
        if (type[0] == 'd' && n >= 5) {
            scale = (long)(((unsigned long)b[0] << 24) | ((unsigned long)b[1] << 16) | ((unsigned long)b[2] << 8) |
                           b[3]);
            b += 4;
            n -= 4;
        }
        if ((type[0] == 'v' || scale || n) && bytes_number(b, n, scale, text)) {
            db_value_t digits;
            status = text_result(s, text, strlen(text), &digits);
            if (status == DB_OK) status = json_cast(s, ins->offset, DB_DECIMAL, type, &digits, out);
            ok = 1;
        }
    } else if (!strcmp(type, "inet")) {
        if (n == 4 || n == 16) {
            inet_text(b, n, text);
            status = text_result(s, text, strlen(text), out);
            ok = 1;
        }
    } else if (!strcmp(type, "duration")) {
        unsigned char fields[3][8];
        size_t at;
        at = 0;
        if (read_vint(b, n, &at, fields[0]) && read_vint(b, n, &at, fields[1]) && read_vint(b, n, &at, fields[2]) &&
            at == n && db_cql_duration_from_fields(fields[0], fields[1], fields[2], text)) {
            status = text_result(s, text, strlen(text), out);
            ok = 1;
        }
    }
    if (status != DB_OK) return status;
    if (!ok) {
        /* Cassandra's message, the bytes in hex. */
        static const char hex[] = "0123456789abcdef";
        char message[200];
        size_t k, j;
        db_value_clear(out);
        j = (size_t)sprintf(message, "In call to function system.blobas%s, value 0x", type);
        for (k = 0; k < n && k < 32; k++) {
            message[j++] = hex[((const unsigned char *)args[0].u.basic.text.data)[k] >> 4];
            message[j++] = hex[((const unsigned char *)args[0].u.basic.text.data)[k] & 15];
        }
        sprintf(message + j, "%s is not a valid binary representation for type %s", n > 32 ? "..." : "", type);
        return db_fail_state(s->db, "22000", DB_TYPE, ins->offset, message);
    }
    return DB_OK;
}

/* cql_mask_part(value, begin, end, padding, inner): mask_inner, the
 * first begin and last end characters kept and those between replaced by
 * the padding; mask_outer (inner false), the reverse. A null begin or end
 * is 0. */
static db_status_t mask_part(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    const char *t, *pad;
    size_t n, chars, i, k, keep_front, keep_back, pad_size, room, at;
    long begin, end;
    char *masked;
    if (args[0].type == DB_NULL) return DB_OK;
    if (db_base_type(args[0].type) != DB_TEXT) return db_fail(s->db, DB_TYPE, ins->offset, "mask a text");
    begin = args[1].type == DB_INTEGER ? args[1].u.basic.integer : 0;
    end = args[2].type == DB_INTEGER ? args[2].u.basic.integer : 0;
    if (begin < 0 || end < 0) {
        char message[120];
        sprintf(message, "Function system.mask_%s requires a positive %s length, but found %ld",
                args[4].type == DB_BOOLEAN && args[4].u.basic.integer ? "inner" : "outer", begin < 0 ? "begin" : "end",
                begin < 0 ? begin : end);
        return db_fail_state(s->db, "22000", DB_RANGE, ins->offset, message);
    }
    pad = "*";
    pad_size = 1;
    if (args[3].type != DB_NULL && db_base_type(args[3].type) == DB_TEXT) {
        pad = args[3].u.basic.text.data;
        pad_size = args[3].u.basic.text.size;
        for (chars = 0, i = 0; i < pad_size; i++) if (((unsigned char)pad[i] & 0xC0) != 0x80) chars++;
        if (chars != 1)
            return db_fail_state(s->db, "22000", DB_RANGE, ins->offset,
                                 "The padding argument for function mask must be a single character");
    }
    t = args[0].u.basic.text.data;
    n = args[0].u.basic.text.size;
    for (chars = 0, i = 0; i < n; i++) if (((unsigned char)t[i] & 0xC0) != 0x80) chars++;
    if (args[4].type == DB_BOOLEAN && args[4].u.basic.integer) {
        keep_front = (size_t)begin < chars ? (size_t)begin : chars;
        keep_back = (size_t)end < chars - keep_front ? (size_t)end : chars - keep_front;
    } else {
        /* mask_outer: the first and last masked, the middle kept. */
        size_t mask_front, mask_back;
        mask_front = (size_t)begin < chars ? (size_t)begin : chars;
        mask_back = (size_t)end < chars - mask_front ? (size_t)end : chars - mask_front;
        keep_front = mask_front;
        keep_back = mask_back;
    }
    room = n + chars * pad_size + 1;
    masked = (char *)db_alloc(s->db, room);
    if (!masked) return db_alloc_error(s->db);
    for (at = 0, k = 0, i = 0; i < n;) {
        size_t len;
        int masked_here;
        len = 1;
        while (i + len < n && ((unsigned char)t[i + len] & 0xC0) == 0x80) len++;
        masked_here = args[4].type == DB_BOOLEAN && args[4].u.basic.integer ?
                      k >= keep_front && k < chars - keep_back : k < keep_front || k >= chars - keep_back;
        if (masked_here) {
            memcpy(masked + at, pad, pad_size);
            at += pad_size;
        } else {
            memcpy(masked + at, t + i, len);
            at += len;
        }
        i += len;
        k++;
    }
    {
        db_status_t status;
        status = text_result(s, masked, at, out);
        if (status == DB_OK) out->type = args[0].type;
        db_free(s->db, masked);
        return status;
    }
}

/* cql_mask_hash(bytes, algorithm): mask_hash, the digest of a value's
 * bytes by MD5, SHA-1, SHA-256 (the default), SHA-384 or SHA-512. */
static db_status_t mask_hash(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    char name[16];
    unsigned char sum[64];
    size_t i, n, size;
    const unsigned char *data;
    if (args[0].type == DB_NULL) return DB_OK;
    strcpy(name, "SHA-256");
    if (args[1].type != DB_NULL) {
        if (db_base_type(args[1].type) != DB_TEXT || args[1].u.basic.text.size >= sizeof(name))
            return db_fail_state(s->db, "22000", DB_TYPE, ins->offset, "Hash algorithm not found");
        n = args[1].u.basic.text.size;
        for (i = 0; i < n; i++) {
            int ch;
            ch = (unsigned char)args[1].u.basic.text.data[i];
            name[i] = (char)(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
        }
        name[n] = '\0';
    }
    data = (const unsigned char *)args[0].u.basic.text.data;
    size = args[0].u.basic.text.size;
    if (!strcmp(name, "MD5")) {
        db_md5_digest(data, size, sum);
        n = 16;
    } else if (!strcmp(name, "SHA-1") || !strcmp(name, "SHA1") || !strcmp(name, "SHA")) {
        db_sha1_digest(data, size, sum);
        n = 20;
    } else if (!strcmp(name, "SHA-256") || !strcmp(name, "SHA256")) {
        db_sha256_digest(data, size, sum);
        n = 32;
    } else if (!strcmp(name, "SHA-384") || !strcmp(name, "SHA384") || !strcmp(name, "SHA-512") ||
               !strcmp(name, "SHA512")) {
        n = strstr(name, "384") ? 48 : 64;
        db_sha512_digest(data, size, sum, n);
    } else {
        char message[80];
        sprintf(message, "Hash algorithm not found: %.20s", name);
        return db_fail_state(s->db, "22000", DB_TYPE, ins->offset, message);
    }
    return binary_result(s, sum, n, out);
}

/* ---- the terms of an index of elements ---------------------------------- */

/* One term: a value as a map keeps it (raw: JSON text kept as it is), a
 * key as a map keeps it, or an entry as the JSON array [key, value]; the
 * text into *term, owned. */
static db_status_t one_term(db_stmt_t *s, size_t offset, int mode, const db_value_t *v, const db_value_t *value,
                            char **term, size_t *size)
{
    db_sql_text_t b;
    char *text;
    size_t n;
    db_status_t status;
    int raw;
    raw = (mode & 4) != 0;
    mode &= 3;
    if (mode == 1) {
        if (raw && v->type == DB_TEXT) {
            *term = db_copy(s->db, v->u.basic.text.data, v->u.basic.text.size);
            *size = v->u.basic.text.size;
            return *term ? DB_OK : db_alloc_error(s->db);
        }
        return json_text(s->db, v, offset, term, size);
    }
    status = key_text(s->db, v, offset, &text, &n);
    if (status != DB_OK || mode == 2) {
        *term = status == DB_OK ? text : NULL;
        *size = n;
        return status;
    }
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    db_sql_put(&b, "[");
    put_json_string(&b, text, n);
    db_sql_put(&b, ",");
    db_free(s->db, text);
    if (raw && value->type == DB_TEXT) db_sql_add(&b, value->u.basic.text.data, value->u.basic.text.size);
    else {
        status = json_text(s->db, value, offset, &text, &n);
        if (status != DB_OK) {
            db_free(s->db, b.data);
            return status;
        }
        db_sql_add(&b, text, n);
        db_free(s->db, text);
    }
    db_sql_put(&b, "]");
    if (b.failed) {
        db_free(s->db, b.data);
        return db_alloc_error(s->db);
    }
    *term = b.data;
    *size = b.size;
    return DB_OK;
}

static db_status_t index_terms(db_stmt_t *s, const db_instruction_t *ins, int code, const db_value_t *args,
                               db_value_t *out)
{
    db_sql_text_t b;
    db_status_t status;
    char *term;
    size_t n, i;
    int mode;
    if (args[1].type != DB_INTEGER || args[1].u.basic.integer < 1 || args[1].u.basic.integer > 7)
        return db_fail(s->db, DB_TYPE, ins->offset, "an index term's mode is 1 to 7");
    mode = (int)args[1].u.basic.integer;
    if (args[0].type == DB_NULL || (code == CQLF_TERM && (mode & 3) == 3 && (ins->index < 3 ||
                                                                             args[2].type == DB_NULL)))
        return DB_OK;
    if (code == CQLF_TERM) {
        status = one_term(s, ins->offset, mode, &args[0], ins->index > 2 ? &args[2] : NULL, &term, &n);
        if (status != DB_OK) return status;
        status = text_result(s, term, n, out);
        db_free(s->db, term);
        return status;
    }
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    db_sql_put(&b, "[");
    status = DB_OK;
    if (args[0].type == DB_TEXT) {
        /* A map: its values as kept, its keys, or both. */
        entries_t e;
        memset(&e, 0, sizeof(e));
        e.db = s->db;
        status = read_object(&e, &args[0].u.basic.text, ins->offset);
        for (i = 0; status == DB_OK && i < e.count; i++) {
            if (i) db_sql_put(&b, ",");
            if ((mode & 3) == 1) {
                db_sql_text_t value;
                memset(&value, 0, sizeof(value));
                value.db = s->db;
                db_sql_add(&value, e.items[i].value, e.items[i].value_size);
                put_json_string(&b, value.data ? value.data : "", value.size);
                db_free(s->db, value.data);
            } else if ((mode & 3) == 2) put_json_string(&b, e.items[i].key, e.items[i].key_size);
            else {
                db_sql_text_t entry;
                memset(&entry, 0, sizeof(entry));
                entry.db = s->db;
                db_sql_put(&entry, "[");
                put_json_string(&entry, e.items[i].key, e.items[i].key_size);
                db_sql_put(&entry, ",");
                db_sql_add(&entry, e.items[i].value, e.items[i].value_size);
                db_sql_put(&entry, "]");
                if (entry.failed) status = db_alloc_error(s->db);
                else put_json_string(&b, entry.data, entry.size);
                db_free(s->db, entry.data);
            }
        }
        entries_free(&e);
    } else {
        /* A list's or a set's elements. */
        db_value_t *items;
        size_t count;
        items = NULL;
        count = 0;
        if ((mode & 3) != 1) status = db_fail(s->db, DB_TYPE, ins->offset, "a list or set has values only");
        else status = db_collection_unpack(s->db, &args[0], &items, &count);
        for (i = 0; status == DB_OK && i < count; i++) {
            status = one_term(s, ins->offset, mode, &items[i], NULL, &term, &n);
            if (status != DB_OK) break;
            if (i) db_sql_put(&b, ",");
            put_json_string(&b, term, n);
            db_free(s->db, term);
        }
        db_free(s->db, items);
    }
    db_sql_put(&b, "]");
    if (status == DB_OK && b.failed) status = db_alloc_error(s->db);
    if (status == DB_OK) status = text_result(s, b.data, b.size, out);
    db_free(s->db, b.data);
    return status;
}

/* ---- JSON: toJson, fromJson, SELECT JSON and INSERT JSON ----------------- */

/* A CQL type's parts, frozen<> taken off: 0 for a scalar (bare), 'l',
 * 's' or 'm' with the element type, or the key and value types. */
static int json_type_parts(const char *type, char *bare, char *first, char *second)
{
    char body[96];
    size_t n;
    const char *comma;
    n = strlen(type);
    if (n >= sizeof(body)) n = sizeof(body) - 1;
    memcpy(body, type, n);
    body[n] = '\0';
    while (!strncmp(body, "frozen<", 7) && n > 8 && body[n - 1] == '>') {
        memmove(body, body + 7, n - 8);
        n -= 8;
        body[n] = '\0';
    }
    first[0] = second[0] = '\0';
    strcpy(bare, body);
    if (n < 6 || body[n - 1] != '>') return 0;
    if (!strncmp(body, "list<", 5) || !strncmp(body, "set<", 4)) {
        size_t open;
        open = body[0] == 'l' ? 5 : 4;
        memcpy(first, body + open, n - open - 1);
        first[n - open - 1] = '\0';
        return body[0] == 'l' ? 'l' : 's';
    }
    if (!strncmp(body, "vector<", 7) && (comma = strchr(body, ',')) != NULL) {
        /* A vector reads and writes as a list of its elements. */
        memcpy(first, body + 7, (size_t)(comma - body) - 7);
        first[comma - body - 7] = '\0';
        return 'l';
    }
    if (!strncmp(body, "map<", 4) && (comma = strchr(body, ',')) != NULL) {
        memcpy(first, body + 4, (size_t)(comma - body) - 4);
        first[comma - body - 4] = '\0';
        comma++;
        while (*comma == ' ') comma++;
        memcpy(second, comma, strlen(comma) - 1);
        second[strlen(comma) - 1] = '\0';
        return 'm';
    }
    return 0;
}

static int json_type_is_string(const char *t)
{
    return !strcmp(t, "text") || !strcmp(t, "ascii") || !strcmp(t, "varchar") || !strcmp(t, "inet") ||
           !strcmp(t, "uuid") || !strcmp(t, "timeuuid") || !strcmp(t, "duration");
}

static int json_type_is_integer(const char *t)
{
    return !strcmp(t, "int") || !strcmp(t, "bigint") || !strcmp(t, "smallint") || !strcmp(t, "tinyint") ||
           !strcmp(t, "varint") || !strcmp(t, "counter");
}

#define JSON_NAME 128
/* Room for a type's text: a user type's spells its fields. */
#define DB_CQL_TYPE_ROOM 4096

/* The SQL type a scalar CQL type's values take. */
static int json_sql_type(const char *t)
{
    if (!strcmp(t, "int") || !strcmp(t, "smallint") || !strcmp(t, "tinyint")) return DB_INTEGER;
    if (!strcmp(t, "bigint") || !strcmp(t, "counter")) return DB_BIGINT;
    if (!strcmp(t, "varint") || !strcmp(t, "decimal")) return DB_DECIMAL;
    if (!strcmp(t, "float") || !strcmp(t, "double")) return DB_DOUBLE;
    if (!strcmp(t, "boolean")) return DB_BOOLEAN;
    if (!strcmp(t, "blob")) return DB_BINARY;
    if (!strcmp(t, "date")) return DB_DATE;
    if (!strcmp(t, "time")) return DB_TIME;
    if (!strcmp(t, "timestamp")) return DB_TIMESTAMP_TZ;
    return DB_TEXT;
}

/* A value CAST to the SQL type of the CQL type, with its precision. */
static db_status_t json_cast(db_stmt_t *s, size_t offset, int type, const char *cql, const db_value_t *in,
                             db_value_t *out)
{
    db_instruction_t cast;
    db_value_t from;
    from = *in;
    if (type == DB_TEXT && from.type == DB_TEXT) {
        *out = from;
        return DB_OK;
    }
    memset(&cast, 0, sizeof(cast));
    cast.op = OP_CAST;
    cast.value.type = (db_type_t)type;
    cast.offset = offset;
    if (type == DB_DECIMAL) {
        cast.value.u.cast.precision = 38;
        cast.value.u.cast.scale = (unsigned char)(strcmp(cql, "varint") ? 18 : 0);
    } else if (type == DB_INTEGER) cast.value.u.cast.smallint = (unsigned char)(cql[0] == 's' || cql[1] == 'i');
    else if (db_zoneless(type) == DB_TIMESTAMP) cast.value.u.cast.precision = 3;
    else if (db_zoneless(type) == DB_TIME) cast.value.u.cast.precision = 6;
    return db_scalar(s, &cast, &from, out);
}

/* A JSON number's text: -?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)?; 2
 * when it is an integer, 1 when it has a fraction or exponent. */
static int json_number_text(const char *t, size_t n)
{
    size_t i;
    int whole;
    i = n && t[0] == '-' ? 1 : 0;
    if (i == n || t[i] < '0' || t[i] > '9') return 0;
    if (t[i] == '0' && i + 1 < n && t[i + 1] >= '0' && t[i + 1] <= '9') return 0;
    while (i < n && t[i] >= '0' && t[i] <= '9') i++;
    whole = 2;
    if (i < n && t[i] == '.') {
        i++;
        if (i == n || t[i] < '0' || t[i] > '9') return 0;
        while (i < n && t[i] >= '0' && t[i] <= '9') i++;
        whole = 1;
    }
    if (i < n && (t[i] == 'e' || t[i] == 'E')) {
        i++;
        if (i < n && (t[i] == '+' || t[i] == '-')) i++;
        if (i == n || t[i] < '0' || t[i] > '9') return 0;
        while (i < n && t[i] >= '0' && t[i] <= '9') i++;
        whole = 1;
    }
    return i == n ? whole : 0;
}

static db_status_t json_bad(db_t *db, size_t offset, const char *type, const char *what, const char *t, size_t n)
{
    char message[200];
    sprintf(message, "Error decoding JSON value for %.40s: expected %s, got %.*s", type, what, (int)(n > 60 ? 60 : n),
            t);
    return db_fail_state(db, "22000", DB_TYPE, offset, message);
}

/* Text read as a value of a scalar CQL type: what a JSON string holds,
 * or a map's key. */
static db_status_t json_from_string(db_stmt_t *s, size_t offset, const char *type, int sql, const char *t,
                                    size_t n, db_value_t *out)
{
    db_value_t text;
    db_status_t status;
    db_value_clear(out);
    if (json_type_is_string(type)) {
        char *copy;
        size_t i;
        if (!strcmp(type, "uuid") || !strcmp(type, "timeuuid")) {
            for (i = 0; i < n; i++)
                if (i == 8 || i == 13 || i == 18 || i == 23 ? t[i] != '-' : hex_digit((unsigned char)t[i]) < 0)
                    break;
            if (n != 36 || i != 36) return json_bad(s->db, offset, type, "a UUID", t, n);
        }
        if (!strcmp(type, "duration")) {
            /* Its one text. */
            char canonical[96];
            if (!db_cql_duration_canonical(t, n, canonical, NULL))
                return json_bad(s->db, offset, type, "a duration", t, n);
            status = text_result(s, canonical, strlen(canonical), out);
            return status == DB_OK ? json_cast(s, offset, sql, type, out, out) : status;
        }
        status = text_result(s, t, n, out);
        if (status != DB_OK) return status;
        copy = (char *)out->u.basic.text.data;
        if (!strcmp(type, "uuid") || !strcmp(type, "timeuuid"))
            for (i = 0; i < n; i++) if (copy[i] >= 'A' && copy[i] <= 'Z') copy[i] = (char)(copy[i] + 32);
        return json_cast(s, offset, sql, type, out, out);
    }
    if (!strcmp(type, "blob")) {
        unsigned char *bytes;
        size_t i;
        if (n < 2 || t[0] != '0' || (t[1] != 'x' && t[1] != 'X') || n % 2)
            return json_bad(s->db, offset, type, "a blob as 0x and hexadecimal digits", t, n);
        bytes = (unsigned char *)db_text_alloc(s, n / 2);
        if (!bytes) return db_alloc_error(s->db);
        for (i = 2; i < n; i += 2) {
            int hi, lo;
            hi = hex_digit((unsigned char)t[i]);
            lo = hex_digit((unsigned char)t[i + 1]);
            if (hi < 0 || lo < 0) return json_bad(s->db, offset, type, "a blob as 0x and hexadecimal digits", t, n);
            bytes[i / 2 - 1] = (unsigned char)(hi * 16 + lo);
        }
        out->type = DB_BINARY;
        out->u.basic.text.data = (const char *)bytes;
        out->u.basic.text.size = n / 2 - 1;
        return DB_OK;
    }
    if (!strcmp(type, "boolean")) {
        if (n == 4 && (t[0] == 't' || t[0] == 'T') && (t[1] == 'r' || t[1] == 'R') && (t[2] == 'u' || t[2] == 'U') &&
            (t[3] == 'e' || t[3] == 'E')) out->u.basic.integer = 1;
        else if (!(n == 5 && (t[0] == 'f' || t[0] == 'F') && (t[1] == 'a' || t[1] == 'A') &&
                   (t[2] == 'l' || t[2] == 'L') && (t[3] == 's' || t[3] == 'S') && (t[4] == 'e' || t[4] == 'E')))
            return json_bad(s->db, offset, type, "true or false", t, n);
        out->type = DB_BOOLEAN;
        return DB_OK;
    }
    text.type = DB_TEXT;
    text.zone = 0;
    text.u.basic.integer = 0;
    text.u.basic.text.data = t;
    text.u.basic.text.size = n;
    if (json_type_is_integer(type) || !strcmp(type, "float") || !strcmp(type, "double") ||
        !strcmp(type, "decimal")) {
        int number;
        db_value_t read;
        number = json_number_text(t, n);
        if (!number || (number == 1 && json_type_is_integer(type)))
            return json_bad(s->db, offset, type, json_type_is_integer(type) ? "an integer" : "a number", t, n);
        status = db_untyped_value(s->db, &text, sql, &read, offset);
        if (status != DB_OK) return status;
        return json_cast(s, offset, sql, type, &read, out);
    }
    return json_cast(s, offset, sql, type, &text, out);
}

/* The JSON value t[at..end) as a value of a scalar CQL type. */
static db_status_t json_scalar(db_stmt_t *s, size_t offset, const char *type, int sql, const char *t, size_t at,
                               size_t end, db_value_t *out)
{
    db_value_clear(out);
    if (end - at == 4 && !memcmp(t + at, "null", 4)) return DB_OK;
    if (t[at] == '"') {
        char *text;
        size_t size, i;
        int got;
        db_status_t status;
        i = at;
        got = read_string(s->db, t, &i, end, &text, &size);
        if (got < 0) return db_alloc_error(s->db);
        if (!got || i != end) return json_bad(s->db, offset, type, "a JSON string", t + at, end - at);
        status = json_from_string(s, offset, type, sql, text, size, out);
        db_free(s->db, text);
        return status;
    }
    if (t[at] == 't' || t[at] == 'f') {
        if (strcmp(type, "boolean")) return json_bad(s->db, offset, type, "a string or a number", t + at, end - at);
        if (!(end - at == 4 && !memcmp(t + at, "true", 4)) && !(end - at == 5 && !memcmp(t + at, "false", 5)))
            return json_bad(s->db, offset, type, "true or false", t + at, end - at);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = t[at] == 't';
        return DB_OK;
    }
    if (t[at] == '-' || (t[at] >= '0' && t[at] <= '9')) {
        if (!strcmp(type, "timestamp")) {
            /* Milliseconds since the epoch. */
            long ms, days;
            char digits[24];
            if (json_number_text(t + at, end - at) != 2 || end - at > 18)
                return json_bad(s->db, offset, type, "whole milliseconds", t + at, end - at);
            memcpy(digits, t + at, end - at);
            digits[end - at] = '\0';
            ms = strtol(digits, NULL, 10);
            days = floor_div(ms, 86400000L);
            ms -= days * 86400000L;
            out->type = DB_TIMESTAMP_TZ;
            out->u.temporal.day = days + EPOCH_DAY;
            out->u.temporal.second = ms / 1000;
            out->u.temporal.microsecond = ms % 1000 * 1000;
            return json_cast(s, offset, sql, type, out, out);
        }
        if (json_type_is_integer(type) || !strcmp(type, "float") || !strcmp(type, "double") ||
            !strcmp(type, "decimal"))
            return json_from_string(s, offset, type, sql, t + at, end - at, out);
        return json_bad(s->db, offset, type, "a string", t + at, end - at);
    }
    return json_bad(s->db, offset, type, "a scalar", t + at, end - at);
}

static int compare_elements(const void *a, const void *b)
{
    return db_compare_values((const db_value_t *)a, (const db_value_t *)b);
}

/* Tuples, user types and collections holding them (below). */
static db_status_t composite_read(db_stmt_t *s, size_t offset, const char *type, size_t tn, int sql, const char *t,
                                  size_t at, size_t end, db_value_t *out, int depth);
static db_status_t composite_write(db_stmt_t *s, size_t offset, db_sql_text_t *b, const db_value_t *v,
                                   const char *type, size_t tn, int depth);

/* The JSON value t[at..end) as a value of the CQL type, sql its SQL type:
 * lists and sets from arrays, maps from objects, either also from a
 * string holding one. */
static db_status_t json_read(db_stmt_t *s, size_t offset, const char *type, int sql, const char *t, size_t at,
                             size_t end, db_value_t *out)
{
    char bare[96], first[96], second[96], *inner;
    int kind;
    db_status_t status;
    if (db_cql_type_composite(type, strlen(type))) return composite_read(s, offset, type, strlen(type), sql, t, at,
                                                                         end, out, 0);
    kind = json_type_parts(type, bare, first, second);
    if (!kind) return json_scalar(s, offset, bare, sql, t, at, end, out);
    db_value_clear(out);
    if (end - at == 4 && !memcmp(t + at, "null", 4)) return DB_OK;
    inner = NULL;
    if (t[at] == '"') {
        /* A collection as a string of JSON: read that. */
        size_t size, i;
        int got;
        i = at;
        got = read_string(s->db, t, &i, end, &inner, &size);
        if (got < 0) return db_alloc_error(s->db);
        if (!got || i != end) return json_bad(s->db, offset, type, "a JSON value", t + at, end - at);
        t = inner;
        at = skip_space(t, 0, size);
        end = size;
        while (end > at && (t[end - 1] == ' ' || t[end - 1] == '\n' || t[end - 1] == '\t' || t[end - 1] == '\r'))
            end--;
        if (at >= end || skip_value(t, at, end, 0) != end) {
            db_free(s->db, inner);
            return json_bad(s->db, offset, type, "a JSON value", t, size);
        }
    }
    if (kind == 'm') {
        entries_t e;
        size_t i;
        memset(&e, 0, sizeof(e));
        e.db = s->db;
        e.numeric = json_type_is_integer(first) || !strcmp(first, "float") || !strcmp(first, "double") ||
                    !strcmp(first, "decimal");
        status = DB_OK;
        if (t[at] != '{') status = json_bad(s->db, offset, type, "a JSON object", t + at, end - at);
        i = skip_space(t, at + 1, end);
        while (status == DB_OK && i < end && t[i] != '}') {
            char *key, *key_text_out, *value_text;
            size_t key_size, key_text_size, value_size, value_end;
            db_value_t typed_key, typed_value;
            int got;
            if (t[i] != '"') { status = json_bad(s->db, offset, type, "a JSON object", t + at, end - at); break; }
            got = read_string(s->db, t, &i, end, &key, &key_size);
            if (got <= 0) { status = got < 0 ? db_alloc_error(s->db) : json_bad(s->db, offset, type,
                                                                                 "a JSON object", t + at, end - at);
                break; }
            i = skip_space(t, i, end);
            if (i >= end || t[i] != ':') {
                db_free(s->db, key);
                status = json_bad(s->db, offset, type, "a JSON object", t + at, end - at);
                break;
            }
            i = skip_space(t, i + 1, end);
            value_end = skip_value(t, i, end, 0);
            if (!value_end) {
                db_free(s->db, key);
                status = json_bad(s->db, offset, type, "a JSON object", t + at, end - at);
                break;
            }
            status = json_from_string(s, offset, first, json_sql_type(first), key, key_size, &typed_key);
            db_free(s->db, key);
            if (status == DB_OK && value_end - i == 4 && !memcmp(t + i, "null", 4))
                status = db_fail_state(s->db, "22004", DB_TYPE, offset, "Invalid null value in map");
            if (status == DB_OK)
                status = json_scalar(s, offset, second, json_sql_type(second), t, i, value_end, &typed_value);
            if (status == DB_OK) status = key_text(s->db, &typed_key, offset, &key_text_out, &key_text_size);
            if (status == DB_OK) {
                status = json_text(s->db, &typed_value, offset, &value_text, &value_size);
                if (status != DB_OK) db_free(s->db, key_text_out);
                else status = entries_add(&e, key_text_out, key_text_size, value_text, value_size, value_text);
            }
            i = skip_space(t, value_end, end);
            if (status == DB_OK && i < end && t[i] == ',') i = skip_space(t, i + 1, end);
        }
        if (status == DB_OK) status = write_object(s, &e, out);
        entries_free(&e);
    } else {
        db_value_t *items;
        size_t count, room, i, k;
        int element;
        items = NULL;
        count = room = 0;
        element = db_element_type(sql);
        status = DB_OK;
        if (t[at] != '[') status = json_bad(s->db, offset, type, "a JSON array", t + at, end - at);
        i = skip_space(t, at + 1, end);
        while (status == DB_OK && i < end && t[i] != ']') {
            size_t value_end;
            value_end = skip_value(t, i, end, 0);
            if (!value_end) { status = json_bad(s->db, offset, type, "a JSON array", t + at, end - at); break; }
            if (value_end - i == 4 && !memcmp(t + i, "null", 4)) {
                status = db_fail_state(s->db, "22004", DB_TYPE, offset, "null is not supported inside collections");
                break;
            }
            if (count == room) {
                db_value_t *grown;
                room = room ? room * 2 : 8;
                grown = (db_value_t *)db_alloc(s->db, room * sizeof(*grown));
                if (!grown) { status = db_alloc_error(s->db); break; }
                if (count) memcpy(grown, items, count * sizeof(*grown));
                db_free(s->db, items);
                items = grown;
            }
            status = json_scalar(s, offset, first, element, t, i, value_end, &items[count]);
            if (status == DB_OK && items[count].type == DB_DOUBLE && !strcmp(first, "float") && strstr(type, "vector<"))
                items[count].u.real = (double)(float)items[count].u.real;     /* a vector's floats */
            if (status == DB_OK) count++;
            i = skip_space(t, value_end, end);
            if (status == DB_OK && i < end && t[i] == ',') i = skip_space(t, i + 1, end);
        }
        if (status == DB_OK && kind == 's' && count > 1) {
            qsort(items, count, sizeof(*items), compare_elements);
            for (i = 1, k = 1; i < count; i++)
                if (db_compare_values(&items[i], &items[k - 1])) items[k++] = items[i];
            count = k;
        }
        if (status == DB_OK) {
            if (count) status = db_collection_build(s, offset, sql, items, count, out);
            else db_value_clear(out);
        }
        db_free(s->db, items);
    }
    db_free(s->db, inner);
    return status;
}

/* A shortest decimal text that reads back as d (as a float when narrow). */
static size_t json_real(double d, int narrow, char *out)
{
    int precision;
    for (precision = narrow ? 6 : 15; precision < (narrow ? 9 : 17); precision++) {
        double back;
        sprintf(out, "%.*g", precision, d);
        back = strtod(out, NULL);
        if (narrow ? (float)back == (float)d : back == d) break;
    }
    sprintf(out, "%.*g", precision, d);
    return strlen(out);
}

/* A string as Cassandra's JSON writes it: \n, \t, \r, \b and \f short. */
static void json_out_string(db_sql_text_t *b, const char *t, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i, plain;
    db_sql_add(b, "\"", 1);
    for (i = 0, plain = 0; i < n; i++) {
        unsigned char c;
        char escape[7];
        c = (unsigned char)t[i];
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        db_sql_add(b, t + plain, i - plain);
        plain = i + 1;
        escape[0] = '\\';
        escape[2] = '\0';
        switch (c) {
        case '"': escape[1] = '"'; break;
        case '\\': escape[1] = '\\'; break;
        case '\n': escape[1] = 'n'; break;
        case '\t': escape[1] = 't'; break;
        case '\r': escape[1] = 'r'; break;
        case '\b': escape[1] = 'b'; break;
        case '\f': escape[1] = 'f'; break;
        default:
            escape[1] = 'u';
            escape[2] = '0';
            escape[3] = '0';
            escape[4] = hex[c >> 4];
            escape[5] = hex[c & 15];
            escape[6] = '\0';
        }
        db_sql_put(b, escape);
    }
    db_sql_add(b, t + plain, n - plain);
    db_sql_add(b, "\"", 1);
}

/* A value of the CQL type as Cassandra's toJson writes it, onto b. */
static db_status_t json_write(db_stmt_t *s, size_t offset, db_sql_text_t *b, const db_value_t *v, const char *type)
{
    char bare[96], first[96], second[96], buffer[96];
    int kind;
    long y, m, d;
    if (v->type == DB_NULL) {
        db_sql_put(b, "null");
        return DB_OK;
    }
    if (db_cql_type_composite(type, strlen(type))) return composite_write(s, offset, b, v, type, strlen(type), 0);
    kind = json_type_parts(type, bare, first, second);
    if ((kind == 'l' || kind == 's') && db_is_collection(v->type)) {
        db_value_t *items;
        size_t count, i;
        db_status_t status;
        status = db_collection_unpack(s->db, v, &items, &count);
        if (status != DB_OK) return status;
        db_sql_put(b, "[");
        for (i = 0; status == DB_OK && i < count; i++) {
            if (i) db_sql_put(b, ", ");
            status = json_write(s, offset, b, &items[i], first);
        }
        db_sql_put(b, "]");
        db_free(s->db, items);
        return status;
    }
    if (kind == 'm' && v->type == DB_TEXT) {
        entries_t e;
        size_t i;
        db_status_t status;
        memset(&e, 0, sizeof(e));
        e.db = s->db;
        status = read_object(&e, &v->u.basic.text, offset);
        db_sql_put(b, "{");
        for (i = 0; status == DB_OK && i < e.count; i++) {
            db_value_t typed;
            db_sql_text_t key;
            size_t value_end;
            if (i) db_sql_put(b, ", ");
            /* The key as its type writes it, in quotes when it is no string. */
            memset(&key, 0, sizeof(key));
            key.db = s->db;
            status = json_from_string(s, offset, first, json_sql_type(first), e.items[i].key,
                                      e.items[i].key_size, &typed);
            if (status == DB_OK) status = json_write(s, offset, &key, &typed, first);
            if (status == DB_OK && key.failed) status = db_alloc_error(s->db);
            if (status != DB_OK) {
                db_clear_error(s->db);
                status = DB_OK;
                json_out_string(b, e.items[i].key, e.items[i].key_size);
            } else if (key.size && key.data[0] == '"') db_sql_add(b, key.data, key.size);
            else json_out_string(b, key.data, key.size);
            db_free(s->db, key.data);
            db_sql_put(b, ": ");
            /* The value read in its type, else as it is kept. */
            value_end = e.items[i].value_size;
            status = json_scalar(s, offset, second, json_sql_type(second), e.items[i].value, 0, value_end,
                                 &typed);
            if (status == DB_OK) status = json_write(s, offset, b, &typed, second);
            else {
                db_clear_error(s->db);
                status = DB_OK;
                db_sql_add(b, e.items[i].value, e.items[i].value_size);
            }
        }
        db_sql_put(b, "}");
        entries_free(&e);
        return status;
    }
    switch (v->type) {
    case DB_TEXT:
        json_out_string(b, v->u.basic.text.data, v->u.basic.text.size);
        return DB_OK;
    case DB_BOOLEAN:
        db_sql_put(b, v->u.basic.integer ? "true" : "false");
        return DB_OK;
    case DB_INTEGER:
        sprintf(buffer, "%ld", v->u.basic.integer);
        db_sql_put(b, buffer);
        return DB_OK;
    case DB_DOUBLE:
        if (v->u.real != v->u.real || v->u.real - v->u.real != 0) db_sql_put(b, "null");
        else db_sql_add(b, buffer, json_real(v->u.real, !strcmp(bare, "float"), buffer));
        return DB_OK;
    case DB_BINARY: {
        static const char hex[] = "0123456789abcdef";
        size_t i;
        db_sql_put(b, "\"0x");
        for (i = 0; i < v->u.basic.text.size; i++) {
            char pair[2];
            pair[0] = hex[(unsigned char)v->u.basic.text.data[i] >> 4];
            pair[1] = hex[(unsigned char)v->u.basic.text.data[i] & 15];
            db_sql_add(b, pair, 2);
        }
        db_sql_put(b, "\"");
        return DB_OK;
    }
    case DB_DATE:
        db_decode_date(v->u.temporal.day, &y, &m, &d);
        sprintf(buffer, "\"%04ld-%02ld-%02ld\"", y, m, d);
        db_sql_put(b, buffer);
        return DB_OK;
    case DB_TIME:
    case DB_TIME_TZ:
        sprintf(buffer, "\"%02ld:%02ld:%02ld.%06ld000\"", v->u.temporal.second / 3600, v->u.temporal.second / 60 % 60,
                v->u.temporal.second % 60, v->u.temporal.microsecond);
        db_sql_put(b, buffer);
        return DB_OK;
    case DB_TIMESTAMP:
    case DB_TIMESTAMP_TZ:
        /* The instant in UTC, as Cassandra writes it. */
        db_decode_date(v->u.temporal.day, &y, &m, &d);
        sprintf(buffer, "\"%04ld-%02ld-%02ld %02ld:%02ld:%02ld.%03ldZ\"", y, m, d, v->u.temporal.second / 3600,
                v->u.temporal.second / 60 % 60, v->u.temporal.second % 60, v->u.temporal.microsecond / 1000);
        db_sql_put(b, buffer);
        return DB_OK;
    default:
        if (db_is_wide(v->type)) {
            size_t n;
            n = db_format_number(v, buffer);
            if (v->type == DB_DECIMAL && memchr(buffer, '.', n)) {
                /* No trailing zeros of the scale. */
                while (n && buffer[n - 1] == '0') n--;
                if (n && buffer[n - 1] == '.') n--;
            }
            db_sql_add(b, buffer, n);
            return DB_OK;
        }
        return db_fail(s->db, DB_TYPE, offset, "toJson of a value of this type");
    }
}

static db_status_t json_result(db_stmt_t *s, db_sql_text_t *b, db_status_t status, db_value_t *out)
{
    if (status == DB_OK && b->failed) status = db_alloc_error(s->db);
    if (status == DB_OK) status = text_result(s, b->data ? b->data : "", b->size, out);
    db_free(s->db, b->data);
    return status;
}

/* The JSON document args holds: its value's span, or an error. */
static db_status_t json_document(db_t *db, size_t offset, const db_value_t *doc, size_t *at, size_t *end)
{
    const char *t;
    size_t n;
    if (doc->type != DB_TEXT) return db_fail(db, DB_TYPE, offset, "JSON is text");
    t = doc->u.basic.text.data;
    n = doc->u.basic.text.size;
    *at = skip_space(t, 0, n);
    *end = *at < n ? skip_value(t, *at, n, 0) : 0;
    if (!*end || skip_space(t, *end, n) != n)
        return db_fail_state(db, "22032", DB_TYPE, offset, "could not decode the JSON string");
    return DB_OK;
}

/* Whether member key k (decoded) names the column, as INSERT JSON reads
 * names: a quoted name exactly, others in lower case. */
static int json_names(const char *k, size_t n, const char *column, size_t cn)
{
    size_t i;
    if (n >= 2 && k[0] == '"' && k[n - 1] == '"') return n - 2 == cn && !memcmp(k + 1, column, cn);
    if (n != cn) return 0;
    for (i = 0; i < n; i++) {
        int c;
        c = (unsigned char)k[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        if (c != (unsigned char)column[i]) return 0;
    }
    return 1;
}

/* The object's last member for the column: its value's span; 0 if none,
 * -1 when the document is no object, -2 out of memory. */
static int json_member(db_t *db, const char *t, size_t at, size_t end, const char *column, size_t *vat, size_t *vend)
{
    size_t i, cn;
    int found;
    cn = strlen(column);
    if (t[at] != '{') return -1;
    found = 0;
    i = skip_space(t, at + 1, end);
    while (i < end && t[i] == '"') {
        char *key;
        size_t key_size, value_end;
        int got;
        got = read_string(db, t, &i, end, &key, &key_size);
        if (got <= 0) return got < 0 ? -2 : -1;
        i = skip_space(t, i, end);
        if (i >= end || t[i] != ':') {
            db_free(db, key);
            return -1;
        }
        i = skip_space(t, i + 1, end);
        value_end = skip_value(t, i, end, 0);
        if (!value_end) {
            db_free(db, key);
            return -1;
        }
        if (json_names(key, key_size, column, cn)) {
            *vat = i;
            *vend = value_end;
            found = 1;
        }
        db_free(db, key);
        i = skip_space(t, value_end, end);
        if (i < end && t[i] == ',') i = skip_space(t, i + 1, end);
    }
    return found;
}

int db_cql_json_members(db_t *db, const char *doc, size_t size, const char *const *names, size_t count,
                        int *present, char *unknown, size_t room)
{
    size_t at, end, i, k;
    at = skip_space(doc, 0, size);
    end = at < size ? skip_value(doc, at, size, 0) : 0;
    if (!end || skip_space(doc, end, size) != size || doc[at] != '{') return -1;
    i = skip_space(doc, at + 1, end);
    while (i < end && doc[i] == '"') {
        char *key;
        size_t key_size, value_end;
        int got, known;
        got = read_string(db, doc, &i, end, &key, &key_size);
        if (got <= 0) return got < 0 ? -2 : -1;
        known = 0;
        for (k = 0; k < count; k++)
            if (json_names(key, key_size, names[k], strlen(names[k]))) {
                present[k] = 1;
                known = 1;
            }
        if (!known) {
            size_t n;
            n = key_size < room - 1 ? key_size : room - 1;
            memcpy(unknown, key, n);
            unknown[n] = '\0';
            db_free(db, key);
            return 1;
        }
        db_free(db, key);
        i = skip_space(doc, i, end);
        if (i >= end || doc[i] != ':') return -1;
        i = skip_space(doc, i + 1, end);
        value_end = skip_value(doc, i, end, 0);
        if (!value_end) return -1;
        i = skip_space(doc, value_end, end);
        if (i < end && doc[i] == ',') i = skip_space(doc, i + 1, end);
    }
    return 0;
}

static const char *json_arg_text(const db_value_t *v, char *buffer, size_t room)
{
    size_t n;
    if (v->type != DB_TEXT) return "";
    n = v->u.basic.text.size < room - 1 ? v->u.basic.text.size : room - 1;
    memcpy(buffer, v->u.basic.text.data, n);
    buffer[n] = '\0';
    return buffer;
}

/* cql_json_ids(json, names, ids): '0', then the id of each name the
 * object has a member for. */
static db_status_t json_ids(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_sql_text_t b;
    const char *names, *ids;
    size_t at, end, names_size, ids_size, from, id_from;
    db_status_t status;
    if (args[0].type == DB_NULL) return text_result(s, "0", 1, out);
    status = json_document(s->db, ins->offset, &args[0], &at, &end);
    if (status != DB_OK) return status;
    names = db_base_type(args[1].type) == DB_TEXT ? args[1].u.basic.text.data : "";
    names_size = db_base_type(args[1].type) == DB_TEXT ? args[1].u.basic.text.size : 0;
    ids = db_base_type(args[2].type) == DB_TEXT ? args[2].u.basic.text.data : "";
    ids_size = db_base_type(args[2].type) == DB_TEXT ? args[2].u.basic.text.size : 0;
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    db_sql_put(&b, "0");
    for (from = id_from = 0; from < names_size && id_from < ids_size;) {
        char name[JSON_NAME];
        size_t to, id_to, vat, vend;
        int found;
        for (to = from; to < names_size && names[to] != '\n'; to++) {}
        for (id_to = id_from; id_to < ids_size && ids[id_to] != ','; id_to++) {}
        if (to - from < sizeof(name)) {
            memcpy(name, names + from, to - from);
            name[to - from] = '\0';
            found = json_member(s->db, args[0].u.basic.text.data, at, end, name, &vat, &vend);
            if (found == -2) status = db_alloc_error(s->db);
            if (found > 0) {
                db_sql_put(&b, ",");
                db_sql_add(&b, ids + id_from, id_to - id_from);
            }
        }
        from = to + 1;
        id_from = id_to + 1;
    }
    if (status == DB_OK && b.failed) status = db_alloc_error(s->db);
    if (status == DB_OK) status = text_result(s, b.data, b.size, out);
    db_free(s->db, b.data);
    return status;
}

static db_status_t json_op(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_sql_text_t b;
    db_status_t status;
    char type[DB_CQL_TYPE_ROOM], column[JSON_NAME + 1];
    size_t at, end, vat, vend;
    int code, found;
    code = (int)ins->value.u.basic.integer;
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    switch (code) {
    case CQLF_TO_JSON:
        status = json_write(s, ins->offset, &b, &args[0], json_arg_text(&args[1], type, sizeof(type)));
        return json_result(s, &b, status, out);
    case CQLF_JSON_MEMBERS: {
        size_t i;
        status = DB_OK;
        for (i = 0; status == DB_OK && i + 2 < ins->index; i += 3) {
            if (i) db_sql_put(&b, ", ");
            if (args[i].type == DB_TEXT) json_out_string(&b, args[i].u.basic.text.data, args[i].u.basic.text.size);
            else db_sql_put(&b, "\"\"");
            db_sql_put(&b, ": ");
            status = json_write(s, ins->offset, &b, &args[i + 1], json_arg_text(&args[i + 2], type, sizeof(type)));
        }
        return json_result(s, &b, status, out);
    }
    case CQLF_FROM_JSON:
        if (args[1].type == DB_NULL) return DB_OK;
        status = json_document(s->db, ins->offset, &args[1], &at, &end);
        if (status != DB_OK) return status;
        return json_read(s, ins->offset, json_arg_text(&args[2], type, sizeof(type)), ins->result_type,
                         args[1].u.basic.text.data, at, end, out);
    case CQLF_JSON_FIELD: case CQLF_JSON_HAS: {
        /* cql_json_has(json, column); cql_json_field(typed, json, column, ...). */
        const db_value_t *doc;
        doc = code == CQLF_JSON_HAS ? &args[0] : &args[1];
        if (doc->type == DB_NULL && code == CQLF_JSON_HAS) return DB_OK;
        if (doc->type == DB_NULL) found = 0;
        else {
            status = json_document(s->db, ins->offset, doc, &at, &end);
            if (status != DB_OK) return status;
            found = json_member(s->db, doc->u.basic.text.data, at, end,
                                json_arg_text(doc + 1, column, sizeof(column)), &vat, &vend);
            if (found == -2) return db_alloc_error(s->db);
            if (found < 0)
                return db_fail_state(s->db, "22032", DB_TYPE, ins->offset, "INSERT JSON needs a JSON object");
        }
        if (code == CQLF_JSON_HAS) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = found;
            return DB_OK;
        }
    }
        status = found ? json_read(s, ins->offset, json_arg_text(&args[3], type, sizeof(type)), ins->result_type,
                                   args[1].u.basic.text.data, vat, vend, out) : DB_OK;
        if (status == DB_OK && out->type == DB_NULL && args[4].type == DB_INTEGER && args[4].u.basic.integer) {
            char message[JSON_NAME + 64];
            sprintf(message, "Invalid null value for %s key part %s",
                    args[4].u.basic.integer == 1 ? "partition" : "clustering", column);
            return db_fail_state(s->db, "22004", DB_TYPE, ins->offset, message);
        }
        return status;
    default: {
        /* CQLF_JSON_COLUMNS: every member names one of the columns. */
        const char *t, *names;
        size_t i, names_size;
        if (args[0].type == DB_NULL) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = 1;
            return DB_OK;
        }
        status = json_document(s->db, ins->offset, &args[0], &at, &end);
        if (status != DB_OK) return status;
        t = args[0].u.basic.text.data;
        if (t[at] != '{') return db_fail_state(s->db, "22032", DB_TYPE, ins->offset, "INSERT JSON needs a JSON object");
        names = args[1].type == DB_TEXT ? args[1].u.basic.text.data : "";
        names_size = args[1].type == DB_TEXT ? args[1].u.basic.text.size : 0;
        i = skip_space(t, at + 1, end);
        while (i < end && t[i] == '"') {
            char *key;
            size_t key_size, value_end, from;
            int got, known;
            got = read_string(s->db, t, &i, end, &key, &key_size);
            if (got < 0) return db_alloc_error(s->db);
            if (!got) break;
            known = 0;
            for (from = 0; from <= names_size && !known;) {
                size_t to;
                for (to = from; to < names_size && names[to] != '\n'; to++) {}
                if (to - from <= JSON_NAME) {
                    memcpy(column, names + from, to - from);
                    column[to - from] = '\0';
                    known = json_names(key, key_size, column, to - from);
                }
                from = to + 1;
            }
            if (!known) {
                char message[JSON_NAME + 96];
                sprintf(message, "JSON values map contains unrecognized column: %.*s",
                        (int)(key_size > JSON_NAME ? JSON_NAME : key_size), key);
                db_free(s->db, key);
                return db_fail_state(s->db, "42703", DB_NOT_FOUND, ins->offset, message);
            }
            db_free(s->db, key);
            i = skip_space(t, i, end);
            if (i < end && t[i] == ':') i = skip_space(t, i + 1, end);
            value_end = skip_value(t, i, end, 0);
            if (!value_end) break;
            i = skip_space(t, value_end, end);
            if (i < end && t[i] == ',') i = skip_space(t, i + 1, end);
        }
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        return DB_OK;
    }
    }
}

/* ---- tuples and user types ------------------------------------------------ */

/* A tuple's or a user type's value is kept as text: a JSON array of its
 * elements, or of its fields in their order, each as a map's value is kept
 * (strings, numbers, true and false, "0x..." for blobs, dates and times as
 * strings, collections as arrays and objects, tuples and user types as
 * arrays again), null for a null one. A user type's trailing null fields
 * are left out, so a value written before ALTER TYPE ADD reads as one
 * written after, and its fields are found by position, so a renamed field
 * keeps its values. One value has one text, so equal values compare
 * equal: every write goes through cql_compose or cql_canonical. A
 * non-frozen user type whose fields are all null is null.
 *
 *   cql_compose(type, v, ...)         the value of a tuple or user type from its elements' values
 *   cql_canonical(v, type)            v (JSON text, or a list of them) in its one form
 *   cql_part(typed, v, type, i)       element or field i (from 0), of typed's SQL type
 *   cql_part_set(v, type, i, x)       v with field i set to x, for a non-frozen user type
 *   cql_udt(v, fields)                the check of a user type's domain: v is a JSON array of at
 *                                     most as many values as fields has
 *   cql_typed(v, type)                the check of the domain of a tuple, frozen user type or
 *                                     collection of them: v's text is a JSON array (an object for
 *                                     a map); the domain's name need not spell a long type
 */

static int add_part(db_cql_type_t *out, const char *t, size_t from, size_t to)
{
    while (from < to && t[from] == ' ') from++;
    while (to > from && t[to - 1] == ' ') to--;
    if (from == to || out->count == DB_CQL_PARTS) return 0;
    out->part[out->count] = t + from;
    out->size[out->count++] = to - from;
    return 1;
}

int db_cql_type_parse(const char *t, size_t n, db_cql_type_t *out)
{
    size_t open, i, start;
    int depth;
    out->kind = out->frozen = 0;
    out->count = 0;
    while (n > 8 && !memcmp(t, "frozen<", 7) && t[n - 1] == '>') {
        t += 7;
        n -= 8;
        out->frozen = 1;
    }
    out->bare = t;
    out->bare_size = n;
    for (open = 0; open < n && t[open] != '<'; open++) {}
    if (open == n) return n > 0;
    if (t[n - 1] != '>') return 0;
    if (open == 4 && !memcmp(t, "list", 4)) out->kind = 'l';
    else if (open == 3 && !memcmp(t, "set", 3)) out->kind = 's';
    else if (open == 3 && !memcmp(t, "map", 3)) out->kind = 'm';
    else if (open == 5 && !memcmp(t, "tuple", 5)) out->kind = 't';
    else if (open == 3 && !memcmp(t, "udt", 3)) out->kind = 'u';
    else return 0;
    depth = 0;
    start = open + 1;
    for (i = open + 1; i + 1 < n; i++) {
        if (t[i] == '<') depth++;
        else if (t[i] == '>') depth--;
        else if (t[i] == ',' && !depth) {
            if (!add_part(out, t, start, i)) return 0;
            start = i + 1;
        }
    }
    if (depth || !add_part(out, t, start, n - 1)) return 0;
    if (out->kind == 'l' || out->kind == 's') return out->count == 1;
    if (out->kind == 'm') return out->count == 2;
    return out->kind == 'u' ? out->count >= 2 : 1;
}

int db_cql_type_composite(const char *type, size_t n)
{
    db_cql_type_t p, e;
    if (!db_cql_type_parse(type, n, &p)) return 0;
    if (p.kind == 't' || p.kind == 'u') return 1;
    if (p.kind != 'l' && p.kind != 's' && p.kind != 'm') return 0;
    if (!db_cql_type_parse(p.part[p.count - 1], p.size[p.count - 1], &e)) return 0;
    return e.kind == 't' || e.kind == 'u';
}

/* Element i's type: a tuple's part i, a user type's field i (from 0),
 * the field's name into *name when asked. */
static void element_type(const db_cql_type_t *p, size_t i, const char **type, size_t *tn, const char **name,
                         size_t *nn)
{
    const char *f;
    size_t n, k;
    if (p->kind != 'u') {
        *type = p->part[i];
        *tn = p->size[i];
        if (name) {
            *name = "";
            *nn = 0;
        }
        return;
    }
    f = p->part[i + 1];
    n = p->size[i + 1];
    for (k = 0; k < n && f[k] != ' '; k++) {}
    if (name) {
        *name = f;
        *nn = k;
    }
    while (k < n && f[k] == ' ') k++;
    *type = f + k;
    *tn = n - k;
}

static size_t element_count(const db_cql_type_t *p)
{
    return p->kind == 'u' ? p->count - 1 : p->count;
}

/* A scalar type's name, NUL-terminated; 0 for a longer text. */
static int scalar_name(const db_cql_type_t *p, char *out, size_t room)
{
    if (p->kind || p->bare_size >= room) return 0;
    memcpy(out, p->bare, p->bare_size);
    out[p->bare_size] = '\0';
    return 1;
}

static db_status_t composite_bad(db_t *db, size_t offset, const db_cql_type_t *p, const char *what)
{
    char message[200];
    sprintf(message, "a value of %.*s needs %s", (int)(p->bare_size > 80 ? 80 : p->bare_size), p->bare, what);
    return db_fail_state(db, "22000", DB_TYPE, offset, message);
}

static int is_null_at(const char *t, size_t at, size_t end)
{
    return end - at == 4 && !memcmp(t + at, "null", 4);
}

/* Whether what was put on b from `from` on is null. */
static int put_null(const db_sql_text_t *b, size_t from)
{
    return !b->failed && b->size - from == 4 && !memcmp(b->data + from, "null", 4);
}

/* The JSON text of a value already of its scalar type. */
static db_status_t put_scalar(db_stmt_t *s, size_t offset, const db_value_t *v, db_sql_text_t *b)
{
    char *text;
    size_t size;
    db_status_t status;
    status = json_text(s->db, v, offset, &text, &size);
    if (status != DB_OK) return status;
    db_sql_add(b, text, size);
    db_free(s->db, text);
    return DB_OK;
}

static db_status_t stored_canon(db_stmt_t *s, size_t offset, const char *type, size_t tn, const char *t, size_t at,
                                size_t end, db_sql_text_t *b, int depth);

/* The elements of a set, cast to their type, sorted, without duplicates. */
static db_status_t put_set_items(db_stmt_t *s, size_t offset, const char *name, db_value_t *items, size_t count,
                                 db_sql_text_t *b)
{
    size_t i, k;
    db_status_t status;
    int sql;
    sql = json_sql_type(name);
    for (i = 0; i < count; i++) {
        status = json_cast(s, offset, sql, name, &items[i], &items[i]);
        if (status != DB_OK) return status;
    }
    if (count > 1) {
        qsort(items, count, sizeof(*items), compare_elements);
        for (i = 1, k = 1; i < count; i++)
            if (db_compare_values(&items[i], &items[k - 1])) items[k++] = items[i];
        count = k;
    }
    db_sql_add(b, "[", 1);
    for (i = 0; i < count; i++) {
        if (i) db_sql_add(b, ", ", 2);
        status = put_scalar(s, offset, &items[i], b);
        if (status != DB_OK) return status;
    }
    db_sql_add(b, "]", 1);
    return DB_OK;
}

/* A map's object: each key read as its type, each value in its one form. */
static db_status_t canon_map(db_stmt_t *s, size_t offset, const db_cql_type_t *p, const char *t, size_t at,
                             size_t end, db_sql_text_t *b, int depth)
{
    entries_t e;
    char key_type[32];
    size_t i;
    db_status_t status;
    db_cql_type_t k;
    if (t[at] != '{') return composite_bad(s->db, offset, p, "a JSON object");
    if (!db_cql_type_parse(p->part[0], p->size[0], &k) || !scalar_name(&k, key_type, sizeof(key_type)))
        return composite_bad(s->db, offset, p, "scalar keys");
    memset(&e, 0, sizeof(e));
    e.db = s->db;
    e.numeric = json_type_is_integer(key_type) || !strcmp(key_type, "float") || !strcmp(key_type, "double") ||
                !strcmp(key_type, "decimal");
    status = DB_OK;
    i = skip_space(t, at + 1, end);
    while (status == DB_OK && i < end && t[i] != '}') {
        char *key, *key_out;
        size_t key_size, key_out_size, value_end;
        db_value_t typed;
        db_sql_text_t value;
        int got;
        if (t[i] != '"') { status = composite_bad(s->db, offset, p, "a JSON object"); break; }
        got = read_string(s->db, t, &i, end, &key, &key_size);
        if (got <= 0) { status = got < 0 ? db_alloc_error(s->db) : composite_bad(s->db, offset, p, "a JSON object");
            break; }
        i = skip_space(t, i, end);
        value_end = i < end && t[i] == ':' ? skip_value(t, skip_space(t, i + 1, end), end, 0) : 0;
        if (!value_end) {
            db_free(s->db, key);
            status = composite_bad(s->db, offset, p, "a JSON object");
            break;
        }
        i = skip_space(t, i + 1, end);
        status = json_from_string(s, offset, key_type, json_sql_type(key_type), key, key_size, &typed);
        db_free(s->db, key);
        if (status == DB_OK) status = key_text(s->db, &typed, offset, &key_out, &key_out_size);
        if (status != DB_OK) break;
        memset(&value, 0, sizeof(value));
        value.db = s->db;
        status = stored_canon(s, offset, p->part[1], p->size[1], t, i, value_end, &value, depth + 1);
        if (status == DB_OK && value.failed) status = db_alloc_error(s->db);
        if (status == DB_OK) status = entries_add(&e, key_out, key_out_size, value.data, value.size, value.data);
        else {
            db_free(s->db, key_out);
            db_free(s->db, value.data);
        }
        i = skip_space(t, value_end, end);
        if (status == DB_OK && i < end && t[i] == ',') i = skip_space(t, i + 1, end);
    }
    if (status == DB_OK) {
        db_value_t object;
        status = write_object(s, &e, &object);
        if (status == DB_OK) {
            if (object.type == DB_NULL) db_sql_put(b, "null");
            else db_sql_add(b, object.u.basic.text.data, object.u.basic.text.size);
        }
    }
    entries_free(&e);
    return status;
}

/* The JSON value t[at..end) of the type, onto b in its one form: what a
 * tuple or user type keeps for an element. */
static db_status_t stored_canon(db_stmt_t *s, size_t offset, const char *type, size_t tn, const char *t, size_t at,
                                size_t end, db_sql_text_t *b, int depth)
{
    db_cql_type_t p;
    char name[32];
    db_status_t status;
    size_t i, k, begin, mark;
    if (!db_cql_type_parse(type, tn, &p)) return db_fail(s->db, DB_TYPE, offset, "an unknown CQL type");
    if (depth > 16) return composite_bad(s->db, offset, &p, "fewer levels");
    if (is_null_at(t, at, end)) {
        db_sql_put(b, "null");
        return DB_OK;
    }
    if (!p.kind) {
        db_value_t v;
        if (!scalar_name(&p, name, sizeof(name))) return composite_bad(s->db, offset, &p, "a known type");
        status = json_scalar(s, offset, name, json_sql_type(name), t, at, end, &v);
        if (status != DB_OK) return status;
        return put_scalar(s, offset, &v, b);
    }
    if (p.kind == 'm') return canon_map(s, offset, &p, t, at, end, b, depth);
    if (t[at] != '[') return composite_bad(s->db, offset, &p, "a JSON array");
    begin = b->size;
    if (p.kind == 's') {
        db_cql_type_t e;
        db_value_t *items;
        size_t count, room;
        if (!db_cql_type_parse(p.part[0], p.size[0], &e) || !scalar_name(&e, name, sizeof(name)))
            return composite_bad(s->db, offset, &p, "scalar elements");
        items = NULL;
        count = room = 0;
        status = DB_OK;
        for (i = skip_space(t, at + 1, end); status == DB_OK && i < end && t[i] != ']';) {
            size_t value_end;
            value_end = skip_value(t, i, end, 0);
            if (!value_end) { status = composite_bad(s->db, offset, &p, "a JSON array"); break; }
            if (is_null_at(t, i, value_end)) {
                status = db_fail_state(s->db, "22004", DB_TYPE, offset, "null is not supported inside collections");
                break;
            }
            if (count == room) {
                db_value_t *grown;
                room = room ? room * 2 : 8;
                grown = (db_value_t *)db_alloc(s->db, room * sizeof(*grown));
                if (!grown) { status = db_alloc_error(s->db); break; }
                if (count) memcpy(grown, items, count * sizeof(*grown));
                db_free(s->db, items);
                items = grown;
            }
            status = json_scalar(s, offset, name, json_sql_type(name), t, i, value_end, &items[count]);
            if (status == DB_OK) count++;
            i = skip_space(t, value_end, end);
            if (i < end && t[i] == ',') i = skip_space(t, i + 1, end);
        }
        if (status == DB_OK) {
            if (count) status = put_set_items(s, offset, name, items, count, b);
            else db_sql_put(b, "null");
        }
        db_free(s->db, items);
        return status;
    }
    db_sql_add(b, "[", 1);
    mark = b->size;
    i = skip_space(t, at + 1, end);
    for (k = 0; p.kind == 'l' || k < element_count(&p); k++) {
        const char *et;
        size_t etn, value_end, from;
        if (p.kind == 'l' && (i >= end || t[i] == ']')) break;
        if (k) db_sql_add(b, ", ", 2);
        element_type(&p, p.kind == 'l' ? 0 : k, &et, &etn, NULL, NULL);
        from = b->size;
        if (i < end && t[i] != ']') {
            value_end = skip_value(t, i, end, 0);
            if (!value_end) return composite_bad(s->db, offset, &p, "a JSON array");
            if (p.kind == 'l' && is_null_at(t, i, value_end))
                return db_fail_state(s->db, "22004", DB_TYPE, offset, "null is not supported inside collections");
            status = stored_canon(s, offset, et, etn, t, i, value_end, b, depth + 1);
            if (status != DB_OK) return status;
            i = skip_space(t, value_end, end);
            if (i < end && t[i] == ',') i = skip_space(t, i + 1, end);
        } else db_sql_put(b, "null");
        if (p.kind != 'u' || !put_null(b, from)) mark = b->size;
    }
    if (i >= end || t[i] != ']' || skip_space(t, i + 1, end) != end)
        return composite_bad(s->db, offset, &p, p.kind == 'u' ? "at most its fields" : p.kind == 't' ?
                             "as many elements as its type has" : "a JSON array");
    if (p.kind == 'l' && mark == begin + 1) {
        /* An empty list is null. */
        b->size = begin;
        db_sql_put(b, "null");
        return DB_OK;
    }
    if (p.kind == 'u') {
        b->size = mark;
        if (mark == begin + 1 && !p.frozen) {
            b->size = begin;
            db_sql_put(b, "null");
            return DB_OK;
        }
    }
    db_sql_add(b, "]", 1);
    return DB_OK;
}

/* A value of SQL onto b as an element of the type is kept. */
static db_status_t stored_of(db_stmt_t *s, size_t offset, const char *type, size_t tn, const db_value_t *v,
                             db_sql_text_t *b, int depth)
{
    db_cql_type_t p;
    char name[32];
    db_status_t status;
    if (!db_cql_type_parse(type, tn, &p)) return db_fail(s->db, DB_TYPE, offset, "an unknown CQL type");
    if (v->type == DB_NULL) {
        db_sql_put(b, "null");
        return DB_OK;
    }
    if (!p.kind) {
        db_value_t typed;
        if (!scalar_name(&p, name, sizeof(name))) return composite_bad(s->db, offset, &p, "a known type");
        status = json_cast(s, offset, json_sql_type(name), name, v, &typed);
        if (status != DB_OK) return status;
        return put_scalar(s, offset, &typed, b);
    }
    if ((p.kind == 'l' || p.kind == 's') && db_is_collection(v->type)) {
        db_cql_type_t e;
        db_value_t *items;
        size_t count, i;
        int composite;
        if (!db_cql_type_parse(p.part[0], p.size[0], &e)) return composite_bad(s->db, offset, &p, "a known type");
        composite = e.kind == 't' || e.kind == 'u';
        if (!composite && !scalar_name(&e, name, sizeof(name)))
            return composite_bad(s->db, offset, &p, "scalar elements");
        status = db_collection_unpack(s->db, v, &items, &count);
        if (status != DB_OK) return status;
        if (!count) db_sql_put(b, "null");
        else if (p.kind == 's' && !composite) status = put_set_items(s, offset, name, items, count, b);
        else {
            db_sql_add(b, "[", 1);
            for (i = 0; status == DB_OK && i < count; i++) {
                if (i) db_sql_add(b, ", ", 2);
                if (items[i].type == DB_NULL)
                    status = db_fail_state(s->db, "22004", DB_TYPE, offset, "null is not supported inside collections");
                else if (composite && items[i].type == DB_TEXT)
                    status = stored_canon(s, offset, p.part[0], p.size[0], items[i].u.basic.text.data,
                                          skip_space(items[i].u.basic.text.data, 0, items[i].u.basic.text.size),
                                          items[i].u.basic.text.size, b, depth + 1);
                else status = stored_of(s, offset, p.part[0], p.size[0], &items[i], b, depth + 1);
            }
            db_sql_add(b, "]", 1);
        }
        db_free(s->db, items);
        return status;
    }
    if (v->type != DB_TEXT) return composite_bad(s->db, offset, &p, "its JSON text");
    {
        size_t at, end;
        const char *t;
        t = v->u.basic.text.data;
        end = v->u.basic.text.size;
        at = skip_space(t, 0, end);
        while (end > at && (t[end - 1] == ' ' || t[end - 1] == '\n')) end--;
        if (at >= end) return composite_bad(s->db, offset, &p, "its JSON text");
        return stored_canon(s, offset, type, tn, t, at, end, b, depth);
    }
}

/* The stored JSON t[at..end) of the type as a value of SQL type sql
 * (DB_NULL: the type's own): what an element reads as. */
static db_status_t stored_value(db_stmt_t *s, size_t offset, const char *type, size_t tn, int sql, const char *t,
                                size_t at, size_t end, db_value_t *out)
{
    db_cql_type_t p;
    char name[96];
    db_value_clear(out);
    if (!db_cql_type_parse(type, tn, &p)) return db_fail(s->db, DB_TYPE, offset, "an unknown CQL type");
    if (is_null_at(t, at, end)) return DB_OK;
    if (!p.kind) {
        if (!scalar_name(&p, name, 32)) return composite_bad(s->db, offset, &p, "a known type");
        return json_scalar(s, offset, name, sql == DB_NULL ? json_sql_type(name) : sql, t, at, end, out);
    }
    if (p.kind == 'm' || p.kind == 't' || p.kind == 'u') return text_result(s, t + at, end - at, out);
    {
        db_cql_type_t e;
        if (!db_cql_type_parse(p.part[0], p.size[0], &e)) return composite_bad(s->db, offset, &p, "a known type");
        if (e.kind == 't' || e.kind == 'u') {
            /* A list of JSON texts. */
            db_value_t *items;
            size_t count, room, i;
            db_status_t status;
            items = NULL;
            count = room = 0;
            status = DB_OK;
            if (t[at] != '[') return composite_bad(s->db, offset, &p, "a JSON array");
            for (i = skip_space(t, at + 1, end); status == DB_OK && i < end && t[i] != ']';) {
                size_t value_end;
                value_end = skip_value(t, i, end, 0);
                if (!value_end) { status = composite_bad(s->db, offset, &p, "a JSON array"); break; }
                if (count == room) {
                    db_value_t *grown;
                    room = room ? room * 2 : 8;
                    grown = (db_value_t *)db_alloc(s->db, room * sizeof(*grown));
                    if (!grown) { status = db_alloc_error(s->db); break; }
                    if (count) memcpy(grown, items, count * sizeof(*grown));
                    db_free(s->db, items);
                    items = grown;
                }
                status = text_result(s, t + i, value_end - i, &items[count]);
                if (status == DB_OK) count++;
                i = skip_space(t, value_end, end);
                if (i < end && t[i] == ',') i = skip_space(t, i + 1, end);
            }
            if (status == DB_OK && count)
                status = db_collection_build(s, offset, sql != DB_NULL ? sql :
                                             (p.kind == 'l' ? DB_ARRAY : DB_MULTISET) + DB_TEXT, items, count, out);
            db_free(s->db, items);
            return status;
        }
        if (tn >= sizeof(name)) return composite_bad(s->db, offset, &p, "a shorter type");
        memcpy(name, type, tn);
        name[tn] = '\0';
        if (sql == DB_NULL) {
            char element[32];
            if (!scalar_name(&e, element, sizeof(element))) return composite_bad(s->db, offset, &p, "a known type");
            sql = (p.kind == 'l' ? DB_ARRAY : DB_MULTISET) + json_sql_type(element);
        }
        return json_read(s, offset, name, sql, t, at, end, out);
    }
}

/* The values of a JSON array t[at..end) one by one: [*from, *to) the
 * next, 0 past the last. */
static int next_element(const char *t, size_t end, size_t *i, size_t *from, size_t *to)
{
    size_t value_end;
    if (*i >= end || t[*i] == ']') return 0;
    value_end = skip_value(t, *i, end, 0);
    if (!value_end) return -1;
    *from = *i;
    *to = value_end;
    *i = skip_space(t, value_end, end);
    if (*i < end && t[*i] == ',') *i = skip_space(t, *i + 1, end);
    return 1;
}

/* A stored value's JSON array: t[*at..*end), the first element at *i. */
static int array_of(const db_value_t *v, const char **t, size_t *i, size_t *end)
{
    size_t n, at;
    if (v->type != DB_TEXT) return 0;
    *t = v->u.basic.text.data;
    n = v->u.basic.text.size;
    at = skip_space(*t, 0, n);
    if (at >= n || (*t)[at] != '[') return 0;
    *i = skip_space(*t, at + 1, n);
    *end = n;
    return 1;
}

static db_status_t composite_result(db_stmt_t *s, db_sql_text_t *b, db_status_t status, db_value_t *out)
{
    if (status == DB_OK && b->failed) status = db_alloc_error(s->db);
    if (status == DB_OK && !(b->size == 4 && !memcmp(b->data, "null", 4)))
        status = text_result(s, b->data ? b->data : "", b->size, out);
    db_free(s->db, b->data);
    return status;
}

static db_status_t composite_op(db_stmt_t *s, const db_instruction_t *ins, int code, const db_value_t *args,
                                db_value_t *out)
{
    db_sql_text_t b;
    db_cql_type_t p;
    const db_value_t *type;
    db_status_t status;
    size_t i, k;
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    type = code == CQLF_COMPOSE ? &args[0] : code == CQLF_PART ? &args[2] : &args[1];
    if (code == CQLF_TYPED) {
        /* cql_typed(v, type): a tuple's or user type's text is a JSON array,
         * a map's an object; the check keeps the type for cql.c. */
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        if (args[0].type == DB_TEXT && args[1].type == DB_TEXT &&
            db_cql_type_parse(args[1].u.basic.text.data, args[1].u.basic.text.size, &p)) {
            const char *t;
            size_t at, n;
            t = args[0].u.basic.text.data;
            n = args[0].u.basic.text.size;
            at = skip_space(t, 0, n);
            if (p.kind == 't' || p.kind == 'u') out->u.basic.integer = at < n && t[at] == '[';
            else if (p.kind == 'm') out->u.basic.integer = at < n && t[at] == '{';
        }
        return DB_OK;
    }
    if (code == CQLF_UDT) {
        /* cql_udt(v, fields): at most as many values as fields. */
        const char *t, *f;
        size_t end, from, to, fields, n;
        int depth, got;
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        if (args[0].type == DB_NULL) return DB_OK;
        if (!array_of(&args[0], &t, &i, &end)) {
            out->u.basic.integer = 0;
            return DB_OK;
        }
        f = args[1].type == DB_TEXT ? args[1].u.basic.text.data : "";
        n = args[1].type == DB_TEXT ? args[1].u.basic.text.size : 0;
        for (fields = 1, depth = 0, k = 0; k < n; k++) {
            if (f[k] == '<') depth++;
            else if (f[k] == '>') depth--;
            else if (f[k] == ',' && !depth) fields++;
        }
        for (k = 0; (got = next_element(t, end, &i, &from, &to)) > 0; k++) {}
        out->u.basic.integer = got == 0 && k <= fields && i < end && t[i] == ']' &&
                               skip_space(t, i + 1, end) == end;
        return DB_OK;
    }
    if (type->type != DB_TEXT || !db_cql_type_parse(type->u.basic.text.data, type->u.basic.text.size, &p))
        return db_fail(s->db, DB_TYPE, ins->offset, "a CQL function needs a known type");
    switch (code) {
    case CQLF_COMPOSE:
        if (p.kind != 't' && p.kind != 'u') return composite_bad(s->db, ins->offset, &p, "a tuple or a user type");
        db_sql_add(&b, "[", 1);
        status = DB_OK;
        {
            size_t mark, n;
            n = ins->index - 1;
            mark = b.size;
            for (k = 0; status == DB_OK && k < element_count(&p); k++) {
                const char *et;
                size_t etn, from;
                if (k) db_sql_add(&b, ", ", 2);
                element_type(&p, k, &et, &etn, NULL, NULL);
                from = b.size;
                if (k < n) status = stored_of(s, ins->offset, et, etn, &args[k + 1], &b, 0);
                else db_sql_put(&b, "null");
                if (p.kind != 'u' || !put_null(&b, from)) mark = b.size;
            }
            if (status == DB_OK && n > element_count(&p))
                status = composite_bad(s->db, ins->offset, &p, "fewer values");
            b.size = mark;
            if (p.kind == 'u' && mark == 1 && !p.frozen) b.size = 0, db_sql_put(&b, "null");
            else db_sql_add(&b, "]", 1);
        }
        return composite_result(s, &b, status, out);
    case CQLF_CANONICAL:
        if (args[0].type == DB_NULL) return DB_OK;
        if (db_is_collection(args[0].type)) {
            /* A list of tuples or user types: each element in its form. */
            db_value_t *items;
            size_t count;
            if (p.kind != 'l' && p.kind != 's') return composite_bad(s->db, ins->offset, &p, "a JSON text");
            status = db_collection_unpack(s->db, &args[0], &items, &count);
            for (i = 0; status == DB_OK && i < count; i++) {
                if (items[i].type == DB_NULL) {
                    status = db_fail_state(s->db, "22004", DB_TYPE, ins->offset,
                                           "null is not supported inside collections");
                    break;
                }
                b.size = 0;
                if (items[i].type != DB_TEXT) status = composite_bad(s->db, ins->offset, &p, "JSON texts");
                else status = stored_canon(s, ins->offset, p.part[0], p.size[0], items[i].u.basic.text.data,
                                           skip_space(items[i].u.basic.text.data, 0, items[i].u.basic.text.size),
                                           items[i].u.basic.text.size, &b, 0);
                if (status == DB_OK && b.failed) status = db_alloc_error(s->db);
                if (status == DB_OK) status = text_result(s, b.data, b.size, &items[i]);
            }
            if (status == DB_OK && count) status = db_collection_build(s, ins->offset, args[0].type, items, count, out);
            db_free(s->db, items);
            db_free(s->db, b.data);
            return status;
        }
        status = stored_of(s, ins->offset, type->u.basic.text.data, type->u.basic.text.size, &args[0], &b, 0);
        return composite_result(s, &b, status, out);
    case CQLF_PART: {
        /* cql_part(typed, v, type, i). */
        const char *t, *et;
        size_t end, from, to, etn, want;
        int got;
        if (args[1].type == DB_NULL || args[3].type != DB_INTEGER) return DB_OK;
        if (!array_of(&args[1], &t, &i, &end)) return composite_bad(s->db, ins->offset, &p, "a JSON array");
        want = (size_t)args[3].u.basic.integer;
        if (args[3].u.basic.integer < 0 || want >= element_count(&p)) return DB_OK;
        for (k = 0; (got = next_element(t, end, &i, &from, &to)) > 0 && k < want; k++) {}
        if (got <= 0) return got < 0 ? composite_bad(s->db, ins->offset, &p, "a JSON array") : DB_OK;
        element_type(&p, want, &et, &etn, NULL, NULL);
        return stored_value(s, ins->offset, et, etn, ins->result_type, t, from, to, out);
    }
    default: {
        /* cql_part_set(v, type, i, x): a non-frozen user type's field set;
         * a tuple's element (all of a tuple's kept). */
        const char *t, *et;
        size_t end, from, from_at, to, etn, want, mark;
        int got;
        if ((p.kind != 'u' && p.kind != 't') || args[2].type != DB_INTEGER || args[2].u.basic.integer < 0 ||
            (size_t)args[2].u.basic.integer >= element_count(&p))
            return composite_bad(s->db, ins->offset, &p, "a field of a user type or tuple");
        want = (size_t)args[2].u.basic.integer;
        t = "";
        end = i = 0;
        if (args[0].type != DB_NULL && !array_of(&args[0], &t, &i, &end))
            return composite_bad(s->db, ins->offset, &p, "a JSON array");
        db_sql_add(&b, "[", 1);
        mark = b.size;
        status = DB_OK;
        for (k = 0; status == DB_OK && k < element_count(&p); k++) {
            got = args[0].type == DB_NULL ? 0 : next_element(t, end, &i, &from_at, &to);
            if (got < 0) { status = composite_bad(s->db, ins->offset, &p, "a JSON array"); break; }
            if (k > want && !got && p.kind == 'u') break;
            if (k) db_sql_add(&b, ", ", 2);
            element_type(&p, k, &et, &etn, NULL, NULL);
            from = b.size;
            if (k == want) status = stored_of(s, ins->offset, et, etn, &args[3], &b, 0);
            else if (got) db_sql_add(&b, t + from_at, to - from_at);
            else db_sql_put(&b, "null");
            if (!put_null(&b, from) || p.kind == 't') mark = b.size;
        }
        b.size = mark;
        if (mark == 1 && !p.frozen) b.size = 0, db_sql_put(&b, "null");
        else db_sql_add(&b, "]", 1);
        return composite_result(s, &b, status, out);
    }
    }
}

/* The SQL type an element of the type is read as. */
static int element_sql(const char *type, size_t tn)
{
    db_cql_type_t p, e;
    char name[32];
    if (!db_cql_type_parse(type, tn, &p)) return DB_TEXT;
    if (!p.kind) return scalar_name(&p, name, sizeof(name)) ? json_sql_type(name) : DB_TEXT;
    if (p.kind != 'l' && p.kind != 's') return DB_TEXT;
    if (!db_cql_type_parse(p.part[0], p.size[0], &e) || e.kind || !scalar_name(&e, name, sizeof(name)))
        return (p.kind == 'l' ? DB_ARRAY : DB_MULTISET) + DB_TEXT;
    return (p.kind == 'l' ? DB_ARRAY : DB_MULTISET) + json_sql_type(name);
}

static db_status_t composite_write(db_stmt_t *s, size_t offset, db_sql_text_t *b, const db_value_t *v,
                                   const char *type, size_t tn, int depth);

/* toJson of a value of the type t[0..tn). */
static db_status_t write_element(db_stmt_t *s, size_t offset, db_sql_text_t *b, const db_value_t *v,
                                 const char *type, size_t tn, int depth)
{
    char name[96];
    if (db_cql_type_composite(type, tn)) return composite_write(s, offset, b, v, type, tn, depth + 1);
    if (tn >= sizeof(name)) return db_fail(s->db, DB_TYPE, offset, "toJson of a type this long");
    memcpy(name, type, tn);
    name[tn] = '\0';
    return json_write(s, offset, b, v, name);
}

/* A name as toJson writes a member's: in quotes again when it is no
 * lower-case name. */
static void json_member_name(db_sql_text_t *b, const char *name, size_t n)
{
    size_t i;
    int plain;
    plain = n > 0;
    for (i = 0; i < n; i++)
        if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') || name[i] == '_')) plain = 0;
    if (plain) {
        json_out_string(b, name, n);
        return;
    }
    db_sql_add(b, "\"\\\"", 3);
    for (i = 0; i < n; i++) {
        if (name[i] == '"') db_sql_add(b, "\\\"\\\"", 4);
        else if (name[i] == '\\') db_sql_add(b, "\\\\", 2);
        else db_sql_add(b, name + i, 1);
    }
    db_sql_add(b, "\\\"\"", 3);
}

/* toJson of a tuple, a user type, or a collection holding them. */
static db_status_t composite_write(db_stmt_t *s, size_t offset, db_sql_text_t *b, const db_value_t *v,
                                   const char *type, size_t tn, int depth)
{
    db_cql_type_t p;
    db_status_t status;
    size_t i, k;
    if (v->type == DB_NULL) {
        db_sql_put(b, "null");
        return DB_OK;
    }
    if (!db_cql_type_parse(type, tn, &p) || depth > 16) return db_fail(s->db, DB_TYPE, offset, "toJson of this type");
    if (p.kind == 't' || p.kind == 'u') {
        const char *t, *et, *name;
        size_t end, from, to, etn, nn;
        int got;
        if (!array_of(v, &t, &i, &end)) return composite_bad(s->db, offset, &p, "a JSON array");
        db_sql_add(b, p.kind == 't' ? "[" : "{", 1);
        status = DB_OK;
        for (k = 0; status == DB_OK && k < element_count(&p); k++) {
            db_value_t element;
            got = next_element(t, end, &i, &from, &to);
            if (got < 0) return composite_bad(s->db, offset, &p, "a JSON array");
            if (k) db_sql_add(b, ", ", 2);
            element_type(&p, k, &et, &etn, &name, &nn);
            if (p.kind == 'u') {
                json_member_name(b, name, nn);
                db_sql_add(b, ": ", 2);
            }
            if (!got) {
                db_sql_put(b, "null");
                continue;
            }
            status = stored_value(s, offset, et, etn, DB_NULL, t, from, to, &element);
            if (status == DB_OK) status = write_element(s, offset, b, &element, et, etn, depth);
        }
        db_sql_add(b, p.kind == 't' ? "]" : "}", 1);
        return status;
    }
    if (p.kind == 'm') {
        entries_t e;
        char key_type[32];
        db_cql_type_t kt;
        if (v->type != DB_TEXT) return composite_bad(s->db, offset, &p, "a JSON object");
        if (!db_cql_type_parse(p.part[0], p.size[0], &kt) || !scalar_name(&kt, key_type, sizeof(key_type)))
            return composite_bad(s->db, offset, &p, "scalar keys");
        memset(&e, 0, sizeof(e));
        e.db = s->db;
        status = read_object(&e, &v->u.basic.text, offset);
        db_sql_put(b, "{");
        for (i = 0; status == DB_OK && i < e.count; i++) {
            db_value_t typed, element;
            db_sql_text_t key;
            if (i) db_sql_put(b, ", ");
            memset(&key, 0, sizeof(key));
            key.db = s->db;
            status = json_from_string(s, offset, key_type, json_sql_type(key_type), e.items[i].key,
                                      e.items[i].key_size, &typed);
            if (status == DB_OK) status = json_write(s, offset, &key, &typed, key_type);
            if (status == DB_OK && key.failed) status = db_alloc_error(s->db);
            if (status == DB_OK) {
                if (key.size && key.data[0] == '"') db_sql_add(b, key.data, key.size);
                else json_out_string(b, key.data, key.size);
            }
            db_free(s->db, key.data);
            db_sql_put(b, ": ");
            if (status == DB_OK)
                status = stored_value(s, offset, p.part[1], p.size[1], DB_NULL, e.items[i].value, 0,
                                      e.items[i].value_size, &element);
            if (status == DB_OK) status = write_element(s, offset, b, &element, p.part[1], p.size[1], depth);
        }
        db_sql_put(b, "}");
        entries_free(&e);
        return status;
    }
    if ((p.kind == 'l' || p.kind == 's') && db_is_collection(v->type)) {
        db_value_t *items;
        size_t count;
        status = db_collection_unpack(s->db, v, &items, &count);
        if (status != DB_OK) return status;
        db_sql_put(b, "[");
        for (i = 0; status == DB_OK && i < count; i++) {
            if (i) db_sql_put(b, ", ");
            status = write_element(s, offset, b, &items[i], p.part[0], p.size[0], depth);
        }
        db_sql_put(b, "]");
        db_free(s->db, items);
        return status;
    }
    return composite_bad(s->db, offset, &p, "a value of its type");
}

static db_status_t composite_read(db_stmt_t *s, size_t offset, const char *type, size_t tn, int sql, const char *t,
                                  size_t at, size_t end, db_value_t *out, int depth);

/* fromJson of an element of the type t[0..tn), as its SQL value. */
static db_status_t read_element(db_stmt_t *s, size_t offset, const char *type, size_t tn, const char *t,
                                size_t at, size_t end, db_value_t *out, int depth)
{
    char name[96];
    if (db_cql_type_composite(type, tn))
        return composite_read(s, offset, type, tn, element_sql(type, tn), t, at, end, out, depth + 1);
    if (tn >= sizeof(name)) return db_fail(s->db, DB_TYPE, offset, "fromJson of a type this long");
    memcpy(name, type, tn);
    name[tn] = '\0';
    return json_read(s, offset, name, element_sql(type, tn), t, at, end, out);
}

/* Whether a JSON member's name names the field: in quotes exactly, else
 * in lower case. */
static int names_field(const char *key, size_t kn, const char *field, size_t fn)
{
    size_t i;
    if (kn >= 2 && key[0] == '"' && key[kn - 1] == '"') return kn - 2 == fn && !memcmp(key + 1, field, fn);
    if (kn != fn) return 0;
    for (i = 0; i < kn; i++) {
        int ch;
        ch = (unsigned char)key[i];
        if (ch >= 'A' && ch <= 'Z') ch += 32;
        if (ch != (unsigned char)field[i]) return 0;
    }
    return 1;
}

/* fromJson of a tuple (an array), a user type (an object by its fields'
 * names), or a collection holding them. */
static db_status_t composite_read(db_stmt_t *s, size_t offset, const char *type, size_t tn, int sql, const char *t,
                                  size_t at, size_t end, db_value_t *out, int depth)
{
    db_cql_type_t p;
    db_status_t status;
    db_sql_text_t b;
    char *inner;
    size_t i, k;
    db_value_clear(out);
    if (!db_cql_type_parse(type, tn, &p) || depth > 16) return db_fail(s->db, DB_TYPE, offset, "fromJson of this type");
    if (is_null_at(t, at, end)) return DB_OK;
    inner = NULL;
    if (t[at] == '"') {
        /* A value as a string of JSON: read that. */
        size_t size;
        int got;
        i = at;
        got = read_string(s->db, t, &i, end, &inner, &size);
        if (got < 0) return db_alloc_error(s->db);
        if (!got || i != end) return composite_bad(s->db, offset, &p, "a JSON value");
        t = inner;
        at = skip_space(t, 0, size);
        end = size;
        while (end > at && (t[end - 1] == ' ' || t[end - 1] == '\n' || t[end - 1] == '\t' || t[end - 1] == '\r'))
            end--;
        if (at >= end || skip_value(t, at, end, 0) != end) {
            db_free(s->db, inner);
            return composite_bad(s->db, offset, &p, "a JSON value");
        }
    }
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    status = DB_OK;
    if (p.kind == 't') {
        size_t from, to;
        int got;
        if (t[at] != '[') status = composite_bad(s->db, offset, &p, "a JSON array");
        i = skip_space(t, at + 1, end);
        db_sql_add(&b, "[", 1);
        for (k = 0; status == DB_OK && k < p.count; k++) {
            db_value_t element;
            const char *et;
            size_t etn;
            if (k) db_sql_add(&b, ", ", 2);
            got = next_element(t, end, &i, &from, &to);
            if (got < 0) { status = composite_bad(s->db, offset, &p, "a JSON array"); break; }
            if (!got) {
                db_sql_put(&b, "null");
                continue;
            }
            element_type(&p, k, &et, &etn, NULL, NULL);
            status = read_element(s, offset, et, etn, t, from, to, &element, depth);
            if (status == DB_OK) status = stored_of(s, offset, et, etn, &element, &b, 0);
        }
        db_sql_add(&b, "]", 1);
        if (status == DB_OK && (i >= end || t[i] != ']'))
            status = db_fail_state(s->db, "22000", DB_TYPE, offset, "Tuple contains extra items");
    } else if (p.kind == 'u') {
        /* The members by the fields' names, then the fields in order. */
        db_value_t values[DB_CQL_PARTS];
        size_t fields, mark;
        fields = element_count(&p);
        for (k = 0; k < fields; k++) db_value_clear(&values[k]);
        if (t[at] != '{') status = composite_bad(s->db, offset, &p, "a JSON object");
        i = skip_space(t, at + 1, end);
        while (status == DB_OK && i < end && t[i] != '}') {
            size_t value_end;
            const char *et, *name;
            size_t etn, nn;
            char *key;
            size_t key_size;
            int got;
            if (t[i] != '"') { status = composite_bad(s->db, offset, &p, "a JSON object"); break; }
            got = read_string(s->db, t, &i, end, &key, &key_size);
            if (got <= 0) {
                status = got < 0 ? db_alloc_error(s->db) : composite_bad(s->db, offset, &p, "a JSON object");
                break;
            }
            i = skip_space(t, i, end);
            value_end = i < end && t[i] == ':' ? skip_value(t, skip_space(t, i + 1, end), end, 0) : 0;
            if (!value_end) {
                db_free(s->db, key);
                status = composite_bad(s->db, offset, &p, "a JSON object");
                break;
            }
            i = skip_space(t, i + 1, end);
            for (k = 0; k < fields; k++) {
                element_type(&p, k, &et, &etn, &name, &nn);
                if (names_field(key, key_size, name, nn)) break;
            }
            if (k == fields) {
                char message[200];
                sprintf(message, "Unknown field '%.*s' in value of user defined type %.*s",
                        (int)(key_size > 60 ? 60 : key_size), key, (int)(p.size[0] > 60 ? 60 : p.size[0]),
                        p.part[0]);
                db_free(s->db, key);
                status = db_fail_state(s->db, "22000", DB_TYPE, offset, message);
                break;
            }
            db_free(s->db, key);
            element_type(&p, k, &et, &etn, NULL, NULL);
            status = read_element(s, offset, et, etn, t, i, value_end, &values[k], depth);
            i = skip_space(t, value_end, end);
            if (i < end && t[i] == ',') i = skip_space(t, i + 1, end);
        }
        db_sql_add(&b, "[", 1);
        mark = b.size;
        for (k = 0; status == DB_OK && k < fields; k++) {
            const char *et;
            size_t etn, from;
            if (k) db_sql_add(&b, ", ", 2);
            element_type(&p, k, &et, &etn, NULL, NULL);
            from = b.size;
            status = stored_of(s, offset, et, etn, &values[k], &b, 0);
            if (!put_null(&b, from)) mark = b.size;
        }
        b.size = mark;
        if (mark == 1 && !p.frozen) b.size = 0, db_sql_put(&b, "null");
        else db_sql_add(&b, "]", 1);
    } else if (p.kind == 'l' || p.kind == 's') {
        db_value_t *items;
        size_t count, room, from, to;
        int got;
        items = NULL;
        count = room = 0;
        if (t[at] != '[') status = composite_bad(s->db, offset, &p, "a JSON array");
        i = skip_space(t, at + 1, end);
        while (status == DB_OK && (got = next_element(t, end, &i, &from, &to)) != 0) {
            if (got < 0) { status = composite_bad(s->db, offset, &p, "a JSON array"); break; }
            if (is_null_at(t, from, to)) {
                status = db_fail_state(s->db, "22004", DB_TYPE, offset, "null is not supported inside collections");
                break;
            }
            if (count == room) {
                db_value_t *grown;
                room = room ? room * 2 : 8;
                grown = (db_value_t *)db_alloc(s->db, room * sizeof(*grown));
                if (!grown) { status = db_alloc_error(s->db); break; }
                if (count) memcpy(grown, items, count * sizeof(*grown));
                db_free(s->db, items);
                items = grown;
            }
            status = read_element(s, offset, p.part[0], p.size[0], t, from, to, &items[count], depth);
            if (status == DB_OK) count++;
        }
        if (status == DB_OK && count) status = db_collection_build(s, offset, sql, items, count, out);
        db_free(s->db, items);
        db_free(s->db, inner);
        return status;
    } else if (p.kind == 'm') {
        /* An object whose values are tuples or user types. */
        status = DB_OK;
        db_sql_add(&b, "{", 1);
        if (t[at] != '{') status = composite_bad(s->db, offset, &p, "a JSON object");
        i = skip_space(t, at + 1, end);
        k = 0;
        while (status == DB_OK && i < end && t[i] != '}') {
            size_t key_at, value_end;
            db_value_t element;
            key_at = i;
            value_end = skip_value(t, i, end, 0);
            if (!value_end || t[i] != '"') { status = composite_bad(s->db, offset, &p, "a JSON object"); break; }
            i = skip_space(t, value_end, end);
            if (i >= end || t[i] != ':') { status = composite_bad(s->db, offset, &p, "a JSON object"); break; }
            i = skip_space(t, i + 1, end);
            value_end = skip_value(t, i, end, 0);
            if (!value_end) { status = composite_bad(s->db, offset, &p, "a JSON object"); break; }
            if (is_null_at(t, i, value_end)) {
                status = db_fail_state(s->db, "22004", DB_TYPE, offset, "Invalid null value in map");
                break;
            }
            status = read_element(s, offset, p.part[1], p.size[1], t, i, value_end, &element, depth);
            if (status != DB_OK) break;
            if (k++) db_sql_add(&b, ", ", 2);
            db_sql_add(&b, t + key_at, skip_value(t, key_at, end, 0) - key_at);
            db_sql_add(&b, ": ", 2);
            status = stored_of(s, offset, p.part[1], p.size[1], &element, &b, 0);
            i = skip_space(t, value_end, end);
            if (i < end && t[i] == ',') i = skip_space(t, i + 1, end);
        }
        db_sql_add(&b, "}", 1);
        if (status == DB_OK && b.failed) status = db_alloc_error(s->db);
        if (status == DB_OK) {
            /* The keys in their type's form and order: canonical again. */
            db_sql_text_t again;
            memset(&again, 0, sizeof(again));
            again.db = s->db;
            status = canon_map(s, offset, &p, b.data, 0, b.size, &again, 0);
            db_free(s->db, b.data);
            b = again;
        }
    } else status = composite_bad(s->db, offset, &p, "a tuple or a user type");
    db_free(s->db, inner);
    return composite_result(s, &b, status, out);
}

/* ---- write times and TTLs ------------------------------------------------- */

#define TIME_ENTRY 12
#define TTL_ENTRY 8
#define MAX_TTL 630720000L         /* Cassandra's: 20 years. */
#define MAX_ENTRIES (DB_MAX_COLUMNS + 1)

/* A non-frozen collection's elements are cells of their own, each with a
 * write time and a TTL. ".cql" keeps them after its cells: an entry with
 * the id TRAILER, then a section for each collection that has them, in id
 * order: the collection's id and its element count (4 bytes each), then
 * each element's time (8 bytes), expiry (4, 0 for none) and hash (4), in
 * the order the collection keeps its elements. A section whose hashes are
 * not its collection's elements' (a SQL statement wrote the collection) is
 * not read: the elements take the collection's cell. MARK, a collection's
 * expiry in ".ttl", says that its elements may expire one by one and the
 * whole does not; any other expiry is the latest of its elements'. */
#define TRAILER 0xFFFFFFFFUL
#define MARK 0xFFFFFFFFUL
#define SECTION_HEAD 8
#define ELEMENT_ENTRY 16

typedef struct cell {
    unsigned long id;
    u64_t time;                    /* Microseconds; in ".ttl", the expiry in seconds in lo. */
} cell_t;

typedef struct cells {
    cell_t at[MAX_ENTRIES];
    size_t count;
} cells_t;

static unsigned long now_seconds(void)
{
    struct timeval now;
    if (gettimeofday(&now, NULL)) return 0;
    return (unsigned long)now.tv_sec;
}

static unsigned long get32(const unsigned char *p)
{
    return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) | ((unsigned long)p[2] << 8) | p[3];
}

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)((v >> 24) & 255UL);
    p[1] = (unsigned char)((v >> 16) & 255UL);
    p[2] = (unsigned char)((v >> 8) & 255UL);
    p[3] = (unsigned char)(v & 255UL);
}

/* The entries of a ".cql" (times) or ".ttl" value; none for NULL. */
static void read_cells(const db_value_t *v, int times, cells_t *out)
{
    const unsigned char *p;
    size_t n, size, step;
    out->count = 0;
    if (v->type != DB_BINARY && v->type != DB_TEXT) return;
    p = (const unsigned char *)v->u.basic.text.data;
    size = v->u.basic.text.size;
    step = times ? TIME_ENTRY : TTL_ENTRY;
    for (n = 0; n + step <= size && out->count < MAX_ENTRIES; n += step) {
        cell_t *c;
        if (times && get32(p + n) == TRAILER) break;
        c = &out->at[out->count++];
        c->id = get32(p + n);
        if (times) c->time = u64(get32(p + n + 4), get32(p + n + 8));
        else c->time = u64(0, get32(p + n + 4));
    }
}

static cell_t *find_cell(cells_t *c, unsigned long id)
{
    size_t i;
    for (i = 0; i < c->count; i++)
        if (c->at[i].id == id) return &c->at[i];
    return NULL;
}

static void set_cell(cells_t *c, unsigned long id, u64_t time)
{
    cell_t *found;
    found = find_cell(c, id);
    if (!found) {
        if (c->count == MAX_ENTRIES) return;
        found = &c->at[c->count++];
        found->id = id;
    }
    found->time = time;
}

static void drop_cell(cells_t *c, unsigned long id)
{
    size_t i;
    for (i = 0; i < c->count; i++)
        if (c->at[i].id == id) {
            c->at[i] = c->at[--c->count];
            return;
        }
}

static int by_id(const void *a, const void *b)
{
    unsigned long x, y;
    x = ((const cell_t *)a)->id;
    y = ((const cell_t *)b)->id;
    return x < y ? -1 : x > y;
}

/* The entries as a value, in id order, then tail (".cql"'s sections)
 * after the trailer; NULL when there are none. */
static db_status_t write_cells_tail(db_stmt_t *s, cells_t *c, int times, const unsigned char *tail, size_t tail_size,
                                    db_value_t *out)
{
    unsigned char *bytes;
    size_t i, step, size;
    out->type = DB_NULL;
    if (!c->count && !tail_size) return DB_OK;
    qsort(c->at, c->count, sizeof(cell_t), by_id);
    step = times ? TIME_ENTRY : TTL_ENTRY;
    size = c->count * step + (tail_size ? TIME_ENTRY + tail_size : 0);
    bytes = (unsigned char *)db_text_alloc(s, size + 1);
    if (!bytes) return db_alloc_error(s->db);
    for (i = 0; i < c->count; i++) {
        put32(bytes + i * step, c->at[i].id);
        if (times) {
            put32(bytes + i * step + 4, c->at[i].time.hi);
            put32(bytes + i * step + 8, c->at[i].time.lo);
        } else put32(bytes + i * step + 4, c->at[i].time.lo);
    }
    if (tail_size) {
        unsigned char *t;
        t = bytes + c->count * step;
        put32(t, TRAILER);
        put32(t + 4, 0);
        put32(t + 8, 0);
        memcpy(t + TIME_ENTRY, tail, tail_size);
    }
    bytes[size] = '\0';
    out->type = DB_BINARY;
    out->u.basic.text.data = (char *)bytes;
    out->u.basic.text.size = size;
    return DB_OK;
}

static db_status_t write_cells(db_stmt_t *s, cells_t *c, int times, db_value_t *out)
{
    return write_cells_tail(s, c, times, NULL, 0, out);
}

/* ---- the sections of ".cql": elements' cells -------------------------------- */

typedef struct section {
    unsigned long id;
    size_t count;
    const unsigned char *at;       /* Its elements' entries, ELEMENT_ENTRY bytes each. */
} section_t;

/* Where a ".cql" value's sections are: none (NULL) without a trailer. */
static const unsigned char *sections_of(const db_value_t *v, const unsigned char **end)
{
    const unsigned char *p;
    size_t n, i;
    *end = NULL;
    if (v->type != DB_BINARY && v->type != DB_TEXT) return NULL;
    p = (const unsigned char *)v->u.basic.text.data;
    n = v->u.basic.text.size;
    for (i = 0; i + TIME_ENTRY <= n; i += TIME_ENTRY)
        if (get32(p + i) == TRAILER) {
            *end = p + n;
            return p + i + TIME_ENTRY;
        }
    return NULL;
}

static int next_section(const unsigned char **p, const unsigned char *end, section_t *out)
{
    size_t count;
    if (!*p || (size_t)(end - *p) < SECTION_HEAD) return 0;
    count = get32(*p + 4);
    if ((size_t)(end - *p - SECTION_HEAD) / ELEMENT_ENTRY < count) return 0;
    out->id = get32(*p);
    out->count = count;
    out->at = *p + SECTION_HEAD;
    *p += SECTION_HEAD + count * ELEMENT_ENTRY;
    return 1;
}

static int find_section(const db_value_t *times, unsigned long id, section_t *out)
{
    const unsigned char *p, *end;
    p = sections_of(times, &end);
    while (next_section(&p, end, out))
        if (out->id == id) return 1;
    return 0;
}

static void meta_at(const section_t *sec, size_t i, meta_t *m)
{
    const unsigned char *p;
    p = sec->at + i * ELEMENT_ENTRY;
    m->time = u64(get32(p), get32(p + 4));
    m->expiry = get32(p + 8);
    m->hash = get32(p + 12);
}

static int meta_live(const meta_t *m, unsigned long now)
{
    return !m->expiry || m->expiry > now;
}

/* A growing run of bytes. */
typedef struct bytes {
    db_t *db;
    unsigned char *data;
    size_t size, room;
    int failed;
} bytes_t;

static void bytes_add(bytes_t *b, const unsigned char *p, size_t n)
{
    if (b->failed || !n) return;
    if (b->size + n > b->room) {
        unsigned char *grown;
        size_t room;
        room = b->room ? b->room * 2 : 256;
        while (room < b->size + n) room *= 2;
        grown = (unsigned char *)db_alloc(b->db, room);
        if (!grown) {
            b->failed = 1;
            return;
        }
        if (b->size) memcpy(grown, b->data, b->size);
        db_free(b->db, b->data);
        b->data = grown;
        b->room = room;
    }
    memcpy(b->data + b->size, p, n);
    b->size += n;
}

static void bytes_put32(bytes_t *b, unsigned long v)
{
    unsigned char four[4];
    put32(four, v);
    bytes_add(b, four, 4);
}

static void section_put(bytes_t *b, unsigned long id, const meta_t *meta, size_t count)
{
    size_t i;
    bytes_put32(b, id);
    bytes_put32(b, (unsigned long)count);
    for (i = 0; i < count; i++) {
        bytes_put32(b, meta[i].time.hi);
        bytes_put32(b, meta[i].time.lo);
        bytes_put32(b, meta[i].expiry);
        bytes_put32(b, meta[i].hash);
    }
}

static void section_copy(bytes_t *b, const section_t *sec)
{
    bytes_add(b, sec->at - SECTION_HEAD, SECTION_HEAD + sec->count * ELEMENT_ENTRY);
}

/* cells (a ".cql") with count elements' cells as id's section: none for 0. */
static db_status_t with_section(db_stmt_t *s, const db_value_t *cells, unsigned long id, const meta_t *meta,
                                size_t count, db_value_t *out)
{
    cells_t c;
    const unsigned char *p, *end;
    section_t sec;
    bytes_t b;
    int done;
    db_status_t status;
    read_cells(cells, 1, &c);
    p = sections_of(cells, &end);
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    done = !count;
    while (next_section(&p, end, &sec)) {
        if (!done && sec.id >= id) {
            section_put(&b, id, meta, count);
            done = 1;
        }
        if (sec.id != id) section_copy(&b, &sec);
    }
    if (!done) section_put(&b, id, meta, count);
    status = b.failed ? db_alloc_error(s->db) : write_cells_tail(s, &c, 1, b.data, b.size, out);
    db_free(s->db, b.data);
    return status;
}


/* The ids of a list '0,12,345'; 0 when it is malformed. */
static int read_ids(const db_value_t *v, unsigned long *ids, size_t *count)
{
    const char *at, *end;
    *count = 0;
    if (v->type == DB_NULL) return 1;
    if (db_base_type(v->type) != DB_TEXT) return 0;
    at = v->u.basic.text.data;
    end = at + v->u.basic.text.size;
    while (at < end) {
        unsigned long id;
        if (*at < '0' || *at > '9' || *count == MAX_ENTRIES) return 0;
        for (id = 0; at < end && *at >= '0' && *at <= '9'; at++) id = id * 10 + (unsigned long)(*at - '0');
        ids[(*count)++] = id & 0xFFFFFFFFUL;
        if (at < end && *at++ != ',') return 0;
    }
    return 1;
}

/* a later than b, as signed 64-bit numbers. */
static int later(u64_t a, u64_t b)
{
    unsigned long ah, bh;
    ah = a.hi ^ 0x80000000UL;
    bh = b.hi ^ 0x80000000UL;
    return ah > bh || (ah == bh && a.lo > b.lo);
}

static int live_at(cells_t *ttl, unsigned long id, unsigned long now)
{
    cell_t *e;
    e = find_cell(ttl, id);
    return !e || e->time.lo > now;
}

static int integer_arg(const db_value_t *v, long *out)
{
    u64_t n;
    if (v->type == DB_NULL || !integer64(v, &n)) return 0;
    *out = (long)n.lo;
    if (n.hi & 0x80000000UL) {
        if (n.hi != 0xFFFFFFFFUL || !(n.lo & 0x80000000UL)) *out = -2147483647L - 1;
        else *out = -(long)((~n.lo & 0xFFFFFFFFUL) + 1);
    } else if (n.hi || n.lo > 0x7FFFFFFFUL) *out = 2147483647L;
    return 1;
}

void db_cql_write_time(db_t *db, int set, unsigned long high, unsigned long low)
{
    if (!db) return;
    db->cql_write_set = set;
    db->cql_write_hi = high & 0xFFFFFFFFUL;
    db->cql_write_lo = low & 0xFFFFFFFFUL;
}

/* A cell's id: 0 to 2^32 - 1. */
static int id_arg(const db_value_t *v, unsigned long *out)
{
    u64_t n;
    if (v->type == DB_NULL || !integer64(v, &n) || n.hi) return 0;
    *out = n.lo & 0xFFFFFFFFUL;
    return 1;
}

/* ---- elements' cells: a non-frozen collection's ------------------------------ */

typedef struct item {
    db_value_t value;
    meta_t meta;
} item_t;

/* A collection's live elements with their cells: a list's or a set's
 * values (items), or a map's entries. */
typedef struct elements {
    db_stmt_t *s;
    int map;
    int type;                      /* A list's or a set's type, when known; else 0. */
    int hashes;                    /* The elements' hashes wanted (or a section to check). */
    int converted;                 /* Some element is of another type than type's. */
    item_t *items;
    size_t count, room;
    entries_t entries;
} elements_t;

static void elements_init(elements_t *el, db_stmt_t *s, int map, int numeric)
{
    memset(el, 0, sizeof(*el));
    el->s = s;
    el->map = map;
    el->hashes = 1;
    el->entries.db = s->db;
    el->entries.numeric = numeric;
}

static void elements_free(elements_t *el)
{
    db_free(el->s->db, el->items);
    el->items = NULL;
    el->count = el->room = 0;
    entries_free(&el->entries);
}

static size_t elements_count(const elements_t *el)
{
    return el->map ? el->entries.count : el->count;
}

static meta_t *element_meta(elements_t *el, size_t i)
{
    return el->map ? &el->entries.items[i].meta : &el->items[i].meta;
}

static unsigned long value_hash(const db_value_t *v)
{
    return db_tuple_hash(v, 1) & 0xFFFFFFFFUL;
}

static unsigned long entry_hash(const entry_t *e)
{
    return ds_hash_combine32(ds_hash_fnv1a32(e->key, e->key_size), ds_hash_fnv1a32(e->value, e->value_size)) &
           0xFFFFFFFFUL;
}

static db_status_t items_room(elements_t *el, size_t n)
{
    item_t *grown;
    size_t room;
    if (el->count + n <= el->room) return DB_OK;
    room = el->room ? el->room * 2 : 8;
    while (room < el->count + n) room *= 2;
    grown = (item_t *)db_alloc(el->s->db, room * sizeof(item_t));
    if (!grown) return db_alloc_error(el->s->db);
    if (el->count) memcpy(grown, el->items, el->count * sizeof(item_t));
    db_free(el->s->db, el->items);
    el->items = grown;
    el->room = room;
    return DB_OK;
}

static db_status_t item_insert(elements_t *el, size_t at, const db_value_t *v, const meta_t *m)
{
    db_status_t status;
    status = items_room(el, 1);
    if (status != DB_OK) return status;
    if (at < el->count) memmove(&el->items[at + 1], &el->items[at], (el->count - at) * sizeof(item_t));
    el->items[at].value = *v;
    el->items[at].meta = *m;
    el->items[at].meta.hash = el->hashes ? value_hash(v) : 0;
    if (el->type && v->type != DB_NULL && v->type != db_element_type(el->type)) el->converted = 1;
    el->count++;
    return DB_OK;
}

static void element_drop(elements_t *el, size_t at)
{
    if (el->map) {
        entries_t *e;
        e = &el->entries;
        db_free(e->db, e->items[at].key);
        db_free(e->db, e->items[at].owned);
        if (at + 1 < e->count) memmove(&e->items[at], &e->items[at + 1], (e->count - at - 1) * sizeof(entry_t));
        e->count--;
        return;
    }
    if (at + 1 < el->count) memmove(&el->items[at], &el->items[at + 1], (el->count - at - 1) * sizeof(item_t));
    el->count--;
}

/* The cell of id's collection as a whole, its write time and its expiry
 * (0 for none or MARK): whether that expiry has passed. */
static int whole_cell(const db_value_t *times, const db_value_t *ttl, unsigned long id, unsigned long now, meta_t *m)
{
    cells_t c;
    cell_t *e;
    m->time = u64(0, 0);
    m->expiry = 0;
    m->hash = 0;
    read_cells(times, 1, &c);
    e = find_cell(&c, id);
    if (e) m->time = e->time;
    read_cells(ttl, 0, &c);
    e = find_cell(&c, id);
    if (e && e->time.lo != MARK) m->expiry = e->time.lo;
    return m->expiry && m->expiry <= now;
}

/* The live elements of value, a collection as kept, with their cells:
 * times' section for id when its hashes are the elements', else the cell
 * of the collection as a whole. */
static db_status_t elements_load(elements_t *el, const db_value_t *value, const db_value_t *times,
                                 const db_value_t *ttl, unsigned long id, unsigned long now, size_t offset)
{
    meta_t whole, m;
    section_t sec;
    size_t i, k, n;
    int valid;
    db_status_t status;
    if (value->type == DB_NULL || whole_cell(times, ttl, id, now, &whole)) return DB_OK;
    valid = find_section(times, id, &sec);
    if (valid) el->hashes = 1;
    if (el->map) {
        if (value->type != DB_TEXT) return db_fail(el->s->db, DB_TYPE, offset, "a map is a JSON object");
        status = read_object(&el->entries, &value->u.basic.text, offset);
        if (status != DB_OK) return status;
        for (i = 0; i < el->entries.count; i++) {
            el->entries.items[i].meta = whole;
            el->entries.items[i].meta.hash = el->hashes ? entry_hash(&el->entries.items[i]) : 0;
        }
    } else {
        db_value_t *values;
        if (!db_is_collection(value->type))
            return db_fail(el->s->db, DB_TYPE, offset, "a CQL collection function needs a typed list or set");
        status = db_collection_unpack(el->s->db, value, &values, &n);
        if (status != DB_OK) return status;
        status = items_room(el, n);
        for (i = 0; status == DB_OK && i < n; i++) {
            el->items[i].value = values[i];
            el->items[i].meta = whole;
            el->items[i].meta.hash = el->hashes ? value_hash(&values[i]) : 0;
        }
        if (status == DB_OK) el->count = n;
        db_free(el->s->db, values);
        if (status != DB_OK) return status;
    }
    n = elements_count(el);
    valid = valid && n && sec.count == n;
    for (i = 0; valid && i < n; i++) {
        meta_at(&sec, i, &m);
        if (m.hash != element_meta(el, i)->hash) valid = 0;
    }
    for (i = 0; valid && i < n; i++) meta_at(&sec, i, element_meta(el, i));
    if (el->map) {
        entries_t *e;
        e = &el->entries;
        for (i = k = 0; i < e->count; i++)
            if (meta_live(&e->items[i].meta, now)) e->items[k++] = e->items[i];
            else {
                db_free(e->db, e->items[i].key);
                db_free(e->db, e->items[i].owned);
            }
        e->count = k;
    } else {
        for (i = k = 0; i < el->count; i++)
            if (meta_live(&el->items[i].meta, now)) el->items[k++] = el->items[i];
        el->count = k;
    }
    return DB_OK;
}

/* A map's entry for key (owned) with value (owned) or borrowed, neither to
 * take the key out, unless the key's last write is later than w. */
static db_status_t map_write(elements_t *el, char *key, size_t key_size, char *value, size_t value_size,
                             const char *borrowed, const meta_t *w)
{
    entries_t *e;
    entry_t probe;
    size_t i;
    db_status_t status;
    e = &el->entries;
    probe.key = key;
    probe.key_size = key_size;
    for (i = 0; i < e->count && compare_keys(&e->items[i], &probe, e->numeric); i++) {}
    if (i < e->count && later(e->items[i].meta.time, w->time)) {
        db_free(e->db, key);
        db_free(e->db, value);
        return DB_OK;
    }
    if (!value && !borrowed) {
        db_free(e->db, key);
        if (i < e->count) element_drop(el, i);
        return DB_OK;
    }
    if (i < e->count) {
        db_free(e->db, key);
        db_free(e->db, e->items[i].owned);
    } else {
        status = entries_add(e, key, key_size, "", 0, NULL);
        if (status != DB_OK) {
            db_free(e->db, value);
            return status;
        }
    }
    e->items[i].value = value ? value : borrowed;
    e->items[i].value_size = value_size;
    e->items[i].owned = value;
    e->items[i].meta = *w;
    e->items[i].meta.hash = entry_hash(&e->items[i]);
    return DB_OK;
}

static db_status_t map_apply(elements_t *el, int op, int raw, const db_value_t *index, const db_value_t *operand,
                             const meta_t *w, size_t offset)
{
    db_t *db;
    db_status_t status;
    size_t i;
    db = el->s->db;
    if (op == 'k') {
        /* m[k] = v; NULL takes k out. */
        char *key, *value;
        size_t key_size, value_size;
        if (index->type == DB_NULL) return db_fail(db, DB_TYPE, offset, "a map key cannot be null");
        status = key_text(db, index, offset, &key, &key_size);
        if (status != DB_OK) return status;
        if (operand->type == DB_NULL) return map_write(el, key, key_size, NULL, 0, NULL, w);
        value = NULL;
        value_size = 0;
        if (raw && operand->type == DB_TEXT) {
            value_size = operand->u.basic.text.size;
            value = db_copy(db, operand->u.basic.text.data, value_size);
            if (!value) status = db_alloc_error(db);
        } else status = json_text(db, operand, offset, &value, &value_size);
        if (status != DB_OK) {
            db_free(db, key);
            return status;
        }
        return map_write(el, key, key_size, value, value_size, NULL, w);
    }
    if (op == 'm' || op == 'r') {
        /* m + {k: v, ...}, a null value taking its key out; m - {k, ...}. */
        entries_t given;
        if (operand->type == DB_NULL) return DB_OK;
        memset(&given, 0, sizeof(given));
        given.db = db;
        given.numeric = el->entries.numeric;
        if (op == 'r') status = read_keys(el->s, operand, offset, &given);
        else if (operand->type != DB_TEXT) status = db_fail(db, DB_TYPE, offset, "a map is a JSON object");
        else status = read_object(&given, &operand->u.basic.text, offset);
        for (i = 0; status == DB_OK && i < given.count; i++) {
            entry_t *g;
            int gone;
            g = &given.items[i];
            gone = op == 'r' || (g->value_size == 4 && !memcmp(g->value, "null", 4));
            status = map_write(el, g->key, g->key_size, NULL, gone ? 0 : g->value_size, gone ? NULL : g->value, w);
            g->key = NULL;
        }
        entries_free(&given);
        return status;
    }
    return db_fail(db, DB_TYPE, offset, "an element write CQL does not know");
}

/* An element write at w's time and with its expiry: code (a for append,
 * p prepend, s a set's add, - remove, i a list's l[i] = v, d its DELETE
 * l[i], m a map's merge, k its m[k] = v, r its keys taken out, o the
 * elements written at or before w taken out), the index (a list's
 * position, a map's key) and the operand. An element whose last write is
 * later than w stays as it is. */
static db_status_t elements_apply(elements_t *el, int raw, const db_value_t *code, const db_value_t *index,
                                  const db_value_t *operand, const meta_t *w, size_t offset)
{
    db_t *db;
    int op;
    size_t i, k;
    db_status_t status;
    db = el->s->db;
    op = code->type == DB_TEXT && code->u.basic.text.size ? code->u.basic.text.data[0] : 0;
    if (op == 'o') {
        for (i = elements_count(el); i-- > 0; )
            if (!later(element_meta(el, i)->time, w->time)) element_drop(el, i);
        return DB_OK;
    }
    if (el->map) return map_apply(el, op, raw, index, operand, w, offset);
    if (op == 'a' || op == 'p' || op == 's' || op == '-') {
        db_value_t *values;
        size_t n;
        if (operand->type == DB_NULL) return DB_OK;
        if (!db_is_collection(operand->type))
            return db_fail(db, DB_TYPE, offset, "a CQL collection function needs a typed list or set");
        status = db_collection_unpack(db, operand, &values, &n);
        if (status != DB_OK) return status;
        if (op == 'a' || op == 'p') {
            for (i = 0; status == DB_OK && i < n; i++)
                status = item_insert(el, op == 'a' ? el->count : i, &values[i], w);
        } else if (op == 's') {
            for (i = 0; status == DB_OK && i < n; i++) {
                size_t lo, hi;
                /* The set is sorted: where values[i] is, or goes. */
                lo = 0;
                hi = el->count;
                while (lo < hi) {
                    size_t mid;
                    int c;
                    mid = lo + (hi - lo) / 2;
                    c = db_compare_values(&el->items[mid].value, &values[i]);
                    if (!c) {
                        lo = mid;
                        break;
                    }
                    if (c < 0) lo = mid + 1;
                    else hi = mid;
                }
                if (lo < el->count && !db_compare_values(&el->items[lo].value, &values[i])) {
                    if (!later(el->items[lo].meta.time, w->time)) {
                        el->items[lo].meta.time = w->time;
                        el->items[lo].meta.expiry = w->expiry;
                    }
                } else status = item_insert(el, lo, &values[i], w);
            }
        } else
            for (i = el->count; i-- > 0; ) {
                for (k = 0; k < n && db_compare_values(&el->items[i].value, &values[k]); k++) {}
                if (k < n && !later(el->items[i].meta.time, w->time)) element_drop(el, i);
            }
        db_free(db, values);
        return status;
    }
    if (op == 'i' || op == 'd') {
        long at;
        if (index->type != DB_INTEGER) return db_fail(db, DB_TYPE, offset, "a list index is an integer");
        if (!el->count)
            return db_fail(db, DB_RANGE, offset, op == 'i' ? "attempted to set an element on a list which is null" :
                           "attempted to delete an element from a list which is null");
        at = index->u.basic.integer;
        if (at < 0 || (unsigned long)at >= (unsigned long)el->count) {
            char message[96];
            sprintf(message, "list index %ld out of bound, list has size %lu", at, (unsigned long)el->count);
            return db_fail(db, DB_RANGE, offset, message);
        }
        if (later(el->items[at].meta.time, w->time)) return DB_OK;
        if (op == 'd' || operand->type == DB_NULL) element_drop(el, (size_t)at);
        else {
            el->items[at].value = *operand;
            el->items[at].meta = *w;
            el->items[at].meta.hash = el->hashes ? value_hash(operand) : 0;
            if (el->type && operand->type != db_element_type(el->type)) el->converted = 1;
        }
        return DB_OK;
    }
    return db_fail(db, DB_TYPE, offset, "an element write CQL does not know");
}

/* The elements as a collection: a list's or a set's of type, a map's JSON. */
static db_status_t elements_value(elements_t *el, int type, size_t offset, db_value_t *out)
{
    db_value_t *values;
    size_t i;
    db_status_t status;
    db_value_clear(out);
    if (el->map) return write_entries(el->s, &el->entries, out);
    if (!el->count) return DB_OK;
    values = (db_value_t *)db_alloc(el->s->db, el->count * sizeof(db_value_t));
    if (!values) return db_alloc_error(el->s->db);
    for (i = 0; i < el->count; i++) values[i] = el->items[i].value;
    status = db_collection_build(el->s, offset, type, values, el->count, out);
    db_free(el->s->db, values);
    return status;
}

/* cells with the elements' cells as id's section, each hash the element's
 * as a collection of type keeps it. */
static db_status_t elements_cells(elements_t *el, int type, const db_value_t *cells, unsigned long id, size_t offset,
                                  db_value_t *out)
{
    meta_t *meta;
    size_t i, n;
    db_status_t status;
    n = elements_count(el);
    meta = NULL;
    status = DB_OK;
    if (n) {
        meta = (meta_t *)db_alloc(el->s->db, n * sizeof(meta_t));
        if (!meta) return db_alloc_error(el->s->db);
        for (i = 0; i < n; i++) meta[i] = *element_meta(el, i);
        if (!el->map && el->converted) {
            /* An element written of another type: its hash as kept. */
            db_value_t kept, *values;
            size_t k;
            status = elements_value(el, type, offset, &kept);
            if (status == DB_OK) status = db_collection_unpack(el->s->db, &kept, &values, &k);
            if (status == DB_OK) {
                for (i = 0; i < n && i < k; i++) meta[i].hash = value_hash(&values[i]);
                db_free(el->s->db, values);
            }
        }
    }
    if (status == DB_OK) status = with_section(el->s, cells, id, meta, n, out);
    db_free(el->s->db, meta);
    return status;
}

/* cql_element_value(times, ttl, stamps, expiries, id, form, value, code,
 * index, operand, ...): a collection (value, as kept, and its row's times
 * and ttl) after its element writes at the stamps' time and with the
 * expiries' expiry for id; cql_element_cells(cells, times, ...): cells
 * with the elements' cells after those writes. form is a list's or a set's
 * type, or for a map 1 for numeric keys plus 2 for values kept JSON. */
static db_status_t element_op(db_stmt_t *s, const db_instruction_t *ins, int code, const db_value_t *args,
                              size_t count, db_value_t *out)
{
    const db_value_t *a;
    elements_t el;
    meta_t w;
    cells_t c;
    cell_t *e;
    unsigned long id, now;
    long form;
    size_t i;
    int map;
    db_status_t status;
    out->type = DB_NULL;
    a = code == CQLF_ELEMENT_CELLS ? args + 1 : args;
    if (code == CQLF_ELEMENT_CELLS) count--;
    if (!id_arg(&a[4], &id) || a[5].type != DB_INTEGER)
        return db_fail_state(s->db, "22023", DB_TYPE, ins->offset, "malformed element write");
    form = a[5].u.basic.integer;
    map = form < DB_ARRAY;
    now = now_seconds();
    read_cells(&a[2], 1, &c);
    e = find_cell(&c, id);
    w.time = e ? e->time : u64(0, 0);
    read_cells(&a[3], 0, &c);
    e = find_cell(&c, id);
    w.expiry = e ? e->time.lo : 0;
    w.hash = 0;
    elements_init(&el, s, map, map && (form & 1));
    if (!map) el.type = (int)form;
    /* The value needs the hashes only to check a section. */
    el.hashes = code == CQLF_ELEMENT_CELLS;
    status = elements_load(&el, &a[6], &a[0], &a[1], id, now, ins->offset);
    for (i = 7; status == DB_OK && i + 2 < count; i += 3)
        status = elements_apply(&el, map && (form & 2), &a[i], &a[i + 1], &a[i + 2], &w, ins->offset);
    if (status == DB_OK && map) sort_entries(&el.entries);
    if (status == DB_OK)
        status = code == CQLF_ELEMENT_VALUE ? elements_value(&el, (int)form, ins->offset, out) :
                 elements_cells(&el, (int)form, &args[0], id, ins->offset, out);
    elements_free(&el);
    return status;
}

/* cql_cell's value with times: a collection without its expired
 * elements, when times knows them. */
static db_status_t cell_elements(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *ttl, unsigned long id,
                                 const db_value_t *value, const db_value_t *times, db_value_t *out)
{
    section_t sec;
    meta_t m;
    elements_t el;
    unsigned long now;
    size_t i;
    db_status_t status;
    *out = *value;
    if (!find_section(times, id, &sec)) return DB_OK;
    now = now_seconds();
    for (i = 0; i < sec.count; i++) {
        meta_at(&sec, i, &m);
        if (!meta_live(&m, now)) break;
    }
    if (i == sec.count) return DB_OK;
    elements_init(&el, s, value->type == DB_TEXT, 0);
    status = elements_load(&el, value, times, ttl, id, now, ins->offset);
    if (status == DB_OK) status = elements_value(&el, value->type, ins->offset, out);
    else if (status != DB_NOMEM) {
        /* A value a SQL statement wrote that is no collection: as kept. */
        db_clear_error(s->db);
        *out = *value;
        status = DB_OK;
    }
    elements_free(&el);
    return status;
}

/* Whether id's collection, value (not NULL, its cell live), has a live
 * element. */
static int elements_alive(db_stmt_t *s, const db_value_t *ttl, const db_value_t *times, unsigned long id,
                          const db_value_t *value, unsigned long now)
{
    section_t sec;
    meta_t m;
    elements_t el;
    size_t i;
    int alive;
    if (!find_section(times, id, &sec)) return 1;
    for (i = 0; i < sec.count; i++) {
        meta_at(&sec, i, &m);
        if (meta_live(&m, now)) return 1;
    }
    elements_init(&el, s, value->type == DB_TEXT, 0);
    if (elements_load(&el, value, times, ttl, id, now, 0) != DB_OK) {
        db_clear_error(s->db);
        alive = 1;
    } else alive = elements_count(&el) > 0;
    elements_free(&el);
    return alive;
}

/* Whether some element's TTL in times has run out. */
static int elements_expired(const db_value_t *times, unsigned long now)
{
    const unsigned char *p, *end;
    section_t sec;
    meta_t m;
    size_t i;
    p = sections_of(times, &end);
    while (next_section(&p, end, &sec))
        for (i = 0; i < sec.count; i++) {
            meta_at(&sec, i, &m);
            if (!meta_live(&m, now)) return 1;
        }
    return 0;
}

/* Whether id's collection still has an element with a TTL to run. */
static int elements_expire(const db_value_t *times, unsigned long id, unsigned long now)
{
    section_t sec;
    meta_t m;
    size_t i;
    if (!find_section(times, id, &sec)) return 0;
    for (i = 0; i < sec.count; i++) {
        meta_at(&sec, i, &m);
        if (m.expiry && m.expiry > now) return 1;
    }
    return 0;
}

static int id_in(const unsigned long *ids, size_t n, unsigned long id)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (ids[i] == id) return 1;
    return 0;
}

/* cql_merge's: c (the merged cells), with old's sections but those of the
 * ids young's writes took (won), and young's of those. */
static db_status_t merge_sections(db_stmt_t *s, cells_t *c, const db_value_t *old, const db_value_t *young,
                                  const unsigned long *won, size_t nwon, db_value_t *out)
{
    section_t at[2 * MAX_ENTRIES], sec;
    const unsigned char *p, *end;
    size_t n, i, k;
    bytes_t b;
    db_status_t status;
    n = 0;
    p = sections_of(old, &end);
    while (n < MAX_ENTRIES && next_section(&p, end, &sec))
        if (!id_in(won, nwon, sec.id)) at[n++] = sec;
    p = sections_of(young, &end);
    while (n < 2 * MAX_ENTRIES && next_section(&p, end, &sec))
        if (id_in(won, nwon, sec.id)) at[n++] = sec;
    if (!n) return write_cells(s, c, 1, out);
    for (i = 1; i < n; i++) {
        sec = at[i];
        for (k = i; k > 0 && at[k - 1].id > sec.id; k--) at[k] = at[k - 1];
        at[k] = sec;
    }
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    for (i = 0; i < n; i++) section_copy(&b, &at[i]);
    status = b.failed ? db_alloc_error(s->db) : write_cells_tail(s, c, 1, b.data, b.size, out);
    db_free(s->db, b.data);
    return status;
}

/* cql_prune's: c (times without the expired cells), with times' sections
 * without their expired elements, and none for a collection expired whole
 * (by ttl). */
static db_status_t prune_sections(db_stmt_t *s, cells_t *c, const db_value_t *times, cells_t *ttl, unsigned long now,
                                  db_value_t *out)
{
    const unsigned char *p, *end;
    section_t sec;
    meta_t m;
    bytes_t b;
    size_t i, live;
    db_status_t status;
    p = sections_of(times, &end);
    if (!p) return write_cells(s, c, 1, out);
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    while (next_section(&p, end, &sec)) {
        cell_t *e;
        e = find_cell(ttl, sec.id);
        if (e && e->time.lo <= now) continue;
        for (i = live = 0; i < sec.count; i++) {
            meta_at(&sec, i, &m);
            if (meta_live(&m, now)) live++;
        }
        if (!live) continue;
        bytes_put32(&b, sec.id);
        bytes_put32(&b, (unsigned long)live);
        for (i = 0; i < sec.count; i++) {
            meta_at(&sec, i, &m);
            if (meta_live(&m, now)) bytes_add(&b, sec.at + i * ELEMENT_ENTRY, ELEMENT_ENTRY);
        }
    }
    status = b.failed ? db_alloc_error(s->db) : write_cells_tail(s, c, 1, b.data, b.size, out);
    db_free(s->db, b.data);
    return status;
}

/* cql_writetimes, cql_ttls, cql_maxwritetime and cql_minwritetime of
 * (times, ttl, id, value): of the collection's live elements, NULL for
 * none. */
static db_status_t element_times(db_stmt_t *s, const db_instruction_t *ins, int code, const db_value_t *args,
                                 db_value_t *out)
{
    elements_t el;
    unsigned long id, now;
    size_t i, n;
    db_status_t status;
    out->type = DB_NULL;
    if (args[3].type == DB_NULL || !id_arg(&args[2], &id)) return DB_OK;
    now = now_seconds();
    elements_init(&el, s, args[3].type == DB_TEXT, 0);
    el.hashes = 0;
    status = elements_load(&el, &args[3], &args[0], &args[1], id, now, ins->offset);
    if (status != DB_OK && status != DB_NOMEM) {
        db_clear_error(s->db);
        status = DB_OK;
        elements_free(&el);
        return status;
    }
    n = elements_count(&el);
    if (status == DB_OK && n) {
        if (code == CQLF_MAXWRITETIME || code == CQLF_MINWRITETIME) {
            u64_t best;
            best = element_meta(&el, 0)->time;
            for (i = 1; i < n; i++) {
                u64_t t;
                t = element_meta(&el, i)->time;
                if (code == CQLF_MAXWRITETIME ? later(t, best) : later(best, t)) best = t;
            }
            bigint_value(best, out);
        } else {
            db_value_t *values;
            values = (db_value_t *)db_alloc(s->db, n * sizeof(db_value_t));
            if (!values) status = db_alloc_error(s->db);
            for (i = 0; status == DB_OK && i < n; i++) {
                const meta_t *m;
                m = element_meta(&el, i);
                memset(&values[i], 0, sizeof(values[i]));
                values[i].type = DB_NULL;
                if (code == CQLF_WRITETIMES) bigint_value(m->time, &values[i]);
                else if (m->expiry) {
                    values[i].type = DB_INTEGER;
                    values[i].u.basic.integer = (long)(m->expiry - now);
                }
            }
            if (status == DB_OK)
                status = db_collection_build(s, ins->offset, code == CQLF_WRITETIMES ? DB_ARRAY + DB_BIGINT :
                                             DB_ARRAY + DB_INTEGER, values, n, out);
            db_free(s->db, values);
        }
    }
    elements_free(&el);
    return status;
}

static db_status_t ttl_op(db_stmt_t *s, const db_instruction_t *ins, int code, const db_value_t *args,
                          size_t count, db_value_t *out)
{
    cells_t a, b, c, d;
    unsigned long ids[MAX_ENTRIES], now;
    size_t n, i;
    u64_t time;
    long seconds;
    out->type = DB_NULL;
    switch (code) {
    case CQLF_STAMP:
        if (!read_ids(&args[0], ids, &n))
            return db_fail_state(s->db, "22023", DB_TYPE, ins->offset, "malformed write-time ids");
        if (args[1].type == DB_NULL || !integer64(&args[1], &time))
            return db_fail_state(s->db, "22004", DB_RANGE, ins->offset, "Invalid null value of timestamp");
        a.count = 0;
        for (i = 0; i < n; i++) set_cell(&a, ids[i], time);
        return write_cells(s, &a, 1, out);
    case CQLF_EXPIRE: case CQLF_DEAD:
        if (!read_ids(&args[0], ids, &n))
            return db_fail_state(s->db, "22023", DB_TYPE, ins->offset, "malformed write-time ids");
        seconds = -1;
        if (code == CQLF_EXPIRE) {
            char message[96];
            if (!integer_arg(&args[1], &seconds))
                return db_fail_state(s->db, "22004", DB_RANGE, ins->offset, "Invalid null value of TTL");
            if (seconds < 0) {
                sprintf(message, "A TTL must be greater or equal to 0, but was %ld", seconds);
                return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, message);
            }
            if (seconds > MAX_TTL) {
                sprintf(message, "ttl is too large. requested (%ld) maximum (%ld)", seconds, MAX_TTL);
                return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, message);
            }
            if (!seconds) return DB_OK;
        }
        now = now_seconds();
        a.count = 0;
        for (i = 0; i < n; i++) set_cell(&a, ids[i], u64(0, seconds < 0 ? 1UL : now + (unsigned long)seconds));
        return write_cells(s, &a, 0, out);
    case CQLF_MERGE:
        read_cells(&args[0], 1, &a);
        read_cells(&args[1], 1, &b);
        for (i = n = 0; i < b.count; i++) {
            cell_t *old;
            old = find_cell(&a, b.at[i].id);
            if (!old || !later(old->time, b.at[i].time)) {
                set_cell(&a, b.at[i].id, b.at[i].time);
                ids[n++] = b.at[i].id;
            }
        }
        return merge_sections(s, &a, &args[0], &args[1], ids, n, out);
    case CQLF_MERGE_TTL:
        /* old_ttl, old times, new_ttl, new times [, ids added to]. */
        read_cells(&args[0], 0, &a);
        read_cells(&args[1], 1, &b);
        read_cells(&args[2], 0, &c);
        read_cells(&args[3], 1, &d);
        n = 0;
        if (count > 4 && !read_ids(&args[4], ids, &n))
            return db_fail_state(s->db, "22023", DB_TYPE, ins->offset, "malformed write-time ids");
        now = now_seconds();
        for (i = 0; i < d.count; i++) {
            cell_t *old, *expiry, *had;
            size_t k;
            old = find_cell(&b, d.at[i].id);
            expiry = find_cell(&c, d.at[i].id);
            for (k = 0; k < n && ids[k] != d.at[i].id; k++) {}
            had = find_cell(&a, d.at[i].id);
            if (k < n && old && !(had && had->time.lo != MARK && had->time.lo <= now)) {
                /* Elements added to a collection there: it lives while any
                 * may, MARK when some never expire and some do. */
                if (!had) {
                    if (expiry) set_cell(&a, d.at[i].id, u64(0, MARK));
                } else if (had->time.lo != MARK) {
                    if (!expiry) had->time = u64(0, MARK);
                    else if (expiry->time.lo > had->time.lo) had->time = expiry->time;
                }
                continue;
            }
            if (old && later(old->time, d.at[i].time)) continue;
            if (expiry) set_cell(&a, d.at[i].id, expiry->time);
            else drop_cell(&a, d.at[i].id);
        }
        return write_cells(s, &a, 0, out);
    case CQLF_NEWER: {
        cell_t *old, *young;
        unsigned long id;
        read_cells(&args[0], 1, &a);
        read_cells(&args[1], 1, &b);
        if (!id_arg(&args[2], &id)) return DB_OK;
        old = find_cell(&a, id);
        young = find_cell(&b, id);
        out->type = DB_BOOLEAN;
        out->u.basic.integer = young && (!old || !later(old->time, young->time));
        return DB_OK;
    }
    case CQLF_LIVE: {
        unsigned long id;
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        if (args[0].type == DB_NULL || !id_arg(&args[1], &id)) return DB_OK;
        read_cells(&args[0], 0, &a);
        out->u.basic.integer = live_at(&a, id, now_seconds());
        return DB_OK;
    }
    case CQLF_CELL: {
        unsigned long id;
        if (args[0].type != DB_NULL && id_arg(&args[1], &id)) {
            read_cells(&args[0], 0, &a);
            if (!live_at(&a, id, now_seconds())) return DB_OK;
            if (count > 3 && args[2].type != DB_NULL && find_cell(&a, id))
                return cell_elements(s, ins, &args[0], id, &args[2], &args[3], out);
        }
        *out = args[2];
        return DB_OK;
    }
    case CQLF_ALIVE:
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        if (args[0].type == DB_NULL) return DB_OK;
        read_cells(&args[0], 0, &a);
        read_cells(&args[1], 1, &b);
        now = now_seconds();
        if (find_cell(&b, 0) && live_at(&a, 0, now)) return DB_OK;
        for (i = 2; i + 1 < count; i += 2) {
            unsigned long id;
            if (args[i + 1].type == DB_NULL || !id_arg(&args[i], &id) || !live_at(&a, id, now)) continue;
            /* A collection's elements expiring one by one: one live. */
            if (!find_cell(&a, id) || elements_alive(s, &args[0], &args[1], id, &args[i + 1], now)) return DB_OK;
        }
        out->u.basic.integer = 0;
        return DB_OK;
    case CQLF_WRITETIME: case CQLF_TTL: {
        cell_t *e;
        unsigned long id;
        size_t value;
        value = code == CQLF_WRITETIME ? 3 : 2;
        if (args[value].type == DB_NULL || !id_arg(&args[value - 1], &id)) return DB_OK;
        now = now_seconds();
        read_cells(&args[code == CQLF_WRITETIME ? 1 : 0], 0, &a);
        if (!live_at(&a, id, now)) return DB_OK;
        if (code == CQLF_TTL) {
            e = find_cell(&a, id);
            if (e) {
                out->type = DB_INTEGER;
                out->u.basic.integer = (long)(e->time.lo - now);
            }
            return DB_OK;
        }
        read_cells(&args[0], 1, &b);
        e = find_cell(&b, id);
        if (e) bigint_value(e->time, out);
        return DB_OK;
    }
    case CQLF_BEFORE:
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 1;
        if (args[1].type == DB_NULL || !integer64(&args[1], &time)) return DB_OK;
        read_cells(&args[0], 1, &a);
        for (i = 0; i < a.count; i++)
            if (later(a.at[i].time, time)) out->u.basic.integer = 0;
        return DB_OK;
    case CQLF_EXPIRED:
        out->type = DB_BOOLEAN;
        out->u.basic.integer = 0;
        read_cells(&args[0], 0, &a);
        now = now_seconds();
        for (i = 0; i < a.count; i++)
            if (a.at[i].time.lo <= now) out->u.basic.integer = 1;
        if (count > 1 && !out->u.basic.integer) out->u.basic.integer = elements_expired(&args[1], now);
        return DB_OK;
    case CQLF_PRUNE: case CQLF_PRUNE_TTL:
        read_cells(&args[code == CQLF_PRUNE ? 1 : 0], 0, &a);
        now = now_seconds();
        if (code == CQLF_PRUNE) read_cells(&args[0], 1, &b);
        else b = a;
        for (i = 0; i < a.count; i++)
            if (a.at[i].time.lo <= now) drop_cell(&b, a.at[i].id);
        if (code == CQLF_PRUNE) return prune_sections(s, &b, &args[0], &a, now, out);
        if (count > 1)
            /* MARK once no element has a TTL left to run. */
            for (i = 0; i < a.count; i++)
                if (a.at[i].time.lo == MARK && !elements_expire(&args[1], a.at[i].id, now)) drop_cell(&b, a.at[i].id);
        return write_cells(s, &b, 0, out);
    default: {
        struct timeval clock;
        if (s->db->cql_write_set) {
            bigint_value(u64(s->db->cql_write_hi, s->db->cql_write_lo), out);
            return DB_OK;
        }
        if (gettimeofday(&clock, NULL)) return db_fail(s->db, DB_RANGE, 0, "could not read the clock");
        time = add64(mul64(from_double((double)clock.tv_sec), u64(0, 1000000UL)),
                     u64(0, (unsigned long)clock.tv_usec));
        bigint_value(time, out);
        return DB_OK;
    }
    }
}

db_status_t db_cql_function_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    int code;
    code = (int)ins->value.u.basic.integer;
    db_value_clear(out);
    switch (code) {
    case CQLF_TOKEN: return token(s, ins, args, out);
    case CQLF_TIMEUUID: return timeuuid(s, out);
    case CQLF_ADD: case CQLF_REMOVE: case CQLF_LIST_SET: case CQLF_LIST_DELETE:
        return collection_op(s, ins, args, out);
    case CQLF_MAP: case CQLF_MAP_PUT: case CQLF_MAP_MERGE: case CQLF_MAP_REMOVE:
        return map_op(s, ins, args, out);
    case CQLF_TO_JSON: case CQLF_JSON_MEMBERS: case CQLF_FROM_JSON: case CQLF_JSON_FIELD: case CQLF_JSON_HAS:
    case CQLF_JSON_COLUMNS:
        return json_op(s, ins, args, out);
    case CQLF_JSON_IDS: return json_ids(s, ins, args, out);
    case CQLF_COMPOSE: case CQLF_CANONICAL: case CQLF_PART: case CQLF_PART_SET: case CQLF_UDT: case CQLF_TYPED:
        return composite_op(s, ins, code, args, out);
    case CQLF_STAMP: case CQLF_EXPIRE: case CQLF_DEAD: case CQLF_WRITE_TIME: case CQLF_MERGE: case CQLF_MERGE_TTL:
    case CQLF_NEWER: case CQLF_LIVE: case CQLF_CELL: case CQLF_ALIVE: case CQLF_WRITETIME: case CQLF_TTL:
    case CQLF_BEFORE: case CQLF_EXPIRED: case CQLF_PRUNE: case CQLF_PRUNE_TTL:
        return ttl_op(s, ins, code, args, ins->index, out);
    case CQLF_ELEMENT_VALUE: case CQLF_ELEMENT_CELLS:
        return element_op(s, ins, code, args, ins->index, out);
    case CQLF_WRITETIMES: case CQLF_TTLS: case CQLF_MAXWRITETIME: case CQLF_MINWRITETIME:
        return element_times(s, ins, code, args, out);
    case CQLF_TERMS: case CQLF_TERM:
        return index_terms(s, ins, code, args, out);
    case CQLF_DURATION: case CQLF_DURATION_ADD:
        return duration_op(s, ins, code, args, out);
    case CQLF_VECTOR:
        return vector_op(s, ins, args, out);
    case CQLF_COLLECTION_COUNT:
        return collection_count(s, ins, args, out);
    case CQLF_COLLECTION_AGG:
        return collection_agg(s, ins, args, out);
    case CQLF_MAP_PART:
        return map_part(s, ins, args, out);
    case CQLF_AS_BLOB:
        return as_blob(s, ins, args, out);
    case CQLF_FROM_BLOB:
        return from_blob(s, ins, args, out);
    case CQLF_MASK_PART:
        return mask_part(s, ins, args, out);
    case CQLF_MASK_HASH:
        return mask_hash(s, ins, args, out);
    case CQLF_EMPTY_NULL:
        /* A list or set of no elements is null, as Cassandra keeps one
         * that is not frozen. */
        if (args[0].type != DB_NULL && db_collection_count(&args[0])) *out = args[0];
        return DB_OK;
    default:
        break;
    }
    if (args[0].type == DB_NULL) return DB_OK;
    switch (code) {
    case CQLF_UUID_TIMESTAMP: return uuid_timestamp(s, ins, &args[0], out);
    case CQLF_UUID_ORDER: return uuid_order(s, ins, &args[0], out);
    case CQLF_MIN_TIMEUUID: return bound_timeuuid(s, ins, &args[0], 0, out);
    default: return bound_timeuuid(s, ins, &args[0], 1, out);
    }
}
