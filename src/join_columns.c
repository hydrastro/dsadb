#include "internal.h"
#include <stdio.h>

/* Visible output order is independent of the physical slots needed by
 * qualified references. FULL JOIN adds one coalesced slot per named key. */
static db_status_t append_table(db_stmt_t *s, ds_vec_t *out, db_table_t *table,
                                size_t start, const unsigned char *used)
{
    db_visible_column_t v;
    size_t i;
    v.merged = 0;
    for (i = 0; i < ds_vec_size(&table->columns); i++) {
        if (used && used[i]) continue;
        v.column = (db_column_t *)ds_vec_at(&table->columns, i);
        if (db_hidden_column(v.column)) continue;
        v.slot = start + i;
        if (ds_vec_push(out, &v) != DS_OK) return db_alloc_error(s->db);
    }
    return DB_OK;
}

db_status_t db_visible_start(db_stmt_t *s)
{
    return append_table(s, &s->visible, s->table, 0, NULL);
}

/* PostgreSQL's 42702 for a name twice in the joined input: a reference
 * (side NULL) or a USING or NATURAL column of the left or right side. */
static db_status_t ambiguous(db_stmt_t *s, const char *name, const char *side, size_t offset)
{
    char message[128];
    if (side) sprintf(message, "common column name \"%.60s\" appears more than once in %s table", name, side);
    else sprintf(message, "column reference \"%.60s\" is ambiguous", name);
    return db_fail_state(s->db, "42702", DB_TYPE, offset, message);
}

static db_status_t find_visible(db_stmt_t *s, const char *name, size_t offset,
                                db_visible_column_t **found, const char *side)
{
    db_visible_column_t *v;
    size_t i;
    *found = NULL;
    for (i = 0; i < ds_vec_size(&s->visible); i++) {
        v = (db_visible_column_t *)ds_vec_at(&s->visible, i);
        if (strcmp(v->column->name, name) != 0) continue;
        if (*found) return ambiguous(s, name, side, offset);
        *found = v;
    }
    return *found ? DB_OK : db_fail(s->db, DB_NOT_FOUND, offset, "unknown column in joined input");
}

/* A column qualified by a join's USING alias: 1 found, 0 no such alias. */
int db_using_lookup(db_stmt_t *s, db_expr_t *expr, db_status_t *status)
{
    db_join_t *join;
    db_using_column_t *item;
    size_t i;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (!join->using_alias || strcmp(join->using_alias, expr->qualifier)) continue;
        for (item = join->using_columns; item; item = item->next)
            if (item->column && !strcmp(item->name, expr->name)) {
                expr->index = item->slot;
                expr->value.type = item->column->type;
                expr->collation = item->column->type == DB_TEXT ? item->column->collation : 0;
                *status = DB_OK;
                return 1;
            }
        *status = db_fail(s->db, DB_NOT_FOUND, expr->offset, "unknown join column");
        return 1;
    }
    return 0;
}

db_status_t db_visible_lookup(db_stmt_t *s, db_expr_t *expr)
{
    db_visible_column_t *v;
    db_status_t status;
    status = find_visible(s, expr->name, expr->offset, &v, NULL);
    if (status == DB_OK) {
        expr->index = v->slot;
        expr->value.type = v->column->type;
        expr->collation = v->column->type == DB_TEXT ? v->column->collation : 0;
        expr->vector_text = v->column->type == DB_TEXT && v->column->vector_text;
    }
    return status;
}

static size_t right_column(db_join_t *join, const char *name)
{
    db_column_t *column;
    size_t i;
    for (i = 0; i < join->width; i++) {
        column = (db_column_t *)ds_vec_at(&join->table->columns, i);
        if (strcmp(column->name, name) == 0) return i;
    }
    return DB_NONE;
}

static db_status_t merge_column(db_stmt_t *s, db_join_t *join, ds_vec_t *out,
                                unsigned char *used, size_t right, size_t offset)
{
    db_visible_column_t *left, merged;
    db_column_t *column;
    size_t slot;
    db_status_t status;
    if (right == DB_NONE) return db_fail(s->db, DB_NOT_FOUND, offset, "USING column absent from right input");
    if (used[right]) return db_fail(s->db, DB_TYPE, offset, "duplicate USING column");
    column = (db_column_t *)ds_vec_at(&join->table->columns, right);
    for (slot = right + 1; slot < join->width; slot++)
        if (!strcmp(((db_column_t *)ds_vec_at(&join->table->columns, slot))->name, column->name))
            return ambiguous(s, column->name, "right", offset);
    status = find_visible(s, column->name, offset, &left, "left");
    if (status != DB_OK) return status;
    if (!db_comparable_types(left->column->type, column->type))
        return db_fail(s->db, DB_TYPE, offset, "incompatible types in named join columns");
    used[right] = 1;
    if (join->kind == JOIN_SEMI || join->kind == JOIN_ANTI) {
        status = db_join_add_key(s, join, left->slot, right, 0, DB_NONE, DB_NULL,
                                 left->column->collation ? left->column->collation : column->collation);
        if (status == DB_OK && db_mixed_exact_approx(left->column->type, column->type))
            db_join_key_approx(join, left->slot, right);
        return status;
    }
    merged = *left;
    left->merged = 1;
    slot = DB_NONE;
    if (join->kind == JOIN_FULL || left->column->type != column->type) {
        slot = s->input_width++;
        merged.slot = slot;
        if (column->type > left->column->type) merged.column = column;
    } else if (join->kind == JOIN_RIGHT) {
        merged.slot = join->start + right;
        merged.column = column;
    }
    status = db_join_add_key(s, join, left->slot, right, 0, slot, merged.column->type,
                             left->column->collation ? left->column->collation : column->collation);
    if (status != DB_OK) return status;
    if (db_mixed_exact_approx(left->column->type, column->type)) db_join_key_approx(join, left->slot, right);
    return ds_vec_push(out, &merged) == DS_OK ? DB_OK : db_alloc_error(s->db);
}

db_status_t db_visible_join(db_stmt_t *s, db_join_t *join)
{
    unsigned char used[DB_MAX_COLUMNS];
    db_visible_column_t *v;
    db_using_column_t *item;
    ds_vec_t out;
    db_status_t status;
    size_t i, right;
    if (!join->natural && !join->using_columns)
        return append_table(s, &s->visible, join->table, join->start, NULL);
    memset(used, 0, sizeof(used));
    ds_vec_init(&out, sizeof(*v), &s->db->context);
    status = DB_OK;
    if (join->natural) {
        for (i = 0; i < ds_vec_size(&s->visible) && status == DB_OK; i++) {
            v = (db_visible_column_t *)ds_vec_at(&s->visible, i);
            right = right_column(join, v->column->name);
            if (right != DB_NONE) status = merge_column(s, join, &out, used, right, 0);
        }
    } else {
        for (item = join->using_columns; item && status == DB_OK; item = item->next) {
            status = merge_column(s, join, &out, used, right_column(join, item->name), item->offset);
            if (status != DB_OK || join->kind == JOIN_SEMI || join->kind == JOIN_ANTI) continue;
            /* The merged column is the one just added: the alias names it. */
            v = (db_visible_column_t *)ds_vec_back(&out);
            item->slot = v->slot;
            item->column = v->column;
        }
    }
    if (join->kind == JOIN_SEMI || join->kind == JOIN_ANTI) {
        ds_vec_destroy(&out);
        return status;
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->visible); i++) {
        v = (db_visible_column_t *)ds_vec_at(&s->visible, i);
        if (!v->merged && ds_vec_push(&out, v) != DS_OK) status = db_alloc_error(s->db);
    }
    if (status == DB_OK) status = append_table(s, &out, join->table, join->start, used);
    if (status == DB_OK) {
        ds_vec_destroy(&s->visible);
        s->visible = out;
    } else ds_vec_destroy(&out);
    return status;
}
