#ifndef DSADB_JSONB_H
#define DSADB_JSONB_H

#include "internal.h"

/* jsonb.c: binary documents. JSON parsed once into a form navigated
 * without parsing it again: an object's members found by a binary search
 * of their keys, an array's elements by their position, any value's
 * extent from its first bytes. The form is versioned (its first byte) and
 * canonical: a document has one encoding, which db_jsonb_check accepts
 * and no other bytes, so equal documents are equal bytes and a document
 * read back from disk or the network is checked before it is trusted. */

#define DB_JSONB_VERSION 1
/* Containers nested deeper are refused, as JSON text's are. */
#define DB_JSONB_MAX_DEPTH 128

typedef enum db_jsonb_kind {
    DB_JSONB_NULL, DB_JSONB_FALSE, DB_JSONB_TRUE, DB_JSONB_NUMBER, DB_JSONB_STRING, DB_JSONB_ARRAY,
    DB_JSONB_OBJECT
} db_jsonb_kind_t;

/* A value inside a checked document: its first byte and its bytes. */
typedef struct db_jsonb {
    const unsigned char *at;
    size_t size;
} db_jsonb_t;

/* JSON text (RFC 8259) as a new document in *out (db_alloc'd, *size
 * bytes). DB_FORMAT for text that is no JSON, with the byte where it
 * fails in *error_at; DB_RANGE for a document over 4 GB. Whitespace goes;
 * numbers keep their spelling; of members of one key the last is kept, in
 * its place. */
db_status_t db_jsonb_encode(db_t *db, const char *text, size_t n, unsigned char **out, size_t *size,
                            size_t *error_at);
/* 1 if doc is a document's one encoding, else 0. Reads no byte past size. */
int db_jsonb_check(const unsigned char *doc, size_t size);
/* A checked document's value. */
void db_jsonb_root(const unsigned char *doc, size_t size, db_jsonb_t *out);
db_jsonb_kind_t db_jsonb_kind(const db_jsonb_t *v);
/* An array's elements or an object's members; 0 for any other value. */
size_t db_jsonb_count(const db_jsonb_t *v);
/* An array's element i: 1, or 0 past its end or for no array. */
int db_jsonb_element(const db_jsonb_t *array, size_t i, db_jsonb_t *out);
/* An object's member of key (n bytes, UTF-8): 1, or 0. */
int db_jsonb_member(const db_jsonb_t *object, const char *key, size_t n, db_jsonb_t *out);
/* An object's member i in its document order, its key and value: 1, or 0. */
int db_jsonb_member_at(const db_jsonb_t *object, size_t i, db_text_t *key, db_jsonb_t *value);
/* The same in key order: a shorter key first, keys of one length bytewise
 * (PostgreSQL's jsonb order). */
int db_jsonb_member_sorted(const db_jsonb_t *object, size_t i, db_text_t *key, db_jsonb_t *value);
/* A string's bytes or a number's spelling: 1, or 0 for another value. */
int db_jsonb_scalar(const db_jsonb_t *v, db_text_t *out);
/* The value as JSON text, strings escaped only where JSON must be: in
 * DB_JSONB_TEXT_DOCUMENT form compact, members in document order and
 * numbers as spelled; in DB_JSONB_TEXT_SQL form as PostgreSQL prints
 * jsonb (members in key order, ", " and ": " between, numbers as its
 * numeric prints them: 1e2 as 100, 1.50 as 1.50). Writes at most room
 * bytes of it to out (which may be NULL) and returns its whole length. */
enum { DB_JSONB_TEXT_DOCUMENT, DB_JSONB_TEXT_SQL };
size_t db_jsonb_text(const db_jsonb_t *v, int form, char *out, size_t room);
/* PostgreSQL's jsonb order: null, strings (bytewise), numbers (by value),
 * false, true, arrays (the longer greater, else element by element), then
 * objects (the more members greater, else key and value by value in key
 * order); but an empty array, as a document, below every scalar, as
 * PostgreSQL's is. Negative, 0 or positive. */
int db_jsonb_compare(const db_jsonb_t *a, const db_jsonb_t *b);
/* A hash that values equal under db_jsonb_compare share. */
unsigned long db_jsonb_hash(const db_jsonb_t *v);
/* PostgreSQL's a @> b: 1 or 0. */
int db_jsonb_contains(const db_jsonb_t *a, const db_jsonb_t *b);
/* JSONB's operators and functions (jsonb_sql.c): argument types, results,
 * and untyped strings' types where documents or paths go. */
db_status_t db_jsonb_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out);
db_status_t db_jsonb_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                              db_value_t *out);
/* json[b]_populate_record and dsadb_populate_field (OP_POPULATE and
 * OP_POPULATE_FIELD): their types and values. */
db_status_t db_json_populate_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out);
db_status_t db_json_populate(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out);
/* What argument k of op takes: DB_JSONB, DB_ARRAY + DB_TEXT (a path), or
 * DB_NULL (anything else, left as it is). */
int db_jsonb_argument(int op, size_t k);
/* jsonb_agg's array or jsonb_object_agg's object, built from its inputs
 * in order: SQL values as to_jsonb writes them, or pair documents whose
 * members are added (a later key replaces an earlier one). json_agg's
 * and json_object_agg's are json text, in PostgreSQL's layout, of values
 * and of the pairs' "key" : value texts (OP_JSON_PAIR). The finished
 * value is db_alloc'd. */
typedef struct db_jsonb_builder {
    db_t *db;
    char *data;
    size_t size, room;
    int failed, first, object;
    /* A composite value's type, whose fields name its members (to_jsonb
     * of a value of a composite type); NULL: f1, f2, ... */
    const struct db_table *shape;
    /* json text, not a document: written as built, in PostgreSQL's json
     * layout (jsonb_sql.c); pretty, the top level's members or elements
     * a line each (row_to_json and array_to_json's pretty). */
    int json, pretty;
    /* The values added are of type json: written as the JSON they are. */
    int verbatim;
    /* A json value that was no JSON (22P02). */
    int invalid;
} db_jsonb_builder_t;
/* kind: AGG_JSONB_AGG, AGG_JSONB_OBJECT_AGG, AGG_JSON_AGG or AGG_JSON_OBJECT_AGG. */
void db_jsonb_builder_start(db_t *db, db_jsonb_builder_t *b, int kind);
void db_jsonb_builder_add(db_jsonb_builder_t *b, const db_value_t *v);
void db_jsonb_builder_drop(db_jsonb_builder_t *b);
db_status_t db_jsonb_builder_finish(db_jsonb_builder_t *b, db_value_t *out);

/* jsonpath.c: PostgreSQL's jsonpath, over documents in place. The ops
 * OP_JSONB_PATH_*: target, path (TEXT), [vars (an object), [silent]];
 * @? and @@ are silent. out: BOOLEAN or NULL, or JSONB for the queries. */
db_status_t db_jsonpath_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                 db_value_t *out);
/* What a row a path answers true for (@?, or @@ when match) holds in a
 * JSONB index (jsonb_index.c): one of the clauses, each of whose terms is
 * an object member's path ('p') or a scalar's path and value ('v'),
 * hashed as the index hashes them. 0 when nothing narrows the rows. */
#define DB_JSONPATH_CLAUSES 8
#define DB_JSONPATH_TERMS 16
typedef struct db_jsonpath_term {
    int tag;
    unsigned long path, value;
} db_jsonpath_term_t;
typedef struct db_jsonpath_clauses {
    size_t count, terms[DB_JSONPATH_CLAUSES];
    db_jsonpath_term_t term[DB_JSONPATH_CLAUSES][DB_JSONPATH_TERMS];
} db_jsonpath_clauses_t;
int db_jsonpath_index_terms(db_t *db, const db_value_t *path, int match, db_jsonpath_clauses_t *out);
/* The index's path hashes (jsonb_index.c): the root's, and one key on. */
#define DB_JSON_PATH_ROOT 2166136261UL
unsigned long db_json_path_hash(unsigned long path, const db_text_t *key);

/* JSONB values (db_value_t of DB_JSONB, the document in u.basic.text). */
/* Text as a new JSONB value (db_alloc'd: db_value_release frees it):
 * PostgreSQL's 22P02 for text that is no JSON, at offset. */
db_status_t db_jsonb_value(db_t *db, const char *text, size_t n, size_t offset, db_value_t *out);
/* A JSONB value's document. */
void db_jsonb_of(const db_value_t *v, db_jsonb_t *out);
/* A JSONB value as text in a form (db_jsonb_text). */
size_t db_jsonb_value_text(const db_value_t *v, int form, char *out, size_t room);

#endif
