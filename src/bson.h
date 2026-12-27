#ifndef DSADB_BSON_H
#define DSADB_BSON_H

#include <stddef.h>

/* BSON (bsonspec.org) and the JSON the Document API keeps (document.c):
 * a BSON document read as JSON text, and JSON text written as BSON.
 *
 * BSON's JSON types are JSON: a double spelled with a point or an
 * exponent (so it reads back a double), int32 and int64 as integers. The
 * others are MongoDB's Extended JSON wrappers: {"$oid": "<24 hex>"},
 * {"$date": "<YYYY-MM-DDTHH:MM:SS.mmmZ>"} (years 0 to 9999; others
 * {"$date": {"$numberLong": "<ms>"}}), {"$numberDecimal": "<text>"},
 * {"$binary": {"base64": "...", "subType": "<2 hex>"}},
 * {"$regularExpression": {"pattern": "...", "options": "..."}},
 * {"$timestamp": {"t": n, "i": n}}, {"$code": "..."}, {"$minKey": 1},
 * {"$maxKey": 1}, and {"$numberDouble": "NaN"} for a double JSON cannot
 * spell. Read back, these (and {"$numberLong": "n"}, {"$numberInt":
 * "n"}) are their BSON types again; an integer is int32 when it fits,
 * int64 when not, and any other number a double. */

typedef struct db_bson_out {
    unsigned char *data;
    size_t used, size;
    int failed;
} db_bson_out_t;

void db_bson_put(db_bson_out_t *out, const void *data, size_t n);
void db_bson_free(db_bson_out_t *out);
/* The JSON of the BSON document of n bytes at doc, appended to out (no
 * NUL); 0 when the BSON is malformed. */
int db_bson_to_json(const unsigned char *doc, size_t n, db_bson_out_t *out);
/* The same of a BSON array (a document keyed "0", "1", ...): [...]. */
int db_bson_array_to_json(const unsigned char *doc, size_t n, db_bson_out_t *out);
/* The BSON document of a JSON object (an array: keyed "0", "1", ...),
 * appended to out; 0 when the text is no such JSON. */
int db_json_to_bson(const char *json, size_t n, db_bson_out_t *out);
/* A new ObjectId: seconds, a number of the process, a counter. */
void db_bson_object_id(unsigned char id[12]);
/* The text of a Decimal128 (16 bytes, little-endian), at most 43 bytes
 * and a NUL; and 16 bytes from text, 0 when it is no such number. */
void db_decimal128_text(const unsigned char *d, char *out);
int db_decimal128_of(const char *text, size_t n, unsigned char *out);

#endif
