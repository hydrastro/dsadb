/* System-versioned tables (SQL:2011 T180). A versioned table holds its
 * current rows; the rows that UPDATE and DELETE replace go, with their row
 * end set to the transaction's time, to a hidden table named
 * name$history with the same columns. The row start and row end columns
 * are generated columns whose texts are ROW START and ROW END. */
#include "internal.h"
#include <string.h>

#define HISTORY_SUFFIX "$history"

int db_history_name(const char *name)
{
    size_t n, k;
    n = strlen(name);
    k = sizeof(HISTORY_SUFFIX) - 1;
    return n > k && !strcmp(name + n - k, HISTORY_SUFFIX);
}

int db_history_table_name(char *out, const char *name)
{
    if (strlen(name) > DB_MAX_VERSIONED_NAME) return 0;
    strcpy(out, name);
    strcat(out, HISTORY_SUFFIX);
    return 1;
}

int db_versioned(const db_table_t *t, size_t *start, size_t *end)
{
    const db_generated_t *g;
    size_t i;
    int found;
    found = 0;
    if (!t) return 0;
    for (i = 0; i < ds_vec_size(&t->generated); i++) {
        g = (const db_generated_t *)ds_vec_at((ds_vec_t *)&t->generated, i);
        if (!g->text) continue;
        if (!strcmp(g->text, "ROW START")) {
            if (start) *start = g->column;
            found |= 1;
        } else if (!strcmp(g->text, "ROW END")) {
            if (end) *end = g->column;
            found |= 2;
        }
    }
    return found == 3;
}

db_table_t *db_history_table(db_t *db, const db_table_t *t)
{
    char name[DB_MAX_VERSIONED_NAME + sizeof(HISTORY_SUFFIX)];
    const char *key;
    db_table_t **found;
    if (!db_history_table_name(name, t->name)) return NULL;
    key = name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

db_status_t db_version_time(db_t *db)
{
    db_status_t status;
    if (db->version_time_set) return DB_OK;
    status = db_read_clock(db, &db->version_time);
    if (status == DB_OK) db->version_time_set = 1;
    return status;
}

/* The highest value of a TIMESTAMP(precision): a current row's row end. */
void db_version_end(unsigned int precision, db_value_t *out)
{
    static const long quantum[] = {1000000, 100000, 10000, 1000, 100, 10, 1};
    memset(out, 0, sizeof(*out));
    out->type = DB_TIMESTAMP;
    out->u.temporal.day = DB_LAST_DAY;
    out->u.temporal.second = 86399;
    out->u.temporal.microsecond = 1000000 - quantum[precision > 6 ? 6 : precision];
}

/* A row start or row end column's expression: the transaction's time, or
 * the highest timestamp of the column's precision. */
db_expr_t *db_row_version_node(db_stmt_t *s, int end, unsigned int precision, size_t offset)
{
    db_expr_t *expr;
    expr = (db_expr_t *)db_arena_alloc(s, sizeof(*expr));
    if (!expr) return NULL;
    s->nodes++;
    expr->offset = offset;
    if (end) {
        expr->op = OP_LITERAL;
        db_version_end(precision, &expr->value);
    } else {
        expr->op = OP_ROW_START;
        expr->value.type = DB_TIMESTAMP;
    }
    return expr;
}

/* After a statement: the rows its UPDATE and DELETE entries from `mark`
 * replaced in versioned tables become history rows ending at the
 * transaction's time, unless they began at it (a version that never
 * existed outside the transaction). A row that began later is an error. */
db_status_t db_version_history(db_t *db, size_t mark)
{
    db_change_t *e;
    db_edit_t *edit;
    db_table_t *t, *history;
    db_value_t *row, end;
    const db_column_t *col;
    ds_vec_t rows;
    size_t i, j, k, n, width, start_column, end_column;
    db_status_t status;
    int cmp;
    status = DB_OK;
    n = ds_vec_size(&db->journal);
    for (i = mark; status == DB_OK && i < n; i++) {
        e = (db_change_t *)ds_vec_at(&db->journal, i);
        t = e->table;
        if ((e->kind != ST_UPDATE && e->kind != ST_DELETE) || !db_versioned(t, &start_column, &end_column))
            continue;
        /* Each table once, at its first such entry. */
        for (j = mark; j < i; j++) {
            db_change_t *f;
            f = (db_change_t *)ds_vec_at(&db->journal, j);
            if (f->table == t && (f->kind == ST_UPDATE || f->kind == ST_DELETE)) break;
        }
        if (j < i) continue;
        history = db_history_table(db, t);
        if (!history) return db_fail(db, DB_CORRUPT, 0, "a system-versioned table has no history table");
        status = db_version_time(db);
        if (status != DB_OK) break;
        width = ds_vec_size(&t->columns);
        col = (const db_column_t *)ds_vec_at(&t->columns, end_column);
        end.type = DB_TIMESTAMP;
        end.u.temporal = db->version_time;
        status = db_temporal_precision(db, &end, col->precision, 0);
        if (status != DB_OK) break;
        ds_vec_init(&rows, sizeof(db_value_t *), &db->context);
        for (j = i; status == DB_OK && j < n; j++) {
            e = (db_change_t *)ds_vec_at(&db->journal, j);
            if (e->table != t || (e->kind != ST_UPDATE && e->kind != ST_DELETE)) continue;
            for (k = 0; status == DB_OK && k < ds_vec_size(&e->items); k++) {
                size_t c;
                edit = (db_edit_t *)ds_vec_at(&e->items, k);
                cmp = db_compare_values(&edit->before[start_column], &end);
                if (cmp > 0) {
                    status = db_fail(db, DB_RANGE, 0, "invalid row version: the row changed after this transaction's time");
                    break;
                }
                if (!cmp) continue;
                row = (db_value_t *)db_calloc(db, width, sizeof(*row));
                if (!row) { status = db_alloc_error(db); break; }
                for (c = 0; status == DB_OK && c < width; c++)
                    status = db_copy_cell(db, (db_column_t *)ds_vec_at(&history->columns, c),
                                          c == end_column ? &end : &edit->before[c], &row[c]);
                if (status == DB_OK && ds_vec_push(&rows, &row) != DS_OK) status = db_alloc_error(db);
                if (status != DB_OK) db_row_destroy(db, row, width);
            }
        }
        if (status == DB_OK) status = db_publish_rows(db, history, &rows);
        for (k = 0; k < ds_vec_size(&rows); k++) db_row_destroy(db, *(db_value_t **)ds_vec_at(&rows, k), width);
        ds_vec_destroy(&rows);
    }
    return status;
}
