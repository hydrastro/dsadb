#ifndef DB_INTERNAL_H
#define DB_INTERNAL_H

#include "db.h"
#include <dsa/core/allocators.h>
#include <dsa/structures/vec.h>
#include <dsa/structures/swiss_map.h>
#include <dsa/structures/rh_map.h>
#include <limits.h>
#include <string.h>
#include <stdlib.h>

#if LONG_MAX < 2147483647L || LONG_MIN >= (-2147483647L)
#error "dsadb requires long to represent the full signed 32-bit SQL INTEGER range"
#endif

#define DB_NONE ((size_t)-1)
#define DB_MAX_COLUMNS 64
#define DB_UNKNOWN 4

typedef struct db_value {
    db_type_t type;
    long integer;
    db_text_t text;
} db_value_t;

typedef struct db_column {
    char *name;
    db_type_t type;
    int not_null;
    int primary;
} db_column_t;

typedef struct db_table {
    char *name;
    ds_vec_t columns;
    ds_vec_t rows;                 /* db_value_t*; rows own copied texts. */
    size_t holes;                  /* Deleted row slots keep physical ordinals stable. */
    size_t plan_refs;
    int detached;
    size_t primary;
    ds_rh_map_t index;             /* unsigned long -> size_t row position */
} db_table_t;

typedef struct db_chunk {
    ds_arena_t arena;
    struct db_chunk *next;
} db_chunk_t;

typedef enum db_op {
    OP_LITERAL, OP_COLUMN, OP_PARAM,
    OP_NEG, OP_POS, OP_NOT, OP_IS_NULL, OP_IS_NOT_NULL,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE, OP_AND, OP_OR
} db_op_t;

typedef struct db_expr {
    db_op_t op;
    struct db_expr *left;
    struct db_expr *right;
    db_value_t value;
    char *name;
    size_t index;
    size_t offset;
} db_expr_t;

typedef struct db_instruction {
    db_op_t op;
    db_value_t value;
    size_t index;
    size_t offset;
} db_instruction_t;

typedef struct db_program {
    ds_vec_t code;
    int type;
} db_program_t;

typedef struct db_projection {
    db_expr_t *expr;
    char *name;
    db_program_t *program;
} db_projection_t;

typedef struct db_parameter {
    int bound;
    db_value_t value;
} db_parameter_t;

typedef struct db_target {
    char *name;
    size_t column;
    size_t offset;
} db_target_t;

typedef enum db_kind {
    ST_CREATE, ST_INSERT, ST_SELECT, ST_UPDATE, ST_DELETE, ST_BEGIN, ST_COMMIT, ST_ROLLBACK,
    ST_SAVEPOINT, ST_ROLLBACK_TO, ST_RELEASE, ST_CHECKPOINT
} db_kind_t;

typedef struct db_edit {
    size_t position;
    db_value_t *before, *after;
} db_edit_t;

typedef struct db_change {
    db_kind_t kind;
    db_table_t *table;
    size_t first, count;
    ds_vec_t items;                 /* db_edit_t for UPDATE/DELETE, row pointers for live INSERT */
} db_change_t;

typedef struct db_savepoint {
    char name[64];
    size_t change_count;
} db_savepoint_t;
typedef enum db_state { ST_READY, ST_RUNNING, ST_DONE, ST_FAILED } db_state_t;

struct db {
    db_config_t config;
    ds_context_t context;
    ds_swiss_map_t catalog;
    ds_vec_t journal;               /* Undo in reverse, encode forward at commit. */
    ds_vec_t savepoints;
    struct db_live *live;
    int transaction;
    int uncertain;
    size_t used;
    size_t peak;
    size_t statements;
    size_t readers;
    db_status_t allocation_error;
    db_error_t error;
};

struct db_stmt {
    db_t *db;
    db_kind_t kind;
    db_state_t state;
    db_chunk_t *chunks;
    ds_vec_t columns;              /* db_column_t, CREATE only */
    ds_vec_t projections;          /* db_projection_t */
    ds_vec_t write_exprs;         /* db_expr_t*, row-major */
    ds_vec_t programs;             /* db_program_t*, owns code vectors */
    ds_vec_t parameters;           /* db_parameter_t */
    char *savepoint_name;
    char *table_name;
    db_table_t *table;
    db_expr_t *where;
    db_program_t *predicate;
    db_expr_t *lookup;
    char *plan;
    ds_vec_t targets;       /* Named targets, in VALUES order. */
    size_t insert_width;
    size_t nodes;
    size_t limit;
    size_t offset;
    size_t position;
    size_t matched;
    size_t emitted;
    size_t changes;
    size_t point_row;
    int star;
    int explain_only;
    int read_guard;
    int cancelled;
    db_value_t *stack;
    db_vector_t *vectors;
    db_batch_t batch;
};

db_status_t db_check_assignments(db_stmt_t *stmt);
db_status_t db_mutate(db_stmt_t *stmt, db_change_t *change);
db_status_t db_apply_edits(db_t *db, db_change_t *change, int reverse);
void db_release_change(db_t *db, db_change_t *change, int keep_after);
db_status_t db_copy_cell(db_t *db, const db_column_t *column,
                         const db_value_t *source, db_value_t *target);
db_status_t db_control(db_stmt_t *stmt);
db_status_t db_finish_transaction(db_t *db);
void db_undo_to(db_t *db, size_t count);
db_status_t db_live_commit(db_t *db);
void db_live_close(db_t *db);
db_status_t db_check_usable(db_t *db);
void db_clear_error(db_t *db);
db_status_t db_fail(db_t *db, db_status_t code, size_t offset, const char *text);
db_status_t db_alloc_error(db_t *db);
void *db_alloc(db_t *db, size_t size);
void *db_calloc(db_t *db, size_t count, size_t size);
void db_free(db_t *db, void *pointer);
char *db_copy(db_t *db, const char *text, size_t size);
void db_memory_init(db_t *db);
void *db_arena_alloc(db_stmt_t *stmt, size_t size);
char *db_arena_copy(db_stmt_t *stmt, const char *text, size_t size);

db_status_t db_parse(db_stmt_t *stmt, const char *sql, size_t size);
db_status_t db_compile(db_stmt_t *stmt);
db_status_t db_check_program(db_stmt_t *stmt, db_program_t *program, int bound);
db_status_t db_eval(db_stmt_t *stmt, const db_program_t *program,
                     const db_value_t *row, db_value_t *out);
db_status_t db_apply(db_t *db, db_op_t op, const db_value_t *a,
                      const db_value_t *b, size_t offset, db_value_t *out);
void db_value_clear(db_value_t *value);
void db_value_release(db_t *db, db_value_t *value);
db_status_t db_create_table(db_t *db, const char *name, const db_column_t *columns,
                            size_t width, db_table_t **out);
void db_row_destroy(db_t *db, db_value_t *row, size_t width);
void db_table_destroy(db_t *db, db_table_t *table);

#endif
