#ifndef DSA_DB_ARROW_H
#define DSA_DB_ARROW_H

#include "db.h"
#include <limits.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Results as Arrow, through its C data interface and C stream interface
 * (https://arrow.apache.org/docs/format/CDataInterface.html), where long
 * has 64 bits: the structs as Arrow's abi.h defines them, unless it came
 * first. db_arrow_stream reads the executed statement's rows into a
 * stream of struct arrays of chunk_rows rows each (0: 65,536); the
 * statement stays open until the stream is released, and the arrays
 * outlive both. Types: INTEGER int32, BIGINT int64, BOOLEAN bool, DOUBLE
 * float64, DECIMAL(p, s) decimal128(p, s), TEXT and TIME WITH TIME ZONE
 * utf8, BINARY binary, DATE date32, TIME time64[us], TIMESTAMP
 * timestamp[us], WITH TIME ZONE timestamp[us, UTC], INTERVAL DAY TO
 * SECOND duration[us], YEAR TO MONTH and PostgreSQL's INTERVAL
 * month_day_nano, collections list, no type null. The values go in as the
 * engine holds them, numbers and datetimes without text between. */
#if LONG_MAX > 2147483647L && INT_MAX == 2147483647
#define DB_ARROW 1
#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE
#define ARROW_FLAG_DICTIONARY_ORDERED 1
#define ARROW_FLAG_NULLABLE 2
#define ARROW_FLAG_MAP_KEYS_SORTED 4
struct ArrowSchema {
    const char *format;
    const char *name;
    const char *metadata;
    long flags;
    long n_children;
    struct ArrowSchema **children;
    struct ArrowSchema *dictionary;
    void (*release)(struct ArrowSchema *);
    void *private_data;
};
struct ArrowArray {
    long length;
    long null_count;
    long offset;
    long n_buffers;
    long n_children;
    const void **buffers;
    struct ArrowArray **children;
    struct ArrowArray *dictionary;
    void (*release)(struct ArrowArray *);
    void *private_data;
};
#endif
#ifndef ARROW_C_STREAM_INTERFACE
#define ARROW_C_STREAM_INTERFACE
struct ArrowArrayStream {
    int (*get_schema)(struct ArrowArrayStream *, struct ArrowSchema *out);
    int (*get_next)(struct ArrowArrayStream *, struct ArrowArray *out);
    const char *(*get_last_error)(struct ArrowArrayStream *);
    void (*release)(struct ArrowArrayStream *);
    void *private_data;
};
#endif
db_status_t db_arrow_stream(db_stmt_t *stmt, size_t chunk_rows, struct ArrowArrayStream *out);
/* An Arrow stream of struct arrays into a table, every row or none (one
 * transaction, or a savepoint inside one): into the columns its fields
 * name, as an INSERT that names them does, or into a table made of its
 * fields with DB_ARROW_CREATE. table is an SQL name ("orders",
 * "s.\"Mixed Case\""). Types: bool BOOLEAN; int8, uint8, int16
 * SMALLINT; uint16, int32 INTEGER; uint32, int64 BIGINT; uint64
 * DECIMAL(20, 0); floats DOUBLE PRECISION (finite); strings and their
 * views TEXT; binaries BLOB; decimal32 to decimal256(p, s) DECIMAL(p, s)
 * (38 digits at most); date32, date64 DATE; time32, time64 TIME;
 * timestamp TIMESTAMP, WITH TIME ZONE when it names a zone; duration
 * INTERVAL DAY TO SECOND; interval_months INTERVAL YEAR TO MONTH;
 * interval_day_time and month_day_nano PostgreSQL's INTERVAL; lists of
 * these ARRAY; null TEXT; dictionaries as their values (nanoseconds cut
 * to microseconds). The stream is read to its end and released, whatever
 * the outcome; *rows (when not NULL) is the rows inserted. */
#define DB_ARROW_CREATE 1
db_status_t db_arrow_import(db_t *db, const char *table, struct ArrowArrayStream *stream, int flags,
                            size_t *rows);
#endif

#ifdef __cplusplus
}
#endif
#endif
