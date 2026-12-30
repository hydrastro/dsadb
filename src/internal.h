#ifndef DB_INTERNAL_H
#define DB_INTERNAL_H

#include "db.h"
#include <dsa/core/allocators.h>
#include <dsa/structures/vec.h>
#include <dsa/structures/bitset.h>
#include <dsa/structures/swiss_map.h>
#include <dsa/structures/rh_map.h>
#include <dsa/structures/cuckoo_map.h>
#include <dsa/structures/open_map.h>
#include <dsa/structures/coalesced_map.h>
#include <dsa/structures/linear_hash_map.h>
#include <dsa/structures/extendible_hash.h>
#include <dsa/structures/count_min_sketch.h>
#include <dsa/structures/hyperloglog.h>
#include <dsa/structures/roaring.h>
#include <limits.h>
#include <string.h>
#include <stdlib.h>

/* ---- Hash maps whose structure a spec chooses (map.c) ----------------
 * Every hash map the engine keeps (UNIQUE keys, secondary indexes, hash
 * joins, GROUP BY, DISTINCT, ...) is a db_map_t: one of DSA's seven
 * backends, chosen by a spec, with the backend's own tuning. A spec packs
 * the kind (low 4 bits) and three 7-bit parameters (0: the backend's
 * default) into a long; its text is kind[(name=value, ...)]:
 *   swiss                            SIMD-style control bytes (the default)
 *   robin_hood                       linear probing, the poorer key keeps the slot
 *   cuckoo(ways=2..4, slots=1..8, stash=0..120)
 *                                    bucketized cuckoo: worst-case O(1) lookups
 *   open(probe=linear|quadratic|double, discipline=fcfs|lcfs|robin_hood)
 *                                    open addressing, any probe and discipline
 *   coalesced(insertion=late|early, address=1..100)
 *                                    chains through the table, a cellar
 *   linear(split=load|overflow, bucket=1..120, load=1..100)
 *                                    linear hashing: grows a bucket at a time
 *   extendible(bucket=1..120)        extendible hashing: directory doubling
 * The last three grow as they go and cannot reserve room ahead, so maps a
 * write must be able to fill without failing (UNIQUE keys, secondary
 * indexes) take only the first four. */
#define DB_MAP_SWISS 0
#define DB_MAP_ROBIN_HOOD 1
#define DB_MAP_CUCKOO 2
#define DB_MAP_OPEN 3
#define DB_MAP_COALESCED 4
#define DB_MAP_LINEAR 5
#define DB_MAP_EXTENDIBLE 6
#define DB_MAP_KINDS 7
#define DB_MAP_SPEC(kind, p0, p1, p2) ((long)(kind) | ((long)(p0) << 4) | ((long)(p1) << 11) | ((long)(p2) << 18))
#define DB_MAP_KIND(spec) ((int)((spec) & 15))
#define DB_MAP_PARAM(spec, i) ((int)(((spec) >> (4 + 7 * (i))) & 127))
typedef unsigned long (*db_map_hash_fn)(const void *key, void *user);
typedef bool (*db_map_equal_fn)(const void *a, const void *b, void *user);
typedef struct db_map {
    union {
        ds_swiss_map_t swiss;
        ds_rh_map_t rh;
        ds_cuckoo_map_t cuckoo;
        ds_open_map_t open;
        ds_coalesced_map_t coalesced;
        ds_linear_hash_map_t linear;
        ds_extendible_hash_t extendible;
    } u;
    int kind;
    long spec;                     /* The spec it was made from (dsadb_indexes shows it). */
    db_map_equal_fn equal;         /* Its keys' equality, for callers comparing keys. */
    void *user;
    db_map_hash_fn hash;           /* To move its entries to a Swiss table (map.c). */
    size_t key_size, value_size;
    ds_context_t *context;
} db_map_t;
/* Parse a spec's text (0 when it is not one); write one (64 bytes do). */
int db_map_spec_parse(const char *text, size_t size, long *out);
void db_map_spec_text(long spec, char *out, size_t room);
/* Whether the kind reserves room ahead (swiss, robin_hood, cuckoo, open). */
int db_map_spec_reserves(long spec);
ds_status_t db_map_init_spec(db_map_t *m, long spec, size_t key_size, size_t value_size, db_map_hash_fn hash,
                             db_map_equal_fn equal, void *user, ds_context_t *context);
void db_map_destroy(db_map_t *m);
ds_status_t db_map_put(db_map_t *m, const void *key, const void *value);
ds_status_t db_map_insert(db_map_t *m, const void *key, const void *value);
void *db_map_emplace(db_map_t *m, const void *key, bool *inserted);
void *db_map_get(const db_map_t *m, const void *key);
bool db_map_contains(const db_map_t *m, const void *key);
ds_status_t db_map_remove(db_map_t *m, const void *key, void *out);
void db_map_clear(db_map_t *m);
ds_status_t db_map_reserve(db_map_t *m, size_t count);
void db_map_compact(db_map_t *m);
size_t db_map_size(const db_map_t *m);
bool db_map_next(const db_map_t *m, size_t *cursor, const void **key, void **value);
const char *db_map_kind_name(int kind);
/* An index's ordered view (index.c): a sorted array merged on read, or one
 * of DSA's trees with subtree counts, the pairs noted since the last read
 * inserted in O(log n) each; or none. Specs as for maps:
 *   auto                                  the array, until writes keep coming
 *                                         between reads of a large view; then
 *                                         ab(a=16,b=64) (the default)
 *   array                                 sorted array
 *   ab(a=2..60, b=3..120)                 (a,b)-tree, 2a - 1 <= b (default 4, 8)
 *   weight_balanced(delta=1.1..12.7, gamma=1.0..12.6)  BB[alpha] (default 3, 2)
 *   randomized                            randomized BST (Martinez and Roura)
 *   treap                                 treap with subtree sizes
 *   avl                                   AVL tree with subtree sizes
 *   chromatic(deferred=off|on, routers=pointer|inline)  relaxed red-black tree
 *   none                                  no view: ranges read the table */
#define DB_ORDER_AUTO 0
#define DB_ORDER_ARRAY 1
#define DB_ORDER_AB 2
#define DB_ORDER_WB 3
#define DB_ORDER_RBST 4
#define DB_ORDER_TREAP 5
#define DB_ORDER_AVL 6
#define DB_ORDER_CHROMATIC 7
#define DB_ORDER_NONE 8
#define DB_ORDER_KINDS 9
/* The most of an index's columns its ordered view orders by: each pair
 * holds a value of each, so a range or an ORDER BY after equalities on
 * the columns before it reads only its rows. DSADB_ORDER_KEYS is how many
 * a view takes when its index's order spec names no keys (keys=n): all
 * of the index's columns, up to the most. */
#ifndef DSADB_ORDER_KEYS_MAX /* 1 to 16 */
#define DSADB_ORDER_KEYS_MAX 4
#endif
#ifndef DSADB_ORDER_KEYS
#define DSADB_ORDER_KEYS DSADB_ORDER_KEYS_MAX
#endif
/* Schedulers (concurrency_control, concurrency.c), specs as for maps:
 *   pessimistic                 a parking transaction locks every row it
 *                               wrote; others wait (the default)
 *   optimistic                  it locks none: the first to commit a row
 *                               wins, the others are doomed (40001)
 *   adaptive(hot=1..120, window=1..120)  it locks the rows that met
 *                               `hot` conflicts (2) within the last
 *                               `window` x 256 commits (16), optimistic on
 *                               the others (Wang and Kimura's MOCC)
 * And deadlock_policy: detect (a wait-for cycle fails with 40P01),
 * no_wait (a conflict fails at once, 55P03), wait_die (a younger
 * transaction never waits for an older: it fails, 40P01), wound_wait (an
 * older one dooms the younger holder, 40001, and goes on). */
#define DB_CC_PESSIMISTIC 0
#define DB_CC_OPTIMISTIC 1
#define DB_CC_ADAPTIVE 2
#define DB_CC_KINDS 3
#define DB_DEADLOCK_DETECT 0
#define DB_DEADLOCK_NO_WAIT 1
#define DB_DEADLOCK_WAIT_DIE 2
#define DB_DEADLOCK_WOUND_WAIT 3
#define DB_DEADLOCK_KINDS 4
/* Why a transaction is doomed (db->doomed): it can only roll back. */
#define DB_DOOM_UNPARK 1           /* Its changes no longer fit after parking. */
#define DB_DOOM_COMMITTED 2        /* Another committed a row it wrote (optimistic). */
#define DB_DOOM_WOUNDED 3          /* An older transaction needed a row it held. */
#define DB_DOOM_SNAPSHOT 4         /* A commit its snapshot cannot see past (REPEATABLE READ). */
#define DB_DOOM_SERIAL 5           /* A read made a committed pivot (SERIALIZABLE, ssi.c). */
/* Row lock modes, PostgreSQL's: two conflict when their sum passes 4. */
#define DB_ROW_KEY_SHARE 1
#define DB_ROW_SHARE 2
#define DB_ROW_NO_KEY_UPDATE 3
#define DB_ROW_UPDATE 4
typedef struct row_mark {
    const struct db_table *table;
    size_t position;
    int mode;
} row_mark_t;
int db_scheduler_spec_parse(const char *text, size_t size, long *out);
void db_scheduler_spec_text(long spec, char *out, size_t room);
int db_deadlock_spec_parse(const char *text, size_t size, long *out);
void db_deadlock_spec_text(long spec, char *out, size_t room);
int db_order_spec_parse(const char *text, size_t size, long *out);
void db_order_spec_text(long spec, char *out, size_t room);
const char *db_order_kind_name(int kind);
int db_spec_choice(int family, int i, const char **name, char *parameters, size_t room);
/* A secondary index's structures (CREATE INDEX ... USING method WITH
 * (map = '...', order = '...')): its key map and its ordered view. */
typedef struct db_index_options {
    long map, order;
    int method;                     /* USING: DB_METHOD_*. */
    int metric;                     /* A vector index's operator class: DB_VECTOR_*, 0 when none was named. */
} db_index_options_t;
/* pgvector's operator classes: the distance a vector index ranks by. */
#define DB_VECTOR_L2 1             /* vector_l2_ops: <-> */
#define DB_VECTOR_IP 2             /* vector_ip_ops: <#> */
#define DB_VECTOR_COSINE 3         /* vector_cosine_ops: <=> */
#define DB_VECTOR_L1 4             /* vector_l1_ops: <+> */
#define DB_VECTOR_METRICS 5
/* The access methods CREATE INDEX ... USING names, kept to show and dump:
 * a hash index keeps no ordered view unless WITH (order = ...) asks; every
 * other builds what btree does. */
#define DB_METHOD_BTREE 0
#define DB_METHOD_HASH 1
#define DB_METHOD_GIST 2
#define DB_METHOD_GIN 3
#define DB_METHOD_BRIN 4
#define DB_METHOD_SPGIST 5
#define DB_METHOD_HNSW 6
#define DB_METHOD_IVFFLAT 7
#define DB_METHOD_RTREE 8
#define DB_METHODS 9

/* Inside the engine, db_prepare is the plain one: SQL the engine writes
 * itself is standard. The public db_prepare first rewrites MySQL's text
 * conventions the session asked for (src/mysql.c). */
#define db_prepare db_prepare_sql
db_status_t db_prepare_sql(db_t *db, const char *sql, db_stmt_t **out);

#if LONG_MAX < 2147483647L || LONG_MIN >= (-2147483647L)
#error "dsadb requires long to represent the full signed 32-bit SQL INTEGER range"
#endif

#define DB_NONE ((size_t)-1)
#define DB_MAX_COLUMNS 64
/* A NULL literal's zone: DEFAULT for an INTEGER primary key, numbered;
 * DEFAULT for a column whose default is an expression, computed. */
#define DB_DEFAULT_KEY 1
#define DB_DEFAULT_EXPRESSION 2
#define DB_MAX_CHECKS 64
#define DB_UNKNOWN 31
/* Internal: the (Y, X) argument pair of a binary set function, as two
 * DOUBLE values. It never reaches result vectors or storage. */
#define DB_PAIR 30
/* Internal: validated, counted JSON bytes, used only inside a constructor.
 * FORMAT JSON creates a fragment for its immediate parent; never stored. */
#define DB_JSON_FRAGMENT 29
#define DB_LAST_DAY 3652058L
/* PostgreSQL's infinity and -infinity of a DATE, TIMESTAMP or TIMESTAMP
 * WITH TIME ZONE: the day after the last and the one before the first
 * (time 0, displacement 0), so that they sort after and before every
 * other value. */
#define DB_DAY_INFINITY (DB_LAST_DAY + 1L)
#define DB_DAY_NEG_INFINITY (-1L)
#define db_infinite(v) (((v)->type == DB_DATE || (v)->type == DB_TIMESTAMP || (v)->type == DB_TIMESTAMP_TZ) && \
                        ((v)->u.temporal.day > DB_LAST_DAY || (v)->u.temporal.day < 0))
#define DB_PRECISION 38
#define DB_LAST_TYPE DB_RECORD
/* Interval fields and qualifiers: start * 16 + end. */
#define DB_FIELD_YEAR 1
#define DB_FIELD_MONTH 2
#define DB_FIELD_DAY 3
#define DB_FIELD_HOUR 4
#define DB_FIELD_MINUTE 5
#define DB_FIELD_SECOND 6
#define DB_QUALIFIER(start, end) ((start) * 16 + (end))
#define DB_QUALIFIER_START(q) ((q) >> 4)
#define DB_QUALIFIER_END(q) ((q) & 15)
#define DB_NUMBER_BUFFER 42
/* Room for any scalar's text but a string's (db_text_form's buffer): a
 * number's, or PostgreSQL's longest interval (68 bytes). A result vector
 * of PostgreSQL's interval keeps this much a row; of a number, DB_NUMBER_BUFFER. */
#define DB_VALUE_TEXT 72
/* A batch vector's text slot: a BIGINT's 20 digits and sign need 21. */
#define DB_BIGINT_TEXT 24
#define DB_VECTOR_TEXT(type) ((type) == DB_INTERVAL ? DB_VALUE_TEXT : (type) == DB_BIGINT ? DB_BIGINT_TEXT : \
                              DB_NUMBER_BUFFER)

/* Little-endian base-100 coefficient with separate sign and decimal scale. */
typedef struct db_number {
    unsigned char pair[DB_PRECISION / 2], scale, negative;
} db_number_t;

typedef struct db_temporal {
    long day, second, microsecond;
} db_temporal_t;

typedef struct db_key { unsigned char bytes[8]; } db_key_t;
/* Collections (SQL:2023 4.10): an array or multiset of an element type. */
#define db_is_array(type) ((type) >= DB_ARRAY && (type) < DB_MULTISET)
#define db_is_multiset(type) ((type) >= DB_MULTISET && (type) < DB_MULTISET + 32)
#define db_is_collection(type) ((type) >= DB_ARRAY && (type) < DB_MULTISET + 32)
#define db_element_type(type) ((type) & 31)
#define DB_MAX_CARDINALITY 1048576L
/* A column's type, or its elements' for a collection, which declare the
 * same precision, scale and lengths. */
#define db_base_type(type) (db_is_collection(type) ? db_element_type(type) : (type))
#define db_valid_column_type(type) (db_base_type(type) >= DB_INTEGER && db_base_type(type) <= DB_LAST_TYPE)
/* Values whose payload is u.basic.text: character and binary strings,
 * collections and records, whose payload is their encoding (collection.c,
 * record.c), and JSONB documents, whose payload is their binary form
 * (jsonb.c). */
#define db_is_string(type) \
    ((type) == DB_TEXT || (type) == DB_BINARY || (type) == DB_JSONB || (type) == DB_RECORD || db_is_collection(type))
/* Datetimes WITH TIME ZONE, and the type without the zone. */
#define db_has_zone(type) ((type) == DB_TIME_TZ || (type) == DB_TIMESTAMP_TZ)
#define db_zoneless(type) ((type) == DB_TIME_TZ ? DB_TIME : (type) == DB_TIMESTAMP_TZ ? DB_TIMESTAMP : (type))
#define DB_ZONE_LIMIT 840

typedef struct db_value {
    db_type_t type;
    /* TIME and TIMESTAMP WITH TIME ZONE: the displacement in minutes
     * (-840 to 840); u.temporal holds the UTC instant. Fits beside type.
     * A character string under a collation other than the default: its
     * collation tag (DB_COLLATE_TAG, below), 0 otherwise. */
    short zone;
    union {
        struct {
            long integer; /* For TEXT, marks fixed-width CHAR. */
            db_text_t text;
        } basic;
        struct { size_t width; int comparison; } row_test;
        db_number_t num;
        struct db_derived *query;
        db_temporal_t temporal;
        double real;                      /* DOUBLE: always finite. */
        struct { double y, x; } pair;     /* DB_PAIR */
        struct { long months, days, micros; } pgi; /* DB_INTERVAL: PostgreSQL's interval (pginterval.c). */
        struct db_window_key *order;      /* OP_AGG: an ordered aggregate's sort keys. */
        struct db_table *relation;        /* Sequence functions: the bound sequence. */
        /* bytea: the type spelled BYTEA, whose text input is PostgreSQL's
         * (\x hex, or backslash escapes) rather than the text's bytes;
         * style: SQL Server's CONVERT style plus one (0 for none). */
        struct {
            unsigned char precision, scale, smallint, fixed_char, bytea, style;
            unsigned char pg_type;        /* A PostgreSQL type's (DB_PG_*), its elements' for an array. */
            long char_limit, cardinality;
        } cast;
        /* OP_VARIABLE: the declared type, SMALLINT's or a PostgreSQL type's (DB_PG_*) too. */
        struct { int type; unsigned char scale, smallint, pg_type; } variable;
        struct db_window_def *window_def; /* Parsed OVER clause. */
        struct db_window *window;         /* Bound window call (OP_WINDOW). */
        struct db_program *program;       /* Phase-one input (OP_SLOT). */
        struct db_call *call;             /* OP_CALL: an SQL-invoked function. */
        struct db_pattern_ref *pattern;   /* OP_MR_*: which row of the match. */
        struct db_stmt *rules;            /* OP_DOMAIN: the domain's constraints. */
    } u;
} db_value_t;

typedef struct db_column {
    char *name;
    db_type_t type;
    long char_limit; /* 0: binary TEXT, -1: unbounded VARCHAR, >0: code points. */
    long cardinality; /* A collection: its maximum cardinality; 0: DB_MAX_CARDINALITY. */
    int fixed_char;
    int smallint;
    unsigned char precision, scale;
    /* A TEXT column of a PostgreSQL type (DB_PG_*), 0 for none: its input
     * checks and writes each value (db_pg_normal), and the catalogs and
     * the server name the type. */
    unsigned char pg_type;
    db_value_t default_value;
    int has_default, clock_default;
    int not_null;
    int primary;
    /* A column of a domain (F251): the domain's name, owned by catalog
     * tables. domain_default: the default is the domain's, which a change
     * of the domain replaces (db_domain_refresh). */
    char *domain;
    int domain_default;
    /* A sequence default (DEFAULT NEXT VALUE FOR s, PostgreSQL's
     * nextval('s')), with clock_default 2: the sequence's catalog key,
     * owned by catalog tables like domain. Read only when clock_default
     * is 2. */
    char *sequence;
    /* Its collation (SQL:2023 F690): DB_COLLATE_* below, 0 the default. */
    int collation;
    /* PostgreSQL catalog subscripts: an int2vector or oidvector reads
     * numbers in TEXT from 0, an array reads elements from 1. Both give
     * NULL out of range. A derived column inherits this property. */
    int pg_subscript;
    /* An enumerated type's labels, in order, each ending in NUL, then an
     * empty one (a derived table's column; a table's comes from its
     * domain, db_enum_labels). Not owned. */
    const char *labels;
} db_column_t;

/* PostgreSQL types kept as TEXT, in their normal form: uuid's lower case
 * hexadecimal with hyphens, json's text as given, the network and MAC
 * addresses as PostgreSQL writes them (inet.c). */
enum {
    DB_PG_NONE, DB_PG_UUID, DB_PG_JSON, DB_PG_INET, DB_PG_CIDR, DB_PG_MACADDR, DB_PG_MACADDR8,
    /* The built-in ranges (range.c), canonical where discrete. */
    DB_PG_INT4RANGE, DB_PG_INT8RANGE, DB_PG_NUMRANGE, DB_PG_DATERANGE, DB_PG_TSRANGE, DB_PG_TSTZRANGE,
    /* Their multiranges (range.c): {range, ...}, the ranges sorted, none
     * empty, none overlapping or meeting another. */
    DB_PG_INT4MULTIRANGE, DB_PG_INT8MULTIRANGE, DB_PG_NUMMULTIRANGE, DB_PG_DATEMULTIRANGE, DB_PG_TSMULTIRANGE,
    DB_PG_TSTZMULTIRANGE,
    DB_PG_TYPES
};
#define db_pg_range(pg) ((pg) >= DB_PG_INT4RANGE && (pg) <= DB_PG_TSTZRANGE)
#define db_pg_multirange(pg) ((pg) >= DB_PG_INT4MULTIRANGE && (pg) <= DB_PG_TSTZMULTIRANGE)
#define db_pg_ranged(pg) (db_pg_range(pg) || db_pg_multirange(pg))
/* A range kind's multirange, and a multirange's (or a range's) range. */
#define db_multirange_of(kind) ((kind) + DB_PG_INT4MULTIRANGE - DB_PG_INT4RANGE)
#define db_range_of(pg) (db_pg_multirange(pg) ? (pg) - (DB_PG_INT4MULTIRANGE - DB_PG_INT4RANGE) : (pg))
/* The longest normal form: a range of two numbers of the most digits. */
#define DB_PG_TEXT 160
/* A range compares and hashes as a range, its text under a collation of
 * its own, hidden from the catalogs: DB_COLLATE_RANGE + 1 for int4range
 * and so on, then the multiranges' (string.c). */
#define DB_COLLATE_RANGE 0x40
#define db_range_collation(pg) (DB_COLLATE_RANGE + 1 + (pg) - DB_PG_INT4RANGE)
#define db_collation_visible(collation) ((collation) > 0 && ((collation) & 0x7F) < DB_COLLATE_RANGE)
/* A range's text in its normal form (as db_pg_normal), PostgreSQL's
 * order of ranges and a hash that equal ranges share. */
db_status_t db_range_normal(db_t *db, int kind, const db_text_t *in, size_t offset, char out[DB_PG_TEXT],
                            size_t *size);
int db_range_compare(int kind, const db_value_t *a, const db_value_t *b);
/* A multirange's text in its normal form, *out owned (db_alloc). */
db_status_t db_multirange_normal(db_t *db, int kind, const db_text_t *in, size_t offset, char **out, size_t *size);
/* Whether two ranges' texts overlap (&&, op DB_EXCLUDE_OVERLAP) or meet
 * (-|-, DB_EXCLUDE_ADJACENT); 0 for a NULL or a text that is none. */
int db_range_relation(int kind, int op, const db_value_t *a, const db_value_t *b);
unsigned long db_range_hash(int kind, const db_value_t *v);
/* A range's subtype (DB_INTEGER ... DB_TIMESTAMP_TZ), its name and the
 * subtype's, as pg_typeof writes them. */
int db_range_subtype(int kind);
const char *db_range_kind_name(int kind);
const char *db_range_subtype_name(int kind);

/* Checks text as the type's input does (22P02, at offset) and writes its
 * normal form to out, *size its bytes; when the text is its own normal
 * form (json's always is), out is left and *size is DB_NONE. A normal
 * form longer than out (a multirange's) is written to *grown instead,
 * which the caller frees (db_free); grown NULL refuses it (54000). */
db_status_t db_pg_normal(db_t *db, int pg_type, const db_text_t *in, size_t offset, char out[DB_PG_TEXT],
                         size_t *size, char **grown);
/* The type's name, as pg_typeof writes it. */
const char *db_pg_type_name(int pg_type);
/* Whether text is one JSON value as PostgreSQL's json input reads it:
 * RFC 8259's grammar in valid UTF-8, any four hexadecimal digits after
 * \u, nesting as deep as memory allows (1, 0 if not, -1 out of memory;
 * jsonb_sql.c). */
int db_json_valid(db_t *db, const char *text, size_t n);
/* A normal form's binary form for the server (PostgreSQL's send), its
 * bytes or 0 for none (json's is its text); and back (receive), the
 * normal form's bytes or 0 for bad input. */
size_t db_pg_send(int pg_type, const db_text_t *in, unsigned char out[20]);
size_t db_pg_receive(int pg_type, const unsigned char *in, size_t n, char out[DB_PG_TEXT]);
/* A uuid's 16 bytes from any of PostgreSQL's input forms (1, else 0),
 * and its normal form (36 characters and a NUL). */
int db_uuid_read(const db_text_t *text, unsigned char *b);
void db_uuid_write(const unsigned char *b, char *out);

/* Enumerated types (CREATE TYPE ... AS ENUM): a label read from a column of
 * the type carries its position in zone (DB_ENUM_TAG | position), so
 * labels compare in the order the type declares them. */
#define DB_ENUM_TAG 0x2000
#define DB_ENUM_LABELS 0x1FFF
/* A value's position + 1 among its type's labels, 0 when untagged. */
#define db_enum_tag(v) ((v)->type == DB_TEXT && ((v)->zone & 0x6000) == DB_ENUM_TAG ? \
                        (int)((v)->zone & DB_ENUM_LABELS) + 1 : 0)
/* The labels of an enumerated domain, NULL for another domain or none. */
const char *db_enum_labels(db_t *db, const char *domain);
/* The position of text among labels, or -1. */
long db_enum_position(const char *labels, const db_text_t *text);

/* Collations (src/collate.c). A character string compared under a
 * collation other than the default carries it in zone: DB_COLLATE_TAG,
 * DB_COLLATE_EXPLICIT for a COLLATE clause, and the collation. Values in
 * tables carry none; a column's references put its collation on. */
enum {
    DB_COLLATE_DEFAULT,            /* UCS_BASIC: code points. */
    DB_COLLATE_NOCASE,             /* Canonical decomposition, case folded. */
    DB_COLLATE_NOACCENT,           /* ... and without combining marks. */
    DB_COLLATE_RTRIM,              /* Code points without trailing spaces. */
    DB_COLLATE_UNICODE,            /* Letters, then accents, then case, then code points. */
    DB_COLLATIONS
};
#define DB_COLLATE_TAG 0x5C00
#define DB_COLLATE_EXPLICIT 0x80
/* A value's collation tag (collation | explicit), 0 for none. */
#define db_collation_tag(v) ((v)->type == DB_TEXT && ((v)->zone & 0x7F00) == DB_COLLATE_TAG ? \
                             (int)((v)->zone & 0xFF) : 0)
/* The collation two tagged values compare under: an explicit one, else
 * the first operand's, else the second's. */
int db_collate_pick(int left, int right);
int db_collate_compare(int collation, const db_value_t *a, const db_value_t *b);
unsigned long db_collate_hash(int collation, const db_value_t *v);
/* A copy of text folded for LIKE under the collation, or 0 when LIKE
 * reads it as it is. */
int db_collate_folds(int collation);
db_status_t db_collate_fold(db_stmt_t *s, int collation, const db_text_t *in, db_text_t *out);

/* UNIQUE: a DSA Swiss map from the key tuple to the row position. With
 * NULLS DISTINCT (the default) a key containing NULL is not stored. Map
 * keys borrow TEXT from the rows they index. */
#define DB_MAX_UNIQUES 16
typedef struct db_unique {
    char *name;
    size_t count;                  /* Key width; also the hash function's state. */
    size_t columns[DB_MAX_COLUMNS];
    int nulls_not_distinct;
    int index;                     /* Made by CREATE UNIQUE INDEX, not a constraint. */
    int separate_wal;              /* Not in an earlier CREATE; written by its own journal entry. */
    int primary;                   /* The PRIMARY KEY, unless one INTEGER column (primary). */
    int overlaps;                  /* WITHOUT OVERLAPS the table's period: no map, checked after writes. */
    /* EXCLUDE [USING method] (column WITH operator, ...), checked after
     * writes as WITHOUT OVERLAPS is (overlaps set, no period): each key
     * column's operator (DB_EXCLUDE_*), and 1 + the method (DB_METHOD_*)
     * it names, 0 for another key. */
    unsigned char exclude[DB_MAX_COLUMNS];
    int exclusion;
    /* DEFERRABLE [INITIALLY DEFERRED]: a row whose key another row holds
     * in the map waits in extras (db_unique_extra_t), until either goes,
     * or until the key is checked: as statements end, or at COMMIT when
     * deferred (db_unique_pending). */
    int deferrable, initially_deferred;
    ds_vec_t extras;
    db_map_t extra_heads;          /* A key's first waiting row (unique.c). */
    int extras_lossy;              /* Its rows found by a scan of extras instead. */
    db_map_t map;
    /* The columns' collations: key cells compare and hash under them. */
    unsigned char collations[DB_MAX_COLUMNS];
    int collated;
    unsigned long stat_scans;      /* pg_stat_user_indexes: probes of this key. */
    double stat_last_scan;
    /* INCLUDE (columns): a covering key's other columns, outside the key,
     * kept to show and dump (a row keeps every column at hand anyway). */
    size_t include[DB_MAX_COLUMNS];
    size_t include_count;
    /* A key of several columns: an index of them that serves a prefix,
     * made when a statement first wants one (index.c, companions). */
    struct db_index *companion;
} db_unique_t;
/* Put a unique constraint's collations on the key cells of a probe. */
void db_unique_tag(const db_unique_t *u, db_value_t *key);
/* A row of a deferrable key that another row's key matches, the
 * transaction that wrote it (its txn_stamp) and the depth of the
 * statement that did (execute_depth): a statement checks its own and its
 * triggers', as it ends. */
typedef struct db_unique_extra {
    size_t position;
    unsigned long owner;
    int level;
    size_t next, prev;             /* The key's other waiting rows, DB_NONE at the ends. */
} db_unique_extra_t;

/* A secondary index (CREATE INDEX, src/index.c): the hash of a row's key
 * cells maps to the newest slot with that hash, and the slots of one hash
 * form a doubly linked chain through next and prev. */
typedef struct db_index_chains {
    db_map_t heads;          /* unsigned long hash -> size_t slot */
    size_t *next, *prev;
    size_t capacity;
} db_index_chains_t;

/* A walk over an index's ordered view in ORDER BY order (index.c): up to
 * two windows of positions, NULLs and values, each read up or down. */
typedef struct db_index_cursor {
    size_t lo[2], hi[2];
    int down[2];
    int segs, seg;
    size_t run, run_end;           /* Reading down: the run of equal values, read up. */
    unsigned long serial;          /* The view's arrangement the positions are in. */
} db_index_cursor_t;

typedef struct db_index {
    char *name;
    size_t count;
    size_t columns[DB_MAX_COLUMNS];
    db_index_chains_t chains;
    db_index_options_t options;    /* Its structures: map, order and method. */
    struct db_index_order *order;  /* The first column's values in order, once a range wanted them. */
    struct db_index_space *space; /* Optional dsa R-tree, discarded on mutation. */
    /* The points' extent when the R-tree was last dropped (spatial.c), a
     * guess for a cold index's shares: space_known when there is one. */
    double space_extent[4];
    long space_srid;
    int space_known;
    /* What steps a cold R-tree's build kept from saving, summed, in index
     * entries (db.c): its build is priced that much less, so a query met
     * often enough builds it. Built, it starts again from zero. */
    double space_missed;
    struct db_index_period *period; /* Optional dsa interval tree on (start, end) (period.c). */
    struct db_index_text *text;    /* Its tsvectors inverted, once a text search wanted them (fts.c). */
    struct db_index_json *json;    /* Its documents inverted, once @> or ? wanted them (jsonb_index.c). */
    struct db_index_vector *vector; /* USING hnsw: its graph, once a nearest-neighbour query wanted it (hnsw.c). */
    size_t vector_refused;          /* 1 + the rows its graph ran out of memory at, 0 if it did not. */
    unsigned long stat_scans;      /* pg_stat_user_indexes: its probes and range reads. */
    double stat_last_scan;
} db_index_t;
#define DB_MAX_INDEXES 32

/* An index being built while writes go on (CREATE INDEX CONCURRENTLY,
 * index.c): its chains hold the rows below next and every row from end
 * on, inserted since the build began, and writes keep those as any
 * index's; the rows between wait for the builder, which links each as it
 * then is, and writes leave them alone. restart: rows moved (VACUUM,
 * TRUNCATE), so the build starts over; failed: the table's columns
 * changed, so the build ends in an error. Not in the table's indexes,
 * so no plan uses it, until the statement runs again and publishes it. */
/* Whether writes to a table's rows have keys or indexes to keep: its
 * UNIQUE keys', its indexes', or a build's in progress. */
#define db_rows_keyed(t) (ds_vec_size(&(t)->uniques) || ds_vec_size(&(t)->indexes) || (t)->build)

typedef struct db_index_build {
    db_index_t *index;
    size_t next, end;
    int restart, failed;           /* failed: 1 the columns changed, 2 memory ran out. */
} db_index_build_t;
db_status_t db_index_build_begin(db_t *db, struct db_table *t, const char *name, const size_t *columns,
                                 size_t count, const db_index_options_t *options);
db_status_t db_index_build_rows(db_t *db, struct db_table *t, size_t budget, int *done);
void db_index_build_free(db_t *db, struct db_table *t);

/* A CHECK constraint keeps its SQL source. Statements that write the
 * table parse and compile it against their own row layout. */
typedef struct db_check {
    char *name;
    char *text;
    int separate_wal;              /* ALTER added it after the table's CREATE. */
} db_check_t;
/* A CHECK constraint ... NOT ENFORCED (F492) keeps its condition after this
 * comment: compiled, stored and shown, but never evaluated. */
#define DB_NOT_ENFORCED "/* NOT ENFORCED */ "
#define DB_NOT_ENFORCED_SIZE 19
#define db_check_enforced(text) (strncmp((text), DB_NOT_ENFORCED, DB_NOT_ENFORCED_SIZE) != 0)
/* A CHECK with a subquery (F671) keeps its condition after this comment
 * (and after NOT ENFORCED's): a statement that changes the table, or a
 * table the condition names, checks it over the whole table as it ends. */
#define DB_SUBQUERY_CHECK "/* SUBQUERY */ "
#define DB_SUBQUERY_CHECK_SIZE 15
#define db_check_condition(text) ((text) + (db_check_enforced(text) ? 0 : DB_NOT_ENFORCED_SIZE) + \
    (strncmp((text) + (db_check_enforced(text) ? 0 : DB_NOT_ENFORCED_SIZE), DB_SUBQUERY_CHECK, \
             DB_SUBQUERY_CHECK_SIZE) ? 0 : DB_SUBQUERY_CHECK_SIZE))
#define db_check_subquery(text) (!strncmp((text) + (db_check_enforced(text) ? 0 : DB_NOT_ENFORCED_SIZE), \
                                          DB_SUBQUERY_CHECK, DB_SUBQUERY_CHECK_SIZE))

typedef struct db_row_slot {
    db_value_t *stored;            /* The row, or an evicted row's handle (evict.c): use db_row_*. */
    unsigned long id;
} db_row_slot_t;
#define DB_ROW_ID_MAX 4294967295UL

/* An evicted row's handle (evict.c): odd, with the top bit set, so that
 * reading through it faults at once. */
#define DB_HANDLE_HIGH ((size_t)1 << (sizeof(size_t) * 8 - 1))
#define db_row_is_handle(p) (((size_t)(p) & 1) != 0)
#define db_make_handle(id) ((db_value_t *)(((size_t)(id) << 1) | DB_HANDLE_HIGH | 1))
#define db_handle_id(p) ((unsigned long)(((size_t)(p) & ~DB_HANDLE_HIGH) >> 1))
/* A slot's row, an evicted one brought back to stay until the next safe
 * point (NULL for a hole); or, for a reader that keeps nothing past its
 * next row, the row decoded into holder, which keeps it until then. */
#define db_row_get(db, t, slot) \
    (db_row_is_handle((slot)->stored) ? db_row_fault((db), (t), (slot)) : (slot)->stored)
#define db_row_peek(db, t, slot, holder) \
    (db_row_is_handle((slot)->stored) ? db_row_transient((db), (t), (slot), (holder)) : \
                                        (const db_value_t *)(slot)->stored)
typedef struct db_row_holder {
    db_value_t *row;
    size_t width;
} db_row_holder_t;

typedef enum db_info_kind {
    INFO_NONE, INFO_TABLES, INFO_COLUMNS, INFO_CONSTRAINTS, INFO_KEYS, INFO_CHECKS, INFO_VIEWS,
    INFO_SEQUENCES, INFO_REFERENTIAL, INFO_INDEXES, INFO_ROUTINES, INFO_PARAMETERS, INFO_TRIGGERS,
    INFO_DOMAINS, INFO_DOMAIN_CONSTRAINTS, INFO_ASSERTIONS, INFO_PERIODS, INFO_SCHEMATA,
    INFO_ELEMENT_TYPES, INFO_TABLE_PRIVILEGES, INFO_COLUMN_PRIVILEGES, INFO_USAGE_PRIVILEGES,
    INFO_ROUTINE_PRIVILEGES, INFO_ROLE_TABLE_GRANTS, INFO_APPLICABLE_ROLES, INFO_ENABLED_ROLES,
    INFO_ADMINISTRABLE_ROLES, INFO_MODULES, INFO_COMMENTS,
    INFO_COLLATIONS, INFO_CHARACTER_SETS, INFO_COLLATION_APPLICABILITY,
    INFO_SQL_FEATURES, INFO_SQL_PARTS, INFO_SQL_IMPLEMENTATION_INFO, INFO_SQL_SIZING,
    /* pg_catalog's views that drivers read (information_schema.c). */
    INFO_PG_CURSORS, INFO_PG_SETTINGS, INFO_PG_DATABASE, INFO_PG_NAMESPACE, INFO_PG_TABLES, INFO_PG_VIEWS,
    INFO_PG_STAT_TABLES, INFO_PG_LOCKS, INFO_PG_STAT_ACTIVITY, INFO_PG_STAT_ARCHIVER,
    INFO_PG_STAT_REPLICATION, INFO_PG_STAT_WAL_RECEIVER,
    /* pg_catalog's relations psql and introspection read (pg_catalog.c). */
    INFO_PG_CLASS, INFO_PG_ATTRIBUTE, INFO_PG_TYPE, INFO_PG_INDEX, INFO_PG_CONSTRAINT, INFO_PG_ATTRDEF,
    INFO_PG_AM, INFO_PG_ROLES, INFO_PG_AUTHID, INFO_PG_USER, INFO_PG_SHADOW, INFO_PG_AUTH_MEMBERS,
    INFO_PG_INHERITS, INFO_PG_DESCRIPTION, INFO_PG_POLICY, INFO_PG_TRIGGER, INFO_PG_PROC, INFO_PG_COLLATION,
    INFO_PG_SEQUENCE, INFO_PG_TABLESPACE, INFO_PG_LANGUAGE, INFO_PG_ENUM, INFO_PG_STATISTIC_EXT,
    INFO_PG_PUBLICATION, INFO_PG_PUBLICATION_REL, INFO_PG_PUBLICATION_NAMESPACE, INFO_PG_DEPEND,
    INFO_PG_REWRITE, INFO_PG_EXTENSION, INFO_PG_INDEXES, INFO_PG_MATVIEWS, INFO_PG_SEQUENCES,
    INFO_PG_STAT_STATEMENTS,
    INFO_DSADB_INDEXES,
    INFO_DSADB_STRUCTURES,
    INFO_PG_STATS,
    /* The statistics views monitoring tools read (monitor.c, pg_catalog.c). */
    INFO_PG_STAT_DATABASE, INFO_PG_STAT_DATABASE_CONFLICTS, INFO_PG_STAT_BGWRITER, INFO_PG_STAT_WAL,
    INFO_PG_STAT_INDEXES, INFO_PG_STATIO_TABLES, INFO_PG_STATIO_INDEXES, INFO_PG_REPLICATION_SLOTS,
    INFO_PG_PREPARED_XACTS, INFO_PG_STAT_USER_FUNCTIONS, INFO_PG_STAT_SYS_TABLES, INFO_PG_LS_WALDIR,
    INFO_PG_PREPARED_STATEMENTS,
    INFO_PG_PUBLICATION_TABLES, INFO_PG_SUBSCRIPTION,
    INFO_DSADB_BUFFER_POOL, INFO_DSADB_STORAGE, INFO_DSADB_ENGINES,
    INFO_DSADB_CUBES,              /* The cubes MDX reads (cube.c). */
    INFO_DSADB_INDEX_ADVICE,       /* Indexes the scans seen would have used (analyze.c). */
    INFO_DSADB_LEDGER,             /* Each ledger table's rows and hash (ledger.c). */
    INFO_DSADB_STORE,              /* The live store's files: sealed, compressed (live.c). */
    /* pg_catalog's relations of what dsadb has none of, empty, as pg_dump
     * and other tools read them (pg_catalog.c). */
    INFO_PG_OPERATOR, INFO_PG_OPCLASS, INFO_PG_OPFAMILY, INFO_PG_CONVERSION, INFO_PG_CAST, INFO_PG_AGGREGATE,
    INFO_PG_EVENT_TRIGGER, INFO_PG_TRANSFORM, INFO_PG_TS_PARSER, INFO_PG_TS_DICT, INFO_PG_TS_TEMPLATE,
    INFO_PG_TS_CONFIG, INFO_PG_TS_CONFIG_MAP, INFO_PG_FOREIGN_DATA_WRAPPER, INFO_PG_FOREIGN_SERVER,
    INFO_PG_FOREIGN_TABLE, INFO_PG_USER_MAPPING, INFO_PG_DEFAULT_ACL, INFO_PG_INIT_PRIVS,
    INFO_PG_LARGEOBJECT_METADATA, INFO_PG_PARTITIONED_TABLE, INFO_PG_SECLABEL, INFO_PG_SHSECLABEL,
    INFO_PG_SHDESCRIPTION, INFO_PG_RANGE, INFO_PG_SHDEPEND, INFO_PG_AMOP, INFO_PG_AMPROC, INFO_PG_SECLABELS
} db_info_kind_t;
db_info_kind_t db_pg_catalog_view(const char *name);
/* analyze.c: index advice. A scan of a table whose own condition on a
 * column no key or index leads with could have read an index instead:
 * how often, the rows it read and those the condition kept (estimated
 * as EXPLAIN (COSTS) does). In memory, kept by names; pg_stat_reset()
 * clears it. */
typedef struct db_advice {
    char *table, *column;          /* Owned. */
    int kind;                      /* 'e' equality, 'i' IN list, 'r' range, 'l' LIKE prefix. */
    unsigned long scans;
    double read, kept, probes, last;   /* Probes an index would make: an IN list's values. */
} db_advice_t;
#define DB_ADVICE_MIN_ROWS 1000
#define DB_ADVICE_LIMIT 1024
void db_advice_note(db_stmt_t *s);
void db_advice_free(db_t *db);
/* Whether a key or an index of the table leads with the column. */
int db_advice_indexed(const struct db_table *t, size_t column);
/* monitor.c: the counters' clock and hooks. */
double db_wall_seconds(void);
void db_stat_transaction_end(db_t *db, int committed);
void db_stat_temp_file(db_t *db, double bytes);
/* A TIMESTAMP or DATE and a TIMESTAMP WITH TIME ZONE: comparable, and
 * subtracted, the first read in the session's zone (value.c). */
int db_zone_mixed(int a, int b);
db_status_t db_compare_zoned(db_t *db, const db_value_t *a, const db_value_t *b, size_t offset, int *cmp);
void db_stat_wal_write(db_t *db, double bytes);
void db_stat_wal_sync(db_t *db, double ms);
void db_stat_checkpoint(db_t *db, double ms, unsigned long pages);
void db_stat_vacuumed(db_t *db, int automatic);
void db_stat_analyzed(db_t *db, struct db_table *t, int automatic);
unsigned long db_stat_xid(db_t *db, int assign);
void db_session_text_mode(db_session_t *s, int flag, int on);
db_status_t db_database_size(db_t *db, double *bytes);
/* pg_stat_reset (0), pg_stat_reset_shared's targets (1 bgwriter or
 * checkpointer, 2 wal, 3 archiver), one table's counters (table). */
void db_stat_reset(db_t *db, int shared, struct db_table *table);
/* pg_ls_waldir's rows: the log's files, their sizes and times. */
db_status_t db_wal_files(db_t *db, db_status_t (*row)(void *user, const char *name, double size, double time),
                         void *user);
void db_archive_reset_stats(db_t *db);
typedef struct db_info_field {
    const char *name;
    db_type_t type;
} db_info_field_t;
/* pg_catalog.c: the relations' kinds, fields and rows, and the functions. */
db_info_kind_t db_pg_catalog_kind(const char *name);
int db_pg_catalog_fields(db_info_kind_t kind, const db_info_field_t **fields, size_t *count);
/* 1 if a catalog's column is an int2vector or oidvector in PostgreSQL. */
int db_pg_catalog_vector(db_info_kind_t kind, const char *field);
struct db_table;
db_status_t db_pg_catalog_rows(db_t *db, struct db_table *view);
enum {
    PGF_FORMAT_TYPE, PGF_GET_EXPR, PGF_GET_INDEXDEF, PGF_GET_CONSTRAINTDEF, PGF_GET_VIEWDEF,
    PGF_FUNCTION_RESULT, PGF_FUNCTION_ARGUMENTS, PGF_ENCODING_TO_CHAR, PGF_OBJ_DESCRIPTION,
    PGF_COL_DESCRIPTION, PGF_GET_USERBYID, PGF_TABLE_IS_VISIBLE, PGF_IS_VISIBLE, PGF_FALSE, PGF_SAME,
    PGF_RELATION_SIZE, PGF_INDEXES_SIZE, PGF_SIZE_PRETTY, PGF_NULL_TEXT, PGF_SERIAL_SEQUENCE,
    PGF_REGCLASS, PGF_REGTYPE, PGF_REGNAMESPACE, PGF_REGROLE, PGF_REGPROC, PGF_QUOTE_IDENT,
    PGF_STAT_STATEMENTS_RESET, PGF_BACKEND_PID, PGF_CANCEL_BACKEND, PGF_TERMINATE_BACKEND, PGF_HASHTEXT,
    PGF_IS_IN_RECOVERY, PGF_CURRENT_WAL_LSN, PGF_LAST_WAL_REPLAY_LSN, PGF_LAST_XACT_REPLAY_TIMESTAMP,
    PGF_SWITCH_WAL, PGF_PROMOTE, PGF_WAL_LSN_DIFF, PGF_REPLAY_PAUSE, PGF_REPLAY_RESUME, PGF_REPLAY_PAUSED,
    PGF_REPLAY_PAUSE_STATE, PGF_RELOAD_CONF, PGF_DATABASE_SIZE, PGF_START_TIME, PGF_TXID_CURRENT,
    PGF_TXID_IF_ASSIGNED, PGF_STAT_RESET, PGF_STAT_RESET_SHARED, PGF_STAT_RESET_TABLE,
    PGF_LEDGER_DIGEST, PGF_LEDGER_VERIFY, PGF_ACLDEFAULT, PGF_FUNCTION_SQLBODY, PGF_REPLICA_IDENTITY_INDEX,
    PGF_HAS_TABLE, PGF_HAS_SCHEMA, PGF_HAS_DATABASE, PGF_HAS_ROLE, PGF_TRIGGER_DEPTH, PGF_FUNCTION_IDENTITY,
    PGF_NOTIFY, PGF_TRIGGERDEF, PGF_TABLE_SIZE, PGF_TOTAL_SIZE
};
/* A pg_catalog function's code for name with args arguments, or -1; its result type. */
int db_pg_function(const char *name, size_t args);
int db_pg_function_type(int code);
struct db_stmt;
struct db_instruction;
db_status_t db_pg_function_call(struct db_stmt *s, const struct db_instruction *ins, const db_value_t *args,
                                db_value_t *out);
/* 'name'::regclass (kind PGF_REGCLASS, PGF_REGTYPE, ...): its oid. */
db_status_t db_pg_lookup_oid(db_t *db, int kind, const char *name, long *out);
/* Whether regproc names a function this database has (pg_catalog.c). */
int db_pg_regproc_known(db_t *db, const char *name);
long db_pg_name_oid(const char *name);
long db_pg_table_oid(db_t *db, const struct db_table *t);
long db_pg_role_oid(const char *name);

/* A sequence generator (SQL:2023 T176), standalone or behind an identity
 * column (T174). Numbers are BIGINT values; next values are not undone by
 * ROLLBACK. Live databases log a reservation ahead of the values handed
 * out, so a restart skips values rather than reusing them. */
typedef struct db_sequence {
    db_value_t start, increment, minimum, maximum, current;
    db_value_t reserved;           /* Highest value the WAL already covers. */
    db_value_t last;               /* CURRVAL: the latest NEXTVAL of this session. */
    db_type_t type;                /* DB_INTEGER (with smallint) or DB_BIGINT */
    int smallint, cycle, called, has_reserved, has_last;
    /* An engine thread's copy: a write it captures drew from its table's
     * range (drawn: count values, the first of them range_first), or found
     * it missing, spent or low (wanted). */
    db_value_t range_first;
    unsigned long range_count;
    int range_wanted, range_drawn;
} db_sequence_t;

/* A sequence's values that a primary and its engine threads' copies draw
 * in turn (sequence.c), next to end by step, under the server's lock: one
 * order for all, as one sequence's. The primary's table holds it while
 * the sequence's state is end; a setval, restart or new definition there
 * makes it dead, never filled again, and the copies take the next. */
struct db_sequence_range {
    db_range_lock_t lock;
    db_value_t next, end, step;
    unsigned long left, size, refs;
    int open, dead;
};

typedef struct db_sequence_def {
    char *sequence_name;           /* An identity's SEQUENCE NAME (PostgreSQL's): its catalog key. */
    int has_type, has_start, has_increment, has_min, has_max, no_min, no_max;
    int has_cycle, cycle, restart, has_restart_value;
    db_type_t type;
    int smallint;
    db_value_t start, increment, minimum, maximum, restart_value;
} db_sequence_def_t;

/* A stored generated column (T175): its value is computed from the other
 * columns of the row by every write, from the stored expression source. */
typedef struct db_generated {
    size_t column;
    char *text;
} db_generated_t;

/* A referential constraint (FOREIGN KEY ... REFERENCES). The child table
 * owns it; `parent` is resolved by name after a database loads. */
#define DB_MAX_FOREIGN_KEYS 16
typedef enum db_ref_action {
    REF_NO_ACTION, REF_RESTRICT, REF_CASCADE, REF_SET_NULL, REF_SET_DEFAULT
} db_ref_action_t;
typedef struct db_foreign_key {
    char *name;
    size_t count;
    size_t columns[DB_MAX_COLUMNS];
    struct db_table *parent;
    char *parent_name;             /* Until resolution while loading. */
    size_t parent_columns[DB_MAX_COLUMNS];
    int on_delete, on_update, match_full;
    int deferrable, initially_deferred;
    int temporal;                  /* PERIOD: the child's period lies within its parents' (T181). */
    int separate_wal;              /* ALTER added it after the table's CREATE. */
} db_foreign_key_t;

/* SET CONSTRAINTS in the open transaction (reference.c): a constraint (a
 * foreign key, or an assertion's table), or NULL for ALL, set DEFERRED
 * (1) or IMMEDIATE (0). The latest that names a constraint decides. */
typedef struct db_constraint_mode {
    const void *constraint;
    int deferred;
} db_constraint_mode_t;

/* An INTEGER primary key's row positions (keymap.c): runs of keys in
 * order, read by subtraction, and a map for the rest. */
#define DB_KEY_RUNS 16
#define DB_KEY_GAP 64
typedef struct db_key_run {
    unsigned long first;           /* The key of slots[0]. */
    size_t count, capacity;
    size_t *slots;                 /* A row position, or DB_NONE. */
} db_key_run_t;

typedef struct db_keymap {
    ds_rh_map_t map;               /* Keys no run holds. */
    db_key_run_t runs[DB_KEY_RUNS];
    size_t run_count, size;
    struct db *db;
} db_keymap_t;

/* ANALYZE's statistics of a column (analyze.c), as pg_stats shows them. */
typedef struct db_column_stats {
    int type;                      /* The column's type when analyzed. */
    short tag;                     /* A TEXT column's collation tag. */
    double null_frac, width;
    double distinct;               /* Distinct non-NULL values; -1 unknown. */
    double correlation;
    int correlated;
    size_t mcv_count, bounds;
    db_value_t *mcv;               /* The most common values, most common first. */
    double *mcv_freq;              /* Their fractions of the rows. */
    db_value_t *histogram;         /* bounds values: equi-depth buckets of the others. */
} db_column_stats_t;

typedef struct db_table_stats {
    double rows;                   /* Live rows when analyzed. */
    unsigned long changes;         /* Committed changes to the table then. */
    size_t width;
    unsigned long sampled;         /* Rows read. */
    int automatic;                 /* Made by the planner, not ANALYZE. */
    db_column_stats_t *columns;
} db_table_stats_t;

typedef struct db_table {
    db_info_kind_t info;
    db_table_stats_t *stats;       /* ANALYZE's, or the planner's (analyze.c); NULL none. */
    /* pg_stat_user_tables: reads by scan and by index since open, rows
     * read by scans, and the committed rows inserted, updated, deleted. */
    unsigned long stat_scans, stat_index_scans, stat_scanned, stat_inserted, stat_updated, stat_deleted;
    /* PostgreSQL 16's other columns (monitor.c): rows fetched by key, the
     * primary key's lookups, the changes when last analyzed and the
     * inserts when last vacuumed, the counts and times of both, and the
     * times of the last scans. */
    unsigned long stat_index_fetched, stat_pk_scans, stat_mods_at_analyze, stat_ins_at_vacuum;
    unsigned long stat_vacuums, stat_autovacuums, stat_analyzes, stat_autoanalyzes;
    double stat_last_scan, stat_last_index_scan, stat_last_pk_scan, stat_last_vacuum, stat_last_autovacuum,
           stat_last_analyze, stat_last_autoanalyze;
    /* Changes with every write to the rows; the column mirror built from
     * them (columnar.c) is current while it is the same. */
    unsigned long write_serial;
    /* The part of write_serial that counts pure appends: INSERTs whose
     * rows went past the end of the rows, changing no row before them.
     * Every other bump is an edit, so a site nobody marked is safe. */
    unsigned long append_serial;
    struct db_column_mirror *mirror;
    /* The storage policy (storage_policy.c), cached with the hidden
     * table's write serial. */
    int storage;
    const void *storage_source;
    unsigned long storage_serial;
    /* Whether it is a ledger table (ledger.c), cached the same way. */
    int ledger;
    const void *ledger_source;
    unsigned long ledger_serial;
    /* An incremental materialized view reads it (incremental.c): its
     * views' cache was built with this serial. */
    unsigned long ivm_serial;
    char *name;
    ds_vec_t columns;
    size_t star_columns;           /* When set, * lists only the first ones (CONNECT BY's). */
    struct db_disk_table *disk;    /* Page ranges and sparse edits on a paged reader. */
    struct db_table_cache *cache;  /* The buffer pool's clock and count of evicted rows (evict.c). */
    unsigned long stat_heap_hit, stat_heap_read; /* Its evicted rows' pages found in the pool, read. */
    ds_vec_t rows;                 /* db_row_slot_t, in increasing ID order. */
    unsigned long last_id;
    size_t holes;                  /* Deleted row slots keep physical ordinals stable. */
    size_t plan_refs;
    int detached;
    /* A temporary table (SQL:2023 11.3): 1 global, 2 local, 3 TEMP/TEMPORARY.
     * Its rows and definition live with the connection: never in a
     * snapshot or the live store. on_commit_delete empties it at COMMIT. */
    int temporary, on_commit_delete;
    size_t primary;
    char *primary_name;            /* The INTEGER primary key's declared name, or NULL: table_pkey. */
    char *period_name;             /* The application-time period (PERIOD FOR), or NULL. */
    size_t period_start, period_end;
    db_keymap_t index;             /* Eight-byte signed key -> size_t row position. */
    ds_vec_t checks;               /* db_check_t, in declaration order. */
    /* Largest primary key ever stored, for keys an INSERT omits. It only
     * grows, and it is rebuilt from the stored keys when a database opens. */
    db_key_t key_high;
    int has_key_high;
    char *view_text;               /* A view: its query, expanded where it is read. */
    char *enum_labels;             /* An enumerated domain's labels (db_enum_labels), once read. */
    int enum_read;
    /* A composite type's fields (db_composite_shape), once read: a table
     * of no rows, outside the catalog, whose columns they are. */
    struct db_table *shape;
    unsigned long version;         /* Changes when the column layout changes. */
    ds_vec_t uniques;              /* db_unique_t *, stable addresses for the hasher. */
    db_sequence_t *sequence;       /* A standalone sequence: no columns or rows. */
    db_sequence_t *identity;       /* The identity column's generator, if any. */
    db_sequence_range_t *range;    /* Its values shared with engine threads' copies (sequence.c), or NULL. */
    size_t identity_column;
    int identity_always;           /* GENERATED ALWAYS rather than BY DEFAULT. */
    ds_vec_t generated;            /* db_generated_t, in column order. */
    ds_vec_t foreign_keys;         /* db_foreign_key_t *, this table as the child. */
    ds_vec_t indexes;              /* db_index_t * */
    struct db_key_order *key_order; /* Ordered key view (keyorder.c), or NULL. */
    struct db_index_build *build;  /* An index CREATE INDEX CONCURRENTLY builds (index.c), or NULL. */
    /* A derived table whose rows all come from blocks freed together
     * (db.c): the blocks, the free room in the newest, and its size. */
    int rows_in_blocks;
    void *row_blocks;
    char *row_cursor;
    size_t row_room, row_block_bytes;
    /* After a background compaction (background.c): its slots as the live
     * store numbers them, which drops the holes the compaction's image
     * dropped; NULL when they are the store's (db_slot_map_t). */
    const struct db_slot_map *store_slots;
    /* Statements whose change of its rows is under way (db.c): an
     * UPDATE's, DELETE's, MERGE's or upsert's edits not made, and another
     * change of its rows meanwhile (by a BEFORE trigger or a function the
     * statement runs) fails (27000); an INSERT's rows not stored yet, and
     * only TRUNCATE fails (55006). */
    unsigned int changing, inserting;
} db_table_t;

/* The INTEGER primary keys of a resident table in ascending order, built
 * when a statement first wants key order and kept current by inserts.
 * The primary-key map stays the authority: readers skip a key it lacks. */
typedef struct db_key_order {
    ds_vec_t keys;                 /* db_key_t, strictly ascending. */
    ds_vec_t pending;              /* db_key_t stored out of order, unsorted. */
    unsigned long version;         /* The table layout the view was built for. */
} db_key_order_t;

/* One allocation holds the counted TEXT payloads of a retained tuple. */
typedef struct db_text_block {
    struct db_text_block *next;
    size_t size;
} db_text_block_t;

typedef struct db_chunk {
    ds_arena_t arena;
    struct db_chunk *next;
} db_chunk_t;

typedef enum db_op {
    OP_LITERAL, OP_COLUMN, OP_SET_FIELD, OP_PARAM, OP_AGG, OP_GROUP, OP_STAR, OP_DEFAULT, OP_CLOCK, OP_ROW_ID,
    /* A system-versioned row's start: the transaction's time. */
    OP_ROW_START,
    /* Window leaves read a buffered tuple: a computed window result, a
     * phase-one input or a finished output cell named by a QUALIFY alias.
     * In the syntax tree OP_WINDOW owns its arguments. */
    OP_WINDOW, OP_SLOT, OP_OUTPUT,
    /* A correlated subquery reads an enclosing row's value through OP_OUTER;
     * the enclosing statement evaluates it as an operand of OP_SUBQUERY. */
    OP_OUTER,
    /* An SQL variable or parameter of the running routine (SQL/PSM): index
     * is its slot in db->frame, constant for one execution. */
    OP_VARIABLE,
    /* A simple CASE's operand as its WHEN predicates read it (F262/F263);
     * index is the distance back to the operand's code. */
    OP_CASE_VALUE,
    OP_NEG, OP_POS, OP_NOT, OP_IS_NULL, OP_IS_NOT_NULL,
    OP_IS_TRUE, OP_IS_FALSE, OP_IS_UNKNOWN, OP_IS_NOT_TRUE, OP_IS_NOT_FALSE, OP_IS_NOT_UNKNOWN,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_REM,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE, OP_DISTINCT, OP_NOT_DISTINCT, OP_AND, OP_OR,
    /* Variable-arity expressions store their operand count in index. */
    OP_ABS, OP_SIGN, OP_MOD, OP_OCTETS, OP_CHARS, OP_TRIM, OP_LTRIM, OP_RTRIM,
    OP_NULLIF, OP_GREATEST, OP_LEAST, OP_COALESCE, OP_CASE, OP_SIMPLE_CASE,
    /* CASE operand WHEN predicate THEN result ... ELSE result END. */
    OP_EXTENDED_CASE,
    OP_ROW_COMPARE, OP_ROW_ANY, OP_ROW_ALL, OP_ROW_BETWEEN, OP_ROW_BETWEEN_SYMMETRIC, OP_ANY_VALUES, OP_ALL_VALUES, OP_IN, OP_BETWEEN, OP_BETWEEN_SYMMETRIC, OP_ILIKE, OP_LIKE, OP_SIMILAR, OP_SUBSTRING_SIMILAR, OP_SUBSTRING, OP_POSITION, OP_CAST, OP_ROUND, OP_TRUNC, OP_FLOOR, OP_CEIL,
    OP_LEFT, OP_RIGHT, OP_STARTS_WITH, OP_ENDS_WITH, OP_BITS,
    OP_GCD, OP_LCM, OP_POWER, OP_FACTORIAL, OP_CONCAT, OP_PIPE, OP_CONCAT_WS, OP_UPPER, OP_LOWER, OP_REPEAT, OP_REVERSE, OP_REPLACE, OP_SPLIT_PART, OP_HEX, OP_UNHEX, OP_INITCAP, OP_TRANSLATE, OP_LPAD, OP_RPAD, OP_OVERLAY, OP_TYPEOF,
    OP_PG_TYPEOF,                  /* pg_typeof's name of a value's type, as PostgreSQL's. */
    OP_SCALE, OP_MIN_SCALE, OP_TRIM_SCALE, /* PostgreSQL's numeric scale functions (numeric.c). */
    OP_FORMAT,                     /* PostgreSQL's format(text, ...) (string.c). */
    OP_TRY_CAST,
    /* expr COLLATE name: one operand; value.u.basic.integer the tag. */
    OP_COLLATE,
    OP_ENUM,                       /* A label of the enumerated type whose labels are value's text. */
    OP_ASCII, OP_CHR, OP_WIDTH_BUCKET, OP_ENCODE, OP_DECODE,
    OP_BITAND, OP_BITOR, OP_BITXOR, OP_BITNOT, OP_SHIFT_LEFT, OP_SHIFT_RIGHT, OP_BIT_COUNT,
    OP_RANDOM, OP_UUID, OP_MD5, OP_SHA256, OP_SHA1, OP_CRC32, /* digest.c */
    OP_TO_CHAR, OP_TO_DATE, OP_TO_TIMESTAMP, OP_TO_NUMBER, OP_TO_HEX, /* format.c */
    /* DOUBLE PRECISION functions, contiguous from OP_SQRT to OP_PI. */
    OP_SQRT, OP_CBRT, OP_EXP, OP_LN, OP_LOG10, OP_LOG, OP_SIN, OP_COS, OP_TAN, OP_COT,
    OP_ASIN, OP_ACOS, OP_ATAN, OP_ATAN2, OP_SINH, OP_COSH, OP_TANH, OP_DEGREES, OP_RADIANS, OP_PI,
    /* EXTRACT fields: date fields to OP_ISOYEAR, time fields to OP_MICROSECOND, then EPOCH. */
    OP_YEAR, OP_MONTH, OP_DAY, OP_QUARTER, OP_DOY, OP_ISODOW, OP_DOW, OP_DECADE, OP_CENTURY, OP_MILLENNIUM,
    OP_WEEK, OP_ISOYEAR,
    OP_HOUR, OP_MINUTE, OP_SECOND, OP_MILLISECOND, OP_MICROSECOND, OP_EPOCH,
    OP_TZ_HOUR, OP_TZ_MINUTE,      /* EXTRACT TIMEZONE_HOUR and TIMEZONE_MINUTE, */
    OP_TZ_SECONDS,                 /* and PostgreSQL's TIMEZONE, in seconds, */
    OP_JULIAN,                     /* and its JULIAN, the day's number and fraction. */
    OP_MAKE_DATE, OP_MAKE_TIME, OP_MAKE_TIMESTAMP, OP_DATE_TRUNC, OP_TIMESTAMPADD, OP_TIMESTAMPDIFF, OP_LAST_DAY, OP_DAYS_IN_MONTH, OP_LEAP_YEAR,
    OP_MAKE_TIMESTAMPTZ,           /* PostgreSQL's (year, month, day, hour, min, sec [, zone]). */
    /* Oracle's ADD_MONTHS and MONTHS_BETWEEN; SQL Server's DATEDIFF, which
     * counts the unit's boundaries crossed (the unit in value). */
    OP_ADD_MONTHS, OP_MONTHS_BETWEEN, OP_DATEDIFF,
    /* PostgreSQL's DATE_BIN (stride, source, origin) and TimescaleDB's
     * TIME_BUCKET (width, source[, origin or offset]). */
    OP_DATE_BIN, OP_TIME_BUCKET,
    /* PostgreSQL's interval functions: justify_hours, justify_days,
     * justify_interval, age (two datetimes; the parser gives age(x) the
     * current date first) and make_interval (years, months, weeks, days,
     * hours, mins, secs; the parser fills in zeros). */
    OP_JUSTIFY_HOURS, OP_JUSTIFY_DAYS, OP_JUSTIFY_INTERVAL, OP_AGE, OP_MAKE_INTERVAL,
    /* SQLite's date, time, datetime, julianday, unixepoch and strftime
     * (sqlite_dates.c): a time value and modifiers (strftime's format
     * first); value.u.basic.integer set when 'subsec' is among them. */
    OP_SQLITE_DATE, OP_SQLITE_TIME, OP_SQLITE_DATETIME, OP_SQLITE_JULIANDAY, OP_SQLITE_UNIXEPOCH,
    OP_SQLITE_STRFTIME,
    /* MySQL's WEEK and YEARWEEK (date[, mode]), Oracle's TRUNC (datetime[,
     * format]), SQL Server's DATEPART and DATENAME (part in
     * value.u.basic.integer, a DB_DATEPART_*): dialect_dates.c. */
    OP_MYSQL_WEEK, OP_MYSQL_YEARWEEK, OP_ORACLE_TRUNC, OP_DATEPART, OP_DATENAME,
    /* MySQL's DATE_ADD and DATE_SUB (datetime, interval) with an interval
     * of days or longer: a DATE stays a DATE; value.u.basic.integer is 1
     * to subtract. */
    OP_MYSQL_DATE_ADD,
    /* DB2's RAISE_ERROR (sqlstate, message): fails the statement with
     * that SQLSTATE and message where it is evaluated (in a CASE). */
    OP_RAISE_ERROR,
    OP_AT_ZONE,                    /* datetime AT TIME ZONE zone (two operands) or AT LOCAL (one). */
    /* XQuery regular expressions (F841-F847), contiguous. Operands: subject,
     * pattern, flags, then per function start, occurrence, group, AFTER or
     * the replacement; value.u.basic.integer holds the mode bits. */
    OP_LIKE_REGEX, OP_OCCURRENCES_REGEX, OP_POSITION_REGEX, OP_SUBSTRING_REGEX, OP_TRANSLATE_REGEX,
    /* PostgreSQL's regexp_match and regexp_split_to_array (text[]), and
     * regexp_matches' count of rows and n-th row (regex.c). */
    OP_REGEXP_MATCH, OP_REGEXP_SPLIT, OP_REGEXP_MATCHES, OP_REGEXP_NTH,
    /* TABLESAMPLE (T613): ROW_ID, percentage, REPEATABLE seed or NULL; SYSTEM in value. */
    OP_SAMPLE,
    /* A user function: operands are its arguments; value.u.call has the body. */
    OP_CALL,
    /* (start, end or interval) OVERLAPS (start, end or interval): four operands. */
    OP_OVERLAPS,
    /* A value cast to a domain: one operand; value.u.rules checks it. */
    OP_DOMAIN,
    /* PERIOD (start, end), only inside a period predicate; and a period
     * predicate: the start and end of each side (or start, end and a point
     * for CONTAINS), value.u.basic.integer the relation and flags below. */
    OP_PERIOD, OP_PERIOD_PREDICATE,
    /* NORMALIZE(text) and text IS NORMALIZED; the form in value.u.basic.integer
     * (0 NFC, 1 NFD, 2 NFKC, 3 NFKD). */
    OP_NORMALIZE, OP_IS_NORMALIZED,
    /* Row pattern recognition (MATCH_RECOGNIZE), no operands; value.u.pattern
     * locates a row of the match: a column of it, whether it exists, its
     * variable, the match number, or an aggregate over the variable's rows.
     * OP_MR_NAV is FIRST, LAST, PREV or NEXT before it is rewritten. */
    OP_MR_COLUMN, OP_MR_EXISTS, OP_MR_CLASSIFIER, OP_MR_MATCH_NUMBER, OP_MR_AGG, OP_MR_NAV,
    /* Collections (SQL:2023 4.10), collection.c: the constructors of their
     * operands; an element by position (OP_ELEMENT_OR_NULL is NULL out of
     * range, for UNNEST); CARDINALITY; ARRAY_MAX_CARDINALITY (a column's
     * declared maximum in value.u.basic.integer, or 0); TRIM_ARRAY; the
     * multiset operators (ALL in value.u.basic.integer); SET; ELEMENT;
     * MEMBER OF; SUBMULTISET OF; IS A SET; IS EMPTY; and an array with one
     * element replaced (UPDATE ... SET a[i] = v). Array || array is OP_PIPE. */
    OP_ARRAY, OP_MULTISET, OP_ELEMENT_AT, OP_ELEMENT_OR_NULL, OP_CARDINALITY, OP_MAX_CARDINALITY,
    OP_TRIM_ARRAY, OP_MULTISET_UNION, OP_MULTISET_INTERSECT, OP_MULTISET_EXCEPT, OP_MULTISET_SET,
    OP_MULTISET_ELEMENT, OP_MEMBER_OF, OP_SUBMULTISET, OP_IS_A_SET, OP_IS_EMPTY,
    /* PostgreSQL's STRING_TO_ARRAY, ARRAY_TO_STRING, ARRAY_POSITION,
     * ARRAY_REMOVE and ARRAY_REPLACE. */
    OP_STRING_TO_ARRAY, OP_ARRAY_TO_STRING, OP_ARRAY_POSITION, OP_ARRAY_REMOVE, OP_ARRAY_REPLACE,
    /* A catalog vector (int2vector, oidvector: text here, as PostgreSQL
     * prints them, "2 1") as an INTEGER ARRAY; an array as it is. */
    OP_VECTOR_ARRAY,
    /* PostgreSQL's arrays: a @> b (every element of b in a), a <@ b and
     * a && b (an element in common), as sets of their elements. */
    OP_ARRAY_CONTAINS, OP_ARRAY_CONTAINED, OP_ARRAY_OVERLAP,
    /* PostgreSQL's a[lo:hi]: value.u.basic.integer has 1 when lo is
     * given and 2 when hi is (each then an operand, in order). */
    OP_ARRAY_SLICE,
    /* PostgreSQL's ARRAY_POSITIONS, ARRAY_FILL, and its 18's ARRAY_REVERSE
     * and ARRAY_SORT. */
    OP_ARRAY_POSITIONS, OP_ARRAY_FILL, OP_ARRAY_REVERSE, OP_ARRAY_SORT,
    OP_ARRAY_ASSIGN,
    /* Vectors (vector.c): <->, <=>, <#> and INNER_PRODUCT, <+>, the
     * operator <=> (cosine distance, or MySQL's NULL-safe equality), and
     * VECTOR_DIMS, VECTOR_NORM and L2_NORMALIZE. */
    OP_L2_DISTANCE, OP_COSINE_DISTANCE, OP_NEG_INNER_PRODUCT, OP_INNER_PRODUCT, OP_L1_DISTANCE,
    OP_SPACESHIP, OP_VECTOR_DIMS, OP_VECTOR_NORM, OP_L2_NORMALIZE,
    /* Full-text search (fts.c): TO_TSVECTOR ... STRIP, @@, CAST to
     * tsvector and tsquery, and MySQL's MATCH ... AGAINST. */
    OP_TO_TSVECTOR, OP_TO_TSQUERY, OP_PLAINTO_TSQUERY, OP_PHRASETO_TSQUERY, OP_WEBSEARCH_TO_TSQUERY,
    OP_TSVECTOR_IN, OP_TSQUERY_IN, OP_TS_MATCH, OP_TS_RANK, OP_SETWEIGHT, OP_STRIP, OP_TS_HEADLINE,
    /* TS_RANK_BM25 (vector, query [, k1 [, b]]): value.u.basic.integer is
     * 1 + the position of the text index whose statistics it reads (plan.c
     * binds it), 0 for none. RRF (k, rank...): reciprocal rank fusion. */
    OP_TS_RANK_BM25, OP_RRF,
    OP_MATCH_AGAINST,
    /* Spatial functions (spatial.c): OP_ST_GEOMFROMTEXT to OP_MBR_EQUALS. */
    OP_SET_CONFIG,                 /* PostgreSQL's set_config(name, value, local): the value. */
    OP_CURRENT_SETTING,            /* current_setting(name [, missing_ok]): an engine setting's text. */
    OP_PG_CATALOG,                 /* A pg_catalog function (pg_catalog.c); value: its PGF_ code. */
    OP_ADVISORY,                   /* An advisory lock function (advisory.c); value: its code. */
    OP_CQL,                        /* A function of the CQL front end (cql_functions.c); value: its code. */
    OP_CONTRIB,                    /* A function of PostgreSQL's contrib modules (contrib.c); value: its code. */
    /* PostgreSQL's x op ANY (array) and x op ALL (array): two operands,
     * the comparison in value.u.basic.integer. */
    OP_ANY_ARRAY, OP_ALL_ARRAY,
    OP_ST_GEOMFROMTEXT, OP_ST_POINTFROMTEXT, OP_ST_LINEFROMTEXT, OP_ST_POLYFROMTEXT, OP_ST_MPOINTFROMTEXT,
    OP_ST_MLINEFROMTEXT, OP_ST_MPOLYFROMTEXT, OP_ST_GEOMCOLLFROMTEXT,
    OP_ST_POINT, OP_ST_MAKEENVELOPE, OP_ST_MAKELINE, OP_ST_SETSRID, OP_ST_SRID, OP_ST_ASTEXT, OP_ST_ASEWKT,
    OP_ST_X, OP_ST_Y, OP_ST_XMIN, OP_ST_XMAX, OP_ST_YMIN, OP_ST_YMAX, OP_ST_GEOMETRYTYPE, OP_GEOMETRYTYPE,
    OP_ST_NUMPOINTS, OP_ST_NPOINTS, OP_ST_POINTN, OP_ST_STARTPOINT, OP_ST_ENDPOINT, OP_ST_NUMGEOMETRIES,
    OP_ST_GEOMETRYN, OP_ST_EXTERIORRING, OP_ST_NUMINTERIORRINGS, OP_ST_INTERIORRINGN, OP_ST_ISEMPTY,
    OP_ST_ISCLOSED, OP_ST_DIMENSION, OP_ST_ENVELOPE, OP_ST_AREA, OP_ST_LENGTH, OP_ST_PERIMETER, OP_ST_CENTROID,
    OP_ST_DISTANCE, OP_ST_DISTANCESPHERE, OP_ST_DISTANCE_SPHERE,
    OP_ST_INTERSECTS, OP_ST_DISJOINT, OP_ST_CONTAINS, OP_ST_WITHIN, OP_ST_COVERS, OP_ST_COVEREDBY, OP_ST_EQUALS,
    OP_ST_TOUCHES, OP_ST_DWITHIN, OP_MBR_CONTAINS, OP_MBR_WITHIN, OP_MBR_INTERSECTS, OP_MBR_DISJOINT,
    OP_MBR_EQUALS,
    /* JSONB (jsonb_sql.c), PostgreSQL's: -> ->> #> #>> @> <@ ? ?| ?& #-,
     * || and - on documents, and the jsonb functions. */
    OP_JSONB_GET, OP_JSONB_GET_TEXT, OP_JSONB_PATH, OP_JSONB_PATH_TEXT, OP_JSONB_CONTAINS, OP_JSONB_CONTAINED,
    OP_JSONB_EXISTS, OP_JSONB_EXISTS_ANY, OP_JSONB_EXISTS_ALL, OP_JSONB_DELETE_PATH, OP_JSONB_CONCAT,
    OP_JSONB_DELETE, OP_JSONB_TYPEOF, OP_JSONB_ARRAY_LENGTH, OP_JSONB_EXTRACT_PATH, OP_JSONB_EXTRACT_PATH_TEXT,
    OP_JSONB_SET, OP_JSONB_INSERT, OP_JSONB_STRIP_NULLS, OP_JSONB_PRETTY, OP_JSONB_BUILD_OBJECT,
    OP_JSONB_BUILD_ARRAY,
    /* jsonpath (jsonpath.c): jsonb @? path and jsonb @@ path, silent; and
     * jsonb_path_exists, _match, _query_first and _query_array, with
     * $variables and errors unless silent; CAST(text AS jsonpath), the
     * path checked and written as PostgreSQL writes it. */
    OP_JSONB_PATH_EXISTS, OP_JSONB_PATH_MATCH, OP_JSONB_PATH_EXISTS_FN, OP_JSONB_PATH_MATCH_FN,
    OP_JSONB_PATH_QUERY_FIRST, OP_JSONB_PATH_QUERY_ARRAY, OP_JSONPATH_IN,
    /* Inside the queries JSONB's set-returning functions are read as, and
     * jsonb_object_agg's argument: items(j, kind), the n-th member's key,
     * value or text (key order) or element, and the (key, value) pair. */
    OP_JSONB_ITEMS, OP_JSONB_ITEM_KEY, OP_JSONB_ITEM_VALUE, OP_JSONB_ITEM_TEXT, OP_JSONB_PAIR,
    /* json_split(j, kind): a json value's items read once, as a JSONB
     * array those queries read by position (jsonb_sql.c). */
    OP_JSON_SPLIT,
    OP_JSON_IN,                    /* CAST(x AS json): a document's text, or a string checked as JSON. */
    OP_TO_JSONB,
    OP_PAIR,                       /* Binary set function arguments (Y, X). */
    OP_NEXTVAL, OP_CURRVAL, OP_SETVAL,
    OP_SUBQUERY,
    OP_GROUPING,                   /* Constant bit mask, fixed after grouping is bound. */
    OP_JSON_VALUE, OP_JSON_EXISTS, OP_JSON_QUERY, OP_IS_JSON, OP_JSON_ARRAY,
    OP_JSON_OBJECT, OP_JSON_FORMAT, OP_JSON_SERIALIZE, /* Text JSON operations. */
    OP_JSON_TYPE,                  /* json_type(document, path): the item's JSON type, or NULL. */
    OP_JSON_SET,                   /* json_set(document, path, json): the item replaced or added. */
    OP_JSON_REMOVE,                /* json_remove(document, path): the item taken out. */
    /* The aggregation pipeline's values (docvalue.c): a document value's
     * JSON text (NULL: missing) in MongoDB's meaning. */
    OP_DOC_RANK, OP_DOC_COMPARE, OP_DOC_NUMBER, OP_DOC_STRING, OP_DOC_TRUTH, OP_DOC_TYPE, OP_DOC_CHECK,
    OP_DOC_ROUND, OP_DOC_SIZE, OP_DOC_ELEMENT, OP_DOC_IN, OP_DOC_CONCAT, OP_DOC_IF_NULL, OP_DOC_TO_STRING,
    OP_DOC_TO_NUMBER, OP_DOC_MATCHES, OP_DOC_FILTER, OP_DOC_PUSH, OP_DOC_ADD_TO_SET, OP_DOC_PULL, OP_DOC_PULL_ALL,
    OP_DOC_POP, OP_DOC_ARRAY_UPDATE,
    /* Composite values (record.c): ROW (a, b, ...), a record of its
     * operands (index of them); a record cast to a composite type (one
     * operand; value.u.relation the type's catalog entry); a field of a
     * record (one operand; value.u.relation the type's shape, value.zone
     * the field's position, value.type its type); a record IS NULL (value
     * 1) or IS NOT NULL (0), which read its fields (8.8). */
    OP_RECORD, OP_RECORD_CAST, OP_RECORD_FIELD, OP_RECORD_NULL,
    /* PostgreSQL's json results (jsonb_sql.c): text in the order and the
     * layout its json functions write. to_json (one operand); row_to_json
     * and array_to_json (a record or an array, [pretty]); json_build_object
     * and json_build_array (index operands); json_object of text arrays
     * (one, or keys and values); and json_object_agg's key and value as
     * the "key" : value its object takes. Like to_jsonb and the jsonb
     * builders, each writes an operand of type json as the JSON it is, not
     * as a string: value.zone 1 when the one operand of to_json,
     * row_to_json, array_to_json or to_jsonb is json, else bit k of
     * value.u.basic.integer for operand k (db_check_program sets them). */
    OP_TO_JSON, OP_ROW_TO_JSON, OP_JSON_BUILD_OBJECT, OP_JSON_BUILD_ARRAY, OP_JSON_OBJECT_ARRAYS, OP_JSON_PAIR,
    /* PostgreSQL's json[b]_populate_record (base, j): a record of base's
     * composite type (value.u.relation, as OP_RECORD_CAST's; value.zone 1
     * for the jsonb spelling), its fields j's members of their names,
     * each read as its type reads it, base's where there is none; and,
     * for json[b]_to_record's columns, dsadb_populate_field (j, name,
     * CAST(NULL AS type)), the one member as that type (value.type and
     * value.u.cast, or value.u.relation for a composite type, its type;
     * DB_NULL for one read as its text). jsonb_sql.c. */
    OP_POPULATE, OP_POPULATE_FIELD
} db_op_t;
#define DB_JSON_BUILD_OP(op) ((op) >= OP_TO_JSON && (op) <= OP_JSON_PAIR)
#define DB_POPULATE_OP(op) ((op) == OP_POPULATE || (op) == OP_POPULATE_FIELD)

#define DB_JSON_ERROR 1
#define DB_JSON_EMPTY 2
#define DB_JSON_TRUE_ERROR 4
#define DB_JSON_UNKNOWN_ERROR 8
#define DB_JSON_WRAP 16
#define DB_JSON_WRAP_CONDITIONAL 32
#define DB_JSON_ARRAY_ERROR 64
#define DB_JSON_OBJECT_ERROR 128
#define DB_JSON_ARRAY_EMPTY 256
#define DB_JSON_OBJECT_EMPTY 512
/* JSON_QUERY ... RETURNING: its type as written; without it, a jsonb
 * document's query is jsonb (PostgreSQL's), a text one's text. */
#define DB_JSON_TYPED 1024
/* JSON_QUERY ... OMIT QUOTES [ON SCALAR STRING]: a string item's text. */
#define DB_JSON_OMIT_QUOTES 2048
#define DB_JSON_OP(op) ((op) >= OP_JSON_VALUE && (op) <= OP_JSON_REMOVE)
#define DB_DOC_OP(op) ((op) >= OP_DOC_RANK && (op) <= OP_DOC_ARRAY_UPDATE)
#define DB_JSONB_OP(op) ((op) >= OP_JSONB_GET && (op) <= OP_TO_JSONB)
/* JSONB's reads that never fail: NULL, not an error, when nothing is there. */
#define DB_JSONB_READ(op) (((op) >= OP_JSONB_GET && (op) <= OP_JSONB_EXISTS_ALL) || (op) == OP_JSONB_TYPEOF || \
                           (op) == OP_JSONB_EXTRACT_PATH || (op) == OP_JSONB_EXTRACT_PATH_TEXT)
/* Constructor options in value.zone. */
#define DB_JSON_KEEP_NULLS 1
#define DB_JSON_UNIQUE_NAMES 2

/* OP_IS_JSON uses its own policy flags in value.zone. VALUE is zero. */
#define DB_JSON_TEST_KIND 3
#define DB_JSON_TEST_SCALAR 1
#define DB_JSON_TEST_ARRAY 2
#define DB_JSON_TEST_OBJECT 3
#define DB_JSON_TEST_UNIQUE 4

typedef enum db_time_unit {
    UNIT_YEAR, UNIT_QUARTER, UNIT_MONTH, UNIT_WEEK, UNIT_DAY, UNIT_HOUR, UNIT_MINUTE,
    UNIT_SECOND, UNIT_MILLISECOND, UNIT_MICROSECOND, UNIT_INVALID
} db_time_unit_t;

typedef enum db_aggregate_kind { AGG_COUNT, AGG_SUM, AGG_MIN, AGG_MAX, AGG_EVERY, AGG_BOOL_OR, AGG_AVG,
    AGG_BIT_AND, AGG_BIT_OR, AGG_BIT_XOR, AGG_COUNT_IF,
    /* APPROX_COUNT_DISTINCT: a HyperLogLog sketch from DSA beside its slot. */
    AGG_APPROX_COUNT_DISTINCT,
    AGG_VAR_POP, AGG_VAR_SAMP, AGG_STDDEV_POP, AGG_STDDEV_SAMP,
    /* Binary set functions (SQL:2023 T621) over a DB_PAIR argument. */
    AGG_COVAR_POP, AGG_COVAR_SAMP, AGG_CORR, AGG_REGR_SLOPE, AGG_REGR_INTERCEPT, AGG_REGR_COUNT,
    AGG_REGR_R2, AGG_REGR_AVGX, AGG_REGR_AVGY, AGG_REGR_SXX, AGG_REGR_SYY, AGG_REGR_SXY,
    /* Ordered aggregates buffer and sort each group's inputs (T612, T625). */
    AGG_LISTAGG, AGG_PERCENTILE_CONT, AGG_PERCENTILE_DISC, AGG_MODE,
    /* Collection aggregates (10.9): ARRAY_AGG (NULLs kept, ORDER BY in its
     * parentheses), COLLECT, FUSION and INTERSECTION of multisets. */
    AGG_ARRAY_AGG, AGG_COLLECT, AGG_FUSION, AGG_INTERSECTION,
    /* PostgreSQL's jsonb_agg (NULLs kept, as null) and jsonb_object_agg
     * (its key and value as one pair document), ORDER BY as ARRAY_AGG's. */
    AGG_JSONB_AGG, AGG_JSONB_OBJECT_AGG,
    /* json_agg and json_object_agg: the same, as json text in the order
     * and layout PostgreSQL's write (jsonb_sql.c). */
    AGG_JSON_AGG, AGG_JSON_OBJECT_AGG,
    /* Hypothetical set functions (T612): the rank of a row of the direct
     * arguments among the group's rows, which sort with it. */
    AGG_HYPOTHETICAL_RANK, AGG_HYPOTHETICAL_DENSE_RANK, AGG_HYPOTHETICAL_PERCENT_RANK,
    AGG_HYPOTHETICAL_CUME_DIST
} db_aggregate_kind_t;
#define DB_PAIR_AGGREGATE(kind) ((kind) >= AGG_COVAR_POP && (kind) <= AGG_REGR_SXY)
#define DB_DOCUMENT_ARRAY_AGG(kind) ((kind) == AGG_JSONB_AGG || (kind) == AGG_JSON_AGG)
#define DB_DOCUMENT_OBJECT_AGG(kind) ((kind) == AGG_JSONB_OBJECT_AGG || (kind) == AGG_JSON_OBJECT_AGG)
#define DB_DOCUMENT_AGG(kind) (DB_DOCUMENT_ARRAY_AGG(kind) || DB_DOCUMENT_OBJECT_AGG(kind))
#define DB_ORDERED_AGGREGATE(kind) ((kind) >= AGG_LISTAGG)
#define DB_HYPOTHETICAL(kind) ((kind) >= AGG_HYPOTHETICAL_RANK)
/* AVG and the statistical aggregates keep a db_average_t beside their slot. */
#define DB_AVERAGE_STATE(kind) ((kind) == AGG_AVG || ((kind) >= AGG_VAR_POP && (kind) <= AGG_REGR_SXY))
/* APPROX_COUNT_DISTINCT keeps its sketch's registers there instead. */
#define DB_SKETCH_STATE(kind) ((kind) == AGG_APPROX_COUNT_DISTINCT)
typedef enum db_join_kind { JOIN_NONE, JOIN_INNER, JOIN_LEFT, JOIN_CROSS, JOIN_RIGHT, JOIN_FULL, JOIN_SEMI, JOIN_ANTI } db_join_kind_t;

typedef struct db_expr {
    db_op_t op;
    struct db_expr *left;
    struct db_expr *right;
    struct db_expr *next;          /* Sibling in a variadic operand list. */
    db_value_t value;
    char *name;
    char *qualifier;
    db_aggregate_kind_t aggregate;
    int distinct;
    size_t index;
    size_t offset;
    size_t window_slot;            /* One-based phase-one slot of a window operand. */
    int base;                      /* A column of an updatable view's base table. */
    int final;                     /* FINAL navigation or aggregate in MEASURES. */
    int period_part;               /* OP_COLUMN naming a period: 1 its start, 2 its end. */
    int from_last;                 /* NTH_VALUE ... FROM LAST. */
    int collation;                 /* OP_COLUMN bound to a column with a collation. */
    const char *labels;            /* OP_COLUMN bound to a column of an enumerated type. */
    /* OP_LITERAL: a quoted string with no type of its own (PostgreSQL's
     * unknown literal), which a comparison with a number, BOOLEAN,
     * datetime or interval, or an assignment to such a column, reads as
     * that type. Its instruction's index is DB_UNTYPED_LITERAL. */
    int untyped;
    /* OP_COLUMN a qualified star expanded: its place in its table, plus
     * one, as names may repeat in a derived table. */
    int star_column;
} db_expr_t;
#define DB_UNTYPED_LITERAL ((size_t)-2)
/* ... and such a literal db_check_program gave the type it met. */
#define DB_COERCED_LITERAL ((size_t)-3)
/* The value.zone of a call of format, concat, concat_ws or
 * json[b]_build_object or _array whose last argument is PostgreSQL's
 * VARIADIC array: its elements are the arguments (scalar.c). */
#define DB_VARIADIC_LAST 0x5ead
/* SMALLINT arithmetic (db_check_program): the value.zone of a negation,
 * +, -, *, /, ABS or << of SMALLINTs, whose INTEGER result must fit
 * SMALLINT (<< keeps its low sixteen bits), as PostgreSQL's int2
 * operators. */
#define DB_SMALL_RESULT 0x7a11
/* What db_check_program knows of an INTEGER (or INTEGER array) result:
 * not SMALLINT, SMALLINT, or a NULL or a quoted literal, which takes the
 * type it meets, as PostgreSQL's unknown literals do. A TEXT (or TEXT
 * array) result of a PostgreSQL type (DB_PG_*) is DB_SMALL_PG + the type
 * the same way. */
enum { DB_SMALL_NO, DB_SMALL_YES, DB_SMALL_ANY };
#define DB_SMALL_PG 16
/* The PostgreSQL type of such a mark, 0 for none. */
#define db_small_pg(small) ((small) > DB_SMALL_PG && (small) < DB_SMALL_PG + DB_PG_TYPES ? (small) - DB_SMALL_PG : 0)
/* Two operands' common answer: SMALLINT (or a PostgreSQL type) when one
 * is and the other is or adapts. */
int db_small_meet(int a, int b);
#define db_variadic_op(op) ((op) == OP_FORMAT || (op) == OP_CONCAT || (op) == OP_CONCAT_WS || \
                            (op) == OP_JSONB_BUILD_OBJECT || (op) == OP_JSONB_BUILD_ARRAY || \
                            (op) == OP_JSON_BUILD_OBJECT || (op) == OP_JSON_BUILD_ARRAY)
/* OP_ELEMENT_AT's value (an INTEGER) over an int2vector column's text. */
#define DB_VECTOR_TEXT_AT 22
/* A quoted string's value as a type t: numbers keep their own exactness. */
db_status_t db_untyped_value(db_t *db, const db_value_t *text, int type, db_value_t *out, size_t offset);
/* A program that is a quoted string with no type alone (a VALUES cell, a
 * set operation's item), and the same read as type in place, as
 * PostgreSQL resolves an unknown literal to the type beside it: 1
 * coerced, 0 not such a program or a type no string is read as, -1 an
 * error (22P02, 22007 and the like). */
int db_program_untyped(const struct db_program *program);
int db_coerce_untyped(struct db_stmt *stmt, struct db_program *program, int type);
/* PostgreSQL's bytea input: \x and hexadecimal pairs (spaces between them
 * allowed), else the bytes with \\ and \ooo escapes. Into out (room for n
 * bytes: never more); *size its length. */
db_status_t db_bytea_input(db_t *db, const char *s, size_t n, char *out, size_t *size, size_t offset);

/* A row of a pattern match: rows mapped to the variables in mask, up to
 * the current row (RUNNING) or the match's end (FINAL); the offset-th from
 * the first or last of them, then moved by physical rows (PREV/NEXT). */
typedef struct db_pattern_ref {
    unsigned long mask;
    int last, final;
    size_t offset;
    long physical;
    size_t column;                 /* OP_MR_COLUMN */
    int type;
    db_aggregate_kind_t kind;      /* OP_MR_AGG */
    struct db_program *argument;   /* OP_MR_AGG: NULL for COUNT(*) */
} db_pattern_ref_t;

/* A column of an updatable view that a data change goes through: a base
 * column when expr is a base-marked OP_COLUMN, otherwise computed. */
typedef struct db_view_column {
    const char *name;
    db_expr_t *expr;
} db_view_column_t;

/* A view's condition that a new row must satisfy, base-marked. */
typedef struct db_view_check {
    const char *view;
    db_expr_t *cond;
    int policy;                    /* A row security policy's WITH CHECK: view names the table. */
} db_view_check_t;

/* Window functions. A query with OVER buffers one tuple per input row:
 * the ordinary result cells, then phase-one inputs (arguments, partition
 * and ordering keys), then one result slot per distinct window call. */
typedef enum db_window_fn {
    WIN_AGGREGATE, WIN_ROW_NUMBER, WIN_RANK, WIN_DENSE_RANK, WIN_PERCENT_RANK,
    WIN_CUME_DIST, WIN_NTILE, WIN_LAG, WIN_LEAD, WIN_FIRST_VALUE, WIN_LAST_VALUE,
    WIN_NTH_VALUE,
    /* Gap filling, after TimescaleDB's: the last non-NULL value so far, and
     * a NULL drawn on the line between its non-NULL neighbours. */
    WIN_LOCF, WIN_INTERPOLATE
} db_window_fn_t;
typedef enum db_frame_mode { FRAME_DEFAULT, FRAME_ROWS, FRAME_RANGE, FRAME_GROUPS } db_frame_mode_t;
typedef enum db_frame_bound {
    BOUND_UNBOUNDED_PRECEDING, BOUND_PRECEDING, BOUND_CURRENT_ROW,
    BOUND_FOLLOWING, BOUND_UNBOUNDED_FOLLOWING
} db_frame_bound_t;
typedef enum db_frame_exclude {
    EXCLUDE_NO_OTHERS, EXCLUDE_CURRENT_ROW, EXCLUDE_GROUP, EXCLUDE_TIES
} db_frame_exclude_t;

typedef struct db_window_key {
    db_expr_t *expr;
    int descending, nulls_first;
    struct db_window_key *next;
} db_window_key_t;

/* A parsed OVER clause or WINDOW clause entry. A reference copies or
 * refines a named definition when the statement is compiled. */
typedef struct db_window_def {
    char *name;                    /* WINDOW clause name. */
    char *base;                    /* Named window referenced by this one. */
    int reference;                 /* OVER name, without parentheses. */
    db_window_key_t *partition, *order;
    db_frame_mode_t mode;
    db_frame_bound_t start, end;
    db_expr_t *start_offset, *end_offset;
    db_frame_exclude_t exclude;
    size_t offset;
    struct db_window_def *next;    /* WINDOW clause order. */
} db_window_def_t;

/* Partition and ordering keys shared by calls with the same sort. */
typedef struct db_window_sort {
    size_t keys, partitions;
    size_t *slots;
    unsigned char *descending, *nulls_first;
} db_window_sort_t;

typedef struct db_window {
    db_window_fn_t fn;
    db_aggregate_kind_t aggregate;
    struct db_program *args[3];    /* Phase-one programs, for typing. */
    /* jsonb_agg's and json_agg's: the row type naming a composite
     * argument's members (db_program_shape). */
    const struct db_table *shape;
    struct db_program *filter;
    size_t arg_slot[3], arg_count;
    size_t filter_slot;            /* DB_NONE without FILTER. */
    int ignore_nulls, from_last;
    size_t sort;                   /* Index in window_sorts. */
    db_frame_mode_t mode;
    db_frame_bound_t start, end;
    db_frame_exclude_t exclude;
    struct db_program *start_offset, *end_offset;
    size_t slot;                   /* Result slot. */
    size_t offset;
} db_window_t;

typedef struct db_window_input {
    struct db_program *program;
    size_t slot;
    size_t score_slot;            /* Earlier identical vector score in this tuple, or DB_NONE. */
} db_window_input_t;

typedef struct db_instruction {
    db_op_t op;
    int result_type;
    db_value_t value;
    size_t index;
    size_t offset;
} db_instruction_t;

typedef struct db_operand_links {
    size_t child, sibling;
    size_t first;                  /* The subtree's first instruction. */
    int plain;                     /* No CASE or COALESCE inside: postfix order suffices. */
} db_operand_links_t;

/* A filter that is a conjunction of up to DB_FAST_TERMS comparisons of
 * columns, parameters, outer references and literals runs without the
 * interpreter while its operands are INTEGERs. Each term names the code
 * positions of its operands; db_test recognizes the shape on first use. */
#define DB_FAST_TERMS 16

typedef struct db_fast_term {
    int op;                        /* OP_EQ..OP_GE, OP_BETWEEN[_SYMMETRIC], OP_IS_[NOT_]NULL: operands are
                                    * code positions; OP_AND, OP_OR, OP_NOT: terms */
    size_t operand[3];
    int wild;                      /* A comparison reading an outer reference or a variable. */
    int computed;                  /* EQ .. GE with a computed operand; operand[k] is its last code
                                    * position and kind[k] says what it is (value.c). */
    unsigned char kind[2];
    /* LIKE with a literal pattern: its shape, parsed once (value.c). */
    unsigned char like_shape;
    size_t like_x, like_y;
} db_fast_term_t;

typedef struct db_program {
    ds_vec_t code;
    int type;
    int condition;
    int lazy;
    /* Its result is SMALLINT: DB_SMALL_YES, or DB_SMALL_ANY for a NULL or
     * a quoted literal (db_check_program). */
    int small;
    /* A WHERE with subqueries: its conjuncts without one, tested first
     * (db_test), so a row they reject runs no subquery. */
    struct db_program *prefilter;
    db_operand_links_t *links;
    int fast_state;                /* 0 unexamined, 1 fast predicate, 2 interpreted */
    size_t fast_root;              /* The predicate's top term. */
    int int_state;                 /* 0 unexamined, 1 INTEGER program, 2 general */
    size_t fast_count;
    db_fast_term_t fast[DB_FAST_TERMS];
    /* A predicate that is one comparison, or an AND or OR of comparisons
     * only: its op (OP_AND for one) and the comparisons, in order. */
    int fast_chain;
    int fast_eager;                /* Arithmetic may fail: no row is dropped before the predicate runs. */
    int fast_simple;               /* One comparison of a column with a parameter or literal. */
    /* The leaves of a fast_simple shape (value.c), each a column (kind 0),
     * a parameter (1) or a literal's code position (2); the outcome when
     * the left side is less, equal or greater; shape 5's operator. Small,
     * as every program carries them. */
    unsigned char simple_kind[3], simple_pass[3], simple_arith, simple_small;
    unsigned int simple_leaf[3];
    size_t fast_leaf_count;
    size_t fast_leaves[DB_FAST_TERMS];
    /* An INTEGER program compiled to register operations (value.c): 0
     * until tried, then the code, or the program itself when it cannot be. */
    void *regs;
} db_program_t;

typedef struct db_stage_filter {
    db_program_t *program;
    struct db_stage_filter *next;
} db_stage_filter_t;

typedef enum db_group_input {
    DB_GROUP_UNORDERED, DB_GROUP_SINGLE_ROW, DB_GROUP_LEFT_RUN
} db_group_input_t;

/* A grouping set leaves some grouping expressions out. Such a key still
 * matches select-list expressions, but every row stores NULL for it. */
typedef struct db_group_key {
    db_expr_t *expr;
    db_program_t *program;
    int nulled;
} db_group_key_t;
#define DB_MAX_GROUPING_SETS 64
#define DB_MAX_GROUPING_ELEMENTS 31

/* A 38-digit integer and a scale-38 fraction can share one group.
 * Ten further digits cover the engine's maximum non-NULL input count. */
typedef struct db_average {
    unsigned char digits[2 * DB_PRECISION + 10];
    int length, negative, scale;
    unsigned long count;
    int approximate;               /* DOUBLE input: sum in real. */
    double real, mean, m2;         /* Welford state for VAR and STDDEV (of Y). */
    double mean_x, m2_x, c_xy;     /* Binary set functions: X moments, co-moment. */
    /* AVG of exact values: while they fit words at one scale, the sum of
     * the positive and of the negative ones' magnitudes there, 128 bits
     * each, beside digits' (sum_words 1); 2 for never (VAR and STDDEV,
     * which keep words of their own). */
    int sum_words, sum_scale;
    unsigned long sum_plus[2], sum_minus[2];
    /* VAR and STDDEV of exact values (numeric.c): the sum of their
     * squares, at twice their largest scale, beside digits' sum; first,
     * while the values have one scale and their digits fit a word, both
     * sums in words (words 1; 2 once they no longer do): the positive
     * and the negative values' magnitudes apart, 128 bits each, and the
     * squares' 192. */
    unsigned char squares[2 * DB_PRECISION + 10];
    int squares_length, squares_scale;
    int words, word_scale;
    unsigned long word_plus[2], word_minus[2], word_squares[3];
} db_average_t;
/* The bytes of a db_average_t a group keeps for an aggregate: only VAR and
 * STDDEV use what follows AVG's word sums. */
#define DB_AVERAGE_BYTES(kind) ((kind) >= AGG_VAR_POP && (kind) <= AGG_STDDEV_SAMP ? sizeof(db_average_t) : \
                                offsetof(db_average_t, squares))

typedef struct db_aggregate {
    db_aggregate_kind_t kind;
    size_t average_offset;
    unsigned int precision;        /* APPROX_COUNT_DISTINCT: 2^precision registers (hll_precision). */
    int distinct;
    db_map_t *seen;
    struct db_distinct_run *distinct_run;
    db_program_t *argument;        /* NULL for COUNT(*). */
    db_program_t *filter;
    struct db_ordered *ordered;    /* LISTAGG and the ordered-set functions. */
    /* How accumulate folds a row (select.c): 0 until decided, then one of
     * its AGG_FAST shapes; fast_column is the INTEGER column it reads. */
    int fast;
    size_t fast_column;
    /* MIN or MAX of an index's first column or expression: the index,
     * whose ordered view's edge answers it (plan.c). */
    struct db_index *edge_index;
    const db_expr_t *argument_tree; /* While planning. */
    /* jsonb_agg and json_agg: the row type that names the members of a
     * composite argument's objects, NULL for f1, f2, ... (plan.c). */
    const struct db_table *shape;
} db_aggregate_t;

/* A term of a bitmap OR: equality keys (an IN list's too) or a range
 * on a column the INTEGER primary key, a UNIQUE key or an index leads. */
typedef struct db_bitmap_term {
    size_t column;
    int primary;                   /* The INTEGER primary key's keymap and key order. */
    struct db_unique *unique;      /* A one-column UNIQUE map: equality. */
    struct db_index *index;        /* An index: equality (one column) or its ordered view. */
    db_expr_t **keys;              /* Equality keys, bound values. */
    size_t key_count;
    db_expr_t *low, *high;         /* A range's bounds (NULL: none). */
    int low_open, high_open, range;
} db_bitmap_term_t;

/* An ordered aggregate sorts (keys..., ordinal, value, extra) per group.
 * The extra input is the LISTAGG separator or the percentile fraction. */
typedef struct db_ordered {
    size_t count;
    db_program_t **keys;
    unsigned char *descending, *nulls_first;
    db_program_t *extra;
    db_program_t **direct;         /* A hypothetical set function's row, one per key. */
    size_t extra_offset;           /* Its count + 1 cells in sorted group records. */
    int distinct;
    struct db_ordered_run *run;
} db_ordered_t;

typedef struct db_order {
    db_expr_t *expr;
    db_program_t *program;         /* Hidden sort key, or NULL for an output slot. */
    size_t slot;
    int descending;
    int nulls_first;
    int window;                    /* The program runs after window evaluation. */
    size_t text_start, text_end;   /* The expression's SQL text, for DISTINCT ON. */
} db_order_t;

typedef struct db_using_column {
    char *name;
    size_t offset;
    size_t slot;                   /* The join column: its slot and column once bound. */
    struct db_column *column;
    struct db_using_column *next;
} db_using_column_t;

typedef struct db_visible_column {
    db_column_t *column;
    size_t slot;
    int merged;
} db_visible_column_t;

typedef struct db_join_key {
    struct db_join_key *next;
    size_t left, right;            /* Joined prefix slot, right table column. */
    size_t merged;                 /* Coalesced or widened output slot, if any. */
    db_type_t merged_type;
    int nulls_match;
    int collation;                 /* The columns compare under it: hash cells carry it. */
    int approx;                    /* An exact number beside a DOUBLE: both hash as DOUBLEs, as = compares them. */
} db_join_key_t;

/* A nested query owns a private, unindexed result relation. The parent
 * numbers its placeholders in SQL order, interleaved with local ones. */
typedef enum db_source_kind {
    SOURCE_TABLE, SOURCE_SCALAR, SOURCE_EXISTS, SOURCE_ANY, SOURCE_ALL, SOURCE_UNIQUE,
    /* ARRAY (query) and MULTISET (query) (6.38, 6.41): the rows' only column. */
    SOURCE_ARRAY, SOURCE_MULTISET
} db_source_kind_t;

/* SEARCH and CYCLE clauses of a WITH RECURSIVE query (SQL:2023 7.18,
 * T131-T133). The arms return the parent row's sequence, mark and path in
 * the trailing columns; materialization replaces them with the row's own. */
#define DB_SEARCH_DESC 1
#define DB_SEARCH_NULLS_LAST 2
typedef struct db_search_cycle {
    int search;                    /* 0, 1 depth first, 2 breadth first. */
    size_t by[DB_MAX_COLUMNS], by_count;
    unsigned char by_flags[DB_MAX_COLUMNS]; /* DB_SEARCH_DESC, DB_SEARCH_NULLS_LAST */
    size_t cycle[DB_MAX_COLUMNS], cycle_count;
    size_t seq, mark, path;        /* Column positions, or DB_NONE. */
    db_value_t cycle_value, default_value;
} db_search_cycle_t;

struct db_match;
/* MATCH ANY's search run natively (graph_reach.c): the derived table's
 * query gives the starts, edges every (source, destination) pair the
 * caller may read, vertices the destination keys the caller may read. */
/* Build profiles (make OMIT=...): 1 when the subsystem is compiled in. */
#ifdef DSADB_OMIT_NATIVE_GRAPH
#define DSADB_HAS_NATIVE_GRAPH 0
#else
#define DSADB_HAS_NATIVE_GRAPH 1
#endif

typedef struct db_reach {
    struct db_derived *edges, *vertices;
    size_t lo, hi;
    int unbounded;
    /* Where the edges come from, for following an index on them instead
     * (graph_adjacency): the edge table and its source and destination
     * columns, read both ways when both, and the destination vertices'
     * table and key. NULL when the SQL named none. */
    const char *edge_table, *edge_src, *edge_dst, *vertex_table, *vertex_key;
    int both;
} db_reach_t;

typedef struct db_derived {
    const char *arm_label;         /* Compound query inputs have a cursor, no private table. */
    /* A parenthesized join without an alias, (a JOIN b ON ...): its query
     * SELECT * FROM a JOIN b ON ..., whose FROM items keep their names in
     * the enclosing statement (plan.c, transparent_lookup). */
    int transparent;
    /* PostgreSQL's data-modifying WITH query (WITH x AS (DELETE ...)):
     * changes; ran once this execution ran it (execute_delta runs it
     * after the statement when nothing read it). */
    int changes, ran;
    /* A subquery in an expression: its text as written, which a GROUP BY
     * key's same subquery matches (plan.c); NULL for others. */
    const char *text;
    size_t text_size;
    const char *view_key;          /* The view this derived table reads, if one. */
    struct db_match *match;        /* MATCH_RECOGNIZE over the query's rows. */
    db_reach_t *reach;             /* MATCH ANY's native search (graph_reach.c). */
    db_source_kind_t kind;
    db_op_t comparison;
    size_t nulls;
    int exists;
    int recursive, union_all;      /* WITH RECURSIVE: iterate the union arms. */
    db_search_cycle_t *search;     /* SEARCH/CYCLE columns of a recursive query. */
    size_t correlated;             /* Outer values after the compared operand. */
    size_t row_width;              /* (a, b, ...) IN (query): the row's width; else 0. */
    size_t field;                  /* SET (a, b, ...) = (query): the column this one yields. */
    int match_type, match_unique;  /* row MATCH [UNIQUE] {SIMPLE 1 | PARTIAL 2 | FULL 3} (query) */
    struct db_derived *clone_of;   /* Grouping-set arm: parameters mirror this arm's. */
    struct db_derived *next, *outer;
    int ready;
    /* A view the SELECT reads its base table in place of (plan.c,
     * merge_view): never made, its query kept for the privileges it
     * records. */
    int merged;
    char *from_text;               /* A FROM subquery's text (SELECT ...), as written. */
    db_stmt_t *query;
    db_table_t *table;
    /* The FROM items naming this WITH query, its own recursive references
     * aside; a recursive query one LIMIT reads alone iterates while that
     * reader asks for rows (db.c, db_recursion_more), its state here. */
    size_t readers;
    struct db_lazy_recursion *lazy;
    size_t preceding, parameters;
    /* FOR SYSTEM_TIME: the query reads every version; the kind, its bounds
     * (compiled in the statement whose FROM holds it) and the row start and
     * row end columns select the versions kept. */
    int system_time, symmetric;
    db_expr_t *system_bounds[2];
    struct db_program *system_programs[2];
    size_t system_start, system_end;
    /* A version is kept only when its row end is past the first bound:
     * the history's arm and the column it reads row ends from, when an
     * ordered index on that column can find them (db.c, pushed_access). */
    struct db_stmt *time_arm;
    size_t time_column;
    /* ANY and ALL: the collation the rows are sorted under (F690). */
    int sorted_collation;
    /* A hierarchical query's: 1 + the column marking a CONNECT BY loop,
     * an error when a row has it TRUE; 0 for none. */
    size_t loop_column;
    /* A correlated scalar or EXISTS subquery's results by outer values,
     * for one execution of the enclosing statement (db.c, memo_find).
     * memo_state: 0 untried, 1 in use, 2 off this execution, 3 never. */
    db_map_t *memo;
    db_text_block_t *memo_text;
    size_t memo_hits, memo_misses;
    int memo_state;
    /* ANY and ALL over INTEGERs only: the sorted non-NULL values. */
    long *int_keys;
    size_t int_count;
    /* The same keys as bits from int_base, when they span few values. */
    unsigned char *int_bits;
    long int_base;
    unsigned long int_span;
    /* A table function's rows (T326): the query is its body, whose
     * parameters the call's arguments bind when it is materialized; the
     * arguments are call_args's one row, NULL without arguments. */
    struct db_call *call;
    struct db_derived *call_args;
    /* COPY ... FROM, LOAD DATA: the rows come from this file (copy.c),
     * typed as the query's columns, which the query only declares. */
    struct db_copy *file;
    int call_arguments;            /* This is a call's call_args: a query, no table. */
    /* A set operation's input that reads the queries around the compound,
     * the function's parameters or the routine's variables: those names,
     * and their programs in the compound's statement. */
    struct db_expr *arm_refs;
    struct db_program **arm_programs;
} db_derived_t;

/* Whether x is among d's INTEGER keys, when d->int_bits holds them. */
#define db_int_member(d, x) \
    ((x) >= (d)->int_base && (unsigned long)(x) - (unsigned long)(d)->int_base < (d)->int_span && \
     ((d)->int_bits[((unsigned long)(x) - (unsigned long)(d)->int_base) / 8] & \
      (1U << (((unsigned long)(x) - (unsigned long)(d)->int_base) % 8))))

enum { SYSTEM_TIME_NONE, SYSTEM_TIME_AS_OF, SYSTEM_TIME_FROM, SYSTEM_TIME_BETWEEN, SYSTEM_TIME_ALL };
enum { DROP_RESTRICT = 1, DROP_CASCADE = 2 };

/* MATCH_RECOGNIZE (SQL:2016 row pattern recognition, R010). The derived
 * source's query reads the input rows; ctx compiles DEFINE and MEASURES
 * over the input's columns; the pattern is a backtracking program. */
#define DB_MAX_PATTERN_VARS 30
enum { MATCH_ONE_ROW, MATCH_ALL_ROWS, MATCH_ALL_OMIT_EMPTY, MATCH_ALL_UNMATCHED };
enum { SKIP_PAST_LAST, SKIP_NEXT_ROW, SKIP_TO_FIRST, SKIP_TO_LAST };

typedef struct db_match_key {
    size_t column;
    int descending, nulls_first;
} db_match_key_t;

struct db_pattern;
typedef struct db_match {
    db_stmt_t *ctx;
    db_table_t *input_table;       /* The input's columns, ctx's table. */
    size_t partition[DB_MAX_COLUMNS], partition_count;
    db_match_key_t order[DB_MAX_COLUMNS];
    size_t order_count;
    size_t measure_count;
    db_program_t *measures[DB_MAX_COLUMNS];
    char *measure_names[DB_MAX_COLUMNS];
    size_t var_count, subset_count;
    char var_names[DB_MAX_PATTERN_VARS][64];
    char subset_names[DB_MAX_PATTERN_VARS][64];
    unsigned long subset_masks[DB_MAX_PATTERN_VARS];
    db_program_t *define[DB_MAX_PATTERN_VARS];
    unsigned char local[DB_MAX_PATTERN_VARS]; /* DEFINE reads only the row and its neighbours. */
    struct db_pattern *pattern;
    int rows, skip;
    unsigned long skip_mask;
    /* Output columns: an input column, or measure i as DB_NONE - i. */
    size_t output[2 * DB_MAX_COLUMNS], output_count;
    size_t stack_size;             /* ctx's stack, grown as expressions are added. */
} db_match_t;

/* The match being built or reported. Positions are into the partition. */
typedef struct db_match_state {
    db_value_t **rows;
    size_t count;
    size_t start, end;             /* Mapped rows. */
    size_t current;                /* RUNNING sees mapped rows up to this one. */
    unsigned char *classes;        /* Variable of each mapped row, from start. */
    unsigned long match_number;
    const db_match_t *match;
    db_value_t *scratch;           /* Evaluation stack for aggregate arguments. */
} db_match_state_t;

db_status_t db_pattern_parse(db_t *db, const char *text, size_t size, db_match_t *m, size_t *error_at);
void db_pattern_free(db_t *db, struct db_pattern *pattern);
int db_pattern_excludes(const struct db_pattern *pattern);
db_status_t db_match_materialize(db_stmt_t *s, db_derived_t *d);
db_status_t db_reach_materialize(db_stmt_t *s, db_derived_t *d);
/* EXPLAIN's words for the search: over the CSR, or the indexes it follows. */
void db_reach_plan(db_t *db, const db_reach_t *r, char *out, size_t room);
db_status_t db_derived_materialize(db_stmt_t *s, db_derived_t *d);
/* A recursive WITH query read a part at a time: DB_ROW once its next
 * iteration added rows, DB_DONE when it has all of them. */
db_status_t db_recursion_more(db_stmt_t *s, db_derived_t *d);

/* COPY (PostgreSQL), LOAD DATA and SELECT ... INTO OUTFILE (MySQL): rows
 * as lines of a text file (copy.c). */
#define DB_COPY_TEXT 0             /* PostgreSQL's text format. */
#define DB_COPY_CSV 1
#define DB_COPY_MYSQL 2            /* MySQL's FIELDS and LINES. */
#define DB_COPY_ARROW 3            /* db_arrow_import's stream (arrow_import.c): reader is its state. */
typedef struct db_copy {
    char *path;
    int format;
    int header;                    /* 1 a header line; 2 HEADER MATCH: its names must match. */
    char *delimiter, *line_end, *line_start;
    size_t delimiter_size, line_end_size, line_start_size;
    int quote, escape;             /* A byte, or -1 for none. */
    int optionally;                /* MySQL's OPTIONALLY ENCLOSED BY: strings only. */
    int dump;                      /* INTO DUMPFILE: one row's values, nothing between. */
    char *null_text;
    size_t null_size;
    size_t skip_lines;             /* MySQL's IGNORE n LINES. */
    int on_error_ignore;           /* ON_ERROR ignore: rows that do not convert are skipped. */
    /* FORCE_QUOTE, FORCE_NOT_NULL and FORCE_NULL (CSV): column names, or
     * all columns with the _all flags. */
    char **force_quote, **force_not_null, **force_null;
    size_t force_quote_count, force_not_null_count, force_null_count;
    int force_quote_all, force_not_null_all, force_null_all;
    size_t skipped;                /* Rows ON_ERROR ignore skipped. */
    int foreign;                   /* A foreign table's file: read by whoever may read the table. */
    /* COPY ... FROM's INSERT: the rows db_copy_read reads at a time (0: all
     * of them), and whether the file goes on past those it read, its
     * reader (copy.c) keeping its place until db_copy_close. */
    size_t piece_rows;
    int more;
    void *reader;
} db_copy_t;
db_status_t db_copy_read(db_stmt_t *s, db_derived_t *d);
void db_copy_close(db_t *db, db_copy_t *c);
db_status_t db_arrow_read(db_stmt_t *s, db_derived_t *d);
void db_arrow_close(db_t *db, db_copy_t *c);
db_status_t db_copy_write(db_stmt_t *s);
/* The session's text conventions (db->text_mode): backslash escapes in
 * strings, "..." as strings, and MySQL's other forms (src/mysql.c). */
#define DB_TEXT_BACKSLASH 1
#define DB_TEXT_DQUOTE 2
#define DB_TEXT_MYSQL 4
/* LIKE and ILIKE without ESCAPE escape with a backslash, as PostgreSQL's
 * do (the standard has no default escape): the server's sessions. Kept
 * across SET sql_mode and standard_conforming_strings. */
#define DB_TEXT_LIKE_BACKSLASH 8
/* sql rewritten into standard SQL in *out (db_alloc'd), or NULL when it
 * needs no rewriting. */
db_status_t db_mysql_rewrite(db_t *db, const char *sql, size_t size, char **out);
/* GQL's MATCH ... RETURN as the SQL that runs it (gql.c); NULL when the
 * text is not GQL. */
db_status_t db_gql_rewrite(db_t *db, const char *sql, size_t size, char **out);
/* document.c: a MongoDB shell call (db.<collection>.<method>(...)) as SQL
 * in *out; NULL when the statement is not one. */
db_status_t db_document_rewrite(db_t *db, const char *sql, size_t size, char **out);
/* FOREIGN_KEY_CHECKS = 1: the foreign keys that waited, added. */
db_status_t db_pending_keys(db_t *db);
/* SQL/MED foreign tables (src/foreign.c). */
db_status_t db_foreign(db_stmt_t *s);
db_status_t db_foreign_follow(db_stmt_t *s);
db_status_t db_foreign_source(db_t *db, const char *key, char **file, char **options);
db_status_t db_foreign_server(db_t *db, const char *server, int *file);
db_status_t db_foreign_options(db_t *db, const char *kind, const char *name, char **written);
db_status_t db_foreign_table_options(db_t *db, const char *key, char **server, char **written);
int db_foreign_present(db_t *db);
int db_is_foreign_table(db_t *db, const char *key);
/* Partitioned tables (src/partition.c). */
#define DB_PARTITION_OF 1
#define DB_PARTITION_ATTACH 2
#define DB_PARTITION_DETACH 3
#define DB_PARTITION_DROP 4
#define DB_PARTITION_TRUNCATE 5
db_status_t db_partition(db_stmt_t *s);
db_status_t db_partition_table(db_stmt_t *s);
db_status_t db_partition_follow(db_stmt_t *s);
db_status_t db_partition_membership(db_t *db, const char *key, char **out);
db_status_t db_partition_drop_views(db_t *db, const char *parent);
int db_partitions_present(db_t *db);
int db_is_partitioned(db_t *db, const char *key);
int db_is_partition(db_t *db, const char *key);
/* SQL for a column's type, as CAST(x AS type) takes it. */
void db_column_type_sql(const db_column_t *c, char *out);
/* Row-level security (src/policy.c). */
db_status_t db_policy(db_stmt_t *s);
db_status_t db_policy_follow(db_t *db, const char *key, const char *new_key);
db_status_t db_rls_conditions(db_t *db, const char *key, int command, char **visible, char **accepted);
int db_rls_present(db_t *db);
int db_session_holds(db_t *db, const char *name);
/* PostgreSQL's has_*_privilege and pg_has_role for user (NULL: the
 * session's): whether it holds any privilege of the list on object (a
 * relation's key, or with schema a schema's) or role; -1 for a privilege
 * these do not know (authorization.c). */
int db_auth_user_holds(db_t *db, const char *user, const char *object, int schema, const char *privileges);
int db_auth_user_role(db_t *db, const char *user, const char *role, const char *privileges);
const char *db_auth_role_by_oid(db_t *db, long oid);
#define DB_RLS_SELECT 1
#define DB_RLS_INSERT 2
#define DB_RLS_UPDATE 3
#define DB_RLS_DELETE 4

void db_copy_defaults(db_copy_t *c, int format);
void db_match_destroy(db_t *db, db_match_t *m);
db_status_t db_match_type(db_stmt_t *s, const db_instruction_t *ins, int *out);
void db_match_column(const db_match_t *m, size_t measure, db_column_t *out);
void db_match_locality(db_match_t *m);
db_status_t db_match_value(db_stmt_t *s, const db_instruction_t *ins, db_value_t *out);

typedef struct db_join {
    db_derived_t *derived;
    db_info_kind_t info;
    db_join_kind_t kind;
    int hidden; /* right input is out of scope after a semi/anti join */
    char *name, *alias;
    db_table_t *table;
    int lock;                      /* SELECT ... FOR UPDATE locks its rows (concurrency.c). */
    size_t cached_block;
    int page_probe, streaming;
    db_stmt_t *page_reader;        /* Independent forward scan for this join stage. */
    size_t stream_scans;
    db_table_t *paged_rows;        /* Private projected right input for this execution. */
    unsigned char page_columns[DB_MAX_COLUMNS];
    db_expr_t *on;
    db_stage_filter_t *output_filters;
    db_program_t *predicate;
    unsigned long current_id;
    size_t start, width;           /* Column range in the joined row. */
    size_t probe;                  /* Earlier input column, or DB_NONE for a scan. */
    size_t hash_column;            /* Right column for a transient equality index. */
    struct db_join_hash *hash;
    db_join_key_t *keys;
    size_t key_count;
    int natural;
    db_using_column_t *using_columns;
    char *using_alias;             /* USING (...) AS name: names the join columns (F404). */
    db_join_stats_t stats;
    unsigned long table_version;
    size_t position;
    unsigned char *right_matches;   /* One bit per physical right row slot. */
    size_t unmatched_position;
    int matched, extended, scan_only, nulls_match;
    /* LATERAL: the derived table reads earlier FROM items. Its outer
     * references are evaluated on each new joined prefix, re-running the
     * query when they change. */
    db_expr_t *lateral_refs;
    /* An equality ties a column of this derived table to keyed_column of
     * an earlier input: when the rows before are few, the table is filled
     * for each new value of that column with it pushed into its arms
     * (db.c, keyed_source), not once whole. */
    struct db_pushdown *keyed;
    size_t keyed_column;
    int keyed_active, keyed_has_last;
    db_value_t keyed_last;
    db_program_t **lateral;
    int lateral_stale;
    int enclosing;                 /* Not LATERAL: its references skip this FROM clause. */
    /* An equality between a right column and an expression of earlier
     * columns probes with the expression's value, computed once per
     * prefix into a hidden slot past the joined row's columns. */
    struct db_join_computed *computed;
    struct db_stmt *probe_scan;    /* Paged primary-key probes through the block cache. */
    int keys_decide;               /* ON is the one equality its probe matches exactly. */
    /* ON equates every column of a UNIQUE key (a composite primary key)
     * with earlier columns: each prefix probes the key's map with
     * unique_left's values, in the key's column order, instead of a hash
     * table built over the right table. Or of an index (index_probe):
     * the prefix's key's chain of rows, the values in the index's column
     * order. unique_scanning: this prefix's values cannot probe the map
     * or the chains (their types), so every row is read. */
    const struct db_unique *unique;
    const struct db_index *index_probe;
    size_t unique_left[DB_MAX_COLUMNS];
    int unique_scanning;
    /* index_probe's first probe_prefix columns (0: all of them, through
     * its chains): the window of the prefix's values in its ordered view,
     * read by prefix_cursor (select.c, join_window); probe_failed when
     * the view changed under it. */
    size_t probe_prefix;
    db_index_cursor_t prefix_cursor;
    int probe_failed;
    size_t written;                /* Its place in the FROM list as written, once reordered. */
    db_row_holder_t held;          /* Its table's evicted row, decoded until the next (evict.c). */
    /* A view read through its base table (plan.c, merge_join_view): the
     * view, each of its columns' base column, and the view's key. */
    const struct db_table *merged_view;
    size_t *merged_map;
    const char *merged_key;
} db_join_t;

typedef struct db_join_computed {
    struct db_program *program;
    size_t slot;
    struct db_join_computed *next;
} db_join_computed_t;

typedef struct db_star_edit {
    char *name, *output_name;
    db_expr_t *replacement;
    int matched;
    struct db_star_edit *next;
} db_star_edit_t;

typedef struct db_projection {
    db_star_edit_t *star_edits;
    db_expr_t *expr;
    char *name;
    int values_type;
    int named;                     /* Explicit or inherited column name. */
    int window;                    /* The program reads the window tuple. */
    db_program_t *program;
    size_t text_start, text_end;   /* The expression's SQL text, for DISTINCT ON. */
} db_projection_t;

typedef struct db_parameter {
    int bound;
    char *name;                    /* $name's name, one slot however often named; NULL for ?. */
    db_value_t value;
    /* The type the parameter's use asks for, when preparing learns one
     * (a column it is compared with or assigned to): db_parameter_type,
     * and what db_bind_untyped reads text as. DB_NULL: none known. */
    int wanted;
} db_parameter_t;

/* An outer reference of a correlated subquery: the enclosing statement
 * binds its value before each evaluation. The type is learned when the
 * enclosing statement types the subquery's operands. */
typedef struct db_outer_ref {
    char *name;
    char *qualifier;
    size_t offset;
    int type;
    int small;                     /* SMALLINT or a PostgreSQL type: DB_SMALL_* (db_correlate_types). */
    int period_part;               /* A period's start or end, as in db_expr_t. */
    db_value_t value;              /* Owned copy of the current outer value. */
} db_outer_ref_t;

typedef struct db_check_def {
    char *name;                    /* NULL until CREATE TABLE names it. */
    char *text;                    /* Arena copy of the expression source. */
    const char *column;            /* Column constraint owner, for naming. */
    db_expr_t *expr;
    size_t offset;
    int subquery;                  /* Its condition has a subquery (F671). */
} db_check_def_t;

typedef struct db_generated_def {
    size_t column;
    char *text;
    db_expr_t *expr;
    size_t offset;
} db_generated_def_t;

typedef struct db_generated_program {
    size_t column;
    db_program_t *program;
    /* The columns its program reads, and whether they alone decide its
     * value (no clock, setting, sequence, row version or date and time,
     * whose texts and zones a session may change): an update assigning
     * none of them keeps the cell, as PostgreSQL's does. */
    unsigned char inputs[DB_MAX_COLUMNS / 8];
    int pure;
} db_generated_program_t;

typedef struct db_foreign_key_def {
    char *name;
    size_t count, parent_count, offset;
    size_t index[DB_MAX_COLUMNS];  /* Child columns, resolved when planned. */
    char *columns[DB_MAX_COLUMNS];
    char *parent;
    char *parent_columns[DB_MAX_COLUMNS];
    char *period, *parent_period;  /* FOREIGN KEY (k, PERIOD p) REFERENCES t (k, PERIOD q) */
    int on_delete, on_update, match_full;
    int deferrable, initially_deferred;
} db_foreign_key_def_t;

typedef struct db_unique_def {
    char *name;
    char *columns[DB_MAX_COLUMNS];
    size_t index[DB_MAX_COLUMNS];
    size_t count, offset;
    int nulls_not_distinct, primary;
    int deferrable, initially_deferred;
    char *overlaps;                /* period WITHOUT OVERLAPS */
    /* EXCLUDE: each column's operator (DB_EXCLUDE_*), 1 + the method. */
    unsigned char exclude[DB_MAX_COLUMNS];
    int exclusion;
    /* CREATE TABLE's MySQL index definitions: 1 an INDEX or KEY (a
     * secondary index), 2 a UNIQUE INDEX or KEY (a UNIQUE index). */
    int index_kind;
    int method;                    /* An index's USING: DB_METHOD_*. */
    /* INCLUDE (columns) of a UNIQUE or PRIMARY KEY constraint or a UNIQUE
     * index: their names, then their columns. */
    char *include[DB_MAX_COLUMNS];
    size_t include_index[DB_MAX_COLUMNS];
    size_t include_count;
    /* LIKE ... INCLUDING INDEXES: a copy of the source's index, named as
     * PostgreSQL names copies (an index's _idx), with its structures. */
    int cloned;
    db_index_options_t options;
} db_unique_def_t;

/* MERGE runs one query, `source LEFT JOIN target ON condition`, whose
 * first column is the target ROW_ID (NULL when unmatched) and whose other
 * columns hold every WHEN condition and SET/VALUES expression. With WHEN
 * NOT MATCHED BY SOURCE clauses the join is a FULL JOIN, and a column
 * (rare->merge_source) marks the rows that have a source row. */
typedef enum db_merge_action { MERGE_UPDATE, MERGE_DELETE, MERGE_INSERT, MERGE_NOTHING } db_merge_action_t;
#define DB_MAX_MERGE_CLAUSES 16
/* A clause's rows: 1 WHEN MATCHED, 0 WHEN NOT MATCHED [BY TARGET], and
 * MERGE_BY_SOURCE: WHEN NOT MATCHED BY SOURCE, target rows no source row
 * matches. */
#define MERGE_BY_SOURCE 2
/* ROW_ID's value.u.basic.integer for MERGE's source mark: 1 but in the
 * rows a FULL JOIN adds for the target rows nothing matched (value.c). */
#define DB_ROW_ID_SOURCE 1
typedef struct db_merge_clause {
    int matched;
    db_merge_action_t action;
    size_t condition;              /* Query column of AND condition, or DB_NONE. */
    size_t first, count;           /* Query columns of the SET or VALUES expressions. */
    char *names[DB_MAX_COLUMNS];   /* Target columns as written; none: all columns. */
    size_t targets[DB_MAX_COLUMNS];
    unsigned char defaults[DB_MAX_COLUMNS]; /* The value is DEFAULT. */
    size_t named, offset;
} db_merge_clause_t;

typedef struct db_check_program {
    const char *name;
    db_program_t *program;
    int view_option;               /* A view's WITH CHECK OPTION: only TRUE passes. */
} db_check_program_t;

typedef struct db_upsert_set {
    char *target;
    size_t dst;
    db_expr_t *expr;
    db_program_t *program;
    struct db_upsert_set *next;
} db_upsert_set_t;

typedef struct db_target {
    char *name;
    size_t column;
    size_t offset;
} db_target_t;

typedef enum db_kind {
    ST_CREATE, ST_INSERT, ST_SELECT, ST_UPDATE, ST_DELETE, ST_TRUNCATE, ST_DROP, ST_RENAME_TABLE, ST_RENAME_COLUMN,
    ST_ADD_COLUMN, ST_DROP_COLUMN, ST_ALTER_COLUMN, ST_MERGE, ST_ALTER_SEQUENCE, ST_ADD_CONSTRAINT,
    ST_DROP_CONSTRAINT, ST_CREATE_INDEX, ST_DROP_INDEX, ST_BEGIN, ST_COMMIT, ST_ROLLBACK,
    ST_SAVEPOINT, ST_ROLLBACK_TO, ST_RELEASE, ST_CHECKPOINT, ST_VACUUM, ST_SET_TRANSACTION,
    ST_SET_CONSTRAINTS, ST_PREPARE, ST_DEALLOCATE, ST_SET_ZONE, ST_DECLARE_CURSOR, ST_OPEN_CURSOR,
    ST_CLOSE_CURSOR, ST_MOVE_CURSOR, ST_SET_AUTHORIZATION, ST_SET_SCHEMA, ST_AUTHORIZATION, ST_CALL,
    ST_LOCK, ST_MATVIEW, ST_COMMENT,
    ST_MAINTENANCE,                /* ANALYZE, CLUSTER, OPTIMIZE TABLE: checked, nothing to do. */
    ST_COLLATION,                  /* CREATE COLLATION, DROP COLLATION. */
    ST_COPY_OUT,                   /* COPY ... TO, SELECT ... INTO OUTFILE: copy_query's rows to a file. */
    ST_POLICY,                     /* CREATE, ALTER, DROP POLICY; ALTER TABLE ... ROW LEVEL SECURITY. */
    ST_PARTITION,                  /* PARTITION OF, ATTACH, DETACH; DROP and TRUNCATE of a partition. */
    ST_FOREIGN,                    /* CREATE and DROP FOREIGN DATA WRAPPER, SERVER, USER MAPPING. */
    ST_DROP_LIST,                  /* DROP TABLE a, b, ...: each dropped, all or nothing. */
    ST_OWNED,                      /* ALTER SEQUENCE ... OWNED BY (owned.c). */
    ST_EXPR_INDEX,                 /* CREATE INDEX on an expression (exprindex.c). */
    ST_ALTER_INDEX,                /* ALTER INDEX: SET, RESET, RENAME TO (exprindex.c). */
    ST_PREPARE_TRANSACTION,        /* PREPARE TRANSACTION 'gid' (twophase.c). */
    ST_COMMIT_PREPARED,            /* COMMIT PREPARED 'gid'. */
    ST_ROLLBACK_PREPARED,          /* ROLLBACK PREPARED 'gid'. */
    ST_LOGICAL,                    /* CREATE, ALTER, DROP PUBLICATION or SUBSCRIPTION (logical.c); gid holds it. */
    ST_PROPERTY_GRAPH,             /* CREATE or DROP PROPERTY GRAPH (graph_catalog.c). */
    ST_TABLE_STORAGE,              /* ALTER TABLE ... SET/RESET (storage), SET ACCESS METHOD (storage_policy.c). */
    ST_CUBE,                       /* CREATE or DROP CUBE (cube.c). */
    ST_MDX,                        /* An MDX query (mdx.c): its rows a result set made as it runs. */
    ST_DISCARD                     /* DISCARD ALL, PLANS, SEQUENCES, TEMP: prepare_name names which. */
} db_kind_t;

/* Privileges (SQL:2023 12.3): what GRANT names, as bits. CREATE is a
 * schema's, as PostgreSQL grants it. */
enum {
    PRIV_SELECT = 1, PRIV_INSERT = 2, PRIV_UPDATE = 4, PRIV_DELETE = 8, PRIV_REFERENCES = 16,
    PRIV_TRIGGER = 32, PRIV_USAGE = 64, PRIV_EXECUTE = 128, PRIV_CREATE = 256
};
#define PRIV_COUNT 9
enum { AUTH_GRANT, AUTH_REVOKE, AUTH_CREATE_ROLE, AUTH_DROP_ROLE, AUTH_CHECK_ROLE };

/* GRANT, REVOKE, CREATE ROLE and DROP ROLE (12.2-12.7), as read. */
typedef struct db_grant_stmt {
    int action;                    /* AUTH_GRANT ... */
    int roles;                     /* Of roles, not privileges. */
    int option;                    /* WITH GRANT or ADMIN OPTION; REVOKE: ... OPTION FOR. */
    int cascade;                   /* REVOKE ... CASCADE. */
    int granted_by;                /* 0; 1 CURRENT_USER; 2 CURRENT_ROLE (also CREATE ROLE's WITH ADMIN). */
    int all;                       /* ALL PRIVILEGES. */
    char kind;                     /* 'T' table or view, 'S' sequence, 'D' domain, 'F' function, 'N' schema. */
    char *object;                  /* Its catalog key (a schema's: "s."). */
    /* PostgreSQL's ON ALL {TABLES | ...} IN SCHEMA s, ...: the schemas'
     * keys, each object of kind in them; FUNCTIONS 1, PROCEDURES 2 and
     * ROUTINES 3. */
    char **schemas;
    size_t schema_count;
    int routines;
    /* ALTER DEFAULT PRIVILEGES: what objects of kind get when the roles
     * in names (none: the session's) create them, in schemas (none: in
     * any). */
    int defaults;
    size_t count;                  /* Privileges named, each with its columns (none: the object's). */
    int privileges[PRIV_COUNT];
    char **columns[PRIV_COUNT];
    size_t column_counts[PRIV_COUNT];
    char **names;                  /* Roles granted, revoked, created or dropped. */
    size_t name_count;
    char **grantees;               /* Authorization identifiers, or PUBLIC. */
    size_t grantee_count;
    int if_exists;                 /* CREATE ... IF NOT EXISTS, DROP ... IF EXISTS. */
    /* CREATE and ALTER ROLE or USER's login attributes (login.c). */
    int user;                      /* CREATE USER: LOGIN unless NOLOGIN. */
    int login;                     /* 0 not said, 1 LOGIN, 2 NOLOGIN. */
    int password_given;            /* PASSWORD 'x' or PASSWORD NULL (password NULL). */
    char *password;
    int valid_given;               /* VALID UNTIL 'time' (valid_until). */
    char *valid_until;
    int current;                   /* ALTER ROLE CURRENT_USER or SESSION_USER (1), CURRENT_ROLE (2). */
} db_grant_stmt_t;

/* A privilege a statement needs (12.1): on an object, a column of it (NULL:
 * the object itself, which for SELECT is any of its columns), for the
 * session's user and role, or for a stored definition's owner: the owner
 * of the schema it lives in (definer_schema; NULL for public). */
typedef struct db_requirement {
    struct db_requirement *next;
    const char *object, *column, *definer_schema;
    int privilege, definer;
} db_requirement_t;

/* A cursor (14.1-14.5): DECLARE names a query; OPEN runs it into a hidden
 * local temporary table whose ROW_IDs are the row positions, with the
 * base table's ROW_ID first when the query is updatable; FETCH reads
 * from it; WHERE CURRENT OF changes the base row under the cursor. */
typedef struct db_cursor {
    char *name, *query, *table, *base;
    char **columns;                /* Output names, in order. */
    size_t width, count, position; /* Position 0 is before the first row, count + 1 after the last. */
    int scroll, hold, for_update, open, updatable, stale;
} db_cursor_t;
enum { FETCH_NEXT, FETCH_PRIOR, FETCH_FIRST, FETCH_LAST, FETCH_ABSOLUTE, FETCH_RELATIVE,
       FETCH_FORWARD, FETCH_BACKWARD };

/* PREPARE name FROM 'text' (20.6): the connection's statement names and
 * their SQL. db->prepared_serial changes with every PREPARE and
 * DEALLOCATE, so an EXECUTE prepared earlier knows to prepare again. */
typedef struct db_prepared {
    char *name;
    char *text;
    unsigned long serial;
    double prepared_at;             /* When PREPARE ran (pg_prepared_statements). */
} db_prepared_t;

typedef struct db_edit {
    size_t position;
    db_value_t *before, *after;
} db_edit_t;

typedef struct db_table_contents {
    ds_vec_t rows;
    db_keymap_t index;
    size_t holes;
    unsigned long last_id;
    db_map_t *unique_maps;    /* TRUNCATE: the UNIQUE maps of these rows. */
    db_index_chains_t *index_chains; /* TRUNCATE: the index chains of these rows. */
    size_t unique_count, index_count; /* How many there were at TRUNCATE. */
    const struct db_slot_map *store_slots; /* TRUNCATE: the store's numbering of these rows. */
} db_table_contents_t;

/* ADD/DROP COLUMN rebuild every row; the change keeps the other version of
 * the columns and rows until commit or undo. ALTER COLUMN keeps the old
 * column attributes. Cells shared by both versions belong to the version
 * in the table. */
typedef struct db_column_change {
    ds_vec_t columns;
    ds_vec_t rows;
    size_t primary, index;
    db_column_t column;
    db_value_t fill;               /* ADD with a clock default: the value existing rows got. */
    int rebuilt, action;           /* ALTER: 1 SET DEFAULT ... 4 DROP NOT NULL, 5 SET DATA TYPE, 6 DROP EXPRESSION;
                                    * ADD: 7 with a generation expression (generated_at);
                                    * DROP: 8 of a generated column, its expression kept. */
    db_generated_t generated;      /* DROP EXPRESSION: the expression, and where it was listed. */
    size_t generated_at;
    int fill_owned;                /* ADD with an expression default: fill's text is the change's. */
    /* What the change's log record says, as the change left it: a later
     * change of the table in the transaction may change or move it. An
     * ALTER's column (borrowed, has_after), an ADD's expression. */
    db_column_t after;
    int has_after;
    const char *generated_text;
} db_column_change_t;

/* Size classes of reused blocks: 16-byte steps up to 512 bytes. */
#define DB_BLOCK_CLASSES 32
#define DB_BLOCK_CACHE_LIMIT 1048576

typedef struct db_change {
    db_kind_t kind;
    db_column_change_t *shape;
    db_table_t *table;
    size_t first, count;
    unsigned char assigned[DB_MAX_COLUMNS / 8]; /* UPDATE: SET columns; none means any. */
    const char *name;                /* Table name when this change was made. */
    char *old_name, *new_name;       /* The journal owns the displaced name. */
    db_table_contents_t *retired;    /* Previous storage for TRUNCATE undo. */
    int restart_identity, full_table_image;
    int constraint;                  /* ADD/DROP CONSTRAINT: DB_CONSTRAINT_CHECK, ... */
    int ivm_deferred;                /* Incremental views not yet kept from it (incremental_maintenance). */
    ds_vec_t items;                 /* db_edit_t for UPDATE/DELETE, row pointers for live INSERT */
    int keys_kept;                  /* UPDATE: no edit can change a primary key. */
    int unjournaled;                /* Nothing reads the change after it is applied. */
    db_sequence_t *saved;           /* ALTER SEQUENCE and identity changes: the prior state. */
    /* The statement whose own change of rows it is (db.c): its views and
     * AFTER triggers walk the journal from its first such entry, past
     * those its BEFORE triggers' and functions' statements made. */
    const struct db_stmt *made_by;
} db_change_t;

typedef struct db_savepoint {
    char name[64];
    size_t change_count;
    size_t mark_count;             /* The row locks taken before it (concurrency.c). */
    unsigned long advisory_serial; /* The advisory lock changes before it (advisory.c). */
    unsigned long notify_serial;   /* The notifications made before it (notify.c). */
    size_t mode_count;             /* The SET CONSTRAINTS before it (reference.c). */
} db_savepoint_t;
enum { DELTA_NONE, DELTA_OLD, DELTA_NEW, DELTA_FINAL };
enum {
    PERIOD_OVERLAPS, PERIOD_EQUALS, PERIOD_CONTAINS, PERIOD_PRECEDES, PERIOD_SUCCEEDS,
    PERIOD_IMMEDIATELY_PRECEDES, PERIOD_IMMEDIATELY_SUCCEEDS,
    PERIOD_RELATION = 15,
    PERIOD_LEFT_VALUE = 16, PERIOD_RIGHT_VALUE = 32, /* PERIOD (a, b): a must precede b. */
    PERIOD_POINT = 64,                              /* CONTAINS a point in time */
    PERIOD_MAYBE_POINT = 128                        /* CONTAINS name: a period or a column */
};

typedef enum db_state { ST_READY, ST_RUNNING, ST_DONE, ST_FAILED } db_state_t;

/* Engine settings (settings.c): each a switch of a trade-off. */
enum {
    DB_SETTING_SYNCHRONOUS_COMMIT,
    DB_SETTING_CHECKPOINT_PAGES,
    DB_SETTING_WAL_WRITER_DELAY,
    DB_SETTING_STATEMENT_TIMEOUT,
    DB_SETTING_COLUMNAR_SCANS,
    DB_SETTING_COMPACT_RATIO,
    DB_SETTING_TRACK_STATEMENTS,
    DB_SETTING_UNIQUE_MAP,
    DB_SETTING_INDEX_MAP,
    DB_SETTING_INDEX_ORDER,
    DB_SETTING_JOIN_MAP,
    DB_SETTING_GROUP_MAP,
    DB_SETTING_DISTINCT_MAP,
    DB_SETTING_CONCURRENCY_CONTROL,
    DB_SETTING_DEADLOCK_POLICY,
    DB_SETTING_LOCK_TIMEOUT,
    DB_SETTING_HLL_PRECISION,
    DB_SETTING_JOIN_COLLAPSE_LIMIT,
    DB_SETTING_STATISTICS_TARGET,
    DB_SETTING_DEFAULT_ISOLATION,
    DB_SETTING_SERIALIZABLE_ISOLATION,
    DB_SETTING_PRED_LOCKS,
    DB_SETTING_PRED_LOCK_MAP,
    DB_SETTING_LOG_MIN_DURATION,
    DB_SETTING_LOG_STATEMENT,
    DB_SETTING_AT_TIME_ZONE,
    DB_SETTING_PARALLEL_WORKERS,
    DB_SETTING_PARALLEL_MIN_ROWS,
    DB_SETTING_BUFFER_REPLACEMENT,
    DB_SETTING_EVICTION_THRESHOLD,
    DB_SETTING_EVICTION_TARGET,
    DB_SETTING_HYBRID_SEARCH,
    DB_SETTING_PAGED_WAL_PAGES,
    DB_SETTING_PAGED_SECONDARY,
    DB_SETTING_SPATIAL_DELTA_LIMIT,
    DB_SETTING_HYBRID_PROBE_LIMIT,
    DB_SETTING_HYBRID_SPATIAL_RECHECK_ROWS,
    DB_SETTING_CANDIDATE_BUDGET,
    DB_SETTING_PERIOD_DELTA_LIMIT,
    DB_SETTING_NATIVE_GRAPH_SEARCH,
    DB_SETTING_COST_ROW,
    DB_SETTING_COST_PROBE,
    DB_SETTING_COST_COLUMN_ROW,
    DB_SETTING_COST_COLUMN_BUILD,
    DB_SETTING_LANGUAGE,
    DB_SETTING_MDX_COLUMN_NAMES,
    DB_SETTING_MDX_CROSSJOIN_PRUNING,
    DB_SETTING_MDX_KEY_GROUPING,
    DB_SETTING_INDEX_ADVICE,
    DB_SETTING_VECTOR_INDEX_SCANS,
    DB_SETTING_HNSW_EF_SEARCH,
    DB_SETTING_HNSW_M,
    DB_SETTING_HNSW_EF_CONSTRUCTION,
    DB_SETTING_HNSW_KEEP_GRAPHS,
    DB_SETTING_INCREMENTAL_MAINTENANCE,
    DB_SETTING_HNSW_QUANTIZATION,
    DB_SETTING_GRAPH_ADJACENCY,
    DB_SETTING_NULL_ORDER,
    DB_SETTING_TIMESTAMPTZ_MODEL,
    DB_SETTING_BOOLEAN_TEXT,
    DB_SETTING_INTERVAL_MODEL,
    DB_SETTING_HYBRID_CANDIDATES,
    DB_SETTING_HYBRID_RECHECK_COST,
    DB_SETTING_PAGED_BIGINT_KEYS,
    DB_SETTING_PAGED_SECONDARY_TYPES,
    DB_SETTING_PAGED_UNIQUE_PROBES,
    DB_SETTING_HYBRID_POINT_STEP,
    DB_SETTING_PAGED_STATEMENT_ROWS,
    DB_SETTING_PAGED_STATEMENT_BATCHES,
    DB_SETTING_PAGED_TAIL_ROWS,
    DB_SETTING_COPY_ROWS,
    DB_SETTING_PAGED_RUNS,
    DB_SETTING_PAGED_RUN_ROWS,
    DB_SETTING_PAGED_RUN_LIMIT,
    DB_SETTING_PAGED_MERGE_PACE,
    DB_SETTING_COMPACTION_BACKGROUND,
    DB_SETTING_COST_INDEX_ROW,
    DB_SETTING_COST_DISTANCE,
    DB_SETTING_COST_DISTANCE_VALUE,
    DB_SETTING_PAGED_TEXT_POSTINGS,
    DB_SETTING_PAGED_FLUSH_BACKGROUND,
    DB_SETTING_COUNT
};
/* hybrid_candidates: the candidate list a hybrid window query reads. */
enum { HYBRID_AUTO, HYBRID_RANGE, HYBRID_TEXT, HYBRID_INTERSECT, HYBRID_SCAN };
/* hybrid_point_step: a complete candidate list meets the point window
 * when that costs less than rechecking it (cost), or whenever it is
 * longer than the point trial's size (always). */
enum { POINT_STEP_COST, POINT_STEP_ALWAYS };
/* paged_statement_batches: a paged UPDATE or DELETE past
 * paged_statement_rows rows goes on a batch at a time once a quarter of
 * the memory budget is in use (memory), or at once (always). */
enum { STATEMENT_BATCHES_MEMORY, STATEMENT_BATCHES_ALWAYS };
/* paged_bigint_keys: BIGINT-keyed tables in a paged index: not at all,
 * when every key fits 32 bits (the wide layout), or with 64-bit keys. */
enum { BIGINT_KEYS_OFF, BIGINT_KEYS_FIT, BIGINT_KEYS_ON };
/* paged_secondary: postings packed in lists (1), one tree entry each (2). */
#define DB_PAGED_SECONDARY_LISTS 1
#define DB_PAGED_SECONDARY_ENTRIES 2
/* default_null_order (DuckDB's names): where a sort key without NULLS
 * FIRST or LAST puts NULLs. */
#define DB_NULLS_LOW 0             /* Below every value: first ascending (SQLite, MySQL, SQL Server). */
#define DB_NULLS_HIGH 1            /* Above every value: last ascending (PostgreSQL, Oracle). */
#define DB_NULLS_FIRST 2           /* First either way. */
#define DB_NULLS_LAST 3            /* Last either way. */
/* pg_stat_statements (stats.c): each statement text an application
 * prepared, its executions, time (ms) and rows. */
typedef struct db_query_stats {
    char *query;
    size_t size;
    unsigned long hash;
    long userid;
    unsigned long calls, rows;
    double total, minimum, maximum, squares;
} db_query_stats_t;
db_query_stats_t *db_query_stats_entry(db_t *db, const char *text, size_t size);
void db_query_stats_reset(db_t *db);
void db_query_stats_free(db_t *db);
unsigned long db_crc32(unsigned long crc, const void *data, size_t size);
unsigned long db_crc32_zeros(unsigned long crc, size_t size);
unsigned long db_crc32_combine(unsigned long a, unsigned long b, size_t b_size);
/* A snapshot page's payload, whose combination has its tables ready. */
#define CRC_PAGE_PAYLOAD 4076
/* A transaction's SETs: each changed setting's value before the first
 * and after the last plain (not LOCAL) one. */
typedef struct db_settings_saved {
    long before[DB_SETTING_COUNT], after[DB_SETTING_COUNT];
    unsigned char changed[DB_SETTING_COUNT];
} db_settings_saved_t;
void db_settings_init(db_t *db);
int db_setting_find(const char *name, size_t size);
const char *db_setting_name(int which);
const char *db_setting_description(int which);
long db_setting_default(int which);
int db_setting_is_spec(int which);
const char *db_setting_type(int which);
const char *db_setting_unit(int which);
const char *db_setting_category(int which);
int db_setting_parse(int which, const char *text, size_t size, long *out);
void db_setting_text(const db_t *db, int which, char *out, size_t room);
db_status_t db_setting_assign(db_t *db, int which, long value, int local);
const char *db_setting_report(const db_t *db, const char *name, size_t size, char *buffer);
void db_sessions_close(db_t *db);
void db_settings_end(db_t *db, int committed);

/* What a handle keeps of the db_config_t it was opened with: all but the
 * encryption key, which an open reads and never keeps. */
typedef struct db_kept_config {
    size_t memory_limit, max_sql_bytes, max_expression_nodes, max_expression_depth, batch_rows;
    void *(*allocate)(size_t bytes, void *user);
    void (*release)(void *pointer, void *user);
    void *allocator_user;
    size_t buffer_pool_size;
    int paged_secondary;
} db_kept_config_t;

struct db {
    db_kept_config_t config;
    ds_context_t context;
    ds_rh_map_t catalog;
    unsigned long layout_epoch;     /* Source of table layout versions. */
    /* CREATE INDEX CONCURRENTLY builds while others write (a server's,
     * which steps the build between rounds; index.c). */
    int concurrent_builds;
    int signals_ready;              /* signals (below) is initialized. */
    ds_vec_t journal;               /* Undo in reverse, encode forward at commit. */
    ds_vec_t savepoints;
    /* Row locks (SELECT ... FOR UPDATE and the others, concurrency.c): the
     * running transaction's rows (row_mark_t), and the parked transactions'
     * by row: row_marks maps a row to its first holder in mark_pool. */
    ds_vec_t marks;
    /* The open transaction's SET CONSTRAINTS (db_constraint_mode_t). */
    ds_vec_t constraint_modes;
    /* pg_stat_activity's rows, from a server (db_set_activity_source), and
     * the pg_cancel_backend and pg_terminate_backend requests it carries
     * out (pid, terminate). */
    db_activity_fn activity;
    void *activity_user;
    ds_vec_t signals;
    /* pg_prepared_statements' protocol rows, from a server
     * (db_set_statement_source). */
    db_statement_fn statement_source;
    void *statement_user;
    /* The change stream (stream.c): segments in the store's history, the
     * bytes of the one being written (tee), records written and not yet
     * synced, their consumer, the archive; compactions so far; a replica
     * (standby) and the time of its last applied record; a base backup
     * being written into this store; the history's identity. */
    unsigned long stream_serial, store_generation;
    int stream_capture;
    int stream_tee_ready;
    ds_vec_t stream_tee;
    ds_vec_t stream_pending;
    db_stream_fn stream_fn;
    void *stream_user;
    struct db_archive *archive;
    int standby, restoring, promote_requested, applying;
    int fenced;                     /* A primary without its quorum (failover): it refuses writes. */
    /* An engine thread's copy of a server's database (reader.c): reads
     * only, and nothing only the primary can answer (DB_COPY_READS); while
     * it captures a write for the primary, that write too (DB_COPY_WRITES,
     * writeset.c). */
    int reader_copy;
    int replay_paused;              /* pg_wal_replay_pause: a replica's server stops applying. */
    int stream_pending_ready;       /* stream_pending is initialized. */
    unsigned long restored_pages, applied_seconds, applied_micros;
    char identity[17];
    char instance[17];              /* dsadb.instance (db_store_instance), or "" until read. */
    /* Statements other than queries and CALL running (db_execute), less
     * those whose AFTER or INSTEAD OF triggers run now: a function they
     * call changes no data while one changes the schema (routine.c). */
    unsigned short changing;
    int cql_uuid_ready;             /* cql_uuid_rest (below) is made. */
    char *lineage;                  /* dsadb.history's text (db_identity_history), or NULL until read. */
    db_replication_fn replication;
    void *replication_user;
    db_report_fn report;            /* A server's settings for SHOW (db_set_report_source). */
    void *report_user;
    /* Advisory locks (advisory.c), and how many times one was let go; the
     * changes of the open transactions' and statements' holds, numbered
     * (a statement that waits, and ROLLBACK TO, take theirs back). */
    ds_vec_t advisory;
    int advisory_ready;
    int advisory_log_ready;
    unsigned long advisory_releases;
    ds_vec_t advisory_log;
    unsigned long advisory_serial;
    int row_marks_ready;
    int row_locks_ready;
    db_map_t row_marks;
    ds_vec_t mark_pool;
    size_t mark_free;
    struct db_live *live;
    struct ds_page_store *read_store;
    struct db_paged_writer *writer;
    struct db_isnap *live_index;     /* Derived tree during compaction or paged replay. */
    int rebuild_key64;               /* An index rebuild met a BIGINT key: 64-bit keys. */
    int paged_layout_changed;       /* Replayed an empty table's physical layout; read only. */
    int paged_layout_rules;         /* Preparing (not running) an empty table's UPDATE rules. */
    int sequences_drawn;            /* A copy's captured write drew from a range, or tried (sequence.c). */
    /* Decoded blocks of page-backed tables, newest first, charged to the
     * budget and kept below a quarter of the memory limit when unpinned. */
    struct db_disk_block *block_newest, *block_oldest;
    size_t block_bytes;
    /* Column mirrors (columnar.c): a cache as the blocks are, given back
     * when an allocation would pass the memory limit, unless pinned by
     * the query reading one. */
    struct db_column_mirror *mirrors;
    size_t mirror_bytes;
    int mirror_pins;
    /* While ROLLBACK is read and run, allocations may pass the memory
     * limit by DB_MEMORY_RESERVE: a transaction that filled the budget
     * can still end. */
    int memory_reserve;
    /* concurrency.c: transactions parked in sessions (their owners), the
     * slots they updated or deleted (row_lock_t to owner), the keys of the
     * rows they wrote (key_hold_t), and the owner a DB_BUSY statement
     * waits for. The open transaction is pinned when it cannot park, and
     * doomed when its changes could not return. */
    size_t parked;
    ds_vec_t parked_owners;
    /* The buffer pool (heap.c, evict.c): with buffer_pool_size set, rows
     * leave for the heap file at safe points while memory is past
     * row_eviction_threshold; the heap opens with the first. row_fault is
     * a bring-back that failed in this statement, which fails it. */
    size_t buffer_pool_size;
    struct db_heap *heap;
    long heap_policy;               /* The replacement policy its frames have. */
    char *heap_directory;
    ds_vec_t cache_bytes;
    size_t evict_cursor;
    size_t evict_floor;             /* Memory the last pass could not go below (0: it did). */
    /* Headroom: what the last statements added at their peak (decaying),
     * so a safe point leaves room for the next one (a load in batches). */
    size_t cache_start, cache_peak, statement_growth;
    int evicting;
    db_status_t row_fault;
    db_error_t row_fault_error;
    unsigned long heap_hits_seen, heap_reads_seen;
    unsigned long rows_evicted, rows_faulted, rows_peeked, evict_passes, evict_failures;
    db_map_t row_locks;
    ds_vec_t key_holds;
    const void *lock_holder;
    int pinned, doomed;             /* doomed: DB_DOOM_*, why. */
    /* The owners parked with rows they wrote unlocked (optimistic or
     * adaptive): a commit of one of those rows dooms them. The rows'
     * heat, conflicts each, a count-min sketch halved every window of
     * commits (adaptive locks the hot ones). */
    ds_vec_t loose_owners;
    ds_cms_t heat;
    int heat_ready;
    int compacting;                 /* db_compact's VACUUM: pg_stat's autovacuum. */
    unsigned long heat_commits;
    unsigned long txn_stamp;        /* The open transaction's transaction_serial: its age. */
    /* live.c: rows the log changed since its last rewrite (replay counts
     * them too), and when to compare them with the live rows again. */
    unsigned long logged_changes, compact_check;
    /* pg_stat_database, pg_stat_wal and pg_stat_bgwriter (monitor.c):
     * transactions ended, what a server reported (deadlocks, recovery
     * conflicts, sessions), temporary files, the log's segments, bytes,
     * writes and syncs, checkpoints and their time, since open or reset. */
    unsigned long stat_commits, stat_rollbacks, stat_deadlocks, stat_conflicts, stat_temp_files;
    unsigned long stat_sessions, stat_sessions_killed, stat_sessions_fatal, stat_sessions_abandoned;
    unsigned long stat_wal_records, stat_wal_writes, stat_wal_syncs, stat_checkpoints, stat_checkpoint_pages;
    double stat_temp_bytes, stat_wal_bytes, stat_wal_sync_ms, stat_checkpoint_ms;
    double stat_reset_time, stat_shared_reset_time, open_time;
    /* txid_current: the last number given, and the open transaction's. */
    unsigned long xid_last, xid_current;
    /* A paged handle's durable runs and online compactions, made with
     * the first (db_paged_state_of); NULL until then. */
    struct db_paged_state *paged;
    /* Two-phase commit (twophase.c): prepared transactions (db_prepared_t *),
     * the limit (max_prepared_transactions), and the commit markers a
     * store's replay met, to know which prepared files were committed. */
    ds_vec_t prepared_xacts, prepared_markers;
    int prepared_ready;
    int notifies_pending;           /* db_set_notifies_pending: the session queued NOTIFYs. */
    long max_prepared;
    unsigned long statement_serial; /* Top-level statements run: parallel marks hold within one. */
    int logical_publications;       /* A publication exists: commits write their changes in logical form. */
    int read_only;                  /* The open transaction is READ ONLY. */
    unsigned long subscriptions_serial; /* Bumped by subscription statements: the server looks again. */
    /* db_open_live_rewound: the serial the replay stops after, and where
     * that segment ends (a page and its bytes), found by the replay. */
    unsigned long rewind_to, rewind_page;
    size_t rewind_used;
    int rewind_cut;
    int transaction;
    unsigned long transaction_serial; /* Counts BEGINs; scopes SET CONSTRAINTS. */
    struct db_regex *regex_cache;   /* Compiled patterns, most recent first. */
    struct db_jsonpath *jsonpaths;  /* Parsed jsonpaths, most recent first (jsonpath.c). */
    unsigned long random;           /* State for unrepeatable TABLESAMPLE seeds. */
    /* cql_timeuuid(): the last time it gave, in 100 ns ticks since 1582,
     * and the clock sequence and node of this database's UUIDs. */
    unsigned long cql_ticks_hi, cql_ticks_lo;
    unsigned char cql_uuid_rest[8];
    /* NOTIFY and pg_notify (notify.c): waiting for their transactions,
     * and sent for the consumer; NULL until the first. */
    struct db_notify *notify;
    /* cql_write_time(): the client's timestamp for the statement running,
     * in microseconds, when cql_write_set (CQL's protocol gives it). */
    unsigned long cql_write_hi, cql_write_lo;
    /* The CQL statement last compiled (cql.c): what db_cql_info gives of
     * it, by DB_CQL_*, for CQL's protocol; NULL for what it had none of. */
    char *cql_info[4];
    int cql_catalog;                /* It read CQL's system tables: the catalog's rows, as it was. */
    int has_triggers;               /* A trigger may exist; cleared by a scan finding none. */
    int defining;                   /* Preparing a stored definition: no temporary tables. */
    int overloads;                  /* Some routine has overloads (T341): name#2, name#3, ... */
    const char *defining_module;    /* CREATE MODULE: the module its routines belong to. */
    const char *dropping_module;    /* DROP MODULE: the module whose routines may go. */
    int session_read_only;          /* SET SESSION CHARACTERISTICS: transactions are READ ONLY. */
    int session_zone;               /* SET TIME ZONE: minutes east of UTC (0, UTC, by default). */
    const struct db_zone *session_named;  /* SET TIME ZONE 'Europe/Rome': its rules (zones.c); NULL: session_zone. */
    struct db_zone *zones;          /* Named zones read so far (zones.c). */
    char zone_text[16];             /* db_current_time_zone's displacement. */
    int next_access_mode;           /* SET TRANSACTION outside one: 1 READ ONLY, 2 READ WRITE next. */
    int next_isolation;             /* ... and its ISOLATION LEVEL (1, 2, 3; 0 none). */
    char *session_user;             /* SET SESSION AUTHORIZATION; NULL: "dsadb". */
    char *login_user;               /* db_session_login's user; NULL: none (embedded). */
    /* pg_stat_statements: entries, and an index of them by hash (stats.c). */
    db_query_stats_t *query_stats;
    db_advice_t *advice;           /* Index advice (analyze.c). */
    size_t advice_count, advice_room;
    size_t query_stats_count, query_stats_capacity;
    size_t *query_stats_index;
    size_t query_stats_slots;
    unsigned long query_stats_generation;
    char *session_role;             /* SET ROLE; NULL: none. */
    /* Roles and privileges (authorization.c): kept in hidden tables, read
     * into a cache that auth_serial invalidates; it changes with every
     * GRANT, REVOKE, role change, undo, session user or role. */
    unsigned long auth_serial;
    struct db_auth_cache *auth;
    int internal_auth;              /* Running authorization.c's own SQL. */
    int text_mode;                  /* DB_TEXT_*: SET sql_mode, standard_conforming_strings. */
    long settings[DB_SETTING_COUNT]; /* settings.c */
    /* A live store's last page as the last segment wrote it (snapshot.c):
     * the next small commit continues it without reading it back. */
    unsigned char *delta_tail;
    unsigned long delta_tail_number;
    int delta_tail_valid;
    /* The running session made temporary objects (reader.c): kept with
     * the session, never cleared. */
    int session_temporaries;
    /* session.c: the session statements run in (NULL: the handle's own),
     * and the handle's own state while another is in use. */
    db_session_t *current_session, *home_session;
    /* The running session's temporary namespace, pg_temp_<temp_id> (0:
     * the handle's own, whose temporary tables keep bare names), and the
     * last number a session took. */
    unsigned long temp_id, session_serial;
    /* Snapshot isolation (concurrency.c): REPEATABLE READ beside other
     * sessions. Commits are counted; the open transaction's snapshot is
     * the count when it began (snapshot_on); snapshots lists the open
     * ones; the commits after the oldest stay in history with their undo;
     * hidden of the newest are out of the tables for the running
     * transaction, hidden_rows their rows. */
    unsigned long commit_serial, snapshot;
    int snapshot_on, history_ready, hidden_rows_ready;
    /* The open transaction's snapshot is taken by its first query (the
     * database as of then, not its BEGIN), as PostgreSQL's is. */
    int snapshot_pending;
    ds_vec_t snapshots, history;
    size_t hidden, history_rows;
    db_map_t hidden_rows;
    /* The open transaction's isolation level (1 READ COMMITTED, 2
     * REPEATABLE READ, 3 SERIALIZABLE; 0 none) and whether a statement
     * has run in it (SET TRANSACTION ISOLATION LEVEL comes before one). */
    int isolation, txn_queried;
    /* Serializable snapshot isolation (ssi.c): the serializable
     * transactions running or committed that a running one may still
     * depend on, the running transaction's (ssi), the clock their starts
     * and commits read, and a read that doomed the running one, acted on
     * when its statement ends. */
    ds_vec_t ssi_xacts, ssi_spare;
    int ssi_ready, ssi_doom;
    unsigned long ssi_clock;
    struct db_ssi_xact *ssi;
    /* db_set_group_commit: commits that would sync leave it owed, for
     * db_sync to pay once for all of them. */
    int group_commit, sync_owed;
    /* statement_timeout: when the running statement started (clock()). */
    unsigned long statement_started;
    /* The settings this transaction changed (bits by setting): their
     * values when it started, and the values a commit keeps (SET; SET
     * LOCAL's end with the transaction). */
    /* SET in the open transaction (settings.c): what its end restores,
     * made at the first such SET and kept for later transactions. */
    struct db_settings_saved *settings_saved;
    int settings_changed;           /* settings_saved holds this transaction's. */
    /* SET FOREIGN_KEY_CHECKS = 0: the foreign keys of tables created
     * meanwhile wait, each an ALTER TABLE ... ADD statement (char *), until
     * the checks are on again. */
    int foreign_checks_off;
    ds_vec_t pending_keys;
    unsigned long rls_serial;       /* Policies changed: statements reading them are prepared again. */
    int rls_depth;                  /* Policy queries being parsed inside one another. */
    int function_depth;            /* Running SQL/PSM functions, which cannot change data. */
    /* SQL/PSM: the running routine's variables, which OP_VARIABLE reads,
     * and how deep CALLs nest. */
    struct db_frame *frame;
    size_t call_depth;
    /* Schemas (SQL:2023 4.20, 11.1): an object of schema s has the catalog
     * key "s.name", one of public the bare name; schema s itself is the
     * entry "s." (view_text "SCHEMA owner"). Unqualified names look in the
     * default schema first, then in public: the session's (SET SCHEMA),
     * or inside a stored definition, or a CREATE of one, its own. */
    char *session_schema;           /* SET SCHEMA; NULL: public. */
    const char *scope_schema;       /* The definition's schema (NULL: public)... */
    int scope_set;                  /* ...when set; else session_schema. */
    int uncertain;                  /* The store's tables may not match its files: no clean close. */
    unsigned long resolution_serial; /* SET SCHEMA or a new object in a schema. */
    unsigned long resolved_names;   /* Unqualified names resolved so far. */
    unsigned long ddl_serial;       /* Counts schema changes and undone changes. */
    unsigned long order_serial;     /* Numbers each arrangement of an index's ordered view. */
    ds_vec_t prepared;              /* db_prepared_t: PREPARE's statement names. */
    ds_vec_t mdx_objects;           /* db_mdx_object_t: CREATE SESSION MEMBER and SET (mdx.c). */
    unsigned long prepared_serial;
    int dynamic_depth;              /* EXECUTE preparing the statement it names. */
    int execute_depth;              /* db_execute calls in progress. */
    ds_vec_t cursors;               /* db_cursor_t *: DECLARE CURSOR. */
    int has_assertions;             /* An assertion may exist. */
    int trigger_depth;              /* Statements executing within triggers. */
    /* System versioning: the transaction's time, read at its first use, and
     * a clock fixed by db_set_clock. */
    db_temporal_t version_time, fixed_clock;
    int version_time_set, clock_fixed;
    struct db_transition *transitions; /* Transition tables in scope. */
    size_t used;
    /* Released small blocks kept for reuse, by size class (memory.c),
     * when the default allocator serves: rows and their versions come
     * and go in the thousands. Not counted in used. */
    void *block_cache[DB_BLOCK_CLASSES];
    size_t block_cache_bytes;
    size_t foreign_keys;            /* Constraints held by tables, live or dropped. */
    size_t peak;
    size_t statements;
    size_t vector_indexes;          /* Live native vector projections pin this handle. */
    size_t readers;
    db_progress_fn progress;
    void *progress_user;
    size_t progress_interval, progress_remaining;
    int matview_writes;            /* A materialized view's own statements are running. */
    int cql_write_set;             /* cql_write_hi and cql_write_lo hold the client's timestamp. */
    struct db_ivm *ivm;            /* Incremental views, as their tables' changes need them. */
    struct db_table *ivm_hidden;   /* Their hidden table, looked up once per ddl_serial... */
    unsigned long ivm_hidden_serial; /* ...this one plus one. */
    struct db_ivm_shadows *ivm_shadows; /* Tables bound to their changed rows while preparing. */
    unsigned long random_state[4];  /* RANDOM() and UUIDs: xoshiro128**, 32-bit words. */
    size_t sort_memory;
    char *temp_directory;
    int random_seeded;
    db_status_t allocation_error;
    db_error_t error;
};

typedef struct db_series {
    db_table_t schema;
    db_expr_t *arg[3];
    db_program_t *program[3];
    db_type_t type;
    char *column, *ordinal_name;
    long current, stop, step;
    int done;
    db_value_t cell[2];
    /* GENERATE_SERIES of dates or timestamps by an interval: the next
     * value, the bound and the step, and 1 ascending or -1 descending. */
    int temporal, direction;
    db_value_t value, limit, interval;
} db_series_t;
/* The series' next value, value + interval, as the series' type: a DATE
 * series' steps must be whole days. 0 past the datetime range. */
db_status_t db_series_step(db_stmt_t *s, db_series_t *g, db_value_t *next);
void db_series_settle(db_stmt_t *s);

typedef enum db_set_op {
    SET_INPUT, SET_UNION, SET_INTERSECT, SET_EXCEPT
} db_set_op_t;

/* WHERE col = value, or col IN (values), on a column of the statement's
 * FROM derived table, its values fixed for one execution: they go to each
 * arm of the derived query, which reads the column straight from its
 * table, so that the arm reads only rows holding one of them (db.c,
 * pushed_access). The arms keep their predicates, WHERE its conjunct. */
typedef struct db_pushdown {
    struct db_derived *derived;
    struct db_pushdown *next;
    db_expr_t **values;
    db_value_t *bound;
    size_t count, arm_count;
    size_t leaves;                 /* The query's arms, those that take the values or not. */
    struct db_stmt **arms;
    size_t *columns;               /* The table column each arm reads. */
    /* Bounds instead of values: values[0] the lower, values[1] the upper;
     * DB_PUSHED_* below. 0 for values. */
    int range;
} db_pushdown_t;
#define DB_PUSHED_LOWER 1
#define DB_PUSHED_UPPER 2
#define DB_PUSHED_LOWER_OPEN 4
#define DB_PUSHED_UPPER_OPEN 8

typedef struct db_set {
    db_set_op_t op;
    int all;
    struct db_set *left, *right;
    size_t *left_map, *right_map;  /* CORRESPONDING: each column's position in an operand. */
    db_stmt_t *input;
    size_t width;
    int *types;
    unsigned char collations[DB_MAX_COLUMNS]; /* Columns compare and dedupe under them. */
    unsigned char smallints[DB_MAX_COLUMNS];  /* Each column's DB_SMALL_*, as its operands'. */
    /* Execution state. Each leaf holds at most one borrowed input batch. */
    const db_batch_t *batch;
    size_t position;
    int opened, finished, right_ready, map_ready;
    db_map_t counts;
    db_text_block_t *text;
} db_set_t;

/* A predicate's leading comparison of a column with an INTEGER constant. */
typedef struct db_leading {
    size_t column;
    long value;
    unsigned char pass[3];         /* Outcome by sign of cell - value, plus one. */
    int decides;                   /* A passing INTEGER cell passes the predicate. */
    /* Unless ranged is 0: the passing cells x are those with x - low <= span,
     * in unsigned arithmetic. */
    int ranged;
    unsigned long low, span;
} db_leading_t;

/* What few statements plan, kept apart from db_stmt_t (its rare): a
 * period index (period.c), an index on a period's start and end whose
 * interval tree finds the rows meeting [period_low, period_high],
 * literals or parameters a conjunct gives; and the values the equalities
 * on a range index's first `prefix` columns give, its range or its
 * ORDER BY on the column after them (EP01). */
typedef struct db_stmt_rare {
    /* WHERE gained the restrictions its disjunctions imply of single
     * tables (analyze.c, the join order; plan.c, derive_restrictions). */
    int restrictions_derived;
    db_index_t *period_index;
    db_expr_t *period_low, *period_high;
    size_t prefix;
    db_expr_t *equal[DSADB_ORDER_KEYS_MAX];
    int order_next;                /* ORDER BY reads the column after them. */
    /* An IN list on one column of the UNIQUE key or index probed, its
     * others equal (index_keys[in_key] NULL): a probe for each value, the
     * first in_values, the rest by ->next (plan_index). */
    db_expr_t *in_values;
    size_t in_key;
    /* in_values is an array (= ANY's) whose elements are the list. */
    int in_array;
    /* The WHERE is the UNIQUE key's terms alone (its columns' equalities,
     * the IN list): the probe's rows need no other test (probe_exact). */
    int key_exact;
    /* Programs of the probe's computed values (CAST(? AS UUID), lower(?)),
     * NULL for a bound one: index_keys' parallel, the IN list's, and
     * probe_list's (a primary key's list). */
    db_program_t **key_programs, **list_programs, **member_programs;
    /* probe_list's entries that are arrays (= ANY's), and the slots a run
     * finds for such a list (probe_slots then). */
    unsigned char *member_arrays;
    size_t *list_slots, list_room;
    /* SET [LOCAL] of a custom setting (a name with a dot, app.user), or
     * RESET of one: 1 SET, 2 SET LOCAL, 3 RESET; its value NULL for
     * DEFAULT (transaction.c). */
    int custom_kind;
    char *custom_name, *custom_value;
    /* ALTER TABLE ... {DISABLE | ENABLE [REPLICA | ALWAYS]} TRIGGER: the
     * state ('D', 'O', 'R', 'A'), and the trigger's name, NULL for ALL or
     * USER (db_trigger_state_set). */
    int trigger_state;
    char *trigger_name;
    /* ALTER TABLE ... ALTER CONSTRAINT name: the foreign key, and its new
     * deferral plus 4 (1 DEFERRABLE, 2 INITIALLY DEFERRED; db.c). */
    char *altered_constraint;
    int constraint_deferral;
    /* pg_input_is_valid and pg_input_error_info: SELECT CAST (? AS type)
     * for the last type named, kept among domain_rules (which finalize
     * it), and the schema it was made under (builtins.c). */
    db_stmt_t *input_cast;
    size_t input_slot;
    unsigned long input_serial;
    char input_type[64];
    long input_limit;              /* Its character type's length, 0 for none... */
    int input_fixed;               /* ...and whether it is CHAR's. */
    /* NOTIFY channel, 'payload' (notify.c); the payload NULL for none. */
    char *notify_channel, *notify_payload;
    /* MERGE ... RETURNING: the action of the row returned (merge_action()). */
    int merge_action;
    /* MERGE with WHEN NOT MATCHED BY SOURCE: the query column of its source
     * mark (DB_ROW_ID_SOURCE), 0 without such clauses. */
    size_t merge_source;
    /* MERGE ... RETURNING's source columns: its outer references, each the
     * query column whose value it takes for a returned row (db.c). */
    size_t *returning_columns;
    size_t returning_count;
    /* INSERT, UPDATE and MERGE: the target's expression defaults parsed
     * (each as written, then CAST to its column's type), then compiled, by
     * column; NULL for a column without one. */
    struct db_expr **default_trees;
    struct db_program **default_programs;
    /* CREATE TABLE's LIKE ... INCLUDING COMMENTS: the sources' catalog
     * keys, whose column comments the new table takes (comment.c). */
    char *like_comments[4];
    size_t like_comment_count;
    /* Row types the plan made of record variables' fields (plan.c), each
     * the next one's ->shape: finalizing destroys them. */
    struct db_table *shapes;
    /* json[b]_populate_record's conversions: a statement of their own and
     * the domains' rules (jsonb_sql.c), in the arena. */
    struct db_populate *populate;
    /* A SELECT that reads a view's base table in its place (plan.c,
     * merge_view): the view, whose columns its names read, each column's
     * base column, and the view's key. */
    const struct db_table *merged_view;
    size_t *merged_map;
    const char *merged_key;
    int merged_any;                /* That, or a joined view's (db_join_t). */
} db_stmt_rare_t;

#define DB_PERIOD_INDEX(s) ((s)->rare ? (s)->rare->period_index : (db_index_t *)NULL)
#define DB_RANGE_PREFIX(s) ((s)->rare ? (s)->rare->prefix : (size_t)0)

struct db_stmt {
    /* pg_stat_statements: the text an application prepared (track_statements),
     * and its entry while the generation holds. */
    char *stat_text;
    size_t stat_size;
    size_t stat_entry;
    unsigned long stat_generation;
    double stat_ms;                 /* The current execution's time so far. */
    int stat_committed;             /* pg_stat_database counted this autocommit run as committed. */
    int stat_open;
    /* A CALL's dynamic result sets (T471), in the order their cursors
     * opened: result_index 0 is the statement's own result (its OUT
     * parameters' row), i > 0 the i-th set, read from result_row on. */
    struct db_result_set *result_sets;
    size_t result_count, result_index, result_row;
    db_set_t *compound;
    db_value_t *set_row;
    db_derived_t *sources, *left_derived;
    db_expr_t *left_refs;          /* The first FROM item's references to enclosing queries. */
    db_program_t **left_programs;
    db_series_t *series;
    struct db_disk_scan *disk_scan;
    db_page_scan_stats_t page_stats;
    db_value_t *hash_view;         /* Stable text for memory-only page-source hash keys. */
    db_info_kind_t info;
    int raw_doubles;               /* DB_RAW_REALS and DB_RAW_VALUES (below). */
    db_t *db;
    db_kind_t kind;
    db_state_t state;
    int vacuum_indexed;             /* VACUUM (INDEXED): 1; VACUUM (BACKGROUND): 2; DB_VACUUM_* flags. */
    int uses_clock;
    int uses_sample;               /* Draw a TABLESAMPLE seed per execution. */
    int binding_types_valid, values_query, existence_only;
    /* A recursive arm: how often it names its WITH query (FROM and
     * subqueries); one that names it in FROM alone can stream. */
    size_t recursive_refs;
    size_t batch_capacity;
    /* A distance's vectors given as text, as their numbers (vector.c): a
     * query vector is read once, not for every row. */
    struct db_vector_texts *vector_texts;
    db_temporal_t clock_value;
    db_chunk_t *chunks, *text_chunks;
    ds_vec_t columns;              /* db_column_t, CREATE only */
    ds_vec_t projections;          /* db_projection_t */
    ds_vec_t write_exprs;         /* db_expr_t*, row-major */
    ds_vec_t programs;             /* db_program_t*, owns code vectors */
    db_value_t *case_values;       /* Operands of the extended CASEs being evaluated. */
    size_t case_depth, case_capacity;
    size_t case_operand;           /* While compiling: the code of the extended CASE's operand. */
    ds_vec_t parameters;           /* db_parameter_t */
    struct db_graph_match *graph_matches; /* Arena: exact one-hop GRAPH_TABLE bindings. */
    char *savepoint_name;
    char *gid;                     /* PREPARE TRANSACTION, COMMIT and ROLLBACK PREPARED: the identifier. */
    char *table_name;
    char *old_column, *new_name;
    struct db_graph_spec *graph_definition; /* CREATE PROPERTY GRAPH; NULL for DROP. */
    int if_exists, restart_identity;
    db_table_t *table;
    char *alias;
    ds_vec_t visible;              /* Unqualified columns while binding named joins. */
    int has_named_joins;
    /* A query calls a function that may change data (db_calls_writer): 0
     * not yet known, 1 no, 2 yes. */
    int writer_calls;
    size_t join_scope;             /* While a join's ON binds: the joins its names see; 0 all. */
    ds_vec_t joins;                /* Left-deep FROM list of db_join_t. */
    /* The cost-based join order (analyze.c): the FROM list was reordered,
     * the first table's place as written, and EXPLAIN's note. */
    int reordered;
    size_t left_written;
    char *join_order_note;
    /* ANALYZE: the tables named (none: every table). */
    int analyze;
    char **analyze_names;
    size_t analyze_count;
    db_expr_t *having;
    db_program_t *having_predicate;
    db_stage_filter_t *left_filters;
    unsigned long filtered_prefixes;
    unsigned long left_id, limit_left_id;
    db_row_holder_t held;          /* The scan's evicted row, decoded until the next (evict.c). */
    int lookup_row_id, id_order; /* -1 descending, +1 ascending, 0 unspecified. */
    size_t left_width, input_width, join_depth;
    size_t computed_slots;         /* Hidden joined-row slots of computed join keys. */
    size_t drain_join, join_floor;
    int preserves_right, transient_rows;
    db_value_t *joined_row;
    ds_vec_t groups;               /* db_group_key_t, in tuple order. */
    ds_vec_t aggregates;           /* db_aggregate_t */
    ds_vec_t order;                /* db_order_t */
    ds_vec_t results;              /* Packed projections followed by hidden sort keys. */
    size_t result_width, result_position;
    size_t keep;                   /* LIMIT + OFFSET for bounded ORDER BY. */
    size_t sort_memory;
    char *temp_directory;
    struct db_spill *spill;
    db_search_stats_t search_stats;
    int distance_order;           /* Pure two-leaf vector distance as first sort key. */
    int vector_index;             /* 1 + the HNSW index whose graph proposes that sort's rows (plan.c), or 0. */
    db_sort_stats_t sort_stats, group_sort_stats, distinct_sort_stats;
    int sorted_distinct, with_ties, ties_done;
    struct db_group_cursor *group_cursor;
    size_t aggregate_key_width;
    db_text_block_t *run_text, *batch_text;
    int hashing_groups;            /* Hybrid hash grouping is reading its input. */
    /* Hybrid hash grouping: groups in a map (phase 1), then the group sort
     * (phase 2), then done (3); 0 before it starts. */
    db_map_t hybrid_map;
    db_text_block_t *hybrid_text;
    size_t hybrid_width, hybrid_cursor;
    int hybrid_phase;
    struct db_int_groups *int_groups; /* Hybrid groups of one INTEGER key (select.c), or NULL. */
    size_t run_text_bytes;
    char *run_cursor;                /* Free room in the newest run_text block. */
    size_t run_room;
    int owns_heap_text;
    db_value_t *tie_row;
    /* The top-N set: its tuples in a pool, a binary max-heap of their
     * pool slots ordered by the ORDER BY and then by arrival, and once the
     * input ends the same slots sorted ascending, read from best_next. */
    char *best_pool;
    size_t *best_heap;
    unsigned long *best_seq;
    size_t best_count, best_room, best_bytes, best_next;
    unsigned long best_arrivals;
    db_map_t output_set;
    /* A sorted DISTINCT first drops repeats it finds in a bounded set. */
    db_map_t distinct_filter;
    db_text_block_t *distinct_text;
    db_text_block_t *seen_text;    /* Strings the DISTINCT aggregates' sets keep, rows not outlasting them. */
    size_t distinct_bytes;
    int distinct_filtering;        /* 1 while the set takes new rows, 2 once full. */
    db_value_t *candidate;
    int distinct, grouped, materialized;
    db_group_input_t group_input;
    const db_value_t *aggregate_values;
    size_t aggregate_state_bytes;
    int has_average;
    int has_ordered;               /* Groups are folded one at a time. */
    size_t ordered_width;          /* Extra cells per sorted group record. */
    db_expr_t *where;
    db_program_t *predicate;
    db_expr_t *lookup, *lower_id, *upper_id;
    int lower_open, upper_open, symmetric_range;
    db_expr_t *page_key_lower, *page_key_upper;
    /* An equality's bound, or a range or IN list of bounds (plan.c's
     * secondary_choose), re-read each execution. */
    db_expr_t *page_secondary;
    size_t page_secondary_column;
    db_value_t page_lo_value, page_hi_value;
    unsigned char page_columns[DB_MAX_COLUMNS];
    int page_lo_open, page_hi_open, page_key_symmetric;
    int range_decides;             /* The WHERE is exactly the primary key bounds above. */
    int page_own;                  /* The cursor takes decoded rows: no block cache. */
    size_t scan_first, scan_end;
    char *plan;
    ds_vec_t targets;       /* Named targets, in VALUES order. */
    size_t insert_width;
    size_t nodes;
    size_t limit;
    size_t offset;
    size_t limit_parameter, offset_parameter; /* One-based, zero means literal. */
    db_expr_t *percent;            /* FETCH FIRST n PERCENT: the literal or parameter. */
    db_expr_t *sample_filter;      /* TABLESAMPLE predicates for WHERE. */
    unsigned long sample_seed;     /* Drawn per execution when no REPEATABLE is given. */
    size_t position;
    size_t matched;
    size_t emitted;
    size_t changes;
    int key_range;                 /* Try bounded resident key probes on execution. */
    int key_order_plan;            /* ORDER BY the INTEGER primary key leads: 1 ASC, -1 DESC. */
    int key_cursor;                /* This run reads keys key_first..key_end: 1 up, -1 down. */
    size_t key_first, key_end, key_slot_capacity;
    int range_active, count_blocks;
    size_t covered_count;          /* Matched live rows represented by whole page ranges. */
    db_expr_t **probe_list;
    db_value_t *probe_values;      /* A paged IN list's keys this run, ascending. */
    size_t probe_value_count;
    db_expr_t *probe_query;        /* Positive key membership or scalar equality. */
    int query_probed;
    size_t probe_keys;
    int probe_row_id, probe_exact;
    /* INSERT ... VALUES of one row into a plain table (db.c fast_insert):
     * 0 unexamined, 1 that shape, 2 not, for the table's version. */
    int fast_insert;
    unsigned long fast_insert_version;
    int where_checked;             /* joined_next applied the WHERE to the row it returned. */
    size_t *probe_slots, probe_count;
    /* Parallel scans (parallel.c): a mark per slot of the scanned table,
     * valid while its slots, their count and its write serial hold. */
    unsigned char *parallel_marks;
    size_t parallel_total;
    const void *parallel_slots;
    unsigned long parallel_serial, parallel_launched, parallel_statement;
    size_t point_row;
    int scan_fallback;             /* This execution's key probe reads every row: a DOUBLE key near 2^53 and beyond. */
    /* A one-key, one-column point lookup: 1 when the column is an
     * INTEGER, 2 for another type (db_lookup_cells). */
    int integer_point_api;
    size_t *point_columns; /* output slots for a single exact primary-key probe */
    /* SERIALIZABLE (ssi.c): the key the table's probe read, when one did. */
    int ssi_keyed;
    unsigned long ssi_list, ssi_hash;
    /* FOR UPDATE | NO KEY UPDATE | SHARE | KEY SHARE (concurrency.c): the
     * mode (DB_ROW_*), NOWAIT (1) or SKIP LOCKED (2), OF's names (lock_all:
     * a clause without OF), whether the first FROM item is locked, the
     * hidden result slot of the locked rows' ids, and an execution that
     * buffers its rows while it locks them. */
    int lock_mode, lock_wait, lock_all, lock_left, lock_running;
    int advisory_calls;             /* Calls an advisory lock function: its rows are made at once. */
    char **lock_of;
    size_t lock_of_count, lock_slot;
    int group_all, empty_group, order_all;
    int star, if_not_exists, no_data, default_values, skip_conflict;
    int temporary, on_commit_delete;   /* CREATE ... TEMPORARY TABLE, ON COMMIT DELETE ROWS. */
    int or_replace;                /* CREATE OR REPLACE VIEW */
    int storage_policy;            /* WITH (storage = ...) or SET: DB_STORAGE_* + 1; 0 none. */
    int ledger;                    /* WITH (ledger = ...) or SET: 1 on, 2 off, 3 updatable; 0 none. */
    int write_times;               /* WITH (write_times = ...) or SET: 1 on, 2 off; 0 none. */
    unsigned long ledger_id;       /* WITH (ledger_id = n): the ledger table's number, as dumps keep it. */
    char *partition_key_text;      /* WITH (partition_key = '...'): key_layout.c reads it. */
    char *clustering_order_text;   /* WITH (clustering_order = '...'). */
    int owner_change;              /* ALTER SCHEMA ... OWNER TO: its entry replaced. */
    int default_ttl;               /* WITH (default_time_to_live = n) or SET: n + 1; 0 none. */
    char **conflict_columns;       /* ON CONFLICT (columns) */
    size_t conflict_count;
    size_t conflict_unique;        /* 0: the INTEGER primary key; else the UNIQUE map at index - 1 */
    db_upsert_set_t *upsert;
    db_expr_t *upsert_where;
    db_program_t *upsert_predicate;
    int binding_upsert;
    int binding_row;               /* RETURNING and CHECK read the written row. */
    ds_vec_t check_defs;           /* CREATE TABLE: db_check_def_t */
    ds_vec_t generated_defs;       /* CREATE TABLE: db_generated_def_t */
    ds_vec_t generated;            /* Writes: db_generated_program_t of the target */
    ds_vec_t unique_defs;          /* CREATE TABLE: db_unique_def_t */
    ds_vec_t foreign_key_defs;     /* CREATE TABLE: db_foreign_key_def_t */
    ds_vec_t merge_clauses;        /* MERGE: db_merge_clause_t; the query is insert_source */
    ds_vec_t checks;               /* Writes: db_check_program_t of the target */
    /* RETURNING evaluates the projections over each written row before the
     * change is published, and serves the owned copies as the result. */
    int returning;
    ds_vec_t returned;             /* db_value_t *, result_width cells each */
    /* An UPDATE in place (mutation.c): the new values of the SET columns,
     * row by row, and the rows' slots, until they are written. */
    db_value_t *update_cells;
    size_t *update_slots, update_room;
    int auto_key;                  /* INSERT omits the INTEGER primary key. */
    int default_key;               /* VALUES writes DEFAULT into the INTEGER primary key. */
    int lock_any;                  /* LOCK TABLES or UNLOCK TABLES: outside a transaction too. */
    int matview_action;            /* ST_MATVIEW: 1 CREATE, 2 REFRESH, 3 DROP, 4 CREATE INCREMENTAL. */
    char *matview_columns;         /* CREATE MATERIALIZED VIEW name (columns): the list's text. */
    int comment_kind;              /* COMMENT ON: DB_COMMENT_TABLE, ... */
    int collation_action;          /* ST_COLLATION: 1 CREATE, 2 DROP. */
    int collation_base;            /* CREATE COLLATION: the collation it names. */
    char *comment_text;            /* COMMENT ON ... IS: NULL removes the comment. */
    int identity_fill;             /* INSERT generates the identity column. */
    char *view_text;               /* CREATE VIEW: the stored query source. */
    int drop_view;                 /* DROP VIEW rather than DROP TABLE. */
    int drop_function;             /* DROP FUNCTION (a view-like catalog entry). */
    int drop_procedure;            /* DROP PROCEDURE, which also sets drop_function. */
    int drop_trigger;              /* DROP TRIGGER */
    int drop_domain;               /* DROP DOMAIN 1, DROP TYPE 2 */
    int drop_assertion;            /* DROP ASSERTION */
    int drop_schema;               /* DROP SCHEMA */
    int drop_module;               /* DROP MODULE */
    int check_subqueries;          /* Validating a CHECK that may contain subqueries (F671). */
    /* DROP FUNCTION name (types) or DROP SPECIFIC FUNCTION key (T341). */
    int drop_specific, drop_typed;
    size_t drop_type_count;
    db_column_t *drop_types;
    char **schema_elements;        /* CREATE SCHEMA: its schema elements' text... */
    size_t schema_element_count;   /* ...run in the new schema. */
    int resolves;                  /* An unqualified name was resolved: SET SCHEMA... */
    unsigned long resolution_serial; /* ...or a new schema object prepares it again. */
    int catalog_text;              /* Its text was read from the catalog (SHOW CREATE TABLE): */
    unsigned long ddl_serial;      /* ...a schema change since prepares it again. */
    int chain;                     /* COMMIT or ROLLBACK AND CHAIN */
    /* A data change delta table's statement returns every column of the
     * rows it changes: DELTA_OLD, DELTA_NEW or DELTA_FINAL, which keeps the
     * rows' identifiers to check them once the change is done. */
    int delta;
    ds_vec_t final_ids;            /* unsigned long */
    /* A query with delta tables: has_delta; its result is computed when it
     * executes and read back from returned (buffered). */
    int has_delta, buffered, delta_running;
    int domain_validate;           /* ALTER DOMAIN: stored values must satisfy the new definition. */
    /* Writes: the target's domain columns, db_domain_rules_t. */
    ds_vec_t domain_checks;
    ds_vec_t domain_rules;         /* db_stmt_t *: casts to domains (OP_DOMAIN). */
    /* A domain's rules (db_domain_rules): checks holds its CHECK programs
     * over a one-cell row. */
    const char *domain_name;
    int domain_not_null;
    int instead;                   /* The view's INSTEAD OF triggers do it: the event. */
    struct db_match_state *match_state; /* MATCH_RECOGNIZE: the match being evaluated. */
    /* INSERT, UPDATE or DELETE through an updatable view: names resolve to
     * the view's columns, base-marked expressions to the base table's. */
    db_view_column_t *view_columns;
    size_t view_count;
    char *view_name;
    db_table_t *view_table;
    db_expr_t *view_where;         /* Every level's condition, base-marked. */
    db_view_check_t *view_checks;  /* What WITH CHECK OPTION requires, innermost view first. */
    size_t view_check_count;
    struct db_trigger_set *triggers; /* Triggers firing for this execution. */
    /* The body of an SQL-invoked function: its parameters are the
     * statement's parameters, referenced by name. */
    char *function_name;
    char **function_names;
    db_column_t *function_types;
    size_t function_count;
    int drop_sequence;             /* DROP SEQUENCE */
    db_sequence_def_t *sequence_def; /* CREATE/ALTER SEQUENCE, or the identity column's options. */
    int identity_always, overriding; /* CREATE TABLE identity; INSERT OVERRIDING SYSTEM (1) / USER (2) VALUE */
    size_t identity_column;        /* CREATE TABLE: identity column, or DB_NONE. */
    char *identity_target;         /* ALTER TABLE ... ALTER COLUMN c RESTART: the column. */
    int identity_add;              /* ALTER COLUMN c ADD GENERATED ... AS IDENTITY; -1 DROP IDENTITY. */
    ds_vec_t sequences;            /* db_table_t * of sequences the statement's expressions use. */
    ds_vec_t definitions;          /* db_table_t * of views and functions expanded by the parser. */
    int alter_action;              /* ALTER COLUMN: SET/DROP DEFAULT, SET/DROP NOT NULL. */
    int if_column;                 /* ADD COLUMN IF NOT EXISTS, DROP COLUMN IF EXISTS. */
    char *constraint_name;         /* ALTER TABLE ... DROP CONSTRAINT, DROP INDEX */
    char *primary_name;            /* CREATE TABLE: the INTEGER primary key's declared name */
    char *period_name;             /* CREATE TABLE: PERIOD FOR name (start, end) */
    char *period_columns[2];
    size_t period_start, period_end;
    db_expr_t *period_check;       /* Writes: the period's start < end, as a CHECK. */
    /* UPDATE or DELETE ... FOR PORTION OF name FROM bound TO bound: the
     * period, its bounds, their programs and their values when executing. */
    char *portion_name;
    size_t portion_offset;
    db_expr_t *portion_bounds[2];
    struct db_program *portion_programs[2];
    db_value_t portion_values[2];
    char *target_alias;            /* UPDATE t [AS] name, DELETE FROM t [AS] name */
    int drop_behavior;             /* DROP TABLE or VIEW: DROP_RESTRICT, DROP_CASCADE, or 0 */
    /* CREATE TABLE: PERIOD FOR SYSTEM_TIME (start, end) and WITH SYSTEM VERSIONING. */
    char *system_columns[2];
    int system_versioning;
    int index_unique;              /* CREATE UNIQUE INDEX; its columns are unique_defs[0] */
    db_index_options_t index_options; /* CREATE INDEX's USING and WITH (map = ..., order = ...), */
    int index_given;               /* 1: map given, 2: order given (the others the defaults), */
#define DB_INDEX_CONCURRENTLY 4    /* 4: CREATE INDEX CONCURRENTLY. */
    int index_reset;               /* ALTER INDEX ... RESET: 1 map, 2 order. */
    /* CREATE INDEX on one expression, or CREATE UNIQUE INDEX ... WHERE
     * (ST_EXPR_INDEX, exprindex.c): the expression's text and place among
     * the key parts, the condition's text, and "(parts)" as written. */
    char *index_expression;
    size_t index_expression_at;
    char *index_where;
    char *index_parts_text;
    size_t index_expr_begin, index_expr_end, index_parts_count;
    int access_mode;               /* START/SET TRANSACTION: 1 READ ONLY, 2 READ WRITE */
    int isolation;                 /* ... ISOLATION LEVEL: 1 READ [UN]COMMITTED, 2 REPEATABLE READ, 3 SERIALIZABLE */
    int session_modes;             /* SET SESSION CHARACTERISTICS AS TRANSACTION. */
    int zone_minutes;              /* SET TIME ZONE. */
    char *zone_name;               /* SET TIME ZONE 'Europe/Rome': the zone's name (zones.c). */
    char *prepare_name;            /* PREPARE and DEALLOCATE (NULL: ALL). */
    char *prepare_text;
    const char *dynamic_name;      /* EXECUTE name: prepared at prepared_serial dynamic_serial. */
    unsigned long dynamic_serial;
    int dynamic_bound;             /* EXECUTE ... USING bound every parameter: none left. */
    char *cursor_name;             /* Cursor statements, FETCH, and WHERE CURRENT OF. */
    db_grant_stmt_t *grant;        /* GRANT, REVOKE, CREATE ROLE, DROP ROLE. */
    db_requirement_t *requirements;  /* The privileges executing it needs... */
    /* SQL/PSM: names no column binds may be these variables (routine.c);
     * nested statements share them, function and view bodies do not. */
    const struct db_psm_var *routine_scope;
    struct db_call *psm_calls;     /* Calls of SQL/PSM functions, whose caches reset with it. */
    int plain_scan;                /* 0 not yet known, 1 a whole resident table in slot order, 2 another scan. */
    /* For a plain scan, decided with it: 1 when the WHERE (or, joined, the
     * left input's filter) leads with lead, a comparison the scan applies
     * itself to skip rows; 2 when not. */
    int leading_state;
    db_leading_t lead;
    int order_done;                /* The key cursor reads rows in the ORDER BY order: stream them. */
    /* A streaming SELECT may hand each output row to a sink instead of
     * the batch: DB_OK to go on, DB_DONE to stop, or an error. */
    db_status_t (*sink)(void *user, const db_value_t *values);
    void *sink_user;
    size_t vector_count, vector_capacity; /* The result vectors kept across executions. */
    /* CALL: the procedure, its arguments, and the OUT values it returns. */
    char *call_name;
    char *call_text;               /* BEGIN [NOT] ATOMIC ... END run as a statement: its routine text. */
    db_expr_t **call_args;
    char **call_arg_names;         /* A named argument's parameter, NULL for a positional one. */
    db_program_t **call_programs;
    size_t call_count;
    size_t *call_outs;             /* Per OUT column: the parameter it returns. */
    int call_access;               /* The callee's data access, 1 NO SQL .. 4 MODIFIES; 0 unstated. */
    unsigned long auth_checked;    /* ...known held at this auth_serial (0: not yet). */
    int auth_failed;               /* Recording a requirement ran out of memory. */
    int binding_returning;         /* Binding RETURNING, whose columns the user reads. */
    char *cursor_query;
    int cursor_flags;              /* DECLARE: 1 SCROLL, 2 WITH HOLD, 4 FOR UPDATE. */
    int fetch_kind;                /* FETCH and MOVE: FETCH_NEXT ... */
    long fetch_count;              /* ABSOLUTE, RELATIVE, FORWARD and BACKWARD count; -1 ALL. */
    int cursor_fetch;              /* A FETCH: its two hidden parameters bound per execution. */
    size_t current_of;             /* WHERE CURRENT OF: the hidden parameter's number, or 0. */
    int constraints_deferred;      /* SET CONSTRAINTS ... DEFERRED; names in check_defs[].name */
    db_index_t *index_probe;       /* WHERE equalities cover this index's columns, */
    db_index_t *range_index;       /* or bounds cover its first column (range_lower ...), */
    /* or, rare->prefix > 0, equalities cover its first rare->prefix
     * columns and range_lower and range_upper (either may be NULL) bound
     * the next; what few statements plan, rare holds (NULL otherwise). */
    struct db_stmt_rare *rare;
    db_expr_t *range_lower, *range_upper;
    int range_lower_open, range_upper_open;
    int range_index_decides;       /* The WHERE is those bounds and nothing else. */
    db_expr_t *range_in;           /* Or col IN (values): a point range for each, */
    db_expr_t *range_like;         /* or col LIKE 'prefix...': the prefix's range, */
    db_index_t *spatial_index;
    db_expr_t *spatial_window;
    db_program_t *spatial_program;
    db_expr_t *spatial_radius;    /* Planar upper bound, evaluated for each execution. */
    db_program_t *spatial_radius_program;
    struct db_spatial_cache *spatial_cache;  /* Immutable bound shape for this execution. */
    db_index_t *filter_text_index; /* Additional @@ probe beside a scalar range. */
    db_expr_t *filter_text;
    db_expr_t *range_text;         /* or col @@ query: a text index's candidates. */
    db_program_t *text_query_program;
    char *like_bounds;             /* The prefix and its successor, for one run. */
    size_t like_room;
    /* Bounds computed once per run (CAST(? AS DATE), ? + 1, ...); string
     * results copied apart. */
    db_program_t *range_lower_program, *range_upper_program;
    db_program_t *like_pattern_program, *like_escape_program;
    db_program_t **in_programs;    /* One per IN value, NULL for a bound value. */
    char *bound_text[2];
    size_t bound_room[2];
    db_index_t *order_index;       /* ORDER BY its first column leads: 1 ASC, -1 DESC; */
    int index_order_plan, index_nulls_first;
    int index_cursor;              /* this run reads that order (key_cursor is set too). */
    db_index_cursor_t icursor;
    db_unique_t *unique_probe;     /* or this UNIQUE map's. */
    db_expr_t **index_keys;        /* The equal values, in key column order. */
    size_t *index_slots, index_capacity;
    /* A derived query's arm: the values its enclosing statement pushed
     * for one materialization (db_pushdown_t), and whether they chose the
     * last execution's rows. */
    const db_value_t *pushed_values;
    size_t pushed_count, pushed_column;
    int pushed_active;
    /* FOR SYSTEM_TIME's history arm: only rows whose column
     * pushed_after_column is above pushed_after are kept. */
    db_value_t pushed_after;
    size_t pushed_after_column;
    int pushed_has_after;
    int pushed_range;              /* pushed_values holds a range's bounds (db_pushdown_t's range). */
    db_pushdown_t *pushdown;
    /* A bitmap OR (plan.c, db.c): WHERE's disjunction over indexed
     * columns, each term's rows from its index, their union read in slot
     * order with the WHERE checked again. */
    struct db_bitmap_term *bitmap_terms;
    size_t bitmap_count;
    unsigned long table_version;   /* Layout of the bound table at compile time. */
    size_t nulled_keys;            /* Grouping keys this grouping set leaves out. */
    db_value_t *null_keys;         /* All keys left out: one global group of NULL keys. */
    int correlated_scope;          /* Expression subquery: may read outer rows. */
    ds_vec_t outer_refs;           /* db_outer_ref_t, slots of OP_OUTER */
    /* Correlated equality on a left-table column: slots with a non-NULL
     * key, stably sorted by key, built once per enclosing execution. */
    db_expr_t *auto_value;
    size_t auto_column, auto_count;
    /* The collation the slots are sorted under (F690); the column is the
     * equality's left operand when auto_column_left. */
    int auto_collation, auto_column_left;
    /* Further correlated equalities on other columns (not strings under a
     * collation): the slots sort by all the keys, the first one first. */
    size_t auto_extra, auto_columns[3];
    db_expr_t *auto_values[3];
    db_program_t *auto_programs[3];
    size_t *auto_slots;
    db_table_t *left_copy;         /* A paged left table's rows for its automatic index. */
    int auto_unavailable;          /* The copy did not fit: scan pages this execution. */
    /* The index holds exactly the rows passing every other WHERE term, and
     * the query is a plain EXISTS: a key's presence answers it (db.c). */
    int auto_exact;
    /* Computed keys that are constant for one execution, such as
     * `id = ? + 1` or `k = outer.id * 3`, are evaluated when it starts. */
    db_program_t *lookup_program, *auto_program;
    size_t returned_position;
    db_stmt_t *insert_source;     /* Source parameters precede conflict parameters. */
    db_stmt_t *copy_query;         /* ST_COPY_OUT: the rows to write, and how (copy). */
    struct db_copy *copy;
    /* CREATE TABLE and ADD COLUMN: MySQL's ON UPDATE CURRENT_TIMESTAMP
     * columns, each set by a BEFORE UPDATE trigger made after the table;
     * on_update_zoned: the column has a time zone (CURRENT_TIMESTAMP, not
     * LOCALTIMESTAMP). */
    char **on_update;
    unsigned char *on_update_zoned;
    size_t on_update_count;
    /* SET sql_mode, standard_conforming_strings: the text mode + 1;
     * FOREIGN_KEY_CHECKS: 1 on, 2 off; 0 for no change. */
    int set_text_mode, set_foreign_checks;
    /* SET or RESET of engine settings (settings.c): which and the value;
     * reset_settings: RESET ALL. */
    int set_count, set_which[4], reset_settings, set_local;
    long set_value[4];
    /* CREATE TABLE while FOREIGN_KEY_CHECKS = 0: its foreign keys as
     * ALTER TABLE ... ADD statements, kept for later. */
    char **deferred_keys;
    size_t deferred_key_count;
    /* ST_POLICY: 1 CREATE, 2 ALTER, 3 DROP POLICY; 4 ENABLE, 5 DISABLE,
     * 6 FORCE, 7 NO FORCE ROW LEVEL SECURITY. policy_command indexes ALL,
     * SELECT, INSERT, UPDATE, DELETE; policy_roles is a list of quoted
     * names; the expressions are their SQL text. */
    int policy_action, policy_command, policy_restrictive;
    char *policy_name, *policy_roles, *policy_using, *policy_check;
    /* Partitioning (src/partition.c). CREATE TABLE ... PARTITION BY: the
     * strategy and the key columns' text. ST_PARTITION: the action
     * (DB_PARTITION_*), the partitioned table, the bound (as written; its
     * kind 1 range, 2 list, 3 hash; DEFAULT) and its values' SQL texts.
     * MySQL's partitions: their names, where each one's values start,
     * whether each is MAXVALUE's whole range; one name for ALTER TABLE ...
     * {DROP | TRUNCATE} PARTITION. drop_partitions: DROP TABLE of a
     * partitioned table, whose partitions' views go first. */
    char *partition_strategy, *partition_keys, *partition_parent, *partition_bound;
    int partition_action, partition_kind, partition_default, drop_partitions;
    char **partition_values;
    size_t partition_value_count;
    char **mysql_partition_names;
    size_t *mysql_partition_first;
    unsigned char *mysql_partition_default;
    size_t mysql_partition_count;
    char *mysql_partition_name;
    char **mysql_partition_bounds;     /* Each one's VALUES ... as written. */
    /* SQL/MED (src/foreign.c): ST_FOREIGN's action (1 CREATE, 2 DROP) and
     * object (kind WRAPPER, SERVER or MAPPING); CREATE FOREIGN TABLE
     * (foreign_table): the server, COPY's options for the file, its name. */
    int foreign_action, foreign_table;
    const char *foreign_kind;
    char *foreign_name, *foreign_parent, *foreign_options, *foreign_file, *foreign_written;
    const char *foreign_handler;
    /* ST_DROP_LIST: the names, and what they are ("TABLE", "VIEW", ...). */
    char **drop_list;
    size_t drop_list_count;
    const char *drop_verb;
    int explain_only;
    int explain_costs;             /* EXPLAIN (COSTS): db_plan_costs after the plan. */
    double rows_before;            /* Its table's live rows as it started (index advice). */
    /* db_comment_need's answers, asked before the statement ran: whether
     * its storage policy and its key layout follow it (CREATE ... IF NOT
     * EXISTS of a table that is there changes neither). */
    int follow_storage, follow_layout, follow_ledger;
    int language;                  /* Prepared from a client's text: DB_LANGUAGE_* + 1; 0 internal. */
    char *cql_info[4];             /* CQL text's types, marker names and table (db_cql_info). */
    struct mdx_query *mdx;         /* ST_MDX: the query, its cube read (mdx.c). */
    char *cube_text;               /* ST_CUBE: the text after CUBE. */
    /* ST_CUBE: 1 CREATE, 2 OR REPLACE; 4 an MDX session object (8 a set);
     * 16 a graph type. */
    int cube_flags;
    char *plan_base;               /* EXPLAIN (COSTS): the plan without its costs. */
    char *costs_text;              /* EXPLAIN (COSTS): the plan with them, as last estimated. */
    struct db_profile *profile;
    int read_guard;
    int cancelled;
    /* Window functions: phase one buffers tuples, phase two computes
     * window results, QUALIFY and window-dependent output cells. */
    db_window_def_t *window_defs;  /* WINDOW clause, in SQL order. */
    db_expr_t *qualify;
    db_program_t *qualify_predicate;
    int windowed, window_phase;
    ds_vec_t window_inputs;        /* db_window_input_t */
    ds_vec_t windows;              /* db_window_t * */
    ds_vec_t window_sorts;         /* db_window_sort_t * */
    size_t window_slots;           /* Relative inputs and results. */
    size_t window_base, window_width;
    ds_vec_t window_rows;          /* window_width cells per buffered row */
    db_text_block_t *window_text;
    char *window_cursor;            /* Free room in the newest window_text block. */
    size_t window_room;
    db_value_t *stack;
    db_vector_t *vectors;
    db_batch_t batch;
};

db_status_t db_average_add(db_t *db, db_average_t *avg, const db_value_t *value, int distinct);
void db_average_result(const db_average_t *avg, db_value_t *out);
/* DOUBLE PRECISION (numeric.c). */
double db_to_double(const db_value_t *value);
size_t db_format_double(double value, char *out);
db_status_t db_double_value(db_t *db, double value, size_t offset, db_value_t *out);
db_status_t db_parse_double(db_t *db, const char *text, size_t size, size_t offset, db_value_t *out);
db_status_t db_covariance_add(db_t *db, db_average_t *avg, const db_value_t *value);
db_status_t db_variance_add(db_t *db, db_average_t *avg, const db_value_t *value);
db_status_t db_aggregate_result(db_t *db, db_aggregate_kind_t kind, const db_average_t *avg, db_value_t *out);
db_status_t db_math_function(db_t *db, const db_instruction_t *ins, const db_value_t *args,
                             db_value_t *out);
db_status_t db_round_number(db_t *db, db_op_t op, const db_value_t *value,
                            long places, size_t offset, db_value_t *out);
db_time_unit_t db_time_unit(const char *text, size_t length);
int db_unify_types(int *type, int other);
db_status_t db_eval_values_row(db_stmt_t *s, size_t index, db_value_t *out);
db_status_t db_values_types(db_stmt_t *s);
/* SQL text built on the heap, for statements an object runs of its own. */
typedef struct db_sql_text {
    db_t *db;
    char *data;
    size_t size, capacity;
    int failed;
} db_sql_text_t;
void db_sql_add(db_sql_text_t *b, const char *text, size_t n);
/* An EXCLUDE constraint's definition: EXCLUDE USING method (column WITH
 * operator, ...), its names quoted when quoted (ddl.c). */
void db_exclusion_text(db_sql_text_t *b, const db_table_t *t, const db_unique_t *u, int quoted);
/* SHOW CREATE TABLE of partitioned tables and partitions (src/partition.c). */
db_status_t db_partition_clause(db_t *db, const char *key, db_sql_text_t *b);
db_status_t db_foreign_ddl(db_t *db, const char *key, db_sql_text_t *b);
/* SHOW CREATE TABLE's parts (src/ddl.c): the table, its foreign keys
 * inline, its indexes after it. */
#define DB_DDL_TABLE 1
#define DB_DDL_FOREIGN_KEYS 2
#define DB_DDL_INDEXES 4           /* Ordinary stored-column indexes. */
#define DB_DDL_EXPRESSION_INDEXES 8
#define DB_DDL_ALL 15
db_status_t db_table_ddl_parts(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b, int parts);
db_status_t db_table_foreign_keys(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b);
int db_check_has_plain_index(const db_table_t *t, const char *name);
db_status_t db_table_late_checks(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b);
void db_sql_column_type(db_sql_text_t *b, const db_column_t *c);
db_status_t db_sql_literal(db_t *db, db_sql_text_t *b, const db_column_t *c, const db_value_t *v);
db_status_t db_partition_show(db_t *db, const char *key, db_sql_text_t *b, int *found);
/* The table's definition as SQL that makes it again (src/ddl.c). */
db_status_t db_table_ddl(db_t *db, const char *key, const db_table_t *t, db_sql_text_t *b);
void db_sql_put(db_sql_text_t *b, const char *text);
void db_sql_quoted(db_sql_text_t *b, const char *text, char quote);
void db_sql_text_literal(db_sql_text_t *b, const char *text, size_t size);
void db_sql_qualified(db_sql_text_t *b, const char *key);
db_status_t db_sql_run(db_t *db, const char *sql, int internal,
                       db_status_t (*row)(db_t *, const db_batch_t *, size_t, void *), void *user);
db_status_t db_sql_run_text(db_t *db, db_sql_text_t *b, int internal,
                            db_status_t (*row)(db_t *, const db_batch_t *, size_t, void *), void *user);
ds_status_t db_keymap_init(db_keymap_t *m, struct db *db);
void db_keymap_destroy(db_keymap_t *m);
void db_keymap_clear(db_keymap_t *m);
size_t *db_keymap_get(const db_keymap_t *m, const db_key_t *key);
int db_keymap_contains(const db_keymap_t *m, const db_key_t *key);
size_t *db_keymap_emplace(db_keymap_t *m, const db_key_t *key, bool *inserted);
ds_status_t db_keymap_insert(db_keymap_t *m, const db_key_t *key, size_t position);
ds_status_t db_keymap_restore(db_keymap_t *m, const db_key_t *key, size_t position);
ds_status_t db_keymap_remove(db_keymap_t *m, const db_key_t *key, size_t *out);
size_t db_keymap_size(const db_keymap_t *m);
ds_rh_map_t *db_keymap_map(db_keymap_t *m, size_t extra, size_t *needed);
db_status_t db_digest_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                               db_value_t *out);
int db_encode_date(long y, long m, long d, long *ordinal);
void db_decode_date(long ordinal, long *year, long *month, long *day);
db_status_t db_format_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
void db_uuid_format(db_t *db, char *out);
db_status_t db_uuid_value(db_stmt_t *s, db_value_t *out);
/* A default computed per row (clock_default): the clock's for a datetime
 * column, a new UUID for a character column (DEFAULT GEN_RANDOM_UUID()),
 * or with clock_default 2 the next value of a sequence. */
#define db_uuid_default(col) ((col)->clock_default == 1 && (col)->type == DB_TEXT)
/* clock_default 3: a version 1 UUID per row (uuid_generate_v1mc). */
#define db_uuid_time_default(col) ((col)->clock_default == 3)
#define db_sequence_default(col) ((col)->clock_default == 2)
/* clock_default 4: any other expression, PostgreSQL's DEFAULT now() +
 * interval '1 day' or timezone('utc', now()), its text in sequence; the
 * statements that write the table compile it (db_default_program). */
#define db_expression_default(col) ((col)->clock_default == 4)
/* The column owns text in sequence: a sequence's name or an expression. */
#define db_text_default(col) ((col)->clock_default == 2 || (col)->clock_default == 4)
/* An expression default's value for a row of the statement's table, from
 * the program the statement compiled, else from the text run alone. */
db_status_t db_expression_value(db_stmt_t *s, const db_column_t *col, db_value_t *out);
/* A value v of the write for col: a marked DEFAULT becomes the default's value. */
db_status_t db_default_marked(db_stmt_t *s, const db_column_t *col, db_value_t *v);
/* The value of an expression default's text, cast to the column's type
 * (owned by out), and whether the text compiles to a type the column
 * takes (DB_NULL a type the statement does not know yet). */
db_status_t db_default_text_value(db_t *db, const char *owner, const db_column_t *col, db_value_t *out);
db_status_t db_default_check(db_t *db, const db_column_t *col);
/* A hidden column: the stored value of an index's expression (index.c's
 * expression indexes), named ".ix<n>". Statements cannot name it, and
 * SELECT *, INSERT without a column list, information_schema, SHOW
 * CREATE TABLE and dumps leave it out. */
#define db_hidden_column(col) ((col)->name[0] == '.')
/* The system columns of a table that keeps write times (write_times.c):
 * hidden, but any statement may name them. */
#define db_system_column_name(name) (!strcmp((name), ".cql") || !strcmp((name), ".ttl"))

/* Incremental materialized views (incremental.c): kept by every
 * statement that changes the tables they read. */
int db_ivm_present(db_t *db);
int db_is_incremental(db_t *db, const char *key);
db_status_t db_ivm_create(db_stmt_t *s);
db_status_t db_ivm_refresh(db_t *db, const char *key, int no_data);
db_status_t db_ivm_forget(db_t *db, const char *key, int schema);
db_status_t db_ivm_maintain(db_t *db, size_t mark);
int db_ivm_reads(db_t *db, db_table_t *t);
db_status_t db_ivm_guard(db_stmt_t *s);
db_table_t *db_ivm_shadow(db_t *db, db_table_t *t, const char *name);
int db_ivm_current(db_t *db, const char *key);
void db_ivm_free(db_t *db);
/* A statement's changes for the incremental views: kept now, or with
 * incremental_maintenance = commit noted for the transaction's end; the
 * changes noted so far kept (at COMMIT, at an autocommit statement's end,
 * and when the setting turns back to statement). */
db_status_t db_ivm_keep(db_t *db, size_t mark);
db_status_t db_ivm_flush(db_t *db);
/* The hidden ".matviews" row of a new materialized view (matview.c). */
db_status_t db_matview_record(db_t *db, const char *key, const char *query);
/* A materialized view's WITH (primary_key = ..., partition_key = ...,
 * clustering_order = ...) on its new table. */
db_status_t db_matview_key(db_stmt_t *s);
void db_matview_key_clause(db_stmt_t *s, db_sql_text_t *b);
/* CQL's materialized views (matview.c): incremental views made WITH
 * (cql_view = 'where clause'), with their base table's catalog key and
 * the WHERE clause as CQL wrote it. */
db_status_t db_cql_view_record(db_t *db, const char *key, const char *base, const char *where_clause);
size_t db_cql_view_count(db_t *db);
int db_cql_view_at(db_t *db, size_t i, db_text_t *name, db_text_t *base, db_text_t *where_clause);
int db_cql_view_of(db_t *db, const char *key, db_text_t *base, db_text_t *where_clause);
int db_cql_view_reads(db_t *db, const char *key);
/* PostgreSQL's array literal text, '{a,"b c",NULL}', as a value of the
 * collection column col's type, packed in arena's text memory. */
/* A collection as PostgreSQL's array text {...}, db_alloc'd (collection.c). */
db_status_t db_collection_text(db_t *db, int type, const db_text_t *view, char **out, size_t *size);
db_status_t db_collection_literal(db_stmt_t *arena, const db_column_t *col, const char *text, size_t size,
                                  db_value_t *out);
/* The columns of tables whose default takes the sequence's next value:
 * the first one's table and column, or 0. */
int db_sequence_used(db_t *db, const char *sequence, const char **table, const char **column);
db_status_t db_computed_default(db_stmt_t *s, const db_column_t *col, db_value_t *out);
db_status_t db_matview(db_stmt_t *s);
enum {
    DB_COMMENT_TABLE = 1, DB_COMMENT_VIEW, DB_COMMENT_MATVIEW, DB_COMMENT_COLUMN, DB_COMMENT_SCHEMA,
    DB_COMMENT_SEQUENCE, DB_COMMENT_ROUTINE, DB_COMMENT_TRIGGER, DB_COMMENT_DOMAIN, DB_COMMENT_INDEX
};
typedef db_status_t (*db_comment_row_t)(db_t *db, const char *kind, const char *object, const char *column,
                                        const char *text, void *user);
db_status_t db_comment(db_stmt_t *s);
/* ALTER SEQUENCE ... OWNED BY (owned.c). */
typedef db_status_t (*db_owned_row_t)(db_t *db, const char *sequence, const char *table, const char *column,
                                      void *user);
db_status_t db_owned(db_stmt_t *s);
int db_owned_need(db_stmt_t *s);
db_status_t db_owned_follow(db_stmt_t *s);
db_status_t db_owned_each(db_t *db, db_owned_row_t row, void *user);
/* The table whose identity column PostgreSQL's sequence name key names
 * (its SEQUENCE NAME, or table_column_seq), or NULL. */
db_table_t *db_identity_sequence(db_t *db, const char *key);
void db_identity_sequence_name(db_t *db, const db_table_t *t, char *out, size_t room);
/* Indexes on an expression and UNIQUE ... WHERE (exprindex.c). */
db_status_t db_expression_index(db_stmt_t *s);
db_status_t db_alter_index(db_stmt_t *s);
int db_index_expression_need(db_stmt_t *s);
db_status_t db_index_expression_follow(db_stmt_t *s);
/* The parts and condition an expression index was made with, owned, or
 * NULL for another index. */
db_status_t db_index_expression_text(db_t *db, const char *name, char **out);
int db_index_hidden_part(const db_table_t *t, size_t column, db_text_t *expr, db_text_t *predicate);
/* Collations by name (src/collate.c): -1 for an unknown name. */
const char *db_collation_name(int collation);
int db_collation_builtin(const char *name);
int db_collation_find(db_t *db, const char *name);
int db_collation_locale(const char *locale, int deterministic);
db_status_t db_collation_statement(db_stmt_t *s);
size_t db_collation_count(db_t *db);
int db_collation_entry(db_t *db, size_t i, const char **name, size_t *size, int *collation);
int db_comment_need(db_stmt_t *s);
void db_like_comments(db_stmt_t *s, const char *source);
db_status_t db_comment_follow(db_stmt_t *s);
db_status_t db_comment_forget_schema(db_t *db, const char *schema_key);
db_status_t db_comment_each(db_t *db, db_comment_row_t row, void *user);
db_status_t db_check_owner(db_t *db, const char *key);
db_status_t db_matview_guard(db_stmt_t *s);
int db_is_matview(db_t *db, const char *key);
db_status_t db_matview_forget_schema(db_t *db, const char *schema_key);
int db_is_temporal(int type);
#define db_is_temporal(type) ((type) == DB_DATE || (type) == DB_TIME || (type) == DB_TIMESTAMP || \
                             (type) == DB_TIME_TZ || (type) == DB_TIMESTAMP_TZ)
db_value_t db_zone_local(const db_value_t *v);
db_value_t db_clock_value(db_t *db, db_type_t type, db_temporal_t utc);
int db_temporal_zoned(const char *str, size_t size, int dated);
int db_zone_text(const char *text, size_t size, int *zone);
db_status_t db_zone_from_local(db_t *db, const db_value_t *local, int zone, size_t offset, db_value_t *out);
db_status_t db_widen_zoned(db_t *db, db_value_t *v, int type, size_t offset);
db_status_t db_zone_as(db_t *db, const db_value_t *v, int type, size_t offset, db_value_t *out);
db_value_t db_zone_reading(db_t *db, const db_value_t *v);
size_t db_format_reading(db_t *db, const db_value_t *v, char *out);
size_t db_quote_ident(const char *s, size_t n, char *out);
void db_interval_fields(const db_value_t *v, long *field);
size_t db_quote_literal(const char *s, size_t n, char *out);
db_status_t db_zone_shift(db_t *db, const db_value_t *v, int zone, size_t offset, db_value_t *out);
int db_can_assign_type(int source, int target);
int db_can_store_type(int source, int target);
int db_comparable_types(int a, int b);
db_status_t db_parse_temporal(db_t *db, const char *str, size_t size,
                              db_type_t type, size_t offset, db_value_t *out);
size_t db_format_temporal(const db_value_t *v, char *out);
db_status_t db_temporal_precision(db_t *db, db_value_t *v, unsigned int precision, size_t offset);
db_value_t db_temporal_part(db_type_t type, db_temporal_t value);
db_status_t db_read_clock(db_t *db, db_temporal_t *value);
db_status_t db_publish_rows(db_t *db, db_table_t *t, ds_vec_t *rows);
db_status_t db_drop_foreign_key(db_t *db, db_table_t *t, size_t index, db_change_t *change);
/* System versioning (versioning.c). A versioned table's name leaves room
 * for its history table's: name$history. */
#define DB_MAX_VERSIONED_NAME 55
int db_history_name(const char *name);
int db_history_table_name(char *out, const char *name);
int db_versioned(const db_table_t *t, size_t *start, size_t *end);
db_table_t *db_history_table(db_t *db, const db_table_t *t);
db_status_t db_version_time(db_t *db);
void db_version_end(unsigned int precision, db_value_t *out);
db_expr_t *db_row_version_node(db_stmt_t *s, int end, unsigned int precision, size_t offset);
db_status_t db_version_history(db_t *db, size_t mark);
int db_temporal_arithmetic_type(db_op_t op, int a, int b);
db_status_t db_temporal_arithmetic(db_t *db, db_op_t op, const db_value_t *a,
                                   const db_value_t *b, size_t offset, db_value_t *out);
db_status_t db_temporal_function(db_t *db, const db_instruction_t *ins,
                                 const db_value_t *args, db_value_t *out);
int db_is_numeric(int type);
int db_is_wide(int type);
#define db_is_wide(type) ((type) == DB_BIGINT || (type) == DB_DECIMAL)
#define db_is_numeric(type) ((type) == DB_INTEGER || db_is_wide(type) || (type) == DB_DOUBLE)
void db_widen(db_value_t *value, int type);
db_status_t db_parse_number(db_t *db, const char *str, size_t size, int negative,
                            db_type_t type, size_t offset, db_value_t *out);
/* ... with an exponent or not: an integer type's text takes none. */
db_status_t db_parse_exact(db_t *db, const char *str, size_t size, int negative, db_type_t type, int exponents,
                           size_t offset, db_value_t *out);
void db_bitwise(db_op_t op, const db_value_t *left, const db_value_t *right, db_value_t *out);
size_t db_format_number(const db_value_t *value, char *out);
db_status_t db_numeric_assign(db_t *db, const db_column_t *column,
                              const db_value_t *source, db_value_t *out);
int db_numeric_compare(const db_value_t *a, const db_value_t *b);
unsigned long db_numeric_hash(const db_value_t *value);
db_status_t db_numeric_op(db_t *db, db_op_t op, const db_value_t *a,
                          const db_value_t *b, size_t offset, db_value_t *out);
db_status_t db_numeric_power(db_t *db, const db_value_t *x, const db_value_t *y, size_t offset,
                             db_value_t *out);
db_status_t db_numeric_math(db_t *db, db_op_t op, const db_value_t *args, int count, size_t offset,
                            db_value_t *out);
db_status_t db_round_even(db_t *db, double value, size_t offset, db_value_t *out);
db_status_t db_round_places(db_t *db, db_op_t op, const db_value_t *value, long places, size_t offset,
                            db_value_t *out);
int db_primary_key(const db_value_t *v, db_key_t *out);
int db_bigint_copy(const db_value_t *v, db_value_t *out);
size_t db_bigint_text_long(const db_value_t *v, char *out, long *n);
void db_note_key(db_t *db, db_table_t *t, const db_key_t *key);
int db_key_compare(const db_key_t *a, const db_key_t *b);
/* keyorder.c: the ordered key view. */
void db_key_order_note(db_t *db, db_table_t *t, const db_key_t *key);
void db_key_order_drop(db_t *db, db_table_t *t);
void db_clear_table(db_t *db, db_table_t *t);
int db_persistent_change(const db_change_t *change);
db_status_t db_key_order_ready(db_t *db, db_table_t *t);
size_t db_key_order_find(const db_table_t *t, const db_value_t *bound, int open, int upper);
db_status_t db_key_order_check(db_t *db, db_table_t *t);
db_status_t db_next_key(db_t *db, db_table_t *t, db_key_t *next, db_value_t *out);
void db_decode_bigint(const db_key_t *key, db_value_t *out);
/* An exact number compared with a DOUBLE is read as a DOUBLE: raw keys of
 * the exact side would tell apart values the comparison finds equal. */
#define db_mixed_exact_approx(a, b) ((((a) == DB_DOUBLE) != ((b) == DB_DOUBLE)) && db_is_numeric(a) && \
                                     db_is_numeric(b))
void db_join_key_approx(db_join_t *join, size_t left, size_t right);
void db_long_key(long k, db_key_t *out);
size_t db_double_keys(double x, long *first);
int db_probe_key(const db_value_t *v, db_key_t *out);
void db_key_config(db_t *db, ds_rh_map_config_t *config);
void db_plan_select_window(db_stmt_t *s);
int db_compare_order(const void *a, const void *b, void *user);
db_status_t db_sort_append(db_stmt_t *s, const db_value_t *values);
db_status_t db_sort_finish(db_stmt_t *s);
db_status_t db_sort_read(db_stmt_t *s);
void db_sort_release_batch(db_stmt_t *s);
void db_sort_close(db_stmt_t *s);
db_status_t db_sort_next_record(db_stmt_t *s, const db_value_t **row);
db_status_t db_distinct_add(db_stmt_t *s, db_aggregate_t *agg, const db_value_t *value);
db_status_t db_distinct_finish(db_stmt_t *s, db_value_t *state);
void db_distinct_close(db_stmt_t *s, db_aggregate_t *agg);
db_status_t db_lateral_source(db_stmt_t *s, db_join_t *join);
db_status_t db_keyed_source(db_stmt_t *s, db_join_t *join);
void db_drop_join_hash(db_t *db, db_join_t *join);
db_status_t db_similar_substring(db_t *db, const db_text_t *text, const db_text_t *pattern, int escape,
                                 size_t offset, db_value_t *out);
db_status_t db_similar(db_t *db, const db_text_t *text, const db_text_t *pattern, int escape,
                       size_t offset, int *match);
db_status_t db_code_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
db_status_t db_generate(db_stmt_t *s, db_value_t *row);
/* Secondary indexes (src/index.c) */
/* options NULL: the connection's index_map and index_order. */
db_status_t db_index_new(db_t *db, db_table_t *t, const char *name, const size_t *columns, size_t count,
                         const db_index_options_t *options, db_index_t **out);
void db_index_default_options(const db_t *db, int method, db_index_options_t *out);
int db_index_options_tuned(const db_index_options_t *o);
void db_index_with_text(const db_index_options_t *o, char *out, size_t room);
int db_index_options_valid(const db_index_options_t *o);
const char *db_index_method_name(int method);
int db_index_order_state(const db_index_t *ix, size_t *pairs, size_t *pending, size_t *height, int *kind);
void db_index_free(db_t *db, db_index_t *ix);
void db_indexes_destroy(db_t *db, db_table_t *t);
db_status_t db_index_reserve(db_t *db, db_table_t *t, size_t slots, size_t keys);
void db_index_link(db_table_t *t, const db_value_t *row, size_t pos);
db_status_t db_index_insert(db_t *db, db_table_t *t, const db_value_t *row, size_t pos);
void db_index_unlink(db_table_t *t, const db_value_t *row, size_t pos);
void db_index_unlink_changed(db_table_t *t, const db_value_t *row, const db_value_t *other, size_t pos);
void db_index_link_changed(db_table_t *t, const db_value_t *row, const db_value_t *other, size_t pos);
void db_index_repoint(db_table_t *t, const db_value_t *row, size_t from, size_t to);
db_status_t db_index_swap_empty(db_t *db, db_table_t *t, db_index_chains_t **old);
void db_index_restore(db_t *db, db_table_t *t, db_index_chains_t *old, size_t count, int keep_current);
int db_index_uses(const db_table_t *t, size_t column);
/* PostgreSQL's default text search parser (tsparser.c): the tokens of a
 * text and their types (1 asciiword ... 23 entity, PostgreSQL's numbers),
 * 0 at the end, -1 when alloc failed. Memory comes from alloc. */
typedef void *(*db_ts_alloc_fn)(void *user, size_t size);
typedef struct db_ts_parser db_ts_parser_t;
db_ts_parser_t *db_ts_parser_new(const char *text, size_t size, db_ts_alloc_fn alloc, void *user);
int db_ts_parser_next(db_ts_parser_t *p, const char **token, size_t *size);
/* iswspace and iswalnum as PostgreSQL reads them in a UTF-8 locale. */
int db_ts_space(unsigned long c);
int db_ts_alnum(unsigned long c);

size_t db_like_prefix(const char *pattern, size_t size, int esc, char *out);
/* Text indexes (fts.c): an inverted index over the tsvectors an index's
 * first column holds. Writes note their slots; db_text_candidates puts
 * into s->index_slots the rows a tsquery may match (unsorted; *exact when
 * they are its matches), 0 when the index cannot narrow them. An
 * available selective range (DB_NONE otherwise) may be cheaper. */
void db_text_note(db_index_t *ix, size_t slot);
void db_text_drop(db_index_t *ix);
int db_text_index_built(const db_index_t *ix);
/* jsonb_index.c: a JSONB column's documents inverted for @>, ?, ?| and ?&. */
void db_json_drop(db_index_t *ix);
void db_json_note(db_index_t *ix, size_t slot);
int db_json_index_built(const db_index_t *ix);
int db_json_candidates(db_stmt_t *s, db_index_t *ix, int op, const db_value_t *query, size_t *count, int *exact);
db_status_t db_json_check(db_t *db, db_table_t *t, db_index_t *ix);
int db_text_candidates(db_stmt_t *s, db_index_t *ix, const db_value_t *query, size_t *count, int *exact,
                       size_t limit, size_t range);
/* At most how many rows a tsquery of terms ANDed matches: its rarest
 * term's documents, read from the index without its posting. DB_NONE
 * for another query, or an index not ready. */
size_t db_text_frequency(db_stmt_t *s, db_index_t *ix, const db_value_t *query);
db_status_t db_text_check(db_t *db, db_table_t *t, db_index_t *ix);
/* Paged text postings (snapshot.c). A stored tsvector's lexemes, each
 * once: fn for each; 1, 0 when the text is no tsvector, -1 when memory
 * refused. A cover of a tsquery value (as @@ reads it): lexemes one of
 * which every row it matches holds, of the fewest rows count tells,
 * emit for each; 1, 2 for a query of no lexemes (it matches no row), 0
 * for none (a NOT, a prefix) or a query that cannot be read. */
typedef void (*db_lexeme_fn)(void *user, const char *lexeme, size_t size);
typedef unsigned long (*db_lexeme_count_fn)(void *user, const char *lexeme, size_t size);
int db_tsvector_lexemes(db_t *db, const char *text, size_t size, db_lexeme_fn fn, void *user);
int db_tsquery_cover(db_stmt_t *s, const db_value_t *query, db_lexeme_count_fn count, db_lexeme_fn emit,
                     void *user, unsigned long *rows);
int db_tsquery_lexeme(db_stmt_t *s, const db_value_t *query, db_lexeme_fn emit, void *user);
size_t db_index_order_edge(const db_table_t *t, const db_index_t *ix, size_t first, size_t end, int last);
db_status_t db_index_extreme(db_stmt_t *s, db_index_t *ix, int last, db_value_t *out);
/* An index's ordered view (index.c): current for a reader; the positions
 * a lower or upper bound cuts (on the first column; _prefix: on the first
 * count columns, the last bound by open and upper, the others equal);
 * how many columns its pairs hold; the slots of the rows between two
 * positions, in value order, appended after the *count in *slots (grown
 * as needed). */
db_status_t db_index_order_ready(db_t *db, db_table_t *t, db_index_t *ix);
size_t db_index_order_find(const db_index_t *ix, const db_value_t *bound, int open, int upper);
size_t db_index_order_find_prefix(const db_index_t *ix, const db_value_t *bounds, size_t count, int open, int upper);
size_t db_index_order_keys(const db_index_t *ix);
size_t db_index_order_size(const db_index_t *ix);
int db_index_order_current(const db_table_t *t, const db_index_t *ix);
/* An HNSW index's graph (hnsw.c): made or brought up to date with the
 * table's rows; the slots of up to ef live rows nearest a query vector,
 * nearest first (*usable 0 when the graph cannot answer it: another
 * dimension, a zero vector under cosine); rows noted as they change or
 * move; let go. */
db_status_t db_hnsw_ready(db_t *db, db_table_t *t, db_index_t *ix);
db_status_t db_hnsw_search(db_t *db, db_index_t *ix, const double *query, size_t dimensions, size_t ef,
                           size_t **slots, size_t *capacity, size_t *count, int *usable);
size_t db_hnsw_live(const db_index_t *ix);
/* The values of the vectors the graph holds (0 before its first). */
size_t db_hnsw_dimensions(const db_index_t *ix);
void db_hnsw_excluded(const db_index_t *ix, size_t *nulls, size_t *odd);
void db_hnsw_note(db_index_t *ix, size_t slot);
void db_hnsw_repoint(db_index_t *ix, size_t from, size_t to);
void db_hnsw_drop(db_index_t *ix);
int db_hnsw_state(const db_index_t *ix, size_t *nodes, size_t *live, size_t *dead, size_t *pending,
                  int *levels);
/* The graph in a snapshot (snapshot.c): whether ix has one to keep; its
 * image for a snapshot writing the table's first `slots` slots, its size
 * (two words) first; an image read back, *out NULL when it cannot be
 * used (its bytes are read all the same); an image put on the index once
 * the table's rows are in, or let go. */
typedef void (*db_hnsw_emit_fn)(void *context, const unsigned char *bytes, size_t size);
typedef int (*db_hnsw_take_fn)(void *context, unsigned char *bytes, size_t size);
int db_hnsw_keepable(const db_index_t *ix);
/* How a graph's nodes keep their vectors: "none" (floats) or "int8";
 * NULL without a graph. */
const char *db_hnsw_quantization(const db_index_t *ix);
db_status_t db_hnsw_save(db_t *db, const db_table_t *t, const db_index_t *ix, size_t slots, db_hnsw_emit_fn emit,
                         void *context);
db_status_t db_hnsw_load(db_t *db, db_hnsw_take_fn take, void *context, size_t size,
                         struct db_index_vector **out);
void db_hnsw_attach(db_t *db, db_table_t *t, db_index_t *ix, struct db_index_vector *image);
void db_hnsw_discard(struct db_index_vector *image);
/* Loops over numbers (simd.c), in four lanes whatever the build: vector
 * distances over doubles `stride` bytes apart (8 in an array of them, 9
 * in a packed collection), the same over floats side by side, and the
 * sum of a column's values whose mask and valid bytes are set (which must
 * not overflow on the way). The _portable ones are the reference a make
 * SIMD=1 build is checked against; db_simd_build says which this is. */
int db_simd_build(void);
double db_simd_l2sq(const unsigned char *a, const unsigned char *b, size_t stride, size_t n);
double db_simd_dot(const unsigned char *a, const unsigned char *b, size_t stride, size_t n);
double db_simd_l1(const unsigned char *a, const unsigned char *b, size_t stride, size_t n);
void db_simd_cosine(const unsigned char *a, const unsigned char *b, size_t stride, size_t n, double *dot,
                    double *na, double *nb);
float db_simd_l2sq_float(const float *a, const float *b, size_t n);
float db_simd_dot_float(const float *a, const float *b, size_t n);
float db_simd_l1_float(const float *a, const float *b, size_t n);
long db_simd_sum(const long *values, const unsigned char *valid, const unsigned char *mask, size_t n, int *any);
double db_simd_l2sq_portable(const unsigned char *a, const unsigned char *b, size_t stride, size_t n);
double db_simd_dot_portable(const unsigned char *a, const unsigned char *b, size_t stride, size_t n);
double db_simd_l1_portable(const unsigned char *a, const unsigned char *b, size_t stride, size_t n);
void db_simd_cosine_portable(const unsigned char *a, const unsigned char *b, size_t stride, size_t n,
                             double *dot, double *na, double *nb);
float db_simd_l2sq_float_portable(const float *a, const float *b, size_t n);
float db_simd_dot_float_portable(const float *a, const float *b, size_t n);
float db_simd_l1_float_portable(const float *a, const float *b, size_t n);
long db_simd_sum_portable(const long *values, const unsigned char *valid, const unsigned char *mask, size_t n,
                          int *any);
/* A vector value's numbers (vector.c), copied into *values (made, or
 * NULL when it is NULL or has a NULL element) and their count. */
db_status_t db_vector_numbers(db_t *db, const db_value_t *v, double **values, size_t *count);
const char *db_vector_metric_name(int metric);
int db_vector_metric_find(const char *name);
db_status_t db_index_order_slots(db_t *db, const db_table_t *t, const db_index_t *ix, size_t first, size_t end,
                                 size_t **slots, size_t *capacity, size_t *count);
size_t db_index_order_values(const db_index_t *ix);
void db_index_drop_orders(db_table_t *t);
void db_index_cursor_open(const db_index_t *ix, db_index_cursor_t *c, size_t first, size_t end,
                          int descending, int nulls_first);
/* A cursor in the order of the index's column depth - 1 inside a window
 * whose pairs agree on the columns before it: values is where that
 * column's NULLs end in it. */
void db_index_cursor_open_at(const db_index_t *ix, db_index_cursor_t *c, size_t first, size_t values, size_t end,
                             int descending, int nulls_first, int depth);
/* 1 with the next row's slot, 0 at the end, -1 when the view changed
 * under the cursor (a write during the read). */
int db_index_cursor_next(const db_table_t *t, const db_index_t *ix, db_index_cursor_t *c, size_t *slot);
const db_value_t *db_index_cursor_peek(const db_index_t *ix, const db_index_cursor_t *c);
const db_value_t *db_index_cursor_peek_key(const db_index_t *ix, const db_index_cursor_t *c, size_t key);
void db_index_shift(db_table_t *t, size_t column, int delta);
db_index_t *db_index_named(db_t *db, const char *name, db_table_t **table, db_unique_t **unique);
size_t db_index_find(db_t *db, const db_index_t *ix, const db_table_t *t, const db_value_t *key, size_t *slots,
                     size_t capacity);
db_status_t db_index_each(db_t *db, const db_index_t *ix, const db_table_t *t, const db_value_t *key,
                          db_status_t (*visit)(void *user, const db_value_t *row), void *user);
int db_index_key_usable(const db_table_t *t, const size_t *columns, size_t count, const db_value_t *key);
/* Whether a value bounds an ordered view of a column of t (db.c). */
int db_index_bound_usable(const db_table_t *t, size_t column, const db_value_t *v);
/* A composite key's companion index (index.c): made by
 * db_unique_companion, kept by the writes that keep the table's indexes,
 * dropped with TRUNCATE, the key's removal or its rename. */
db_status_t db_unique_companion(db_t *db, db_table_t *t, db_unique_t *u);
/* Parse-tree helpers of plan.c for WHERE's restrictions (analyze.c): a
 * plain comparison of a column, a copy of one, a AND b (either: a OR b)
 * with its node counted, and the conjuncts of e (0 past room). */
int db_plain_restriction(const db_expr_t *e);
struct db_stmt_rare *db_stmt_rare(db_stmt_t *s);    /* The statement's rare fields, made when first wanted. */
db_expr_t *db_restriction_copy(db_stmt_t *s, const db_expr_t *e);
db_expr_t *db_expr_both(db_stmt_t *s, db_expr_t *a, db_expr_t *b, int either);
size_t db_expr_conjuncts(db_expr_t *e, db_expr_t **out, size_t room);
void db_unique_drop_companion(db_t *db, db_unique_t *u);
void db_unique_drop_companions(db_t *db, db_table_t *t);
int db_index_companions(const db_table_t *t);
unsigned long db_tuple_hash(const db_value_t *cells, size_t width);
db_status_t db_index_check(db_t *db, db_table_t *t);
db_status_t db_unique_verify(db_t *db, db_table_t *t);
/* ALTER TABLE ... ADD/DROP CONSTRAINT (src/constraint.c) */
/* DB_CONSTRAINT_KEY: a PRIMARY KEY added or dropped as the table's own
 * INTEGER key (the journal's only: the log writes it as a primary UNIQUE). */
enum { DB_CONSTRAINT_CHECK, DB_CONSTRAINT_UNIQUE, DB_CONSTRAINT_FOREIGN, DB_CONSTRAINT_INDEX,
       DB_CONSTRAINT_IDENTITY, DB_CONSTRAINT_KEY };
/* The log's ADD CONSTRAINT record of an index with its own structures. */
#define DB_CONSTRAINT_TUNED 16
db_status_t db_add_constraint(db_stmt_t *s, db_change_t *change);
/* ADD COLUMN ... GENERATED ALWAYS AS (text), after db_alter_columns. */
db_status_t db_add_generated(db_t *db, db_change_t *change, const char *text);
db_status_t db_generate_column(db_stmt_t *s, db_value_t *row, size_t column);
db_status_t db_create_index(db_stmt_t *s, db_change_t *change);
db_status_t db_drop_index(db_stmt_t *s, db_change_t *change);
db_status_t db_drop_constraint(db_stmt_t *s, db_change_t *change);
int db_has_constraint(const db_table_t *t, const char *name);
void db_undo_constraint(db_t *db, db_change_t *change);
void db_finish_constraint(db_t *db, db_change_t *change, int commit);
db_status_t db_replay_constraint(db_t *db, db_table_t *t, int kind, const char *name, const char *text,
                                 const char *parent, const size_t *columns, const size_t *parent_columns,
                                 size_t count, int flags, const db_index_options_t *options,
                                 const unsigned char *exclude);
db_status_t db_replay_drop_constraint(db_t *db, db_table_t *t, int kind, const char *name);
db_status_t db_unique_fill(db_t *db, db_table_t *t, db_unique_t *u);
void db_unique_free(db_t *db, db_unique_t *u);
void db_foreign_key_free(db_t *db, db_foreign_key_t *fk);
int db_unique_referenced(db_t *db, const db_table_t *t, const db_unique_t *u);
int db_primary_referenced(db_t *db, const db_table_t *t);
/* PostgreSQL's integrity errors (sqlstate.c): the message, then beside it
 * the fields its protocol carries (db_last_error_field): the constraint,
 * the table and its schema, the column, the detail. A NULL leaves one
 * out. */
db_status_t db_violation(db_t *db, const char *sqlstate, const char *message, const char *constraint,
                         const db_table_t *t, const char *column, const char *detail);
/* Key (a, b)=(1, x), of the row's cells (or the key's own, row NULL),
 * into out of room bytes, cut to fit. */
void db_key_detail(db_t *db, const db_table_t *t, const size_t *columns, size_t count, const db_value_t *row,
                   const db_value_t *key, char *out, size_t room);
/* Failing row contains (1, null, x). */
void db_row_detail(db_t *db, const db_table_t *t, const db_value_t *row, char *out, size_t room);
void db_error_retext(db_t *db, const char *text);
/* 23505 on a key: duplicate key value violates unique constraint "name",
 * Key (...)=(...) already exists. */
db_status_t db_key_violation(db_t *db, const db_table_t *t, const char *name, const size_t *columns,
                             size_t count, const db_value_t *row, const db_value_t *key);
/* 23505 on the table's INTEGER primary key, of its value. */
db_status_t db_primary_violation(db_t *db, const db_table_t *t, const db_value_t *value);
/* A table's error (23...) of a statement on t: its table and schema where
 * the error has none, and a NOT NULL's relation. */
void db_violation_relation(db_t *db, const db_table_t *t);
/* ALTER's 23502 for rows that leave a column NULL: column "c" of
 * relation "t" (ALTER DOMAIN's: of table "t") contains null values. */
db_status_t db_null_rows(db_t *db, const db_table_t *t, const char *column, int domain);
/* ALTER's 23514 for rows a new CHECK fails (the error's constraint):
 * check constraint "c" of relation "t" is violated by some row. */
db_status_t db_check_rows(db_t *db, const db_table_t *t);
/* NOT NULL over a whole proposed row, after its BEFORE triggers, as
 * PostgreSQL checks it: the column, and the row in the detail. */
db_status_t db_not_null_row(db_stmt_t *s, const db_table_t *t, const db_value_t *row);
int db_key_dependent(db_t *db, const db_table_t *t, const db_unique_t *u, db_table_t **child, size_t *index);
/* Foreign keys (src/reference.c) */
int db_references_involved(db_t *db, const db_table_t *t);
db_status_t db_enforce_references(db_t *db, size_t mark);
int db_foreign_key_deferred(const db_t *db, const db_foreign_key_t *fk);
int db_constraint_mode(const db_t *db, const void *constraint, int *deferred);
void db_constraint_modes_end(db_t *db);
db_status_t db_check_deferred(db_t *db, const db_foreign_key_t *only);
db_status_t db_references_hold(db_t *db);
int db_temporal_child(const db_table_t *t);
db_status_t db_set_constraints(db_stmt_t *s);
int db_referenced_by_other(db_t *db, const db_table_t *t);
int db_column_referenced(db_t *db, const db_table_t *t, size_t column);
void db_foreign_key_shift(db_t *db, const db_table_t *t, size_t column, int delta);
void db_foreign_keys_destroy(db_t *db, db_table_t *t);
db_status_t db_attach_foreign_keys(db_stmt_t *s, db_table_t *t);
db_status_t db_foreign_key_load(db_t *db, db_table_t *t, const char *name, const char *parent,
                                const size_t *columns, const size_t *parent_columns, size_t count,
                                int on_delete, int on_update, int match_full, int deferral);
db_status_t db_resolve_references(db_t *db);
db_status_t db_check_references(db_t *db, db_table_t *t);
const char *db_foreign_key_target(const db_foreign_key_t *fk);
db_status_t db_rules_statement(db_t *db, db_table_t *t, db_stmt_t **out);
db_status_t db_validate_foreign_key(db_t *db, db_table_t *t, const db_foreign_key_t *fk);
size_t db_foreign_key_position(const db_foreign_key_t *fk, size_t j);
int db_is_generated(const db_table_t *t, size_t column);
int db_generated_mentions(db_stmt_t *s, const db_table_t *t, const char *column);
/* Sequences (src/sequence.c) */
db_status_t db_sequence_define(db_t *db, db_sequence_t *seq, const db_sequence_def_t *def,
                               const db_sequence_t *base);
db_status_t db_sequence_next(db_t *db, db_table_t *owner, db_sequence_t *seq, db_value_t *out);
db_status_t db_sequence_set(db_t *db, db_table_t *owner, db_sequence_t *seq, const db_value_t *value,
                            int called, db_value_t *out);
db_status_t db_sequence_value(db_t *db, const db_sequence_t *seq, const db_value_t *number, db_value_t *out);
db_status_t db_sequence_bigint(db_t *db, const db_value_t *value, db_value_t *out);
db_status_t db_create_sequence(db_t *db, const char *name, const db_sequence_def_t *def, db_table_t **out);
db_sequence_t *db_sequence_copy(db_t *db, const db_sequence_t *seq);
int db_sequence_valid(db_t *db, const db_sequence_t *seq);
db_status_t db_live_sequence(db_t *db, db_table_t *owner, const db_sequence_t *seq);
db_status_t db_ordered_inputs(db_stmt_t *s, db_aggregate_t *agg, const db_value_t *row, db_value_t *cells);
db_status_t db_ordered_add(db_stmt_t *s, db_aggregate_t *agg, const db_value_t *value,
                           const db_value_t *inputs);
db_status_t db_ordered_finish(db_stmt_t *s, db_value_t *state);
void db_ordered_close(db_stmt_t *s, db_aggregate_t *agg);
void db_store_vector_value(db_t *db, db_vector_t *vector, size_t pos, const db_value_t *value);
/* How a statement's batch vectors hold results (db_stmt_t.raw_doubles):
 * DB_RAW_REALS, DOUBLEs as reals (db_raw_doubles); DB_RAW_VALUES, the
 * wide, temporal, interval and (without DB_RAW_REALS) DOUBLE values
 * themselves rather than their text, for code in the library that reads
 * them (arrow.c, db_vector_cell): each such view's data is the slot of
 * a db_value_t and its size DB_RAW_CELL. db_raw_bits sets both, and
 * makes the vectors again (rows read so far in the batch are let go). */
#define DB_RAW_REALS 1
#define DB_RAW_VALUES 2
#define DB_RAW_CELL ((size_t)-2)
db_status_t db_raw_bits(db_stmt_t *stmt, int bits);
db_status_t db_bind_typed(db_stmt_t *stmt, size_t index, const db_value_t *value);
db_status_t db_fold_value(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state, db_value_t value);
/* An INTEGER's, or a whole BIGINT's that fits a long, value (value.c). */
int db_value_long(const db_value_t *v, long *out);
/* v added to a count or a sum of INTEGERs: an INTEGER in range, else the
 * BIGINT they are (select.c). */
db_status_t db_count_add(db_t *db, db_value_t *state, long v);
db_status_t db_visible_start(db_stmt_t *s);
db_status_t db_visible_join(db_stmt_t *s, db_join_t *join);
int db_using_lookup(db_stmt_t *s, db_expr_t *expr, db_status_t *status);
void db_close_distinct_filter(db_stmt_t *s);
/* GROUP BY by hybrid hashing within the sort memory budget (select.c). */
int db_hybrid_grouping(const db_stmt_t *s);
/* SQLSTATE of a failure from its status and message (sqlstate.c). */
void db_classify_error(db_error_t *e);
db_status_t db_fail_state(db_t *db, const char *sqlstate, db_status_t code, size_t offset, const char *text);
/* The error with PostgreSQL's DETAIL beside it (db_last_error_field). */
db_status_t db_fail_detail(db_t *db, const char *sqlstate, db_status_t code, size_t offset, const char *text,
                           const char *detail);
db_status_t db_visible_lookup(db_stmt_t *s, db_expr_t *expr);
db_status_t db_join_add_key(db_stmt_t *s, db_join_t *join, size_t left, size_t right,
                            int nulls_match, size_t merged, db_type_t merged_type, int collation);
void db_close_groups(db_stmt_t *s);
int db_compare_values(const db_value_t *a, const db_value_t *b);
/* An INTEGER's or a BIGINT's value as a long, when it fits: 1; 0 for any
 * other type, a BIGINT past a long, or a scale. */
int db_value_exact_long(const db_value_t *v, long *out);
/* db_compare_values for operands other than two INTEGERs or two plain
 * strings. */
int db_compare_mixed(const db_value_t *a, const db_value_t *b);
db_status_t db_fetch_select(db_stmt_t *stmt);
void db_drop_join_hashes(db_stmt_t *stmt);
db_status_t db_check_assignments(db_stmt_t *stmt);
/* The upsert of insert_rows' rows, each after its BEFORE INSERT triggers
 * (as it comes, with BEFORE trigger functions, as PostgreSQL's; else
 * once all are read): db_upsert_row inserts it or updates the row it
 * conflicts with (with generate, its generated columns are still to
 * compute, for a row it inserts), db_upsert_end journals the rows'
 * changes, checks them, and undoes them all on a failure (status the
 * statement's). */
typedef struct db_upsert {
    size_t mark, rows;
    int per_row;                   /* BEFORE trigger functions: each row as it comes. */
    int direct;                    /* Nothing it runs changes data: each change journaled at once. */
    ds_vec_t made;                 /* db_change_t, journaled at the end */
} db_upsert_t;
db_status_t db_upsert_start(db_stmt_t *s, db_upsert_t *u);
db_status_t db_upsert_row(db_stmt_t *s, db_value_t **incoming, int generate, db_upsert_t *u);
db_status_t db_upsert_end(db_stmt_t *s, db_upsert_t *u, db_status_t status);
/* Whether an upsert may compute its proposed rows' generated columns only
 * for the rows it inserts: nothing reads them before (no trigger, CHECK,
 * NOT NULL generated column, conflict target or excluded.column of one),
 * their programs cannot fail (a conflicting row's error is PostgreSQL's
 * too), on a resident writer. */
int db_upsert_defers(db_stmt_t *s);
db_status_t db_upsert_image(db_stmt_t *s, db_change_t *change, db_edit_t *edit, const db_value_t *incoming,
                            int share);
db_status_t db_paged_upsert(db_stmt_t *s, ds_vec_t *pending);
db_status_t db_check_row(db_stmt_t *s, const db_value_t *row);
db_status_t db_convert_value(db_stmt_t *scratch, const db_column_t *to, const db_value_t *from, db_value_t *out);
db_status_t db_convert_allowed(db_stmt_t *scratch, int from, const db_column_t *to);
db_status_t db_codec_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
/* A prepared statement's text, the values in parentheses (size bytes,
 * none when 0) put where its $n are, as EXECUTE name (values) runs it:
 * db_alloc'd, NULL with an error (no such statement among them). */
char *db_prepared_query(db_t *db, const char *name, const char *values, size_t size);
int db_parse_execute(db_stmt_t *scratch, const char *sql, size_t size, char **name, char **text,
                     size_t *begin, size_t *end);
int db_parse_fetch(db_stmt_t *scratch, const char *sql, size_t size);
db_status_t db_cursor_statement(db_stmt_t *stmt);
void db_close_cursors(db_t *db, int commit);
void db_destroy_cursors(db_t *db);
db_status_t db_prepared_statement(db_stmt_t *stmt);
db_status_t db_return_row(db_stmt_t *s, const db_value_t *row);
db_status_t db_discard_statement(db_stmt_t *stmt);
void db_clear_returned(db_stmt_t *s);
db_status_t db_buffer_batch(db_stmt_t *s, const db_batch_t *batch);
db_status_t db_check_final(db_stmt_t *s, size_t offset);
size_t db_exact_row_slot(db_table_t *table, const db_value_t *bound);
db_status_t db_set_checks(db_t *db, db_table_t *table, const db_check_t *checks, size_t count);
void db_destroy_checks(db_t *db, ds_vec_t *checks);
int db_check_mentions(db_stmt_t *s, const db_table_t *table, const char *column);
db_status_t db_mutate(db_stmt_t *stmt, db_change_t *change);
db_status_t db_apply_edits(db_t *db, db_change_t *change, int reverse);
void db_release_change(db_t *db, db_change_t *change, int keep_after);
db_status_t db_copy_cell(db_t *db, const db_column_t *column,
                         const db_value_t *source, db_value_t *target);
db_status_t db_control(db_stmt_t *stmt);
db_status_t db_transaction_snapshot(db_t *db);
/* Two-phase commit (twophase.c). */
/* Parallel scans (parallel.c) and the fast filters' thread-safe part. */
int db_fast_pure(db_program_t *p);
/* What testing a row against p costs, in instructions: a fast
 * predicate's terms at three each, else p's length. */
size_t db_test_cost(db_program_t *p);
int db_fast_decide(db_stmt_t *s, db_program_t *p, const db_value_t *row);
void db_parallel_filter(db_stmt_t *s, const db_table_t *t, const db_row_slot_t *slots, size_t total);
int db_parallel_valid(const db_stmt_t *s, const db_table_t *t, const db_row_slot_t *slots, size_t total);
void db_parallel_release(db_stmt_t *s);
int db_parallel_scan(db_stmt_t *s, const db_table_t *t, const db_row_slot_t *slots, size_t total);
/* Logical replication (logical.c). */
db_status_t db_logical_command(db_stmt_t *stmt);
typedef void (*db_publication_fn)(void *user, const char *name, int all_tables, const char *tables);
db_status_t db_publications(db_t *db, db_publication_fn fn, void *user);
db_status_t db_logical_refresh(db_t *db);
int db_logical_wanted(const db_t *db);
db_status_t db_logical_encode(db_t *db, unsigned char **out, size_t *size);
db_status_t db_prepare_transaction(db_stmt_t *stmt);
db_status_t db_finish_prepared(db_stmt_t *stmt, int commit);
db_status_t db_prepared_marker(db_t *db, unsigned long high, unsigned long low);
db_status_t db_prepared_restore(db_t *db);
void db_prepared_release(db_t *db);
size_t db_prepared_count(const db_t *db);
const char *db_prepared_holder(db_t *db, const char *table);
db_status_t db_prepared_gate(db_stmt_t *stmt);
db_status_t db_prepared_conflicts(db_t *db, size_t mark);
int db_prepared_row(db_t *db, size_t i, const char **gid, const char **owner, double *at, unsigned long *xid);
db_status_t db_finish_transaction(db_t *db);
/* A change of rows its statement could not journal: undone, let go. */
void db_undo_rows(db_t *db, db_change_t *entry);
void db_undo_to(db_t *db, size_t count);
int db_commit_watching(const db_t *db);
db_status_t db_live_commit(db_t *db);
/* 0, or -1 when commits synchronous_commit off left unsynced failed to sync. */
int db_live_close(db_t *db);
db_status_t db_check_usable(db_t *db);
void db_clear_error(db_t *db);
db_status_t db_fail(db_t *db, db_status_t code, size_t offset, const char *text);
db_status_t db_alloc_error(db_t *db);
void *db_alloc(db_t *db, size_t size);
void *db_calloc(db_t *db, size_t count, size_t size);
void db_free(db_t *db, void *pointer);
void db_flush_block_cache(db_t *db);
char *db_copy(db_t *db, const char *text, size_t size);
void db_memory_init(db_t *db);
void *db_arena_alloc(db_stmt_t *stmt, size_t size);
char *db_arena_copy(db_stmt_t *stmt, const char *text, size_t size);

int db_progress_stop(db_t *db);
#define DB_INTERRUPTED(db) ((db)->progress_interval && --(db)->progress_remaining == 0 && db_progress_stop(db))
void db_progress_reconfigure(db_t *db);
void db_count_change(const db_change_t *entry);
/* columnar.c */
db_status_t db_columnar_aggregate(db_stmt_t *s, db_value_t *state);
int db_columnar_current(const db_table_t *t);
db_status_t db_average_total(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state, long total, unsigned long count);
db_status_t db_average_total_value(db_stmt_t *s, db_aggregate_t *agg, db_value_t *state, const db_value_t *total,
                                   unsigned long count);
int db_columnar_column(db_stmt_t *s, size_t column, const long **values, const unsigned char **valid);
db_status_t db_columnar_mask(db_stmt_t *s, const size_t *columns, size_t count, const unsigned char **out,
                             size_t *rows);
int db_columnar_range(db_stmt_t *s, size_t column, long *low, long *high, size_t *count);
/* The mirror's keys (columnar.c): the types it holds, a column's type
 * once mirrored (-1 otherwise), a key as its value, and a DATE key's step. */
int db_columnar_typed(int type);
int db_columnar_type(db_stmt_t *s, size_t column);
void db_columnar_decode_column(db_stmt_t *s, size_t column, long key, db_value_t *out);
void db_columnar_decode(long key, int type, db_value_t *out);
long db_columnar_day(void);
/* A TEXT column's string of a code: its bytes are the mirror's, valid
 * until the mirror's next build or release. */
int db_columnar_text(db_stmt_t *s, size_t column, long code, db_value_t *out);
void *db_columnar_scratch(db_stmt_t *s, size_t bytes);
void db_release_mirrors(db_t *db);
void db_maybe_compact(db_t *db);
long db_setting_global(const db_t *db, int which);
/* concurrency.c */
int db_txn_parkable(db_t *db);
db_status_t db_txn_park(db_t *db, const void *owner);
db_status_t db_txn_unpark(db_t *db, const void *owner, int recheck);
void db_txn_committed(db_t *db);
ds_vec_t *db_session_journal(db_session_t *s);
/* PostgreSQL's PL/pgSQL (plpgsql.c): a function's, a procedure's or a DO
 * block's body as SQL/PSM's BEGIN ... END, db_alloc'd into *out; params
 * name $1, $2, ...; a failure's offset is the body's. */
#define DB_PLPGSQL_FUNCTION 0
#define DB_PLPGSQL_PROCEDURE 1
#define DB_PLPGSQL_DO 2
#define DB_PLPGSQL_TRIGGER 3
#define DB_PLPGSQL_VOID 4              /* A function returning void: RETURN; and its end give NULL. */
#define DB_PLPGSQL_SETOF 8             /* RETURNS SETOF or TABLE: RETURN NEXT and RETURN QUERY. */
db_status_t db_plpgsql_translate(db_t *db, const char *body, size_t size, const char *const *params, size_t count,
                                 int kind, char **out);
/* A trigger function's body for one trigger, or only its syntax when
 * columns is NULL: NEW.c and OLD.c become the parameters "new.c" and
 * "old.c" (used says which), TG_OP "tg_op", the other TG_ names their
 * values, and RETURN NEW, OLD or NULL sets "tg return" to 1, 2 or 0. */
typedef struct db_plpgsql_trigger {
    const char *const *columns;    /* The table's columns, count of them. */
    size_t count;
    const char *name, *when, *level, *table, *schema;
    const char *const *argv;       /* EXECUTE FUNCTION's arguments, as text. */
    size_t nargs;
    unsigned char used[2][DB_MAX_COLUMNS / 8];     /* OLD's, NEW's columns read. */
} db_plpgsql_trigger_t;
db_status_t db_plpgsql_trigger(db_t *db, const char *body, size_t size, db_plpgsql_trigger_t *trigger, char **out);
/* A trigger function keeps its PL/pgSQL in its stored text, in a comment
 * DB_PLPGSQL_MARK ... "*" "/" (its * and \ escaped): encode one, or find
 * and decode it (1; 0 none; -1 out of memory). */
#define DB_PLPGSQL_MARK "/*PLPGSQL TRIGGER "
char *db_plpgsql_mark(db_t *db, const char *source);
int db_plpgsql_source(db_t *db, const char *text, char **out);
/* A PL/pgSQL trigger's procedure (routine.c, trigger.c): its text parsed
 * once, its names read in key's schema, then run for each row with its
 * parameters' values in order; INOUT and OUT ones come back in values,
 * valid until the next run. With reads_only nothing it runs changes data
 * (a BEFORE trigger's). */
typedef struct db_trigger_routine db_trigger_routine_t;
db_status_t db_trigger_routine_new(db_t *db, const char *key, const char *text, db_trigger_routine_t **out);
db_status_t db_trigger_routine_run(db_t *db, db_trigger_routine_t *routine, db_value_t *values, size_t count,
                                   int reads_only);
void db_trigger_routine_free(db_t *db, db_trigger_routine_t *routine);
/* Its statements reset and its variables cleared, as a kept trigger's
 * between statements. */
void db_trigger_routine_reset(db_t *db, db_trigger_routine_t *routine);
/* PostgreSQL's custom settings (session.c): a name with a dot, its value
 * text for the session, SET LOCAL's for the transaction. */
const char *db_custom_get(db_t *db, const char *name, size_t n);
db_status_t db_custom_set(db_t *db, const char *name, size_t n, const char *value, size_t size, int local);
db_status_t db_custom_reset_all(db_t *db);
void db_custom_end(db_t *db, int committed);
/* The session's trigger bodies running now: pg_trigger_depth(). */
void db_trigger_depth_add(db_t *db, int delta);
int db_trigger_depth(db_t *db);
void db_session_doom(db_t *db, db_session_t *s, int reason);
void db_txn_doom_parked(db_t *db, const void *owner, ds_vec_t *journal, ds_vec_t *savepoints);
void db_txn_discard(db_t *db, ds_vec_t *journal);
void db_txn_forget(db_t *db, const void *owner, ds_vec_t *journal);
db_status_t db_txn_conflicts(db_t *db, size_t mark);
int db_txn_concurrent(const db_stmt_t *stmt);
const void *db_txn_any_parked(db_t *db);
void db_txn_close(db_t *db);
int db_unique_same_key(const db_table_t *t, const db_value_t *a, const db_value_t *b);
int db_unique_keys_kept(const db_table_t *t, const db_value_t *before, const db_value_t *after);
size_t db_unique_key_hashes(const db_table_t *t, const db_value_t *row, unsigned long *out, size_t room);
#define DB_MEMORY_RESERVE 262144UL
size_t db_memory_room(const db_t *db);
int db_ends_transaction(const char *sql);
/* storage_policy.c: a table's storage policy. */
enum { DB_STORAGE_AUTO, DB_STORAGE_ROW, DB_STORAGE_COLUMN };
int db_table_storage(db_t *db, db_table_t *t);
const char *db_storage_name(int storage);
int db_storage_need(db_stmt_t *s);
db_status_t db_storage_follow(db_stmt_t *s);
db_status_t db_table_storage_statement(db_stmt_t *s);
/* cql_functions.c: the CQL front end's functions (OP_CQL). */
int db_cql_function(const char *name, size_t count);
/* INSERT JSON's literal object against the columns' names: present[k] set
 * for each one a member names; 0, -1 when doc is no JSON object, -2 out of
 * memory, or 1 with the first member that names no column in unknown. */
int db_cql_json_members(db_t *db, const char *doc, size_t size, const char *const *names, size_t count,
                        int *present, char *unknown, size_t room);
int db_cql_volatile(int code);
db_status_t db_cql_function_type(db_t *db, int code, const db_value_t *args, size_t count, size_t offset, int *out);
/* contrib.c: functions of PostgreSQL's contrib modules (OP_CONTRIB):
 * pg_trgm, unaccent, fuzzystrmatch, pgcrypto's digests, uuid-ossp. */
enum {
    CONTRIB_SIMILARITY, CONTRIB_WORD_SIMILARITY, CONTRIB_STRICT_WORD_SIMILARITY, CONTRIB_TRGM_DISTANCE,
    CONTRIB_TRGM_MATCH, CONTRIB_SHOW_TRGM, CONTRIB_SHOW_LIMIT, CONTRIB_SET_LIMIT, CONTRIB_UNACCENT,
    CONTRIB_LEVENSHTEIN, CONTRIB_LEVENSHTEIN_LE, CONTRIB_SOUNDEX, CONTRIB_DIFFERENCE, CONTRIB_DIGEST, CONTRIB_HMAC,
    CONTRIB_RANDOM_BYTES, CONTRIB_UUID_V1, CONTRIB_UUID_V1MC, CONTRIB_UUID_V3, CONTRIB_UUID_V5, CONTRIB_UUID_NIL,
    CONTRIB_UUID_NS_DNS, CONTRIB_UUID_NS_URL, CONTRIB_UUID_NS_OID, CONTRIB_UUID_NS_X500,
    /* Network addresses (inet.c): the casts, the functions, the operators. */
    CONTRIB_INET_IN, CONTRIB_CIDR_IN, CONTRIB_MACADDR_IN, CONTRIB_MACADDR8_IN, CONTRIB_INET_HOST,
    CONTRIB_INET_TEXT, CONTRIB_INET_ABBREV, CONTRIB_INET_MASKLEN, CONTRIB_INET_FAMILY, CONTRIB_INET_NETWORK,
    CONTRIB_INET_BROADCAST, CONTRIB_INET_NETMASK, CONTRIB_INET_HOSTMASK, CONTRIB_INET_SET_MASKLEN,
    CONTRIB_INET_SAME_FAMILY, CONTRIB_INET_MERGE, CONTRIB_INET_SUBNET, CONTRIB_INET_SUBNET_EQ,
    CONTRIB_INET_SUPERNET, CONTRIB_INET_SUPERNET_EQ, CONTRIB_INET_OVERLAP,
    /* PostgreSQL 11's sha224, sha384 and sha512 of bytea, beside digest. */
    CONTRIB_SHA224, CONTRIB_SHA384, CONTRIB_SHA512,
    /* pgcrypto's password hashing (crypt.c). */
    CONTRIB_CRYPT, CONTRIB_GEN_SALT,
    /* fuzzystrmatch's other phonetic codes (phonetic.c). */
    CONTRIB_METAPHONE, CONTRIB_DMETAPHONE, CONTRIB_DMETAPHONE_ALT, CONTRIB_DAITCH_MOKOTOFF,
    /* Ranges (range.c): the constructors in DB_PG_*RANGE's order, the
     * operators (@>, <@ of a range and of an element, &&, <<, >>, &<, &>,
     * -|-, +, *, -) and the functions. */
    CONTRIB_INT4RANGE, CONTRIB_INT8RANGE, CONTRIB_NUMRANGE, CONTRIB_DATERANGE, CONTRIB_TSRANGE,
    CONTRIB_TSTZRANGE, CONTRIB_RANGE_CONTAINS, CONTRIB_RANGE_CONTAINED, CONTRIB_RANGE_CONTAINS_ELEM,
    CONTRIB_ELEM_CONTAINED, CONTRIB_RANGE_OVERLAPS, CONTRIB_RANGE_BEFORE, CONTRIB_RANGE_AFTER,
    CONTRIB_RANGE_OVERLEFT, CONTRIB_RANGE_OVERRIGHT, CONTRIB_RANGE_ADJACENT, CONTRIB_RANGE_UNION,
    CONTRIB_RANGE_INTERSECT, CONTRIB_RANGE_MINUS, CONTRIB_RANGE_MERGE, CONTRIB_RANGE_LOWER, CONTRIB_RANGE_UPPER,
    CONTRIB_RANGE_ISEMPTY, CONTRIB_RANGE_LOWER_INC, CONTRIB_RANGE_UPPER_INC, CONTRIB_RANGE_LOWER_INF,
    CONTRIB_RANGE_UPPER_INF,
    /* Multiranges: the constructors (of any number of ranges) in
     * DB_PG_*MULTIRANGE's order, multirange(range), range_agg's and
     * range_intersect_agg's ends (of array_agg's array), and CARDINALITY
     * and the n-th element of a multirange, its ranges' (UNNEST's). */
    CONTRIB_INT4MULTIRANGE, CONTRIB_INT8MULTIRANGE, CONTRIB_NUMMULTIRANGE, CONTRIB_DATEMULTIRANGE,
    CONTRIB_TSMULTIRANGE, CONTRIB_TSTZMULTIRANGE, CONTRIB_MULTIRANGE, CONTRIB_RANGE_AGG, CONTRIB_RANGE_INTERSECT_AGG,
    CONTRIB_MULTIRANGE_COUNT, CONTRIB_MULTIRANGE_AT
};
#define CONTRIB_RANGE_LAST CONTRIB_MULTIRANGE_AT
int db_contrib_function(const char *name, size_t args);
int db_contrib_named(const char *name);
int db_contrib_volatile(int code);
db_status_t db_contrib_type(db_t *db, int code, const db_value_t *args, size_t count, size_t offset, int *out);
/* The mark (DB_SMALL_PG + DB_PG_*) of a function's TEXT result of a
 * PostgreSQL type, from its arguments on the type stack; DB_SMALL_NO for
 * text. */
int db_contrib_small(int code, const db_value_t *args, size_t count);
/* The CONTRIB_*RANGE* functions; ins->value.zone the range's kind, else
 * the operands' collation tags tell it. */
db_status_t db_range_function(db_stmt_t *s, int code, const db_instruction_t *ins, const db_value_t *args,
                              db_value_t *out);
db_status_t db_contrib_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
/* builtins.c: PostgreSQL's built-in functions beside contrib.c's, OP_CONTRIB
 * codes from BUILTIN_FIRST (to_regclass, clock_timestamp, convert_from,
 * get_byte, uuidv7, unistr, ...). */
enum {
    BUILTIN_TO_REGCLASS = 1000, BUILTIN_TO_REGTYPE, BUILTIN_TO_REGNAMESPACE, BUILTIN_TO_REGROLE, BUILTIN_TO_REGPROC,
    BUILTIN_CLOCK_TIMESTAMP, BUILTIN_TIMEOFDAY, BUILTIN_CONVERT_FROM, BUILTIN_CONVERT_TO, BUILTIN_GET_BYTE,
    BUILTIN_SET_BYTE, BUILTIN_GET_BIT, BUILTIN_SET_BIT, BUILTIN_UUIDV7, BUILTIN_UUID_VERSION, BUILTIN_UUID_TIMESTAMP,
    BUILTIN_UNISTR, BUILTIN_TO_BIN, BUILTIN_TO_OCT, BUILTIN_SIZE_BYTES, BUILTIN_CRC32C, BUILTIN_UUID_SEND,
    BUILTIN_INT2SEND, BUILTIN_INT4SEND, BUILTIN_INT8SEND, BUILTIN_UUID_IN, BUILTIN_MERGE_ACTION,
    BUILTIN_INPUT_IS_VALID, BUILTIN_INPUT_ERROR, BUILTIN_COLLATION_FOR, BUILTIN_RANDOM_RANGE,
    BUILTIN_ARRAY_SHUFFLE, BUILTIN_ARRAY_SAMPLE, BUILTIN_WIDTH_BUCKET, BUILTIN_DATE_TRUNC_ZONE,
    BUILTIN_JSONB_SET_LAX, BUILTIN_COLUMN_SIZE, BUILTIN_COLUMN_SIZE_STORED, BUILTIN_SIZE_PRETTY,
    BUILTIN_SETSEED
};
/* pg_column_size of a value, as PostgreSQL stores it: in a row's column
 * (stored) or as a computed value (sizes.c); pg_size_pretty's text. */
db_status_t db_pg_column_size(db_stmt_t *s, const db_value_t *v, int stored, db_value_t *out);
db_status_t db_pg_size_pretty(db_stmt_t *s, const db_value_t *v, db_value_t *out);
/* PostgreSQL's pages of a table and of a B-tree index of it, estimated
 * from the rows: bytes (sizes.c). */
long db_pg_heap_bytes(db_t *db, const struct db_table *t, long *toast);
long db_pg_index_bytes(db_t *db, const struct db_table *t, const size_t *columns, size_t count,
                       const size_t *include, size_t include_count);
long db_pg_fsm_bytes(long heap_bytes);
/* Whether text is a type's name and nothing else, as CAST (x AS name)
 * reads it (sql.c): DB_OK, or the error (42601, or the type's 42704). */
db_status_t db_type_name_check(db_t *db, const char *text, size_t size);
#define BUILTIN_FIRST BUILTIN_TO_REGCLASS
int db_builtin_function(const char *name, size_t args);
int db_builtin_named(const char *name);
int db_builtin_volatile(int code);
db_status_t db_builtin_type(db_t *db, int code, const db_value_t *args, size_t count, size_t offset, int *out);
db_status_t db_builtin_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
/* pg_trgm's text % text and text <-> text (not vectors: db_trigram_text). */
db_status_t db_trigram_match(db_t *db, const db_value_t *a, const db_value_t *b, db_value_t *out);
db_status_t db_trigram_distance(db_t *db, const db_value_t *a, const db_value_t *b, db_value_t *out);
int db_trigram_text(const db_value_t *v);
/* uuid_generate_v1mc's UUID, as text (36 characters and a NUL). */
db_status_t db_uuid_v1_format(db_t *db, char out[37]);
db_status_t db_uuid_v1_value(db_stmt_t *s, db_value_t *out);
/* inet.c: PostgreSQL's network addresses, kept as their text. */
enum {
    DB_INET_INET, DB_INET_CIDR, DB_INET_MACADDR, DB_INET_MACADDR8,
    DB_INET_HOST, DB_INET_TEXT, DB_INET_ABBREV, DB_INET_MASKLEN, DB_INET_FAMILY, DB_INET_NETWORK,
    DB_INET_BROADCAST, DB_INET_NETMASK, DB_INET_HOSTMASK, DB_INET_SET_MASKLEN, DB_INET_SAME_FAMILY,
    DB_INET_MERGE, DB_INET_SUBNET, DB_INET_SUBNET_EQ, DB_INET_SUPERNET, DB_INET_SUPERNET_EQ, DB_INET_OVERLAP
};
db_status_t db_inet_cast(db_stmt_t *s, int kind, const db_value_t *in, size_t offset, db_value_t *out);
db_status_t db_inet_function(db_stmt_t *s, int code, const db_value_t *args, size_t offset, db_value_t *out);
db_status_t db_inet_compare_op(db_t *db, int which, const db_value_t *a, const db_value_t *b, size_t offset,
                               db_value_t *out);
/* phonetic.c: fuzzystrmatch's soundex (the empty string for text without
 * a letter), metaphone (at most most phonemes, 22023 and 2200F for the
 * module's limits), Double Metaphone's two codes and Daitch-Mokotoff
 * soundex's codes (a text array, NULL without a coded character). */
void db_soundex(const db_text_t *text, char out[5]);
db_status_t db_metaphone(db_t *db, const db_text_t *text, double most, size_t offset, char out[256]);
void db_double_metaphone(const db_text_t *text, char primary[5], char alternate[5]);
db_status_t db_daitch_mokotoff(db_stmt_t *s, const db_text_t *text, db_value_t *out);
/* string.c's UTF-8 and unaccent, for contrib.c. */
unsigned long db_utf8_next(const db_text_t *text, size_t *at);
size_t db_utf8_put(unsigned long c, char *out);
db_status_t db_unaccent_text(db_stmt_t *s, const db_text_t *in, db_text_t *out);
db_status_t db_cql_function_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
/* The language statements are read in (SET language): DB_LANGUAGE_*. */
#define DB_LANGUAGE_SQL 0
#define DB_LANGUAGE_CQL 1
#define DB_LANGUAGE_MDX 2
/* mdx.c, mdx_eval.c, cube.c: MDX over cubes. db_mdx_text: text MDX
 * reads (mdx_mode: the session's language is MDX), else 0. */
int db_mdx_text(const char *sql, size_t size, int mdx_mode);
db_status_t db_mdx_prepare(db_t *db, const char *sql, size_t size, db_stmt_t **out);
db_status_t db_mdx_execute(db_stmt_t *s);
void db_mdx_free(db_stmt_t *s);
db_status_t db_cube_ddl(db_stmt_t *s);
db_status_t db_cube_dump(db_t *db, db_dump_writer_t write, void *user);
/* GQL graph types (graph_types.c): CREATE and DROP GRAPH TYPE run as
 * ST_CUBE with cube_flags 16 (MDX's session sets have 4 | 8), read at
 * prepare by db_graph_type_check;
 * GQL's CREATE GRAPH and DROP GRAPH become one atomic block of SQL
 * (*out, or NULL for any other statement). */
db_status_t db_graph_type_ddl(db_stmt_t *s);
db_status_t db_graph_type_check(db_stmt_t *s, size_t base);
db_status_t db_graph_type_dump(db_t *db, db_dump_writer_t write, void *user);
db_status_t db_graph_ddl_rewrite(db_t *db, const char *sql, size_t size, char **out);
db_status_t db_cube_rows(db_t *db, struct db_table *view);
db_status_t db_cube_check(db_stmt_t *s, size_t base);
/* CREATE [SESSION] MEMBER and SET, DROP MEMBER and SET: a session's own
 * calculated members and named sets of a cube, which every query of the
 * cube has until the session ends (ST_CUBE with cube_flags & 4). */
typedef struct db_mdx_object {
    char *cube;                    /* The cube's name as written. */
    char *path;                    /* [dimension]...[name], canonical. */
    char *formula;
    long solve_order;
    int set;
} db_mdx_object_t;
db_status_t db_mdx_session(db_stmt_t *s);
db_status_t db_mdx_session_check(db_stmt_t *s, size_t base);
const char *db_mdx_session_tag(const db_stmt_t *s);
void db_mdx_objects_free(db_t *db, ds_vec_t *objects);
/* cql.c: CQL statements compiled into SQL. */
db_status_t db_cql_rewrite(db_t *db, const char *sql, size_t size, char **out);
/* key_layout.c: a table's partition key and clustering order. */
typedef struct db_key_layout {
    size_t count;                  /* Primary key columns, 0 without a primary key. */
    size_t columns[DB_MAX_COLUMNS];
    size_t partition;              /* The first ones that form the partition key (1 at least). */
    unsigned char descending[DB_MAX_COLUMNS]; /* Per primary key column: a clustering column that descends. */
} db_key_layout_t;
size_t db_primary_columns(const db_table_t *t, size_t *out);
void db_key_layout(db_t *db, const db_table_t *t, db_key_layout_t *out);
/* cql_system.c: CQL's system tables (system.local, system.peers,
 * system_schema, system_virtual_schema), as columns and rows made from the
 * catalog. key: 'p' a partition key column, 'c' a clustering column. */
typedef struct db_cql_system_column {
    const char *name, *type;
    int key;
} db_cql_system_column_t;
typedef struct db_cql_system {
    const char *keyspace, *name;
    const db_cql_system_column_t *columns;
    size_t count;
    int which;
} db_cql_system_t;
const db_cql_system_t *db_cql_system_table(const char *keyspace, const char *name);
int db_cql_system_keyspace(const char *keyspace);
/* (VALUES ...) AS "name"(columns): its rows; *empty with one row of nulls
 * standing for none. */
db_status_t db_cql_system_rows(db_t *db, const db_cql_system_t *t, const char *only_keyspace, const char *only_table,
                               db_sql_text_t *out, int *empty);
/* A column's CQL type (cql.c), as Cassandra prints it, into
 * out[DB_CQL_TYPE_SIZE]: a user type's by its name in the keyspace. */
#define DB_CQL_TYPE_SIZE 192

/* CQL's user-defined functions (cql_udf.c). A CQL type's SQL type (into
 * sql) and a tuple's or user type's full spelling (into full, room for
 * twice DB_CQL_TYPE_SIZE): the kind Java sees, as cql_udf.c's types, 0
 * for none. */
typedef int (*db_cql_describe_t)(void *user, const char *cql, char *sql, char *full);
db_status_t db_cql_udf_translate(db_t *db, const char *display, const char *body, size_t n, size_t count,
                                 char *const *names, char *const *types, const char *returns,
                                 db_cql_describe_t describe, void *user, char **out, char *message, size_t room);
/* A function or aggregate CQL made: the SQL function that runs it (its
 * catalog key) and its definition. */
#define DB_CQL_UDF_ARGS 16
typedef struct db_cql_udf {
    char key[2 * DB_CQL_TYPE_SIZE];
    char keyspace[64], name[64];
    int aggregate, called;
    size_t count;
    char names[DB_CQL_UDF_ARGS][64];
    char types[DB_CQL_UDF_ARGS][DB_CQL_TYPE_SIZE];
    char returns[DB_CQL_TYPE_SIZE], language[16];
    char state_func[64], state_type[DB_CQL_TYPE_SIZE], final_func[64];
    char *body, *initcond;
} db_cql_udf_t;
db_status_t db_cql_udfs(db_t *db, db_cql_udf_t **out, size_t *count);
void db_cql_udfs_free(db_t *db, db_cql_udf_t *list, size_t n);
void db_cql_json_string(db_sql_text_t *b, const char *s, size_t n);
void db_cql_column_type(db_t *db, const char *keyspace, const db_column_t *column, char *out);
/* A name as CQL writes it (cql_system.c): bare, or quoted. */
void db_cql_put_name(db_sql_text_t *b, const char *name);
/* A CQL index of a collection's elements: its column and mode (1 values,
 * 2 keys, 3 entries, 4 added for composite elements); 0 for another. */
int db_cql_index_target(const db_table_t *t, const db_index_t *ix, char *column, int *mode);
/* DESCRIBE's rows, as Cassandra 4 answers it (VALUES ... AS "describe"):
 * names (keyspace_name, type, name), the statements that make an object
 * again (and create_statement), or the cluster's; *shape its columns. A
 * keyspace, table or index that is not there fails as Cassandra's does. */
enum {
    DB_CQL_DESCRIBE_KEYSPACES, DB_CQL_DESCRIBE_TABLES, DB_CQL_DESCRIBE_NOTHING, DB_CQL_DESCRIBE_CLUSTER,
    DB_CQL_DESCRIBE_SCHEMA, DB_CQL_DESCRIBE_KEYSPACE, DB_CQL_DESCRIBE_TABLE, DB_CQL_DESCRIBE_INDEX,
    DB_CQL_DESCRIBE_TYPES, DB_CQL_DESCRIBE_TYPE, DB_CQL_DESCRIBE_VIEW, DB_CQL_DESCRIBE_FUNCTIONS,
    DB_CQL_DESCRIBE_FUNCTION, DB_CQL_DESCRIBE_AGGREGATES, DB_CQL_DESCRIBE_AGGREGATE
};
db_status_t db_cql_describe(db_t *db, int kind, const char *keyspace, const char *name, db_sql_text_t *out,
                            const db_cql_system_t **shape, int *empty);
int db_key_layout_set(db_t *db, const db_table_t *t);
db_status_t db_key_layout_ddl(db_t *db, const db_table_t *t, db_sql_text_t *b);
int db_key_layout_need(db_stmt_t *s);
db_status_t db_key_layout_follow(db_stmt_t *s);
db_status_t db_key_layout_apply(db_t *db, const char *key, const char *partition_text, const char *clustering_text);
/* Ledger tables (ledger.c): tamper-evident tables that take inserts only. */
int db_ledger_present(db_t *db);
/* A ledger table's kind, 0 for any other table: an append-only one, an
 * updatable one, or an updatable one's history (ledger.c). */
#define DB_LEDGER_APPEND 1
#define DB_LEDGER_UPDATABLE 2
#define DB_LEDGER_HISTORY 3
int db_is_ledger(db_t *db, db_table_t *t);
/* write_times.c: CQL's write times and TTLs on a table. */
unsigned long db_cell_id(const char *name);
int db_write_times_columns(const db_table_t *t, size_t *times, size_t *ttl);
long db_default_ttl(db_t *db, const db_table_t *t);
db_status_t db_write_times_set(db_stmt_t *s, db_table_t *t);
int db_write_times_need(db_stmt_t *s);
db_status_t db_write_times_follow(db_stmt_t *s);
db_status_t db_write_times_ddl(db_t *db, const db_table_t *t, db_sql_text_t *b);
db_status_t db_write_times_purge(db_t *db);
int db_ledger_need(db_stmt_t *s);
db_status_t db_ledger_follow(db_stmt_t *s);
db_status_t db_ledger_set(db_stmt_t *s, db_table_t *t);
db_status_t db_ledger_guard(db_stmt_t *s);
db_status_t db_ledger_check(db_t *db, size_t mark);
db_status_t db_ledger_ddl(db_t *db, db_table_t *t, db_sql_text_t *b);
db_status_t db_ledger_link_ddl(db_t *db, const char *key, db_table_t *t, db_sql_text_t *b);
db_status_t db_ledger_digest(db_stmt_t *s, db_value_t *out);
db_status_t db_ledger_verify(db_stmt_t *s, const db_value_t *digest, db_value_t *out);
db_status_t db_ledger_rows(db_t *db, db_table_t *view);
db_status_t db_cells_encode(db_t *db, const db_table_t *table, const db_value_t *row, const size_t *columns,
                            size_t count, ds_vec_t *out);
/* A block's parameter markers (? and $name) outside quotes and comments:
 * how many, and up to room of their offsets and lengths (routine.c). */
size_t db_block_markers(const char *text, size_t *offsets, size_t *lengths, size_t room);
/* Each marker's parameter: a ? its own, a $name its name's. How many, or
 * DB_NONE when they are not those of names (when given). */
size_t db_block_slots(const char *text, const size_t *at, const size_t *len, size_t n, size_t *slots,
                      const ds_vec_t *names);
/* A DECIMAL result column's (or its elements') precision and scale, when fixed (arrow.c). */
int db_result_decimal(db_stmt_t *s, size_t i, int *precision, int *scale);
/* scale, min_scale and trim_scale of a number (numeric.c). */
db_status_t db_scale_function(db_op_t op, const db_value_t *v, db_value_t *out);
/* OP_REGEXP_MATCH, OP_REGEXP_SPLIT, OP_REGEXP_MATCHES and OP_REGEXP_NTH. */
db_status_t db_regexp_array(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
/* Result column i as a table's column would describe it (a declared
 * length, SMALLINT, a decimal's precision and scale: 0 precision when
 * the scale depends on the rows); *bigint is set for what PostgreSQL
 * types bigint and this engine INTEGER (COUNT, SUM of INTEGER,
 * ROW_NUMBER, RANK, DENSE_RANK, over windows too). */
void db_result_wire(db_stmt_t *s, size_t i, db_column_t *out, int *bigint);
int db_eval_projection(db_stmt_t *q, db_status_t *status);

/* A table's column mirror, as dsadb_storage shows it. */
typedef struct db_mirror_info {
    int ready;
    size_t rows, columns, bytes;
    unsigned long builds, catch_ups;
} db_mirror_info_t;
void db_mirror_describe(const db_table_t *t, db_mirror_info_t *out);
/* engine.c: the engines behind the planner and their costs. */
typedef struct db_engine {
    const char *name, *model, *answers, *cost;
    int in_build;
} db_engine_t;
const db_engine_t *db_engines(size_t *count);
double db_cost_row(const db_t *db);
double db_cost_probe(const db_t *db);
/* A row an index read hands over (cost_index_row), and one vector distance
 * of values values (cost_distance + values x cost_distance_value). */
double db_cost_index_row(const db_t *db);
double db_cost_distance(const db_t *db, size_t values);
int db_cost_keyed_join(const db_t *db, double rows_before, double arms, double rows_whole);
int db_cost_column_build(const db_t *db, unsigned reuse);

/* ddl.c: a catalog key as SQL; an index's definition after ON t. */
void db_sql_key(db_sql_text_t *b, const char *key);
db_status_t db_index_definition(db_t *db, const db_table_t *t, const char *name, db_sql_text_t *b);
/* versioning.c: the history's copy of an index of a versioned table. */
int db_history_index_need(db_stmt_t *s);
db_status_t db_history_index_follow(db_stmt_t *s);
void db_mirror_free(db_t *db, db_table_t *t);
db_status_t db_prepare_profile(db_stmt_t *s);
void db_profile_column_mirror(db_stmt_t *s);
/* Window functions (window.c). */
int db_window_function(const char *name, db_window_fn_t *fn, size_t *lo, size_t *hi);
int db_has_window(const db_expr_t *expr);
db_status_t db_bind_window(db_stmt_t *s, db_expr_t *expr);
db_status_t db_program_new(db_stmt_t *s, db_expr_t *expr, db_program_t **out,
                           int allow_aggregates, size_t depth);
int db_same_program(db_program_t *a, db_program_t *b);
int db_leaf_distance(const db_program_t *p);
db_status_t db_window_program(db_stmt_t *s, db_expr_t *expr, db_program_t **out, int condition);
db_status_t db_window_finish_binding(db_stmt_t *s);
db_status_t db_window_type(db_stmt_t *s, const db_instruction_t *ins, int *out);
db_status_t db_aggregate_type(db_t *db, db_aggregate_kind_t kind, int argument,
                              size_t offset, int *out);
db_status_t db_window_add(db_stmt_t *s, const db_value_t *row);
db_status_t db_window_finish(db_stmt_t *s);
void db_window_close(db_stmt_t *s);
db_status_t db_emit_window_row(db_stmt_t *s, db_value_t *values);
size_t db_window_sort_count(const db_stmt_t *s);
db_status_t db_set_types(db_stmt_t *s, db_set_t *node);
db_status_t db_set_next(db_stmt_t *s, const db_value_t **row);
void db_set_close(db_stmt_t *s, db_set_t *node);
/* The roles a tuple map plays: its structure is the role's setting. */
#define DB_MAP_ROLE_OTHER 0
#define DB_MAP_ROLE_UNIQUE 1
#define DB_MAP_ROLE_JOIN 2
#define DB_MAP_ROLE_GROUP 3
#define DB_MAP_ROLE_DISTINCT 4
db_status_t db_tuple_map(db_stmt_t *s, db_map_t *map, size_t *width, size_t payload, int role);
db_status_t db_execute_at(db_stmt_t *stmt, const db_temporal_t *clock);
db_status_t db_vector_cell(db_t *db, const db_vector_t *v, size_t i, db_value_t *out);
void db_correlate_types(db_derived_t *d, const db_value_t *types);
int db_slot_type(db_stmt_t *s, size_t slot);
/* The column a slot of the statement's row holds, NULL when unknown. */
const db_column_t *db_slot_column(db_stmt_t *s, size_t slot);
/* The DB_SMALL_* of a query's result column i: its expression's, or what
 * the expressions of its VALUES rows meet in. */
int db_result_small(db_stmt_t *s, size_t i);
void db_drop_auto_index(db_stmt_t *s);
void db_clear_sources(db_stmt_t *stmt);
db_status_t db_subquery(db_stmt_t *s, db_derived_t *d, const db_value_t *argument,
                        size_t offset, db_value_t *out);
db_status_t db_derived_schema(db_derived_t *d, char *alias, char **names, size_t count);
db_status_t db_correlate_arm(db_stmt_t *owner, db_stmt_t *arm);
db_status_t db_query_schema(db_stmt_t *s, char *alias, char **names, size_t count,
                            db_table_t **out);
void db_add_page_stats(db_page_scan_stats_t *to, const db_page_scan_stats_t *from);
db_status_t db_statement_new(db_t *db, db_stmt_t **out);
db_status_t db_parse(db_stmt_t *stmt, const char *sql, size_t size);
db_status_t db_parse_expression(db_stmt_t *stmt, const char *owner, const char *text, db_expr_t **out);
size_t db_sql_group_end(const char *text, size_t size);
/* Whether two expressions are written alike, spacing, case of names and
 * outer parentheses aside (sql.c). */
int db_sql_same_text(const char *a, size_t an, const char *b, size_t bn);
int db_text_mentions(db_stmt_t *stmt, const char *text, const char *name);
db_status_t db_compile(db_stmt_t *stmt);
db_status_t db_check_program(db_stmt_t *stmt, db_program_t *program, int bound);
db_status_t db_eval(db_stmt_t *stmt, const db_program_t *program,
                     const db_value_t *row, db_value_t *out);
db_status_t db_eval_program(db_stmt_t *stmt, const db_program_t *program,
                            const db_value_t *row, db_value_t *out);
/* DB_ROW when a filter program is TRUE for the row, DB_DONE otherwise. */
db_status_t db_test(db_stmt_t *stmt, db_program_t *program, const db_value_t *row);
int db_test_leading(db_stmt_t *s, db_program_t *p, db_leading_t *out);
db_status_t db_test_program(db_stmt_t *s, db_program_t *p, const db_value_t *row);
/* 0 when row fails program's filter whatever its outer references hold. */
int db_may_pass(db_stmt_t *stmt, db_program_t *program, const db_value_t *row);
int db_must_pass(db_stmt_t *stmt, db_program_t *program, const db_value_t *row);
int db_auto_filter_exact(db_program_t *program, size_t column, size_t slot);
int db_exists_indexable(const db_derived_t *d);
int db_auto_exists(const db_derived_t *d, const db_value_t *key);
/* Drop a program's compiled form, which its types no longer match. */
void db_program_uncompile(db_t *db, db_program_t *program);
/* The collation a program's values carry when it ends in COLLATE, else 0. */
int db_program_collation(const db_program_t *program);
/* db_eval of a program of more than one instruction. */
db_status_t db_eval_compound(db_stmt_t *stmt, const db_program_t *program,
                             const db_value_t *row, db_value_t *out);
/* Run a compiled INTEGER program into *out: DB_OK or an error, or
 * DB_DONE, leaving *out, when the general interpreter must evaluate it. */
db_status_t db_reg_run(db_stmt_t *s, const db_program_t *p, const void *compiled, const db_value_t *row,
                       db_value_t *out);
/* Row comparison: 1 TRUE, 0 FALSE, -1 UNKNOWN. */
int db_row_test(const db_value_t *left, const db_value_t *right, size_t width, db_op_t comparison);
/* Release unpinned decoded page blocks until bytes fit the memory budget. */
void db_release_blocks(db_t *db, size_t bytes);
/* Sort a vector of wide records with few record moves. */
void db_sort_records(db_t *db, ds_vec_t *vec, ds_vec_compare_func_t compare, void *user);
db_status_t db_apply(db_t *db, db_op_t op, const db_value_t *a,
                      const db_value_t *b, size_t offset, db_value_t *out);
int db_integer_offset(db_op_t op, const db_value_t *a, const db_value_t *b, db_value_t *out);
size_t db_text_key_size(const db_value_t *cell);
/* A value's text as CAST (x AS TEXT) writes it; buffer (DB_NUMBER_BUFFER
 * bytes) holds what does not point into the value. */
db_text_t db_text_form(const db_value_t *x, char *buffer);
int db_utf8_length(const db_text_t *text, size_t *count);

/* Unicode data (src/unicode_data.c) and regular expressions (src/regex.c). */
typedef struct db_case_run { unsigned long first, last; int stride; long delta; } db_case_run_t;
extern const char db_unicode_version[];
extern const unsigned long db_category_start[];
extern const unsigned char db_category_code[];
extern const size_t db_category_runs;
extern const db_case_run_t db_case_lower[], db_case_upper[];
/* Unicode normalization tables (src/unicode_norm.c). */
typedef struct db_composite { unsigned long first, second, composite; } db_composite_t;
extern const unsigned long db_ccc_start[];
extern const unsigned char db_ccc_value[];
extern const size_t db_ccc_runs;
extern const unsigned long db_canonical_char[], db_compat_char[];
extern const unsigned short db_canonical_offset[], db_compat_offset[];
extern const unsigned char db_canonical_pool[], db_compat_pool[];
extern const size_t db_canonical_count, db_compat_count;
extern const db_composite_t db_composites[];
extern const size_t db_composite_count;
db_status_t db_normalize(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *arg, db_value_t *out);
/* Digests for logins (digest.c, login.c). */
void db_sha256_compress(unsigned long h[8], const unsigned char *block);
void db_md5_digest(const unsigned char *data, size_t size, unsigned char out[16]);
void db_sha1_digest(const unsigned char *data, size_t size, unsigned char out[20]);
void db_sha256_digest(const unsigned char *data, size_t size, unsigned char out[32]);
void db_sha512_digest(const unsigned char *data, size_t size, unsigned char *out, size_t out_size);
void db_sha512_compress(unsigned long h[16], const unsigned char *block);
/* crypt.c: pgcrypto's crypt() and gen_salt() (bcrypt, md5crypt, SHA-crypt). */
db_status_t db_crypt(db_stmt_t *s, const db_text_t *password, const db_text_t *salt, db_value_t *out);
db_status_t db_gen_salt(db_stmt_t *s, const db_text_t *type, int rounded, long rounds, db_value_t *out);
/* Pages of an encrypted store that failed their tag (live.c). */
unsigned long db_store_seal_failures(const db_t *db);
/* A live store whose pages are compressed (pack.c). */
int db_store_compressed(const db_t *db);
void db_pbkdf2_sha256(const unsigned char *password, size_t size, const unsigned char *salt, size_t salt_size,
                      unsigned long rounds, unsigned char out[32]);
unsigned long db_random32(db_t *db);
/* PostgreSQL's setseed: the generator's state from a seed in [-1, 1], so
 * the numbers after it are the same each time (digest.c). */
void db_random_seed(db_t *db, double seed);
/* A password's stored form: a SCRAM-SHA-256 verifier (or the verifier or
 * md5 hash given as the password, kept as it is). */
db_status_t db_password_verifier(db_t *db, const char *password, char *out, size_t capacity);
/* VALID UNTIL's text as kept: infinity, -infinity or a timestamp with time zone. */
db_status_t db_valid_until(db_t *db, const char *text, char *out, size_t capacity);
/* The hidden ".logins" row of a role (authorization.c): 1 with its
 * verifier (NULL: none), LOGIN and VALID UNTIL text (NULL: none), copies
 * the caller frees; 0 when it has none; -1 on an error. */
int db_login_row(db_t *db, const char *role, char **verifier, int *can_login, char **valid_until);
/* Whether name is a role (not the owner, not PUBLIC). */
int db_role_exists(db_t *db, const char *name);
size_t db_role_count(db_t *db);
const char *db_role_name(db_t *db, size_t i);
db_status_t db_role_members_each(db_t *db, db_status_t (*row)(db_t *, const char *, const char *, const char *, int,
                                                              void *), void *user);
char *db_matview_text(db_t *db, const char *key);
/* information_schema.c's, for pg_catalog.c. */
db_status_t db_info_append(db_t *db, struct db_table *view, const db_value_t *values);
db_status_t db_info_default(db_t *db, const db_column_t *col, db_value_t *out, char *buffer, char **owned);
long db_pg_type_oid(const db_column_t *c, long *typmod);
/* information_schema's udt_name: the name in pg_type of a column's type,
 * a domain's base type's. */
const char *db_pg_udt_name(const db_column_t *c);
extern const size_t db_case_lower_runs, db_case_upper_runs;
int db_unicode_category(unsigned long cp);
/* Intervals (src/interval.c): u.num holds months or seconds with six places. */
int db_is_interval(int type);
#define db_is_interval(type) ((type) == DB_INTERVAL_YM || (type) == DB_INTERVAL_DT)
/* SQL's interval classes or PostgreSQL's interval (DB_INTERVAL). */
#define db_is_any_interval(type) (db_is_interval(type) || (type) == DB_INTERVAL)
/* PostgreSQL's INTERVAL(p) without fields: every field kept, the seconds
 * rounded to p places (YEAR TO SECOND is no SQL qualifier). */
#define DB_PGI_FULL DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_SECOND)

/* PostgreSQL's interval (pginterval.c): months, days and microseconds; a
 * year-month or day-time value reads as one (its months, or its days and
 * time). Compared and keyed with a month as 30 days and a day as 24
 * hours; text as PostgreSQL reads and writes it. */
db_status_t db_pgi_set(db_t *db, long months, long days, long micros, size_t offset, db_value_t *out);
void db_pgi_of(const db_value_t *v, long *months, long *days, long *micros);
db_status_t db_pgi_from(db_t *db, const db_value_t *v, size_t offset, db_value_t *out);
int db_pgi_compare(const db_value_t *a, const db_value_t *b);
void db_pgi_key(const db_value_t *v, long *days, long *micros);
unsigned long db_interval_hash(const db_value_t *v);
size_t db_pgi_text(const db_value_t *v, char *out); /* At most 68 bytes and a NUL (DB_VALUE_TEXT). */
void db_pgi_qualify(db_value_t *v, int qualifier, int precision);
db_status_t db_pgi_parse(db_t *db, const char *text, size_t size, int qualifier, int precision, size_t offset,
                         db_value_t *out);
db_status_t db_pgi_add(db_t *db, const db_value_t *a, const db_value_t *b, int subtract, size_t offset,
                       db_value_t *out);
db_status_t db_pgi_negate(db_t *db, const db_value_t *a, size_t offset, db_value_t *out);
db_status_t db_pgi_scale(db_t *db, const db_value_t *a, double factor, int divide, size_t offset,
                         db_value_t *out);
db_status_t db_pgi_justify_hours(db_t *db, const db_value_t *a, size_t offset, db_value_t *out);
db_status_t db_pgi_justify_days(db_t *db, const db_value_t *a, size_t offset, db_value_t *out);
db_status_t db_pgi_justify_interval(db_t *db, const db_value_t *a, size_t offset, db_value_t *out);
db_status_t db_pgi_make(db_t *db, long years, long months, long weeks, long days, long hours, long mins,
                        double secs, size_t offset, db_value_t *out);
db_status_t db_pgi_move(db_t *db, db_value_t *when, long months, long days, long micros, size_t offset);
db_status_t db_pgi_difference(db_t *db, const db_value_t *a, const db_value_t *b, size_t offset,
                              db_value_t *out);
db_status_t db_pgi_age(db_t *db, const db_value_t *a, const db_value_t *b, size_t offset, db_value_t *out);
db_status_t db_pgi_extract(db_t *db, db_op_t op, const db_value_t *v, size_t offset, db_value_t *out);
db_status_t db_pgi_trunc(db_t *db, const char *unit_text, size_t size, const db_value_t *v, size_t offset,
                         db_value_t *out);
/* SQL Server's dateparts (DATEPART, DATENAME). */
enum {
    DB_DATEPART_YEAR, DB_DATEPART_QUARTER, DB_DATEPART_MONTH, DB_DATEPART_DAYOFYEAR, DB_DATEPART_DAY,
    DB_DATEPART_WEEK, DB_DATEPART_WEEKDAY, DB_DATEPART_HOUR, DB_DATEPART_MINUTE, DB_DATEPART_SECOND,
    DB_DATEPART_MILLISECOND, DB_DATEPART_MICROSECOND, DB_DATEPART_NANOSECOND, DB_DATEPART_TZOFFSET,
    DB_DATEPART_ISO_WEEK
};
/* An engine thread's copy refuses what only the primary can answer
 * (reader.c): DB_STATE naming it, DB_OK elsewhere. */
#define DB_COPY_READS 1
#define DB_COPY_WRITES 2
db_status_t db_reader_refuses(db_t *db, const char *what);
/* The open transaction's journal as a write set (writeset.c): *out is
 * malloc's, NULL with *size 0 when nothing changed; DB_STATE when a
 * change cannot travel (the primary then runs the statement). */
db_status_t db_writeset_capture(db_t *db, unsigned char **out, size_t *size);
/* The marks of the sequences a copy's captured write drew from, cleared. */
void db_writeset_draws_end(db_t *db);
/* The table's range left (sequence.c): dead on a primary, whose sequence
 * moved another way or is gone; a copy's only let go. Settled: the
 * primary's sequence first takes back what the range did not hand out,
 * before its state is read (an ALTER, a saved state). Shown: its state as
 * read (pg_sequences), with a range's last value handed out; 0 when not
 * yet called. */
void db_sequence_range_drop(db_t *db, db_table_t *t);
void db_sequence_settle(db_t *db, db_table_t *t);
int db_sequence_shown(db_t *db, const db_table_t *t, const db_sequence_t *seq, db_value_t *out);
/* insert_rows's reservations (db.c): 0 when memory ran out. */
int db_reserve_rows(db_t *db, db_table_t *t, size_t needed);
int db_reserve_keys(db_t *db, db_table_t *t, size_t needed);
int db_reader_refuses_view(int info);
int db_reader_refuses_function(int code);
db_status_t db_convert_styled(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args,
                              db_value_t *out);
db_status_t db_format_net(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
db_status_t db_dialect_date_function(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args,
                                     db_value_t *out);
/* SQLite's date and time functions (sqlite_dates.c): NULL where SQLite
 * gives NULL. */
db_status_t db_sqlite_date_function(db_stmt_t *stmt, const db_instruction_t *ins, const db_value_t *args,
                                    db_value_t *out);
int db_interval_minutes(const db_value_t *v, long *minutes);
int db_interval_class(int qualifier);
size_t db_format_interval(const db_value_t *v, char *out);
db_status_t db_parse_interval(db_t *db, const char *text, size_t size, int qualifier, size_t offset,
                              db_value_t *out);
db_status_t db_parse_interval_units(db_t *db, const char *text, size_t size, int wanted, size_t offset,
                                    db_value_t *out);
db_status_t db_interval_assign(db_t *db, int qualifier, int precision, db_value_t *v, size_t offset);
db_status_t db_interval_from_number(db_t *db, int qualifier, const db_value_t *n, size_t offset,
                                    db_value_t *out);
db_status_t db_interval_extract(db_t *db, db_op_t op, const db_value_t *v, size_t offset, db_value_t *out);
int db_interval_arithmetic_type(db_op_t op, int a, int b);
db_status_t db_interval_arithmetic(db_t *db, db_op_t op, const db_value_t *a, const db_value_t *b,
                                   size_t offset, db_value_t *out);
db_status_t db_interval_average(db_t *db, int type, db_value_t *v);
int db_add_months(long day, double months, long *out);
/* An interval's length: whole months for YEAR TO MONTH, microseconds for
 * DAY TO SECOND (exact below 2^53, about 285 years). */
double db_interval_length(const db_value_t *v);
unsigned long db_unicode_lower(unsigned long cp);
unsigned long db_unicode_upper(unsigned long cp);
typedef struct db_regex db_regex_t;
db_status_t db_regex_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                              db_value_t *out);
/* SQL-invoked functions (CREATE FUNCTION ... RETURN expr) are catalog
 * entries whose view_text starts with "FUNCTION ". */
typedef struct db_call {
    const char *name;
    struct db_derived *body;       /* SELECT CAST((body) AS type), parameters bound per call. */
    db_column_t *types;
    size_t count;
    int null_input;                /* RETURNS NULL ON NULL INPUT */
    int returns;                   /* Result type. */
    struct db_stmt **domains;      /* Per parameter: a domain's rules, or NULL. */
    int psm;                       /* An SQL/PSM body: routine.c runs it, body is NULL. */
    int writes;                    /* An SQL/PSM function that may change data (db_routine_writes). */
    db_column_t result;            /* The declared result. */
    struct db_run *cache;          /* PSM: the compiled routine, until the statement resets. */
    struct db_call *next_psm;      /* The statement's other PSM calls. */
    /* Overloads that take as many arguments (T341): the next one, and the
     * first, which typing chooses among. */
    struct db_call *overload, *first_overload;
} db_call_t;
/* The overload of a call the argument types (args' integers) fit best. */
const db_call_t *db_overload(const db_call_t *call, const db_value_t *args);
/* A table function with an SQL/PSM body: its routine run with args, each
 * row RETURN NEXT or RETURN QUERY gives passed to sink (routine.c). */
db_status_t db_table_function_run(struct db_stmt *s, db_call_t *call, db_value_t *args,
                                  db_status_t (*sink)(void *user, const db_value_t *values), void *user);
int db_is_function(const db_table_t *t);
/* A stored function's signature, read again for information_schema. */
typedef struct db_signature {
    size_t count;
    char names[DB_MAX_COLUMNS][64];
    db_column_t types[DB_MAX_COLUMNS];
    db_column_t returns;
    const char *body;              /* Within the stored text. */
    int null_input, deterministic;
    int volatility;                /* DB_VOLATILE, DB_STABLE, DB_IMMUTABLE, or 0 unsaid. */
    const char *access;            /* CONTAINS SQL, READS SQL DATA or NO SQL */
    int procedure;                 /* A procedure: modes, and no result. */
    int modes[DB_MAX_COLUMNS];
    size_t result_sets;            /* A procedure's DYNAMIC RESULT SETS. */
    int table;                     /* A table function: its rows' columns. */
    size_t table_count;
    char table_names[DB_MAX_COLUMNS][64];
    db_column_t table_types[DB_MAX_COLUMNS];
    int plpgsql;                   /* LANGUAGE PLPGSQL: written in PL/pgSQL. */
    /* Each parameter's DEFAULT value, within the stored text, or NULL. */
    size_t defaults;
    const char *default_text[DB_MAX_COLUMNS];
    size_t default_size[DB_MAX_COLUMNS];
    size_t variadic;               /* The VARIADIC parameter's position plus one, or 0. */
    char returns_type[128];        /* A composite result's type (returns.domain then points here). */
} db_signature_t;
/* pg_language's oid of plpgsql (pg_catalog.c). */
#define DB_PG_PLPGSQL_OID 13583
db_status_t db_function_signature(db_t *db, const char *text, db_signature_t *out);
/* Whether a routine's i-th parameter was written without a name: "$i+1". */
int db_unnamed_parameter(const char *name, size_t i);
/* Whether a view is updatable: columns or expressions of one table or
 * updatable view, with no grouping, DISTINCT or subquery. */
db_status_t db_view_updatable(db_t *db, const db_table_t *view, int *updatable);
/* A view of plain columns of one table, its condition aside (view_shape),
 * named for its definer's scope (NULL for a FROM subquery's text, read in
 * the query's): the base table's key, each column's base column name in
 * names, and the condition over the base table's columns, in s's arena;
 * 0 for another shape (a computed column, a join, grouping). */
int db_view_merge(db_stmt_t *s, const char *name, const char *text, const ds_vec_t *columns, char **base,
                  char **names, db_expr_t **where);

/* Triggers (SQL:2023 11.49): view-like catalog entries whose text starts
 * with "TRIGGER " and whose one column is named after the subject table. */
#define DB_EVENT_INSERT 1
#define DB_EVENT_DELETE 2
#define DB_EVENT_UPDATE 4
#define DB_MAX_TRIGGER_STEPS 64
#define DB_MAX_TRIGGER_DEPTH 16
enum { STEP_SQL, STEP_SET, STEP_SIGNAL };
typedef struct db_trigger_step {
    int kind;
    size_t start, end;             /* The statement, or the SET expression. */
    char target[64];               /* STEP_SET: the NEW column. */
    char sqlstate[6];
    char message[128];
} db_trigger_step_t;
typedef struct db_trigger_def {
    int before, instead, row, events;
    size_t column_count;           /* UPDATE OF columns */
    char columns[DB_MAX_COLUMNS][64];
    char table[64];                /* ON table as written */
    char old_row[64], new_row[64], old_table[64], new_table[64];
    size_t when_start, when_end;   /* Equal when there is no WHEN. */
    size_t action_start;           /* The action: a statement or BEGIN ATOMIC. */
    size_t step_count;
    db_trigger_step_t steps[DB_MAX_TRIGGER_STEPS];
    /* EXECUTE FUNCTION name (arguments): a PL/pgSQL trigger function's,
     * its arguments' span in the text (TG_ARGV); "" for none. */
    char routine[128];
    size_t args_start, args_end;
} db_trigger_def_t;
int db_is_trigger(const db_table_t *t);
/* PostgreSQL names a trigger within its table: one whose name another
 * object of its schema has is keyed name@table (sql.c). The bytes of the
 * name it is shown by: its key's bare name up to the @. */
size_t db_trigger_name_length(const char *key);
unsigned long db_trigger_order(const char *text);
int db_trigger_state(const char *text);
/* session_replication_role is replica: 'O' triggers rest, 'R' ones fire. */
int db_replica_role(db_t *db);
/* ALTER TABLE ... {DISABLE | ENABLE [REPLICA | ALWAYS]} TRIGGER (db.c). */
db_status_t db_trigger_state_set(db_stmt_t *s, db_table_t *t);
db_status_t db_alter_constraint(db_stmt_t *s, db_table_t *t);
/* ALTER TABLE t DROP CONSTRAINT name, and ALTER TABLE t ADD the foreign
 * key again with another deferral (ddl.c). */
db_status_t db_foreign_key_redefine(db_t *db, const char *key, const db_table_t *t, const db_foreign_key_t *f,
                                    int deferral, db_sql_text_t *drop, db_sql_text_t *add);
unsigned long db_trigger_next_order(db_t *db);

/* Assertions (SQL:2023 F521): a view-like catalog entry whose text is
 * ASSERTION {NOT DEFERRABLE | DEFERRABLE INITIALLY IMMEDIATE | DEFERRABLE
 * INITIALLY DEFERRED} CHECK (condition), with one BOOLEAN column, holds. */
int db_is_assertion(const db_table_t *t);

/* schema.c: schemas, qualified catalog keys and name scopes. */
typedef struct db_scope {
    const char *schema;
    int set;
    char buffer[64];
} db_scope_t;
int db_is_schema(const db_table_t *t);
/* SQL-server modules (SQL/PSM P001): "MODULE " entries; their routines'
 * texts name them in a comment after FUNCTION or PROCEDURE. */
int db_is_module(const db_table_t *t);
int db_routine_module(const db_table_t *t, char *out);
db_status_t db_drop_module(db_stmt_t *stmt);
const char *db_bare_name(const char *key);
size_t db_schema_length(const char *key);
const char *db_name_schema(const db_t *db);
int db_schema_exists(db_t *db, const char *schema, size_t length);
void db_note_name(db_t *db, const char *key);
void db_scope_enter(db_t *db, db_scope_t *saved, const char *key);
void db_scope_leave(db_t *db, const db_scope_t *saved);
db_status_t db_create_schema_elements(db_stmt_t *stmt);
db_status_t db_drop_schema(db_stmt_t *stmt);
db_status_t db_set_schema(db_t *db, const char *name);

/* authorization.c: roles and privileges. */
typedef db_status_t (*db_auth_grant_row_t)(db_t *db, void *user, const char *grantor, const char *grantee,
                                           char kind, const char *object, const char *column,
                                           const char *privilege, int grantable);
typedef db_status_t (*db_auth_role_row_t)(db_t *db, void *user, const char *grantee, const char *role, int admin);
const char *db_privilege_name(int privilege);
const char *db_current_user(const db_t *db);
int db_is_owner_user(const char *user);
/* PostgreSQL's predefined roles (pg_monitor, pg_read_all_data, ...). */
int db_role_predefined(const char *name);
const char *db_schema_owner(db_t *db, const char *key);
void db_auth_destroy(db_t *db);
void db_auth_changed(db_t *db);
void db_require(db_stmt_t *s, const char *object, const char *column, int privilege);
void db_require_as(db_stmt_t *s, const char *object, const char *column, int privilege, const char *key);
db_status_t db_check_privileges(db_stmt_t *s);
db_status_t db_requirements_recorded(db_stmt_t *s);
db_status_t db_check_owner(db_t *db, const char *key);
db_status_t db_check_role(db_t *db, const char *role);
db_status_t db_authorization(db_stmt_t *s);

/* The hash of an integral numeric value that fits in a long, whatever its
 * type: INTEGER, BIGINT, DECIMAL with a zero fraction or DOUBLE. */
/* A long's 32-bit hash: the low half times an odd constant (a bijection
 * of the 32-bit values), the high half mixed in apart, so that small
 * negative values do not fold onto small positive ones. */
#define DB_LONG_HASH(v) (((((unsigned long)(v)) * 0x9E3779B1UL) ^ \
                          ((((unsigned long)(v)) >> 16 >> 16) * 0x85EBCA6BUL)) & 0xFFFFFFFFUL)
/* NULL's, apart from every small value's. */
#define DB_NULL_HASH 0x5BD1E995UL

/* A sort record for radix passes (spill.c): its key and where it is. */
typedef struct db_keyed {
    unsigned long key;
    void *record;
} db_keyed_t;

/* A DSA vector's fields, read without a call in the hottest loops. */
#define DB_VSIZE(v) ((v)->size)
#define DB_VDATA(v) ((void *)(v)->data)

/* SQL/PSM (SQL:2023 Part 4): SQL-invoked procedures, compound statements
 * and their control statements (routine.c; parsed by sql.c). A routine's
 * variables live in slots of a frame; a scope is a chain of variables,
 * innermost first, that statements compiled in it may name. */
typedef struct db_psm_var {
    char name[64];
    char label[64];                /* Qualifier: block label, routine or FOR name. */
    db_column_t type;
    size_t slot;
    /* A FOR loop's columns, or a record's fields (its PSM_VARIABLE node):
     * they live in that node, and this name stands for them; a record's
     * field points to its record. */
    struct db_psm *loop;
    const struct db_psm_var *outer;
} db_psm_var_t;

typedef struct db_frame {
    db_value_t *values;
    db_column_t *types;
    size_t count;
    /* What the routine running in it may not run (routine.c): 0 anything
     * its access allows; DB_FRAME_* below. */
    int refuses;
    /* A change of rows running (db.c): the frame it stands over, whose
     * variables it shows; an AFTER or INSTEAD OF trigger runs in that. */
    int change;
    struct db_frame *over;
} db_frame_t;
enum {
    DB_FRAME_NONVOLATILE = 1,      /* A STABLE or IMMUTABLE function: no change at all (0A000). */
    DB_FRAME_BEFORE,               /* A BEFORE trigger and what it runs: data, not the schema (0A000). */
    DB_FRAME_DURING,               /* Below a statement changing rows: data, not the schema (0A000). */
    DB_FRAME_READS,                /* Below a routine that does not say MODIFIES SQL DATA (2F002). */
    DB_FRAME_SCHEMA,               /* Called as a statement changes the schema: no data change (0A000). */
    DB_FRAME_LEFTOVERS             /* FOR PORTION OF's leftover rows' BEFORE triggers: no data change (0A000). */
};
/* A change of a table's rows under way (db.c): the table is held (its
 * changing count, NULL for none) and a frame over the routine's own lets
 * what the change runs change data but not the schema. */
typedef struct db_under_way {
    db_table_t *table;
    int inserting;
    db_frame_t frame;
} db_under_way_t;
void db_change_starts(db_t *db, db_table_t *t, int inserting, db_under_way_t *u);
void db_change_made(db_t *db, db_under_way_t *u);
/* A function's PostgreSQL volatility (VOLATILE, STABLE, IMMUTABLE), or 0. */
enum { DB_VOLATILE = 1, DB_STABLE, DB_IMMUTABLE };
/* Whether the running routine may run s: a refusal as db_fail sets it. */
db_status_t db_routine_allows(db_stmt_t *s);
/* Whether a function of these characteristics may change data. */
int db_routine_writes(const char *access, int volatility, int plpgsql, int deterministic);
/* Whether a query calls a function that may change data (db_call_t.writes),
 * itself or in a query it holds: it runs whole in a transaction of its
 * own, or as one statement of the open one (db.c). */
int db_calls_writer(db_stmt_t *q);

enum {
    PSM_BLOCK, PSM_SQL, PSM_SET, PSM_SELECT_INTO, PSM_IF, PSM_CASE, PSM_LOOP, PSM_WHILE, PSM_REPEAT,
    PSM_FOR, PSM_LEAVE, PSM_ITERATE, PSM_SIGNAL, PSM_RESIGNAL, PSM_CALL, PSM_OPEN, PSM_FETCH, PSM_CLOSE,
    PSM_DIAGNOSTICS, PSM_HANDLER, PSM_CURSOR, PSM_VARIABLE, PSM_CONDITION, PSM_RETURN, PSM_EXECUTE,
    /* A table function's RETURN NEXT [values] and RETURN QUERY query
     * (PostgreSQL's): a row, or a query's rows, of its result. */
    PSM_RETURN_NEXT, PSM_RETURN_QUERY
};

typedef struct db_psm {
    int kind;
    struct db_psm *next;           /* The next statement of the list. */
    struct db_psm *body;           /* Statements of a block, loop, branch or handler. */
    struct db_psm **branches;      /* IF and CASE: each branch's statements, then ELSE's. */
    size_t branch_count;
    int has_else;
    const db_psm_var_t *scope;     /* The innermost variable the statement may name. */
    struct db_psm *target;         /* LEAVE, ITERATE: the statement; OPEN etc.: the cursor. */
    char label[64];
    size_t start, end;             /* Its text: SQL, an expression or a selector. */
    size_t start2, end2;           /* SELECT INTO: the text after INTO's targets. */
    db_psm_var_t **targets;        /* SET, INTO, FETCH, GET DIAGNOSTICS, OUT arguments. */
    int *items;                    /* GET DIAGNOSTICS items; CALL: argument positions. */
    size_t target_count;
    db_psm_var_t *vars;            /* A block's variables (PSM_VARIABLE declarations in body). */
    int atomic, handler, not_found, mark_set;
    char sqlstate[6];              /* SIGNAL; a condition's SQLSTATE. */
    char **conditions;             /* A handler's: SQLSTATEs, or "E" exception, "W" warning, "N" not found. */
    size_t condition_count;
    db_psm_var_t *columns;         /* FOR: its columns, typed when first compiled. */
    size_t column_count;
    char *text;                    /* The prepared SQL, kept for reporting. */
    struct db_stmt *stmt;          /* Compiled when first run. */
    size_t cursor_slot;            /* A cursor declaration's or FOR loop's place in the frame. */
    size_t mark;                   /* An atomic block's journal mark while it runs. */
    int flag;                      /* Handler 1 CONTINUE, 2 EXIT, 3 UNDO; simple CASE; SET of a row;
                                    * GET STACKED DIAGNOSTICS; a condition's block depth. */
    size_t *spans;                 /* IF and CASE: each branch's condition span. */
    size_t number;                 /* GET DIAGNOSTICS CONDITION n. */
    struct db_psm *chain;          /* Every node of the routine, for cleanup. */
    int with_return;               /* A cursor declared WITH RETURN (T471). */
    struct db_stmt *using;         /* EXECUTE IMMEDIATE ... USING: the values, as one row. */
    int into_mode;                 /* EXECUTE IMMEDIATE ... INTO: row_into's empty_is_null. */
} db_psm_t;

typedef struct db_routine {
    char *name;
    size_t count;                  /* Parameters. */
    char *names[DB_MAX_COLUMNS];
    db_column_t types[DB_MAX_COLUMNS];
    int modes[DB_MAX_COLUMNS];     /* 1 IN, 2 OUT, 3 INOUT */
    const char *access;            /* NO SQL, CONTAINS SQL, READS SQL DATA, MODIFIES SQL DATA, or NULL. */
    int deterministic;
    int volatility;                /* DB_VOLATILE, DB_STABLE, DB_IMMUTABLE, or 0 unsaid. */
    const char *text;              /* The stored text the offsets index. */
    db_psm_t *body;
    db_psm_var_t *params;
    size_t slots, cursors;
    struct db_stmt *owner;         /* Owns the parse's names and types. */
    db_psm_t *nodes;               /* All of them, through chain. */
    int function;                  /* A function: RETURN gives its value. */
    int plpgsql;                   /* LANGUAGE PLPGSQL: PL/pgSQL's rules where they differ (EXECUTE). */
    int changes_schema;            /* Schema statements in the body (T651): its statements compile
                                    * when they run, as the objects they name may not exist before. */
    db_column_t returns;
    size_t returns_count;          /* RETURN statements in the body. */
    size_t result_sets;            /* DYNAMIC RESULT SETS: the most it returns. */
    char *defaults[DB_MAX_COLUMNS]; /* Each parameter's DEFAULT value's text (T522, T523), or NULL. */
    /* RETURNS TABLE with an SQL/PSM body: its columns, variables of the
     * frame from table_slot on, which RETURN NEXT returns as a row. */
    int table;
    size_t table_count, table_slot;
    char **table_names;
    db_column_t *table_types;
} db_routine_t;

int db_is_procedure(const db_table_t *t);
/* Overloading (T341): a routine's first overload has its name as key, the
 * others name#2 ... name#32, their specific names. */
#define DB_MAX_OVERLOADS 32
int db_overload_key(const char *name, unsigned n, char *out);
size_t db_routine_name_length(const char *key);
/* A procedure's dynamic result set (T471): what was left of a WITH RETURN
 * cursor as the procedure ended, which the CALL statement then returns. */
#define DB_MAX_RESULT_SETS 64
typedef struct db_result_set {
    struct db_result_set *next;
    size_t width, count;
    char **names;
    db_type_t *types;
    db_value_t **rows;
    unsigned long serial;          /* The order its cursor opened in. */
} db_result_set_t;
void db_result_sets_free(db_t *db, db_result_set_t *list);
/* The value of a routine's variable: its frame's slot, or NULL. */
const db_value_t *db_variable(const db_t *db, size_t slot);
/* Read a stored procedure: its signature, and its body when body. */
db_status_t db_routine_parse(db_t *db, const char *text, int body, db_routine_t *out);
void db_routine_label(db_routine_t *r, const char *name);
/* db_reset that keeps the result vectors for an internal re-execution. */
void db_reset_keep(db_stmt_t *stmt);
void db_routine_free(db_t *db, db_routine_t *r);
/* Prepare SQL whose free names may be the scope's variables. */
db_status_t db_prepare_scoped(db_t *db, const char *sql, const db_psm_var_t *scope, db_stmt_t **out);
/* CREATE PROCEDURE: check the body compiles; CALL: run it. */
db_status_t db_procedure_check(db_t *db, const char *key, const char *text);
/* Call an SQL/PSM function with converted arguments; out is the caller's. */
db_status_t db_function_run(db_stmt_t *s, struct db_call *call, db_value_t *args, db_value_t *out);
void db_function_cache_free(db_t *db, struct db_call *call);
db_status_t db_call(db_stmt_t *s);
db_status_t db_call_prepare(db_stmt_t *s);
db_status_t db_auth_rename(db_t *db, const char *object, const char *column, const char *new_name);
db_status_t db_auth_each_grant(db_t *db, db_auth_grant_row_t row, void *user);
db_status_t db_auth_each_role(db_t *db, int kind, db_auth_role_row_t row, void *user);
int db_auth_visible(db_t *db, const db_table_t *t);
int db_auth_present(db_t *db);
/* ALTER DEFAULT PRIVILEGES: whether any are set, and granting them on a
 * new object (kind 'T', 'S', 'F', 'D' or 'N'). Each default of the
 * dump's, as ALTER DEFAULT PRIVILEGES writes it. */
int db_auth_defaults_present(db_t *db);
db_status_t db_auth_defaults_apply(db_t *db, const char *key, char kind);
typedef db_status_t (*db_auth_default_row_t)(db_t *db, void *user, const char *creator, const char *schema,
                                             char kind, const char *grantee, const char *privilege, int grantable);
db_status_t db_auth_each_default(db_t *db, db_auth_default_row_t row, void *user);

/* record.c: composite values. db_record_field reads the field at
 * *offset (from 0), its text borrowed from the record; 0 after the last
 * or for a malformed record. */
int db_record_valid(const char *data, size_t size);
size_t db_record_count(const db_value_t *v);
int db_record_field(const db_value_t *v, size_t *offset, db_value_t *out);
db_status_t db_record_pack(db_t *db, db_stmt_t *arena, const db_value_t *fields, size_t count, db_value_t *out);
int db_record_compare(const db_value_t *a, const db_value_t *b);
unsigned long db_record_hash(const db_value_t *v);
/* Store assignment into a column of a composite type (a record or its
 * text, field by field as the type's columns take them; a record into a
 * text column as its text), the result owned; and CAST to one (ins an
 * OP_RECORD_CAST), in the statement's text memory. */
db_status_t db_record_assign(db_t *db, const db_column_t *column, const db_value_t *source, db_value_t *target);
/* A row type's fields (db_composite_shape): a composite type's, or a
 * table's columns but the hidden ones. The next from *at (0 first), NULL
 * after the last; how many there are. */
const db_column_t *db_field_next(const db_table_t *shape, size_t *at);
size_t db_field_count(const db_table_t *shape);
/* The i-th field of a row type's shape, or NULL. */
const db_column_t *db_field_at(const db_table_t *shape, size_t i);
/* The fields of a record a plan knows (an OP_RECORD's or OP_RECORD_CAST's
 * relation): a catalog object's row type (db_composite_shape; a view's
 * columns), or a statement's own table, a FROM item's or a record
 * variable's (plan.c); NULL for none. Whether relation is the catalog's
 * object of its name, so that its name is the row type's key. */
db_table_t *db_row_shape(db_t *db, db_table_t *relation);
int db_named_row_type(db_t *db, const db_table_t *relation);
/* The fields of the record a program yields, if a plan knows them (a
 * composite type's, a table's, a FROM item's), or NULL (plan.c). */
db_table_t *db_program_shape(db_stmt_t *s, const struct db_program *program);
/* PL/pgSQL's assignment of a row to a variable of a composite type (the
 * column's domain): its values into the fields in order, a field past them
 * NULL, a value past them unused, each converted as CAST does where store
 * assignment refuses it (scratch's memory). */
db_status_t db_record_fill(db_stmt_t *scratch, const db_column_t *column, const db_value_t *source,
                           db_value_t *target);
db_status_t db_record_cast(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *source, db_value_t *out);
/* A record as PostgreSQL's text, in the statement's text memory. */
db_status_t db_record_text_value(db_stmt_t *s, const db_value_t *record, db_value_t *out);
/* PostgreSQL's name of a type (scalar.c), "array" for a collection. */
const char *db_pg_type_text(int type);
/* The record operators' types and values (OP_RECORD to OP_RECORD_NULL). */
db_status_t db_record_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out);
db_status_t db_record_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
/* copy.c: PostgreSQL's record literal (a,"b c",) as a column of a
 * composite type reads it, in arena's text memory (owned without one);
 * and text as a column's type reads it (COPY's), owned. */
db_status_t db_record_literal(db_t *db, db_stmt_t *arena, const db_column_t *col, const char *text, size_t size,
                              db_value_t *out);
db_status_t db_text_input(db_t *db, const db_column_t *col, const char *text, size_t size, db_value_t *out);
/* The same, its conversions in scratch, a statement of their own whose
 * text memory they clear. */
db_status_t db_text_input_with(db_stmt_t *scratch, const db_column_t *col, const char *text, size_t size,
                               db_value_t *out);
/* collection.c: arrays and multisets. */
size_t db_element_size(int type, const db_value_t *v);
unsigned char *db_element_put(unsigned char *p, int type, const db_value_t *v);
int db_element_get(const unsigned char **at, const unsigned char *end, int type, db_value_t *out);
int db_collection_valid(int type, const char *data, size_t size);
size_t db_collection_count(const db_value_t *v);
db_status_t db_collection_unpack(db_t *db, const db_value_t *c, db_value_t **out, size_t *count);
db_status_t db_collection_pack(db_t *db, db_stmt_t *arena, int type, db_value_t *elements, size_t count,
                               db_value_t *out);
int db_collection_compare(const db_value_t *a, const db_value_t *b);
unsigned long db_collection_hash(const db_value_t *v);
db_status_t db_collection_equal(const db_value_t *a, const db_value_t *b, int negate, db_value_t *out);
int db_collection_comparable(int a, int b);
int db_collection_assignable(int source, int target);
int db_collection_concat_type(int a, int b, int *out);
/* PostgreSQL's array || element and element || array: an OP_PIPE's
 * value.u.basic.integer when its other operand is no collection
 * (db_check_program sets it); array_append's and array_prepend's
 * results, a NULL array read as an empty one. */
#define DB_PIPE_APPEND 1
#define DB_PIPE_PREPEND 2
int db_collection_element_concat_type(int array, int element, int *out);
db_status_t db_collection_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out);
db_status_t db_collection_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                   db_value_t *out);
db_status_t db_collection_concat(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
db_status_t db_collection_build(db_stmt_t *s, size_t offset, int type, db_value_t *elements, size_t count,
                                db_value_t *out);
db_status_t db_collection_intersect(db_t *db, int type, const db_value_t *a, const db_value_t *b, db_value_t *out);
typedef struct db_collector {
    unsigned char *data;
    size_t size, capacity, count;
} db_collector_t;
db_status_t db_collector_add(db_stmt_t *s, db_collector_t *c, int element, const db_value_t *value);
db_status_t db_collector_add_all(db_stmt_t *s, db_collector_t *c, const db_value_t *collection);
db_status_t db_collector_finish(db_t *db, db_collector_t *c, int type, db_value_t *out);
db_status_t db_collection_cast(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *source, db_value_t *out);
db_status_t db_collection_assign(db_t *db, const db_column_t *column, const db_value_t *source, db_value_t *target);
db_status_t db_vector_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out);
db_status_t db_vector_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
db_status_t db_fts_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out);
db_status_t db_fts_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
/* Spatial functions (src/spatial.c). */
int db_spatial_argument(db_op_t op, size_t i);
db_status_t db_spatial_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out);
void db_spatial_drop(db_index_t *ix);
void db_period_drop(db_index_t *ix);
void db_period_note(db_index_t *ix, size_t pos);
int db_period_valid(const db_index_t *ix);
int db_period_type(int type);
int db_period_candidates(db_stmt_t *s, db_table_t *t, db_index_t *ix, const db_value_t *low,
                         const db_value_t *high, size_t cap, size_t **slots, size_t *capacity, size_t *count);
void db_spatial_note(db_index_t *ix, size_t pos);
int db_spatial_valid(const db_index_t *ix);
/* A decoded envelope belongs to one execution. A bounded first probe
 * can reuse it for intersection without retaining a VM string. */
#define DB_HYBRID_PROBE_MAX 128
typedef struct db_spatial_window {
    double box[4];
    long srid;
} db_spatial_window_t;
typedef struct db_spatial_result {
    ds_vec_t slots;
    ds_bitset_t *mask;
    size_t base, count;
    size_t *bounded, limit;
} db_spatial_result_t;
int db_spatial_warm(const db_stmt_t *s);
/* Whether a point step reads the R-tree without building it anew (a
 * stale tree with few changes is only refreshed). */
int db_spatial_built(const db_stmt_t *s);
int db_spatial_covers_all(const db_stmt_t *s, const db_spatial_window_t *window);
/* The share of the points' extent the window's box covers, a guess at
 * the share of the points in it: the tree's extent, or when it was
 * dropped the extent it had (-1 when unknown: never built, or another
 * SRID). */
double db_spatial_share(const db_stmt_t *s, const db_spatial_window_t *window);
void db_spatial_release(db_stmt_t *s);
int db_spatial_decode(db_stmt_t *s, const db_value_t *window, db_spatial_window_t *out);
int db_spatial_expand(db_spatial_window_t *window, const db_value_t *radius);
int db_spatial_candidates(db_stmt_t *s, const db_spatial_window_t *window, db_spatial_result_t *result);
db_status_t db_spatial_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
db_status_t db_vector_text(db_t *db, const db_value_t *text, int type, db_value_t *out);
db_status_t db_assertion_parse(const char *text, int *deferrable, int *deferred, const char **condition,
                               size_t *length);
db_status_t db_check_assertions(db_t *db, size_t mark, int deferred, const db_table_t *only);
db_status_t db_assertion_holds(db_t *db, const db_table_t *assertion);
int db_assertion_deferred(const db_t *db, const db_table_t *assertion);
db_status_t db_assertion_user(db_t *db, const char *table, const char **assertion);
/* A CHECK with a subquery that names table, of another table: its name. */
db_status_t db_check_user(db_t *db, const char *table, int self, const char **check);
/* Whether t's CHECK with a subquery holds for every row. */
db_status_t db_table_check_holds(db_t *db, const db_table_t *t, const db_check_t *check);

/* Domains (F251): a catalog entry like a view's whose text is
 * DOMAIN type [DEFAULT literal] [NOT NULL] { CONSTRAINT "name" CHECK (cond) }
 * and whose one column, named value, has the domain's type. */
#define DB_MAX_DOMAIN_CHECKS 32
typedef struct db_domain_def {
    db_column_t type;              /* The data type and the default; name NULL. */
    char *type_text, *default_text;
    /* An enumerated type's labels (as db_column_t.labels), its ( ... ) list
     * as written, and 1 + the CHECK its labels imply, which is not stored. */
    char *labels, *enum_text;
    size_t enum_check;
    int not_null;
    size_t check_count;
    char *check_names[DB_MAX_DOMAIN_CHECKS], *check_texts[DB_MAX_DOMAIN_CHECKS];
} db_domain_def_t;
typedef struct db_domain_rules {
    size_t column;
    db_stmt_t *rules;
} db_domain_rules_t;
int db_is_domain(const db_table_t *t);
/* A composite type (CREATE TYPE name AS (fields)): a domain whose value is
 * a record, its definition DOMAIN RECORD (fields). db_composite_shape:
 * the fields as a table's columns (a table's own, for its row type);
 * NULL for neither, the error set if reading the fields failed. */
int db_is_composite(const db_table_t *t);
db_table_t *db_composite_shape(db_t *db, const char *key);
db_status_t db_domain_parse(db_stmt_t *stmt, const char *owner, const char *text, db_domain_def_t *def);
char *db_domain_text(db_stmt_t *stmt, const db_domain_def_t *def);
db_status_t db_domain_rules(db_t *db, db_table_t *domain, db_stmt_t **out);
db_status_t db_domain_check(db_stmt_t *rules, const db_value_t *value);
db_status_t db_domain_inherit(db_t *db, db_column_t *column);
db_status_t db_domain_refresh(db_t *db);
int db_domain_used(db_t *db, const char *domain, const char **table, const char **column);
db_status_t db_domain_function(db_t *db, const char *domain, const char **function);
db_status_t db_domain_load(db_t *db, db_table_t *domain);
db_status_t db_domain_validate(db_t *db, db_table_t *domain);
int db_has_domain_columns(const db_table_t *t);
#define DB_HAS_CHECKS(s) (ds_vec_size(&(s)->checks) || ds_vec_size(&(s)->domain_checks))
/* Parse a stored trigger's text ("TRIGGER ..."); offsets are into text. */
db_status_t db_trigger_parse(db_t *db, const char *text, db_trigger_def_t *def);
/* Copy text[start, end) between prefix and suffix, each row variable
 * reference alias.column becoming CAST(? AS type); map[i] gets
 * side * DB_MAX_COLUMNS + column for the i-th parameter (side 1: OLD). */
db_status_t db_trigger_rewrite(db_t *db, const db_trigger_def_t *def, const db_table_t *t, const char *text,
                               size_t start, size_t end, const char *prefix, const char *suffix,
                               char **out, unsigned short **map, size_t *count);
/* Transition tables visible by name while a trigger's statements are compiled. */
typedef struct db_transition {
    struct db_transition *next;
    const char *name;
    db_table_t *table;
} db_transition_t;
db_table_t *db_transition_table(const db_t *db, const char *name);
struct db_trigger_set;
db_status_t db_trigger_validate(db_t *db, const char *text, db_table_t *subject);
/* A trigger that executes the function keyed key (its key in *trigger,
 * NULL for none): DROP FUNCTION refuses, or with CASCADE drops it. */
db_status_t db_trigger_function_user(db_t *db, const char *key, const char **trigger);
db_status_t db_trigger_statement(db_stmt_t *s, int before);
db_status_t db_trigger_before_row(db_stmt_t *s, int event, const unsigned char *assigned,
                                  const db_value_t *old_row, db_value_t *new_row);
/* The same, where the row can be left out: DB_DONE when a trigger skips
 * it (a PL/pgSQL BEFORE trigger's RETURN NULL), and then none after it
 * fires for the row. */
db_status_t db_trigger_before_row_skip(db_stmt_t *s, int event, const unsigned char *assigned,
                                       const db_value_t *old_row, db_value_t *new_row);
db_status_t db_trigger_after(db_stmt_t *s, size_t mark);
/* A session keeps the triggers its statements prepared (session.c), for
 * the next statement while the catalog, names, privileges, policies and
 * language stay as they were; nested statements prepare their own. */
void db_trigger_set_free(db_t *db, struct db_trigger_set *set);
struct db_trigger_set **db_session_triggers(db_t *db);
void db_session_triggers_free(db_t *db);
/* Whether a view has an INSTEAD OF trigger for an event. */
int db_view_instead(db_t *db, const char *view, int event, db_status_t *status);
db_status_t db_trigger_instead(db_stmt_t *s, int event, const db_value_t *old_row, db_value_t *new_row);
void db_trigger_finish(db_stmt_t *s, db_status_t status);
db_status_t db_trigger_begin(db_stmt_t *s);
int db_merge_events(const db_stmt_t *s, unsigned char *assigned);
int db_triggers_possible(db_stmt_t *s);
int db_trigger_relevant(db_stmt_t *s);
/* Whether a BEFORE row trigger on the statement's table runs a function,
 * which may change data between the rows the statement reads: -1 when
 * loading one failed. */
int db_trigger_before_function(db_stmt_t *s);
db_status_t db_bind_cell(db_stmt_t *stmt, size_t index, const db_value_t *value);
void db_prefix_error(db_t *db, const char *kind, const char *name, size_t offset);
db_status_t db_call_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
void db_function_error(db_t *db, const char *name, size_t offset);
void db_regex_cache_clear(db_t *db);
db_status_t db_regex_jsonpath(db_t *db, const db_text_t *pattern, const db_text_t *flags, const db_text_t *subject,
                              int *matched);
void db_jsonpath_cache_clear(db_t *db);
db_status_t db_scalar_type(db_stmt_t *s, const db_instruction_t *ins,
                           const db_value_t *args, int *out);
db_status_t db_hold_text(db_t *db, db_value_t *cells, size_t width, db_text_block_t **owner);
/* Sort records whose rows hold their keys at slot[0..keys): stable radix
 * passes in the order db_compare_values gives INTEGERs and strings of up
 * to six bytes, NULLs as nulls_first asks; 0 for any other key value. */
int db_radix_keys(db_keyed_t *items, size_t n, db_keyed_t *scratch, const size_t *slot,
                  const int *descending, const int *nulls_first, size_t keys);
/* As db_hold_text into s->run_text, bump-allocated from shared blocks. */
db_status_t db_hold_run_text(db_stmt_t *s, db_value_t *cells, size_t width);
/* As db_hold_text, from blocks of 4 KiB or more: *cursor and *room keep
 * the newest block's free part, *bytes (if given) counts what is held. */
db_status_t db_hold_text_bump(db_t *db, db_value_t *cells, size_t width, db_text_block_t **owner,
                              char **cursor, size_t *room, size_t *bytes);
void db_free_text(db_t *db, db_text_block_t **owner);
void db_rewind_text(db_stmt_t *s);
size_t db_disk_boundary(db_t *db, db_table_t *table, const db_value_t *bound, int upper, int open);
db_status_t db_disk_key_extreme(db_stmt_t *s, int last, db_value_t *out);
int db_disk_edge_id(db_table_t *table, int last, unsigned long *id);
int db_disk_keys_ordered(const db_table_t *table);
size_t db_disk_key_block(db_table_t *table, const db_value_t *key);
void db_disk_key_window(db_stmt_t *s);
int db_disk_indexed(const db_table_t *table);
int db_disk_secondary(const db_table_t *table, size_t column);
db_status_t db_disk_seek_secondary(db_stmt_t *s, const db_value_t *value);
/* A paged secondary range or IN list: count intervals of encoded keys
 * (pairs, ascending, apart), the rows of each stripe in physical order. */
db_status_t db_disk_seek_secondary_intervals(db_stmt_t *s, const unsigned long *pairs, size_t count);
/* A paged secondary column's posting code of a query's value (snapshot.c
 * posting_code): 1 and *code; 2 and *code when it may differ by one
 * (widen); 0 when the value has none there (scan). *exact: the code is
 * the value. Its 32-bit key word, whose unsigned order is the codes'.
 * Whether the column's codes keep its values' order (all but hashes);
 * whether the table's base has postings for it. */
int db_disk_secondary_code(const db_table_t *table, size_t column, const db_value_t *value,
                           long *code, int *exact);
unsigned long db_disk_secondary_key(long code);
int db_disk_secondary_ordered(const db_table_t *table, size_t column);
int db_disk_secondary_column(const db_table_t *table, size_t column);
/* Whether the column's postings are a text index's lexemes; a text
 * search's cursor over them, a tsquery value given (snapshot.c). */
int db_disk_secondary_lexemes(const db_table_t *table, size_t column);
db_status_t db_disk_seek_text(db_stmt_t *s, const db_value_t *query);
db_status_t db_disk_probe_id(db_stmt_t *s, const db_value_t *value, size_t *id);
/* Optional visibility filter for a verified TIMESTAMP(6) column.
 * A caller may copy a single key's deadline while the row is pinned. */
typedef struct db_kv_visibility {
    db_value_t now;
    size_t column;
    db_value_t *deadline;
} db_kv_visibility_t;
int db_kv_visible_row(const db_value_t *row, const db_kv_visibility_t *visibility);
db_status_t db_lookup_visible(db_stmt_t *s, const long *keys, size_t count,
                              db_integer_hit_t *out, const db_kv_visibility_t *visibility);
db_status_t db_disk_point_cell(db_stmt_t *s, long key, const db_kv_visibility_t *visibility,
                               size_t count, const db_value_t **out);
typedef db_status_t (*db_point_sink_t)(void *arg, size_t i, const db_value_t *cell, int repeat);
db_status_t db_lookup_cells(db_stmt_t *s, const long *keys, size_t count,
                            const db_kv_visibility_t *visibility, db_point_sink_t sink, void *arg);
int db_paged_allowed(const db_stmt_t *s);
db_status_t db_paged_enable(db_t *db);
void db_paged_close(db_t *db);
db_status_t db_paged_validate(db_stmt_t *s);
db_status_t db_paged_commit(db_t *db);
size_t db_paged_pending(const db_t *db);
db_status_t db_paged_undo(db_t *db, size_t count);
db_status_t db_paged_undo_check(db_t *db);
db_status_t db_paged_check_uniques(db_stmt_t *s, ds_vec_t *items);
db_status_t db_paged_insert(db_stmt_t *s, ds_vec_t *pending);
/* One batch of a larger INSERT: staged, the statement not finished. */
db_status_t db_paged_insert_part(db_stmt_t *s, ds_vec_t *pending);
db_status_t db_paged_conflict(db_stmt_t *s, const db_value_t *row, int *found);
db_status_t db_paged_mutate(db_stmt_t *s);
/* An UPDATE's new image of edit->before; DB_DONE (and none) when a BEFORE
 * trigger leaves the row as it is. */
db_status_t db_updated_row(db_stmt_t *stmt, db_edit_t *edit, const unsigned char *assigned);
void db_live_index_restore(db_t *db, const db_live_index_stats_t *stats);
db_status_t db_disk_seek_point(db_stmt_t *s, const db_value_t *id);
/* COUNT over an INTEGER key interval of an indexed table no write changed
 * (PAGE RANGE COUNT): the keys from the key map's runs, no row read, the
 * scan left empty; otherwise nothing done. */
db_status_t db_disk_count_keys(db_stmt_t *s);
db_status_t db_isnap_verify(db_t *db);
size_t db_disk_slots(const db_table_t *table);
db_status_t db_disk_join_next(db_stmt_t *s, db_join_t *join, size_t block,
                              const db_value_t **row, size_t *slot);
void db_disk_join_close(db_stmt_t *s, db_join_t *join);
size_t db_disk_count(db_table_t *table);
void db_disk_drop(db_t *db, db_table_t *table);
void db_disk_close(db_stmt_t *s);
db_status_t db_disk_check(db_t *db, db_table_t *table);
db_status_t db_disk_join_rows(db_stmt_t *s, db_join_t *join, size_t block);
db_status_t db_disk_copy_rows(db_stmt_t *s, db_table_t **out);
int db_top_n_settled(db_stmt_t *s, const db_value_t *next_key);
db_status_t db_disk_probe(db_stmt_t *s, db_join_t *join, size_t block, const db_value_t *key,
                          const db_value_t **row, size_t *slot);
void db_disk_probe_close(db_stmt_t *s, db_join_t *join);
db_status_t db_disk_next(db_stmt_t *s, const db_value_t **row);
void db_reader_close(db_t *db);
void db_close_best(db_stmt_t *s);
void *db_text_alloc(db_stmt_t *s, size_t size);
db_status_t db_json_function(db_stmt_t *s, const db_instruction_t *ins,
                            const db_value_t *args, db_value_t *out);
db_status_t db_doc_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
db_status_t db_doc_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out);
db_status_t db_string_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
db_status_t db_setting_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
db_status_t db_scalar(db_stmt_t *s, const db_instruction_t *ins,
                      const db_value_t *args, db_value_t *out);
void db_value_clear(db_value_t *value);
#define db_value_clear(value) memset((value), 0, sizeof(db_value_t))
void db_value_release(db_t *db, db_value_t *value);
db_status_t db_make_table(db_t *db, const char *name, const db_column_t *columns,
                          size_t width, db_table_t **out);
db_status_t db_info_table(db_t *db, db_info_kind_t info, const char *name, db_table_t **out);
db_status_t db_info_refresh(db_t *db, db_table_t *view);
int db_schema_edit(db_kind_t kind);
int db_column_edit(db_kind_t kind);
db_status_t db_unique_add(db_t *db, db_table_t *t, const char *name, const size_t *columns,
                          size_t count, int flags);
/* The same with INCLUDE columns, flag 64 (DB_UNIQUE_INCLUDE) when any. */
db_status_t db_unique_add_including(db_t *db, db_table_t *t, const char *name, const size_t *columns,
                                    size_t count, const size_t *include, size_t include_count, int flags);
#define DB_UNIQUE_INCLUDE 64
/* An EXCLUDE constraint's flag (with 8, WITHOUT OVERLAPS's): its
 * operators, then its method, follow its columns where it is stored. */
#define DB_UNIQUE_EXCLUDE 128
/* EXCLUDE's operators: two rows conflict when every column's holds. */
enum { DB_EXCLUDE_EQ = 1, DB_EXCLUDE_NE, DB_EXCLUDE_OVERLAP, DB_EXCLUDE_ADJACENT };
/* An added key's exclusion (ops for its columns, method + 1), before
 * its rows are checked. */
void db_unique_exclusion(db_unique_t *u, const unsigned char *ops, int exclusion);
db_unique_t *db_unique_primary(const db_table_t *t);
size_t *db_unique_find(db_unique_t *u, const db_value_t *row);
int db_has_overlaps(const db_table_t *t);
db_status_t db_overlaps_check(db_t *db, db_table_t *t, const db_unique_t *u, const size_t *written, size_t count);
db_status_t db_check_overlaps(db_t *db, size_t mark);
int db_has_primary(const db_table_t *t);
void db_primary_name(const db_table_t *t, char *out);
void db_unique_destroy(db_t *db, db_table_t *t);
db_status_t db_unique_violation(db_t *db, const db_table_t *t, const db_unique_t *u, const db_value_t *row);
/* 23505 for a key made over rows that repeat it: could not create unique
 * index "name", Key (...)=(...) is duplicated. */
db_status_t db_duplicated_key(db_t *db, const db_table_t *t, const char *name, const size_t *columns, size_t count,
                              const db_value_t *row);
/* Whether a deferrable key waits for COMMIT, as constraint modes say. */
int db_unique_deferred(const db_t *db, const db_unique_t *u);
/* The open transaction's rows that share a deferrable key: scope 0 after
 * a statement (its journal from mark), the keys checked immediately; 1 at
 * COMMIT, every key; 2 SET CONSTRAINTS ... IMMEDIATE, only's or, only
 * NULL, every deferred key's. A violation fails (23505). */
db_status_t db_unique_pending(db_t *db, size_t mark, int scope, const db_unique_t *only);
/* Whether a table's deferrable keys hold rows waiting for their check
 * (TRUNCATE, ALTER and DROP TABLE refuse it: 55006). */
int db_unique_waiting(const db_table_t *t);
int db_has_deferrable(const db_table_t *t);
/* The rows of extras whose key is key's, appended at out (room of them);
 * returns how many there are. */
size_t db_unique_extras_matching(db_t *db, db_table_t *t, db_unique_t *u, const db_value_t *key, size_t *out,
                                 size_t room);
db_status_t db_unique_check(db_t *db, db_table_t *t, ds_vec_t *pending, int skip);
db_status_t db_unique_reserve(db_t *db, db_table_t *t, size_t extra);
void db_unique_publish(db_t *db, db_table_t *t, const db_value_t *row, size_t position);
db_status_t db_unique_insert(db_t *db, db_table_t *t, const db_value_t *row, size_t position);
void db_unique_remove(db_table_t *t, const db_value_t *row, size_t position);
int db_cell_identical(const db_value_t *a, const db_value_t *b);
void db_unique_remove_changed(db_table_t *t, const db_value_t *row, const db_value_t *other, size_t position);
db_status_t db_unique_insert_changed(db_t *db, db_table_t *t, const db_value_t *row, const db_value_t *other,
                                     size_t position);
void db_unique_repoint(db_table_t *t, const db_value_t *row, size_t from, size_t to);
db_status_t db_unique_swap_empty(db_t *db, db_table_t *t, db_map_t **old);
void db_unique_restore(db_t *db, db_table_t *t, db_map_t *old, size_t count, int keep_current);
int db_unique_uses(const db_table_t *t, size_t column);
void db_unique_shift(db_table_t *t, size_t column, int delta);
db_status_t db_tuple_map_db(db_t *db, db_map_t *map, size_t *width, size_t payload, int role);
db_status_t db_alter_columns(db_t *db, db_change_t *change, const char *table, const char *column,
                             const db_column_t *definition, int action, const db_value_t *clock_fill);
void db_undo_columns(db_t *db, db_change_t *change);
void db_finish_columns(db_t *db, db_change_t *change, int commit);
db_status_t db_edit_schema(db_t *db, db_change_t *change, const char *name,
                           const char *column, const char *replacement);
db_status_t db_truncate_table(db_t *db, db_change_t *change);
void db_finish_truncate(db_t *db, db_change_t *change, int commit);
void db_undo_schema(db_t *db, db_change_t *change);
/* ALTER TABLE ... RENAME CONSTRAINT old TO new, and ALTER INDEX of a UNIQUE
 * or plain index RENAME TO (indexes): a RENAME COLUMN entry whose first is
 * DB_NONE and constraint the kind renamed (constraint.c, WAL tag 22). */
db_status_t db_rename_constraint(db_t *db, db_change_t *change, const char *table, const char *old,
                                 const char *replacement, int indexes);
void db_undo_constraint_rename(db_t *db, db_change_t *change);
/* Whether an index or a key, UNIQUE or other constraint has the name (the
 * indexes' names are all tables', exprindex.c). */
int db_index_name_used(db_t *db, const char *name);
/* Log replay of tag 22: a constraint named old (or the key) takes the new
 * name; none so named is a rename an earlier record already made. */
db_status_t db_replay_constraint_rename(db_t *db, db_table_t *t, int kind, const char *old, const char *replacement);
db_status_t db_create_table(db_t *db, const char *name, const db_column_t *columns,
                            size_t width, const db_check_t *checks, size_t check_count,
                            db_table_t **out);
db_value_t db_row_id_value(unsigned long id);
db_row_slot_t *db_slot(db_table_t *table, size_t position);
#define db_slot(table, position) ((db_row_slot_t *)(table)->rows.data + (position))
void db_row_destroy(db_t *db, db_value_t *row, size_t width);
void db_table_destroy(db_t *db, db_table_t *table);
/* The buffer pool: the heap file (heap.c) and evicted rows (evict.c). */
typedef struct db_heap db_heap_t;
typedef struct db_heap_stats {
    unsigned long hits, reads, writes;     /* Pages found in a frame, read from the file, written back. */
    unsigned long records, record_bytes;   /* Evicted rows held, and their bytes. */
    unsigned long frames, page_bytes, pages;
    const char *policy;
} db_heap_stats_t;
enum { DB_REPLACEMENT_LRU, DB_REPLACEMENT_FIFO, DB_REPLACEMENT_CLOCK, DB_REPLACEMENT_SIEVE };
db_status_t db_heap_open(db_t *db, const char *directory, size_t bytes, int policy, db_heap_t **out);
void db_heap_close(db_t *db, db_heap_t *h);
db_status_t db_heap_set_policy(db_t *db, db_heap_t *h, int policy);
db_status_t db_heap_put(db_t *db, db_heap_t *h, const unsigned char *bytes, size_t size, unsigned long *id);
db_status_t db_heap_get(db_t *db, db_heap_t *h, unsigned long id, ds_vec_t *out);
db_status_t db_heap_free(db_t *db, db_heap_t *h, unsigned long id);
void db_heap_stats(const db_heap_t *h, db_heap_stats_t *out);
void db_heap_counts(const db_heap_t *h, unsigned long *hits, unsigned long *reads);
size_t db_heap_page_bytes(void);
db_status_t db_row_encode(db_t *db, db_table_t *table, const db_value_t *row, ds_vec_t *out);
db_status_t db_row_decode(db_t *db, db_table_t *table, const unsigned char *bytes, size_t size,
                          db_value_t **out);
int db_cache_torture(void);
int db_table_evictable(const db_t *db, const db_table_t *t);
db_value_t *db_row_fault(db_t *db, db_table_t *t, db_row_slot_t *slot);
const db_value_t *db_row_transient(db_t *db, db_table_t *t, const db_row_slot_t *slot, db_row_holder_t *holder);
db_status_t db_row_load(db_t *db, db_table_t *t, db_row_slot_t *slot, db_value_t **out);
void db_row_holder_release(db_t *db, db_row_holder_t *holder);
db_status_t db_row_fault_check(db_t *db);
void db_row_drop(db_t *db, db_table_t *t, db_value_t *stored);
void db_row_mark(db_table_t *t, size_t position);
void db_cache_drop_table(db_t *db, db_table_t *t);
void db_cache_reset(db_t *db, db_table_t *t);
size_t db_cache_evicted(const db_table_t *t);
void db_cache_maintain(db_t *db);
void db_cache_init(db_t *db);
const char *db_setting_choice_name(int which, long value);
int db_config_own_allocator(const db_config_t *config);
/* The 1.0 struct's eight fields (db.h): what the plain symbols read. */
#define DB_CONFIG_SIZE_1_0 offsetof(db_config_t, buffer_pool_size)
const db_config_t *db_config_complete(const db_config_t *config, size_t size, db_config_t *full);
void db_cache_close(db_t *db);
int db_history_spans(db_t *db, ds_vec_t *spans, int (*add)(ds_vec_t *, const ds_vec_t *));
/* Snapshot isolation (concurrency.c). */
db_status_t db_snapshot_take(db_t *db);
void db_snapshot_leave(db_t *db);
void db_snapshot_enter(db_t *db);
void db_snapshot_end(db_t *db);
/* Whether a name is an exported snapshot's (-1: no snapshot's form), and
 * its serial (concurrency.c; db_snapshot_export). */
int db_snapshot_exported(db_t *db, const char *name, unsigned long *serial);
int db_snapshot_held(db_t *db);
void db_snapshot_forget(db_t *db, db_session_t *owner);
void db_snapshot_close(db_t *db);
int db_snapshot_keep(db_t *db, unsigned long serial);
db_status_t db_snapshot_conflicts(db_t *db, size_t mark);
const db_edit_t *db_snapshot_last_edit(db_t *db, const db_table_t *t, size_t position);
const ds_vec_t *db_snapshot_journal(db_t *db, size_t newest_first);
db_status_t db_snapshot_rebase(db_t *db);
/* NOTIFY and pg_notify (notify.c). */
db_status_t db_notify(db_t *db, const char *channel, size_t channel_size, const char *payload, size_t payload_size);
int db_notify_waiting(db_t *db);
unsigned long db_notify_serial(const db_t *db);
void db_notify_end_transaction(db_t *db, int committed);
void db_notify_undo(db_t *db, unsigned long serial);
void db_notify_statement_end(db_t *db);
void db_notify_rows_done(db_t *db, int failed);
void db_notify_forget(db_t *db, const void *owner);
void db_notify_close(db_t *db);

/* Advisory locks (advisory.c). */
int db_advisory_function(const char *name, size_t args);
int db_advisory_type(int code);
db_status_t db_advisory_call(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
void db_advisory_end_transaction(db_t *db);
unsigned long db_advisory_serial(const db_t *db);
void db_advisory_undo(db_t *db, unsigned long serial, int xact_only);
void db_advisory_statement_end(db_t *db);
void db_advisory_forget(db_t *db, const void *owner);
void db_advisory_close(db_t *db);
int db_advisory_lock_row(db_t *db, size_t i, long *pid, long *classid, long *objid, int *objsubid, int *shared);
long db_session_pid(const db_t *db, const db_session_t *s);
int db_temporal_from_seconds(double seconds, db_temporal_t *value);
/* The change stream, archives, backups, recovery (stream.c, live.c). */
ds_vec_t *db_stream_tee(db_t *db);
db_status_t db_stream_written(db_t *db, int kind);
/* A discarded write's serials past serial given back (db_delta_fillers). */
void db_stream_unwritten(db_t *db, unsigned long serial);
void db_stream_synced(db_t *db);
void db_stream_synced_upto(db_t *db, unsigned long serial);
void db_stream_close(db_t *db);
db_status_t db_live_append(db_t *db, const unsigned char *bytes, size_t size);
/* A commit's bytes this store made (a prepared transaction's), after the
 * empty segments its places need past one span (db_logical_spans). */
db_status_t db_live_append_spanned(db_t *db, const unsigned char *bytes, size_t size);
/* A replica's record of its primary's renumbering (a record 'R'): a
 * segment of its own in the store, the stream's record the renumbering's
 * bytes (live.c, snapshot.c's tag 19). */
db_status_t db_live_append_renumbering(db_t *db, const unsigned char *bytes, size_t size);
int db_live_directory(db_t *db);
/* A paged handle's durable runs, oldest first, with their numbers (runs.c),
 * the flushes and merges this handle wrote and those that failed, and a
 * paged writer's online compactions: how many, their milliseconds, and
 * their last one's. */
typedef struct db_paged_state {
    struct db_run **runs;
    unsigned long *run_ids;
    size_t run_count;
    unsigned long run_flushes, run_merges, run_failures;
    unsigned long runs_checked;     /* run_flushes when merges were last looked for. */
    unsigned long online_compactions;
    double online_compaction_ms, online_compaction_last_ms;
    /* A segment since the base that a run cannot stand for (a schema
     * change, a sequence, a write to a table without a live index): no
     * run is written until the next compaction. */
    int runs_blocked;
    void *merge;                    /* A merge in progress (snapshot.c). */
    void *flush;                    /* A flush in the background (snapshot.c). */
    /* A background compaction in progress (background.c), and the
     * counts and times db_compaction_stats reports. */
    void *background;
    int stream_renumbering;         /* db_set_stream_renumbering. */
    /* SET TRANSACTION SNAPSHOT: one more than the serial the transaction's
     * first query takes its snapshot at, 0 for none (concurrency.c). */
    unsigned long snapshot_import;
    /* The live store's numbering of the tables' slots since the last
     * background compaction (each table's store_slots points into it). */
    struct db_slot_map *store_maps;
    size_t store_map_count;
    unsigned long background_started, background_finished, background_abandoned, background_segments;
    unsigned long background_replayed;
    /* The shadow (snapshot.c) whose copies a replay reads, while it does. */
    struct db_paged_shadow *replaying;
    double background_start_ms, background_last_ms, background_stall_ms;
    char background_why[128];
} db_paged_state_t;
/* db->paged, made if missing: NULL without memory. */
db_paged_state_t *db_paged_state_of(db_t *db);
/* Background compactions (background.c): whether one runs; whether one
 * may start now; its start (a fork); after a commit, a slice of its copy
 * of the commits since (all of it, and the switch, when closing); giving
 * it up (its files go); at a close, finishing it. */
int db_background_running(const db_t *db);
int db_background_allowed(db_t *db);
db_status_t db_background_start(db_t *db);
void db_background_poll(db_t *db, int closing);
/* VACUUM that waits for a background compaction (db_vacuum_waits): the
 * statement's flags beside its options (vacuum_indexed's 1 and 2). */
#define DB_VACUUM_WAITING 4
#define DB_VACUUM_FINISHED 8
#define DB_VACUUM_GIVEN_UP 16
#define DB_VACUUM_CANCELLED 32
#define DB_VACUUM_FULL 64           /* VACUUM FULL: the ordinary compaction, never one in the background. */
int db_vacuum_concurrently(db_t *db);
void db_background_abandon(db_t *db, const char *why);
void db_background_close(db_t *db);
/* Whether a paged writer's background compaction's child still reads the
 * store's log as the fork left it: no checkpoint may reuse it. */
int db_background_holds_log(const db_t *db);
/* Whether the handle is a resident live store's writer (live.c). */
int db_live_resident(const db_t *db);
/* The slots become the store's again (a VACUUM packed them): the map goes;
 * free: only its memory, the tables gone. */
void db_store_maps_drop(db_t *db);
void db_store_maps_free(db_t *db);
/* A segment the store holds, its slots made the tables' own again, in
 * place (two-phase commit replays one; background.c). */
db_status_t db_segment_to_memory(db_t *db, unsigned char *bytes, size_t size);
/* A background compaction's renumbering (a record 'R'), applied to the
 * tables of a database that follows the store's changes in memory. */
db_status_t db_stream_renumber(db_t *db, const unsigned char *bytes, size_t size);
/* A renumbering checked against the rows (no table it names lacks one, no
 * slot it drops holds a row), then with apply each table's kept slots
 * packed: none changes unless all pass (background.c). */
db_status_t db_renumber_rows(db_t *db, const unsigned char *bytes, size_t size, int apply);
/* The tables' slots made the store's, as a background compaction's maps
 * number them, and the maps gone (a store that follows another's records
 * numbers its rows as they do). */
db_status_t db_store_maps_settle(db_t *db);
int db_table_keep_slots(db_t *db, db_table_t *table, const unsigned char *keep, unsigned long n);
/* Whether a slot keep does not keep holds a row (live.c). */
int db_table_drops_rows(db_table_t *table, const unsigned char *keep, unsigned long n);

/* A member's name in a generation of the store's files (live.c): its own
 * in the first, ".N" after it in the Nth an online compaction made. */
#define DB_LIVE_NAME_BYTES 64
void db_live_generation_name(const char *base, unsigned long generation, char out[DB_LIVE_NAME_BYTES]);
void db_live_name(const db_t *db, const char *base, char out[DB_LIVE_NAME_BYTES]);
unsigned long db_live_generation(const db_t *db);
/* A resident live store's path, and its slots' history (NULL otherwise). */
const char *db_live_path(db_t *db);
struct db_archive **db_live_retained(db_t *db);
struct db_archive **db_live_received(db_t *db);
/* The slots' history (stream.c): kept while a replication slot exists. */
int db_retaining(db_t *db);
db_status_t db_retention_open(db_t *db, int create);
int db_retention_wants(db_t *db, unsigned long serial);
void db_retention_heal(db_t *db, int kind, unsigned long serial, const unsigned char *bytes, size_t size);
db_status_t db_retention_settled(db_t *db);
db_status_t db_retention_sync(db_t *db);
void db_retention_prune(db_t *db, unsigned long serial);
void db_retention_close(db_t *db, int remove);
/* A table's REPLICA IDENTITY (logical.c): 'd' its primary key, 'f' whole
 * rows, 'n' nothing, 'i' a unique index's columns (its name into index,
 * 128 bytes, when given); the key's columns into columns, *count their
 * number. */
int db_replica_identity(db_t *db, const db_table_t *t, size_t *columns, size_t *count, char *index);
db_status_t db_replica_identity_set(db_stmt_t *s, db_table_t *t);
db_status_t db_replica_identity_check(db_t *db, const db_table_t *t, int deleting);
int db_replica_identity_need(db_stmt_t *s);
db_status_t db_replica_identity_follow(db_stmt_t *s);
/* db_recover_with_key's: up to a time (UTC seconds and microseconds) or a
 * serial; pass, when given, opens files sealed under another store's keys
 * (with their key file in the archive). */
db_status_t db_recover_to(db_t *db, const char *archive, const void *pass, size_t pass_size, int has_time,
                          unsigned long seconds, unsigned long micros, unsigned long target_serial, int inclusive,
                          unsigned long *applied);
/* The archive's copy of the store's key file again (after db_rekey). */
void db_archive_keys_changed(db_t *db);
/* Named time zones (zones.c). */
typedef struct db_zone db_zone_t;
const db_zone_t *db_zone_find(db_t *db, const char *name, size_t size);
const db_zone_t *db_zone_find_lenient(db_t *db, const char *name, size_t size);
int db_abbreviation_minutes(const char *text, size_t size, int *minutes);
int db_zone_name_text(db_t *db, const char *text, size_t size, int *minutes, const db_zone_t **named);
const char *db_zone_name(const db_zone_t *z);
const char *db_zone_abbreviation(const db_zone_t *z, double utc);
int db_pg_zone(db_t *db, const char *text, size_t size, int *minutes, const db_zone_t **named);
int db_pg_zone_hours(const char *text, size_t size, int *minutes);
const char *db_zone_abbreviation_of(db_t *db, const db_value_t *v, char *buffer);
const char *db_zone_abbreviation_local(db_t *db, const db_value_t *local, int zone, char *buffer);
long db_zone_utc_offset(const db_zone_t *z, double utc);
long db_zone_local_offset(const db_zone_t *z, double local);
void db_zones_close(db_t *db);
db_status_t db_set_time_zone(db_t *db, const char *name, int minutes);
int db_zone_minutes_at(db_t *db, const db_zone_t *z, const db_value_t *v);
int db_zone_minutes_for(db_t *db, const db_zone_t *z, const db_value_t *local);
int db_session_minutes_at(db_t *db, const db_value_t *v);
int db_session_minutes_for(db_t *db, const db_value_t *local);
/* Row locks (concurrency.c). */
const void *db_row_holder(db_t *db, const db_table_t *t, size_t position, int mode);
db_status_t db_row_lock(db_t *db, const db_table_t *t, size_t position, int mode, int wait, int *skipped);
db_status_t db_key_share(db_t *db, const db_table_t *t, size_t position, int keep);
void db_marks_truncate(db_t *db, size_t count);
void db_marks_forget(db_t *db, const void *owner, ds_vec_t *marks);
/* Serializable snapshot isolation (ssi.c). */
typedef struct db_ssi_xact db_ssi_xact_t;
#define DB_SSI_PRIMARY 1UL             /* A key list: the INTEGER primary key's. */
int db_ssi_wanted(const db_t *db);
db_status_t db_ssi_begin(db_t *db, int pending);
void db_ssi_end(db_t *db, int committed);
void db_ssi_settle(db_t *db);
void db_ssi_abort(db_t *db, db_ssi_xact_t *x);
void db_ssi_close(db_t *db);
int db_ssi_others(const db_t *db);
int db_ssi_table(const db_table_t *t);
unsigned long db_ssi_list(const size_t *columns, size_t count);
void db_ssi_read_table(db_t *db, const db_table_t *t);
void db_ssi_read_key(db_t *db, const db_table_t *t, unsigned long list, unsigned long hash);
void db_ssi_read_primary(db_t *db, const db_table_t *t, const db_value_t *value);
void db_ssi_writes(db_t *db, size_t mark);
db_status_t db_ssi_precommit(db_t *db);
db_status_t db_ssi_doomed(db_t *db);
const char *db_isolation_name(int level);
/* A session's temporary tables leave the catalog with it (db.c). */
void db_drop_temporary(db_t *db, unsigned long temp_id);
/* Statistics and the join order (analyze.c). */
db_status_t db_analyze_table(db_t *db, db_table_t *t, int automatic);
db_status_t db_analyze(db_t *db, char **names, size_t count);
void db_stats_free(db_t *db, db_table_t *t);
const db_table_stats_t *db_table_statistics(db_t *db, db_table_t *t);
db_status_t db_stats_rows(db_t *db, db_table_t *view);
db_status_t db_reorder_joins(db_stmt_t *s);
/* EXPLAIN (COSTS): each base table's engine, rows and cost after the plan. */
db_status_t db_plan_costs(db_stmt_t *s);
double db_column_share(db_t *db, const db_column_stats_t *cs, db_op_t op, const db_expr_t *value);
double db_filter_share(db_t *db, const db_column_stats_t *cs, db_op_t op, const db_expr_t *value,
                       const db_stmt_t *bound);
int db_vector_graph_cheaper(const db_stmt_t *s, const db_index_t *graph, const db_index_t *probe, size_t window);
/* The statement's vectors read from text (vector.c), freed. */
void db_vector_texts_free(db_stmt_t *s);
unsigned long db_sketch_hash(const db_value_t *value);
/* A value's 64-bit sort key (spill.c): type DB_DOUBLE keys DOUBLEs, any
 * other INTEGER, BIGINT and DECIMAL of scale 0 in one space; 0 when the
 * value has none. */
int db_wide_key(const db_value_t *v, int type, unsigned long *out);

#endif
