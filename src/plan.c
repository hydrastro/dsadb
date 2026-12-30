#include "internal.h"
#include <stdio.h>

/* The view a SELECT reads the base table of in its place (merge_view). */
#define MERGED_VIEW(s) ((s)->rare && (s)->rare->merged_view)

/* A period name: the start or end column (period_part 1 or 2) of the
 * period of a FROM item the qualifier allows. 0 when none has it. */
static int find_period(db_stmt_t *s, db_expr_t *expr, int bind)
{
    size_t source, start;
    db_table_t *table;
    db_join_t *join;
    const char *alias;
    size_t column;
    int found, view;
    found = 0;
    table = s->table;
    alias = s->alias;
    start = 0;
    view = MERGED_VIEW(s);
    for (source = 0; table; source++) {
        /* A view shows no period of its table. */
        if (alias && (!expr->qualifier || !strcmp(expr->qualifier, alias)) && table->period_name &&
            !strcmp(table->period_name, expr->name) && !(view && !expr->base)) {
            found++;
            column = expr->period_part == 1 ? table->period_start : table->period_end;
            if (bind) {
                expr->index = start + column;
                expr->value.type = ((db_column_t *)ds_vec_at(&table->columns, column))->type;
            }
        }
        if (source == ds_vec_size(&s->joins)) break;
        join = (db_join_t *)ds_vec_at(&s->joins, source);
        table = join->table;
        alias = join->hidden ? NULL : join->alias;
        start = join->start;
        view = join->merged_view != NULL;
    }
    return found;
}

/* A parenthesized join's FROM item named qualifier (d transparent,
 * sql.c's nested_join_source): the range of d's columns its columns are,
 * as SELECT * lists the items in the order written. 1 found, 0 not, 2
 * named twice, 3 a join with USING or NATURAL inside, which lists other
 * columns. */
static int transparent_item(const db_derived_t *d, const char *qualifier, size_t *first, size_t *count)
{
    const db_stmt_t *q;
    const db_table_t *table;
    const db_derived_t *inner;
    const db_join_t *join;
    const char *alias;
    size_t offset, w, k, i, n, visible, items, at, size;
    int found, r;
    q = d->query;
    if (!q) return 0;
    if (q->has_named_joins) return 3;
    offset = 0;
    found = 0;
    items = ds_vec_size(&q->joins) + 1;
    for (w = 0; w < items; w++) {
        table = NULL;
        alias = NULL;
        inner = NULL;
        if (q->reordered) {
            if (q->left_written == w) {
                table = q->table;
                alias = q->alias;
                inner = q->left_derived;
            } else
                for (k = 0; k < ds_vec_size(&q->joins); k++) {
                    join = (const db_join_t *)ds_vec_at((ds_vec_t *)&q->joins, k);
                    if (join->hidden || join->written != w) continue;
                    table = join->table;
                    alias = join->alias;
                    inner = join->derived;
                }
        } else if (!w) {
            table = q->table;
            alias = q->alias;
            inner = q->left_derived;
        } else {
            join = (const db_join_t *)ds_vec_at((ds_vec_t *)&q->joins, w - 1);
            if (!join->hidden) {
                table = join->table;
                alias = join->alias;
                inner = join->derived;
            }
        }
        if (!table) continue;
        n = table->star_columns ? table->star_columns : ds_vec_size(&table->columns);
        for (i = visible = 0; i < n; i++)
            if (!db_hidden_column((db_column_t *)ds_vec_at((ds_vec_t *)&table->columns, i))) visible++;
        if (alias && !strcmp(alias, qualifier)) {
            if (found) return 2;
            found = 1;
            *first = offset;
            *count = visible;
        } else if (inner && inner->transparent) {
            r = transparent_item(inner, qualifier, &at, &size);
            if (r == 3) return 3;
            if (r == 2 || (r && found)) return 2;
            if (r) {
                found = 1;
                *first = offset + at;
                *count = size;
            }
        }
        offset += visible;
    }
    return found;
}

static db_status_t bind_column(db_stmt_t *s, db_expr_t *expr)
{
    size_t source, i, start, first, count;
    db_table_t *table;
    db_join_t *join;
    db_column_t *column;
    db_derived_t *derived;
    const char *alias;
    int found, inside, named_inside;
    if (s->kind == ST_INSERT && !s->binding_upsert && !s->binding_row)
        return db_fail(s->db, DB_NOT_FOUND, expr->offset, "column unavailable in VALUES");
    /* Expanded unqualified stars already carry a bound slot and type. */
    if (!expr->name) return DB_OK;
    /* An index's hidden column: the engine's own statements only. */
    if (expr->name[0] == '.' && !s->db->internal_auth && !db_system_column_name(expr->name))
        return db_fail(s->db, DB_NOT_FOUND, expr->offset, "unknown column");
    if (expr->period_part) {
        found = find_period(s, expr, 1);
        return found == 1 ? DB_OK : db_fail(s->db, found ? DB_TYPE : DB_NOT_FOUND, expr->offset,
                                            found ? "ambiguous period" : "unknown period");
    }
    if (s->has_named_joins && !expr->qualifier) return db_visible_lookup(s, expr);
    if (s->has_named_joins) {
        db_status_t status;
        if (db_using_lookup(s, expr, &status)) return status;
    }
    table = s->table;
    alias = s->alias;
    start = 0;
    if (s->binding_upsert && expr->qualifier && !strcmp(expr->qualifier, "excluded")) {
        alias = "excluded";
        start = ds_vec_size(&table->columns);
    }
    found = named_inside = 0;
    derived = s->left_derived;
    join = NULL;
    for (source = 0; table; source++) {
        /* A parenthesized join's items keep their names (transparent_item):
         * the qualified name reads the range of its columns. */
        inside = 0;
        first = 0;
        count = DB_NONE;
        if (expr->qualifier && derived && derived->transparent && (!alias || strcmp(expr->qualifier, alias))) {
            inside = transparent_item(derived, expr->qualifier, &first, &count);
            if (inside == 2) {
                char message[120];
                sprintf(message, "table name \"%.60s\" specified more than once", expr->qualifier);
                return db_fail_state(s->db, "42712", DB_TYPE, expr->offset, message);
            }
            if (inside == 3) {
                named_inside = 1;
                inside = 0;
            }
        }
        if (inside || (alias && (!expr->qualifier || strcmp(expr->qualifier, alias) == 0))) {
            const db_table_t *names;
            size_t slot;
            const size_t *map;
            const char *key;
            /* A merged view's names, each its base column (its condition's
             * own columns, base-marked, are the base table's). */
            names = table;
            map = NULL;
            key = NULL;
            if (!expr->base && !source && MERGED_VIEW(s)) {
                names = s->rare->merged_view;
                map = s->rare->merged_map;
                key = s->rare->merged_key;
            } else if (!expr->base && join && join->merged_view) {
                names = join->merged_view;
                map = join->merged_map;
                key = join->merged_key;
            }
            for (i = 0; i < ds_vec_size(&names->columns); i++) {
                column = (db_column_t *)ds_vec_at((ds_vec_t *)&names->columns, i);
                if (inside && (i < first || i - first >= count)) continue;
                if (strcmp(column->name, expr->name) != 0) continue;
                if (expr->star_column && (size_t)expr->star_column != i + 1) continue;
                if (found) {
                    char message[96];
                    sprintf(message, "column reference \"%.60s\" is ambiguous", expr->name);
                    return db_fail_state(s->db, "42702", DB_TYPE, expr->offset, message);
                }
                slot = i;
                if (map) {
                    /* The user reads the view's column, the view's owner
                     * the base column (the view's query records it). */
                    if (!(s->binding_row && !s->binding_returning) && !s->db->internal_auth)
                        db_require(s, key, column->name, PRIV_SELECT);
                    slot = map[i];
                    column = (db_column_t *)ds_vec_at(&table->columns, slot);
                }
                found = 1;
                expr->index = start + slot;
                expr->value.type = column->type;
                expr->collation = column->type == DB_TEXT ? column->collation : 0;
                expr->labels = column->type != DB_TEXT ? NULL : column->labels ? column->labels :
                               column->domain ? db_enum_labels(s->db, column->domain) : NULL;
                if (expr->labels && !column->labels) {
                    /* ALTER TYPE replaces the domain: prepare again. */
                    db_table_t **domain;
                    const char *key;
                    key = column->domain;
                    domain = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
                    if (domain) {
                        if (ds_vec_push(&s->definitions, domain) != DS_OK) return db_alloc_error(s->db);
                        (*domain)->plan_refs++;
                    }
                }
                /* ARRAY_MAX_CARDINALITY reads the declared maximum. */
                if (db_is_collection(column->type)) expr->value.u.cast.cardinality = column->cardinality;
            }
        }
        if (source == ds_vec_size(&s->joins) || (s->join_scope && source == s->join_scope)) break;
        join = (db_join_t *)ds_vec_at(&s->joins, source);
        table = join->table;
        alias = join->hidden ? NULL : join->alias;
        derived = join->hidden ? NULL : join->derived;
        start = join->start;
    }
    if (!found && named_inside)
        return db_fail_state(s->db, "0A000", DB_TYPE, expr->offset,
                             "a parenthesized join with USING or NATURAL inside is read through its alias");
    if (!found && !expr->qualifier) {
        /* PostgreSQL's FROM generate_series(...) s: the alias of a
         * function of one column names its value too. */
        table = s->table;
        alias = s->alias;
        start = 0;
        for (source = 0; table && !found; source++) {
            if (alias && !strcmp(alias, expr->name) && ds_vec_size(&table->columns) == 1 &&
                (!strcmp(((db_column_t *)ds_vec_at(&table->columns, 0))->name, "value") ||
                 !strcmp(((db_column_t *)ds_vec_at(&table->columns, 0))->name, "unnest"))) {
                column = (db_column_t *)ds_vec_at(&table->columns, 0);
                found = 1;
                expr->index = start;
                expr->value.type = column->type;
            }
            if (source == ds_vec_size(&s->joins) || (s->join_scope && source == s->join_scope)) break;
            join = (db_join_t *)ds_vec_at(&s->joins, source);
            table = join->table;
            alias = join->hidden ? NULL : join->alias;
            start = join->start;
        }
    }
    if (!found && !strcmp(expr->name, "tableoid")) {
        /* PostgreSQL's system column: the oid of the relation the rows
         * come from, the FROM item the qualifier names or the first. */
        table = s->table;
        alias = s->alias;
        for (source = 0; table; source++) {
            if (!expr->qualifier || (alias && !strcmp(expr->qualifier, alias))) {
                expr->op = OP_LITERAL;
                expr->name = NULL;
                expr->value.type = DB_INTEGER;
                expr->value.u.basic.integer = db_pg_table_oid(s->db, table);
                return DB_OK;
            }
            if (source == ds_vec_size(&s->joins)) break;
            join = (db_join_t *)ds_vec_at(&s->joins, source);
            table = join->table;
            alias = join->hidden ? NULL : join->alias;
        }
    }
    return found ? DB_OK : db_fail(s->db, DB_NOT_FOUND, expr->offset, "unknown column");
}

/* The FROM item an unbound column reference reads, as bind_column finds
 * it (0 the first, k its k-th join); DB_NONE when no item or more than one
 * has the column. */
static size_t column_source(const db_stmt_t *s, const db_expr_t *expr)
{
    const db_table_t *table;
    const db_join_t *join;
    const char *alias;
    size_t source, i, found;
    if (expr->op != OP_COLUMN || !expr->name || expr->period_part) return DB_NONE;
    found = DB_NONE;
    table = s->table;
    alias = s->alias;
    for (source = 0; table; source++) {
        if (alias && (!expr->qualifier || !strcmp(expr->qualifier, alias))) {
            for (i = 0; i < ds_vec_size((ds_vec_t *)&table->columns); i++) {
                if (strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)&table->columns, i))->name, expr->name)) continue;
                if (found != DB_NONE) return DB_NONE;
                found = source;
            }
        }
        if (source == ds_vec_size((ds_vec_t *)&s->joins)) break;
        join = (const db_join_t *)ds_vec_at((ds_vec_t *)&s->joins, source);
        table = join->table;
        alias = join->hidden ? NULL : join->alias;
    }
    return found;
}

static db_status_t bind_row_id(db_stmt_t *s, db_expr_t *expr)
{
    size_t i;
    db_join_t *join;
    if (!s->table || (s->kind == ST_INSERT && !s->binding_upsert && !s->binding_row))
        return db_fail(s->db, DB_NOT_FOUND, expr->offset, "ROW_ID requires a stored input row");
    expr->value.type = DB_BIGINT;
    if (!expr->qualifier) {
        for (i = 0; i < ds_vec_size(&s->joins); i++) {
            join = (db_join_t *)ds_vec_at(&s->joins, i);
            if (join->table && !join->hidden)
                return db_fail(s->db, DB_TYPE, expr->offset, "qualify ROW_ID in a join");
        }
    }
    if (!expr->qualifier || !strcmp(expr->qualifier, s->alias)) {
        if (s->series || s->info || s->left_derived)
            return db_fail(s->db, DB_TYPE, expr->offset, "source has no stored ROW_ID");
        expr->index = 0;
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (!join->table || (s->join_scope && i >= s->join_scope)) break;
        if (!join->hidden && !strcmp(expr->qualifier, join->alias)) {
            if (join->info || join->derived)
                return db_fail(s->db, DB_TYPE, expr->offset, "source has no stored ROW_ID");
            expr->index = i + 1;
            return DB_OK;
        }
    }
    return db_fail(s->db, DB_NOT_FOUND, expr->offset, "unknown ROW_ID source");
}

static int same_json_options(const db_value_t *a, const db_value_t *b)
{
    return a->type == b->type && a->zone == b->zone &&
           a->u.cast.precision == b->u.cast.precision && a->u.cast.scale == b->u.cast.scale &&
           a->u.cast.smallint == b->u.cast.smallint && a->u.cast.fixed_char == b->u.cast.fixed_char &&
           a->u.cast.char_limit == b->u.cast.char_limit;
}

/* Two subqueries in expressions of one query that are the same: of one
 * kind, written alike but for the spaces between their words. */
static int same_subquery(const db_derived_t *a, const db_derived_t *b)
{
    const char *x, *y, *xe, *ye;
    char quote;
    if (a == b) return 1;
    if (!a->text || !b->text || a->kind != b->kind || a->comparison != b->comparison ||
        a->row_width != b->row_width || a->field != b->field || a->correlated != b->correlated)
        return 0;
    x = a->text;
    y = b->text;
    xe = x + a->text_size;
    ye = y + b->text_size;
    quote = 0;
    for (;;) {
        if (!quote) {
            /* A run of spaces is one space. */
            int sx, sy;
            for (sx = 0; x < xe && (*x == ' ' || *x == '\t' || *x == '\n' || *x == '\r'); x++) sx = 1;
            for (sy = 0; y < ye && (*y == ' ' || *y == '\t' || *y == '\n' || *y == '\r'); y++) sy = 1;
            if (sx != sy && x < xe && y < ye) return 0;
        }
        if (x == xe || y == ye) return x == xe && y == ye;
        if (*x != *y) return 0;
        if (quote && *x == quote) quote = 0;
        else if (!quote && (*x == '\'' || *x == '"')) quote = *x;
        x++;
        y++;
    }
}

static int matches_code(db_program_t *outer, size_t pos, db_program_t *part)
{
    size_t i;
    db_instruction_t *x, *y;
    if (ds_vec_size(&part->code) > ds_vec_size(&outer->code) - pos) return 0;
    for (i = 0; i < ds_vec_size(&part->code); i++) {
        x = (db_instruction_t *)ds_vec_at(&outer->code, pos + i);
        y = (db_instruction_t *)ds_vec_at(&part->code, i);
        if (x->op != y->op || x->index != y->index) return 0;
        if (x->op == OP_ROW_ID && x->value.u.basic.integer != y->value.u.basic.integer) return 0;
        if ((x->op == OP_ROW_ANY || x->op == OP_ROW_ALL) &&
            (x->value.u.row_test.width != y->value.u.row_test.width ||
             x->value.u.row_test.comparison != y->value.u.row_test.comparison)) return 0;
        if ((x->op == OP_ROW_COMPARE || x->op == OP_ANY_VALUES || x->op == OP_ALL_VALUES || x->op == OP_TIMESTAMPADD || x->op == OP_TIMESTAMPDIFF ||
             x->op == OP_ANY_ARRAY || x->op == OP_ALL_ARRAY ||
             x->op == OP_COLLATE || x->op == OP_DATEDIFF ||
             (x->op >= OP_LIKE_REGEX && x->op <= OP_SAMPLE) || x->op == OP_TRIM || x->op == OP_LTRIM ||
             x->op == OP_NORMALIZE || x->op == OP_IS_NORMALIZED || x->op == OP_PERIOD_PREDICATE ||
             x->op == OP_RTRIM || x->op == OP_POSITION || x->op == OP_SUBSTRING || x->op == OP_OVERLAY) &&
            x->value.u.basic.integer != y->value.u.basic.integer) return 0;
        if (DB_JSON_OP(x->op) && !same_json_options(&x->value, &y->value)) return 0;
        if (x->op == OP_SUBQUERY && !same_subquery(x->value.u.query, y->value.u.query)) return 0;
        /* Call sites have their own bodies: compare the functions. */
        if (x->op == OP_CALL && x->value.u.call != y->value.u.call &&
            strcmp(x->value.u.call->name, y->value.u.call->name)) return 0;
        if (x->op == OP_DOMAIN && strcmp(x->value.u.rules->domain_name, y->value.u.rules->domain_name)) return 0;
        if (x->op == OP_CLOCK && x->value.type != y->value.type) return 0;
        if ((x->op == OP_CAST || x->op == OP_TRY_CAST) && (x->value.type != y->value.type ||
            x->value.u.cast.precision != y->value.u.cast.precision ||
            x->value.u.cast.scale != y->value.u.cast.scale ||
            x->value.u.cast.smallint != y->value.u.cast.smallint ||
            x->value.u.cast.fixed_char != y->value.u.cast.fixed_char ||
            x->value.u.cast.style != y->value.u.cast.style || x->value.u.cast.pg_type != y->value.u.cast.pg_type ||
            x->value.u.cast.char_limit != y->value.u.cast.char_limit)) return 0;
        if (x->op == OP_LITERAL && (x->value.type != y->value.type ||
            (x->value.type == DB_DECIMAL && x->value.u.num.scale != y->value.u.num.scale) ||
            db_compare_values(&x->value, &y->value) != 0)) return 0;
    }
    return 1;
}

static int same_program(db_program_t *a, db_program_t *b)
{
    if (!a || !b) return a == b;
    return ds_vec_size(&a->code) == ds_vec_size(&b->code) && matches_code(a, 0, b);
}

static db_status_t program_new(db_stmt_t *s, db_expr_t *expr, db_program_t **out,
                               int allow_aggregates, size_t depth);

static db_status_t bind_predicate(db_stmt_t *s, db_expr_t *expr, db_program_t **out,
                                  int aggregates, size_t depth);

/* Sort keys, separator or fraction, and record space for sorted groups. */
static db_status_t bind_ordered(db_stmt_t *s, db_expr_t *expr, db_aggregate_t *agg, size_t depth)
{
    db_ordered_t *o;
    db_window_key_t *key;
    size_t n, i;
    db_status_t status;
    for (n = 0, key = expr->value.u.order; key; key = key->next) n++;
    o = (db_ordered_t *)db_arena_alloc(s, sizeof(*o));
    if (!o) return db_alloc_error(s->db);
    if (n) {
        o->keys = (db_program_t **)db_arena_alloc(s, n * sizeof(*o->keys));
        o->descending = (unsigned char *)db_arena_alloc(s, n);
        o->nulls_first = (unsigned char *)db_arena_alloc(s, n);
        if (!o->keys || !o->descending || !o->nulls_first) return db_alloc_error(s->db);
    }
    for (i = 0, key = expr->value.u.order; key; key = key->next, i++) {
        status = program_new(s, key->expr, &o->keys[i], 0, depth + 1);
        if (status != DB_OK) return status;
        o->descending[i] = (unsigned char)key->descending;
        o->nulls_first[i] = (unsigned char)key->nulls_first;
    }
    o->count = n;
    status = program_new(s, expr->left->next, &o->extra, 0, depth + 1);
    if (status != DB_OK) return status;
    if (agg->kind == AGG_LISTAGG && o->extra->type != DB_TEXT && o->extra->type != DB_NULL &&
        o->extra->type != DB_UNKNOWN)
        return db_fail(s->db, DB_TYPE, expr->offset, "LISTAGG separator must be character");
    if ((agg->kind == AGG_PERCENTILE_CONT || agg->kind == AGG_PERCENTILE_DISC) &&
        !db_is_numeric(o->extra->type) && o->extra->type != DB_NULL && o->extra->type != DB_UNKNOWN)
        return db_fail(s->db, DB_TYPE, expr->offset, "percentile fraction must be numeric");
    /* A fraction is a direct argument: one value for the whole group. */
    for (i = 0; agg->kind != AGG_LISTAGG && i < ds_vec_size(&o->extra->code); i++) {
        db_op_t op;
        op = ((db_instruction_t *)ds_vec_at(&o->extra->code, i))->op;
        if (op == OP_COLUMN || op == OP_ROW_ID || op == OP_AGG || op == OP_GROUP || op == OP_SUBQUERY ||
            op == OP_WINDOW || op == OP_SLOT)
            return db_fail(s->db, DB_TYPE, expr->offset, "percentile fraction cannot read the group's rows");
    }
    if (DB_HYPOTHETICAL(agg->kind)) {
        /* The hypothetical row's values: one per key, as the key's type. */
        db_expr_t *arg;
        size_t j;
        o->direct = (db_program_t **)db_arena_alloc(s, n * sizeof(*o->direct));
        if (!o->direct) return db_alloc_error(s->db);
        for (i = 0, arg = expr->left->next->next; i < n; i++, arg = arg->next) {
            int type;
            status = program_new(s, arg, &o->direct[i], 0, depth + 1);
            if (status != DB_OK) return status;
            type = o->keys[i]->type;
            if (!db_unify_types(&type, o->direct[i]->type))
                return db_fail(s->db, DB_TYPE, arg->offset, "hypothetical argument and sort key types differ");
            for (j = 0; j < ds_vec_size(&o->direct[i]->code); j++) {
                db_op_t op;
                op = ((db_instruction_t *)ds_vec_at(&o->direct[i]->code, j))->op;
                if (op == OP_COLUMN || op == OP_ROW_ID || op == OP_AGG || op == OP_GROUP || op == OP_SUBQUERY ||
                    op == OP_WINDOW || op == OP_SLOT)
                    return db_fail(s->db, DB_TYPE, arg->offset, "hypothetical arguments cannot read the group's rows");
            }
        }
    }
    if (s->ordered_width > DB_MAX_COLUMNS * 4)
        return db_fail(s->db, DB_LIMIT, expr->offset, "too many ordered aggregate keys");
    o->distinct = expr->distinct;
    o->extra_offset = s->ordered_width;
    s->ordered_width += n + 1;
    agg->ordered = o;
    agg->distinct = 0;
    s->has_ordered = 1;
    return DB_OK;
}

static db_table_t *instruction_shape(db_stmt_t *s, const db_instruction_t *ins);

static db_status_t bind_aggregate(db_stmt_t *s, db_expr_t *expr, size_t depth)
{
    db_aggregate_t aggregate, *other;
    size_t i;
    db_status_t status;
    aggregate.average_offset = 0;
    aggregate.kind = expr->aggregate;
    aggregate.precision = (unsigned int)s->db->settings[DB_SETTING_HLL_PRECISION];
    aggregate.distinct = expr->distinct && (aggregate.kind == AGG_COUNT_IF || aggregate.kind == AGG_COUNT || aggregate.kind == AGG_SUM ||
                        DB_AVERAGE_STATE(aggregate.kind) || aggregate.kind == AGG_BIT_XOR);
    aggregate.seen = NULL;
    aggregate.distinct_run = NULL;
    aggregate.argument = NULL;
    aggregate.filter = NULL;
    aggregate.ordered = NULL;
    aggregate.fast = 0;
    aggregate.fast_column = 0;
    aggregate.edge_index = NULL;
    aggregate.shape = NULL;
    aggregate.argument_tree = expr->left;
    if (expr->left) {
        status = program_new(s, expr->left, &aggregate.argument, 0, depth + 1);
        if (status != DB_OK) return status;
        /* jsonb_agg's and json_agg's composite values: their row type's names. */
        if (DB_DOCUMENT_ARRAY_AGG(aggregate.kind)) aggregate.shape = db_program_shape(s, aggregate.argument);
    }
    status = bind_predicate(s, expr->right, &aggregate.filter, 0, depth + 1);
    if (status != DB_OK) return status;
    if (DB_ORDERED_AGGREGATE(aggregate.kind)) {
        status = bind_ordered(s, expr, &aggregate, depth);
        if (status != DB_OK) return status;
        /* Never shared: equal arguments may still differ in their keys. */
        if (ds_vec_push(&s->aggregates, &aggregate) != DS_OK) return db_alloc_error(s->db);
        expr->index = ds_vec_size(&s->aggregates) - 1;
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        other = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (aggregate.kind == other->kind && aggregate.distinct == other->distinct &&
            same_program(aggregate.argument, other->argument) &&
            same_program(aggregate.filter, other->filter)) break;
    }
    if (i == ds_vec_size(&s->aggregates) && ds_vec_push(&s->aggregates, &aggregate) != DS_OK)
        return db_alloc_error(s->db);
    expr->index = i;
    return DB_OK;
}

/* Expressions address a flat joined tuple. Synthetic USING slots are
 * populated from their source keys, which db_join_add_key also marks. */
static void mark_page_column(db_stmt_t *s, size_t slot)
{
    size_t i;
    db_join_t *join;
    if (slot < s->left_width) {
        if (s->table && s->table->disk) s->page_columns[slot] = 1;
        return;
    }
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->table && join->table->disk && slot >= join->start &&
            slot - join->start < join->width) {
            join->page_columns[slot - join->start] = 1;
            return;
        }
    }
}

/* Phase-two window programs read absorbed operands from the buffered tuple. */
static db_program_t *window_input_program(db_stmt_t *s, size_t slot)
{
    size_t i;
    db_window_input_t *input;
    for (i = 0; i < ds_vec_size(&s->window_inputs); i++) {
        input = (db_window_input_t *)ds_vec_at(&s->window_inputs, i);
        if (input->slot == slot) return input->program;
    }
    return NULL;
}

/* An expression subquery cannot bind this name itself: record it as an
 * outer reference. Equal spellings share one slot. */
/* A sequence function holds a plan reference to its sequence. */
static db_status_t bind_sequence(db_stmt_t *s, db_expr_t *expr)
{
    db_table_t **found;
    const char *name;
    name = expr->name;
    found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &name);
    if (!found || !(*found)->sequence) {
        /* PostgreSQL's name of an identity column's sequence. */
        db_table_t *identity;
        identity = db_identity_sequence(s->db, name);
        if (identity) {
            if (ds_vec_push(&s->sequences, &identity) != DS_OK) return db_alloc_error(s->db);
            identity->plan_refs++;
            expr->value.u.relation = identity;
            db_require(s, identity->name, NULL, PRIV_UPDATE);
            return DB_OK;
        }
    }
    if (!found) return db_fail(s->db, DB_NOT_FOUND, expr->offset, "unknown sequence");
    if (!(*found)->sequence) return db_fail(s->db, DB_TYPE, expr->offset, "not a sequence");
    if (ds_vec_push(&s->sequences, found) != DS_OK) return db_alloc_error(s->db);
    (*found)->plan_refs++;
    expr->value.u.relation = *found;
    db_require(s, (*found)->name, NULL, PRIV_USAGE);
    return DB_OK;
}

/* The catalog key of a FROM item a column was read from: a base table
 * or a view; NULL for anything else (derived tables, information_schema,
 * transition tables, series). */
static const char *source_key(db_stmt_t *s, db_table_t *table, db_derived_t *derived)
{
    db_table_t **found;
    const char *key;
    if (derived) return derived->view_key;
    if (!table || !table->name) return NULL;
    key = table->name;
    found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    return found && *found == table ? key : NULL;
}

/* A column a statement reads needs SELECT on it (12.1); through a view
 * that a change names, on the view, whose owner needs it of the base. */
static void require_column(db_stmt_t *s, const db_expr_t *expr)
{
    db_join_t *join;
    db_table_t *table;
    db_derived_t *derived;
    const char *key, *name;
    size_t i, slot, start;
    /* A row the statement binds for itself (CHECK, generation, WITH CHECK
     * OPTION) reads nothing for the user; RETURNING does. */
    if ((s->binding_row && !s->binding_returning) || s->db->internal_auth || s->info || s->series) return;
    slot = expr->index;
    if (MERGED_VIEW(s) && slot < s->left_width) return;    /* bind_column required the view's column. */
    table = s->table;
    derived = s->left_derived;
    start = 0;
    if (slot >= s->left_width) {
        table = NULL;
        for (i = 0; i < ds_vec_size(&s->joins); i++) {
            join = (db_join_t *)ds_vec_at(&s->joins, i);
            if (slot >= join->start && slot < join->start + join->width) {
                if (join->merged_view) return;  /* bind_column required the view's column. */
                table = join->info ? NULL : join->table;
                derived = join->derived;
                start = join->start;
                break;
            }
        }
    }
    if (!table || slot - start >= ds_vec_size(&table->columns)) return;
    key = source_key(s, table, derived);
    if (!key) return;
    name = ((db_column_t *)ds_vec_at(&table->columns, slot - start))->name;
    if (start == 0 && s->view_name && s->kind != ST_SELECT) {
        db_require(s, s->view_name, NULL, PRIV_SELECT);
        db_require_as(s, key, name, PRIV_SELECT, s->view_name);
        return;
    }
    db_require(s, key, name, PRIV_SELECT);
}

/* What changing the target needs: INSERT or UPDATE on each column it
 * writes, DELETE on it. A change through a view needs it on the view, and
 * the view's owner needs it on the base table. */
static void require_change(db_stmt_t *s, int privilege)
{
    db_target_t *target;
    db_upsert_set_t *a;
    db_column_t *columns;
    const char *key;
    size_t i, width;
    key = s->table_name;
    if (!key || !s->table || !source_key(s, s->table, NULL)) return;
    if (s->view_name) {
        db_require(s, s->view_name, NULL, privilege);
        db_require_as(s, key, NULL, privilege, s->view_name);
        for (a = s->upsert; a; a = a->next) db_require(s, s->view_name, NULL, PRIV_UPDATE);
        return;
    }
    if (privilege == PRIV_DELETE) {
        db_require(s, key, NULL, PRIV_DELETE);
        return;
    }
    width = ds_vec_size(&s->table->columns);
    columns = (db_column_t *)ds_vec_data(&s->table->columns);
    if (s->default_values) db_require(s, key, NULL, privilege);
    else if (!ds_vec_size(&s->targets))
        for (i = 0; i < width; i++) db_require(s, key, columns[i].name, privilege);
    for (i = 0; !s->default_values && i < ds_vec_size(&s->targets); i++) {
        target = (db_target_t *)ds_vec_at(&s->targets, i);
        if (target->column < width) db_require(s, key, columns[target->column].name, privilege);
    }
    for (a = s->upsert; a; a = a->next) db_require(s, key, a->target, PRIV_UPDATE);
}

static db_status_t outer_reference(db_stmt_t *s, db_expr_t *expr)
{
    db_outer_ref_t ref, *other;
    size_t i;
    for (i = 0; i < ds_vec_size(&s->outer_refs); i++) {
        other = (db_outer_ref_t *)ds_vec_at(&s->outer_refs, i);
        if (strcmp(other->name, expr->name) || other->period_part != expr->period_part) continue;
        if ((other->qualifier == NULL) != (expr->qualifier == NULL)) continue;
        if (other->qualifier && strcmp(other->qualifier, expr->qualifier)) continue;
        break;
    }
    if (i == ds_vec_size(&s->outer_refs)) {
        if (i == DB_MAX_COLUMNS)
            return db_fail(s->db, DB_LIMIT, expr->offset, "too many outer references");
        memset(&ref, 0, sizeof(ref));
        ref.name = expr->name;
        ref.qualifier = expr->qualifier;
        ref.offset = expr->offset;
        ref.period_part = expr->period_part;
        ref.type = DB_UNKNOWN;
        if (ds_vec_push(&s->outer_refs, &ref) != DS_OK) return db_alloc_error(s->db);
    }
    db_clear_error(s->db);
    expr->op = OP_OUTER;
    expr->index = i;
    db_value_clear(&expr->value);
    return DB_OK;
}

/* In an SQL-invoked function's body a name no column binds may be one of
 * its parameters, unqualified or qualified by the function's name. Inner
 * queries reach them as outer references, so columns shadow parameters. */
static db_status_t function_parameter(db_stmt_t *s, db_expr_t *expr)
{
    size_t i;
    i = s->function_count;
    if (!expr->qualifier || !strcmp(expr->qualifier, db_bare_name(s->function_name)))
        for (i = 0; i < s->function_count; i++)
            if (!strcmp(s->function_names[i], expr->name)) break;
    if (i == s->function_count && expr->name[0] == '$' && !expr->qualifier) {
        /* $n: the n-th parameter (PostgreSQL). */
        const char *c;
        size_t n;
        n = 0;
        for (c = expr->name + 1; *c >= '0' && *c <= '9' && n <= s->function_count; c++) n = n * 10 + (size_t)(*c - '0');
        if (!*c && n >= 1 && n <= s->function_count) i = n - 1;
    }
    if (i == s->function_count && expr->qualifier && s->function_count) {
        /* v.f of a parameter v of a composite type: v's field f, as
         * PostgreSQL reads one (argname.fieldname). */
        db_expr_t *parameter;
        for (i = 0; i < s->function_count; i++)
            if (!strcmp(s->function_names[i], expr->qualifier)) break;
        if (i == s->function_count && expr->qualifier[0] == '$') {
            /* $n.f */
            const char *c;
            size_t n;
            n = 0;
            for (c = expr->qualifier + 1; *c >= '0' && *c <= '9' && n <= s->function_count; c++)
                n = n * 10 + (size_t)(*c - '0');
            if (!*c && n >= 1 && n <= s->function_count) i = n - 1;
        }
        if (i == s->function_count || s->function_types[i].type != DB_RECORD) return DB_NOT_FOUND;
        parameter = (db_expr_t *)db_arena_alloc(s, sizeof(*parameter));
        if (!parameter) return db_alloc_error(s->db);
        parameter->op = OP_PARAM;
        parameter->offset = expr->offset;
        parameter->index = i;
        db_clear_error(s->db);
        expr->op = OP_RECORD_FIELD;
        expr->qualifier = NULL;
        expr->left = parameter;
        expr->index = 1;
        db_value_clear(&expr->value);
        return DB_OK;
    }
    if (i == s->function_count) return DB_NOT_FOUND;
    db_clear_error(s->db);
    expr->op = OP_PARAM;
    expr->index = i;
    db_value_clear(&expr->value);
    return DB_OK;
}

/* In a routine's statement, a name no column or enclosing query binds may
 * be one of its variables or parameters, the innermost first, unqualified
 * or qualified by its block's label, the routine's name or its FOR loop's
 * name. It reads the frame when the statement runs. */
static int variable_named(const db_psm_var_t *v, const char *label, const db_expr_t *expr)
{
    return !strcmp(v->name, expr->name) && (!expr->qualifier || (label[0] && !strcmp(label, expr->qualifier)));
}

static db_expr_t *new_node(db_stmt_t *s, int op, const db_expr_t *like);

/* A variable to read, a value of a routine's frame. */
static void read_variable(db_expr_t *expr, const db_psm_var_t *v)
{
    expr->op = OP_VARIABLE;
    expr->index = v->slot;
    db_value_clear(&expr->value);
    expr->value.u.variable.type = (int)v->type.type;
    expr->value.u.variable.scale = v->type.scale;
    expr->value.u.variable.smallint = (unsigned char)v->type.smallint;
    expr->value.u.variable.pg_type = v->type.pg_type;
}

static db_stmt_rare_t *stmt_rare(db_stmt_t *s);

/* Room on the type stack, made for the nodes the statement had then, for
 * those a rewrite adds as it binds (a record of a row's fields): no
 * program is being typed while one is emitted. */
static db_status_t stack_room(db_stmt_t *s)
{
    if (!s->stack) return DB_OK;
    db_free(s->db, s->stack);
    s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 1, sizeof(db_value_t));
    return s->stack ? DB_OK : db_alloc_error(s->db);
}

/* A record variable alone, as PL/pgSQL reads it: the ROW of its fields,
 * which it keeps (routine.c), of a row type the statement keeps of their
 * names and types. */
static db_status_t record_variable(db_stmt_t *s, db_expr_t *expr, db_psm_t *record)
{
    db_column_t fields[DB_MAX_COLUMNS];
    db_stmt_rare_t *rare;
    db_table_t *shape;
    db_expr_t *field, **tail;
    db_status_t status;
    size_t i;
    db_clear_error(s->db);
    if (record->kind == PSM_VARIABLE) record->flag = 1;
    if (record->column_count > DB_MAX_COLUMNS) return db_fail(s->db, DB_LIMIT, expr->offset, "too many columns");
    tail = &expr->left;
    *tail = NULL;
    for (i = 0; i < record->column_count; i++) {
        field = new_node(s, OP_VARIABLE, expr);
        if (!field) return db_alloc_error(s->db);
        read_variable(field, &record->columns[i]);
        *tail = field;
        tail = &field->next;
        fields[i] = record->columns[i].type;
        fields[i].name = record->columns[i].name;
    }
    rare = stmt_rare(s);
    if (!rare) return db_alloc_error(s->db);
    status = db_make_table(s->db, "record", fields, record->column_count, &shape);
    if (status != DB_OK) return status;
    shape->shape = rare->shapes;
    rare->shapes = shape;
    expr->op = OP_RECORD;
    expr->index = record->column_count;
    expr->name = expr->qualifier = NULL;
    db_value_clear(&expr->value);
    expr->value.u.relation = shape;
    return stack_room(s);
}

static db_status_t routine_variable(db_stmt_t *s, db_expr_t *expr)
{
    const db_psm_var_t *v, *found;
    size_t j;
    found = NULL;
    if (expr->period_part) return DB_NOT_FOUND;
    for (v = s->routine_scope; v && !found; v = v->outer) {
        if (!v->loop) {
            if (variable_named(v, v->label, expr)) found = v;
            continue;
        }
        if (v->loop->kind == PSM_VARIABLE) {
            /* A record's fields, named r.field: those of the row it took;
             * r alone, the ROW of them. */
            char why[160];
            if (!expr->qualifier && !strcmp(expr->name, v->label) && v->loop->columns)
                return record_variable(s, expr, v->loop);
            if (!expr->qualifier && !strcmp(expr->name, v->label)) {
                sprintf(why, "record \"%.60s\" is not assigned yet", v->label);
                return db_fail_state(s->db, "55000", DB_STATE, expr->offset, why);
            }
            if (!expr->qualifier || strcmp(expr->qualifier, v->label)) continue;
            if (!v->loop->columns) {
                sprintf(why, "record \"%.60s\" is not assigned yet", v->label);
                return db_fail_state(s->db, "55000", DB_STATE, expr->offset, why);
            }
            for (j = 0; j < v->loop->column_count && !found; j++)
                if (!strcmp(v->loop->columns[j].name, expr->name)) found = &v->loop->columns[j];
            /* Read: it keeps these columns (routine.c). */
            if (found) { v->loop->flag = 1; break; }
            sprintf(why, "record \"%.60s\" has no field \"%.60s\"", v->label, expr->name);
            return db_fail_state(s->db, "42703", DB_ERROR, expr->offset, why);
        }
        /* A FOR loop's row alone, by the loop's name. */
        if (!expr->qualifier && v->label[0] && !strcmp(expr->name, v->label) && v->loop->columns)
            return record_variable(s, expr, v->loop);
        for (j = 0; j < v->loop->column_count && !found; j++)
            if (variable_named(&v->loop->columns[j], v->label, expr)) found = &v->loop->columns[j];
    }
    if (!found && expr->qualifier) {
        /* v.f of a variable v of a composite type: v's field f. */
        db_expr_t *variable;
        for (v = s->routine_scope; v; v = v->outer)
            if (!v->loop && !strcmp(v->name, expr->qualifier) && v->type.type == DB_RECORD && v->type.domain) break;
        if (!v) return DB_NOT_FOUND;
        variable = (db_expr_t *)db_arena_alloc(s, sizeof(*variable));
        if (!variable) return db_alloc_error(s->db);
        variable->op = OP_COLUMN;
        variable->offset = expr->offset;
        variable->name = expr->qualifier;
        db_clear_error(s->db);
        expr->op = OP_RECORD_FIELD;
        expr->qualifier = NULL;
        expr->left = variable;
        expr->index = 1;
        db_value_clear(&expr->value);
        return DB_OK;
    }
    if (!found) return DB_NOT_FOUND;
    db_clear_error(s->db);
    read_variable(expr, found);
    return DB_OK;
}

/* In a statement that changes a view, a name is one of the view's
 * columns and stands for its base-table expression. The expression is
 * put in place before binding, so the planners see base columns. */
/* FOR SYSTEM_TIME in this statement's FROM: its bounds, read once when the
 * versions are materialized, from no row; dates or timestamps. */
static int pushdown_arm(const db_stmt_t *a, size_t column, size_t *out);

static db_status_t system_time_bounds(db_stmt_t *s)
{
    db_derived_t *d;
    db_program_t *program;
    db_instruction_t *code;
    size_t i, j;
    db_status_t status;
    for (d = s->sources; d; d = d->next) {
        for (i = 0; d->system_time && i < 2; i++) {
            if (!d->system_bounds[i]) continue;
            status = program_new(s, d->system_bounds[i], &program, 0, 0);
            if (status != DB_OK) return status;
            code = (db_instruction_t *)ds_vec_data(&program->code);
            for (j = 0; j < ds_vec_size(&program->code); j++)
                if (code[j].op == OP_COLUMN || code[j].op == OP_ROW_ID || code[j].op == OP_SUBQUERY)
                    return db_fail(s->db, DB_TYPE, code[j].offset, "FOR SYSTEM_TIME bounds cannot read rows");
            if (program->type != DB_NULL && program->type != DB_UNKNOWN && program->type != DB_DATE &&
                program->type != DB_TIMESTAMP && program->type != DB_TIMESTAMP_TZ)
                return db_fail(s->db, DB_TYPE, d->system_bounds[i]->offset, "FOR SYSTEM_TIME bounds are timestamps");
            d->system_programs[i] = program;
        }
        /* SELECT * FROM t UNION ALL SELECT * FROM "t$history": the second
         * arm may find the row ends past the first bound by an index. */
        d->time_arm = NULL;
        if (d->system_time && d->system_time != SYSTEM_TIME_ALL && d->query && d->query->compound &&
            d->query->compound->op == SET_UNION && d->query->compound->right &&
            d->query->compound->right->op == SET_INPUT &&
            pushdown_arm(d->query->compound->right->input, d->system_end, &d->time_column))
            d->time_arm = d->query->compound->right->input;
    }
    return DB_OK;
}

/* FOR PORTION OF names the table's application-time period, whose columns
 * the statement sets itself. */
static db_status_t portion_period(db_stmt_t *s)
{
    db_target_t *target;
    db_table_t *t;
    size_t i;
    t = s->table;
    if (!t->period_name || strcmp(t->period_name, s->portion_name))
        return db_fail(s->db, DB_NOT_FOUND, s->portion_offset, "unknown period");
    for (i = 0; i < ds_vec_size(&s->targets); i++) {
        target = (db_target_t *)ds_vec_at(&s->targets, i);
        if (target->column == t->period_start || target->column == t->period_end)
            return db_fail(s->db, DB_CONSTRAINT, target->offset, "FOR PORTION OF cannot set the period's columns");
    }
    return DB_OK;
}

/* A bound of FOR PORTION OF: read once, from no row, assignable to the
 * period's columns. */
static db_status_t portion_bound(db_stmt_t *s, size_t which)
{
    db_program_t *program;
    db_instruction_t *code;
    db_column_t *col;
    size_t i;
    db_status_t status;
    status = program_new(s, s->portion_bounds[which], &program, 0, 0);
    if (status != DB_OK) return status;
    code = (db_instruction_t *)ds_vec_data(&program->code);
    for (i = 0; i < ds_vec_size(&program->code); i++)
        if (code[i].op == OP_COLUMN || code[i].op == OP_ROW_ID || code[i].op == OP_SUBQUERY)
            return db_fail(s->db, DB_TYPE, code[i].offset, "FOR PORTION OF bounds cannot read rows");
    col = (db_column_t *)ds_vec_at(&s->table->columns, s->table->period_start);
    if (program->type != DB_NULL && program->type != DB_UNKNOWN && !db_can_assign_type(program->type, col->type))
        return db_fail(s->db, DB_TYPE, s->portion_bounds[which]->offset, "FOR PORTION OF bounds have the period's type");
    s->portion_programs[which] = program;
    return DB_OK;
}

static db_status_t view_rewrite(db_stmt_t *s, db_expr_t *e, size_t depth)
{
    db_expr_t *arg, *next;
    db_status_t status;
    size_t i;
    if (!e || e->base) return DB_OK;
    if (depth >= s->db->config.max_expression_depth)
        return db_fail(s->db, DB_LIMIT, e->offset, "expression tree depth limit exceeded");
    if (e->op == OP_ROW_ID) return db_fail(s->db, DB_TYPE, e->offset, "a view has no stored ROW_ID");
    if (e->op == OP_COLUMN && e->name) {
        if (!e->qualifier || !strcmp(e->qualifier, s->target_alias ? s->target_alias : db_bare_name(s->view_name)))
            for (i = 0; i < s->view_count; i++)
                if (!strcmp(s->view_columns[i].name, e->name)) {
                    next = e->next;
                    *e = *s->view_columns[i].expr;
                    e->next = next;
                    return DB_OK;
                }
        return db_fail(s->db, DB_NOT_FOUND, e->offset, "unknown column");
    }
    for (arg = e->left; arg; arg = arg->next) {
        status = view_rewrite(s, arg, depth + 1);
        if (status != DB_OK) return status;
    }
    return view_rewrite(s, e->right, depth + 1);
}

static db_status_t view_statement(db_stmt_t *s)
{
    db_status_t status;
    size_t i;
    status = view_rewrite(s, s->where, 0);
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->write_exprs); i++)
        status = view_rewrite(s, *(db_expr_t **)ds_vec_at(&s->write_exprs, i), 0);
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->projections); i++)
        status = view_rewrite(s, ((db_projection_t *)ds_vec_at(&s->projections, i))->expr, 0);
    return status;
}

/* An enumerated type's labels the operand's values are, or NULL. A
 * column is bound to a copy to find out. */
static const char *operand_labels(db_stmt_t *s, const db_expr_t *expr)
{
    db_expr_t copy;
    db_error_t saved;
    if (expr->op == OP_DOMAIN) return db_enum_labels(s->db, expr->value.u.rules->domain_name);
    if (expr->op != OP_COLUMN || !expr->name || s->kind == ST_INSERT) return NULL;
    copy = *expr;
    saved = s->db->error;
    if (bind_column(s, &copy) != DB_OK) {
        s->db->error = saved;
        return NULL;
    }
    return copy.labels;
}

static size_t labels_size(const char *labels)
{
    const char *at;
    for (at = labels; *at; at += strlen(at) + 1) {}
    return (size_t)(at - labels) + 1;
}

/* OP_ENUM over the value on top: its position among the labels. */
static db_status_t push_enum(db_stmt_t *s, db_program_t *program, const char *labels, size_t offset)
{
    db_instruction_t ins, *last;
    size_t size;
    /* A literal that is no label fails as the statement is prepared. */
    last = ds_vec_size(&program->code) ? (db_instruction_t *)ds_vec_back(&program->code) : NULL;
    if (last && last->op == OP_LITERAL && last->value.type == DB_TEXT &&
        db_enum_position(labels, &last->value.u.basic.text) < 0)
        return db_fail_state(s->db, "22P02", DB_TYPE, last->offset, "invalid input value for enum");
    memset(&ins, 0, sizeof(ins));
    size = labels_size(labels);
    ins.result_type = DB_UNKNOWN;
    ins.op = OP_ENUM;
    ins.index = 1;
    ins.offset = offset;
    ins.value.type = DB_TEXT;
    ins.value.u.basic.text.data = (const char *)db_arena_copy(s, labels, size);
    ins.value.u.basic.text.size = size;
    if (!ins.value.u.basic.text.data) return db_alloc_error(s->db);
    return ds_vec_push(&program->code, &ins) == DS_OK ? DB_OK : db_alloc_error(s->db);
}

static db_status_t emit(db_stmt_t *s, db_program_t *program, db_expr_t *expr,
                        size_t depth, int allow_aggregates);

/* A comparison with a label of an enumerated type: the other operand is a
 * label of the type too, so positions decide (and a string that is no
 * label is 22P02). */
static db_status_t emit_enum_comparison(db_stmt_t *s, db_program_t *program, db_expr_t *expr, const char *left,
                                        const char *right, size_t depth, int allow_aggregates)
{
    db_instruction_t ins;
    db_status_t status;
    const char *labels;
    labels = left ? left : right;
    if (left && right && (labels_size(left) != labels_size(right) || memcmp(left, right, labels_size(left))))
        return db_fail_state(s->db, "42883", DB_TYPE, expr->offset, "labels of different enumerated types");
    status = emit(s, program, expr->left, depth + 1, allow_aggregates);
    if (status == DB_OK && !left) status = push_enum(s, program, labels, expr->offset);
    if (status == DB_OK) status = emit(s, program, expr->right, depth + 1, allow_aggregates);
    if (status == DB_OK && !right) status = push_enum(s, program, labels, expr->offset);
    if (status != DB_OK) return status;
    ins.result_type = DB_UNKNOWN;
    ins.op = expr->op;
    ins.value = expr->value;
    ins.index = expr->index;
    ins.offset = expr->offset;
    return ds_vec_push(&program->code, &ins) == DS_OK ? DB_OK : db_alloc_error(s->db);
}

/* An expression that runs a subquery somewhere. */
static int reads_subquery(const db_expr_t *expr, size_t depth)
{
    const db_expr_t *arg;
    if (!expr || depth > 64) return expr != NULL;
    if (expr->op == OP_SUBQUERY) return 1;
    for (arg = expr->left; arg; arg = arg->next) if (reads_subquery(arg, depth + 1)) return 1;
    return expr->right && reads_subquery(expr->right, depth + 1);
}

/* A constant operand: a literal or a parameter. */
static int constant_operand(const db_expr_t *e)
{
    return e && (e->op == OP_LITERAL || e->op == OP_PARAM);
}

/* Whether evaluating an expression could raise an error: anything but
 * leaves, and comparisons, logic, BETWEEN, IN and LIKE (of a constant
 * pattern) over them. */
static int may_fail(const db_expr_t *e, size_t depth)
{
    const db_expr_t *arg;
    if (!e) return 0;
    if (depth > 64) return 1;
    if (e->op < OP_NEG) return 0;
    if (e->op == OP_LIKE || e->op == OP_ILIKE) {
        if (!e->left || !constant_operand(e->left->next) ||
            (e->left->next->next && !constant_operand(e->left->next->next))) return 1;
    } else if (!(e->op == OP_NOT || (e->op >= OP_IS_NULL && e->op <= OP_IS_NOT_UNKNOWN) ||
                 (e->op >= OP_EQ && e->op <= OP_OR) || e->op == OP_BETWEEN || e->op == OP_BETWEEN_SYMMETRIC ||
                 e->op == OP_IN)) return 1;
    for (arg = e->left; arg; arg = arg->next)
        if (may_fail(arg, depth + 1)) return 1;
    return may_fail(e->right, depth + 1);
}

static db_status_t emit_node(db_stmt_t *s, db_program_t *program, db_expr_t *expr,
                             size_t depth, int allow_aggregates);

static db_status_t emit(db_stmt_t *s, db_program_t *program, db_expr_t *expr,
                        size_t depth, int allow_aggregates)
{
    db_status_t status;
    int left, right;
    if (depth >= s->db->config.max_expression_depth)
        return db_fail(s->db, DB_LIMIT, expr->offset, "expression tree depth limit exceeded");
    if ((expr->op != OP_AND && expr->op != OP_OR) || !expr->left || !expr->right || expr->left->next)
        return emit_node(s, program, expr, depth, allow_aggregates);
    left = reads_subquery(expr->left, 0);
    right = reads_subquery(expr->right, 0);
    /* As PostgreSQL: the left operand first, and the right one only when
     * the left leaves the result open, so x <> 0 AND 10 / x > 1 cannot
     * divide by zero. The connective is marked (index 1) to stop once it
     * is decided (eval_node, integer_node). A right operand that cannot
     * fail is read either way, unmarked, as the fast paths read it. A
     * subquery runs only when the other side leaves the result open: that
     * side first. */
    if (!left && !right && !may_fail(expr->right, 0)) return emit_node(s, program, expr, depth, allow_aggregates);
    program->lazy = 1;
    if (left && !right) {
        db_expr_t *swap;
        swap = expr->left;
        expr->left = expr->right;
        expr->right = swap;
    }
    status = emit_node(s, program, expr, depth, allow_aggregates);
    if (status == DB_OK)
        ((db_instruction_t *)ds_vec_at(&program->code, ds_vec_size(&program->code) - 1))->index = 1;
    return status;
}

/* A column with PostgreSQL catalog subscripts, including through a
 * join or a derived table. Ordinary SQL arrays keep their bounds check. */
static const db_column_t *pg_subscript_column(const db_stmt_t *s, size_t slot)
{
    const db_column_t *c;
    const db_join_t *join;
    size_t i;
    c = NULL;
    if (s->table && slot < ds_vec_size((ds_vec_t *)&s->table->columns))
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&s->table->columns, slot);
    for (i = 0; !c && i < ds_vec_size((ds_vec_t *)&s->joins); i++) {
        join = (const db_join_t *)ds_vec_at((ds_vec_t *)&s->joins, i);
        if (slot >= join->start && slot - join->start < join->width)
            c = (const db_column_t *)ds_vec_at((ds_vec_t *)&join->table->columns, slot - join->start);
    }
    return c && c->pg_subscript ? c : NULL;
}

/* The composite type (its catalog key) of the value an instruction
 * yields, when it is known: a column of one, a cast to one, a field of
 * one that is one. */
static const char *instruction_composite(db_stmt_t *s, const db_instruction_t *ins)
{
    const db_column_t *c;
    if (ins->op == OP_RECORD_CAST || ((ins->op == OP_RECORD || ins->op == OP_POPULATE) && ins->value.u.relation))
        return db_named_row_type(s->db, ins->value.u.relation) ? ins->value.u.relation->name : NULL;
    c = NULL;
    if (ins->op == OP_RECORD_FIELD && ins->value.u.relation)
        c = db_field_at(ins->value.u.relation, (size_t)ins->value.zone);
    else if (ins->op == OP_COLUMN) c = db_slot_column(s, ins->index);
    else if (ins->op == OP_PARAM && s->function_count && ins->index < s->function_count)
        c = &s->function_types[ins->index];
    else if (ins->op == OP_VARIABLE) {
        /* A routine's variable, by its slot. */
        const db_psm_var_t *v;
        for (v = s->routine_scope; v && (v->loop || v->slot != ins->index); v = v->outer) {}
        c = v ? &v->type : NULL;
    }
    else if (ins->op == OP_CALL && ins->value.u.call)
        /* A function's declared result. */
        c = ins->value.u.call->psm ? &ins->value.u.call->result :
            ins->value.u.call->body && ins->value.u.call->body->table &&
            ds_vec_size(&ins->value.u.call->body->table->columns) ?
            (const db_column_t *)ds_vec_at(&ins->value.u.call->body->table->columns, 0) : NULL;
    return c && c->type == DB_RECORD ? c->domain : NULL;
}

/* The fields of the record an instruction yields: its row type's, or
 * those of a FROM item's row or of a record variable's; NULL if not
 * known. */
static db_table_t *instruction_shape(db_stmt_t *s, const db_instruction_t *ins)
{
    const char *key;
    if ((ins->op == OP_RECORD_CAST || ins->op == OP_RECORD || ins->op == OP_POPULATE) && ins->value.u.relation)
        return db_row_shape(s->db, ins->value.u.relation);
    key = instruction_composite(s, ins);
    return key ? db_composite_shape(s->db, key) : NULL;
}

static db_table_t *expr_shape(db_stmt_t *s, const db_expr_t *expr, size_t depth);

db_table_t *db_program_shape(db_stmt_t *s, const db_program_t *program)
{
    if (!program || !ds_vec_size((ds_vec_t *)&program->code)) return NULL;
    return instruction_shape(s, (const db_instruction_t *)ds_vec_back((ds_vec_t *)&program->code));
}

/* The composite type of what expr yields, read before it is emitted: a
 * column is bound to a copy to find out. */
static const char *expr_composite(db_stmt_t *s, const db_expr_t *expr, size_t depth)
{
    const db_column_t *c;
    db_table_t *shape;
    size_t i;
    if (!expr || depth > 32) return NULL;
    if (expr->op == OP_RECORD_CAST || (expr->op == OP_RECORD && expr->value.u.relation))
        return db_named_row_type(s->db, expr->value.u.relation) ? expr->value.u.relation->name : NULL;
    if (expr->op == OP_POPULATE) return expr_composite(s, expr->left, depth + 1);
    if (expr->op == OP_RECORD_FIELD && strcmp(expr->name, "*")) {
        shape = expr_shape(s, expr->left, depth + 1);
        for (i = 0; shape && (c = db_field_next(shape, &i)) != NULL;)
            if (!strcmp(c->name, expr->name)) return c->type == DB_RECORD ? c->domain : NULL;
        return NULL;
    }
    if (expr->op == OP_COLUMN) {
        db_expr_t copy;
        db_error_t saved;
        copy = *expr;
        saved = s->db->error;
        if (expr->name && bind_column(s, &copy) != DB_OK) {
            s->db->error = saved;
            return NULL;
        }
        c = db_slot_column(s, copy.index);
        return c && c->type == DB_RECORD ? c->domain : NULL;
    }
    if (expr->op == OP_PARAM && s->function_count && expr->index < s->function_count)
        return s->function_types[expr->index].type == DB_RECORD ? s->function_types[expr->index].domain : NULL;
    return NULL;
}

/* The fields of the record expr yields, read before it is emitted. */
static db_table_t *expr_shape(db_stmt_t *s, const db_expr_t *expr, size_t depth)
{
    const char *key;
    if (expr && (expr->op == OP_RECORD_CAST || expr->op == OP_RECORD) && expr->value.u.relation)
        return db_row_shape(s->db, expr->value.u.relation);
    if (expr && expr->op == OP_POPULATE && depth <= 32) return expr_shape(s, expr->left, depth + 1);
    key = expr_composite(s, expr, depth);
    return key ? db_composite_shape(s->db, key) : NULL;
}

static db_expr_t *new_node(db_stmt_t *s, int op, const db_expr_t *like);

/* A FROM item named where a value goes (t, or t.* in an expression): its
 * row as a record of its visible columns, PostgreSQL's whole-row
 * reference, of the table's row type when it is a base table. 1 when
 * expr became one. */
static int whole_row(db_stmt_t *s, db_expr_t *expr)
{
    db_table_t *table, **entry;
    db_expr_t *field, **tail;
    const db_column_t *c;
    const char *alias, *name;
    size_t source, i, count, start;
    const db_table_t *view;
    const size_t *map;
    const char *key;
    name = expr->op == OP_STAR ? expr->qualifier : expr->name;
    if (!name) return 0;
    table = s->table;
    alias = s->alias;
    start = 0;
    view = MERGED_VIEW(s) ? s->rare->merged_view : NULL;
    map = view ? s->rare->merged_map : NULL;
    key = view ? s->rare->merged_key : NULL;
    for (source = 0; table; source++) {
        const db_join_t *join;
        if (alias && !strcmp(alias, name)) break;
        if (source == ds_vec_size(&s->joins)) return 0;
        join = (const db_join_t *)ds_vec_at(&s->joins, source);
        table = join->table;
        alias = join->hidden ? NULL : join->alias;
        start = join->start;
        view = join->merged_view;
        map = join->merged_map;
        key = join->merged_key;
    }
    if (!table) return 0;
    if (view) table = (db_table_t *)view;
    tail = &expr->left;
    *tail = NULL;
    for (i = count = 0; i < ds_vec_size(&table->columns); i++) {
        c = (const db_column_t *)ds_vec_at(&table->columns, i);
        if (db_hidden_column(c)) continue;
        /* Each column by its slot, bound already: names may repeat. */
        field = new_node(s, OP_COLUMN, expr);
        if (!field) return -1;
        field->index = start + (map ? map[i] : i);
        if (map) db_require(s, key, c->name, PRIV_SELECT);
        field->value.type = c->type;
        field->collation = c->type == DB_TEXT ? c->collation : 0;
        field->labels = c->type != DB_TEXT ? NULL : c->labels ? c->labels :
                        c->domain ? db_enum_labels(s->db, c->domain) : NULL;
        *tail = field;
        tail = &field->next;
        count++;
    }
    /* Its fields: a base table's row type, else the FROM item's own
     * columns (a query's, a view's), named as it names them. */
    entry = (db_table_t **)ds_rh_map_get(&s->db->catalog, &table->name);
    expr->op = OP_RECORD;
    expr->index = count;
    expr->name = expr->qualifier = NULL;
    db_value_clear(&expr->value);
    expr->value.u.relation = entry && *entry == table && table->sequence ? NULL : table;
    return stack_room(s) == DB_OK ? 1 : -1;
}

/* A composite type a plan reads: replacing or dropping it prepares the
 * plan again. */
static db_status_t hold_composite(db_stmt_t *s, const char *key)
{
    db_table_t **entry;
    size_t i;
    entry = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    if (!entry || !db_is_composite(*entry)) return DB_OK;
    for (i = 0; i < ds_vec_size(&s->definitions); i++)
        if (*(db_table_t **)ds_vec_at(&s->definitions, i) == *entry) return DB_OK;
    if (ds_vec_push(&s->definitions, entry) != DS_OK) return db_alloc_error(s->db);
    (*entry)->plan_refs++;
    return DB_OK;
}

/* A quoted string or a parameter beside a value of a composite type: a
 * record of the type, its text read as record_in reads it (where
 * PostgreSQL takes an unknown literal as the other side's type). */
static db_status_t composite_operand(db_stmt_t *s, db_expr_t **side, const char *key)
{
    db_expr_t *cast, *e;
    db_table_t **entry;
    e = *side;
    if (!key || !(e->op == OP_PARAM || (e->op == OP_LITERAL && e->untyped && e->value.type == DB_TEXT)))
        return DB_OK;
    entry = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    if (!entry || !db_is_composite(*entry)) return DB_OK;
    cast = (db_expr_t *)db_arena_alloc(s, sizeof(*cast));
    if (!cast) return db_alloc_error(s->db);
    cast->op = OP_RECORD_CAST;
    cast->offset = e->offset;
    cast->base = e->base;
    cast->index = 1;
    cast->value.type = DB_RECORD;
    cast->value.u.relation = *entry;
    cast->next = e->next;
    e->next = NULL;
    cast->left = e;
    *side = cast;
    return hold_composite(s, key);
}

static db_status_t composite_operands(db_stmt_t *s, db_expr_t *expr)
{
    db_expr_t **arg;
    const char *key;
    db_status_t status;
    if (expr->op == OP_IN && expr->left && !expr->right) {
        /* x IN ('(1,a)', ?): each item beside x. */
        key = expr_composite(s, expr->left, 0);
        for (arg = &expr->left->next; key && *arg; arg = &(*arg)->next) {
            status = composite_operand(s, arg, key);
            if (status != DB_OK) return status;
        }
        return DB_OK;
    }
    status = composite_operand(s, &expr->left, expr_composite(s, expr->right, 0));
    if (status == DB_OK) status = composite_operand(s, &expr->right, expr_composite(s, expr->left, 0));
    return status;
}

/* (record).name: the field of the record's composite type; (k).x and
 * (k).n of anything else, the record _pg_expandarray returns (ARRAY[x,
 * n] here, expand_projection). */
static db_status_t emit_field(db_stmt_t *s, db_program_t *program, db_expr_t *expr, size_t depth,
                              int allow_aggregates)
{
    db_instruction_t ins;
    const db_column_t *c;
    db_table_t *shape;
    const char *key;
    char message[200];
    size_t i, width, at;
    db_status_t status;
    if (!strcmp(expr->name, "*"))
        return db_fail_state(s->db, "0A000", DB_TYPE, expr->offset, "(record).* is read as a whole select item");
    if (expr->left->op == OP_RECORD && expr->name[0] == 'f' && expr->name[1] >= '1' && expr->name[1] <= '9') {
        /* (ROW (a, b)).f2: the second field, b, as PostgreSQL names an
         * anonymous record's fields. */
        db_expr_t *arg;
        char *end;
        unsigned long n;
        n = strtoul(expr->name + 1, &end, 10);
        for (arg = expr->left->left; arg && !*end && n > 1; arg = arg->next) n--;
        if (arg && !*end && n == 1) return emit(s, program, arg, depth + 1, allow_aggregates);
    }
    status = emit(s, program, expr->left, depth + 1, allow_aggregates);
    if (status != DB_OK) return status;
    key = instruction_composite(s, (const db_instruction_t *)ds_vec_back(&program->code));
    shape = instruction_shape(s, (const db_instruction_t *)ds_vec_back(&program->code));
    if (key && !shape)
        return s->db->error.code ? s->db->error.code : db_fail(s->db, DB_CORRUPT, 0, "unreadable composite type");
    memset(&ins, 0, sizeof(ins));
    ins.result_type = DB_UNKNOWN;
    ins.offset = expr->offset;
    if (!shape) {
        if (!strcmp(expr->name, "x") || !strcmp(expr->name, "n")) {
            ins.op = OP_LITERAL;
            ins.value.type = DB_INTEGER;
            ins.value.u.basic.integer = expr->name[0] == 'x' ? 1 : 2;
            if (ds_vec_push(&program->code, &ins) != DS_OK) return db_alloc_error(s->db);
            memset(&ins.value, 0, sizeof(ins.value));
            ins.op = OP_ELEMENT_AT;
            ins.index = 2;
            return ds_vec_push(&program->code, &ins) == DS_OK ? DB_OK : db_alloc_error(s->db);
        }
        /* Which error it is depends on the operand's type, known once
         * the program is typed (db_record_type): the name waits there. */
        ins.op = OP_RECORD_FIELD;
        ins.index = 1;
        ins.value.u.basic.text.data = expr->name;
        ins.value.u.basic.text.size = strlen(expr->name);
        return ds_vec_push(&program->code, &ins) == DS_OK ? DB_OK : db_alloc_error(s->db);
    }
    width = db_field_count(shape);
    for (i = at = 0; i < width; i++) {
        c = db_field_next(shape, &at);
        if (!strcmp(c->name, expr->name)) break;
    }
    if (i == width) {
        sprintf(message, "column \"%.63s\" not found in data type %.63s", expr->name,
                key ? db_bare_name(key) : "record");
        return db_fail_state(s->db, "42703", DB_NOT_FOUND, expr->offset, message);
    }
    status = key ? hold_composite(s, key) : DB_OK;
    if (status != DB_OK) return status;
    ins.op = OP_RECORD_FIELD;
    ins.index = 1;
    ins.value.type = c->type;
    ins.value.u.relation = shape;
    ins.value.zone = (short)i;
    if (ds_vec_push(&program->code, &ins) != DS_OK) return db_alloc_error(s->db);
    if (c->type == DB_TEXT && c->collation) {
        memset(&ins.value, 0, sizeof(ins.value));
        ins.op = OP_COLLATE;
        ins.index = 1;
        ins.value.u.basic.integer = c->collation;
        if (ds_vec_push(&program->code, &ins) != DS_OK) return db_alloc_error(s->db);
    }
    if (c->type == DB_TEXT && c->domain && db_enum_labels(s->db, c->domain))
        return push_enum(s, program, db_enum_labels(s->db, c->domain), expr->offset);
    return DB_OK;
}

/* An operand of a json or jsonb builder just emitted that is a record of
 * a known row type: as to_json or to_jsonb of it, whose members its fields
 * name (as PostgreSQL's builders name a composite value's). */
static db_status_t named_record(db_stmt_t *s, db_program_t *program, int json)
{
    db_instruction_t ins;
    const db_instruction_t *root;
    db_table_t *shape;
    const char *key;
    db_status_t status;
    root = (const db_instruction_t *)ds_vec_back(&program->code);
    shape = instruction_shape(s, root);
    if (!shape) return DB_OK;
    key = instruction_composite(s, root);
    if (key && (status = hold_composite(s, key)) != DB_OK) return status;
    memset(&ins, 0, sizeof(ins));
    ins.result_type = DB_UNKNOWN;
    ins.op = json ? OP_TO_JSON : OP_TO_JSONB;
    ins.index = 1;
    ins.offset = root->offset;
    ins.value.u.relation = shape;
    return ds_vec_push(&program->code, &ins) == DS_OK ? DB_OK : db_alloc_error(s->db);
}

static db_status_t emit_node(db_stmt_t *s, db_program_t *program, db_expr_t *expr,
                             size_t depth, int allow_aggregates)
{
    db_instruction_t ins;
    db_status_t status;
    size_t first_root, last_root;
    first_root = last_root = DB_NONE;
    if (expr->op == OP_RECORD_FIELD) return emit_field(s, program, expr, depth, allow_aggregates);
    if ((((expr->op >= OP_EQ && expr->op <= OP_GE) || expr->op == OP_DISTINCT || expr->op == OP_NOT_DISTINCT) &&
         expr->left && expr->right && !expr->left->next) || (expr->op == OP_IN && expr->left && !expr->right)) {
        status = composite_operands(s, expr);
        if (status != DB_OK) return status;
    }
    if (((expr->op >= OP_EQ && expr->op <= OP_GE) || expr->op == OP_DISTINCT || expr->op == OP_NOT_DISTINCT) &&
        expr->left && expr->right && !expr->left->next) {
        const char *left, *right;
        left = operand_labels(s, expr->left);
        right = operand_labels(s, expr->right);
        if (left || right) return emit_enum_comparison(s, program, expr, left, right, depth, allow_aggregates);
    }
    if ((expr->op == OP_BETWEEN || expr->op == OP_BETWEEN_SYMMETRIC || expr->op == OP_GREATEST ||
         expr->op == OP_LEAST || expr->op == OP_NULLIF || expr->op == OP_IN || expr->op == OP_ANY_VALUES ||
         expr->op == OP_ALL_VALUES) && expr->left && !expr->right) {
        /* Every operand of the type's when one is: a label each. */
        const char *labels, *own[64];
        db_expr_t *arg;
        size_t n;
        labels = NULL;
        for (arg = expr->left, n = 0; arg && n < 64; arg = arg->next, n++) {
            own[n] = operand_labels(s, arg);
            if (own[n] && !labels) labels = own[n];
        }
        if (labels && !arg) {
            for (arg = expr->left, n = 0; arg; arg = arg->next, n++) {
                status = emit(s, program, arg, depth + 1, allow_aggregates);
                if (status == DB_OK && !own[n]) status = push_enum(s, program, labels, expr->offset);
                if (status != DB_OK) return status;
            }
            ins.result_type = DB_UNKNOWN;
            ins.op = expr->op;
            ins.value = expr->value;
            ins.index = expr->index;
            ins.offset = expr->offset;
            return ds_vec_push(&program->code, &ins) == DS_OK ? DB_OK : db_alloc_error(s->db);
        }
    }

    if (expr->op == OP_STAR) {
        int made;
        /* t.* in an expression: t's row (PostgreSQL's). */
        made = expr->qualifier ? whole_row(s, expr) : 0;
        if (made < 0) return s->db->error.code;
        if (made) return emit_node(s, program, expr, depth, allow_aggregates);
        return db_fail(s->db, DB_SYNTAX, expr->offset, "wildcard requires a select-list item");
    }
    if (expr->op == OP_WINDOW) {
        if (!s->window_phase)
            return db_fail(s->db, DB_TYPE, expr->offset, "window function unavailable in this expression");
        status = db_bind_window(s, expr);
        if (status != DB_OK) return status;
    } else if (expr->op == OP_OUTPUT) {
        if (!s->window_phase)
            return db_fail(s->db, DB_TYPE, expr->offset, "output column unavailable in this expression");
        ins.result_type = DB_UNKNOWN;
        ins.op = OP_OUTPUT;
        memset(&ins.value, 0, sizeof(ins.value));
        ins.value.u.program = ((db_projection_t *)ds_vec_at(&s->projections, expr->index))->program;
        ins.index = expr->index;
        ins.offset = expr->offset;
        return ds_vec_push(&program->code, &ins) == DS_OK ? DB_OK : db_alloc_error(s->db);
    } else if (s->window_phase && expr->window_slot) {
        ins.result_type = DB_UNKNOWN;
        ins.op = OP_SLOT;
        memset(&ins.value, 0, sizeof(ins.value));
        ins.value.u.program = window_input_program(s, expr->window_slot - 1);
        if (!ins.value.u.program)
            return db_fail(s->db, DB_ERROR, expr->offset, "invalid window operand");
        ins.index = expr->window_slot - 1;
        ins.offset = expr->offset;
        if (ds_vec_push(&program->code, &ins) != DS_OK) return db_alloc_error(s->db);
        return DB_OK;
    } else if (expr->op == OP_AGG) {
        if (!allow_aggregates)
            return db_fail(s->db, DB_TYPE, expr->offset, "aggregate unavailable in this expression");
        status = bind_aggregate(s, expr, depth);
        if (status != DB_OK) return status;
    } else {
        db_expr_t *arg;
        size_t outer_case;
        if (expr->op == OP_COALESCE || expr->op == OP_CASE || expr->op == OP_SIMPLE_CASE ||
            expr->op == OP_EXTENDED_CASE)
            program->lazy = 1;
        outer_case = s->case_operand;
        if (expr->op == OP_PERIOD_PREDICATE && (expr->value.u.basic.integer & PERIOD_MAYBE_POINT)) {
            /* p CONTAINS name: a period, or else a column holding a point. */
            arg = expr->left->next->next;
            expr->value.u.basic.integer &= ~PERIOD_MAYBE_POINT;
            if (!find_period(s, arg, 0)) {
                arg->period_part = 0;
                arg->next = NULL;
                expr->index = 3;
                expr->value.u.basic.integer |= PERIOD_POINT;
            }
        }
        for (arg = expr->left; arg; arg = arg->next) {
            status = emit(s, program, arg, depth + 1, allow_aggregates);
            if (status != DB_OK) return status;
            if (expr->op == OP_EXTENDED_CASE && arg == expr->left) s->case_operand = ds_vec_size(&program->code) - 1;
            if (arg == expr->left) first_root = ds_vec_size(&program->code) - 1;
            last_root = ds_vec_size(&program->code) - 1;
            if (expr->op == OP_JSON_BUILD_OBJECT || expr->op == OP_JSON_BUILD_ARRAY ||
                expr->op == OP_JSONB_BUILD_OBJECT || expr->op == OP_JSONB_BUILD_ARRAY || expr->op == OP_JSON_PAIR ||
                expr->op == OP_JSONB_PAIR) {
                status = named_record(s, program, expr->op == OP_JSON_BUILD_OBJECT ||
                                                  expr->op == OP_JSON_BUILD_ARRAY || expr->op == OP_JSON_PAIR);
                if (status != DB_OK) return status;
            }
        }
        if (expr->op == OP_MAX_CARDINALITY || expr->op == OP_ARRAY_ASSIGN) {
            /* A column's declared maximum (S403), which also bounds the
             * positions SET a[i] may assign, or a CAST's to an array type
             * with one; an array value's is the implementation's. */
            expr->value.u.basic.integer = expr->left && (expr->left->op == OP_COLUMN ||
                                                         (expr->op == OP_MAX_CARDINALITY &&
                                                          (expr->left->op == OP_CAST ||
                                                           expr->left->op == OP_TRY_CAST))) &&
                                          db_is_collection(expr->left->value.type) ?
                                          expr->left->value.u.cast.cardinality : 0;
        }
        s->case_operand = outer_case;
        if (expr->right) {
            status = emit(s, program, expr->right, depth + 1, allow_aggregates);
            if (status != DB_OK) return status;
        }
        if (expr->op == OP_CASE_VALUE) {
            if (s->case_operand == DB_NONE || s->case_operand >= ds_vec_size(&program->code))
                return db_fail(s->db, DB_ERROR, expr->offset, "invalid CASE operand reference");
            expr->index = ds_vec_size(&program->code) - s->case_operand;
        }
        if ((expr->op == OP_NEXTVAL || expr->op == OP_CURRVAL || expr->op == OP_SETVAL) &&
            !expr->value.u.relation) {
            status = bind_sequence(s, expr);
            if (status != DB_OK) return status;
        }
        if (expr->op == OP_COLUMN || expr->op == OP_ROW_ID) {
            status = expr->op == OP_ROW_ID ? bind_row_id(s, expr) : bind_column(s, expr);
            if (status == DB_NOT_FOUND && expr->op == OP_COLUMN && s->function_count) {
                status = function_parameter(s, expr);
                if (status == DB_OK && expr->op == OP_RECORD_FIELD)
                    return emit_field(s, program, expr, depth, allow_aggregates);
            }
            if (status == DB_NOT_FOUND && expr->op == OP_COLUMN && !expr->qualifier) {
                /* No column of the name: a FROM item's whole row, if one is named so. */
                int made;
                made = whole_row(s, expr);
                if (made < 0) return s->db->error.code;
                if (made) {
                    db_clear_error(s->db);
                    return emit_node(s, program, expr, depth, allow_aggregates);
                }
            }
            if (status == DB_NOT_FOUND && expr->op == OP_COLUMN && s->correlated_scope)
                status = outer_reference(s, expr);
            if (status == DB_NOT_FOUND && expr->op == OP_COLUMN && s->routine_scope) {
                status = routine_variable(s, expr);
                if (status == DB_OK && expr->op == OP_RECORD_FIELD)
                    return emit_field(s, program, expr, depth, allow_aggregates);
                if (status == DB_OK && expr->op == OP_RECORD)
                    return emit_node(s, program, expr, depth, allow_aggregates);
            }
            if (status != DB_OK) return status;
            if (expr->op == OP_COLUMN) {
                mark_page_column(s, expr->index);
                require_column(s, expr);
            }
        }
    }
    ins.result_type = DB_UNKNOWN;
    ins.op = expr->op;
    ins.value = expr->value;
    ins.index = expr->op == OP_LITERAL && expr->untyped && expr->value.type == DB_TEXT ? DB_UNTYPED_LITERAL :
                expr->index;
    ins.offset = expr->offset;
    if ((expr->op == OP_TO_JSONB || expr->op == OP_TO_JSON || expr->op == OP_ROW_TO_JSON) &&
        first_root < ds_vec_size(&program->code)) {
        /* A value of a composite type: its fields name its members. */
        const char *key;
        const db_instruction_t *root;
        root = (const db_instruction_t *)ds_vec_at(&program->code, first_root);
        key = instruction_composite(s, root);
        ins.value.u.relation = instruction_shape(s, root);
        if (key && (status = hold_composite(s, key)) != DB_OK) return status;
    }
    if (expr->op == OP_POPULATE && first_root < ds_vec_size(&program->code)) {
        /* json[b]_populate_record: of base's composite type, as a cast to
         * it or a record of a FROM item's row names it, else the type a
         * column, a variable or a field of one has (none: the type check
         * refuses it). */
        const char *key;
        const db_instruction_t *root;
        db_table_t **entry;
        root = (const db_instruction_t *)ds_vec_at(&program->code, first_root);
        ins.value.u.relation = NULL;
        if ((root->op == OP_RECORD_CAST || root->op == OP_RECORD || root->op == OP_POPULATE) && root->value.u.relation)
            ins.value.u.relation = root->value.u.relation;
        else if ((key = instruction_composite(s, root)) != NULL &&
                 (entry = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key)) != NULL)
            ins.value.u.relation = *entry;
        key = ins.value.u.relation && db_named_row_type(s->db, ins.value.u.relation) ? ins.value.u.relation->name :
              NULL;
        if (key && (status = hold_composite(s, key)) != DB_OK) return status;
    }
    if (expr->op == OP_POPULATE_FIELD && last_root < ds_vec_size(&program->code)) {
        /* dsadb_populate_field's type: its last operand's, CAST (NULL AS
         * type) (a domain's cast under its check), else read as text. */
        const db_instruction_t *root;
        root = (const db_instruction_t *)ds_vec_at(&program->code, last_root);
        if (root->op == OP_DOMAIN && last_root) root--;
        memset(&ins.value, 0, sizeof(ins.value));
        if (root->op == OP_RECORD_CAST && root->value.u.relation) {
            ins.value.type = DB_RECORD;
            ins.value.u.relation = root->value.u.relation;
        } else if (root->op == OP_CAST) {
            ins.value.type = root->value.type;
            ins.value.u.cast = root->value.u.cast;
        } else if (root->op == OP_JSON_IN) {
            ins.value.type = DB_TEXT;
            ins.value.u.cast.pg_type = DB_PG_JSON;
        }
    }
    if (expr->op == OP_PG_TYPEOF && ds_vec_size(&program->code)) {
        /* A value of a composite type: the type's name. */
        const char *key;
        key = instruction_composite(s, (const db_instruction_t *)ds_vec_back(&program->code));
        ins.value.u.basic.text.data = key ? db_bare_name(key) : NULL;
        ins.value.u.basic.text.size = key ? strlen(ins.value.u.basic.text.data) : 0;
        if (key && (status = hold_composite(s, key)) != DB_OK) return status;
    }
    if (expr->op == OP_ELEMENT_AT && expr->left && expr->left->op == OP_COLUMN) {
        const db_column_t *c;
        c = pg_subscript_column(s, expr->left->index);
        if (c && c->type == DB_TEXT) {
            memset(&ins.value, 0, sizeof(ins.value));
            ins.value.type = DB_INTEGER;
            ins.value.u.basic.integer = DB_VECTOR_TEXT_AT;
        } else if (c && db_is_array(c->type)) ins.op = OP_ELEMENT_OR_NULL;
    }
    if (ds_vec_push(&program->code, &ins) != DS_OK) return db_alloc_error(s->db);
    if (expr->op == OP_COLUMN && expr->collation) {
        /* A column with a collation: its values compare under it (an
         * implicit collation, 6.31). */
        memset(&ins.value, 0, sizeof(ins.value));
        ins.op = OP_COLLATE;
        ins.index = 1;
        ins.value.u.basic.integer = expr->collation;
        if (ds_vec_push(&program->code, &ins) != DS_OK) return db_alloc_error(s->db);
    }
    /* A column of an enumerated type, or a cast to one: its labels'
     * positions order them. */
    if (expr->op == OP_COLUMN && expr->labels) return push_enum(s, program, expr->labels, expr->offset);
    if (expr->op == OP_DOMAIN) {
        const char *labels;
        labels = db_enum_labels(s->db, expr->value.u.rules->domain_name);
        if (labels) return push_enum(s, program, labels, expr->offset);
    }
    return DB_OK;
}

/* A parameter assigned to a column: the column's type is the one it
 * wants (db_parameter_type, db_bind_untyped). */
static void parameter_assignment(db_stmt_t *s, const db_expr_t *expr, size_t slot)
{
    db_column_t *column;
    db_parameter_t *parameter;
    if (!s->table || slot >= ds_vec_size(&s->table->columns) || s->function_count ||
        expr->index >= ds_vec_size(&s->parameters))
        return;
    column = (db_column_t *)ds_vec_at(&s->table->columns, slot);
    parameter = (db_parameter_t *)ds_vec_at(&s->parameters, expr->index);
    if (parameter->wanted == DB_NULL) parameter->wanted = (int)column->type;
}

/* A quoted string assigned to a column of a number, BOOLEAN, datetime,
 * interval or JSONB type: read as that type, as PostgreSQL and MySQL take
 * INSERT ... VALUES ('2024-01-01'). */
static db_status_t untyped_assignment(db_stmt_t *s, db_expr_t *expr, size_t slot)
{
    db_column_t *column;
    db_value_t typed;
    db_status_t status;
    if (!s->table || slot >= ds_vec_size(&s->table->columns) || expr->value.type != DB_TEXT) return DB_OK;
    column = (db_column_t *)ds_vec_at(&s->table->columns, slot);
    if (!column->domain && db_is_collection(column->type)) {
        /* '{a,b}' into an array column, as PostgreSQL reads it; the plan
         * keeps the value, so it moves from text memory to the arena. */
        char *copy;
        status = db_collection_literal(s, column, expr->value.u.basic.text.data, expr->value.u.basic.text.size,
                                       &typed);
        if (status != DB_OK) {
            s->db->error.offset = expr->offset;
            return status;
        }
        copy = db_arena_copy(s, typed.u.basic.text.data, typed.u.basic.text.size);
        if (!copy) return db_alloc_error(s->db);
        typed.u.basic.text.data = copy;
        expr->value = typed;
        expr->untyped = 0;
        return DB_OK;
    }
    if (column->domain || !(db_is_numeric(column->type) || column->type == DB_BOOLEAN ||
                            db_is_temporal(column->type) || db_is_any_interval(column->type) ||
                            column->type == DB_JSONB || column->type == DB_BINARY))
        return DB_OK;
    status = db_untyped_value(s->db, &expr->value, column->type, &typed, expr->offset);
    if (status != DB_OK) return status;
    if (typed.type == DB_JSONB || typed.type == DB_BINARY) {
        /* The document or octets, kept by the plan in its arena. */
        char *copy;
        copy = db_arena_copy(s, typed.u.basic.text.data, typed.u.basic.text.size);
        db_free(s->db, (void *)typed.u.basic.text.data);
        if (!copy) return db_alloc_error(s->db);
        typed.u.basic.text.data = copy;
    }
    expr->value = typed;
    expr->untyped = 0;
    return DB_OK;
}

static db_status_t program_new(db_stmt_t *s, db_expr_t *expr, db_program_t **out,
                               int allow_aggregates, size_t depth)
{
    db_program_t *program;
    db_status_t status;
    program = (db_program_t *)db_arena_alloc(s, sizeof(*program));
    if (program == NULL) return db_alloc_error(s->db);
    ds_vec_init(&program->code, sizeof(db_instruction_t), &s->db->context);
    status = emit(s, program, expr, depth, allow_aggregates);
    if (status == DB_OK && program->lazy) {
        program->links = (db_operand_links_t *)db_arena_alloc(s,
            ds_vec_size(&program->code) * sizeof(*program->links));
        if (!program->links) status = db_alloc_error(s->db);
    }
    if (status == DB_OK) status = db_check_program(s, program, 0);
    /* Register dependencies first so a rebind retypes aggregate arguments first. */
    if (status == DB_OK && ds_vec_push(&s->programs, &program) != DS_OK)
        status = db_alloc_error(s->db);
    if (status != DB_OK) ds_vec_destroy(&program->code);
    else *out = program;
    return status;
}

db_status_t db_program_new(db_stmt_t *s, db_expr_t *expr, db_program_t **out,
                           int allow_aggregates, size_t depth)
{
    return program_new(s, expr, out, allow_aggregates, depth);
}

int db_same_program(db_program_t *a, db_program_t *b)
{
    return same_program(a, b);
}

/* Targets named through a view become the base columns they show; a
 * computed view column cannot be written. */
static db_status_t view_targets(db_stmt_t *stmt)
{
    db_target_t *target;
    db_expr_t *expr;
    size_t i, j;
    char message[160];
    for (i = 0; i < ds_vec_size(&stmt->targets); i++) {
        target = (db_target_t *)ds_vec_at(&stmt->targets, i);
        for (j = 0; j < stmt->view_count; j++)
            if (!strcmp(stmt->view_columns[j].name, target->name)) break;
        if (j == stmt->view_count)
            return db_fail(stmt->db, DB_NOT_FOUND, target->offset, "unknown target column");
        expr = stmt->view_columns[j].expr;
        if (expr->op != OP_COLUMN) {
            sprintf(message, "column %.48s of view %.48s is not updatable", target->name, stmt->view_name);
            return db_fail(stmt->db, DB_CONSTRAINT, target->offset, message);
        }
        target->name = expr->name;
    }
    return DB_OK;
}

static db_status_t conflict_target(db_stmt_t *s);
static db_status_t omitted_column(db_stmt_t *s, const db_table_t *t, size_t column);

/* A deferrable key cannot decide a conflict: its rows may wait. */
static db_status_t deferrable_arbiter(db_stmt_t *s)
{
    return db_fail_state(s->db, "55000", DB_CONSTRAINT, 0, "ON CONFLICT does not support deferrable unique "
                         "constraints/exclusion constraints as arbiters");
}

static db_status_t bind_targets(db_stmt_t *stmt)
{
    size_t i, j, count, width;
    db_column_t *columns;
    db_target_t *target;
    unsigned char assigned[DB_MAX_COLUMNS];
    db_status_t status;
    if (stmt->view_columns) {
        status = view_targets(stmt);
        if (status != DB_OK) return status;
    }
    width = ds_vec_size(&stmt->table->columns);
    count = ds_vec_size(&stmt->targets);
    if (stmt->kind == ST_INSERT && (stmt->default_values || (count && count < width))) {
        columns = (db_column_t *)ds_vec_data(&stmt->table->columns);
        for (j=0; j<width; j++) {
            if (columns[j].clock_default) stmt->uses_clock = 1;
            if (db_sequence_default(&columns[j])) {
                /* An omitted column draws from its sequence, which needs USAGE. */
                size_t k;
                for (k = 0; k < count && ((db_target_t *)ds_vec_at(&stmt->targets, k))->column != j; k++) {}
                if (stmt->default_values || k == count) db_require(stmt, columns[j].sequence, NULL, PRIV_USAGE);
            }
        }
    }
    if (stmt->conflict_count || stmt->upsert) {
        status = conflict_target(stmt);
        if (status != DB_OK) return status;
    }
    /* DO NOTHING without a target: every key decides, none deferrable. */
    if (stmt->skip_conflict && !stmt->conflict_count && db_has_deferrable(stmt->table)) return deferrable_arbiter(stmt);
    if (stmt->upsert) {
        db_upsert_set_t *a;
        columns = (db_column_t *)ds_vec_data(&stmt->table->columns);
        memset(assigned, 0, sizeof(assigned));
        for (a = stmt->upsert; a; a = a->next) {
            for (a->dst = 0; a->dst < width && strcmp(columns[a->dst].name,a->target); a->dst++) {}
            if (a->dst == width || (db_hidden_column(&columns[a->dst]) && !stmt->db->internal_auth &&
                                    !db_system_column_name(columns[a->dst].name)))
                return db_fail(stmt->db, DB_NOT_FOUND, 0, "unknown upsert column");
            if (assigned[a->dst])
                return db_fail(stmt->db, DB_CONSTRAINT, 0, "duplicate upsert target");
            assigned[a->dst] = 1;
        }
    }
    if (stmt->default_values) {
        columns = (db_column_t *)ds_vec_data(&stmt->table->columns);
        for (j = 0; j < width; j++) {
            if (stmt->table->identity && j == stmt->table->identity_column) { stmt->identity_fill = 1; continue; }
            if (db_is_generated(stmt->table, j)) continue;
            if (columns[j].primary && !columns[j].has_default) { stmt->auto_key = 1; continue; }
        }
        return DB_OK;
    }
    if (stmt->kind == ST_INSERT && !count) {
        /* Without a column list, the columns a statement can see: as
         * PostgreSQL has it, the first of them when the values are fewer. */
        size_t visible;
        columns = (db_column_t *)ds_vec_data(&stmt->table->columns);
        for (j = visible = 0; j < width; j++) visible += !db_hidden_column(&columns[j]);
        if (stmt->insert_width && (stmt->insert_width < visible || (visible != width &&
                                                                    stmt->insert_width == visible))) {
            db_target_t t;
            for (j = 0; j < width && count < stmt->insert_width; j++) {
                if (db_hidden_column(&columns[j])) continue;
                t.name = columns[j].name;
                t.column = j;
                t.offset = 0;
                if (ds_vec_push(&stmt->targets, &t) != DS_OK) return db_alloc_error(stmt->db);
                count++;
            }
        } else if (visible != width)
            return db_fail(stmt->db, DB_TYPE, 0, "VALUES width does not match target columns");
    }
    if (stmt->kind == ST_INSERT && stmt->insert_width != (count ? count : width))
        return db_fail(stmt->db, DB_TYPE, 0, "VALUES width does not match target columns");
    if (count == 0) {
        if (stmt->kind == ST_INSERT && stmt->table->identity && stmt->overriding == 2) stmt->identity_fill = 1;
        return DB_OK;
    }
    memset(assigned, 0, sizeof(assigned));
    columns = (db_column_t *)ds_vec_data(&stmt->table->columns);
    for (i = 0; i < count; i++) {
        target = (db_target_t *)ds_vec_at(&stmt->targets, i);
        for (j = 0; j < width; j++)
            if (strcmp(columns[j].name, target->name) == 0) break;
        if (j == width || (db_hidden_column(&columns[j]) && !stmt->db->internal_auth &&
                           !db_system_column_name(columns[j].name)))
            return db_fail(stmt->db, DB_NOT_FOUND, target->offset, "unknown target column");
        if (assigned[j])
            return db_fail(stmt->db, DB_CONSTRAINT, target->offset, "duplicate target column");
        target->column = j;
        assigned[j] = 1;
    }
    if (stmt->kind != ST_INSERT) return DB_OK;
    for (j = 0; j < width; j++) {
        if (stmt->table->identity && j == stmt->table->identity_column) {
            if (!assigned[j] || stmt->overriding == 2) stmt->identity_fill = 1;
            continue;
        }
        if (db_is_generated(stmt->table, j)) continue;
        /* A NOT NULL column left out is the rows' to fail, after their
         * BEFORE triggers (db_not_null_row), as PostgreSQL's. */
        if (!assigned[j] && columns[j].primary && !columns[j].has_default) stmt->auto_key = 1;
    }
    return DB_OK;
}

static db_status_t bind_table(db_stmt_t *s, char *name, const char *alias, db_info_kind_t info, db_table_t **out,
                              size_t *width)
{
    db_table_t **found;
    db_status_t status;
    if (info) {
        status = db_info_table(s->db, info, name, out);
        if (status != DB_OK) return status;
    } else if ((*out = db_transition_table(s->db, name)) != NULL) {
        if (s->kind != ST_SELECT && out == &s->table)
            return db_fail(s->db, DB_TYPE, 0, "a transition table cannot be changed");
    } else {
        found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &name);
        if (!found) return db_fail(s->db, DB_NOT_FOUND, 0, "unknown table");
        if (db_is_function(*found))
            return db_fail(s->db, DB_TYPE, 0, db_is_procedure(*found) ? "a procedure is not a table" :
                           "a function is not a table");
        if (db_is_trigger(*found))
            return db_fail(s->db, DB_TYPE, 0, "a trigger is not a table");
        if (db_is_domain(*found))
            return db_fail(s->db, DB_TYPE, 0, "a domain is not a table");
        if (db_is_assertion(*found))
            return db_fail(s->db, DB_TYPE, 0, "an assertion is not a table");
        if (db_is_schema(*found))
            return db_fail(s->db, DB_TYPE, 0, "a schema is not a table");
        if (db_is_module(*found))
            return db_fail(s->db, DB_TYPE, 0, "a module is not a table");
        if ((*found)->view_text)
            return db_fail(s->db, DB_CONSTRAINT, 0, "views cannot be modified");
        if ((*found)->sequence)
            return db_fail(s->db, DB_TYPE, 0, "a sequence is not a table; use NEXT VALUE FOR");
        if ((*found)->temporary && s->db->defining)
            return db_fail(s->db, DB_TYPE, 0, "a view, trigger or assertion cannot read a temporary table");
        *out = *found;
        /* An incremental view's query reads a table's changed rows. */
        if (s->db->ivm_shadows && s->kind == ST_SELECT)
            *out = db_ivm_shadow(s->db, *out, alias ? alias : db_bare_name(name));
    }
    (*out)->plan_refs++;
    *width = ds_vec_size(&(*out)->columns);
    return DB_OK;
}

static db_status_t append_column(db_stmt_t *s, ds_vec_t *out, db_column_t *column,
                                 char *alias, size_t slot, db_star_edit_t *edits)
{
    db_projection_t p;
    db_star_edit_t *edit;
    memset(&p, 0, sizeof(p));
    for (edit = edits; edit; edit = edit->next) {
        if (strcmp(edit->name, column->name)) continue;
        if (edit->matched && (edit->replacement || edit->output_name))
            return db_fail(s->db, DB_TYPE, 0, "ambiguous wildcard modifier target");
        edit->matched = 1;
        if (!edit->replacement && !edit->output_name) return DB_OK;
        p.expr = edit->replacement;
        break;
    }
    if (ds_vec_size(out) == DB_MAX_COLUMNS)
        return db_fail(s->db, DB_LIMIT, 0, "projection column limit exceeded");
    p.name = db_arena_copy(s, column->name, strlen(column->name));
    if (!p.name) return db_alloc_error(s->db);
    if (!p.expr) {
        p.expr = (db_expr_t *)db_arena_alloc(s, sizeof(*p.expr));
        if (!p.expr) return db_alloc_error(s->db);
        p.expr->op = OP_COLUMN;
        p.expr->qualifier = alias;
        p.expr->name = alias ? p.name : NULL;
        p.expr->star_column = alias ? (int)slot + 1 : 0;
        p.expr->index = slot;
        p.expr->value.type = column->type;
    }
    if (edit && edit->output_name) p.name = edit->output_name;
    p.named = 1;
    return ds_vec_push(out, &p) == DS_OK ? DB_OK : db_alloc_error(s->db);
}

static db_status_t append_columns(db_stmt_t *s, ds_vec_t *out, db_table_t *table, char *alias, db_star_edit_t *edits)
{
    size_t i, n;
    db_status_t status;
    /* A hierarchical query's derived table lists only its item's columns. */
    n = table->star_columns ? table->star_columns : ds_vec_size(&table->columns);
    for (i = 0; i < n; i++) {
        if (db_hidden_column((db_column_t *)ds_vec_at(&table->columns, i))) continue;
        status = append_column(s, out, (db_column_t *)ds_vec_at(&table->columns, i), alias, i, edits);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* The FROM item an unqualified name could mean as a whole row (its alias,
 * or its table's name), when no input column bears the name, as
 * PostgreSQL resolves t in to_json(t): its table and alias; NULL else. */
static db_table_t *row_item(db_stmt_t *s, const char *name, const char **alias)
{
    db_table_t *table, *found;
    const char *a;
    db_join_t *join;
    size_t source, i;
    found = NULL;
    table = s->table;
    a = s->alias;
    for (source = 0; table; source++) {
        for (i = 0; i < ds_vec_size(&table->columns); i++)
            if (!strcmp(((db_column_t *)ds_vec_at(&table->columns, i))->name, name)) return NULL;
        if (a && !found && !strcmp(a, name)) {
            found = table;
            *alias = a;
        }
        if (source == ds_vec_size(&s->joins)) break;
        join = (db_join_t *)ds_vec_at(&s->joins, source);
        table = join->table;
        a = join->hidden ? NULL : join->alias;
    }
    return found;
}

/* A node the planner adds, counted as the parser's are (s->nodes sizes
 * the type stack). */
static db_expr_t *new_node(db_stmt_t *s, int op, const db_expr_t *like)
{
    db_expr_t *e;
    if (s->nodes == s->db->config.max_expression_nodes) {
        (void)db_fail(s->db, DB_LIMIT, like->offset, "expression node limit exceeded");
        return NULL;
    }
    e = (db_expr_t *)db_arena_alloc(s, sizeof(*e));
    if (!e) {
        (void)db_alloc_error(s->db);
        return NULL;
    }
    s->nodes++;
    e->op = (db_op_t)op;
    e->offset = like->offset;
    e->base = like->base;
    return e;
}

/* to_json(t), to_jsonb(t), row_to_json(t), json_agg(t) and jsonb_agg(t)
 * of a FROM item t: its row as an object of its columns (jsonb_build_object
 * of each name and value, so jsonb's key order), as PostgreSQL turns a
 * row into JSON. The name a column bears stays the column. */
static db_status_t json_rows(db_stmt_t *s, db_expr_t *expr, size_t depth)
{
    db_expr_t *arg, *col, *key, *value, **tail;
    db_table_t *table;
    const db_column_t *c;
    const char *alias;
    size_t i, n;
    db_status_t status;
    if (!expr || depth > 64) return DB_OK;
    col = expr->left;
    alias = NULL;
    if ((expr->op == OP_TO_JSONB || (expr->op == OP_AGG && expr->aggregate == AGG_JSONB_AGG)) && col &&
        col->op == OP_COLUMN && col->name && !col->qualifier && (table = row_item(s, col->name, &alias)) != NULL &&
        alias) {
        tail = &col->left;
        *tail = NULL;
        for (i = n = 0; i < ds_vec_size(&table->columns); i++) {
            c = (const db_column_t *)ds_vec_at(&table->columns, i);
            if (db_hidden_column(c)) continue;
            key = new_node(s, OP_LITERAL, col);
            value = key ? new_node(s, OP_COLUMN, col) : NULL;
            if (!key || !value) return s->db->error.code;
            key->value.type = DB_TEXT;
            key->value.u.basic.text.data = db_arena_copy(s, c->name, strlen(c->name));
            key->value.u.basic.text.size = strlen(c->name);
            value->name = db_arena_copy(s, c->name, strlen(c->name));
            value->qualifier = db_arena_copy(s, alias, strlen(alias));
            if (!key->value.u.basic.text.data || !value->name || !value->qualifier) return db_alloc_error(s->db);
            if (c->type == DB_RECORD) {
                /* A composite column: to_jsonb of it, which names its fields. */
                db_expr_t *nested;
                nested = new_node(s, OP_TO_JSONB, col);
                if (!nested) return s->db->error.code;
                nested->left = value;
                nested->index = 1;
                value = nested;
            }
            key->next = value;
            *tail = key;
            tail = &value->next;
            n++;
        }
        col->op = OP_JSONB_BUILD_OBJECT;
        col->name = NULL;
        col->index = 2 * n;
        db_value_clear(&col->value);
        return DB_OK;
    }
    for (arg = expr->left; arg; arg = arg->next) {
        status = json_rows(s, arg, depth + 1);
        if (status != DB_OK) return status;
    }
    return json_rows(s, expr->right, depth + 1);
}

static int transparent_item(const db_derived_t *d, const char *qualifier, size_t *first, size_t *count);

/* (record).*: an item for each field of the record's composite type, each
 * reading the record (as PostgreSQL's, which evaluates it each time). */
static db_status_t expand_fields(db_stmt_t *s, ds_vec_t *out, const db_projection_t *p)
{
    db_projection_t item;
    db_expr_t *field;
    const db_column_t *c;
    db_table_t *shape;
    const char *key;
    size_t i;
    key = expr_composite(s, p->expr->left, 0);
    shape = expr_shape(s, p->expr->left, 0);
    if (!shape) {
        if (key)
            return s->db->error.code ? s->db->error.code : db_fail(s->db, DB_CORRUPT, 0, "unreadable composite type");
        return db_fail_state(s->db, "42809", DB_TYPE, p->expr->offset,
                             "(record).* reads a value of a composite type");
    }
    for (i = 0; (c = db_field_next(shape, &i)) != NULL;) {
        field = (db_expr_t *)db_arena_alloc(s, sizeof(*field));
        if (!field) return db_alloc_error(s->db);
        *field = *p->expr;
        field->next = NULL;
        field->name = db_arena_copy(s, c->name, strlen(c->name));
        if (!field->name) return db_alloc_error(s->db);
        item = *p;
        item.expr = field;
        item.name = field->name;
        item.named = 0;
        if (ds_vec_size(out) == DB_MAX_COLUMNS) return db_fail(s->db, DB_LIMIT, 0, "projection column limit exceeded");
        if (ds_vec_push(out, &item) != DS_OK) return db_alloc_error(s->db);
    }
    return DB_OK;
}

static db_status_t expand_star(db_stmt_t *s)
{
    size_t i, j, k, first, count;
    db_star_edit_t *edit;
    int qualifier_found;
    ds_vec_t out;
    db_projection_t *p;
    const char *name;
    db_join_t *join;
    db_status_t status;
    for (i = 0; !s->table && i < ds_vec_size(&s->projections); i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (p->expr->op == OP_STAR) return db_fail(s->db, DB_TYPE, 0, "SELECT * requires FROM");
    }
    ds_vec_init(&out, sizeof(*p), &s->db->context);
    status = DB_OK;
    for (i = 0; i < ds_vec_size(&s->projections) && status == DB_OK; i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (p->expr->op == OP_RECORD_FIELD && !strcmp(p->expr->name, "*")) {
            status = expand_fields(s, &out, p);
            continue;
        }
        if (p->expr->op != OP_STAR) {
            if (ds_vec_size(&out) == DB_MAX_COLUMNS)
                status = db_fail(s->db, DB_LIMIT, 0, "projection column limit exceeded");
            else if (ds_vec_push(&out, p) != DS_OK) status = db_alloc_error(s->db);
            continue;
        }
        qualifier_found = 0;
        name = p->expr->qualifier;
        if (!name && s->has_named_joins) {
            for (j = 0; j < ds_vec_size(&s->visible) && status == DB_OK; j++) {
                db_visible_column_t *v;
                v = (db_visible_column_t *)ds_vec_at(&s->visible, j);
                status = append_column(s, &out, v->column, NULL, v->slot, p->star_edits);
            }
        } else {
            if (s->view_columns && (!name || strcmp(s->view_name, name) == 0)) {
                /* RETURNING * through a view lists the view's columns. */
                qualifier_found = 1;
                status = append_columns(s, &out, s->view_table, s->view_name, p->star_edits);
            } else if (s->reordered && !name) {
                /* The tables in the order written. */
                size_t w;
                qualifier_found = 1;
                for (w = 0; w <= ds_vec_size(&s->joins) && status == DB_OK; w++) {
                    if (s->left_written == w) {
                        status = append_columns(s, &out, s->table, s->alias, p->star_edits);
                        continue;
                    }
                    for (j = 0; j < ds_vec_size(&s->joins); j++) {
                        join = (db_join_t *)ds_vec_at(&s->joins, j);
                        if (!join->hidden && join->written == w)
                            status = append_columns(s, &out, join->table, join->alias, p->star_edits);
                    }
                }
            } else if (!name || strcmp(s->alias, name) == 0) {
                qualifier_found = 1;
                status = append_columns(s, &out, MERGED_VIEW(s) ? (db_table_t *)s->rare->merged_view : s->table,
                                        s->alias, p->star_edits);
            } else if (s->left_derived && s->left_derived->transparent &&
                       transparent_item(s->left_derived, name, &first, &count) == 1) {
                /* b.* of a parenthesized join: b's columns of its rows. */
                qualifier_found = 1;
                for (k = first; k < first + count && status == DB_OK; k++)
                    status = append_column(s, &out, (db_column_t *)ds_vec_at(&s->table->columns, k), s->alias, k,
                                           p->star_edits);
            }
            for (j = 0; j < ds_vec_size(&s->joins) && status == DB_OK && !(s->reordered && !name); j++) {
                join = (db_join_t *)ds_vec_at(&s->joins, j);
                if (!join->hidden && (!name || strcmp(join->alias, name) == 0)) {
                    qualifier_found = 1;
                    status = append_columns(s, &out, join->merged_view ? (db_table_t *)join->merged_view : join->table,
                                            join->alias, p->star_edits);
                } else if (!join->hidden && name && join->derived && join->derived->transparent &&
                           transparent_item(join->derived, name, &first, &count) == 1) {
                    qualifier_found = 1;
                    for (k = first; k < first + count && status == DB_OK; k++)
                        status = append_column(s, &out, (db_column_t *)ds_vec_at(&join->table->columns, k),
                                               join->alias, k, p->star_edits);
                }
                if (name && join->using_alias && !strcmp(join->using_alias, name)) {
                    db_using_column_t *item;
                    qualifier_found = 1;
                    for (item = join->using_columns; item && status == DB_OK; item = item->next)
                        if (item->column)
                            status = append_column(s, &out, item->column, NULL, item->slot, p->star_edits);
                }
            }
            if (status == DB_OK && !qualifier_found)
                status = db_fail(s->db, DB_NOT_FOUND, p->expr->offset, "unknown wildcard qualifier");
        }
        for (edit = p->star_edits; edit && status == DB_OK; edit = edit->next)
            if (!edit->matched) status = db_fail(s->db, DB_NOT_FOUND, p->expr->offset, "unknown wildcard modifier target");
    }
    if (status == DB_OK && !ds_vec_size(&out))
        status = db_fail(s->db, DB_TYPE, 0, "empty projection after wildcard exclusions");
    if (status == DB_OK) {
        ds_vec_destroy(&s->projections);
        s->projections = out;
    } else ds_vec_destroy(&out);
    return status;
}

static db_status_t bind_order(db_stmt_t *s, db_order_t *key)
{
    db_expr_t *expr;
    db_projection_t *p;
    size_t i, count;
    db_status_t status;
    expr = key->expr;
    count = ds_vec_size(&s->projections);
    key->slot = DB_NONE;
    if (expr->op == OP_LITERAL && expr->value.type == DB_BIGINT)
        return db_fail(s->db, DB_RANGE, expr->offset, "ORDER BY ordinal outside select list");
    if (expr->op == OP_LITERAL && expr->value.type == DB_INTEGER) {
        if (expr->value.u.basic.integer < 1 || (unsigned long)expr->value.u.basic.integer > count)
            return db_fail(s->db, DB_RANGE, expr->offset, "ORDER BY ordinal outside select list");
        key->slot = (size_t)expr->value.u.basic.integer - 1;
    } else if (expr->op == OP_COLUMN && !expr->qualifier) {
        for (i = 0; i < count; i++) {
            p = (db_projection_t *)ds_vec_at(&s->projections, i);
            /* Any output name, as PostgreSQL names unnamed items too. */
            if (p->name && strcmp(p->name, expr->name) == 0) {
                /* Two output columns of the name: the same expression
                 * twice is no ambiguity, as in PostgreSQL. */
                if (key->slot != DB_NONE) {
                    const db_projection_t *first;
                    first = (const db_projection_t *)ds_vec_at(&s->projections, key->slot);
                    if (first->program && p->program && first->window == p->window &&
                        same_program(first->program, p->program))
                        continue;
                    return db_fail_state(s->db, "42702", DB_TYPE, expr->offset, "ambiguous ORDER BY name");
                }
                key->slot = i;
            }
        }
    }
    if (key->slot != DB_NONE) return DB_OK;
    if (s->values_query || s->compound)
        return db_fail(s->db, DB_TYPE, expr->offset, "ordering requires an output column name or ordinal");
    if (db_has_window(expr)) {
        key->window = 1;
        status = db_window_program(s, expr, &key->program, 0);
    } else status = program_new(s, expr, &key->program, 1, 0);
    if (status != DB_OK) return status;
    for (i = 0; i < count; i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (p->window == key->window && same_program(p->program, key->program)) {
            key->slot = i;
            key->program = NULL;
            key->window = 0;
            return DB_OK;
        }
    }
    if (s->distinct)
        return db_fail(s->db, DB_TYPE, expr->offset, "DISTINCT ordering expression must be projected");
    key->slot = s->result_width++;
    return DB_OK;
}

/* Walk only validated-depth trees. An aggregate argument belongs to the
 * aggregate and cannot independently introduce a grouping key. */
static db_status_t group_dependencies(db_stmt_t *s, db_expr_t *expr, size_t depth,
                                      int *uses_row, int *aggregate)
{
    db_expr_t *arg;
    db_status_t rc;
    if (!expr) return DB_OK;
    if (depth >= s->db->config.max_expression_depth)
        return db_fail(s->db, DB_LIMIT, expr->offset, "expression tree depth limit exceeded");
    if (expr->op == OP_AGG || expr->op == OP_WINDOW) { *aggregate = 1; return DB_OK; }
    if (expr->op == OP_COLUMN || expr->op == OP_ROW_ID) *uses_row = 1;
    for (arg = expr->left; arg; arg = arg->next) {
        rc = group_dependencies(s, arg, depth+1, uses_row, aggregate);
        if (rc != DB_OK) return rc;
    }
    return group_dependencies(s, expr->right, depth+1, uses_row, aggregate);
}

static db_status_t expand_all_keys(db_stmt_t *s)
{
    size_t i;
    db_projection_t *p;
    db_group_key_t group;
    db_order_t order;
    db_status_t rc;
    int row, aggregate;
    memset(&group, 0, sizeof(group));
    if (s->order_all) {
        order = *(db_order_t *)ds_vec_at(&s->order, 0);
        ds_vec_clear(&s->order);
        for (i = 0; i < ds_vec_size(&s->projections); i++) {
            order.slot = i;
            if (ds_vec_push(&s->order, &order) != DS_OK) return db_alloc_error(s->db);
        }
    }
    if (s->group_all) {
        for (i = 0; i < ds_vec_size(&s->projections); i++) {
            p = (db_projection_t *)ds_vec_at(&s->projections, i);
            row = aggregate = 0;
            rc = group_dependencies(s, p->expr, 0, &row, &aggregate);
            if (rc != DB_OK) return rc;
            if (!row || aggregate) continue;
            group.expr = p->expr;
            group.program = NULL;
            if (ds_vec_push(&s->groups, &group) != DS_OK) return db_alloc_error(s->db);
        }
    }
    return DB_OK;
}

static db_status_t compile_group_keys(db_stmt_t *s)
{
    size_t i, j;
    db_group_key_t *key;
    db_expr_t *expr, *alias;
    db_program_t *alias_program;
    db_projection_t *p;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&s->groups); i++) {
        key = (db_group_key_t *)ds_vec_at(&s->groups, i);
        expr = key->expr;
        if (expr->op == OP_LITERAL && expr->value.type == DB_BIGINT)
            return db_fail(s->db, DB_RANGE, expr->offset, "GROUP BY ordinal outside select list");
        if (expr->op == OP_LITERAL && expr->value.type == DB_INTEGER) {
            if (expr->value.u.basic.integer < 1 ||
                (unsigned long)expr->value.u.basic.integer > ds_vec_size(&s->projections))
                return db_fail(s->db, DB_RANGE, expr->offset, "GROUP BY ordinal outside select list");
            p = (db_projection_t *)ds_vec_at(&s->projections, (size_t)expr->value.u.basic.integer - 1);
            expr = p->expr;
        } else if (expr->op == OP_COLUMN && !expr->qualifier) {
            status = bind_column(s, expr);
            if (status != DB_OK && status != DB_NOT_FOUND) return status;
            if (status == DB_NOT_FOUND) {
                alias = NULL;
                alias_program = NULL;
                for (j = 0; j < ds_vec_size(&s->projections); j++) {
                    p = (db_projection_t *)ds_vec_at(&s->projections, j);
                    if (p->name && strcmp(p->name, expr->name) == 0) {
                        if (alias && !(p->program && same_program(p->program, alias_program)))
                            return db_fail_state(s->db, "42702", DB_TYPE, expr->offset, "ambiguous GROUP BY alias");
                        alias = p->expr;
                        alias_program = p->program;
                    }
                }
                if (!alias) return status;
                db_clear_error(s->db);
                expr = alias;
            }
        }
        status = program_new(s, expr, &key->program, 0, 0);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_instruction_t *single_instruction(db_program_t *program)
{
    if (!program || ds_vec_size(&program->code) != 1) return NULL;
    return (db_instruction_t *)ds_vec_data(&program->code);
}

/* A stored primary key or ROW_ID determines the other cells of that
 * particular input, including a NULL-extended row. Carry a referenced cell
 * in the existing group tuple so every aggregation path sees the same value. */
static db_status_t dependent_group_slot(db_stmt_t *s, const db_instruction_t *ins, size_t *slot)
{
    size_t source, start, i;
    db_table_t *table;
    db_join_t *join;
    char *alias;
    db_group_key_t *group, extra;
    db_instruction_t *key;
    db_column_t *column;
    db_status_t status;
    table = s->table;
    start = 0;
    alias = s->alias;
    for (source = 0; table; source++) {
        if (ins->op == OP_ROW_ID ? source == ins->index :
            (ins->index >= start && ins->index - start < ds_vec_size(&table->columns))) break;
        if (source == ds_vec_size(&s->joins)) { table = NULL; break; }
        join = (db_join_t *)ds_vec_at(&s->joins, source);
        table = join->table;
        start = join->start;
        alias = join->alias;
    }
    for (i = 0; table && i < ds_vec_size(&s->groups); i++) {
        group = (db_group_key_t *)ds_vec_at(&s->groups, i);
        key = single_instruction(group->program);
        if (!key || group->nulled) continue;
        if (key->op == OP_ROW_ID && key->index == source) break;
        if (key->op == OP_COLUMN && table->primary != DB_NONE && key->index == start + table->primary) break;
    }
    if (!table || i == ds_vec_size(&s->groups))
        return db_fail(s->db, DB_TYPE, ins->offset, "column must be grouped or aggregated");
    if (ds_vec_size(&s->groups) == DB_MAX_COLUMNS)
        return db_fail(s->db, DB_LIMIT, ins->offset, "group tuple column limit exceeded");
    memset(&extra, 0, sizeof(extra));
    extra.expr = (db_expr_t *)db_arena_alloc(s, sizeof(*extra.expr));
    if (!extra.expr) return db_alloc_error(s->db);
    extra.expr->op = ins->op;
    extra.expr->offset = ins->offset;
    extra.expr->qualifier = alias;
    if (ins->op == OP_COLUMN) {
        column = (db_column_t *)ds_vec_at(&table->columns, ins->index - start);
        extra.expr->name = column->name;
    }
    status = program_new(s, extra.expr, &extra.program, 0, 0);
    if (status != DB_OK) return status;
    *slot = ds_vec_size(&s->groups);
    if (ds_vec_push(&s->groups, &extra) != DS_OK) return db_alloc_error(s->db);
    return DB_OK;
}

/* A complete postfix expression matches a subtree. Replace the largest
 * matching grouping key at each position. The result can now execute
 * directly on the stored key tuple, even if source rows differ. */
static db_status_t bind_group_output(db_stmt_t *s, db_program_t *program)
{
    size_t read, write, j, width, best, slot, *moved;
    db_group_key_t *key;
    db_instruction_t ins;
    if (!program) return DB_OK;
    /* A CASE operand reference measures its distance anew. */
    moved = NULL;
    for (j = 0; j < ds_vec_size(&program->code); j++)
        if (((db_instruction_t *)ds_vec_at(&program->code, j))->op == OP_CASE_VALUE) break;
    if (j < ds_vec_size(&program->code)) {
        moved = (size_t *)db_alloc(s->db, ds_vec_size(&program->code) * sizeof(*moved));
        if (!moved) return db_alloc_error(s->db);
    }
    read = write = 0;
    while (read < ds_vec_size(&program->code)) {
        best = slot = 0;
        for (j = 0; j < ds_vec_size(&s->groups); j++) {
            key = (db_group_key_t *)ds_vec_at(&s->groups, j);
            width = ds_vec_size(&key->program->code);
            if (width > best && matches_code(program, read, key->program)) {
                best = width;
                slot = j;
            }
        }
        ins = *(db_instruction_t *)ds_vec_at(&program->code, read);
        if (!best && (ins.op == OP_COLUMN || ins.op == OP_ROW_ID)) {
            db_status_t status;
            status = dependent_group_slot(s, &ins, &slot);
            if (status != DB_OK) { db_free(s->db, moved); return status; }
            best = 1;
        }
        if (best) {
            ins.op = OP_GROUP;
            ins.index = slot;
        } else if (ins.op == OP_CASE_VALUE && moved) ins.index = write - moved[read - ins.index];
        for (j = 0; moved && j < (best ? best : 1); j++) moved[read + j] = write;
        read += best ? best : 1;
        *(db_instruction_t *)ds_vec_at(&program->code, write++) = ins;
    }
    db_free(s->db, moved);
    ds_vec_resize(&program->code, write, NULL);
    return DB_OK;
}

/* GROUPING(a, b) is a constant per grouping set: bit 1 marks an argument
 * this set leaves out, the last argument being the lowest bit. After
 * bind_group_output each argument must be a single grouping key read. */
static db_status_t grouping_masks(db_stmt_t *s, db_program_t *program, int grouped)
{
    db_instruction_t *code;
    db_group_key_t *key;
    size_t i, j, n;
    unsigned long mask;
    if (!program) return DB_OK;
    code = (db_instruction_t *)ds_vec_data(&program->code);
    for (i = 0; i < ds_vec_size(&program->code); i++) {
        if (code[i].op != OP_GROUPING) continue;
        n = code[i].index;
        if (!grouped || n > i)
            return db_fail(s->db, DB_TYPE, code[i].offset, "GROUPING requires grouped output");
        for (mask = 0, j = 0; j < n; j++) {
            if (code[i - n + j].op != OP_GROUP)
                return db_fail(s->db, DB_TYPE, code[i].offset, "GROUPING arguments must be grouping expressions");
            key = (db_group_key_t *)ds_vec_at(&s->groups, code[i - n + j].index);
            if (key->nulled) mask |= 1UL << (n - 1 - j);
        }
        code[i].value.type = DB_INTEGER;
        code[i].value.u.basic.integer = (long)mask;
    }
    return DB_OK;
}

static db_status_t bind_grouping(db_stmt_t *s)
{
    size_t i;
    db_status_t status;
    db_order_t *key;
    db_projection_t *p;
    for (i = 0; i < ds_vec_size(&s->projections); i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (p->window) continue;
        status = bind_group_output(s, p->program);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&s->order); i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        if (key->window) continue;
        status = bind_group_output(s, key->program);
        if (status != DB_OK) return status;
    }
    /* Window arguments and keys run once per group, like projections. */
    for (i = 0; i < ds_vec_size(&s->window_inputs); i++) {
        db_window_input_t *input;
        input = (db_window_input_t *)ds_vec_at(&s->window_inputs, i);
        status = bind_group_output(s, input->program);
        if (status != DB_OK) return status;
    }
    return bind_group_output(s, s->having_predicate);
}

/* MySQL's MATCH ... AGAINST as a condition, alone or under AND, OR and
 * NOT: its relevance above zero. */
static db_status_t match_truth(db_stmt_t *s, db_expr_t *e)
{
    db_expr_t *score, *zero;
    db_status_t status;
    if (!e) return DB_OK;
    if (e->op == OP_AND || e->op == OP_OR) {
        status = match_truth(s, e->left);
        return status == DB_OK ? match_truth(s, e->right) : status;
    }
    if (e->op == OP_NOT) return match_truth(s, e->left);
    if (e->op != OP_MATCH_AGAINST) return DB_OK;
    score = (db_expr_t *)db_arena_alloc(s, sizeof(*score));
    zero = (db_expr_t *)db_arena_alloc(s, sizeof(*zero));
    if (!score || !zero) return db_alloc_error(s->db);
    *score = *e;
    score->next = NULL;
    memset(zero, 0, sizeof(*zero));
    zero->op = OP_LITERAL;
    zero->offset = e->offset;
    zero->value.type = DB_INTEGER;
    e->op = OP_GT;
    e->left = score;
    e->right = zero;
    e->index = 0;
    return DB_OK;
}

/* A quoted string value compared with column, when the column is of a
 * PostgreSQL type kept as text (uuid, an address): its normal form in the
 * statement's tree too, where keyed lookups and ranges read it, as the
 * program's literal has it (db_check_program). */
/* A NOT NULL column an INSERT leaves without a value or default:
 * PostgreSQL's 23502 for its rows' NULL. */
static db_status_t omitted_column(db_stmt_t *s, const db_table_t *t, size_t column)
{
    const db_column_t *c;
    char message[200];
    c = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, column);
    sprintf(message, "null value in column \"%.63s\" of relation \"%.63s\" violates not-null constraint", c->name,
            db_bare_name(t->name));
    return db_violation(s->db, "23502", message, NULL, t, c->name, NULL);
}

static db_status_t pg_operand(db_stmt_t *s, const db_expr_t *column, db_expr_t *value)
{
    const db_column_t *c;
    char normal[DB_PG_TEXT], *kept, *grown;
    size_t n;
    db_status_t status;
    if (column->op != OP_COLUMN || value->op != OP_LITERAL || !value->untyped || value->value.type != DB_TEXT)
        return DB_OK;
    c = db_slot_column(s, column->index);
    if (!c || c->type != DB_TEXT || !c->pg_type || c->pg_type == DB_PG_JSON) return DB_OK;
    status = db_pg_normal(s->db, c->pg_type, &value->value.u.basic.text, value->offset, normal, &n, &grown);
    if (status != DB_OK || n == DB_NONE) return status;
    kept = db_arena_copy(s, grown ? grown : normal, n);
    db_free(s->db, grown);
    if (!kept) return db_alloc_error(s->db);
    kept[n] = '\0';
    value->value.u.basic.text.data = kept;
    value->value.u.basic.text.size = n;
    return DB_OK;
}

static db_status_t pg_operands(db_stmt_t *s, db_expr_t *expr, size_t depth)
{
    db_expr_t *arg;
    db_status_t status;
    if (!expr || depth > 64 || expr->op == OP_SUBQUERY) return DB_OK;
    status = DB_OK;
    if (expr->op >= OP_EQ && expr->op <= OP_NOT_DISTINCT && expr->left && expr->right) {
        status = pg_operand(s, expr->left, expr->right);
        if (status == DB_OK) status = pg_operand(s, expr->right, expr->left);
    } else if ((expr->op == OP_IN || expr->op == OP_ANY_VALUES || expr->op == OP_ALL_VALUES ||
                expr->op == OP_BETWEEN || expr->op == OP_BETWEEN_SYMMETRIC) && expr->left) {
        for (arg = expr->left->next; arg && status == DB_OK; arg = arg->next) status = pg_operand(s, expr->left, arg);
    }
    for (arg = expr->left; arg && status == DB_OK; arg = arg->next) status = pg_operands(s, arg, depth + 1);
    if (status == DB_OK) status = pg_operands(s, expr->right, depth + 1);
    return status;
}

static db_status_t bind_predicate(db_stmt_t *s, db_expr_t *expr, db_program_t **out, int aggregates, size_t depth)
{
    db_status_t status;
    if (!expr) return DB_OK;
    status = match_truth(s, expr);
    if (status != DB_OK) return status;
    status = program_new(s, expr, out, aggregates, depth);
    if (status == DB_OK) status = pg_operands(s, expr, 0);
    if (status != DB_OK) return status;
    (*out)->condition = 1;
    if ((*out)->type != DB_BOOLEAN && (*out)->type != DB_NULL && (*out)->type != DB_UNKNOWN)
        return db_fail(s->db, DB_TYPE, expr->offset, "predicate requires BOOLEAN");
    return DB_OK;
}

/* Stage zero is the left input. A later stage owns every slot up to the
 * next input, including widened or coalesced USING result slots. */
static size_t filter_stage(db_stmt_t *s, const db_expr_t *expr)
{
    size_t i, child, stage;
    db_op_t op;
    const db_expr_t *arg;
    op = expr->op;
    if (op == OP_LITERAL || op == OP_PARAM || op == OP_OUTER || op == OP_VARIABLE) return 0;
    if (op == OP_ROW_ID) return expr->index;
    if (op == OP_COLUMN) {
        i = ds_vec_size(&s->joins);
        while (i && expr->index < ((db_join_t *)ds_vec_at(&s->joins, i-1))->start) i--;
        return i;
    }
    /* IN of an uncorrelated query: its rows are made once, and finding a
     * value among them fails on nothing. */
    if (op == OP_SUBQUERY) {
        const db_derived_t *d;
        d = expr->value.u.query;
        if (!d || d->kind != SOURCE_ANY || d->comparison != OP_EQ || d->correlated || d->row_width ||
            !expr->left || expr->left->next)
            return DB_NONE;
        return filter_stage(s, expr->left);
    }
    /* LIKE with a literal pattern without ESCAPE, and no backslash in it
     * to escape: nothing it could fail on. */
    if ((op == OP_LIKE || op == OP_ILIKE) && expr->left && expr->left->next && !expr->left->next->next) {
        arg = expr->left->next;
        if (arg->op != OP_LITERAL || arg->value.type != DB_TEXT ||
            (arg->value.u.basic.text.size && memchr(arg->value.u.basic.text.data, '\\', arg->value.u.basic.text.size)))
            return DB_NONE;
        return filter_stage(s, expr->left);
    }
    if (!(op >= OP_NOT && op <= OP_IS_NOT_UNKNOWN) &&
        !(op >= OP_EQ && op <= OP_OR) &&
        !(op >= OP_ROW_COMPARE && op <= OP_BETWEEN_SYMMETRIC) && !DB_JSONB_READ(op)) return DB_NONE;
    stage = expr->right ? filter_stage(s, expr->right) : 0;
    for (arg = expr->left; arg && stage != DB_NONE; arg = arg->next) {
        child = filter_stage(s, arg);
        if (child > stage) stage = child;
    }
    return stage;
}

static int has_early_filter(db_stmt_t *s, const db_expr_t *expr)
{
    if (expr->op == OP_AND)
        return has_early_filter(s, expr->left) || has_early_filter(s, expr->right);
    return filter_stage(s, expr) < ds_vec_size(&s->joins);
}

static db_status_t assign_filter(db_stmt_t *s, db_expr_t *expr)
{
    size_t stage;
    db_stage_filter_t *filter, **list;
    db_status_t status;
    stage = filter_stage(s, expr);
    if (stage && expr->op == OP_AND) {
        status = assign_filter(s, expr->left);
        return status == DB_OK ? assign_filter(s, expr->right) : status;
    }
    filter = (db_stage_filter_t *)db_arena_alloc(s, sizeof(*filter));
    if (!filter) return db_alloc_error(s->db);
    if (expr == s->where) filter->program = s->predicate;
    else {
        status = bind_predicate(s, expr, &filter->program, 0, 0);
        if (status != DB_OK) return status;
    }
    list = stage ? &((db_join_t *)ds_vec_at(&s->joins, stage-1))->output_filters : &s->left_filters;
    filter->next = *list;
    *list = filter;
    return DB_OK;
}

/* Place safe WHERE conjuncts after the earliest complete input prefix.
 * OR and tuple comparisons move as units. Retain the original execution
 * order for expressions that may throw, and for right-preserving joins. */
static size_t conjuncts_of(db_expr_t *e, db_expr_t **out, size_t room);

static db_status_t plan_join_filters(db_stmt_t *s)
{
    db_expr_t *conjuncts[64];
    size_t i, count, stage;
    db_join_t *join;
    db_status_t status;
    if (!s->where || !ds_vec_size(&s->joins) || s->preserves_right) return DB_OK;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->on && filter_stage(s, join->on) == DB_NONE) return DB_OK;
    }
    if (filter_stage(s, s->where) != DB_NONE) {
        if (!has_early_filter(s, s->where)) return DB_OK;
        status = assign_filter(s, s->where);
        if (status == DB_OK) s->predicate = NULL;
        return status;
    }
    /* A conjunct no stage reads (a subquery's): WHERE stays whole after
     * the joins, and the conjuncts of the tables before the last join
     * filter there first too. */
    count = conjuncts_of(s->where, conjuncts, 64);
    for (i = 0; i < count; i++) {
        stage = filter_stage(s, conjuncts[i]);
        if (stage == DB_NONE || stage >= ds_vec_size(&s->joins)) continue;
        status = assign_filter(s, conjuncts[i]);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Every conjunct must hold. A lookup can narrow candidates while the
 * complete predicate still checks residual conditions and LEFT JOIN matches. */
db_status_t db_join_add_key(db_stmt_t *s, db_join_t *join, size_t left, size_t right,
                            int nulls_match, size_t merged, db_type_t merged_type, int collation)
{
    db_join_key_t *key;
    mark_page_column(s, left);
    if (join->table->disk) join->page_columns[right] = 1;
    if (join->probe == DB_NONE || right == join->table->primary) {
        join->probe = left;
        join->hash_column = right == join->table->primary ? DB_NONE : right;
        join->nulls_match = nulls_match;
    }
    for (key = join->keys; key; key = key->next)
        if (key->left == left && key->right == right) {
            key->nulls_match = key->nulls_match && nulls_match;
            return DB_OK;
        }
    /* Extra ON conjuncts are still evaluated by the residual predicate. */
    if (join->key_count == DB_MAX_COLUMNS) return DB_OK;
    key = (db_join_key_t *)db_arena_alloc(s, sizeof(*key));
    if (!key) return db_alloc_error(s->db);
    key->left = left;
    key->right = right;
    key->nulls_match = nulls_match;
    key->merged = merged;
    key->merged_type = merged_type;
    key->collation = collation;
    key->next = join->keys;
    join->keys = key;
    join->key_count++;
    return DB_OK;
}

void db_join_key_approx(db_join_t *join, size_t left, size_t right)
{
    db_join_key_t *key;
    for (key = join->keys; key; key = key->next)
        if (key->left == left && key->right == right) key->approx = 1;
}

/* Constant for one execution. An outer reference is constant for one
 * evaluation of its subquery, which re-executes when the value changes. */
static int is_bound_value(const db_expr_t *expr)
{
    return expr->op == OP_LITERAL || expr->op == OP_PARAM || expr->op == OP_OUTER || expr->op == OP_VARIABLE;
}

/* No input column, aggregate, window or subquery: the value is fixed for
 * one execution of the statement, as the clock is (read once, before). */
static int constant_tree(const db_expr_t *expr, size_t depth)
{
    const db_expr_t *arg;
    if (!expr || depth > 64) return 0;
    if (expr->op == OP_LITERAL || expr->op == OP_PARAM || expr->op == OP_OUTER || expr->op == OP_VARIABLE ||
        expr->op == OP_CLOCK) return 1;
    if (expr->op < OP_NEG || expr->op == OP_SUBQUERY || expr->op == OP_NEXTVAL || expr->op == OP_CURRVAL ||
        expr->op == OP_SETVAL || expr->op == OP_SET_CONFIG || expr->op == OP_ADVISORY || expr->op == OP_RAISE_ERROR ||
        (expr->op == OP_CQL && db_cql_volatile((int)expr->value.u.basic.integer)) ||
        (expr->op == OP_CONTRIB && db_contrib_volatile((int)expr->value.u.basic.integer))) return 0;
    for (arg = expr->left; arg; arg = arg->next)
        if (!constant_tree(arg, depth + 1)) return 0;
    return !expr->right || constant_tree(expr->right, depth + 1);
}

static int has_outer(const db_expr_t *expr)
{
    const db_expr_t *arg;
    if (!expr) return 0;
    if (expr->op == OP_OUTER) return 1;
    for (arg = expr->left; arg; arg = arg->next)
        if (has_outer(arg)) return 1;
    return has_outer(expr->right);
}

static void plan_id_range(db_stmt_t *s, db_expr_t *expr)
{
    db_expr_t *source, *bound;
    int lower, open;
    if (s->symmetric_range) return;
    source = expr->left;
    if (expr->op == OP_BETWEEN_SYMMETRIC) {
        if (source->op != OP_ROW_ID || source->index) return;
        bound = source->next;
        if (!is_bound_value(bound) || !is_bound_value(bound->next)) return;
        s->lower_id = bound;
        s->upper_id = bound->next;
        s->lower_open = s->upper_open = 0;
        s->symmetric_range = 1;
        return;
    }
    if (expr->op == OP_BETWEEN) {
        if (source->op != OP_ROW_ID || source->index) return;
        bound = source->next;
        if (is_bound_value(bound)) { s->lower_id = bound; s->lower_open = 0; }
        bound = bound->next;
        if (is_bound_value(bound)) { s->upper_id = bound; s->upper_open = 0; }
        return;
    }
    if (expr->op < OP_LT || expr->op > OP_GE) return;
    lower = expr->op == OP_GT || expr->op == OP_GE;
    open = expr->op == OP_GT || expr->op == OP_LT;
    bound = expr->right;
    if (is_bound_value(source)) {
        source = expr->right;
        bound = expr->left;
        lower = !lower;
    }
    if (source->op != OP_ROW_ID || source->index || !is_bound_value(bound)) return;
    if (lower) { s->lower_id = bound; s->lower_open = open; }
    else { s->upper_id = bound; s->upper_open = open; }
}

/* The resident key range can also try a sum or difference of two bound
 * integers. Keep point probes and paged cursors on their own operands. */
static int key_range_operand(const db_stmt_t *s, const db_expr_t *expr)
{
    if (is_bound_value(expr)) return 1;
    return s->kind == ST_SELECT && !s->table->disk && (expr->op == OP_ADD || expr->op == OP_SUB) &&
           expr->left && expr->right && (expr->left->op == OP_LITERAL || expr->left->op == OP_PARAM) &&
           (expr->right->op == OP_LITERAL || expr->right->op == OP_PARAM);
}

/* Record one primary-key interval. AND terms can tighten it independently
 * through the residual predicate, even if they target a different column. */
static void plan_page_key(db_stmt_t *s, db_expr_t *expr)
{
    db_expr_t *column, *bound;
    db_op_t op;
    int reversed, less;
    if (!s->table || s->series || s->info || s->table->primary == DB_NONE ||
        s->page_key_symmetric) return;
    op = expr->op;
    column = expr->left;
    if (op == OP_BETWEEN || op == OP_BETWEEN_SYMMETRIC) {
        if (column->op != OP_COLUMN || column->index != s->table->primary) return;
        bound = column->next;
        if (!key_range_operand(s, bound) || !key_range_operand(s, bound->next)) return;
        s->page_key_lower = bound;
        s->page_key_upper = bound->next;
        s->page_lo_open = s->page_hi_open = 0;
        s->page_key_symmetric = op == OP_BETWEEN_SYMMETRIC;
        return;
    }
    if (op != OP_EQ && op != OP_NOT_DISTINCT && (op < OP_LT || op > OP_GE)) return;
    reversed = column->op != OP_COLUMN;
    bound = reversed ? column : expr->right;
    if (reversed) column = expr->right;
    if (column->op != OP_COLUMN || column->index != s->table->primary) return;
    if (op == OP_EQ || op == OP_NOT_DISTINCT) {
        if (!is_bound_value(bound)) return;
        s->page_key_lower = s->page_key_upper = bound;
        s->page_lo_open = s->page_hi_open = 0;
    } else {
        if (!key_range_operand(s, bound)) return;
        less = op == OP_LT || op == OP_LE;
        if (less != reversed) {
            s->page_key_upper = bound;
            s->page_hi_open = op == OP_LT || op == OP_GT;
        } else {
            s->page_key_lower = bound;
            s->page_lo_open = op == OP_LT || op == OP_GT;
        }
    }
}

/* Whether the conjuncts of expr are exactly the primary key comparisons
 * that set the page key bounds: one lower and one upper at most, each
 * the bound plan_page_key took. Rows inside the bounds then satisfy it. */
static int key_terms(const db_stmt_t *s, const db_expr_t *expr, int *lower, int *upper)
{
    const db_expr_t *column, *bound;
    int reversed, less;
    if (expr->op == OP_AND)
        return key_terms(s, expr->left, lower, upper) && key_terms(s, expr->right, lower, upper);
    column = expr->left;
    if (!column) return 0;
    if (expr->op == OP_BETWEEN) {
        if (column->op != OP_COLUMN || column->index != s->table->primary) return 0;
        if (column->next != s->page_key_lower || column->next->next != s->page_key_upper) return 0;
        ++*lower;
        ++*upper;
        return 1;
    }
    if (expr->op != OP_EQ && expr->op != OP_NOT_DISTINCT && (expr->op < OP_LT || expr->op > OP_GE)) return 0;
    reversed = column->op != OP_COLUMN;
    bound = reversed ? column : expr->right;
    if (reversed) column = expr->right;
    if (!column || column->op != OP_COLUMN || column->index != s->table->primary) return 0;
    if (expr->op == OP_EQ || expr->op == OP_NOT_DISTINCT) {
        if (bound != s->page_key_lower || bound != s->page_key_upper) return 0;
        ++*lower;
        ++*upper;
        return 1;
    }
    less = expr->op == OP_LT || expr->op == OP_LE;
    if (less != reversed) {
        if (bound != s->page_key_upper) return 0;
        ++*upper;
    } else {
        if (bound != s->page_key_lower) return 0;
        ++*lower;
    }
    return 1;
}

static int plan_range_decides(const db_stmt_t *s)
{
    int lower, upper;
    if (!s->where || !s->table || s->table->primary == DB_NONE || s->page_key_symmetric ||
        (!s->page_key_lower && !s->page_key_upper)) return 0;
    lower = upper = 0;
    return key_terms(s, s->where, &lower, &upper) && lower <= 1 && upper <= 1;
}

/* An expression a join can compute from its prefix: earlier columns,
 * literals and deterministic operators, no parameters or subqueries. */
static int prefix_expression(const db_expr_t *expr, size_t start, size_t depth)
{
    const db_expr_t *arg;
    if (!expr || depth > 32) return 0;
    if (expr->op == OP_COLUMN) return expr->index < start;
    if (expr->op == OP_LITERAL) return 1;
    if (expr->op < OP_NEG || expr->op > OP_OR || expr->op == OP_AND ||
        (expr->op >= OP_IS_NULL && expr->op <= OP_IS_NOT_UNKNOWN)) {
        if (expr->op != OP_CAST && expr->op != OP_ABS && expr->op != OP_MOD && expr->op != OP_CONCAT &&
            expr->op != OP_PIPE && expr->op != OP_UPPER && expr->op != OP_LOWER && expr->op != OP_COALESCE)
            return 0;
    }
    for (arg = expr->left; arg; arg = arg->next)
        if (!prefix_expression(arg, start, depth + 1)) return 0;
    return !expr->right || prefix_expression(expr->right, start, depth + 1);
}

/* right_column = expression of earlier columns: hash or primary-key
 * probes use the expression's value when its type is the column's. */
static db_status_t plan_computed_key(db_stmt_t *s, db_join_t *join, db_expr_t *expr, db_expr_t *column)
{
    db_join_computed_t *computed;
    db_program_t *program;
    db_column_t *col;
    db_status_t status;
    if (join->derived || join->info || join->lateral_refs || join->natural || join->using_columns ||
        column->index - join->start >= join->width || !prefix_expression(expr, join->start, 0)) return DB_OK;
    col = (db_column_t *)ds_vec_at(&join->table->columns, column->index - join->start);
    if (col->type != DB_INTEGER && col->type != DB_BIGINT && col->type != DB_DECIMAL && col->type != DB_DATE)
        return DB_OK;
    status = program_new(s, expr, &program, 0, 0);
    if (status != DB_OK) return status;
    if (program->type != (int)col->type) return DB_OK;
    computed = (db_join_computed_t *)db_arena_alloc(s, sizeof(*computed));
    if (!computed) return db_alloc_error(s->db);
    computed->program = program;
    computed->slot = DB_NONE;
    computed->next = join->computed;
    join->computed = computed;
    /* The hidden slots follow every join's columns: numbered after binding. */
    computed->slot = s->computed_slots++;
    return db_join_add_key(s, join, DB_NONE - 1 - computed->slot, column->index - join->start, 0, DB_NONE, DB_NULL,
                           column->collation);
}

static db_status_t plan_comparison(db_stmt_t *s, db_join_t *join, db_expr_t *expr)
{
    db_expr_t *column, *key;
    db_status_t status;
    if (!join) plan_page_key(s, expr);
    if (expr->op != OP_EQ && expr->op != OP_NOT_DISTINCT) {
        if (!join && s->table) plan_id_range(s, expr);
        return DB_OK;
    }
    column = expr->left; key = expr->right;
    if (!join) {
        if (s->lookup || !s->table) return DB_OK;
        if (constant_tree(column, 0)) {
            column = expr->right; key = expr->left;
        }
        if (!constant_tree(key, 0)) return DB_OK;
        if (!is_bound_value(key)) {
            /* A computed key needs a resident table and an evaluation. */
            if (s->table->disk || column->op != OP_COLUMN || column->index != s->table->primary ||
                expr->op != OP_EQ) return DB_OK;
            return program_new(s, key, &s->lookup_program, 0, 0) == DB_OK ?
                   (s->lookup = key, DB_OK) : s->db->error.code;
        }
        if (column->op == OP_ROW_ID && column->index == 0) {
            s->lookup_row_id = 1;
            s->lookup = key;
        } else if (!s->table->disk && column->op == OP_COLUMN && column->index == s->table->primary)
            s->lookup = key;
        return DB_OK;
    }
    if (column->op != OP_COLUMN || key->op != OP_COLUMN) {
        if (expr->op != OP_EQ) return DB_OK;
        if (column->op == OP_COLUMN && column->index >= join->start && key->op != OP_COLUMN)
            return plan_computed_key(s, join, key, column);
        if (key->op == OP_COLUMN && key->index >= join->start && column->op != OP_COLUMN)
            return plan_computed_key(s, join, column, key);
        return DB_OK;
    }
    if (column->index < join->start) { column = expr->right; key = expr->left; }
    if (key->index >= join->start || column->index < join->start) return DB_OK;
    /* A datetime with a time zone beside one without compares through
     * the session's zone; as a hash or probe key it would not. */
    if (db_zone_mixed(key->value.type, column->value.type)) return DB_OK;
    status = db_join_add_key(s, join, key->index, column->index - join->start,
                             expr->op == OP_NOT_DISTINCT, DB_NONE, DB_NULL,
                             key->collation ? key->collation : column->collation);
    if (status == DB_OK && db_mixed_exact_approx(key->value.type, column->value.type))
        db_join_key_approx(join, key->index, column->index - join->start);
    return status;
}


static db_expr_t *advance_operand(db_expr_t *arg, size_t count)
{
    while (count--) arg = arg->next;
    return arg;
}

/* Index access narrows the candidate set. The original tuple predicate
 * still decides equality, NULL handling and lexicographic tie breaks. */
static db_status_t plan_tuple(db_stmt_t *s, db_join_t *join, db_expr_t *expr)
{
    db_expr_t pair, *left, *right, *hi;
    size_t width, i;
    db_op_t cmp;
    db_status_t status;
    memset(&pair, 0, sizeof(pair));
    left = expr->left;
    if (expr->op == OP_ROW_COMPARE) {
        width = expr->index/2;
        right = advance_operand(left, width);
        cmp = (db_op_t)expr->value.u.basic.integer;
        if (cmp == OP_EQ || cmp == OP_NOT_DISTINCT) {
            pair.op = cmp;
            for (i = 0; i < width; i++) {
                pair.left = left;
                pair.right = right;
                status = plan_comparison(s, join, &pair);
                if (status != DB_OK) return status;
                left = left->next;
                right = right->next;
            }
            return DB_OK;
        }
        if (join || cmp < OP_LT || cmp > OP_GE) return DB_OK;
        pair.left = left;
        pair.right = right;
        pair.op = (cmp == OP_LT || cmp == OP_LE) ? OP_LE : OP_GE;
        return plan_comparison(s, NULL, &pair);
    }
    if (join || !s->table) return DB_OK;
    width = expr->value.u.row_test.width;
    right = advance_operand(left, width);
    hi = advance_operand(right, width);
    if (expr->op == OP_ROW_BETWEEN_SYMMETRIC) {
        if (!is_bound_value(right) || !is_bound_value(hi)) return DB_OK;
        if (left->op == OP_ROW_ID && !left->index && !s->symmetric_range) {
            s->lower_id = right;
            s->upper_id = hi;
            s->lower_open = s->upper_open = 0;
            s->symmetric_range = 1;
        } else if (left->op == OP_COLUMN && left->index == s->table->primary &&
                   !s->info && !s->series && !s->page_key_symmetric) {
            s->page_key_lower = right;
            s->page_key_upper = hi;
            s->page_lo_open = s->page_hi_open = 0;
            s->page_key_symmetric = 1;
        }
        return DB_OK;
    }
    pair.left = left;
    pair.right = right;
    pair.op = OP_GE;
    status = plan_comparison(s, NULL, &pair);
    if (status != DB_OK) return status;
    pair.right = hi;
    pair.op = OP_LE;
    return plan_comparison(s, NULL, &pair);
}

static db_status_t plan_equality(db_stmt_t *s, db_join_t *join, db_expr_t *expr)
{
    db_status_t status;
    if (!expr) return DB_OK;
    if (expr->op == OP_AND) {
        status = plan_equality(s, join, expr->left);
        return status == DB_OK ? plan_equality(s, join, expr->right) : status;
    }
    if (expr->op == OP_ROW_COMPARE || expr->op == OP_ROW_BETWEEN ||
        expr->op == OP_ROW_BETWEEN_SYMMETRIC) return plan_tuple(s, join, expr);
    return plan_comparison(s, join, expr);
}

/* Each outer reference of a LATERAL query reads the joined prefix: the
 * left input and earlier joins, never this join or later ones. */
/* The current type of the input row's slot-th column. */
const db_column_t *db_slot_column(db_stmt_t *s, size_t slot)
{
    db_join_t *join;
    size_t i, width;
    if (s->table && slot < s->left_width && slot < ds_vec_size(&s->table->columns))
        return (const db_column_t *)ds_vec_at(&s->table->columns, slot);
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->table && slot >= join->start && slot < join->start + join->width &&
            slot - join->start < ds_vec_size(&join->table->columns))
            return (const db_column_t *)ds_vec_at(&join->table->columns, slot - join->start);
    }
    /* An upsert's excluded row follows the table's (bind_column). */
    width = s->table ? ds_vec_size(&s->table->columns) : 0;
    if (s->kind == ST_INSERT && s->upsert && slot >= width && slot - width < width)
        return (const db_column_t *)ds_vec_at(&s->table->columns, slot - width);
    return NULL;
}

int db_slot_type(db_stmt_t *s, size_t slot)
{
    const db_column_t *c;
    c = db_slot_column(s, slot);
    return c ? (int)c->type : DB_UNKNOWN;
}

/* A derived table that is not LATERAL may still read enclosing queries
 * (7.6): its names skip this query's FROM clause and become outer
 * references, to the queries around it; or they are the parameters of the
 * function whose body this is, or the variables of the routine whose
 * statement this is. */
static db_status_t bind_enclosing(db_stmt_t *s, db_expr_t *ref)
{
    db_status_t status;
    if (ref->op != OP_COLUMN) return DB_OK;
    status = DB_NOT_FOUND;
    if (s->function_count) status = function_parameter(s, ref);
    if (status == DB_NOT_FOUND && s->correlated_scope) status = outer_reference(s, ref);
    if (status == DB_NOT_FOUND && s->routine_scope) status = routine_variable(s, ref);
    if (status == DB_NOT_FOUND) return db_fail(s->db, DB_NOT_FOUND, ref->offset, "unknown column");
    return status;
}

/* The first FROM item's references to enclosing queries. */
static db_status_t bind_left_refs(db_stmt_t *s)
{
    db_value_t types[DB_MAX_COLUMNS];
    db_expr_t *ref;
    size_t k, n;
    db_status_t status;
    n = s->left_derived->correlated;
    s->left_programs = (db_program_t **)db_arena_alloc(s, (n ? n : 1) * sizeof(*s->left_programs));
    if (!s->left_programs) return db_alloc_error(s->db);
    for (k = 0, ref = s->left_refs; ref && k < n; ref = ref->next, k++) {
        status = bind_enclosing(s, ref);
        if (status == DB_OK) status = program_new(s, ref, &s->left_programs[k], 0, 0);
        if (status != DB_OK) return status;
        db_value_clear(&types[k]);
        types[k].u.basic.integer = s->left_programs[k]->type;
        types[k].zone = (short)s->left_programs[k]->small;
    }
    db_correlate_types(s->left_derived, types);
    return DB_OK;
}

/* Set operation inputs that read names around the compound: their values,
 * computed in the compound's statement before each input runs. */
static db_status_t bind_arm_refs(db_stmt_t *s)
{
    db_value_t types[DB_MAX_COLUMNS];
    db_derived_t *d;
    db_expr_t *ref;
    size_t k, n;
    db_status_t status;
    for (d = s->sources; d; d = d->next) {
        if (!d->arm_label || !d->arm_refs) continue;
        n = d->correlated;
        d->arm_programs = (db_program_t **)db_arena_alloc(s, (n ? n : 1) * sizeof(*d->arm_programs));
        if (!d->arm_programs) return db_alloc_error(s->db);
        for (k = 0, ref = d->arm_refs; ref && k < n; ref = ref->next, k++) {
            status = bind_enclosing(s, ref);
            if (status == DB_OK) status = program_new(s, ref, &d->arm_programs[k], 0, 0);
            if (status != DB_OK) return status;
            db_value_clear(&types[k]);
            types[k].u.basic.integer = d->arm_programs[k]->type;
            types[k].zone = (short)d->arm_programs[k]->small;
        }
        db_correlate_types(d, types);
    }
    return DB_OK;
}

static db_status_t bind_lateral(db_stmt_t *s, db_join_t *join)
{
    db_value_t types[DB_MAX_COLUMNS];
    db_expr_t *ref;
    db_instruction_t *ins;
    size_t k, i, n;
    db_status_t status;
    n = join->derived->correlated;
    join->lateral = (db_program_t **)db_arena_alloc(s, (n ? n : 1) * sizeof(*join->lateral));
    if (!join->lateral) return db_alloc_error(s->db);
    for (k = 0, ref = join->lateral_refs; ref && k < n; ref = ref->next, k++) {
        status = join->enclosing ? bind_enclosing(s, ref) : DB_OK;
        if (status == DB_OK) status = program_new(s, ref, &join->lateral[k], 0, 0);
        if (status != DB_OK) return status;
        for (i = 0; i < ds_vec_size(&join->lateral[k]->code); i++) {
            ins = (db_instruction_t *)ds_vec_at(&join->lateral[k]->code, i);
            if ((ins->op == OP_COLUMN || ins->op == OP_ROW_ID) && ins->index >= join->start)
                return db_fail(s->db, DB_NOT_FOUND, ref->offset, "LATERAL can only read earlier FROM items");
        }
        db_value_clear(&types[k]);
        types[k].u.basic.integer = join->lateral[k]->type;
        types[k].zone = (short)join->lateral[k]->small;
    }
    db_correlate_types(join->derived, types);
    /* Re-materialized rows replace earlier ones, as with paged input. */
    s->transient_rows = 1;
    return DB_OK;
}

/* Computed join keys took placeholder slots DB_NONE - 1 - k while the
 * joined row was still growing; slot k now follows its last column. */
static void place_computed_keys(db_stmt_t *s)
{
    db_join_t *join;
    db_join_computed_t *computed;
    db_join_key_t *key;
    size_t i, low;
    if (!s->computed_slots) return;
    low = DB_NONE - s->computed_slots;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        for (computed = join->computed; computed; computed = computed->next)
            computed->slot = s->input_width + computed->slot;
        for (key = join->keys; key; key = key->next)
            if (key->left >= low && key->left != DB_NONE) key->left = s->input_width + (DB_NONE - 1 - key->left);
        if (join->probe >= low && join->probe != DB_NONE)
            join->probe = s->input_width + (DB_NONE - 1 - join->probe);
        if (join->unique || join->index_probe) {
            size_t k, n;
            n = join->unique ? join->unique->count : join->index_probe->count;
            for (k = 0; k < n; k++)
                if (join->unique_left[k] >= low && join->unique_left[k] != DB_NONE)
                    join->unique_left[k] = s->input_width + (DB_NONE - 1 - join->unique_left[k]);
        }
    }
}

/* A join's table or derived table, its place in the joined row and the
 * privilege to read it. */
static int merge_join_view(db_stmt_t *s, db_join_t *join);

static db_status_t bind_join_table(db_stmt_t *s, size_t i)
{
    db_join_t *join, *earlier;
    size_t j;
    db_status_t status;
    int merged;
    join = (db_join_t *)ds_vec_at(&s->joins, i);
    if (strcmp(s->alias, join->alias) == 0)
        return db_fail(s->db, DB_TYPE, 0, "duplicate table qualifier");
    for (j = 0; j < i; j++) {
        earlier = (db_join_t *)ds_vec_at(&s->joins, j);
        if (!earlier->hidden && strcmp(earlier->alias, join->alias) == 0)
            return db_fail(s->db, DB_TYPE, 0, "duplicate table qualifier");
    }
    merged = join->derived ? merge_join_view(s, join) : 0;
    if (merged < 0) return s->db->error.code;
    if (merged) {}
    else if (join->derived) {
        join->table = join->derived->table;
        join->width = ds_vec_size(&join->table->columns);
    } else {
        status = bind_table(s, join->name, join->alias, join->info, &join->table, &join->width);
        if (status != DB_OK) return status;
    }
    join->start = s->input_width;
    s->input_width += join->width;
    if (!join->info) {
        const char *key;
        key = join->merged_view ? join->merged_key : source_key(s, join->derived ? NULL : join->table, join->derived);
        if (key) db_require(s, key, NULL, PRIV_SELECT);
    }
    return DB_OK;
}

/* A join's LATERAL references and ON condition, and its keys. */

/* Equalities on every column of a resident table's UNIQUE key: probe its
 * map per prefix (select.c) rather than hash the whole table. Not for
 * RIGHT and FULL joins, which read every right row anyway, nor under
 * SERIALIZABLE, whose read tracking knows primary-key and hash probes. */
static void plan_unique_probe(db_stmt_t *s, db_join_t *join)
{
    size_t i, k;
    join->unique = NULL;
    if (join->hash_column == DB_NONE || join->key_count < 2 || join->lateral_refs || join->table->disk ||
        join->kind == JOIN_RIGHT || join->kind == JOIN_FULL || s->db->ssi || join->table->view_text)
        return;
    for (i = 0; i < ds_vec_size(&join->table->uniques); i++) {
        const db_unique_t *u;
        int covered;
        u = *(const db_unique_t *const *)ds_vec_at(&join->table->uniques, i);
        /* A deferrable key's map holds one of the rows a key may have. */
        if (u->overlaps || u->deferrable || u->count > join->key_count) continue;
        covered = 1;
        for (k = 0; covered && k < u->count; k++) {
            const db_join_key_t *key;
            for (key = join->keys; key; key = key->next)
                if (key->right == u->columns[k] && !key->nulls_match && key->collation == (int)u->collations[k] &&
                    key->merged == DB_NONE && !key->approx)
                    break;
            if (!key) covered = 0;
            else join->unique_left[k] = key->left;
        }
        if (covered) {
            join->unique = u;
            return;
        }
    }
}

static size_t readable_count(const db_table_t *t);
static db_index_t *readable_at(const db_table_t *t, size_t i);
static int make_companion(db_stmt_t *s, db_table_t *t, size_t column);
static int ordered_index(const db_index_t *ix);
static int plain_view_column(db_t *db, const db_table_t *t, size_t column);
static void plan_prefix_probe(db_stmt_t *s, db_join_t *join);

/* Equalities on every column of a resident table's index (CREATE INDEX)
 * with earlier columns: probe the chain of the prefix's key (select.c)
 * rather than hash the whole table, for the joins a UNIQUE key's map
 * serves. The index holds values as they are, so only under the default
 * collation; among several, the one of the most columns. */
static void plan_index_probe(db_stmt_t *s, db_join_t *join)
{
    size_t i, k, best, left[DB_MAX_COLUMNS];
    join->index_probe = NULL;
    join->probe_prefix = 0;
    if (join->unique || join->hash_column == DB_NONE || join->lateral_refs || join->table->disk ||
        join->derived || join->kind == JOIN_RIGHT || join->kind == JOIN_FULL || s->db->ssi ||
        join->table->view_text || s->kind != ST_SELECT)
        return;
    best = 0;
    for (i = 0; i < ds_vec_size(&join->table->indexes); i++) {
        const db_index_t *ix;
        int covered;
        ix = *(const db_index_t *const *)ds_vec_at(&join->table->indexes, i);
        if (ix->count <= best || (ix->options.method != DB_METHOD_BTREE && ix->options.method != DB_METHOD_HASH))
            continue;
        covered = 1;
        for (k = 0; covered && k < ix->count; k++) {
            const db_join_key_t *key;
            const db_column_t *column;
            column = (const db_column_t *)ds_vec_at(&join->table->columns, ix->columns[k]);
            if (column->type == DB_TEXT && column->collation) covered = 0;
            for (key = join->keys; covered && key; key = key->next)
                if (key->right == ix->columns[k] && !key->nulls_match && !key->collation && key->merged == DB_NONE &&
                    !key->approx)
                    break;
            if (!key) covered = 0;
            else left[k] = key->left;
        }
        if (covered) {
            join->index_probe = ix;
            memcpy(join->unique_left, left, ix->count * sizeof(*left));
            best = ix->count;
        }
    }
    if (!join->index_probe) plan_prefix_probe(s, join);
}

/* Else equalities on the first columns of an index's ordered view, or of
 * a composite key, whose companion is made for it: each prefix reads the
 * window of the pairs with its values (select.c, join_window). The
 * view's columns are of the kinds it orders (view_column's). */
static void plan_prefix_probe(db_stmt_t *s, db_join_t *join)
{
    size_t i, k, best, left[DB_MAX_COLUMNS];
    db_table_t *t;
    t = join->table;
    join->probe_prefix = 0;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        const db_unique_t *u;
        const db_join_key_t *key;
        u = *(const db_unique_t *const *)ds_vec_at(&t->uniques, i);
        if (u->companion || u->count < 2 || u->overlaps) continue;
        for (key = join->keys; key; key = key->next)
            if (key->right == u->columns[0] && !key->nulls_match && !key->collation && key->merged == DB_NONE &&
                !key->approx)
                break;
        if (key && plain_view_column(s->db, t, u->columns[0])) make_companion(s, t, u->columns[0]);
    }
    best = 0;
    for (i = 0; i < readable_count(t); i++) {
        const db_index_t *ix;
        size_t keys;
        ix = readable_at(t, i);
        if (!ix->count || !ordered_index(ix)) continue;
        keys = db_index_order_keys(ix);
        for (k = 0; k < keys && k < ix->count; k++) {
            const db_join_key_t *key;
            if (!plain_view_column(s->db, t, ix->columns[k])) break;
            for (key = join->keys; key; key = key->next)
                if (key->right == ix->columns[k] && !key->nulls_match && !key->collation && key->merged == DB_NONE &&
                    !key->approx)
                    break;
            if (!key) break;
            left[k] = key->left;
        }
        if (k <= best) continue;
        join->index_probe = ix;
        join->probe_prefix = k;
        memcpy(join->unique_left, left, k * sizeof(*left));
        best = k;
    }
}

static db_status_t bind_join_condition(db_stmt_t *s, size_t i)
{
    db_join_t *join;
    size_t prefix_columns;
    db_status_t status;
    join = (db_join_t *)ds_vec_at(&s->joins, i);
    if (join->lateral_refs) {
        status = bind_lateral(s, join);
        if (status != DB_OK) return status;
    }
    prefix_columns = ds_vec_size(&s->visible);
    if (s->has_named_joins) {
        status = db_visible_join(s, join);
        if (status != DB_OK) return status;
    }
    status = bind_predicate(s, join->on, &join->predicate, 0, 0);
    if (status != DB_OK) return status;
    status = plan_equality(s, join, join->on);
    if (status != DB_OK) return status;
    plan_unique_probe(s, join);
    plan_index_probe(s, join);
    /* A hash or key probe of INTEGERs finds exactly the rows a lone
     * equality accepts (joined_next checks the types). */
    join->keys_decide = join->on && join->on->op == OP_EQ && join->key_count == 1 && !join->natural &&
                        !join->using_columns;
    if (join->lateral_refs) {
        /* The right input changes with each prefix: scan it. */
        join->probe = join->hash_column = DB_NONE;
        join->scan_only = 1;
    }
    if (join->kind == JOIN_SEMI || join->kind == JOIN_ANTI) {
        join->hidden = 1;
        ds_vec_resize(&s->visible, prefix_columns, NULL);
    }
    if (db_table_evictable(s->db, join->table)) s->transient_rows = 1;
    if (join->table->disk) {
        s->transient_rows = 1;
        join->page_probe = join->probe != DB_NONE && join->hash_column == DB_NONE &&
                           (db_disk_keys_ordered(join->table) || (db_disk_indexed(join->table) &&
                            join->kind != JOIN_FULL && join->kind != JOIN_RIGHT));
    }
    return DB_OK;
}

/* The FROM item every column reference of an unbound expression reads,
 * when it is an expression prefix_expression would accept: DB_NONE - 1
 * when it reads none, DB_NONE when more than one or another shape. */
static size_t expr_source(const db_stmt_t *s, const db_expr_t *expr, size_t depth)
{
    const db_expr_t *arg;
    size_t source, other;
    if (!expr || depth > 32) return DB_NONE;
    if (expr->op == OP_COLUMN) return column_source(s, expr);
    if (expr->op == OP_LITERAL) return DB_NONE - 1;
    if (expr->op < OP_NEG || expr->op > OP_OR || expr->op == OP_AND ||
        (expr->op >= OP_IS_NULL && expr->op <= OP_IS_NOT_UNKNOWN)) {
        if (expr->op != OP_CAST && expr->op != OP_ABS && expr->op != OP_MOD && expr->op != OP_CONCAT &&
            expr->op != OP_PIPE && expr->op != OP_UPPER && expr->op != OP_LOWER && expr->op != OP_COALESCE)
            return DB_NONE;
    }
    source = DB_NONE - 1;
    for (arg = expr->left; ; arg = arg->next) {
        if (!arg) {
            if (!expr->right || arg == expr->right) break;
            arg = expr->right;
        }
        other = expr_source(s, arg, depth + 1);
        if (other == DB_NONE) return DB_NONE;
        if (other != DB_NONE - 1) {
            if (source != DB_NONE - 1 && source != other) return DB_NONE;
            source = other;
        }
        if (arg == expr->right) break;
    }
    return source;
}

static db_expr_t *and_node(db_stmt_t *s, db_expr_t *left, db_expr_t *right)
{
    db_expr_t *expr;
    if (!left) return right;
    expr = (db_expr_t *)db_arena_alloc(s, sizeof(*expr));
    if (!expr) return NULL;
    memset(expr, 0, sizeof(*expr));
    expr->op = OP_AND;
    expr->offset = left->offset;
    expr->left = left;
    expr->right = right;
    return expr;
}

/* Whether two parse trees (unbound) say the same deterministic thing:
 * columns, literals, parameters and the operators of comparisons and
 * arithmetic over them, nothing that could give another value when
 * evaluated again or less often. */
static int same_term(const db_expr_t *a, const db_expr_t *b, size_t depth)
{
    const db_expr_t *x, *y;
    if (!a || !b) return a == b;
    if (depth > 32 || a->op != b->op || a->index != b->index) return 0;
    switch (a->op) {
    case OP_COLUMN:
        return a->name && b->name && !strcmp(a->name, b->name) &&
               (a->qualifier ? b->qualifier && !strcmp(a->qualifier, b->qualifier) : !b->qualifier) &&
               a->base == b->base;
    case OP_LITERAL:
        if (a->value.type != b->value.type || a->untyped != b->untyped || a->collation != b->collation) return 0;
        if (db_is_string(a->value.type))
            return a->value.u.basic.text.size == b->value.u.basic.text.size &&
                   !memcmp(a->value.u.basic.text.data, b->value.u.basic.text.data, a->value.u.basic.text.size);
        return a->value.type == DB_NULL || (!db_compare_values(&a->value, &b->value) &&
                                             db_cell_identical(&a->value, &b->value));
    case OP_PARAM:
        return 1;
    case OP_NEG: case OP_NOT: case OP_IS_NULL: case OP_IS_NOT_NULL: case OP_ADD: case OP_SUB: case OP_MUL:
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_IN: case OP_BETWEEN:
        break;
    default:
        return 0;
    }
    if (a->value.type != b->value.type) return 0;
    for (x = a->left, y = b->left; x || y; x = x->next, y = y->next)
        if (!x || !y || !same_term(x, y, depth + 1)) return 0;
    return same_term(a->right, b->right, depth + 1);
}

static db_expr_t *or_node(db_stmt_t *s, db_expr_t *left, db_expr_t *right)
{
    db_expr_t *expr;
    if (!left) return right;
    expr = (db_expr_t *)db_arena_alloc(s, sizeof(*expr));
    if (!expr) return NULL;
    memset(expr, 0, sizeof(*expr));
    expr->op = OP_OR;
    expr->offset = left->offset;
    expr->left = left;
    expr->right = right;
    s->nodes++;
    return expr;
}

/* The conjuncts of e, left to right, at most room of them: 0 when more. */
static size_t conjuncts_of(db_expr_t *e, db_expr_t **out, size_t room)
{
    db_expr_t *stack[64];
    size_t depth, count;
    count = depth = 0;
    stack[depth++] = e;
    while (depth) {
        e = stack[--depth];
        if (e->op == OP_AND && depth + 2 <= 64) {
            stack[depth++] = e->right;
            stack[depth++] = e->left;
        } else if (e->op == OP_AND || count == room) return 0;
        else out[count++] = e;
    }
    return count;
}

#define FACTOR_BRANCHES 16
#define FACTOR_TERMS 32

/* WHERE's disjunctions whose every branch holds the same conjunct (a
 * comparison same_term reads as deterministic): (A AND B) OR (A AND C) is
 * A AND (B OR C), in three-valued logic too, so A may join the tables or
 * read an index, as PostgreSQL's planner takes it out; a branch that is
 * the common conjuncts alone leaves them alone (A OR (A AND C) is A). */
static db_status_t factor_disjunctions(db_stmt_t *s)
{
    db_expr_t *top[64], *branches[FACTOR_BRANCHES], *terms[FACTOR_BRANCHES][FACTOR_TERMS];
    db_expr_t *common[FACTOR_TERMS], *where, *rest, *branch, *e;
    size_t count, i, b, n, k, j, commons, sizes[FACTOR_BRANCHES];
    int changed, empty, found;
    if (!s->where) return DB_OK;
    count = conjuncts_of(s->where, top, 64);
    changed = 0;
    for (i = 0; i < count; i++) {
        if (top[i]->op != OP_OR) continue;
        /* The branches of the OR, nested ORs flattened. */
        n = 0;
        branches[n++] = top[i];
        for (b = 0; b < n; ) {
            if (branches[b]->op == OP_OR) {
                if (n == FACTOR_BRANCHES) break;
                e = branches[b];
                branches[b] = e->left;
                branches[n++] = e->right;
            } else b++;
        }
        if (b < n) continue;
        for (b = 0; b < n; b++) {
            sizes[b] = conjuncts_of(branches[b], terms[b], FACTOR_TERMS);
            if (!sizes[b]) break;
        }
        if (b < n) continue;
        commons = 0;
        for (k = 0; k < sizes[0]; k++) {
            for (b = 1; b < n; b++) {
                for (j = 0; j < sizes[b] && !(terms[b][j] && same_term(terms[0][k], terms[b][j], 0)); j++) {}
                if (j == sizes[b]) break;
            }
            if (b < n) continue;
            /* In every branch: out of each, once. */
            common[commons++] = terms[0][k];
            terms[0][k] = NULL;
            for (b = 1; b < n; b++) {
                for (j = 0; j < sizes[b] && !(terms[b][j] && same_term(common[commons - 1], terms[b][j], 0)); j++) {}
                terms[b][j] = NULL;
            }
        }
        if (!commons) continue;
        rest = NULL;
        empty = 0;
        for (b = 0; b < n && !empty; b++) {
            branch = NULL;
            for (found = 0, j = 0; j < sizes[b]; j++) {
                if (!terms[b][j]) continue;
                found = 1;
                branch = branch ? and_node(s, branch, terms[b][j]) : terms[b][j];
                if (!branch) return db_alloc_error(s->db);
                if (branch != terms[b][j]) s->nodes++;
            }
            if (!found) empty = 1;
            else {
                rest = or_node(s, rest, branch);
                if (!rest) return db_alloc_error(s->db);
            }
        }
        /* A branch of the commons alone: the OR is true whenever they are. */
        e = empty ? NULL : rest;
        for (k = 0; k < commons; k++) {
            e = e ? and_node(s, common[k], e) : common[k];
            if (!e) return db_alloc_error(s->db);
            if (e != common[k]) s->nodes++;
        }
        top[i] = e;
        changed = 1;
    }
    if (!changed) return DB_OK;
    where = NULL;
    for (i = 0; i < count; i++) {
        where = where ? and_node(s, where, top[i]) : top[i];
        if (!where) return db_alloc_error(s->db);
        if (where != top[i]) s->nodes++;
    }
    s->where = where;
    return DB_OK;
}

/* A column compared with a column, a literal or a parameter, listed,
 * bounded or tested for NULL: a conjunct that cannot fail as it is read
 * (no arithmetic to overflow, no function to raise an error). */
static int plain_restriction(const db_expr_t *e)
{
    const db_expr_t *arg;
    switch (e->op) {
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_IN: case OP_BETWEEN:
    case OP_IS_NULL: case OP_IS_NOT_NULL:
        break;
    default:
        return 0;
    }
    if (e->right && e->right->op != OP_COLUMN && e->right->op != OP_LITERAL && e->right->op != OP_PARAM) return 0;
    for (arg = e->left; arg; arg = arg->next)
        if (arg->op != OP_COLUMN && arg->op != OP_LITERAL && arg->op != OP_PARAM) return 0;
    return e->left != NULL;
}

int db_plain_restriction(const db_expr_t *e)
{
    return plain_restriction(e);
}

db_stmt_rare_t *db_stmt_rare(db_stmt_t *s)
{
    return stmt_rare(s);
}

/* The one FROM item a plain restriction's columns read, else DB_NONE. */
static size_t restriction_source(const db_stmt_t *s, const db_expr_t *e)
{
    const db_expr_t *arg;
    size_t source, one;
    source = DB_NONE;
    for (arg = e->left; ; arg = arg->next) {
        if (!arg) {
            if (!e->right || arg == e->right) break;
            arg = e->right;
        }
        if (arg->op == OP_COLUMN) {
            one = column_source(s, arg);
            if (one == DB_NONE || (source != DB_NONE && one != source)) return DB_NONE;
            source = one;
        }
        if (arg == e->right) break;
    }
    return source;
}

/* A copy of a plain restriction's nodes, its operands' values shared. */
static db_expr_t *copy_restriction(db_stmt_t *s, const db_expr_t *e)
{
    db_expr_t *top, *arg, **tail;
    const db_expr_t *from;
    top = (db_expr_t *)db_arena_alloc(s, sizeof(*top));
    if (!top) return NULL;
    *top = *e;
    top->next = NULL;
    s->nodes++;
    tail = &top->left;
    for (from = e->left; from; from = from->next) {
        arg = (db_expr_t *)db_arena_alloc(s, sizeof(*arg));
        if (!arg) return NULL;
        *arg = *from;
        arg->next = NULL;
        *tail = arg;
        tail = &arg->next;
        s->nodes++;
    }
    if (e->right) {
        top->right = (db_expr_t *)db_arena_alloc(s, sizeof(*top->right));
        if (!top->right) return NULL;
        *top->right = *e->right;
        top->right->next = NULL;
        s->nodes++;
    }
    return top;
}

db_expr_t *db_restriction_copy(db_stmt_t *s, const db_expr_t *e)
{
    return copy_restriction(s, e);
}

/* a AND b, or a OR b, a node counted for the type stack. */
db_expr_t *db_expr_both(db_stmt_t *s, db_expr_t *a, db_expr_t *b, int either)
{
    db_expr_t *e;
    if (!a) return b;
    if (either) return or_node(s, a, b);
    e = and_node(s, a, b);
    if (e) s->nodes++;
    return e;
}

size_t db_expr_conjuncts(db_expr_t *e, db_expr_t **out, size_t room)
{
    return conjuncts_of(e, out, room);
}

/* A disjunction of WHERE over joined tables each of whose branches
 * restricts a FROM item: the disjunction of those restrictions holds of
 * the rows it keeps, a conjunct of that item alone that reads it before
 * the join, as PostgreSQL derives from such an OR ((a.x = 1 AND b.y = 2)
 * OR (a.x = 3 AND b.y = 4) gives a.x = 1 OR a.x = 3). WHERE keeps the
 * disjunction itself, which decides. */
static db_status_t derive_restrictions(db_stmt_t *s)
{
    db_expr_t *top[64], *branches[FACTOR_BRANCHES], *terms[FACTOR_TERMS], *derived, *branch, *added, *e;
    size_t count, i, b, n, j, size, source, items;
    /* The join order's planning derived them already (analyze.c). */
    if (!s->where || (s->rare && s->rare->restrictions_derived)) return DB_OK;
    count = conjuncts_of(s->where, top, 64);
    items = ds_vec_size(&s->joins) + 1;
    added = NULL;
    for (i = 0; i < count; i++) {
        if (top[i]->op != OP_OR) continue;
        n = 0;
        branches[n++] = top[i];
        for (b = 0; b < n; ) {
            if (branches[b]->op == OP_OR) {
                if (n == FACTOR_BRANCHES) break;
                e = branches[b];
                branches[b] = e->left;
                branches[n++] = e->right;
            } else b++;
        }
        if (b < n) continue;
        for (source = 0; source < items; source++) {
            derived = NULL;
            for (b = 0; b < n; b++) {
                size = conjuncts_of(branches[b], terms, FACTOR_TERMS);
                branch = NULL;
                for (j = 0; j < size; j++) {
                    if (!plain_restriction(terms[j]) || restriction_source(s, terms[j]) != source) continue;
                    e = copy_restriction(s, terms[j]);
                    branch = e && branch ? and_node(s, branch, e) : e;
                    if (!branch) return db_alloc_error(s->db);
                    if (branch != e) s->nodes++;
                }
                if (!branch) break;
                derived = or_node(s, derived, branch);
                if (!derived) return db_alloc_error(s->db);
            }
            /* Of the item's rows, those no branch could keep: none. */
            if (b < n || !derived) continue;
            added = added ? and_node(s, added, derived) : derived;
            if (!added) return db_alloc_error(s->db);
            if (added != derived) s->nodes++;
        }
    }
    if (!added) return DB_OK;
    s->where = and_node(s, s->where, added);
    if (!s->where) return db_alloc_error(s->db);
    s->nodes++;
    return DB_OK;
}

/* WHERE a.x = b.y over an inner or comma join is the join's ON condition,
 * where it becomes the join's key: `FROM a, b WHERE a.x = b.y` runs as a
 * hash join. A conjunct moves to the later item's join when no RIGHT or
 * FULL join follows it, which could bring back rows WHERE rejects. */
static db_status_t join_where_keys(db_stmt_t *s)
{
    db_expr_t *conjuncts[64], *stack[64], *expr, *rest;
    db_join_t *join;
    size_t count, depth, i, a, b, last_outer, moved, nodes;
    if (!s->where || s->kind != ST_SELECT || s->preserves_right) return DB_OK;
    nodes = s->nodes;
    if (derive_restrictions(s) != DB_OK) return s->db->error.code;
    if (s->nodes != nodes && s->stack) {
        /* The derived conjuncts' nodes: room on the type stack. */
        db_free(s->db, s->stack);
        s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 2, sizeof(db_value_t));
        if (!s->stack) return db_alloc_error(s->db);
    }
    last_outer = 0;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->kind == JOIN_RIGHT || join->kind == JOIN_FULL) last_outer = i + 1;
    }
    /* The top-level conjuncts, left to right. */
    count = depth = 0;
    stack[depth++] = s->where;
    while (depth) {
        expr = stack[--depth];
        if (expr->op == OP_AND && depth + 2 <= 64) {
            stack[depth++] = expr->right;
            stack[depth++] = expr->left;
        } else if (count < 64) conjuncts[count++] = expr;
        else return DB_OK;
    }
    moved = 0;
    for (i = 0; i < count; i++) {
        expr = conjuncts[i];
        if (expr->op != OP_EQ) continue;
        /* Two columns, or a column and an expression of another item's
         * columns (a computed key). */
        if (expr->left->op != OP_COLUMN && expr->right->op != OP_COLUMN) continue;
        a = expr->left->op == OP_COLUMN ? column_source(s, expr->left) : expr_source(s, expr->left, 0);
        b = expr->right->op == OP_COLUMN ? column_source(s, expr->right) : expr_source(s, expr->right, 0);
        if (a >= DB_NONE - 1 || b >= DB_NONE - 1 || a == b) continue;
        if (a < b) a = b;
        if (last_outer > a) continue;
        join = (db_join_t *)ds_vec_at(&s->joins, a - 1);
        if ((join->kind != JOIN_CROSS && join->kind != JOIN_INNER) || join->lateral_refs || join->natural ||
            join->using_columns || join->hidden) continue;
        join->on = and_node(s, join->on, expr);
        if (!join->on) return db_alloc_error(s->db);
        join->kind = JOIN_INNER;
        conjuncts[i] = NULL;
        moved++;
    }
    if (!moved) return DB_OK;
    rest = NULL;
    for (i = 0; i < count; i++) {
        if (!conjuncts[i]) continue;
        rest = and_node(s, rest, conjuncts[i]);
        if (!rest) return db_alloc_error(s->db);
    }
    s->where = rest;
    return DB_OK;
}

static db_status_t bind_joins(db_stmt_t *s)
{
    size_t i;
    db_join_t *join;
    db_status_t status;
    int promote;
    s->input_width = s->left_width;
    /* Rows a scan may decode from the buffer pool (evict.c) last until
     * its next row, as a paged table's do: what is kept is copied. */
    s->transient_rows = s->compound || (s->table && (s->table->disk || db_table_evictable(s->db, s->table)));
    if (s->has_named_joins) {
        status = db_visible_start(s);
        if (status != DB_OK) return status;
    }
    /* With every join's table known first, WHERE's equalities between
     * them can become join keys; each ON still sees only the items
     * before it (join_scope). */
    promote = s->where && s->kind == ST_SELECT && !s->has_named_joins && ds_vec_size(&s->joins);
    for (i = 0; promote && i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->lateral_refs) promote = 0;
    }
    if (promote) {
        for (i = 0; i < ds_vec_size(&s->joins); i++) {
            status = bind_join_table(s, i);
            if (status != DB_OK) return status;
        }
        status = join_where_keys(s);
        for (i = 0; status == DB_OK && i < ds_vec_size(&s->joins); i++) {
            s->join_scope = i + 1;
            status = bind_join_condition(s, i);
        }
        s->join_scope = 0;
        if (status != DB_OK) return status;
    } else {
        for (i = 0; i < ds_vec_size(&s->joins); i++) {
            status = bind_join_table(s, i);
            if (status == DB_OK) status = bind_join_condition(s, i);
            if (status != DB_OK) return status;
        }
    }
    if (ds_vec_size(&s->joins)) {
        place_computed_keys(s);
        s->joined_row = (db_value_t *)db_arena_alloc(s, (s->input_width + s->computed_slots) * sizeof(db_value_t));
        if (!s->joined_row) return db_alloc_error(s->db);
    }
    return DB_OK;
}

static const char *join_description(db_join_t *j)
{
    static const char *const plans[][4] = {
        { "", "", "", "" },
        { " | INNER JOIN NESTED LOOP", " | INNER JOIN USING INTEGER PRIMARY KEY", " | INNER HASH JOIN", " | INNER HASH JOIN (COMPOSITE KEY)" },
        { " | LEFT JOIN NESTED LOOP", " | LEFT JOIN USING INTEGER PRIMARY KEY", " | LEFT HASH JOIN", " | LEFT HASH JOIN (COMPOSITE KEY)" },
        { " | CROSS JOIN NESTED LOOP", "", "", "" },
        { " | RIGHT JOIN NESTED LOOP", " | RIGHT JOIN USING INTEGER PRIMARY KEY", " | RIGHT HASH JOIN", " | RIGHT HASH JOIN (COMPOSITE KEY)" },
        { " | FULL JOIN NESTED LOOP", " | FULL JOIN USING INTEGER PRIMARY KEY", " | FULL HASH JOIN", " | FULL HASH JOIN (COMPOSITE KEY)" },
        { " | SEMI JOIN NESTED LOOP", " | SEMI JOIN USING INTEGER PRIMARY KEY", " | SEMI HASH JOIN", " | SEMI HASH JOIN (COMPOSITE KEY)" },
        { " | ANTI JOIN NESTED LOOP", " | ANTI JOIN USING INTEGER PRIMARY KEY", " | ANTI HASH JOIN", " | ANTI HASH JOIN (COMPOSITE KEY)" }
    };
    static const char *const unique_plans[] = {
        "", " | INNER JOIN USING UNIQUE KEY", " | LEFT JOIN USING UNIQUE KEY", "", "", "",
        " | SEMI JOIN USING UNIQUE KEY", " | ANTI JOIN USING UNIQUE KEY"
    };
    static const char *const index_plans[] = {
        "", " | INNER JOIN USING INDEX", " | LEFT JOIN USING INDEX", "", "", "",
        " | SEMI JOIN USING INDEX", " | ANTI JOIN USING INDEX"
    };
    if (j->unique && unique_plans[j->kind][0]) return unique_plans[j->kind];
    if (j->index_probe && index_plans[j->kind][0]) return index_plans[j->kind];
    return plans[j->kind][j->hash_column != DB_NONE ? (j->key_count > 1 ? 3 : 2) : j->probe != DB_NONE ? 1 : 0];
}

/* A lookup on the right primary key produces at most one matching row.
 * INNER and LEFT then preserve uniqueness of surviving left keys. */
static int unique_left_rows(db_stmt_t *s)
{
    size_t i;
    db_join_t *join;
    if (!s->table || s->series || s->info || s->preserves_right || s->nulled_keys) return 0;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (!join->hidden && (join->probe == DB_NONE || join->hash_column != DB_NONE)) return 0;
    }
    return 1;
}

static int unique_key(db_stmt_t *s, db_program_t *program)
{
    db_instruction_t *ins;
    ins = single_instruction(program);
    return ins && ((ins->op == OP_ROW_ID && ins->index == 0) ||
                   (ins->op == OP_COLUMN && ins->index == s->table->primary));
}

static db_program_t *order_program(db_stmt_t *s, db_order_t *key)
{
    db_projection_t *projection;
    if (key->program) return key->program;
    projection = (db_projection_t *)ds_vec_at(&s->projections, key->slot);
    return projection->program;
}

static void plan_row_id_order(db_stmt_t *s, int unique)
{
    db_order_t *key;
    db_instruction_t *ins;
    size_t i;
    /* Window results depend on every input row, so the output order cannot
     * be borrowed from a streaming scan. */
    if (!s->table || s->info || s->series || s->preserves_right || s->grouped ||
        s->distinct || s->windowed || !ds_vec_size(&s->order)) return;
    key = (db_order_t *)ds_vec_at(&s->order, 0);
    ins = single_instruction(order_program(s, key));
    if (!ins || ins->op != OP_ROW_ID || ins->index != 0) return;
    /* Hidden expressions can raise errors. Omit only simple trailing keys. */
    for (i = 1; i < ds_vec_size(&s->order); i++) {
        db_order_t *tail;
        tail = (db_order_t *)ds_vec_at(&s->order, i);
        ins = single_instruction(order_program(s, tail));
        if (!ins || (ins->op != OP_COLUMN && ins->op != OP_ROW_ID && ins->op != OP_LITERAL))
            return;
        /* Within a repeated left ID, columns from later inputs may vary. */
        if (!unique && ((ins->op == OP_COLUMN && ins->index >= s->left_width) ||
                        (ins->op == OP_ROW_ID && ins->index != 0))) return;
    }
    s->id_order = key->descending ? -1 : 1;
    s->result_width = ds_vec_size(&s->projections);
    ds_vec_clear(&s->order);
}

/* Each left input is visited once. A join can duplicate it, but never
 * interleaves its matches with matches for a different left input unless
 * a RIGHT or FULL join is draining unmatched rows. */
static void plan_group_input(db_stmt_t *s)
{
    size_t i, j;
    int unique, identity;
    db_group_key_t *group;
    db_instruction_t *ins;
    db_aggregate_t *agg;
    if (!ds_vec_size(&s->groups) || !s->table || s->series || s->info || s->nulled_keys ||
        s->preserves_right || (s->distinct && !s->sort_memory)) return;
    unique = unique_left_rows(s);
    identity = 0;
    for (i = 0; i < ds_vec_size(&s->groups); i++) {
        group = (db_group_key_t *)ds_vec_at(&s->groups, i);
        if (unique_key(s, group->program)) identity = 1;
        if (unique) continue;
        for (j = 0; j < ds_vec_size(&group->program->code); j++) {
            ins = (db_instruction_t *)ds_vec_at(&group->program->code, j);
            if ((ins->op == OP_COLUMN && ins->index >= s->left_width) ||
                (ins->op == OP_ROW_ID && ins->index)) return;
        }
    }
    if (!identity) return;
    if (!unique && !s->sort_memory) {
        /* The hash DISTINCT path borrows cells for the whole query. */
        for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
            agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
            if (agg->distinct) return;
        }
    }
    s->group_input = unique ? DB_GROUP_SINGLE_ROW : DB_GROUP_LEFT_RUN;
}

static db_program_t *group_output_key(db_stmt_t *s, db_program_t *program)
{
    db_instruction_t *ins;
    db_group_key_t *key;
    ins = single_instruction(program);
    if (!ins || ins->op != OP_GROUP) return NULL;
    key = (db_group_key_t *)ds_vec_at(&s->groups, ins->index);
    return key->program;
}

/* Output groups have unique left IDs. A direct leading ROW_ID key can
 * therefore supply the final order, even with simple secondary keys. */
static void plan_group_order(db_stmt_t *s)
{
    db_projection_t *projection;
    db_order_t *key;
    db_instruction_t *ins;
    size_t i;
    if (!s->group_input || s->windowed) return;
    for (i = 0; s->distinct && i < ds_vec_size(&s->projections); i++) {
        projection = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (unique_key(s, group_output_key(s, projection->program))) s->distinct = 0;
    }
    if (s->distinct || !ds_vec_size(&s->order)) return;
    key = (db_order_t *)ds_vec_at(&s->order, 0);
    ins = single_instruction(group_output_key(s, order_program(s, key)));
    if (!ins || ins->op != OP_ROW_ID || ins->index) return;
    for (i = 1; i < ds_vec_size(&s->order); i++) {
        db_order_t *tail;
        tail = (db_order_t *)ds_vec_at(&s->order, i);
        ins = single_instruction(order_program(s, tail));
        if (!ins || (ins->op != OP_GROUP && ins->op != OP_LITERAL && ins->op != OP_AGG)) return;
    }
    s->id_order = key->descending ? -1 : 1;
    s->with_ties = 0;
    s->result_width = ds_vec_size(&s->projections);
    ds_vec_clear(&s->order);
}

static void plan_unique_input(db_stmt_t *s)
{
    db_aggregate_t *agg;
    db_projection_t *projection;
    db_order_t *key;
    size_t i;
    if (!unique_left_rows(s)) {
        plan_row_id_order(s, 0);
        return;
    }
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (agg->distinct && (agg->kind == AGG_COUNT || agg->kind == AGG_AVG ||
                             agg->kind == AGG_BIT_XOR) && unique_key(s, agg->argument))
            agg->distinct = 0;
    }
    if (s->grouped) return;
    for (i = 0; s->distinct && i < ds_vec_size(&s->projections); i++) {
        projection = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (unique_key(s, projection->program)) s->distinct = 0;
    }
    for (i = 0; s->with_ties && i < ds_vec_size(&s->order); i++) {
        key = (db_order_t *)ds_vec_at(&s->order, i);
        if (unique_key(s, order_program(s, key))) s->with_ties = 0;
    }
    plan_row_id_order(s, 1);
}

/* A prepared window can select a different output operator on each run. */
void db_plan_select_window(db_stmt_t *s)
{
    size_t window;
    s->keep = 0;
    if (s->sorted_distinct || s->with_ties || !ds_vec_size(&s->order) ||
        !s->limit || s->limit == DB_NONE || s->offset > DB_NONE - s->limit)
        return;
    window = s->limit + s->offset;
    /* A window that holds a large share of a resident table's rows sorts
     * them all instead: a heap that size costs more than the sort. */
    if (window > 128 && s->table && !s->table->disk && !ds_vec_size(&s->joins) && !s->compound &&
        window > (ds_vec_size(&s->table->rows) - s->table->holes) / 4)
        return;
    if (!s->sort_memory || window <= s->sort_memory / s->results.elem_size)
        s->keep = window;
}

/* A scalar <=> is not a vector distance. */
int db_leaf_distance(const db_program_t *p)
{
    const db_instruction_t *code;
    size_t i;
    if (!p || ds_vec_size(&p->code) != 3) return 0;
    code = (const db_instruction_t *)DB_VDATA(&p->code);
    for (i = 0; i < 2; i++)
        if (code[i].op != OP_COLUMN && code[i].op != OP_LITERAL && code[i].op != OP_PARAM) return 0;
    return code[2].op == OP_L2_DISTANCE || code[2].op == OP_L1_DISTANCE ||
           code[2].op == OP_NEG_INNER_PRODUCT || code[2].op == OP_INNER_PRODUCT ||
           code[2].op == OP_COSINE_DISTANCE || (code[2].op == OP_SPACESHIP && p->type == DB_DOUBLE);
}

/* Only a distance between leaves can be reused after the heap test.
 * A function, subquery or other volatile expression must still run in
 * the ordinary output path. Never treat scalar <=> as vector ranking. */
static int distance_order(const db_stmt_t *s)
{
    const db_order_t *key;
    const db_program_t *p;
    if (s->grouped || s->windowed || s->distinct || s->compound || s->values_query ||
        !ds_vec_size(&s->order)) return 0;
    key = (const db_order_t *)DB_VDATA(&s->order);
    p = key->program;
    if (!p && key->slot < ds_vec_size(&s->projections))
        p = ((const db_projection_t *)DB_VDATA(&s->projections))[key->slot].program;
    return db_leaf_distance(p);
}

/* Whether a condition reads a parameter or a variable: its share is
 * weighed by the value bound as the statement runs. */
static int reads_bound(const db_expr_t *e)
{
    size_t depth;
    for (depth = 0; e && depth < 256; e = e->next, depth++) {
        if (e->op == OP_PARAM || e->op == OP_VARIABLE) return 1;
        if (reads_bound(e->left) || reads_bound(e->right)) return 1;
    }
    return 0;
}

/* Use the same frequencies and histogram as EXPLAIN (COSTS). Keep -1
 * for an unknown share rather than pricing the graph on a default. */
static double where_share(const db_stmt_t *s, const db_expr_t *e, const db_stmt_t *bound)
{
    const db_table_stats_t *stats;
    const db_column_stats_t *c;
    const db_expr_t *column, *value;
    db_op_t op;
    double a, b;
    if (!e) return 1.0;
    if (e->op == OP_AND) {
        a = where_share(s, e->left, bound);
        b = a < 0 ? -1 : where_share(s, e->right, bound);
        return a < 0 || b < 0 ? -1 : a * b;
    }
    stats = s->table->stats;
    if (!stats || !stats->columns || !e->left) return -1;
    op = e->op;
    column = e->left;
    if (op == OP_IN || op == OP_BETWEEN) value = column->next;
    else if (op >= OP_EQ && op <= OP_GE) {
        value = e->right;
        if (column->op != OP_COLUMN) {
            column = e->right;
            value = e->left;
            op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
        }
    } else return -1;
    if (!column || column->op != OP_COLUMN || column->index >= s->left_width ||
        column->index >= stats->width || !value)
        return -1;
    c = &stats->columns[column->index];
    if (op != OP_IN) return db_filter_share(s->db, c, op, value, bound);
    a = 0;
    for (; value; value = value->next) {
        b = db_filter_share(s->db, c, OP_EQ, value, bound);
        if (b < 0) return -1;
        a += b;
    }
    return a > 1.0 ? 1.0 : a;
}

/* A top-k by vector distance under a filter, by the prices (engine.c): a
 * distance of the column's values (cost_distance and cost_distance_value),
 * a row a scan reads (cost_row), a probe and a row an index or the graph
 * hands over (cost_probe, cost_index_row). The graph weighs some 16
 * neighbours (bench/cost_calibration.py measures 8 to 22) of each of
 * max(ef, k / share) candidates to find k the filter keeps and reads each
 * candidate's row; a scan reads every row and weighs the share it keeps;
 * an index on the filter's columns probes them and weighs those. 1: the
 * graph; 0: not it. With no share from the statistics, the graph, as
 * without a filter. */
int db_vector_graph_cheaper(const db_stmt_t *s, const db_index_t *graph_index, const db_index_t *probe,
                            size_t window)
{
    double share, rows, k, ef, distance, candidates, graph, other;
    size_t values;
    if (!s->where) return 1;
    share = where_share(s, s->where, window ? s : NULL);
    if (share < 0) return 1;
    rows = (double)ds_vec_size((ds_vec_t *)&s->table->rows) - (double)s->table->holes;
    if (rows <= 0) return 0;
    if (share <= 0) share = 1.0 / rows;
    if (window) k = (double)window;
    else if (s->limit_parameter || s->offset_parameter || s->limit == DB_NONE || !s->limit) k = 10.0;
    else k = (double)s->limit + (double)s->offset;
    ef = (double)s->db->settings[DB_SETTING_HNSW_EF_SEARCH];
    /* The vectors' values: the graph's, else the column's declared
     * dimension, else (VECTOR with none) a few dozen. */
    values = db_hnsw_dimensions(graph_index);
    if (!values) {
        const db_column_t *c;
        c = (const db_column_t *)ds_vec_at((ds_vec_t *)&s->table->columns, graph_index->columns[0]);
        values = c->cardinality > 0 && c->cardinality < 16000 ? (size_t)c->cardinality : 64;
    }
    distance = db_cost_distance(s->db, values);
    candidates = ef > k / share ? ef : k / share;
    graph = candidates * (16.0 * distance + db_cost_index_row(s->db));
    if (probe) other = db_cost_probe(s->db) + share * rows * (db_cost_index_row(s->db) + distance);
    else other = rows * db_cost_row(s->db) + share * rows * distance;
    return graph < other;
}

/* A complete interval of INTEGER literals on the filter's ordered
 * index is the same exact path as BETWEEN. Only the entire positive
 * WHERE qualifies, so NULL list members cannot make a row pass.
 * Prove coverage before replacing the list, even with repeated or
 * shuffled values. Larger spans keep the ordinary list planner. */
static int vector_integer_interval(db_stmt_t *s)
{
    db_expr_t *arg, *low, *high;
    const db_column_t *column;
    unsigned char seen[512];
    unsigned long span, bit, distinct;
    if (!s->range_in || !s->range_index_decides || s->range_in != s->where ||
        s->range_in->left->op != OP_COLUMN) return 0;
    column = (const db_column_t *)ds_vec_at(&s->table->columns, s->range_index->columns[0]);
    if (column->type != DB_INTEGER) return 0;
    low = high = NULL;
    for (arg = s->range_in->left->next; arg; arg = arg->next) {
        if (arg->op != OP_LITERAL) return 0;
        if (arg->value.type == DB_NULL) continue;
        if (arg->value.type != DB_INTEGER) return 0;
        if (!low || arg->value.u.basic.integer < low->value.u.basic.integer) low = arg;
        if (!high || arg->value.u.basic.integer > high->value.u.basic.integer) high = arg;
    }
    if (!low || low == high) return 0;
    span = (unsigned long)high->value.u.basic.integer - (unsigned long)low->value.u.basic.integer;
    if (span >= sizeof(seen) * 8) return 0;
    memset(seen, 0, sizeof(seen));
    distinct = 0;
    for (arg = s->range_in->left->next; arg; arg = arg->next) {
        if (arg->value.type == DB_NULL) continue;
        bit = (unsigned long)arg->value.u.basic.integer - (unsigned long)low->value.u.basic.integer;
        if (!(seen[bit / 8] & (1U << (bit % 8)))) distinct++;
        seen[bit / 8] |= (unsigned char)(1U << (bit % 8));
    }
    if (distinct != span + 1) return 0;
    s->range_lower = low;
    s->range_upper = high;
    s->range_lower_open = s->range_upper_open = 0;
    s->range_in = NULL;
    return 1;
}

/* ORDER BY a vector distance between a column and a fixed vector, with a
 * LIMIT, over a table read whole by a statement that reads one table: an
 * HNSW index on the column by the same distance proposes the rows the
 * top-N weighs (db.c's vector_access), when vector_index_scans is on as
 * the statement runs, and when a filter's share of the rows, by the
 * statistics, prices the graph below a scan or the filter's index
 * (db_vector_graph_cheaper), which remains available for an exact
 * execution. 1 + the index's place, or 0. */
static int plan_vector_index(db_stmt_t *s)
{
    const db_order_t *key;
    const db_expr_t *e, *a, *b, *column, *other;
    const db_index_t *ix, *filter;
    size_t i;
    int metric, points;
    /* An index read for the filter's values (an equality or an IN list),
     * which the graph can take over from. */
    points = s->range_index && !s->range_like && !s->range_text &&
             (s->range_in || (s->range_lower && s->range_lower == s->range_upper));
    if (!s->distance_order || s->kind != ST_SELECT || !s->table || s->table->disk || s->info ||
        ds_vec_size(&s->joins) || s->left_derived || s->compound || s->grouped || s->windowed || s->distinct ||
        (s->limit == DB_NONE && !s->limit_parameter) || s->percent || s->with_ties || s->series ||
        s->lookup || s->lookup_row_id || s->probe_list || s->probe_query || s->key_range || s->lower_id ||
        s->upper_id || s->auto_value || s->unique_probe || s->spatial_index ||
        DB_PERIOD_INDEX(s) || (s->range_index && !points) || s->order_index || s->filter_text || s->bitmap_count ||
        s->uses_sample || s->sample_filter || ds_vec_size(&s->outer_refs)) return 0;
    filter = s->index_probe ? s->index_probe : points ? s->range_index : NULL;
    key = (const db_order_t *)DB_VDATA(&s->order);
    if (key->descending) return 0;
    e = key->expr;
    if (!e && key->slot < ds_vec_size(&s->projections))
        e = ((const db_projection_t *)DB_VDATA(&s->projections))[key->slot].expr;
    if (!e) return 0;
    switch (e->op) {
    case OP_L2_DISTANCE: metric = DB_VECTOR_L2; break;
    case OP_NEG_INNER_PRODUCT: metric = DB_VECTOR_IP; break;
    case OP_COSINE_DISTANCE: case OP_SPACESHIP: metric = DB_VECTOR_COSINE; break;
    case OP_L1_DISTANCE: metric = DB_VECTOR_L1; break;
    default: return 0;
    }
    a = e->left;
    b = a ? (e->right ? e->right : a->next) : NULL;
    if (!a || !b) return 0;
    column = a->op == OP_COLUMN ? a : b->op == OP_COLUMN ? b : NULL;
    other = column == a ? b : a;
    if (!column || (other->op != OP_LITERAL && other->op != OP_PARAM) || column->index >= s->left_width ||
        column->index >= ds_vec_size(&s->table->columns)) return 0;
    for (i = 0; i < ds_vec_size(&s->table->indexes); i++) {
        ix = *(const db_index_t **)ds_vec_at((ds_vec_t *)&s->table->indexes, i);
        /* IVFFlat's declarations get the same graph: it needs no lists
         * trained before the rows, and keeps up with writes. */
        if ((ix->options.method != DB_METHOD_HNSW && ix->options.method != DB_METHOD_IVFFLAT) || ix->count != 1 ||
            ix->columns[0] != column->index ||
            (ix->options.metric ? ix->options.metric : DB_VECTOR_L2) != metric) continue;
        if (vector_integer_interval(s)) return 0;
        /* Keep the exact path intact. A parameter in the predicate or
         * window may reverse the price comparison on the next bind. */
        if (!s->limit_parameter && !s->offset_parameter && !db_vector_graph_cheaper(s, ix, filter, 0)) {
            const db_instruction_t *code;
            size_t j;
            if (!s->predicate) return 0;
            code = (const db_instruction_t *)DB_VDATA(&s->predicate->code);
            for (j = 0; j < ds_vec_size(&s->predicate->code); j++)
                if (code[j].op == OP_PARAM) break;
            if (j == ds_vec_size(&s->predicate->code)) return 0;
        }
        return (int)i + 1;
    }
    return 0;
}

#define PUSHED_PLAN " | WHERE KEY PUSHED INTO DERIVED ROWS"
#define VECTOR_PLAN " | IF vector_index_scans HNSW CANDIDATES USING INDEX "
#define VECTOR_BOUND_PLAN " | IF vector_index_scans AND CHEAPER FOR THE BOUND VALUES HNSW CANDIDATES USING INDEX "
#define TIME_PLAN " | HISTORY ROWS BY ROW END INDEX"
#define KEYED_PLAN " | DERIVED ROWS BY JOIN KEY WHEN THE ROWS BEFORE ARE FEW"

/* What a range index's candidates come from, as EXPLAIN names it (a
 * range after equalities: in out, how many columns it bounds). */
static const char *range_label(const db_stmt_t *s, char *out)
{
    size_t n;
    if (s->range_in) return "IN-LIST RANGE";
    if (s->range_like) return "PREFIX RANGE";
    if (s->range_text)
        return s->range_text->op == OP_TS_MATCH ? "TEXT SEARCH" :
               db_is_array(((const db_column_t *)ds_vec_at(&s->table->columns, s->range_index->columns[0]))->type) ?
               "ARRAY SEARCH" : "JSONB SEARCH";
    if (!DB_RANGE_PREFIX(s)) return "RANGE";
    n = DB_RANGE_PREFIX(s) + (s->range_lower || s->range_upper);
    sprintf(out, n == 1 ? "RANGE ON %lu COLUMN" : "RANGE ON %lu COLUMNS", (unsigned long)n);
    return out;
}

static db_status_t describe_plan(db_stmt_t *s)
{
    const char *access, *group, *distinct, *sort, *window;
    const char *page_build, *page_probe, *vector_name;
    char reach[256];
    db_derived_t *source;
    db_join_t *join;
    size_t i, n;
    int adaptive_top_n, keyed, vector_bound;
    /* First: the graph may take over from the filter's index, which the
     * access then does not name. */
    s->distance_order = distance_order(s);
    s->vector_index = plan_vector_index(s);
    access = s->compound ? "SET QUERY" : s->values_query ? "VALUES" : s->insert_source ? "INSERT SELECT" : s->kind == ST_INSERT ? "INSERT VALUES" :
             s->info ? "SCAN INFORMATION_SCHEMA" : s->table && s->table->disk ? "PAGE SCAN" : s->series ? "GENERATE SERIES" : s->lookup_row_id ? "SEARCH USING ROW ID" :
             s->probe_list ? "PRIMARY KEY MULTI-PROBE" : s->lookup ? "SEARCH USING INTEGER PRIMARY KEY" :
             s->auto_value ? "SEARCH USING AUTOMATIC INDEX" :
             (s->lower_id || s->upper_id) ? "RANGE USING ROW ID" : s->table ? "SCAN TABLE" : "CONSTANT ROW";
    if (s->bitmap_count) {
        /* BITMAP OR USING INDEX a, b, INTEGER PRIMARY KEY */
        size_t length, k;
        char *text;
        length = strlen("BITMAP OR USING ") + 1;
        for (k = 0; k < s->bitmap_count; k++) {
            const db_bitmap_term_t *term;
            term = &s->bitmap_terms[k];
            length += 2 + (term->primary ? strlen("INTEGER PRIMARY KEY") :
                           strlen("INDEX ") + strlen(term->unique ? term->unique->name : term->index->name));
        }
        text = (char *)db_arena_alloc(s, length);
        if (!text) return db_alloc_error(s->db);
        strcpy(text, "BITMAP OR USING ");
        for (k = 0; k < s->bitmap_count; k++) {
            const db_bitmap_term_t *term;
            term = &s->bitmap_terms[k];
            if (k) strcat(text, ", ");
            if (term->primary) strcat(text, "INTEGER PRIMARY KEY");
            else {
                strcat(text, "INDEX ");
                strcat(text, term->unique ? term->unique->name : term->index->name);
            }
        }
        access = text;
    }
    if (s->table && s->table->disk && (s->lookup || s->lower_id || s->upper_id))
        access = "PAGE RANGE USING ROW ID";
    if (s->probe_list && s->table->disk) access = "PAGE PRIMARY KEY MULTI-PROBE";
    if (s->probe_row_id) access = s->table->disk ? "PAGE ROW ID MULTI-PROBE" : "ROW ID MULTI-PROBE";
    if (s->key_range) access = "ADAPTIVE PRIMARY KEY RANGE";
    if (s->table && s->table->disk && (s->page_key_lower || s->page_key_upper))
        access = "PAGE RANGE USING PRIMARY KEY";
    if (db_disk_indexed(s->table)) {
        if (s->probe_list) access = s->probe_row_id ? "PAGED B+ TREE ROW ID MULTI-PROBE" :
                                                      "PAGED B+ TREE PRIMARY KEY MULTI-PROBE";
        else if (s->lookup && s->lookup_row_id) access = "PAGED B+ TREE USING ROW ID";
        else if (s->page_secondary)
            access = s->page_secondary->op == OP_IN ? "PAGED B+ TREE SECONDARY KEY MULTI-PROBE" :
                     s->page_secondary->op == OP_BETWEEN ? "PAGED B+ TREE SECONDARY KEY RANGE" :
                     s->page_secondary->op == OP_TS_MATCH ? "PAGED B+ TREE USING TEXT POSTINGS" :
                     "PAGED B+ TREE USING SECONDARY KEY";
        else if (s->page_key_lower && s->page_key_lower == s->page_key_upper)
            access = "PAGED B+ TREE USING PRIMARY KEY";
        else if (s->key_order_plan > 0 && !s->percent) access = "PAGED B+ TREE IN PRIMARY KEY ORDER";
        else if (s->key_order_plan < 0 && !s->percent) access = "PAGED B+ TREE IN REVERSE PRIMARY KEY ORDER";
    }
    if (s->probe_query) {
        if (s->table->disk)
            access = s->probe_row_id ? "ADAPTIVE PAGE ROW ID SUBQUERY" : "ADAPTIVE PAGE PRIMARY KEY SUBQUERY";
        else
            access = s->probe_row_id ? "ADAPTIVE ROW ID SUBQUERY" : "ADAPTIVE PRIMARY KEY SUBQUERY";
    }
    if (s->auto_value) access = "SEARCH USING AUTOMATIC INDEX";
    if (s->unique_probe || s->index_probe) {
        const char *name;
        char *text;
        name = s->unique_probe ? s->unique_probe->name : s->index_probe->name;
        text = (char *)db_arena_alloc(s, strlen(name) + 48);
        if (!text) return db_alloc_error(s->db);
        sprintf(text, "SEARCH USING %s %s%s", s->unique_probe ? "UNIQUE KEY" : "INDEX", name,
                s->rare && s->rare->in_values ? " MULTI-PROBE" : "");
        access = text;
    }
    if (s->spatial_index) access = "SPATIAL SEARCH OR SCAN";
    if (DB_PERIOD_INDEX(s)) {
        char *text;
        text = (char *)db_arena_alloc(s, strlen(s->rare->period_index->name) + 40);
        if (!text) return db_alloc_error(s->db);
        sprintf(text, "PERIOD SEARCH USING INDEX %s OR SCAN", s->rare->period_index->name);
        access = text;
    }
    if (s->range_index || s->order_index) {
        char *text, label[48];
        size_t room;
        room = (s->range_index ? strlen(s->range_index->name) : 0) +
               (s->order_index ? strlen(s->order_index->name) : 0) + 96;
        text = (char *)db_arena_alloc(s, room);
        if (!text) return db_alloc_error(s->db);
        if (s->range_index && s->order_index == s->range_index && !s->range_in && !s->range_text)
            sprintf(text, "%s IN ORDER USING INDEX %s", range_label(s, label), s->range_index->name);
        else if (s->range_index && s->order_index)
            sprintf(text, "ADAPTIVE %s USING INDEX %s OR ORDER USING INDEX %s", range_label(s, label),
                    s->range_index->name, s->order_index->name);
        else if (s->range_index)
            sprintf(text, s->key_order_plan ? "ADAPTIVE %s USING INDEX %s OR PRIMARY KEY ORDER" : "%s USING INDEX %s",
                    range_label(s, label), s->range_index->name);
        else sprintf(text, "ORDER USING INDEX %s", s->order_index->name);
        access = text;
    }
    group = "";
    if (s->grouped) {
        if (!ds_vec_size(&s->groups)) {
            size_t i, edges;
            db_aggregate_t *agg;
            group = s->count_blocks ? " | PAGE RANGE COUNT" : " | AGGREGATE";
            for (i = edges = 0; i < ds_vec_size(&s->aggregates); i++) {
                agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
                if (agg->edge_index && (!s->where || (s->range_index == agg->edge_index && s->range_index_decides &&
                                                      !s->range_in && !s->range_like && !s->range_text))) edges++;
            }
            /* Mixed with others, the edges may come from the rows. */
            if (edges && edges == ds_vec_size(&s->aggregates)) group = " | MIN/MAX FROM INDEX";
        }
        else if (s->group_input == DB_GROUP_SINGLE_ROW) group = " | SINGLE ROW GROUP";
        else if (s->group_input == DB_GROUP_LEFT_RUN) group = " | STREAM LEFT GROUP";
        else if (!s->sort_memory) group = " | HASH GROUP";
        else if (db_hybrid_grouping(s)) group = " | HYBRID HASH GROUP";
        else if (!s->distinct && !ds_vec_size(&s->order)) group = " | SORT GROUP STREAM";
        else group = " | SORT GROUP";
    }
    window = !s->windowed ? "" : !db_window_sort_count(s) ?
        (s->qualify_predicate ? " | WINDOW | QUALIFY" : " | WINDOW") :
        (s->qualify_predicate ? " | WINDOW SORT | QUALIFY" : " | WINDOW SORT");
    distinct = s->sorted_distinct ? " | SORT DISTINCT" : s->distinct ? " | HASH DISTINCT" : "";
    adaptive_top_n = !s->with_ties && (s->limit_parameter ||
        (s->offset_parameter && s->limit > 0 && s->limit != DB_NONE));
    sort = s->id_order < 0 ? " | ROW ID DESC" : s->id_order > 0 ? " | ROW ID ASC" :
           db_disk_indexed(s->table) && s->key_order_plan && !s->percent && !s->keep ?
           " | STREAM IN PRIMARY KEY ORDER" :
           s->keep ? (s->key_order_plan ? " | TOP-N IN PRIMARY KEY ORDER" :
                      s->index_order_plan ? " | TOP-N IN INDEX ORDER" : " | TOP-N") :
           ds_vec_size(&s->order) && !s->sorted_distinct ?
           (adaptive_top_n ? (s->key_order_plan ? " | SORT (ADAPTIVE TOP-N IN PRIMARY KEY ORDER)" :
                              s->index_order_plan ? " | SORT (ADAPTIVE TOP-N IN INDEX ORDER)" :
                                                  " | SORT (ADAPTIVE TOP-N)") : " | SORT") : "";
    vector_name = s->vector_index ?
        (*(db_index_t **)ds_vec_at(&s->table->indexes, (size_t)s->vector_index - 1))->name : NULL;
    /* Weighed again for each run's bound values (db.c's vector_access). */
    vector_bound = vector_name && (reads_bound(s->where) || s->limit_parameter || s->offset_parameter);
    n = (s->spatial_radius ? strlen(" (RADIUS)") : 0) +
        (vector_name ? strlen(vector_bound ? VECTOR_BOUND_PLAN : VECTOR_PLAN) + strlen(vector_name) : 0) +
        (s->spatial_index ? strlen(" | IF hybrid_search RTREE CANDIDATES WITH RECHECK ") + strlen(s->spatial_index->name) : 0) +
        (s->distance_order ? strlen(" | EXACT VECTOR RANK") : 0) +
        (s->filter_text ? strlen(" | IF hybrid_search ADAPTIVE TEXT INTERSECTION USING INDEX ") +
         strlen(s->filter_text_index->name) : 0) +
        strlen(access) + (s->join_order_note ? strlen(s->join_order_note) : 0) +
        (s->left_filters ? strlen(" | FILTER LEFT INPUT") : 0) + strlen(group) +
        strlen(window) + strlen(distinct) + strlen(sort) + strlen(" | CHECK | FINAL TABLE") + 1;
    page_build = " | MATERIALIZE PAGED INPUT OR STREAM";
    page_probe = " | PAGE PRIMARY KEY JOIN PROBE";
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->table->disk) n += strlen(join->page_probe ? page_probe : page_build);
        n += strlen(join_description(join));
        if (join->output_filters) n += strlen(" | FILTER JOIN OUTPUT");
    }
    for (source = s->sources; source; source = source->next)
        n += strlen(" | MATCH_RECOGNIZE  []") +
             strlen(source->arm_label ? source->arm_label : source->call_arguments ? "" : source->table->name) +
             strlen(source->query->plan) + (source->time_arm ? strlen(TIME_PLAN) : 0) +
             (source->reach ? (db_reach_plan(s->db, source->reach, reach, sizeof(reach)), strlen(reach)) : 0);
    if (s->pushdown) n += strlen(PUSHED_PLAN);
    for (i = keyed = 0; i < ds_vec_size(&s->joins); i++)
        if (((db_join_t *)ds_vec_at(&s->joins, i))->keyed) keyed = 1;
    if (keyed) n += strlen(KEYED_PLAN);
    /* EXPLAIN UPDATE or DELETE names the change before the rows it reads
     * (db_explain of the change itself, the rows alone). */
    n += strlen("DELETE | ");
    s->plan = (char *)db_arena_alloc(s, n);
    if (!s->plan) return db_alloc_error(s->db);
    strcpy(s->plan, !s->explain_only ? "" : s->kind == ST_UPDATE ? "UPDATE | " :
                    s->kind == ST_DELETE ? "DELETE | " : "");
    strcat(s->plan, access);
    if (s->join_order_note) strcat(s->plan, s->join_order_note);
    if (s->pushdown) strcat(s->plan, PUSHED_PLAN);
    if (keyed) strcat(s->plan, KEYED_PLAN);
    for (source = s->sources; source; source = source->next) {
        if (source->merged) continue;  /* Its base table's access is the plan's own. */
        strcat(s->plan, source->arm_label ? " | " : source->call_arguments ? " | ARGUMENTS" :
                        source->query->function_name ? " | CALL " :
                        source->match ? " | MATCH_RECOGNIZE " : source->query->delta ? " | DATA CHANGE " :
                        " | MATERIALIZE ");
        strcat(s->plan, source->arm_label ? source->arm_label : source->call_arguments ? "" : source->table->name);
        strcat(s->plan, " [");
        strcat(s->plan, source->query->plan);
        strcat(s->plan, "]");
        if (source->time_arm) strcat(s->plan, TIME_PLAN);
        if (source->reach) {
            db_reach_plan(s->db, source->reach, reach, sizeof(reach));
            strcat(s->plan, reach);
        }
    }
    if (s->left_filters) strcat(s->plan, " | FILTER LEFT INPUT");
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->table->disk) strcat(s->plan, join->page_probe ? page_probe : page_build);
        strcat(s->plan, join_description(join));
        if (join->output_filters) strcat(s->plan, " | FILTER JOIN OUTPUT");
    }
    if (s->filter_text) {
        strcat(s->plan, " | IF hybrid_search ADAPTIVE TEXT INTERSECTION USING INDEX ");
        strcat(s->plan, s->filter_text_index->name);
    }
    if (s->spatial_index) {
        strcat(s->plan, " | IF hybrid_search RTREE CANDIDATES WITH RECHECK ");
        strcat(s->plan, s->spatial_index->name);
        if (s->spatial_radius) strcat(s->plan, " (RADIUS)");
    }
    if (vector_name) {
        strcat(s->plan, vector_bound ? VECTOR_BOUND_PLAN : VECTOR_PLAN);
        strcat(s->plan, vector_name);
    }
    if (s->distance_order) strcat(s->plan, " | EXACT VECTOR RANK");
    strcat(s->plan, group);
    strcat(s->plan, window);
    strcat(s->plan, distinct);
    strcat(s->plan, sort);
    if (ds_vec_size(&s->checks)) strcat(s->plan, " | CHECK");
    if (s->returning)
        strcat(s->plan, s->delta == DELTA_OLD ? " | OLD TABLE" : s->delta == DELTA_NEW ? " | NEW TABLE" :
                        s->delta == DELTA_FINAL ? " | FINAL TABLE" : " | RETURNING");
    return DB_OK;
}

/* Plans hold a table reference for the lifetime of these borrowed literals. */
/* A GENERATED ALWAYS identity column takes only DEFAULT, unless an INSERT
 * says OVERRIDING SYSTEM VALUE (or OVERRIDING USER VALUE, which replaces
 * the supplied values). */
static db_status_t check_identity_writes(db_stmt_t *s)
{
    db_table_t *t;
    db_target_t *targets;
    db_expr_t *expr;
    db_upsert_set_t *a;
    size_t i, slot, count;
    int named;
    t = s->table;
    targets = (db_target_t *)ds_vec_data(&s->targets);
    count = ds_vec_size(&s->targets);
    /* Generated columns take only DEFAULT, whatever OVERRIDING says. */
    if (ds_vec_size(&t->generated) && !s->default_values) {
        if (s->kind == ST_INSERT && s->insert_source) {
            for (i = 0; i < (count ? count : ds_vec_size(&t->columns)); i++)
                if (db_is_generated(t, count ? targets[i].column : i)) goto generated;
        }
        for (i = 0; !(s->kind == ST_INSERT && s->insert_source) && i < ds_vec_size(&s->write_exprs); i++) {
            expr = *(db_expr_t **)ds_vec_at(&s->write_exprs, i);
            slot = s->kind == ST_UPDATE ? targets[i].column :
                   count ? targets[i % s->insert_width].column : i % s->insert_width;
            if (db_is_generated(t, slot) && expr->op != OP_DEFAULT) goto generated;
        }
        for (a = s->upsert; a; a = a->next)
            if (db_is_generated(t, a->dst) && a->expr->op != OP_DEFAULT) goto generated;
    }
    if (!t->identity || !t->identity_always) return DB_OK;
    if (s->kind == ST_INSERT && !s->overriding && !s->default_values) {
        if (s->insert_source) {
            named = !count;
            for (i = 0; i < count; i++) if (targets[i].column == t->identity_column) named = 1;
            if (named) goto refused;
        }
        for (i = 0; !s->insert_source && i < ds_vec_size(&s->write_exprs); i++) {
            expr = *(db_expr_t **)ds_vec_at(&s->write_exprs, i);
            slot = count ? targets[i % s->insert_width].column : i % s->insert_width;
            if (slot == t->identity_column && expr->op != OP_DEFAULT) goto refused;
        }
    }
    for (i = 0; s->kind == ST_UPDATE && i < ds_vec_size(&s->write_exprs); i++) {
        expr = *(db_expr_t **)ds_vec_at(&s->write_exprs, i);
        if (targets[i].column == t->identity_column && expr->op != OP_DEFAULT) goto refused;
    }
    for (a = s->upsert; a; a = a->next)
        if (a->dst == t->identity_column && a->expr->op != OP_DEFAULT) goto refused;
    return DB_OK;
refused:
    return db_fail(s->db, DB_CONSTRAINT, 0, "a GENERATED ALWAYS identity column takes only DEFAULT");
generated:
    return db_fail(s->db, DB_CONSTRAINT, 0, "a generated column takes only DEFAULT");
}

static db_stmt_rare_t *stmt_rare(db_stmt_t *s);

/* The statement's programs back to mark: those compiled since go. */
static void drop_programs(db_stmt_t *s, size_t mark)
{
    size_t i;
    for (i = mark; i < ds_vec_size(&s->programs); i++)
        ds_vec_destroy(&(*(db_program_t **)ds_vec_at(&s->programs, i))->code);
    ds_vec_resize(&s->programs, mark, NULL);
}

/* The target's expression defaults parsed, before the statement's stack
 * is sized: each as written, and CAST to its column's type. */
static db_status_t parse_defaults(db_stmt_t *s)
{
    db_stmt_rare_t *rare;
    db_column_t *col;
    db_sql_text_t b;
    size_t i;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&s->table->columns); i++) {
        col = (db_column_t *)ds_vec_at(&s->table->columns, i);
        if (!db_expression_default(col)) continue;
        rare = stmt_rare(s);
        if (!rare) return db_alloc_error(s->db);
        if (!rare->default_trees) {
            rare->default_trees = (db_expr_t **)db_arena_alloc(s, 2 * DB_MAX_COLUMNS * sizeof(db_expr_t *));
            rare->default_programs = (db_program_t **)db_arena_alloc(s, DB_MAX_COLUMNS * sizeof(db_program_t *));
            if (!rare->default_trees || !rare->default_programs) return db_alloc_error(s->db);
        }
        status = db_parse_expression(s, s->table->name, col->sequence, &rare->default_trees[2 * i]);
        if (status != DB_OK) return status;
        memset(&b, 0, sizeof(b));
        b.db = s->db;
        db_sql_put(&b, "CAST((");
        db_sql_put(&b, col->sequence);
        db_sql_put(&b, ") AS ");
        db_sql_column_type(&b, col);
        db_sql_put(&b, ")");
        if (b.failed || !b.data) {
            db_free(s->db, b.data);
            return db_alloc_error(s->db);
        }
        status = db_parse_expression(s, s->table->name, b.data, &rare->default_trees[2 * i + 1]);
        db_free(s->db, b.data);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* The expression defaults compiled: as written when the column takes its
 * type as an INSERT assigns it, else CAST (now() for a DATE column, as
 * PostgreSQL assigns it). */
static db_status_t compile_defaults(db_stmt_t *s)
{
    db_stmt_rare_t *rare;
    db_column_t *col;
    db_program_t **out;
    size_t i, mark;
    db_status_t status;
    rare = s->rare;
    if (!rare || !rare->default_trees) return DB_OK;
    for (i = 0; i < ds_vec_size(&s->table->columns); i++) {
        col = (db_column_t *)ds_vec_at(&s->table->columns, i);
        if (!db_expression_default(col) || !rare->default_trees[2 * i]) continue;
        out = &rare->default_programs[i];
        mark = ds_vec_size(&s->programs);
        status = program_new(s, rare->default_trees[2 * i], out, 0, 0);
        if (status != DB_OK) return status;
        if ((*out)->type == DB_NULL || (*out)->type == DB_UNKNOWN || db_can_store_type((*out)->type, col->type))
            continue;
        drop_programs(s, mark);
        status = program_new(s, rare->default_trees[2 * i + 1], out, 0, 0);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

static db_status_t bind_default(db_stmt_t *s, db_expr_t *expr, size_t slot)
{
    db_column_t *column;
    column = (db_column_t *)ds_vec_at(&s->table->columns, slot);
    if (db_expression_default(column)) {
        /* DEFAULT: a marked NULL the write replaces with the expression's
         * value (db_computed_default), computed for each row. */
        expr->op = OP_LITERAL;
        db_value_clear(&expr->value);
        expr->value.zone = DB_DEFAULT_EXPRESSION;
        s->uses_clock = 1;
        return DB_OK;
    }
    if (db_sequence_default(column)) {
        /* The sequence's next value, as NEXTVAL would give it. */
        expr->op = OP_NEXTVAL;
        expr->index = 0;
        expr->name = column->sequence;
        return bind_sequence(s, expr);
    }
    if (s->table->identity && slot == s->table->identity_column) {
        expr->op = OP_NEXTVAL;
        expr->index = 0;
        expr->value.u.relation = s->table;
    } else if (s->kind == ST_INSERT && !s->binding_upsert && column->primary && !column->has_default &&
               slot == s->table->primary) {
        /* The INTEGER primary key's DEFAULT numbers the row as leaving the
         * key out does: a marked NULL the INSERT replaces. */
        expr->op = OP_LITERAL;
        db_value_clear(&expr->value);
        expr->value.zone = DB_DEFAULT_KEY;
        s->default_key = 1;
    } else if (db_uuid_default(column)) {
        expr->op = OP_UUID;
        expr->index = 0;
    } else if (db_uuid_time_default(column)) {
        expr->op = OP_CONTRIB;
        expr->index = 0;
        db_value_clear(&expr->value);
        expr->value.u.basic.integer = CONTRIB_UUID_V1MC;
    } else if (column->clock_default) {
        expr->op = OP_CLOCK;
        expr->value.type = column->type;
        s->uses_clock = 1;
    } else {
        expr->op = OP_LITERAL;
        expr->value = column->default_value;
    }
    return DB_OK;
}

/* Each VALUES column's type from its rows'; a quoted string with no type
 * waits for the others' and is read as their type, as PostgreSQL resolves
 * an unknown literal, text when every row's is one. */
db_status_t db_values_types(db_stmt_t *s)
{
    db_program_t **programs;
    db_projection_t *cols;
    size_t i,width;
    int coerced;
    programs = (db_program_t **)ds_vec_data(&s->programs);
    cols = (db_projection_t *)ds_vec_data(&s->projections);
    width = ds_vec_size(&s->projections);
    for (i=0;i<width;i++) cols[i].values_type = DB_NULL;
    for (i=0;i<ds_vec_size(&s->programs);i++) {
        if (db_program_untyped(programs[i])) continue;
        if (!db_unify_types(&cols[i%width].values_type,programs[i]->type))
            return db_fail(s->db,DB_TYPE,0,"incompatible VALUES column types");
    }
    for (i=0;i<ds_vec_size(&s->programs);i++) {
        if (!db_program_untyped(programs[i])) continue;
        coerced = cols[i%width].values_type == DB_NULL ? 0 :
                  db_coerce_untyped(s, programs[i], cols[i%width].values_type);
        if (coerced < 0) return s->db->error.code;
        if (!coerced && !db_unify_types(&cols[i%width].values_type, programs[i]->type))
            return db_fail(s->db,DB_TYPE,0,"incompatible VALUES column types");
    }
    return DB_OK;
}

/* A positive IN or OR on one key yields a union of candidates. An AND
 * permits using either child, with the full predicate retained as a filter. */
static int probe_column(const db_expr_t *expr, size_t pk, int row_id)
{
    if (row_id) return expr->op == OP_ROW_ID && expr->index == 0;
    return expr->op == OP_COLUMN && expr->index == pk;
}

static int membership_list(const db_expr_t *expr)
{
    return expr->op == OP_IN ||
           (expr->op == OP_ANY_VALUES && expr->value.u.basic.integer == OP_EQ);
}

/* x = ANY (array): its elements a list known when the run starts. */
static int array_list(const db_expr_t *expr)
{
    return expr->op == OP_ANY_ARRAY && expr->value.u.basic.integer == OP_EQ && expr->left && expr->left->next;
}

static db_stmt_rare_t *stmt_rare(db_stmt_t *s);
static int range_operand(const db_expr_t *expr);

/* A key value of a list: bound, or (computed) one a run computes once,
 * as CAST(? AS INTEGER). */
static int list_key(const db_expr_t *expr, int computed)
{
    return is_bound_value(expr) || (computed && range_operand(expr));
}

/* A positive tuple list on a unique key can probe any indexed component.
 * Other components remain part of the executable SQL predicate. */
static int tuple_probe_keys(db_expr_t *expr, size_t pk, int row_id,
                            db_expr_t **keys, size_t *n, int computed)
{
    size_t width, col, pos;
    db_expr_t *arg;
    width = expr->value.u.row_test.width;
    arg = expr->left;
    for (col = 0; col < width && !probe_column(arg, pk, row_id); col++)
        arg = arg->next;
    if (col == width) return 0;
    for (pos = col + width; pos < expr->index; pos += width) {
        arg = advance_operand(arg, width);
        if (!list_key(arg, computed)) return 0;
        if (keys) keys[*n] = arg;
        (*n)++;
    }
    return 1;
}

static int collect_probe_keys(db_expr_t *expr, size_t pk, int row_id,
                              db_expr_t **keys, size_t *n, int *residual, int computed, unsigned char *arrays)
{
    db_expr_t *col, *arg;
    if (expr->op == OP_OR)
        return collect_probe_keys(expr->left, pk, row_id, keys, n, residual, computed, arrays) &&
               collect_probe_keys(expr->right, pk, row_id, keys, n, residual, computed, arrays);
    if (expr->op == OP_ROW_ANY && expr->value.u.row_test.comparison == OP_EQ) {
        *residual = 1;
        return tuple_probe_keys(expr, pk, row_id, keys, n, computed);
    }
    if (expr->op == OP_AND) {
        size_t count;
        count = 0;
        *residual = 1;
        if (collect_probe_keys(expr->left, pk, row_id, NULL, &count, residual, computed, NULL)) {
            if (!keys) { *n += count; return 1; }
            return collect_probe_keys(expr->left, pk, row_id, keys, n, residual, computed, arrays);
        }
        return collect_probe_keys(expr->right, pk, row_id, keys, n, residual, computed, arrays);
    }
    col = expr->left;
    if (array_list(expr)) {
        /* key = ANY (array): one entry, its elements each probed (db.c's
         * probe_membership); a resident table's only. */
        if (!computed || !probe_column(col, pk, row_id) || !list_key(col->next, computed)) return 0;
        if (keys) {
            keys[*n] = col->next;
            if (arrays) arrays[*n] = 1;
        }
        (*n)++;
        return 1;
    }
    if (expr->op == OP_EQ || expr->op == OP_NOT_DISTINCT) {
        arg = expr->right;
        if (list_key(col, computed)) { col = expr->right; arg = expr->left; }
        if (!probe_column(col, pk, row_id) || !list_key(arg, computed)) return 0;
        if (keys) keys[*n] = arg;
        (*n)++;
        return 1;
    }
    if (!membership_list(expr) || !probe_column(col, pk, row_id)) return 0;
    for (arg = col->next; arg; arg = arg->next) {
        if (!list_key(arg, computed)) return 0;
        if (keys) keys[*n] = arg;
        (*n)++;
    }
    return 1;
}

static db_status_t plan_membership(db_stmt_t *s, db_expr_t *expr)
{
    int row_id = 0, residual = 0, computed;
    size_t n = 0, pk = 0, i;
    db_status_t status;
    if (!expr || s->lookup || s->probe_list || !s->table || s->info || s->series ||
        s->preserves_right) return DB_OK;
    /* A resident table's keys may be computed once a run (db.c's
     * probe_membership evaluates them); a paged one's are bound. */
    computed = !s->table->disk;
    if (expr->op == OP_AND) {
        status = plan_membership(s, expr->left);
        return status == DB_OK ? plan_membership(s, expr->right) : status;
    }
    if (!membership_list(expr) && !array_list(expr) && expr->op != OP_OR && expr->op != OP_ROW_ANY) return DB_OK;
    pk = s->table->primary;
    for (row_id = 0; row_id <= 1; row_id++) {
        if (!row_id && (pk == DB_NONE || (s->table->disk && !db_disk_keys_ordered(s->table) && !db_disk_indexed(s->table)))) continue;
        n = 0;
        residual = 0;
        if (collect_probe_keys(expr, pk, row_id, NULL, &n, &residual, computed, NULL) && n) break;
    }
    if (row_id > 1) return DB_OK;
    if (n > DB_NONE/sizeof(size_t) || n > DB_NONE/sizeof(db_expr_t *))
        return db_fail(s->db, DB_LIMIT, 0, "too many index probes");
    s->probe_slots = (size_t *)db_arena_alloc(s, n*sizeof(size_t));
    s->probe_list = (db_expr_t **)db_arena_alloc(s, n*sizeof(db_expr_t *));
    if (!s->probe_slots || !s->probe_list) return db_alloc_error(s->db);
    s->probe_row_id = row_id;
    s->probe_exact = !residual && expr == s->where && !s->table->disk && !ds_vec_size(&s->joins);
    s->probe_keys = 0;
    if (computed) {
        /* Which entries are arrays, = ANY's (each an array's elements). */
        if (!stmt_rare(s)) return db_alloc_error(s->db);
        s->rare->member_arrays = (unsigned char *)db_arena_alloc(s, n);
        if (!s->rare->member_arrays) return db_alloc_error(s->db);
    }
    collect_probe_keys(expr, pk, row_id, s->probe_list, &s->probe_keys, &residual, computed,
                       computed ? s->rare->member_arrays : NULL);
    for (i = 0; i < s->probe_keys; i++) {
        if (is_bound_value(s->probe_list[i])) continue;
        if (!stmt_rare(s)) return db_alloc_error(s->db);
        if (!s->rare->member_programs) {
            s->rare->member_programs = (db_program_t **)db_arena_alloc(s, s->probe_keys * sizeof(db_program_t *));
            if (!s->rare->member_programs) return db_alloc_error(s->db);
        }
        status = program_new(s, s->probe_list[i], &s->rare->member_programs[i], 0, 0);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Never narrow an OR or a negated predicate to its positive matches.
 * The query must be independent of the scanned row. All expression
 * subqueries currently have a separate, uncorrelated name scope. */
static void plan_query_probes(db_stmt_t *s, db_expr_t *expr)
{
    db_expr_t *column, *query;
    db_derived_t *d;
    if (!expr || s->probe_query || s->lookup || s->probe_list || !s->table ||
        s->series || s->info || s->preserves_right) return;
    if (expr->op == OP_AND) {
        plan_query_probes(s, expr->left);
        plan_query_probes(s, expr->right);
        return;
    }
    if (expr->op == OP_SUBQUERY) {
        query = expr;
        column = expr->left;
        d = query->value.u.query;
        if (d->kind != SOURCE_ANY || d->comparison != OP_EQ || d->correlated || d->row_width) return;
    } else if (expr->op == OP_EQ || expr->op == OP_NOT_DISTINCT) {
        query = expr->right;
        column = expr->left;
        if (column->op == OP_SUBQUERY) { query = expr->left; column = expr->right; }
        if (query->op != OP_SUBQUERY || query->value.u.query->kind != SOURCE_SCALAR ||
            query->value.u.query->correlated) return;
    } else return;
    if (column->op == OP_ROW_ID && column->index == 0) s->probe_row_id = 1;
    else if (column->op != OP_COLUMN || column->index != s->table->primary ||
             (s->table->disk && !db_disk_keys_ordered(s->table) && !db_disk_indexed(s->table))) return;
    /* Keys of the other kind of datetime (with or without a time zone)
     * would be looked up as stored: the WHERE compares them instead. */
    if (db_zone_mixed(((db_column_t *)ds_vec_at(&s->table->columns, column->index))->type,
                      ((db_column_t *)ds_vec_at(&query->value.u.query->table->columns, 0))->type)) {
        s->probe_row_id = 0;
        return;
    }
    s->probe_query = query;
}

/* Equalities between a column of the scanned table and a value fixed for
 * one execution, from the top-level conjuncts of WHERE. */
/* An expression index's key: its hidden column and the expression the
 * column stores, as parsed from the column's generation text. */
typedef struct hidden_key {
    size_t column;
    db_expr_t *expr;
} hidden_key_t;

/* The keys of the table's expression indexes. */
static size_t hidden_keys(db_stmt_t *s, hidden_key_t *keys)
{
    const db_generated_t *g;
    db_expr_t *e;
    size_t i, n;
    for (i = n = 0; i < ds_vec_size(&s->table->generated) && n < DB_MAX_COLUMNS; i++) {
        g = (const db_generated_t *)ds_vec_at(&s->table->generated, i);
        if (!db_hidden_column((db_column_t *)ds_vec_at(&s->table->columns, g->column))) continue;
        if (db_parse_expression(s, s->table->name, g->text, &e) != DB_OK) {
            db_clear_error(s->db);
            continue;
        }
        keys[n].column = g->column;
        keys[n++].expr = e;
    }
    return n;
}

/* Whether a bound WHERE operand computes what an unbound expression does:
 * the same operators and literals over the same columns of the table,
 * none of them under a collation (the index holds values as they are). */
static int same_tree(const db_stmt_t *s, const db_expr_t *a, const db_expr_t *b, size_t depth)
{
    const db_expr_t *x, *y;
    const db_column_t *column;
    if (!a || !b) return a == b;
    if (depth > 64 || a->op != b->op) return 0;
    if (a->op == OP_COLUMN) {
        if (a->index >= s->left_width || a->index >= ds_vec_size(&s->table->columns) || a->collation ||
            !b->name || (b->qualifier && strcmp(b->qualifier, db_bare_name(s->table->name)))) return 0;
        column = (const db_column_t *)ds_vec_at((ds_vec_t *)&s->table->columns, a->index);
        return !strcmp(column->name, b->name) && !column->collation;
    }
    if (a->op == OP_LITERAL) {
        if (a->value.type != b->value.type || a->untyped != b->untyped) return 0;
        if (db_is_string(a->value.type))
            return a->value.u.basic.text.size == b->value.u.basic.text.size &&
                   !memcmp(a->value.u.basic.text.data, b->value.u.basic.text.data, a->value.u.basic.text.size);
        return a->value.type == DB_NULL || !db_compare_values(&a->value, &b->value);
    }
    if (a->op < OP_NEG || a->op == OP_SUBQUERY || a->op == OP_CALL || a->index != b->index ||
        a->value.type != b->value.type) return 0;
    if (DB_JSON_OP(a->op)) {
        if (!same_json_options(&a->value, &b->value)) return 0;
    } else if (a->op == OP_CAST || a->op == OP_TRY_CAST) {
        if (a->value.u.cast.precision != b->value.u.cast.precision || a->value.u.cast.scale != b->value.u.cast.scale ||
            a->value.u.cast.smallint != b->value.u.cast.smallint ||
            a->value.u.cast.fixed_char != b->value.u.cast.fixed_char ||
            a->value.u.cast.pg_type != b->value.u.cast.pg_type ||
            a->value.u.cast.char_limit != b->value.u.cast.char_limit ||
            a->value.u.cast.cardinality != b->value.u.cast.cardinality) return 0;
    } else if (a->value.u.basic.integer != b->value.u.basic.integer) return 0;
    for (x = a->left, y = b->left; x || y; x = x->next, y = y->next)
        if (!x || !y || !same_tree(s, x, y, depth + 1)) return 0;
    return same_tree(s, a->right, b->right, depth + 1);
}

/* Each column's value an equality of the WHERE gives it: bound, or
 * computed once a run (range_operand: CAST(? AS UUID), lower(?)). */
static void index_equalities(db_stmt_t *s, db_expr_t *expr, db_expr_t **values, const hidden_key_t *keys,
                             size_t key_count)
{
    db_expr_t *column, *value;
    size_t k;
    if (!expr) return;
    if (expr->op == OP_AND) {
        index_equalities(s, expr->left, values, keys, key_count);
        index_equalities(s, expr->right, values, keys, key_count);
        return;
    }
    if (expr->op != OP_EQ) return;
    column = expr->left;
    value = expr->right;
    if (column->op != OP_COLUMN) { column = expr->right; value = expr->left; }
    if (column->op != OP_COLUMN) {
        /* An expression index's expression = value. */
        for (k = 0; k < key_count; k++) {
            if (values[keys[k].column]) continue;
            if (range_operand(expr->right) && same_tree(s, expr->left, keys[k].expr, 0))
                values[keys[k].column] = expr->right;
            else if (range_operand(expr->left) && same_tree(s, expr->right, keys[k].expr, 0))
                values[keys[k].column] = expr->left;
        }
        return;
    }
    if (column->index >= s->left_width || !range_operand(value)) return;
    if (!values[column->index]) values[column->index] = value;
}

/* The programs of a probe's computed values: each run evaluates them
 * before it probes (db.c's probe_index). */
static db_status_t probe_programs(db_stmt_t *s, size_t count)
{
    db_expr_t *v;
    size_t j, n;
    db_status_t status;
    for (j = n = 0; j < count; j++)
        if (s->index_keys[j] && !is_bound_value(s->index_keys[j])) n++;
    for (v = s->rare ? s->rare->in_values : NULL; v; v = s->rare->in_array ? NULL : v->next)
        if (!is_bound_value(v)) n++;
    if (!n) return DB_OK;
    if (!stmt_rare(s)) return db_alloc_error(s->db);
    s->rare->key_programs = (db_program_t **)db_arena_alloc(s, count * sizeof(db_program_t *));
    if (!s->rare->key_programs) return db_alloc_error(s->db);
    for (j = 0; j < count; j++)
        if (s->index_keys[j] && !is_bound_value(s->index_keys[j])) {
            status = program_new(s, s->index_keys[j], &s->rare->key_programs[j], 0, 0);
            if (status != DB_OK) return status;
        }
    for (v = s->rare->in_values, n = 0; v; v = s->rare->in_array ? NULL : v->next) n++;
    if (!n) return DB_OK;
    s->rare->list_programs = (db_program_t **)db_arena_alloc(s, n * sizeof(db_program_t *));
    if (!s->rare->list_programs) return db_alloc_error(s->db);
    for (v = s->rare->in_values, j = 0; v; v = s->rare->in_array ? NULL : v->next, j++)
        if (!is_bound_value(v)) {
            status = program_new(s, v, &s->rare->list_programs[j], 0, 0);
            if (status != DB_OK) return status;
        }
    return DB_OK;
}

static int covered(db_expr_t **values, const size_t *columns, size_t count)
{
    size_t j;
    for (j = 0; j < count; j++) if (!values[columns[j]]) return 0;
    return 1;
}

/* The WHERE's conjuncts that are IN lists of a plain column, of up to 64
 * values fixed for the execution (bound or computed once a run): lists[c]
 * the first value for column c. A column = ANY (array) has the array
 * there, arrays[c] set: its elements are the list. */
static void index_in_lists(const db_stmt_t *s, const db_expr_t *expr, db_expr_t **lists, unsigned char *arrays)
{
    const db_expr_t *arg;
    size_t n;
    if (!expr) return;
    if (expr->op == OP_AND) {
        index_in_lists(s, expr->left, lists, arrays);
        index_in_lists(s, expr->right, lists, arrays);
        return;
    }
    if (array_list(expr)) {
        if (expr->left->op != OP_COLUMN || expr->left->index >= s->left_width || !range_operand(expr->left->next) ||
            lists[expr->left->index]) return;
        lists[expr->left->index] = expr->left->next;
        arrays[expr->left->index] = 1;
        return;
    }
    if (!membership_list(expr) || !expr->left || expr->left->op != OP_COLUMN || expr->left->index >= s->left_width)
        return;
    for (n = 0, arg = expr->left->next; arg; arg = arg->next)
        if (!range_operand(arg) || ++n > 64) return;
    if (n && !lists[expr->left->index]) lists[expr->left->index] = expr->left->next;
}

/* Whether every conjunct of expr is one of the terms a UNIQUE key's probe
 * took: an equality of one of its columns with the value it probes, or the
 * IN list of the column it lists (lists[c] its first value). */
static int key_terms_only(const db_expr_t *expr, db_expr_t **values, db_expr_t **lists, const size_t *columns,
                          size_t count)
{
    const db_expr_t *col, *value;
    size_t j;
    if (!expr) return 0;
    if (expr->op == OP_AND)
        return key_terms_only(expr->left, values, lists, columns, count) &&
               key_terms_only(expr->right, values, lists, columns, count);
    col = expr->left;
    if (!col) return 0;
    if (expr->op == OP_EQ) {
        value = expr->right;
        if (col->op != OP_COLUMN) {
            col = expr->right;
            value = expr->left;
        }
        if (!col || col->op != OP_COLUMN) return 0;
        for (j = 0; j < count; j++)
            if (columns[j] == col->index && values[col->index] == value) return 1;
        return 0;
    }
    if ((!membership_list(expr) && !array_list(expr)) || col->op != OP_COLUMN || !lists) return 0;
    for (j = 0; j < count; j++)
        if (columns[j] == col->index && lists[col->index] == col->next && !values[col->index]) return 1;
    return 0;
}

/* A key whose columns are equal but for one with an IN list: its place
 * (count when none). */
static size_t covered_but_list(db_expr_t **values, db_expr_t **lists, const size_t *columns, size_t count)
{
    size_t j, at;
    for (at = count, j = 0; j < count; j++) {
        if (values[columns[j]]) continue;
        if (at < count || !lists[columns[j]]) return count;
        at = j;
    }
    return at;
}

/* Whether, by the table's statistics, reading every row costs less than
 * probing the index for the rows its equalities keep: cost_row prices a
 * row a scan reads, cost_probe and cost_index_row a probe and each row it
 * hands over (engine.c), as EXPLAIN's COSTS does, the rows kept those of
 * each column's share of its distinct values. By the measured defaults an
 * index pays below some 28% of the rows. Without statistics, the index. */
static int scan_cheaper(const db_stmt_t *s, const db_index_t *ix, size_t columns)
{
    const db_table_stats_t *stats;
    const db_column_stats_t *c;
    double rows, kept;
    size_t j;
    stats = s->table->stats;
    if (!stats || !stats->columns) return 0;
    rows = (double)ds_vec_size((ds_vec_t *)&s->table->rows) - (double)s->table->holes;
    if (rows <= 0) return 0;
    kept = rows;
    for (j = 0; j < columns && j < ix->count; j++) {
        c = &stats->columns[ix->columns[j]];
        if (c->distinct <= 0) return 0;
        kept *= (1.0 - c->null_frac) / (c->distinct < 1.0 ? 1.0 : c->distinct);
    }
    return db_cost_probe(s->db) + kept * db_cost_index_row(s->db) > rows * db_cost_row(s->db);
}

/* Without a primary-key path, equalities that cover a UNIQUE key or a
 * secondary index read candidates from it, unless the statistics price a
 * scan below it (scan_cheaper). The whole WHERE still runs. */
static db_status_t plan_index(db_stmt_t *s)
{
    db_expr_t *values[DB_MAX_COLUMNS];
    hidden_key_t keys[DB_MAX_COLUMNS];
    db_unique_t *u;
    db_index_t *ix;
    const size_t *columns;
    size_t i, j, count, key_count, at;
    if (!s->where || !s->table || s->table->disk || s->info || s->series || s->left_derived || s->lookup ||
        s->lookup_row_id || s->probe_list || s->probe_query || s->key_range || s->lower_id || s->upper_id ||
        s->preserves_right || s->kind == ST_INSERT || s->left_width > DB_MAX_COLUMNS ||
        (!ds_vec_size(&s->table->uniques) && !ds_vec_size(&s->table->indexes))) return DB_OK;
    memset(values, 0, sizeof(values));
    key_count = ds_vec_size(&s->table->generated) ? hidden_keys(s, keys) : 0;
    index_equalities(s, s->where, values, keys, key_count);
    for (i = 0; !s->unique_probe && i < ds_vec_size(&s->table->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&s->table->uniques, i);
        if (!u->overlaps && covered(values, u->columns, u->count)) s->unique_probe = u;
    }
    for (i = 0; !s->unique_probe && i < ds_vec_size(&s->table->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
        /* An index holds values as they are: none for a collated column. */
        for (j = 0; j < ix->count; j++)
            if (((db_column_t *)ds_vec_at(&s->table->columns, ix->columns[j]))->collation) break;
        if (j == ix->count && ix->count && covered(values, ix->columns, ix->count) &&
            (!s->index_probe || ix->count > s->index_probe->count))
            s->index_probe = ix;
    }
    if (!s->unique_probe && s->index_probe && scan_cheaper(s, s->index_probe, s->index_probe->count))
        s->index_probe = NULL;
    at = DB_NONE;
    if (!s->unique_probe) {
        /* An IN list on one of a UNIQUE key's columns, or of a composite
         * index's wider than an index of equalities, the others equal: a
         * probe for each of its values, as PostgreSQL's array scan of an
         * index. One column's list of an index is an ordered view's
         * IN-list range. */
        db_expr_t *lists[DB_MAX_COLUMNS];
        unsigned char arrays[DB_MAX_COLUMNS];
        size_t wider;
        memset(lists, 0, sizeof(lists));
        memset(arrays, 0, sizeof(arrays));
        index_in_lists(s, s->where, lists, arrays);
        for (i = 0; !s->unique_probe && i < ds_vec_size(&s->table->uniques); i++) {
            u = *(db_unique_t **)ds_vec_at(&s->table->uniques, i);
            j = u->overlaps ? u->count : covered_but_list(values, lists, u->columns, u->count);
            if (j < u->count) {
                s->unique_probe = u;
                s->index_probe = NULL;
                at = j;
            }
        }
        wider = s->index_probe ? s->index_probe->count : 1;
        for (i = 0; !s->unique_probe && i < ds_vec_size(&s->table->indexes); i++) {
            size_t k;
            ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
            for (k = 0; k < ix->count; k++)
                if (((db_column_t *)ds_vec_at(&s->table->columns, ix->columns[k]))->collation) break;
            if (k < ix->count || ix->count <= wider) continue;
            j = covered_but_list(values, lists, ix->columns, ix->count);
            if (j < ix->count) {
                s->index_probe = ix;
                wider = ix->count;
                at = j;
            }
        }
        if (at != DB_NONE) {
            if (!stmt_rare(s)) return db_alloc_error(s->db);
            columns = s->unique_probe ? s->unique_probe->columns : s->index_probe->columns;
            s->rare->in_values = lists[columns[at]];
            s->rare->in_array = arrays[columns[at]];
            s->rare->in_key = at;
            if (s->unique_probe && key_terms_only(s->where, values, lists, columns, s->unique_probe->count))
                s->rare->key_exact = 1;
        }
    }
    if (!s->unique_probe && !s->index_probe) return DB_OK;
    if (s->unique_probe && at == DB_NONE &&
        key_terms_only(s->where, values, NULL, s->unique_probe->columns, s->unique_probe->count)) {
        if (!stmt_rare(s)) return db_alloc_error(s->db);
        s->rare->key_exact = 1;
    }
    columns = s->unique_probe ? s->unique_probe->columns : s->index_probe->columns;
    count = s->unique_probe ? s->unique_probe->count : s->index_probe->count;
    s->index_keys = (db_expr_t **)db_arena_alloc(s, count * sizeof(db_expr_t *));
    if (!s->index_keys) return db_alloc_error(s->db);
    for (j = 0; j < count; j++) s->index_keys[j] = values[columns[j]];
    return probe_programs(s, count);
}

/* Whether an index's ordered view (index.c) can serve a column: its
 * values compare there as WHERE and ORDER BY compare them. Strings under
 * a collation or of an enumerated type compare otherwise. */
static int view_column(const db_stmt_t *s, size_t column)
{
    return plain_view_column(s->db, s->table, column);
}

/* Whether an ordered view orders a column of t as comparisons do. */
static int plain_view_column(db_t *db, const db_table_t *t, size_t column)
{
    const db_column_t *col;
    if (column >= ds_vec_size((ds_vec_t *)&t->columns)) return 0;
    col = (const db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, column);
    switch (col->type) {
    case DB_INTEGER: case DB_BOOLEAN: case DB_BIGINT: case DB_DECIMAL: case DB_DATE: case DB_TIME:
    case DB_TIMESTAMP: case DB_DOUBLE: case DB_BINARY: case DB_TIME_TZ: case DB_TIMESTAMP_TZ:
        return 1;
    case DB_TEXT:
        return !col->collation && !col->labels && (!col->domain || !db_enum_labels(db, col->domain));
    default:
        return 0;
    }
}

/* Whether a WHERE or ORDER BY operand reads a column: the column itself,
 * or the expression an expression index keeps in it (key). */
static int reads_column(const db_stmt_t *s, const db_expr_t *e, size_t column, const db_expr_t *key)
{
    if (!e) return 0;
    if (e->op == OP_COLUMN) return e->index == column;
    return key && same_tree(s, e, key, 0);
}

/* The bounds the WHERE's conjuncts put on a column: comparisons with a
 * value fixed for one execution, BETWEEN, and equality (a prefix of a
 * longer index). The first of each side found is kept. */
/* A range bound fixed for one execution though computed, as CAST(? AS
 * DATE), ? + 1 or now() - INTERVAL '1' DAY: no column, subquery,
 * sequence, user function, or value that changes from row to row. */
static int computed_bound(const db_expr_t *expr, size_t depth)
{
    const db_expr_t *arg;
    if (!expr || depth > 64) return 0;
    if (is_bound_value(expr) || expr->op == OP_CLOCK) return 1;
    if (expr->op < OP_NEG || expr->op == OP_SUBQUERY || expr->op == OP_NEXTVAL || expr->op == OP_CURRVAL ||
        expr->op == OP_SETVAL || expr->op == OP_RANDOM || expr->op == OP_UUID || expr->op == OP_CALL ||
        expr->op == OP_SAMPLE || expr->op == OP_AGG || expr->op == OP_GROUP || expr->op == OP_SET_CONFIG ||
        expr->op == OP_ADVISORY || expr->op == OP_RAISE_ERROR ||
        (expr->op == OP_CQL && db_cql_volatile((int)expr->value.u.basic.integer)) ||
        (expr->op == OP_CONTRIB && db_contrib_volatile((int)expr->value.u.basic.integer)))
        return 0;
    for (arg = expr->left; arg; arg = arg->next)
        if (!computed_bound(arg, depth + 1)) return 0;
    return !expr->right || computed_bound(expr->right, depth + 1);
}

static int range_operand(const db_expr_t *expr)
{
    return is_bound_value(expr) || computed_bound(expr, 0);
}

static void column_bounds(db_stmt_t *s, db_expr_t *expr, size_t column, const db_expr_t *key, db_expr_t **lower,
                          int *lower_open, db_expr_t **upper, int *upper_open)
{
    db_expr_t *col, *bound;
    int reversed, less;
    if (expr->op == OP_AND) {
        column_bounds(s, expr->left, column, key, lower, lower_open, upper, upper_open);
        column_bounds(s, expr->right, column, key, lower, lower_open, upper, upper_open);
        return;
    }
    col = expr->left;
    if (!col) return;
    if (expr->op == OP_BETWEEN) {
        if (!reads_column(s, col, column, key) || !col->next || !col->next->next ||
            !range_operand(col->next) || !range_operand(col->next->next)) return;
        if (!*lower) { *lower = col->next; *lower_open = 0; }
        if (!*upper) { *upper = col->next->next; *upper_open = 0; }
        return;
    }
    if (expr->op != OP_EQ && (expr->op < OP_LT || expr->op > OP_GE)) return;
    reversed = range_operand(col);
    bound = reversed ? col : expr->right;
    if (reversed) col = expr->right;
    if (!col || !bound || !reads_column(s, col, column, key) || !range_operand(bound)) return;
    if (expr->op == OP_EQ) {
        if (!*lower) { *lower = bound; *lower_open = 0; }
        if (!*upper) { *upper = bound; *upper_open = 0; }
        return;
    }
    less = expr->op == OP_LT || expr->op == OP_LE;
    if (less != reversed) {
        if (!*upper) { *upper = bound; *upper_open = expr->op == OP_LT || expr->op == OP_GT; }
    } else if (!*lower) {
        *lower = bound;
        *lower_open = expr->op == OP_LT || expr->op == OP_GT;
    }
}

/* Whether the conjuncts of expr are exactly the bounds plan_index_range
 * took: rows inside them then satisfy the WHERE (as key_terms). */
static int index_terms(const db_stmt_t *s, const db_expr_t *expr, const db_expr_t *key, int *lower, int *upper)
{
    const db_expr_t *col, *bound;
    size_t column;
    int reversed, less;
    if (expr->op == OP_AND)
        return index_terms(s, expr->left, key, lower, upper) && index_terms(s, expr->right, key, lower, upper);
    column = s->range_index->columns[0];
    col = expr->left;
    if (!col) return 0;
    if (expr->op == OP_BETWEEN) {
        if (!reads_column(s, col, column, key) || col->next != s->range_lower ||
            !col->next || col->next->next != s->range_upper) return 0;
        ++*lower;
        ++*upper;
        return 1;
    }
    if (expr->op != OP_EQ && (expr->op < OP_LT || expr->op > OP_GE)) return 0;
    reversed = range_operand(col);
    bound = reversed ? col : expr->right;
    if (reversed) col = expr->right;
    if (!col || !reads_column(s, col, column, key)) return 0;
    if (expr->op == OP_EQ) {
        if (bound != s->range_lower || bound != s->range_upper) return 0;
        ++*lower;
        ++*upper;
        return 1;
    }
    less = expr->op == OP_LT || expr->op == OP_LE;
    if (less != reversed) {
        if (bound != s->range_upper) return 0;
        ++*upper;
    } else {
        if (bound != s->range_lower) return 0;
        ++*lower;
    }
    return 1;
}

/* Without another path, WHERE bounds on a secondary index's first column
 * read candidates from the index's ordered view; two bounds beat one. The
 * executor scans instead when the range holds much of the table. The
 * whole WHERE still runs. */
/* The expression an expression index keeps in a hidden column, or NULL. */
static const db_expr_t *column_key(const hidden_key_t *keys, size_t key_count, size_t column)
{
    size_t k;
    for (k = 0; k < key_count; k++) if (keys[k].column == column) return keys[k].expr;
    return NULL;
}

/* A conjunct col IN (values fixed for one execution), or col LIKE
 * pattern [ESCAPE e] with both fixed, on a column (or an expression index's
 * expression); the first found. */
static void column_lists(db_stmt_t *s, db_expr_t *expr, size_t column, const db_expr_t *key, db_expr_t **in,
                         db_expr_t **like)
{
    db_expr_t *arg;
    if (expr->op == OP_AND) {
        column_lists(s, expr->left, column, key, in, like);
        column_lists(s, expr->right, column, key, in, like);
        return;
    }
    if (!expr->left || !reads_column(s, expr->left, column, key)) return;
    if (array_list(expr) && !*in) {
        /* = ANY (array): the elements, read when the run starts. */
        if (range_operand(expr->left->next)) *in = expr;
    } else if (expr->op == OP_IN && !*in) {
        for (arg = expr->left->next; arg; arg = arg->next)
            if (!range_operand(arg)) return;
        if (expr->left->next) *in = expr;
    } else if (expr->op == OP_LIKE && !*like) {
        const db_expr_t *pattern, *escape, *lead;
        for (arg = expr->left->next; arg; arg = arg->next)
            if (!range_operand(arg)) return;
        pattern = expr->left->next;
        if (!pattern) return;
        escape = pattern->next;
        /* A computed pattern seen to open with a wildcard has no prefix. */
        for (lead = pattern; lead->op == OP_PIPE || lead->op == OP_CONCAT; lead = lead->left) {}
        if (lead != pattern && lead->op == OP_LITERAL && lead->value.type == DB_TEXT &&
            lead->value.u.basic.text.size &&
            (lead->value.u.basic.text.data[0] == '%' || lead->value.u.basic.text.data[0] == '_')) return;
        /* A pattern known now needs a prefix. */
        if (pattern->op == OP_LITERAL && (!escape || escape->op == OP_LITERAL)) {
            size_t n;
            if (pattern->value.type != DB_TEXT) return;
            if (escape && (escape->value.type != DB_TEXT || escape->value.u.basic.text.size != 1)) return;
            n = db_like_prefix(pattern->value.u.basic.text.data, pattern->value.u.basic.text.size,
                               escape ? (unsigned char)escape->value.u.basic.text.data[0] :
                               s->db->text_mode & DB_TEXT_LIKE_BACKSLASH ? '\\' : -1, NULL);
            if (!n || n == DB_NONE) return;
        }
        *like = expr;
    }
}


/* A conjunct vector @@ query whose vector reads the column (or the
 * expression an index keeps in it), its query fixed for one run. */
static db_expr_t *text_match(db_stmt_t *s, db_expr_t *expr, size_t column, const db_expr_t *key)
{
    db_expr_t *found;
    if (expr->op == OP_AND) {
        found = text_match(s, expr->left, column, key);
        return found ? found : text_match(s, expr->right, column, key);
    }
    if (expr->op != OP_TS_MATCH || !expr->left || !expr->left->next || expr->left->next->next ||
        !reads_column(s, expr->left, column, key) || !range_operand(expr->left->next)) return NULL;
    return expr;
}

/* The operators a JSONB index answers (jsonb_match). */
static int jsonb_operator(int op)
{
    return op == OP_JSONB_CONTAINS || op == OP_JSONB_EXISTS || op == OP_JSONB_EXISTS_ANY || op == OP_JSONB_EXISTS_ALL ||
           op == OP_JSONB_PATH_EXISTS || op == OP_JSONB_PATH_MATCH;
}

/* A conjunct j @> b, j ? k, j ?| keys or j ?& keys (or their functions)
 * whose j reads the column (or the expression an index keeps in it), its
 * other side fixed for one run: what a JSONB index answers. */
static db_expr_t *jsonb_match(db_stmt_t *s, db_expr_t *expr, size_t column, const db_expr_t *key)
{
    db_expr_t *found;
    if (expr->op == OP_AND) {
        found = jsonb_match(s, expr->left, column, key);
        return found ? found : jsonb_match(s, expr->right, column, key);
    }
    if ((expr->op != OP_JSONB_CONTAINS && expr->op != OP_JSONB_EXISTS && expr->op != OP_JSONB_EXISTS_ANY &&
         expr->op != OP_JSONB_EXISTS_ALL && expr->op != OP_JSONB_PATH_EXISTS && expr->op != OP_JSONB_PATH_MATCH &&
         expr->op != OP_TS_MATCH) || !expr->left || !expr->left->next || expr->left->next->next ||
        !reads_column(s, expr->left, column, key) || !range_operand(expr->left->next)) return NULL;
    /* @@ on a JSONB column is jsonpath's (the program reads it so too). */
    if (expr->op == OP_TS_MATCH) expr->op = OP_JSONB_PATH_MATCH;
    return expr;
}

/* A conjunct a @> b, a <@ b or a && b (or their functions), either way
 * round, whose a reads the array column (or the expression an index keeps
 * in it) and whose b is fixed for one run: what an index of its elements
 * answers (jsonb_index.c). Turned so the column comes first, as the
 * candidates read it. */
static db_expr_t *array_match(db_stmt_t *s, db_expr_t *expr, size_t column, const db_expr_t *key)
{
    db_expr_t *found, *a, *b;
    if (expr->op == OP_AND) {
        found = array_match(s, expr->left, column, key);
        return found ? found : array_match(s, expr->right, column, key);
    }
    if ((expr->op != OP_JSONB_CONTAINS && expr->op != OP_JSONB_CONTAINED && expr->op != OP_ARRAY_CONTAINS &&
         expr->op != OP_ARRAY_CONTAINED && expr->op != OP_ARRAY_OVERLAP) || !expr->left || !expr->left->next ||
        expr->left->next->next) return NULL;
    a = expr->left;
    b = a->next;
    if (reads_column(s, a, column, key) && range_operand(b)) return expr;
    if (!reads_column(s, b, column, key) || !range_operand(a)) return NULL;
    b->next = a;
    a->next = NULL;
    expr->left = b;
    expr->op = expr->op == OP_JSONB_CONTAINS ? OP_JSONB_CONTAINED : expr->op == OP_JSONB_CONTAINED ? OP_JSONB_CONTAINS :
               expr->op == OP_ARRAY_CONTAINS ? OP_ARRAY_CONTAINED : expr->op == OP_ARRAY_CONTAINED ? OP_ARRAY_CONTAINS :
               expr->op;
    return expr;
}

/* Whether a column holds tsvectors: an expression index's expression, or
 * a generated column's, makes them (to_tsvector, a cast to tsvector,
 * setweight or strip of one), or it is stored TEXT (a TSVECTOR column),
 * whose values the text index reads as @@ does: as tsvectors, giving up
 * on the first that is none (fts.c). */
static int tsvector_column(db_stmt_t *s, size_t column, const db_expr_t *key)
{
    const db_expr_t *e;
    db_expr_t *parsed;
    const db_generated_t *g;
    const db_column_t *col;
    size_t i;
    int generated;
    e = key;
    generated = key != NULL;
    for (i = 0; !e && i < ds_vec_size(&s->table->generated); i++) {
        g = (const db_generated_t *)ds_vec_at(&s->table->generated, i);
        if (g->column != column) continue;
        generated = 1;
        if (db_parse_expression(s, s->table->name, g->text, &parsed) != DB_OK) {
            db_clear_error(s->db);
            return 0;
        }
        e = parsed;
    }
    if (!generated) {
        col = (const db_column_t *)ds_vec_at(&s->table->columns, column);
        return col->type == DB_TEXT;
    }
    while (e && (e->op == OP_SETWEIGHT || e->op == OP_STRIP)) e = e->left;
    return e && (e->op == OP_TO_TSVECTOR || e->op == OP_TSVECTOR_IN);
}

/* A WHERE's text searches on an expression that an index of tsvectors
 * keeps read the index's hidden column instead, which holds the
 * expression's value: a row's check then parses its stored tsvector
 * rather than splitting its document again. So do JSONB operators on an
 * expression an index keeps as JSONB (CQL's indexes of elements): the
 * stored document, not one made again. Through AND, OR and NOT. */
static size_t stored_vectors(db_stmt_t *s, db_expr_t *expr, const hidden_key_t *keys, size_t key_count,
                             size_t depth)
{
    db_expr_t *v;
    const db_column_t *col;
    size_t i;
    if (!expr || depth > 64) return 0;
    if (expr->op == OP_AND || expr->op == OP_OR)
        return stored_vectors(s, expr->left, keys, key_count, depth + 1) +
               stored_vectors(s, expr->right, keys, key_count, depth + 1);
    if (expr->op == OP_NOT) return stored_vectors(s, expr->left, keys, key_count, depth + 1);
    if ((expr->op != OP_TS_MATCH && !jsonb_operator(expr->op)) || !expr->left || expr->left->op == OP_COLUMN)
        return 0;
    for (i = 0; i < key_count; i++) {
        if (keys[i].column >= s->left_width || !same_tree(s, expr->left, keys[i].expr, 0)) continue;
        col = (const db_column_t *)ds_vec_at(&s->table->columns, keys[i].column);
        if (expr->op == OP_TS_MATCH ? !tsvector_column(s, keys[i].column, keys[i].expr) : col->type != DB_JSONB)
            continue;
        v = expr->left;
        v->op = OP_COLUMN;
        v->left = v->right = NULL;
        memset(&v->value, 0, sizeof(v->value));
        v->value.type = col->type;
        v->name = v->qualifier = NULL;
        v->index = keys[i].column;
        v->collation = col->collation;
        v->labels = NULL;
        v->base = v->period_part = 0;
        return 1;
    }
    return 0;
}

/* Two expressions as parsed, before binding: the same operators and
 * literals over the same column names. */
static int same_parsed(const db_expr_t *a, const db_expr_t *b, size_t depth)
{
    const db_expr_t *x, *y;
    if (!a || !b) return a == b;
    if (depth > 64 || a->op != b->op) return 0;
    if (a->op == OP_COLUMN) return a->name && b->name && !strcmp(a->name, b->name);
    if (a->op == OP_LITERAL) {
        if (a->value.type != b->value.type) return 0;
        if (db_is_string(a->value.type))
            return a->value.u.basic.text.size == b->value.u.basic.text.size &&
                   !memcmp(a->value.u.basic.text.data, b->value.u.basic.text.data, a->value.u.basic.text.size);
        return a->value.type == DB_NULL || !db_compare_values(&a->value, &b->value);
    }
    if (a->op == OP_SUBQUERY || a->op == OP_CALL || a->index != b->index) return 0;
    for (x = a->left, y = b->left; x || y; x = x->next, y = y->next)
        if (!x || !y || !same_parsed(x, y, depth + 1)) return 0;
    return same_parsed(a->right, b->right, depth + 1);
}

/* TS_RANK_BM25 calls whose document is an indexed tsvector column, or the
 * expression an index of tsvectors keeps: bound to that index, whose
 * statistics they read (fts.c). Before the expressions are bound. */
static void bind_bm25(db_stmt_t *s, db_expr_t *e, const hidden_key_t *keys, size_t key_count, size_t depth)
{
    db_expr_t *arg;
    size_t i;
    if (!e || depth > 64) return;
    if (e->op == OP_TS_RANK_BM25 && e->left && !e->value.u.basic.integer) {
        for (i = 0; i < ds_vec_size(&s->table->indexes); i++) {
            const db_index_t *ix;
            const db_expr_t *key;
            const db_column_t *col;
            ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
            if (!ix->count || ix->columns[0] >= s->left_width) continue;
            key = column_key(keys, key_count, ix->columns[0]);
            if (!tsvector_column(s, ix->columns[0], key)) continue;
            col = (const db_column_t *)ds_vec_at(&s->table->columns, ix->columns[0]);
            if (key ? !same_parsed(e->left, key, 0) :
                e->left->op != OP_COLUMN || !e->left->name || strcmp(e->left->name, col->name))
                continue;
            e->value.u.basic.integer = (long)i + 1;
            break;
        }
    }
    if (e->op == OP_WINDOW && e->value.u.window_def) {
        /* An OVER clause's keys: ranking by BM25 orders a window. */
        const db_window_key_t *w;
        for (w = e->value.u.window_def->partition; w; w = w->next) bind_bm25(s, w->expr, keys, key_count, depth + 1);
        for (w = e->value.u.window_def->order; w; w = w->next) bind_bm25(s, w->expr, keys, key_count, depth + 1);
    }
    for (arg = e->left; arg; arg = arg->next) bind_bm25(s, arg, keys, key_count, depth + 1);
    bind_bm25(s, e->right, keys, key_count, depth + 1);
}

static int reads_text_search(const db_expr_t *expr, size_t depth)
{
    if (!expr || depth > 64) return 0;
    if (expr->op == OP_AND || expr->op == OP_OR)
        return reads_text_search(expr->left, depth + 1) || reads_text_search(expr->right, depth + 1);
    if (expr->op == OP_NOT) return reads_text_search(expr->left, depth + 1);
    return expr->op == OP_TS_MATCH || (jsonb_operator(expr->op) && expr->left && expr->left->op != OP_COLUMN);
}

/* Whether an index keeps an ordered view (order none, or USING hash
 * without one, does not): ranges, IN lists, LIKE prefixes, ORDER BY and
 * MIN/MAX read it. */
static int ordered_index(const db_index_t *ix)
{
    return DB_MAP_KIND(ix->options.order) != DB_ORDER_NONE;
}

/* The indexes a range or an order reads: the table's own, then the
 * companions its composite keys have (index.c). */
static size_t readable_count(const db_table_t *t)
{
    size_t i, n;
    n = ds_vec_size((ds_vec_t *)&t->indexes);
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++)
        if ((*(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i))->companion) n++;
    return n;
}

static db_index_t *readable_at(const db_table_t *t, size_t i)
{
    db_unique_t *u;
    size_t k;
    if (i < ds_vec_size((ds_vec_t *)&t->indexes)) return *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
    i -= ds_vec_size((ds_vec_t *)&t->indexes);
    for (k = 0; k < ds_vec_size((ds_vec_t *)&t->uniques); k++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, k);
        if (u->companion && !i--) return u->companion;
    }
    return NULL;
}

/* Rows a key's companion is made for, and the memory it may take per row
 * (chains now, an ordered view when a range or an order wants it). */
#define COMPANION_ROWS 32
#define COMPANION_ROW_BYTES 160

/* A statement wants the rows of a prefix of a composite key led by
 * column, of a resident table that no ordered index is led by: the key's
 * companion, made now, when the table has the rows to be worth it and the
 * memory to spare. 1 when one was made. */
static int make_companion(db_stmt_t *s, db_table_t *t, size_t column)
{
    db_unique_t *u;
    size_t i, rows;
    if (!t || t->disk || t->info || t->view_text) return 0;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes); i++) {
        const db_index_t *ix;
        ix = *(const db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (ix->count && ix->columns[0] == column && ordered_index(ix)) return 0;
    }
    rows = ds_vec_size((ds_vec_t *)&t->rows) - t->holes;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->count < 2 || u->overlaps || u->columns[0] != column) continue;
        if (u->companion) return 0;
        if (rows < COMPANION_ROWS || rows > db_memory_room(s->db) / 2 / COMPANION_ROW_BYTES) return 0;
        if (db_unique_companion(s->db, t, u) != DB_OK) {
            db_clear_error(s->db);
            return 0;
        }
        return 1;
    }
    return 0;
}

/* LIKE reads a string's prefix as bytes: a plain varying string column. */
static int like_column(const db_stmt_t *s, size_t column)
{
    const db_column_t *col;
    col = (const db_column_t *)ds_vec_at((ds_vec_t *)&s->table->columns, column);
    return col->type == DB_TEXT && !col->fixed_char && view_column(s, column);
}

/* ---- bitmap OR ---------------------------------------------------------
 * WHERE (or one of its conjuncts) is a disjunction whose every term an
 * index answers: column = value, column IN (values), a range on the
 * column (<, <=, >, >=, BETWEEN). At run time each term's rows come from
 * its index (the INTEGER primary key's keymap or key order, a one-column
 * UNIQUE map, an index's chains or ordered view), their union in a
 * roaring bitmap from DSA; the rows are read in slot order and the WHERE
 * is checked again. Without it such a WHERE scans every row. */
#define BITMAP_TERMS 64

/* An index on column alone, whose chains find its values (single), or
 * one led by column whose ordered view reads a range of them. */
static db_index_t *leading_index(const db_table_t *t, size_t column, int single)
{
    size_t i;
    db_index_t *ix;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
        if (ix->count && ix->columns[0] == column && (single ? ix->count == 1 : ordered_index(ix))) return ix;
    }
    return NULL;
}

static db_unique_t *single_unique(const db_table_t *t, size_t column)
{
    size_t i;
    db_unique_t *u;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        if (u->count == 1 && u->columns[0] == column && !u->overlaps && !u->collated && !u->deferrable) return u;
    }
    return NULL;
}

/* A term over a column of the first FROM item; 0 when no index answers it. */
static int bitmap_term(db_stmt_t *s, db_expr_t *e, db_bitmap_term_t *term)
{
    db_expr_t *col, *value, *arg;
    const db_table_t *t;
    size_t n;
    db_op_t op;
    t = s->table;
    memset(term, 0, sizeof(*term));
    op = e->op;
    if (op == OP_EQ || op == OP_LT || op == OP_LE || op == OP_GT || op == OP_GE) {
        col = e->left;
        value = e->right;
        if (col && value && col->op != OP_COLUMN && value->op == OP_COLUMN) {
            col = e->right;
            value = e->left;
            op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
        }
        if (!col || !value || col->op != OP_COLUMN || col->index >= s->left_width || !is_bound_value(value))
            return 0;
        term->column = col->index;
        if (op == OP_EQ) {
            term->keys = (db_expr_t **)db_arena_alloc(s, sizeof(db_expr_t *));
            if (!term->keys) return -1;
            term->keys[0] = value;
            term->key_count = 1;
        } else {
            term->range = 1;
            if (op == OP_GT || op == OP_GE) {
                term->low = value;
                term->low_open = op == OP_GT;
            } else {
                term->high = value;
                term->high_open = op == OP_LT;
            }
        }
    } else if (op == OP_BETWEEN) {
        col = e->left;
        if (!col || col->op != OP_COLUMN || col->index >= s->left_width || !col->next || !col->next->next ||
            !is_bound_value(col->next) || !is_bound_value(col->next->next))
            return 0;
        term->column = col->index;
        term->range = 1;
        term->low = col->next;
        term->high = col->next->next;
    } else if (op == OP_IN) {
        col = e->left;
        if (!col || col->op != OP_COLUMN || col->index >= s->left_width || !col->next) return 0;
        for (n = 0, arg = col->next; arg; arg = arg->next, n++)
            if (!is_bound_value(arg)) return 0;
        term->column = col->index;
        term->keys = (db_expr_t **)db_arena_alloc(s, n * sizeof(db_expr_t *));
        if (!term->keys) return -1;
        for (arg = col->next; arg; arg = arg->next) term->keys[term->key_count++] = arg;
    } else return 0;
    if (t->primary == term->column) term->primary = 1;
    else if (!term->range && (term->unique = single_unique(t, term->column)) != NULL) {}
    else if (!term->range && (term->index = leading_index(t, term->column, 1)) != NULL) {}
    else if ((term->index = leading_index(t, term->column, 0)) != NULL) {
        if (!term->range) {
            /* Equality on an index's first column of several: a closed
             * range of each key on its ordered view. */
            if (term->key_count != 1) return 0;
            term->range = 1;
            term->low = term->high = term->keys[0];
            term->keys = NULL;
            term->key_count = 0;
        }
    } else return 0;
    return 1;
}

static int bitmap_terms(db_stmt_t *s, db_expr_t *e, db_bitmap_term_t *terms, size_t *n, int depth)
{
    int rc;
    if (depth > 32) return 0;
    if (e->op == OP_OR) {
        rc = bitmap_terms(s, e->left, terms, n, depth + 1);
        return rc <= 0 ? rc : bitmap_terms(s, e->right, terms, n, depth + 1);
    }
    if (*n == BITMAP_TERMS) return 0;
    rc = bitmap_term(s, e, &terms[*n]);
    if (rc > 0) (*n)++;
    return rc;
}

static db_status_t plan_bitmap(db_stmt_t *s, db_expr_t *e)
{
    db_bitmap_term_t terms[BITMAP_TERMS];
    size_t n;
    int rc;
    if (!e || s->bitmap_count) return DB_OK;
    if (e->op == OP_AND) {
        db_status_t status;
        status = plan_bitmap(s, e->left);
        return status == DB_OK ? plan_bitmap(s, e->right) : status;
    }
    if (e->op != OP_OR) return DB_OK;
    n = 0;
    rc = bitmap_terms(s, e, terms, &n, 0);
    if (rc < 0) return db_alloc_error(s->db);
    if (!rc || n < 2) return DB_OK;
    s->bitmap_terms = (db_bitmap_term_t *)db_arena_alloc(s, n * sizeof(db_bitmap_term_t));
    if (!s->bitmap_terms) return db_alloc_error(s->db);
    memcpy(s->bitmap_terms, terms, n * sizeof(db_bitmap_term_t));
    s->bitmap_count = n;
    return DB_OK;
}

/* A narrower candidate set may skip evaluating WHERE on a rejected row.
 * Admit only the simple search predicates and supplier existence test in
 * the first window path. In particular, do not move a probe ahead of a
 * sequence, user function or arbitrary scalar expression. */
static int window_search_filter(const db_expr_t *e, size_t depth)
{
    const db_expr_t *arg;
    const db_stmt_t *q;
    if (!e || depth > 64) return 0;
    switch (e->op) {
    case OP_LITERAL: case OP_PARAM: case OP_COLUMN: case OP_OUTER:
        return 1;
    case OP_AND: case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
    case OP_IS_NULL: case OP_IS_NOT_NULL: case OP_BETWEEN:
    case OP_TS_MATCH: case OP_TO_TSVECTOR: case OP_TO_TSQUERY: case OP_PLAINTO_TSQUERY:
    case OP_ST_INTERSECTS: case OP_ST_WITHIN: case OP_ST_CONTAINS: case OP_ST_COVERS:
    case OP_ST_COVEREDBY: case OP_ST_GEOMFROMTEXT: case OP_ST_MAKEENVELOPE:
    case OP_ST_POINT: case OP_ST_SETSRID: case OP_ST_POINTFROMTEXT:
    case OP_ST_DWITHIN: case OP_ST_DISTANCE: case OP_ST_EQUALS: case OP_ST_TOUCHES:
    case OP_MBR_INTERSECTS: case OP_MBR_CONTAINS: case OP_MBR_WITHIN: case OP_MBR_EQUALS:
        break;
    case OP_SUBQUERY:
        if (e->value.u.query->kind != SOURCE_EXISTS) return 0;
        q = e->value.u.query->query;
        if (q->grouped || q->windowed || q->compound || ds_vec_size(&q->joins) ||
            !window_search_filter(q->where, depth + 1)) return 0;
        break;
    default:
        return 0;
    }
    for (arg = e->left; arg; arg = arg->next)
        if (!window_search_filter(arg, depth + 1)) return 0;
    return !e->right || window_search_filter(e->right, depth + 1);
}

static int hybrid_rank(db_window_fn_t fn)
{
    return fn == WIN_ROW_NUMBER || fn == WIN_RANK || fn == WIN_DENSE_RANK ||
           fn == WIN_NTILE || fn == WIN_CUME_DIST || fn == WIN_PERCENT_RANK;
}

static int rank_operand(db_stmt_t *s, const db_expr_t *rank)
{
    if (rank && rank->op == OP_OUTPUT) {
        if (rank->index >= ds_vec_size(&s->projections)) return 0;
        rank = ((db_projection_t *)ds_vec_at(&s->projections, rank->index))->expr;
    }
    return rank && rank->op == OP_WINDOW && rank->window_slot && hybrid_rank(rank->value.u.window->fn);
}

static int rank_bound(const db_expr_t *e)
{
    return e && (e->op == OP_PARAM || (e->op == OP_LITERAL && db_is_numeric(e->value.type)));
}

/* Even a lower and upper rank together are output filters. They cannot
 * truncate a probe or change which rows contribute to a frame. */
static int rank_cutoff(db_stmt_t *s, const db_expr_t *e, size_t depth)
{
    const db_expr_t *arg;
    if (!e || depth > 64) return 0;
    if (e->op == OP_AND)
        return rank_cutoff(s, e->left, depth + 1) && rank_cutoff(s, e->right, depth + 1);
    if (e->op == OP_BETWEEN) {
        arg = e->left;
        return rank_operand(s, arg) && rank_bound(arg->next) && rank_bound(arg->next->next);
    }
    if (e->op != OP_LE && e->op != OP_LT && e->op != OP_EQ && e->op != OP_GE && e->op != OP_GT) return 0;
    return (rank_operand(s, e->left) && rank_bound(e->right)) ||
           (rank_operand(s, e->right) && rank_bound(e->left));
}

static int window_constant(const db_program_t *p)
{
    db_op_t op;
    if (!p || DB_VSIZE(&p->code) != 1) return 0;
    op = ((const db_instruction_t *)DB_VDATA(&p->code))->op;
    return op == OP_LITERAL || op == OP_PARAM;
}

static int window_column(const db_program_t *p)
{
    return DB_VSIZE(&p->code) == 1 && ((const db_instruction_t *)DB_VDATA(&p->code))->op == OP_COLUMN;
}

/* Shared input slots can serve several calls. Accept a simple vector
 * distance only as an ordering key, never as a partition or measure. */
static int window_distance(db_stmt_t *s, const db_window_input_t *input)
{
    const db_instruction_t *code;
    const db_window_sort_t *sort;
    size_t i, j;
    int ordered;
    if (!db_leaf_distance(input->program)) return 0;
    code = (const db_instruction_t *)DB_VDATA(&input->program->code);
    if ((code[0].op == OP_COLUMN) == (code[1].op == OP_COLUMN)) return 0;
    ordered = 0;
    for (i = 0; i < ds_vec_size(&s->window_sorts); ++i) {
        sort = *(db_window_sort_t **)ds_vec_at(&s->window_sorts, i);
        for (j = 0; j < sort->keys; ++j) {
            if (sort->slots[j] != input->slot) continue;
            if (j < sort->partitions) return 0;
            ordered = 1;
        }
    }
    return ordered;
}

/* source_next rechecks WHERE before db_window_add. db_window_finish
 * computes all partitions before QUALIFY, final ordering and pagination. */
static int hybrid_input(db_stmt_t *s)
{
    const db_window_t *w;
    const db_window_sort_t *sort;
    const db_window_input_t *input;
    size_t i, j;
    if (s->grouped || ds_vec_size(&s->joins)) return 0;
    if (!s->windowed) return 1;
    if (s->kind != ST_SELECT || s->compound || s->distinct ||
        !s->table || !ds_vec_size(&s->table->indexes) || !ds_vec_size(&s->windows) ||
        !window_search_filter(s->where, 0) || (s->qualify && !rank_cutoff(s, s->qualify, 0))) return 0;
    for (i = 0; i < ds_vec_size(&s->windows); i++) {
        w = *(db_window_t **)ds_vec_at(&s->windows, i);
        sort = w->sort == DB_NONE ? NULL : *(db_window_sort_t **)ds_vec_at(&s->window_sorts, w->sort);
        /* A partial frame needs an order. Keep arithmetic, subqueries
         * and volatile calls out of offsets, arguments and filters. */
        if ((!sort || sort->keys == sort->partitions) &&
            (w->fn != WIN_AGGREGATE || w->start != BOUND_UNBOUNDED_PRECEDING ||
             w->end != BOUND_UNBOUNDED_FOLLOWING || w->exclude != EXCLUDE_NO_OTHERS)) return 0;
        if ((w->start_offset && !window_constant(w->start_offset)) ||
            (w->end_offset && !window_constant(w->end_offset))) return 0;
        if (w->fn == WIN_AGGREGATE) {
            switch (w->aggregate) {
            case AGG_COUNT: case AGG_COUNT_IF: case AGG_SUM:
            case AGG_MIN: case AGG_MAX: case AGG_AVG:
                break;
            default:
                return 0;
            }
        } else if (!hybrid_rank(w->fn) && w->fn != WIN_LAG && w->fn != WIN_LEAD &&
                   w->fn != WIN_FIRST_VALUE && w->fn != WIN_LAST_VALUE && w->fn != WIN_NTH_VALUE) return 0;
        if (w->filter && !window_column(w->filter)) return 0;
        for (j = 0; j < w->arg_count; j++) {
            if (j || w->fn == WIN_NTILE) {
                if (!window_constant(w->args[j])) return 0;
            } else if (!window_column(w->args[j])) return 0;
        }
    }
    for (i = 0; i < ds_vec_size(&s->window_inputs); i++) {
        input = (const db_window_input_t *)ds_vec_at(&s->window_inputs, i);
        if (!window_column(input->program) && !window_constant(input->program) &&
            !window_distance(s, input)) return 0;
    }
    return 1;
}

/* An arm of a derived query that can read only the rows whose column
 * `column` holds a pushed value: a scan of one resident table, no
 * grouping, ordering limit, sampling, point read or order from an index,
 * whose output column is the table's column as stored, under its key or
 * an ordered index. Its own index or key range stays for values that
 * hold many rows (db.c). */
static int pushdown_arm(const db_stmt_t *a, size_t column, size_t *out)
{
    const db_projection_t *proj;
    db_index_t *ix;
    size_t c, i;
    if (a->kind != ST_SELECT || !a->table || a->left_derived || a->table->disk || a->info || a->compound ||
        ds_vec_size(&a->joins) || a->grouped || a->windowed || a->distinct || a->limit != DB_NONE ||
        a->offset || a->limit_parameter || a->offset_parameter || a->percent || a->series || a->values_query ||
        a->point_columns || a->uses_sample || a->sample_filter || a->lookup || a->lookup_row_id ||
        a->probe_list || a->probe_query || a->order_index || a->spatial_index || a->auto_value ||
        a->left_programs || a->recursive_refs || column >= ds_vec_size(&a->projections)) return 0;
    proj = (const db_projection_t *)ds_vec_at((ds_vec_t *)&a->projections, column);
    if (!proj->expr || proj->expr->op != OP_COLUMN || proj->window) return 0;
    c = proj->expr->index;
    if (c >= a->left_width || !view_column(a, c)) return 0;
    *out = c;
    if (a->table->primary == c) return 1;
    for (i = 0; i < ds_vec_size(&a->table->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at((ds_vec_t *)&a->table->indexes, i);
        if (ix->count && ix->columns[0] == c && ordered_index(ix)) return 1;
    }
    return 0;
}

/* The arms of a derived query that a pushed value reaches: the query, or
 * the inputs of its UNION ALL that can take it. 0 for another set
 * operation or a limit over the union. */
static int pushdown_arms(db_stmt_t *q, db_set_t *set, size_t column, db_pushdown_t *pd, size_t room)
{
    if (!set) {
        if (q->compound)
            return q->limit == DB_NONE && !q->offset && !q->limit_parameter && !q->offset_parameter &&
                   !q->percent && pushdown_arms(q, q->compound, column, pd, room);
        /* An arm that cannot take the values reads all its rows. */
        pd->leaves++;
        if (pd->arm_count < room && pushdown_arm(q, column, &pd->columns[pd->arm_count]))
            pd->arms[pd->arm_count++] = q;
        return 1;
    }
    if (set->op == SET_INPUT) return pushdown_arms(set->input, NULL, column, pd, room);
    if (set->op != SET_UNION || !set->all || set->left_map || set->right_map) return 0;
    return pushdown_arms(q, set->left, column, pd, room) && pushdown_arms(q, set->right, column, pd, room);
}

/* The first top-level conjunct col = value or col IN (values), values
 * fixed for one execution, on a column in [lo, hi) (on `want` alone
 * unless it is DB_NONE). */
static db_expr_t *pushdown_conjunct(db_expr_t *expr, size_t lo, size_t hi, size_t want, size_t *column)
{
    db_expr_t *found, *arg, *col, *value;
    if (!expr) return NULL;
    if (expr->op == OP_AND) {
        found = pushdown_conjunct(expr->left, lo, hi, want, column);
        return found ? found : pushdown_conjunct(expr->right, lo, hi, want, column);
    }
    if (expr->op == OP_EQ && expr->left && expr->right) {
        col = expr->left->op == OP_COLUMN ? expr->left : expr->right;
        value = col == expr->left ? expr->right : expr->left;
        if (col->op != OP_COLUMN || col->index < lo || col->index >= hi || (want != DB_NONE && col->index != want) ||
            !is_bound_value(value)) return NULL;
        *column = col->index;
        return expr;
    }
    if (expr->op == OP_IN && expr->left && expr->left->op == OP_COLUMN && expr->left->index >= lo &&
        expr->left->index < hi && (want == DB_NONE || expr->left->index == want) && expr->left->next) {
        for (arg = expr->left->next; arg; arg = arg->next) if (!is_bound_value(arg)) return NULL;
        *column = expr->left->index;
        return expr;
    }
    return NULL;
}

/* A column of the joined row: its type, or DB_NULL when unknown. */
static int pushdown_type(db_stmt_t *s, size_t column)
{
    db_join_t *join;
    size_t i;
    if (column < s->left_width)
        return column < ds_vec_size(&s->table->columns) ?
               ((db_column_t *)ds_vec_at(&s->table->columns, column))->type : DB_NULL;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (column >= join->start && column < join->start + join->width && join->table &&
            column - join->start < ds_vec_size(&join->table->columns))
            return ((db_column_t *)ds_vec_at(&join->table->columns, column - join->start))->type;
    }
    return DB_NULL;
}

/* Conjuncts true in every row the statement keeps: WHERE's, every inner
 * join's ON, and the derived table's own ON when it joins as the inner
 * or optional side (rows it drops there never join). */
static size_t pushdown_sources(db_stmt_t *s, const db_join_t *own, db_expr_t **out)
{
    db_join_t *join;
    size_t i, n;
    n = 0;
    if (s->where) out[n++] = s->where;
    for (i = 0; i < ds_vec_size(&s->joins) && n < 32; i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (!join->on) continue;
        if (join->kind == JOIN_INNER || join->kind == JOIN_CROSS ||
            (join == own && (join->kind == JOIN_LEFT || join->kind == JOIN_SEMI)))
            out[n++] = join->on;
    }
    return n;
}

/* An equality a = b of two columns, a in [lo, hi) and b outside it, among
 * the top-level conjuncts of expr; the next after *seen. */
static db_expr_t *pushdown_link(db_expr_t *expr, size_t lo, size_t hi, size_t *inside, size_t *outside)
{
    db_expr_t *found;
    size_t a, b;
    if (!expr) return NULL;
    if (expr->op == OP_AND) {
        found = pushdown_link(expr->left, lo, hi, inside, outside);
        return found ? found : pushdown_link(expr->right, lo, hi, inside, outside);
    }
    if (expr->op != OP_EQ || !expr->left || !expr->right || expr->left->op != OP_COLUMN ||
        expr->right->op != OP_COLUMN) return NULL;
    a = expr->left->index;
    b = expr->right->index;
    if (b >= lo && b < hi) { size_t t; t = a; a = b; b = t; }
    if (a < lo || a >= hi || (b >= lo && b < hi)) return NULL;
    *inside = a;
    *outside = b;
    return expr;
}

#define PUSHDOWN_ARMS 64

/* Bounds fixed for one execution on a column of the derived table in
 * [lo, hi): its arms read the rows between them from the key or an
 * ordered index (db.c's pushed_access), the WHERE still deciding. */
static db_status_t plan_pushdown_range(db_stmt_t *s, db_derived_t *d, size_t lo, size_t hi)
{
    db_pushdown_t *pd;
    db_expr_t *lower, *upper;
    int lower_open, upper_open;
    size_t column;
    if (!s->where) return DB_OK;
    pd = NULL;
    for (column = lo; column < hi; column++) {
        lower = upper = NULL;
        lower_open = upper_open = 0;
        column_bounds(s, s->where, column, NULL, &lower, &lower_open, &upper, &upper_open);
        if (lower && !is_bound_value(lower)) lower = NULL;
        if (upper && !is_bound_value(upper)) upper = NULL;
        if (!lower && !upper) continue;
        if (!pd) {
            pd = (db_pushdown_t *)db_arena_alloc(s, sizeof(*pd));
            if (!pd) return db_alloc_error(s->db);
            pd->arms = (db_stmt_t **)db_arena_alloc(s, PUSHDOWN_ARMS * sizeof(*pd->arms));
            pd->columns = (size_t *)db_arena_alloc(s, PUSHDOWN_ARMS * sizeof(*pd->columns));
            pd->values = (db_expr_t **)db_arena_alloc(s, 2 * sizeof(*pd->values));
            pd->bound = (db_value_t *)db_arena_alloc(s, 2 * sizeof(*pd->bound));
            if (!pd->arms || !pd->columns || !pd->values || !pd->bound) return db_alloc_error(s->db);
        }
        {
            db_stmt_t **arms;
            size_t *columns;
            db_expr_t **values;
            db_value_t *bound;
            arms = pd->arms;
            columns = pd->columns;
            values = pd->values;
            bound = pd->bound;
            memset(pd, 0, sizeof(*pd));
            pd->arms = arms;
            pd->columns = columns;
            pd->values = values;
            pd->bound = bound;
        }
        pd->derived = d;
        if (!pushdown_arms(d->query, NULL, column - lo, pd, PUSHDOWN_ARMS) || !pd->arm_count) continue;
        pd->range = (lower ? DB_PUSHED_LOWER : 0) | (upper ? DB_PUSHED_UPPER : 0) |
                    (lower && lower_open ? DB_PUSHED_LOWER_OPEN : 0) | (upper && upper_open ? DB_PUSHED_UPPER_OPEN : 0);
        pd->count = 2;
        pd->values[0] = lower;
        pd->values[1] = upper;
        pd->next = s->pushdown;
        s->pushdown = pd;
        return DB_OK;
    }
    return DB_OK;
}

/* The values fixed for one column of the derived table in [lo, hi): a
 * conjunct on it, or one on a column an equality joins it to. */
static db_status_t plan_pushdown_one(db_stmt_t *s, db_derived_t *d, const db_join_t *own, size_t lo, size_t hi)
{
    db_pushdown_t *pd;
    db_expr_t *sources[33], *conjunct, *arg;
    size_t n, i, j, column, inside, outside;
    int type;
    if (!d || !d->query || d->recursive || d->match || d->file || d->call) return DB_OK;
    n = pushdown_sources(s, own, sources);
    conjunct = NULL;
    column = inside = DB_NONE;
    for (i = 0; !conjunct && i < n; i++) conjunct = pushdown_conjunct(sources[i], lo, hi, DB_NONE, &column);
    /* Through an equality with a column of another input: same type, not
     * text (a collation could equate other strings). */
    for (i = 0; !conjunct && i < n; i++) {
        if (!pushdown_link(sources[i], lo, hi, &inside, &outside)) continue;
        type = pushdown_type(s, inside);
        if (type == DB_NULL || type == DB_TEXT || type != pushdown_type(s, outside)) continue;
        for (j = 0; !conjunct && j < n; j++) conjunct = pushdown_conjunct(sources[j], outside, outside + 1, outside, &column);
        if (conjunct) column = inside;
    }
    if (!conjunct) return d->reach ? DB_OK : plan_pushdown_range(s, d, lo, hi);
    /* MATCH ANY's native search: its query gives the starts, so only the
     * start column (the first) narrows it. */
    if (d->reach && column != lo) return DB_OK;
    pd = (db_pushdown_t *)db_arena_alloc(s, sizeof(*pd));
    if (!pd) return db_alloc_error(s->db);
    memset(pd, 0, sizeof(*pd));
    pd->derived = d;
    pd->arms = (db_stmt_t **)db_arena_alloc(s, PUSHDOWN_ARMS * sizeof(*pd->arms));
    pd->columns = (size_t *)db_arena_alloc(s, PUSHDOWN_ARMS * sizeof(*pd->columns));
    if (!pd->arms || !pd->columns) return db_alloc_error(s->db);
    if (!pushdown_arms(d->query, NULL, column - lo, pd, PUSHDOWN_ARMS) || !pd->arm_count) return DB_OK;
    if (conjunct->op == OP_EQ) pd->count = 1;
    else for (arg = conjunct->left->next; arg; arg = arg->next) pd->count++;
    pd->values = (db_expr_t **)db_arena_alloc(s, pd->count * sizeof(*pd->values));
    pd->bound = (db_value_t *)db_arena_alloc(s, pd->count * sizeof(*pd->bound));
    if (!pd->values || !pd->bound) return db_alloc_error(s->db);
    if (conjunct->op == OP_EQ) pd->values[0] = conjunct->left->op == OP_COLUMN ? conjunct->right : conjunct->left;
    else for (arg = conjunct->left->next, i = 0; arg; arg = arg->next) pd->values[i++] = arg;
    pd->next = s->pushdown;
    s->pushdown = pd;
    return DB_OK;
}

/* A joined derived table tied by an equality to a column of an earlier
 * input: the arms that can be read by that column's values, should the
 * rows before it be few when the statement runs. */
static db_status_t plan_keyed(db_stmt_t *s, db_join_t *join)
{
    db_pushdown_t *pd;
    db_expr_t *sources[33];
    size_t n, i, lo, hi, inside, outside;
    int type;
    lo = join->start;
    hi = join->start + join->width;
    n = pushdown_sources(s, join, sources);
    for (i = 0; i < n; i++) {
        if (!pushdown_link(sources[i], lo, hi, &inside, &outside) || outside >= lo) continue;
        if (join->derived->reach && inside != lo) continue;
        /* Values of a fixed width, kept from one row to the next. */
        type = pushdown_type(s, inside);
        if ((type != DB_INTEGER && type != DB_BIGINT && type != DB_DATE && type != DB_TIMESTAMP &&
             type != DB_TIME && type != DB_BOOLEAN) || type != pushdown_type(s, outside)) continue;
        pd = (db_pushdown_t *)db_arena_alloc(s, sizeof(*pd));
        if (!pd) return db_alloc_error(s->db);
        memset(pd, 0, sizeof(*pd));
        pd->derived = join->derived;
        pd->arms = (db_stmt_t **)db_arena_alloc(s, PUSHDOWN_ARMS * sizeof(*pd->arms));
        pd->columns = (size_t *)db_arena_alloc(s, PUSHDOWN_ARMS * sizeof(*pd->columns));
        pd->bound = (db_value_t *)db_arena_alloc(s, sizeof(*pd->bound));
        if (!pd->arms || !pd->columns || !pd->bound) return db_alloc_error(s->db);
        if (!pushdown_arms(join->derived->query, NULL, inside - lo, pd, PUSHDOWN_ARMS) || !pd->arm_count) continue;
        pd->count = 1;
        join->keyed = pd;
        join->keyed_column = outside;
        return DB_OK;
    }
    return DB_OK;
}

static db_status_t plan_pushdown(db_stmt_t *s)
{
    db_join_t *join;
    db_status_t status;
    size_t i;
    if (s->kind != ST_SELECT || s->left_programs) return DB_OK;
    if (s->left_derived) {
        status = plan_pushdown_one(s, s->left_derived, NULL, 0, s->left_width);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        db_pushdown_t *before;
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (!join->derived || join->lateral_refs || join->kind == JOIN_ANTI) continue;
        before = s->pushdown;
        status = plan_pushdown_one(s, join->derived, join, join->start, join->start + join->width);
        if (status != DB_OK) return status;
        if (s->pushdown == before && (join->kind == JOIN_INNER || join->kind == JOIN_CROSS ||
                                      join->kind == JOIN_LEFT)) {
            status = plan_keyed(s, join);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}

/* The period conjunct on columns (start, end): CONTAINS a point or a
 * period, EQUALS or OVERLAPS a period of literals or parameters, as the
 * closed range its matches must meet. */
static int period_conjunct(db_expr_t *expr, size_t start, size_t end, db_expr_t **low, db_expr_t **high)
{
    db_expr_t *a, *b, *c, *d;
    int flags, relation;
    if (!expr) return 0;
    if (expr->op == OP_AND)
        return period_conjunct(expr->left, start, end, low, high) ||
               period_conjunct(expr->right, start, end, low, high);
    if (expr->op != OP_PERIOD_PREDICATE) return 0;
    flags = (int)expr->value.u.basic.integer;
    relation = flags & PERIOD_RELATION;
    a = expr->left;
    b = a ? a->next : NULL;
    c = b ? b->next : NULL;
    d = c ? c->next : NULL;
    if (!c || (flags & PERIOD_LEFT_VALUE)) {
        /* PERIOD (x, y) OVERLAPS the table's period. */
        if (relation != PERIOD_OVERLAPS || !d || !(flags & PERIOD_LEFT_VALUE) || c->op != OP_COLUMN ||
            d->op != OP_COLUMN || c->index != start || d->index != end || !is_bound_value(a) ||
            !is_bound_value(b)) return 0;
        *low = a;
        *high = b;
        return 1;
    }
    if (a->op != OP_COLUMN || b->op != OP_COLUMN || a->index != start || b->index != end) return 0;
    if (!d) {
        if (relation != PERIOD_CONTAINS || !is_bound_value(c)) return 0;
        *low = *high = c;
        return 1;
    }
    if (!is_bound_value(c) || !is_bound_value(d)) return 0;
    if (relation == PERIOD_CONTAINS || relation == PERIOD_EQUALS) {
        *low = *high = c;
        return 1;
    }
    if (relation != PERIOD_OVERLAPS) return 0;
    *low = c;
    *high = d;
    return 1;
}

/* The statement's rare plan (db_stmt_rare_t), made at first need: NULL
 * when memory is short. */
static db_stmt_rare_t *stmt_rare(db_stmt_t *s)
{
    if (!s->rare) s->rare = (db_stmt_rare_t *)db_arena_alloc(s, sizeof(db_stmt_rare_t));
    return s->rare;
}

/* An index whose first two columns hold a period's start and end, and a
 * WHERE that bounds both: a period predicate, or start below one value
 * and end above another. Its interval tree offers the rows (db.c). */
static void plan_period(db_stmt_t *s)
{
    hidden_key_t keys[DB_MAX_COLUMNS];
    db_index_t *ix;
    db_expr_t *low, *high, *lower, *upper, *ignored;
    const db_column_t *a, *b;
    int open, ignored_open;
    size_t i, key_count;
    if (!s->where || !s->table || s->table->disk || s->info || s->series || s->left_derived || s->lookup ||
        s->lookup_row_id || s->probe_list || s->probe_query || s->key_range || s->lower_id || s->upper_id ||
        s->preserves_right || s->kind == ST_INSERT || s->index_probe || s->unique_probe || s->auto_value ||
        s->left_width > DB_MAX_COLUMNS || !ds_vec_size(&s->table->indexes)) return;
    key_count = ds_vec_size(&s->table->generated) ? hidden_keys(s, keys) : 0;
    for (i = 0; i < ds_vec_size(&s->table->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
        if (ix->count < 2 || ix->columns[0] >= s->left_width || ix->columns[1] >= s->left_width ||
            column_key(keys, key_count, ix->columns[0]) || column_key(keys, key_count, ix->columns[1])) continue;
        a = (const db_column_t *)ds_vec_at(&s->table->columns, ix->columns[0]);
        b = (const db_column_t *)ds_vec_at(&s->table->columns, ix->columns[1]);
        if (!db_period_type(a->type) || a->type != b->type) continue;
        /* An equality on the start, then bounds on the end: a range after
         * an equal prefix, which the ordered view's pairs hold just the
         * rows of (plan_prefix_range). */
        if (ordered_index(ix) && db_index_order_keys(ix) >= 2) {
            db_expr_t *start_low, *start_high;
            int start_low_open, start_high_open;
            start_low = start_high = NULL;
            start_low_open = start_high_open = 0;
            column_bounds(s, s->where, ix->columns[0], NULL, &start_low, &start_low_open, &start_high,
                          &start_high_open);
            if (start_low && start_low == start_high && is_bound_value(start_low)) continue;
        }
        low = high = NULL;
        if (!period_conjunct(s->where, ix->columns[0], ix->columns[1], &low, &high)) {
            lower = upper = ignored = NULL;
            /* start < high (or <=) and end > low (or >=). */
            column_bounds(s, s->where, ix->columns[0], NULL, &ignored, &ignored_open, &upper, &open);
            ignored = NULL;
            column_bounds(s, s->where, ix->columns[1], NULL, &lower, &open, &ignored, &ignored_open);
            if (!lower || !upper || !is_bound_value(lower) || !is_bound_value(upper)) continue;
            low = lower;
            high = upper;
        }
        if (!stmt_rare(s)) return;
        s->rare->period_index = ix;
        s->rare->period_low = low;
        s->rare->period_high = high;
        return;
    }
}

/* An IN (subquery) on the key supplies the candidate rows; with
 * hybrid_search a text search on an indexed column of the same table can
 * narrow them, as it narrows a range. The predicate stays authoritative. */
static void plan_query_text(db_stmt_t *s, int hybrid)
{
    hidden_key_t keys[DB_MAX_COLUMNS];
    db_index_t *ix;
    db_expr_t *match;
    const db_expr_t *key;
    size_t i, key_count;
    if (!hybrid || !s->probe_query || !s->where || !s->table || s->table->disk || ds_vec_size(&s->joins) ||
        s->left_width > DB_MAX_COLUMNS || s->filter_text || !reads_text_search(s->where, 0)) return;
    key_count = ds_vec_size(&s->table->generated) ? hidden_keys(s, keys) : 0;
    for (i = 0; i < ds_vec_size(&s->table->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
        if (!ix->count || ix->columns[0] >= s->left_width) continue;
        key = column_key(keys, key_count, ix->columns[0]);
        match = text_match(s, s->where, ix->columns[0], key);
        if (!match || !tsvector_column(s, ix->columns[0], key)) continue;
        s->filter_text = match;
        s->filter_text_index = ix;
        return;
    }
}

/* Equalities on an index's first columns (bound values), then a range on
 * the next one or its ORDER BY, or equalities on two columns or more: its
 * ordered view's pairs that agree on them hold the rows (EP01). More
 * equal columns win, then a range at both ends. 1 when one is planned:
 * range_index, range_lower and range_upper (of the next column), and the
 * equalities in rare. */
static size_t index_order_column(db_stmt_t *s);

/* Whether the conjuncts of expr are exactly a prefix range's equalities
 * (each in *equal's bit) and its bounds on the next column: rows the
 * pairs agree on then satisfy the WHERE (as index_terms). */
static int prefix_terms(const db_stmt_t *s, const db_expr_t *expr, const hidden_key_t *keys, size_t key_count,
                        unsigned *equal, int *lower, int *upper)
{
    const db_expr_t *col, *bound;
    const db_index_t *ix;
    size_t k, prefix;
    int reversed, less;
    if (expr->op == OP_AND)
        return prefix_terms(s, expr->left, keys, key_count, equal, lower, upper) &&
               prefix_terms(s, expr->right, keys, key_count, equal, lower, upper);
    ix = s->range_index;
    prefix = s->rare->prefix;
    col = expr->left;
    if (!col) return 0;
    if (expr->op == OP_BETWEEN) {
        if (!reads_column(s, col, ix->columns[prefix], column_key(keys, key_count, ix->columns[prefix])) ||
            !col->next || col->next != s->range_lower || col->next->next != s->range_upper) return 0;
        ++*lower;
        ++*upper;
        return 1;
    }
    if (expr->op != OP_EQ && (expr->op < OP_LT || expr->op > OP_GE)) return 0;
    reversed = range_operand(col);
    bound = reversed ? col : expr->right;
    if (reversed) col = expr->right;
    if (!col) return 0;
    if (expr->op == OP_EQ)
        for (k = 0; k < prefix; k++)
            if (bound == s->rare->equal[k] && reads_column(s, col, ix->columns[k], column_key(keys, key_count,
                                                                                               ix->columns[k]))) {
                *equal |= 1U << k;
                return 1;
            }
    if (!reads_column(s, col, ix->columns[prefix], column_key(keys, key_count, ix->columns[prefix]))) return 0;
    if (expr->op == OP_EQ) return 0;
    less = expr->op == OP_LT || expr->op == OP_LE;
    if (less != reversed) {
        if (bound != s->range_upper) return 0;
        ++*upper;
    } else {
        if (bound != s->range_lower) return 0;
        ++*lower;
    }
    return 1;
}

static int plan_prefix_range(db_stmt_t *s, const hidden_key_t *keys, size_t key_count)
{
    db_expr_t *equal[DSADB_ORDER_KEYS_MAX], *best_equal[DSADB_ORDER_KEYS_MAX], *lower, *upper;
    db_expr_t *best_lower, *best_upper;
    db_index_t *ix, *best;
    const db_expr_t *key;
    size_t i, j, k, view_keys, ordered, best_prefix;
    int lower_open, upper_open, best_lower_open, best_upper_open;
    if (s->distance_order) return 0;
    ordered = index_order_column(s);
    best = NULL;
    best_prefix = 0;
    best_lower = best_upper = NULL;
    best_lower_open = best_upper_open = 0;
    for (i = 0; i < readable_count(s->table); i++) {
        ix = readable_at(s->table, i);
        if (!ix->count || !ordered_index(ix)) continue;
        view_keys = db_index_order_keys(ix);
        for (j = 0; j + 1 < view_keys; j++) {
            if (ix->columns[j] >= s->left_width || !view_column(s, ix->columns[j])) break;
            key = column_key(keys, key_count, ix->columns[j]);
            lower = upper = NULL;
            lower_open = upper_open = 0;
            column_bounds(s, s->where, ix->columns[j], key, &lower, &lower_open, &upper, &upper_open);
            if (!lower || lower != upper || !is_bound_value(lower)) break;
            equal[j] = lower;
        }
        if (!j || ix->columns[j] >= s->left_width || !view_column(s, ix->columns[j])) continue;
        key = column_key(keys, key_count, ix->columns[j]);
        lower = upper = NULL;
        lower_open = upper_open = 0;
        column_bounds(s, s->where, ix->columns[j], key, &lower, &lower_open, &upper, &upper_open);
        /* One equality alone is the first column's point: the range below. */
        if (!lower && !upper && ordered != ix->columns[j] && (j < 2 || scan_cheaper(s, ix, j))) continue;
        if (best && (j < best_prefix || (j == best_prefix && (!lower || !upper || (best_lower && best_upper)))))
            continue;
        best = ix;
        best_prefix = j;
        for (k = 0; k < j; k++) best_equal[k] = equal[k];
        best_lower = lower;
        best_upper = upper;
        best_lower_open = lower_open;
        best_upper_open = upper_open;
    }
    if (!best || !stmt_rare(s)) return 0;
    s->range_index = best;
    s->rare->prefix = best_prefix;
    for (k = 0; k < best_prefix; k++) s->rare->equal[k] = best_equal[k];
    s->range_lower = best_lower;
    s->range_upper = best_upper;
    s->range_lower_open = best_lower_open;
    s->range_upper_open = best_upper_open;
    /* The WHERE is the equalities and the bounds alone: the window's rows
     * pass it (when its values are of their columns' types). */
    {
        unsigned equal;
        int lowers, uppers;
        equal = 0;
        lowers = uppers = 0;
        s->range_index_decides = !ds_vec_size(&s->joins) &&
                                 prefix_terms(s, s->where, keys, key_count, &equal, &lowers, &uppers) &&
                                 equal == (1U << best_prefix) - 1 && lowers <= 1 && uppers <= 1;
    }
    return 1;
}

static void plan_index_range(db_stmt_t *s, int hybrid)
{
    hidden_key_t keys[DB_MAX_COLUMNS];
    db_index_t *ix;
    db_expr_t *lower, *upper, *in, *like;
    const db_expr_t *key, *chosen;
    int lower_open, upper_open, prefixed;
    size_t i, key_count;
    if (!s->where || !s->table || s->table->disk || s->info || s->series || s->left_derived || s->lookup ||
        s->lookup_row_id || s->probe_list || s->probe_query || s->key_range || s->lower_id || s->upper_id ||
        s->preserves_right || s->kind == ST_INSERT || s->index_probe || s->unique_probe || s->auto_value ||
        s->left_width > DB_MAX_COLUMNS || (!ds_vec_size(&s->table->indexes) && !ds_vec_size(&s->table->uniques)))
        return;
    key_count = ds_vec_size(&s->table->generated) ? hidden_keys(s, keys) : 0;
    /* A composite key whose first column WHERE bounds or lists: its
     * companion, for the loops below. */
    for (i = 0; i < ds_vec_size(&s->table->uniques); i++) {
        const db_unique_t *u;
        db_expr_t *lo, *hi;
        int lo_open, hi_open;
        u = *(db_unique_t **)ds_vec_at(&s->table->uniques, i);
        if (u->companion || u->count < 2 || u->columns[0] >= s->left_width || !view_column(s, u->columns[0]))
            continue;
        key = column_key(keys, key_count, u->columns[0]);
        lo = hi = in = like = NULL;
        lo_open = hi_open = 0;
        column_bounds(s, s->where, u->columns[0], key, &lo, &lo_open, &hi, &hi_open);
        if (!lo && !hi) column_lists(s, s->where, u->columns[0], key, &in, &like);
        if (lo || hi || in || (like && like_column(s, u->columns[0]))) make_companion(s, s->table, u->columns[0]);
    }
    if (!readable_count(s->table)) return;
    chosen = NULL;
    prefixed = plan_prefix_range(s, keys, key_count);
    for (i = 0; !prefixed && i < readable_count(s->table); i++) {
        ix = readable_at(s->table, i);
        if (!ix->count || ix->columns[0] >= s->left_width || !view_column(s, ix->columns[0]) || !ordered_index(ix))
            continue;
        key = column_key(keys, key_count, ix->columns[0]);
        lower = upper = NULL;
        lower_open = upper_open = 0;
        column_bounds(s, s->where, ix->columns[0], key, &lower, &lower_open, &upper, &upper_open);
        if (!lower && !upper) continue;
        /* A point (an equality on the first column) the statistics price
         * above a scan (scan_cheaper): a scan. */
        if (lower && lower == upper && scan_cheaper(s, ix, 1)) continue;
        if (s->range_index && (!lower || !upper || (s->range_lower && s->range_upper))) continue;
        s->range_index = ix;
        s->range_lower = lower;
        s->range_upper = upper;
        s->range_lower_open = lower_open;
        s->range_upper_open = upper_open;
        chosen = key;
    }
    if (s->range_index && !prefixed) {
        int lowers, uppers;
        lowers = uppers = 0;
        s->range_index_decides = !ds_vec_size(&s->joins) && index_terms(s, s->where, chosen, &lowers, &uppers) &&
                                 lowers <= 1 && uppers <= 1;
    }
    if (s->range_index) {
        /* Only intersect conjuncts of one base relation. Both paths are
         * supersets. The ordinary predicate remains authoritative. */
        if (hybrid && !s->range_index_decides && reads_text_search(s->where, 0)) {
            for (i = 0; i < ds_vec_size(&s->table->indexes); i++) {
                db_expr_t *match;
                ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
                if (ix == s->range_index || !ix->count || ix->columns[0] >= s->left_width) continue;
                key = column_key(keys, key_count, ix->columns[0]);
                match = text_match(s, s->where, ix->columns[0], key);
                if (!match || !tsvector_column(s, ix->columns[0], key)) continue;
                s->filter_text = match;
                s->filter_text_index = ix;
                break;
            }
        }
        return;
    }
    /* Without bounds, col IN (...) or col LIKE 'prefix...' on an index's
     * first column. */
    for (i = 0; !s->range_index && i < readable_count(s->table); i++) {
        ix = readable_at(s->table, i);
        if (!ix->count || ix->columns[0] >= s->left_width || !view_column(s, ix->columns[0]) || !ordered_index(ix))
            continue;
        key = column_key(keys, key_count, ix->columns[0]);
        in = like = NULL;
        column_lists(s, s->where, ix->columns[0], key, &in, &like);
        if (!in && !(like && like_column(s, ix->columns[0]))) continue;
        s->range_index = ix;
        s->range_in = in;
        s->range_like = in ? NULL : like;
        /* The list alone is the WHERE: rows its values find pass it. */
        s->range_index_decides = in && s->where == in && !ds_vec_size(&s->joins);
    }
    /* Else a text search on an index of tsvectors: its candidates. */
    for (i = 0; !s->range_index && i < ds_vec_size(&s->table->indexes); i++) {
        db_expr_t *match;
        ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
        if (!ix->count || ix->columns[0] >= s->left_width) continue;
        key = column_key(keys, key_count, ix->columns[0]);
        match = text_match(s, s->where, ix->columns[0], key);
        if (!match || !tsvector_column(s, ix->columns[0], key)) continue;
        s->range_index = ix;
        s->range_text = match;
        /* The search alone is the WHERE: an exact query's rows pass it. */
        s->range_index_decides = s->where == match && !ds_vec_size(&s->joins);
    }
    /* Else a JSONB document's keys or contents, or an array's elements
     * (jsonb_index.c), by the same path: the candidates a text search's
     * would take. */
    for (i = 0; !s->range_index && i < ds_vec_size(&s->table->indexes); i++) {
        db_expr_t *match;
        const db_column_t *col;
        ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
        if (!ix->count || ix->columns[0] >= s->left_width) continue;
        col = (const db_column_t *)ds_vec_at(&s->table->columns, ix->columns[0]);
        if (col->type != DB_JSONB && !db_is_array(col->type)) continue;
        key = column_key(keys, key_count, ix->columns[0]);
        match = col->type == DB_JSONB ? jsonb_match(s, s->where, ix->columns[0], key) :
                array_match(s, s->where, ix->columns[0], key);
        if (!match) continue;
        s->range_index = ix;
        s->range_text = match;
        s->range_index_decides = s->where == match && !ds_vec_size(&s->joins);
    }
}

/* A positive conjunct must imply an envelope intersection. For planar
 * distance, an upper bound expands the other geometry's envelope. Never
 * use lower bounds, negation, disjunction or spherical units here. */
static db_expr_t *spatial_window(db_stmt_t *s, db_expr_t *e, size_t col, const db_expr_t *key,
                                 db_expr_t **radius)
{
    db_expr_t *a, *b, *found, *bound;
    if (e->op == OP_AND) {
        found = spatial_window(s, e->left, col, key, radius);
        return found ? found : spatial_window(s, e->right, col, key, radius);
    }
    bound = NULL;
    if ((e->op == OP_LT || e->op == OP_LE || e->op == OP_EQ) && e->left->op == OP_ST_DISTANCE) {
        bound = e->right;
        e = e->left;
    } else if ((e->op == OP_GT || e->op == OP_GE || e->op == OP_EQ) && e->right->op == OP_ST_DISTANCE) {
        bound = e->left;
        e = e->right;
    } else if (e->op != OP_ST_DWITHIN && e->op != OP_ST_WITHIN && e->op != OP_ST_INTERSECTS &&
               e->op != OP_ST_CONTAINS && e->op != OP_ST_COVERS && e->op != OP_ST_COVEREDBY &&
               e->op != OP_ST_EQUALS && e->op != OP_ST_TOUCHES && e->op != OP_MBR_INTERSECTS &&
               e->op != OP_MBR_CONTAINS && e->op != OP_MBR_WITHIN && e->op != OP_MBR_EQUALS) return NULL;
    a = e->left;
    b = a ? a->next : NULL;
    if (!b) return NULL;
    if (e->op == OP_ST_DWITHIN) {
        bound = b->next;
        if (!bound || bound->next) return NULL;
    } else if (b->next) return NULL;
    if (bound && !range_operand(bound)) return NULL;
    if (reads_column(s, a, col, key) && range_operand(b)) found = b;
    else if (reads_column(s, b, col, key) && range_operand(a)) found = a;
    else return NULL;
    *radius = bound;
    return found;
}

static db_status_t plan_spatial(db_stmt_t *s, int hybrid)
{
    hidden_key_t keys[DB_MAX_COLUMNS];
    db_index_t *ix;
    db_expr_t *window, *radius;
    db_status_t status;
    size_t i, n;
    if (s->kind != ST_SELECT || !s->where || !s->table || s->table->disk || s->info || s->series ||
        s->left_derived || s->lookup || s->lookup_row_id || s->probe_list || s->probe_query ||
        s->key_range || s->lower_id || s->upper_id || !hybrid || s->index_probe ||
        s->unique_probe || s->auto_value || s->bitmap_count ||
        s->order_index || s->key_order_plan || s->left_width > DB_MAX_COLUMNS) return DB_OK;
    for (i = 0; i < ds_vec_size(&s->table->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at(&s->table->indexes, i);
        if (ix->options.method != DB_METHOD_RTREE || ix->count != 1 || ix->columns[0] >= s->left_width) continue;
        n = ds_vec_size(&s->table->generated) ? hidden_keys(s, keys) : 0;
        radius = NULL;
        window = spatial_window(s, s->where, ix->columns[0], column_key(keys, n, ix->columns[0]), &radius);
        if (!window) continue;
        s->spatial_index = ix;
        s->spatial_window = window;
        s->spatial_radius = radius;
        if (radius && !is_bound_value(radius)) {
            status = program_new(s, radius, &s->spatial_radius_program, 0, 0);
            if (status != DB_OK) return status;
        }
        if (is_bound_value(window)) return DB_OK;
        return program_new(s, window, &s->spatial_program, 0, 0);
    }
    return DB_OK;
}

/* A correlated subquery runs again for each new outer value. Without a
 * better access path, an equality between a left-table column and an
 * outer reference reads candidates from a transient sorted index. */
static db_status_t plan_auto_index(db_stmt_t *s, db_expr_t *expr)
{
    db_expr_t *column, *outer;
    db_status_t status;
    if (!expr || !s->correlated_scope || (s->auto_value && s->auto_extra == 3) || s->lookup || s->probe_list ||
        s->probe_query || s->key_range || s->lower_id || s->upper_id || !s->table ||
        s->index_probe || s->unique_probe || (s->table->disk && (s->count_blocks || s->id_order)) ||
        s->series || s->info || s->left_derived || s->kind != ST_SELECT) return DB_OK;
    if (expr->op == OP_AND) {
        status = plan_auto_index(s, expr->left);
        return status == DB_OK ? plan_auto_index(s, expr->right) : status;
    }
    if (expr->op != OP_EQ) return DB_OK;
    column = expr->left; outer = expr->right;
    if (column->op != OP_COLUMN) { column = expr->right; outer = expr->left; }
    if (column->op != OP_COLUMN || column->index >= s->left_width ||
        !constant_tree(outer, 0) || !has_outer(outer)) return DB_OK;
    if (s->auto_value) {
        /* Another column's equality narrows the same probe. */
        size_t i;
        db_column_t *col;
        col = (db_column_t *)ds_vec_at(&s->table->columns, column->index);
        if (column->index == s->auto_column || (col->type == DB_TEXT && col->collation)) return DB_OK;
        for (i = 0; i < s->auto_extra; i++) if (s->auto_columns[i] == column->index) return DB_OK;
        s->auto_programs[s->auto_extra] = NULL;
        if (outer->op != OP_OUTER) {
            status = program_new(s, outer, &s->auto_programs[s->auto_extra], 0, 0);
            if (status != DB_OK) return status;
        }
        s->auto_columns[s->auto_extra] = column->index;
        s->auto_values[s->auto_extra++] = outer;
        return DB_OK;
    }
    /* An ordered index led by the column, or a composite key led by it,
     * whose companion the range then makes, serves it without a build. */
    if (!s->table->disk && view_column(s, column->index)) {
        size_t i;
        for (i = 0; i < readable_count(s->table); i++) {
            const db_index_t *ix;
            ix = readable_at(s->table, i);
            if (ix->count && ix->columns[0] == column->index && ordered_index(ix)) return DB_OK;
        }
        for (i = 0; i < ds_vec_size(&s->table->uniques); i++) {
            const db_unique_t *u;
            u = *(const db_unique_t **)ds_vec_at(&s->table->uniques, i);
            if (u->count >= 2 && !u->overlaps && u->columns[0] == column->index &&
                ds_vec_size(&s->table->rows) - s->table->holes >= COMPANION_ROWS)
                return DB_OK;
        }
    }
    if (outer->op != OP_OUTER) {
        status = program_new(s, outer, &s->auto_program, 0, 0);
        if (status != DB_OK) return status;
    }
    s->auto_column = column->index;
    s->auto_value = outer;
    s->auto_column_left = column == expr->left;
    return DB_OK;
}

/* Prefer an exact point or membership lookup. A short two-sided range can
 * use the same map for SELECT or staged DML, retaining any residual filter;
 * a longer or one-sided range reads the ordered key view (keyorder.c). A
 * one-sided range yields to a secondary index, so it is planned last. */
static void plan_key_range(db_stmt_t *s, int one_sided)
{
    if (!s->table || s->table->disk || s->lookup || s->probe_list || s->preserves_right ||
        s->info || s->series || s->table->primary == DB_NONE) return;
    if (one_sided ? (!s->page_key_lower && !s->page_key_upper) || s->key_range || s->probe_query ||
                    s->index_probe || s->unique_probe || s->auto_value || s->lookup_row_id ||
                    s->lower_id || s->upper_id
                  : !s->page_key_lower || !s->page_key_upper) return;
    s->key_range = 1;
}

/* ORDER BY the INTEGER primary key of one resident table: under a row
 * limit, the executor can read rows in key order from the ordered key
 * view and stop once the limit is met. */
static void plan_key_order(db_stmt_t *s)
{
    db_order_t *key;
    db_instruction_t *ins;
    if (s->kind != ST_SELECT || !s->table || s->table->primary == DB_NONE ||
        s->info || s->series || s->compound || s->values_query || s->left_derived ||
        ds_vec_size(&s->joins) || s->grouped || s->distinct || s->sorted_distinct || s->windowed ||
        s->id_order || s->lookup || s->lookup_row_id || s->probe_list || s->probe_query ||
        s->lower_id || s->upper_id || s->index_probe || s->unique_probe || s->auto_value ||
        s->preserves_right || s->with_ties || !ds_vec_size(&s->order)) return;
    key = (db_order_t *)ds_vec_at(&s->order, 0);
    ins = single_instruction(order_program(s, key));
    if (!ins || ins->op != OP_COLUMN || ins->index != s->table->primary) return;
    /* Live trees also have a predecessor directory for descending top-N. */
    if (s->table->disk && ((key->descending && !(s->db->live_index && db_disk_indexed(s->table))) ||
        (!db_disk_keys_ordered(s->table) && !db_disk_indexed(s->table)))) return;
    s->key_order_plan = key->descending ? -1 : 1;
}

/* ORDER BY a secondary index's first column under a row limit: the
 * executor can read rows in that order from the index's ordered view and
 * stop once no later row can enter the result (db.c, select.c). */
/* MIN or MAX of a column an index orders, in an aggregate over one
 * table: the view's edge can answer it (db_index_extreme). */
static void plan_index_extremes(db_stmt_t *s)
{
    hidden_key_t keys[DB_MAX_COLUMNS];
    db_aggregate_t *agg;
    db_index_t *ix;
    size_t i, j, key_count;
    if (!s->grouped || ds_vec_size(&s->groups) || !s->table || s->table->disk || s->series || s->info ||
        s->left_derived || ds_vec_size(&s->joins) || s->left_width > DB_MAX_COLUMNS ||
        !ds_vec_size(&s->table->indexes)) return;
    key_count = ds_vec_size(&s->table->generated) ? hidden_keys(s, keys) : 0;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_data(&s->aggregates) + i;
        if ((agg->kind != AGG_MIN && agg->kind != AGG_MAX) || !agg->argument || !agg->argument_tree ||
            agg->filter || agg->ordered) continue;
        for (j = 0; j < ds_vec_size(&s->table->indexes) && !agg->edge_index; j++) {
            ix = *(db_index_t **)ds_vec_at(&s->table->indexes, j);
            if (ix->count && ix->columns[0] < s->left_width && view_column(s, ix->columns[0]) && ordered_index(ix) &&
                reads_column(s, agg->argument_tree, ix->columns[0], column_key(keys, key_count, ix->columns[0])))
                agg->edge_index = ix;
        }
    }
}

/* The column ORDER BY's first key reads, when an index's order could
 * serve the statement; DB_NONE otherwise. */
static size_t index_order_column(db_stmt_t *s)
{
    db_order_t *key;
    db_instruction_t *ins;
    size_t column;
    if (s->kind != ST_SELECT || !s->table || s->table->disk || s->key_order_plan ||
        s->info || s->series || s->compound || s->values_query || s->left_derived ||
        ds_vec_size(&s->joins) || s->grouped || s->distinct || s->sorted_distinct || s->windowed ||
        s->id_order || s->lookup || s->lookup_row_id || s->probe_list || s->probe_query || s->key_range ||
        s->lower_id || s->upper_id || s->index_probe || s->unique_probe || s->auto_value ||
        s->preserves_right || s->with_ties || !ds_vec_size(&s->order) ||
        (!ds_vec_size(&s->table->indexes) && !ds_vec_size(&s->table->uniques)))
        return DB_NONE;
    key = (db_order_t *)ds_vec_at(&s->order, 0);
    ins = single_instruction(order_program(s, key));
    column = ins && ins->op == OP_COLUMN ? ins->index : DB_NONE;
    if (column == DB_NONE && ds_vec_size(&s->table->generated)) {
        /* ORDER BY the expression an expression index keeps. */
        hidden_key_t keys[DB_MAX_COLUMNS];
        const db_expr_t *e;
        size_t k, key_count;
        e = key->program ? key->expr : ((db_projection_t *)ds_vec_at(&s->projections, key->slot))->expr;
        key_count = e ? hidden_keys(s, keys) : 0;
        for (k = 0; k < key_count && column == DB_NONE; k++)
            if (same_tree(s, e, keys[k].expr, 0)) column = keys[k].column;
    }
    return column != DB_NONE && view_column(s, column) ? column : DB_NONE;
}

/* ORDER BY an index's first column, or the column after the equalities
 * of a range's prefix (the range index's): its ordered view's order. */
static void plan_index_order(db_stmt_t *s)
{
    db_order_t *key;
    db_index_t *ix;
    size_t i, column, prefix;
    column = index_order_column(s);
    if (column == DB_NONE) return;
    key = (db_order_t *)ds_vec_at(&s->order, 0);
    prefix = DB_RANGE_PREFIX(s);
    /* ORDER BY a composite key's first column: its companion. */
    if (!s->range_index) make_companion(s, s->table, column);
    for (i = 0; i < readable_count(s->table); i++) {
        ix = readable_at(s->table, i);
        if (!ix->count || !ordered_index(ix)) continue;
        if (prefix && ix == s->range_index) {
            /* The window's pairs agree on the prefix: they read in the
             * order of the column after it, or of one before it. */
            if (ix->columns[prefix] == column || ix->columns[0] == column) {
                s->order_index = ix;
                s->rare->order_next = ix->columns[prefix] == column;
                break;
            }
            continue;
        }
        if (ix->columns[0] != column) continue;
        if (!s->order_index || ix == s->range_index) s->order_index = ix;
    }
    if (!s->order_index) return;
    s->index_order_plan = key->descending ? -1 : 1;
    s->index_nulls_first = key->nulls_first;
}

/* Each conjunct must describe an interval on a stored key or row ID.
 * Then success at both ends of a block proves membership for every row. */
static int key_interval(db_table_t *table, db_expr_t *expr)
{
    db_expr_t *col, *bound;
    if (expr->op == OP_AND)
        return key_interval(table, expr->left) && key_interval(table, expr->right);
    col = expr->left;
    if (expr->op == OP_BETWEEN || expr->op == OP_BETWEEN_SYMMETRIC) {
        bound = col->next;
        if (!is_bound_value(bound) || !is_bound_value(bound->next)) return 0;
    } else {
        if (expr->op != OP_EQ && expr->op != OP_NOT_DISTINCT &&
            (expr->op < OP_LT || expr->op > OP_GE)) return 0;
        bound = expr->right;
        if (is_bound_value(col)) { bound = col; col = expr->right; }
        if (!is_bound_value(bound)) return 0;
    }
    return col->op == OP_ROW_ID || (col->op == OP_COLUMN && col->index == table->primary);
}

static int plan_block_counts(db_stmt_t *s)
{
    size_t i;
    db_aggregate_t *agg;
    db_instruction_t *ins;
    db_column_t *column;
    if (!s->table || !s->table->disk || !s->where || ds_vec_size(&s->joins) ||
        ds_vec_size(&s->groups) || !ds_vec_size(&s->aggregates) || !key_interval(s->table, s->where))
        return 0;
    for (i = 0; i < ds_vec_size(&s->aggregates); i++) {
        agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
        if (agg->kind != AGG_COUNT || agg->filter || agg->distinct) return 0;
        if (!agg->argument) continue;
        if (ds_vec_size(&agg->argument->code) != 1) return 0;
        ins = (db_instruction_t *)ds_vec_data(&agg->argument->code);
        if (ins->op == OP_ROW_ID) continue;
        if (ins->op != OP_COLUMN) return 0;
        column = (db_column_t *)ds_vec_at(&s->table->columns, ins->index);
        if (!column->not_null) return 0;
    }
    return 1;
}

/* An indexed integer column's terms in a conjunction, for its paged
 * secondary index: an equality (the bound itself), else an IN list, else
 * a range (both ends before one). Ranges and lists are a node of their
 * own (secondary_node): OP_BETWEEN with its ends in left and right (NULL:
 * open) and their exclusions in value.u.basic.integer (1 the lower, 2
 * the upper), or OP_IN with its items from left and their count in index.
 * The whole filter stays: mixed types, residual terms and executions that
 * scan instead. */
#define SECONDARY_RANGES 8
typedef struct secondary_terms {
    db_expr_t *eq, *list, *text;
    size_t eq_column, list_column, list_count, text_column;
    /* The table's expression keys: a text search names its index's. */
    const hidden_key_t *keys;
    size_t key_count;
    struct {
        size_t column;
        db_expr_t *lo, *hi;
        int lo_open, hi_open;
    } range[SECONDARY_RANGES];
    size_t ranges;
} secondary_terms_t;

/* The bound a paged secondary cursor reads: a parameter, or a literal
 * with a posting code in the column (exactly one, for an equality); NULL
 * for none. A quoted string with no type beside a number or a datetime
 * column becomes a copy of the column's type, read now, as the WHERE's
 * comparison was compiled to read it (in this plan's time zone and date
 * style), which keeps its own. */
static db_expr_t *secondary_bound(db_stmt_t *s, size_t column, db_expr_t *bound, int equal)
{
    db_expr_t *typed;
    db_column_t *c;
    long code;
    int exact, found;
    if (bound->op == OP_PARAM) return bound;
    if (bound->op != OP_LITERAL) return NULL;
    typed = bound;
    c = (db_column_t *)ds_vec_at(&s->table->columns, column);
    if (bound->untyped && bound->value.type == DB_TEXT && (db_is_numeric(c->type) || db_is_temporal(c->type))) {
        typed = (db_expr_t *)db_arena_alloc(s, sizeof(*typed));
        if (!typed) return NULL;
        *typed = *bound;
        typed->next = NULL;
        typed->untyped = 0;
        if (db_untyped_value(s->db, &bound->value, c->type, &typed->value, bound->offset) != DB_OK) {
            db_clear_error(s->db);
            return NULL;
        }
    }
    found = db_disk_secondary_code(s->table, column, &typed->value, &code, &exact);
    return (equal ? found == 1 : found != 0) ? typed : NULL;
}

static void secondary_end(secondary_terms_t *t, size_t column, db_expr_t *bound, int upper, int open)
{
    size_t k;
    for (k = 0; k < t->ranges && t->range[k].column != column; k++) continue;
    if (k == t->ranges) {
        if (k == SECONDARY_RANGES) return;
        memset(&t->range[k], 0, sizeof(t->range[k]));
        t->range[k].column = column;
        t->ranges++;
    }
    if (upper && !t->range[k].hi) {
        t->range[k].hi = bound;
        t->range[k].hi_open = open;
    } else if (!upper && !t->range[k].lo) {
        t->range[k].lo = bound;
        t->range[k].lo_open = open;
    }
}

static void secondary_term(db_stmt_t *s, db_expr_t *expr, secondary_terms_t *t)
{
    db_expr_t *column, *bound;
    int op;
    if (expr->op == OP_AND) {
        secondary_term(s, expr->left, t);
        secondary_term(s, expr->right, t);
        return;
    }
    if (expr->op == OP_TS_MATCH) {
        /* A text search on the tsvectors a text index keeps by lexeme,
         * its query fixed for one run (db_disk_seek_text). */
        size_t k;
        if (t->text || !expr->left || !expr->left->next || expr->left->next->next ||
            !range_operand(expr->left->next)) return;
        for (k = 0; k < t->key_count; k++)
            if (db_disk_secondary_lexemes(s->table, t->keys[k].column) &&
                reads_column(s, expr->left, t->keys[k].column, t->keys[k].expr)) {
                t->text = expr;
                t->text_column = t->keys[k].column;
                return;
            }
        return;
    }
    if (expr->op == OP_IN && !t->list) {
        /* col IN (bound, ...): its items follow the column. The cursor
         * reads a list of its own: typed copies, linked anew. */
        size_t count, kept;
        db_expr_t *item, *read, *copy, *head, *tail;
        column = expr->left;
        if (!column || column->op != OP_COLUMN || !db_disk_secondary(s->table, column->index)) return;
        head = tail = NULL;
        for (count = kept = 0, item = column->next; item; item = item->next, count++) {
            /* A NULL item matches no row. */
            if (item->op == OP_LITERAL && item->value.type == DB_NULL) continue;
            kept++;
            read = secondary_bound(s, column->index, item, 0);
            copy = read ? (db_expr_t *)db_arena_alloc(s, sizeof(*copy)) : NULL;
            if (!copy) return;
            *copy = *read;
            copy->next = NULL;
            if (tail) tail->next = copy;
            else head = copy;
            tail = copy;
        }
        if (!kept || count + 1 != expr->index) return;
        t->list = head;
        t->list_count = kept;
        t->list_column = column->index;
        return;
    }
    if (expr->op == OP_BETWEEN) {
        db_expr_t *low, *high;
        column = expr->left;
        if (!column || column->op != OP_COLUMN || !column->next || !column->next->next ||
            !db_disk_secondary(s->table, column->index) || !db_disk_secondary_ordered(s->table, column->index))
            return;
        low = secondary_bound(s, column->index, column->next, 0);
        high = low ? secondary_bound(s, column->index, column->next->next, 0) : NULL;
        if (!high) return;
        secondary_end(t, column->index, low, 0, 0);
        secondary_end(t, column->index, high, 1, 0);
        return;
    }
    if (expr->op != OP_EQ && (expr->op < OP_LT || expr->op > OP_GE)) return;
    op = expr->op;
    column = expr->left;
    bound = expr->right;
    if (column->op != OP_COLUMN) {
        /* bound < column is column > bound. */
        column = expr->right;
        bound = expr->left;
        op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : op == OP_GE ? OP_LE : op;
    }
    if (column->op != OP_COLUMN || !db_disk_secondary(s->table, column->index)) return;
    bound = secondary_bound(s, column->index, bound, op == OP_EQ);
    if (!bound) return;
    if (op == OP_EQ) {
        if (!t->eq) {
            t->eq = bound;
            t->eq_column = column->index;
        }
        return;
    }
    if (!db_disk_secondary_ordered(s->table, column->index)) return;
    secondary_end(t, column->index, bound, op == OP_LT || op == OP_LE, op == OP_LT || op == OP_GT);
}

static void secondary_choose(db_stmt_t *s, secondary_terms_t *t)
{
    db_expr_t *chosen;
    size_t k, best;
    if (t->eq) {
        s->page_secondary = t->eq;
        s->page_secondary_column = t->eq_column;
        return;
    }
    if (t->text) {
        s->page_secondary = t->text;
        s->page_secondary_column = t->text_column;
        return;
    }
    chosen = (db_expr_t *)db_arena_alloc(s, sizeof(*chosen));
    if (!chosen) return;
    memset(chosen, 0, sizeof(*chosen));
    if (t->list) {
        chosen->op = OP_IN;
        chosen->left = t->list;
        chosen->index = t->list_count;
        s->page_secondary = chosen;
        s->page_secondary_column = t->list_column;
        return;
    }
    best = t->ranges;
    for (k = 0; k < t->ranges; k++)
        if (best == t->ranges || (t->range[k].lo && t->range[k].hi && !(t->range[best].lo && t->range[best].hi)))
            best = k;
    if (best == t->ranges) return;
    chosen->op = OP_BETWEEN;
    chosen->left = t->range[best].lo;
    chosen->right = t->range[best].hi;
    chosen->value.u.basic.integer = (t->range[best].lo_open ? 1 : 0) | (t->range[best].hi_open ? 2 : 0);
    s->page_secondary = chosen;
    s->page_secondary_column = t->range[best].column;
}

static void plan_paged_secondary(db_stmt_t *s)
{
    if (!s->db->settings[DB_SETTING_PAGED_SECONDARY] || !db_disk_indexed(s->table) ||
        !s->where || s->kind != ST_SELECT || s->info || s->series || s->left_derived ||
        s->sample_filter || ds_vec_size(&s->joins) || s->compound || s->lock_mode ||
        s->key_order_plan || s->id_order < 0 || s->lookup || s->lower_id || s->upper_id ||
        s->probe_list || s->probe_query || s->page_key_lower || s->page_key_upper ||
        s->count_blocks || db_rls_present(s->db)) return;
    {
        secondary_terms_t terms;
        hidden_key_t keys[DB_MAX_COLUMNS];
        memset(&terms, 0, sizeof(terms));
        terms.keys = keys;
        terms.key_count = ds_vec_size(&s->table->generated) && s->left_width <= DB_MAX_COLUMNS &&
                          reads_text_search(s->where, 0) ? hidden_keys(s, keys) : 0;
        secondary_term(s, s->where, &terms);
        secondary_choose(s, &terms);
    }
}

static db_status_t plan_point_projection(db_stmt_t *s)
{
    size_t i,n;
    db_projection_t *projections;
    /* Paged SQL execution has its own cursor. Only mark an exact,
     * unfiltered integer probe eligible for the bulk API. Do not select
     * the resident single-row executor by setting point_columns. */
    if (db_disk_indexed(s->table)) {
        db_expr_t *key, *expr;
        db_column_t *column;
        if (s->kind != ST_SELECT || s->profile || s->info || s->series || s->explain_only ||
            s->grouped || s->distinct || s->lock_mode || s->windowed || s->qualify || s->compound ||
            s->with_ties || s->percent || ds_vec_size(&s->joins) || ds_vec_size(&s->order) ||
            !s->where || (s->where->op != OP_EQ && s->where->op != OP_NOT_DISTINCT) ||
            ds_vec_size(&s->projections) != 1 || db_parameter_count(s) != 1) return DB_OK;
        key = s->lookup_row_id ? s->lookup :
              (s->page_key_lower == s->page_key_upper ? s->page_key_lower : NULL);
        if (!key || key->op != OP_PARAM) return DB_OK;
        expr = ((db_projection_t *)ds_vec_at(&s->projections, 0))->expr;
        if (expr->op != OP_COLUMN || expr->index >= ds_vec_size(&s->table->columns)) return DB_OK;
        column = (db_column_t *)ds_vec_at(&s->table->columns, expr->index);
        s->integer_point_api = column->type == DB_INTEGER ? 1 : 2;
        return DB_OK;
    }
    if (s->kind != ST_SELECT || !s->lookup || s->lookup_program || s->table->disk || s->info || s->series ||
        s->explain_only || s->grouped || s->distinct || s->lock_mode || ds_vec_size(&s->joins) ||
        ds_vec_size(&s->order) || (s->where->op != OP_EQ && s->where->op != OP_NOT_DISTINCT))
        return DB_OK;
    projections=(db_projection_t *)ds_vec_data(&s->projections);
    n=ds_vec_size(&s->projections);
    for (i=0;i<n;i++)
        if (projections[i].expr->op != OP_COLUMN && projections[i].expr->op != OP_ROW_ID) return DB_OK;
    s->point_columns=(size_t *)db_arena_alloc(s,n*sizeof(size_t));
    if (!s->point_columns) return db_alloc_error(s->db);
    for (i=0;i<n;i++)
        s->point_columns[i] = projections[i].expr->op == OP_ROW_ID ? DB_NONE : projections[i].expr->index;
    if (n == 1 && s->point_columns[0] != DB_NONE && s->lookup->op == OP_PARAM && db_parameter_count(s) == 1) {
        db_column_t *col;
        col = (db_column_t *)ds_vec_at(&s->table->columns, s->point_columns[0]);
        if (!s->profile && !s->windowed && !s->qualify && !s->compound && !s->percent && !s->with_ties)
            s->integer_point_api = col->type == DB_INTEGER ? 1 : 2;
    }
    return DB_OK;
}

/* One final DISTINCT covers the entire UNION tree. Stop at operators
 * whose multiplicities depend on the input counts. */
/* QUALIFY can name a select-list output that is not also an input column.
 * Window arguments keep ordinary input scoping. */
static db_status_t qualify_aliases(db_stmt_t *s, db_expr_t *expr, size_t depth)
{
    db_expr_t *arg;
    db_projection_t *p;
    size_t i, found;
    db_status_t status;
    if (!expr || expr->op == OP_WINDOW) return DB_OK;
    if (depth >= s->db->config.max_expression_depth)
        return db_fail(s->db, DB_LIMIT, expr->offset, "expression tree depth limit exceeded");
    if (expr->op == OP_COLUMN && !expr->qualifier && expr->name) {
        status = bind_column(s, expr);
        if (status != DB_NOT_FOUND) return status;
        found = DB_NONE;
        for (i = 0; i < ds_vec_size(&s->projections); i++) {
            p = (db_projection_t *)ds_vec_at(&s->projections, i);
            if (!p->named || strcmp(p->name, expr->name)) continue;
            if (found != DB_NONE) return db_fail(s->db, DB_TYPE, expr->offset, "ambiguous QUALIFY alias");
            found = i;
        }
        if (found == DB_NONE) return status;
        db_clear_error(s->db);
        expr->op = OP_OUTPUT;
        expr->index = found;
        return DB_OK;
    }
    for (arg = expr->left; arg; arg = arg->next) {
        status = qualify_aliases(s, arg, depth + 1);
        if (status != DB_OK) return status;
    }
    return qualify_aliases(s, expr->right, depth + 1);
}

static void concatenate_unions(db_set_t *node)
{
    if (node->op != SET_UNION) return;
    node->all = 1;
    concatenate_unions(node->left);
    concatenate_unions(node->right);
}

/* CHECK accepts deterministic row expressions only: stored sources are
 * reparsed by every write and must not depend on other tables, statement
 * parameters or the clock. Qualifiers would go stale on RENAME TABLE. */
static db_status_t check_allowed(db_stmt_t *s, const db_expr_t *expr, size_t depth)
{
    const db_expr_t *arg;
    db_status_t status;
    if (!expr) return DB_OK;
    if (depth > 4096) return db_fail(s->db, DB_LIMIT, expr->offset, "expression nesting too deep");
    if (expr->op == OP_SUBQUERY && !s->check_subqueries)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot contain a subquery");
    if (expr->op == OP_CALL)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot call an SQL-invoked function");
    if (expr->op == OP_PARAM)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot contain a parameter");
    if (expr->op == OP_AGG || expr->op == OP_WINDOW)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot contain an aggregate or window function");
    if (expr->op == OP_CLOCK)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot read the clock");
    if (expr->op == OP_RANDOM || expr->op == OP_UUID ||
        (expr->op == OP_CONTRIB && db_contrib_volatile((int)expr->value.u.basic.integer)))
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot use a random value");
    if (expr->op == OP_NEXTVAL || expr->op == OP_CURRVAL || expr->op == OP_SETVAL)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot use a sequence");
    if (expr->op == OP_ROW_ID)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot read ROW_ID");
    /* A subquery's CHECK may name its own table, to reach past the
     * subquery's names (its table cannot be renamed then). */
    if (expr->op == OP_COLUMN && expr->qualifier &&
        !(s->check_subqueries && s->alias && !strcmp(expr->qualifier, s->alias)))
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK columns must be unqualified");
    if (expr->op == OP_DOMAIN)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK cannot cast to a domain");
    for (arg = expr->left; arg; arg = arg->next) {
        status = check_allowed(s, arg, depth + 1);
        if (status != DB_OK) return status;
    }
    return check_allowed(s, expr->right, depth + 1);
}

static db_status_t check_program(db_stmt_t *s, db_expr_t *expr, db_program_t **out)
{
    db_status_t status;
    status = check_allowed(s, expr, 0);
    s->check_subqueries = 0;
    if (status != DB_OK) return status;
    s->binding_row = 1;
    status = program_new(s, expr, out, 0, 0);
    s->binding_row = 0;
    if (status != DB_OK) return status;
    if ((*out)->type != DB_BOOLEAN && (*out)->type != DB_NULL)
        return db_fail(s->db, DB_TYPE, expr->offset, "CHECK requires a BOOLEAN expression");
    return DB_OK;
}

static int check_name_taken(db_stmt_t *s, const char *name, size_t count)
{
    size_t i;
    db_check_def_t *def;
    for (i = 0; i < count; i++) {
        def = (db_check_def_t *)ds_vec_at(&s->check_defs, i);
        if (def->name && !strcmp(def->name, name)) return 1;
    }
    return 0;
}

/* The one column a CHECK's program reads, which PostgreSQL's name of it
 * takes (table_column_check); NULL when it reads none or several. */
static const char *check_column(const db_program_t *program, const ds_vec_t *columns)
{
    const db_instruction_t *ins;
    size_t i, found;
    found = DB_NONE;
    for (i = 0; i < ds_vec_size((ds_vec_t *)&program->code); i++) {
        ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&program->code, i);
        if (ins->op != OP_COLUMN || ins->index >= ds_vec_size((ds_vec_t *)columns)) continue;
        if (found != DB_NONE && found != ins->index) return NULL;
        found = ins->index;
    }
    return found == DB_NONE ? NULL : ((const db_column_t *)ds_vec_at((ds_vec_t *)columns, found))->name;
}

/* PostgreSQL style: table_column_check or table_check, then a counter. */
static db_status_t name_check(db_stmt_t *s, size_t index)
{
    db_check_def_t *def;
    char base[64], name[64];
    size_t n;
    unsigned long suffix;
    def = (db_check_def_t *)ds_vec_at(&s->check_defs, index);
    if (def->name) {
        if (check_name_taken(s, def->name, index))
            return db_fail(s->db, DB_CONSTRAINT, def->offset, "duplicate constraint name");
        return DB_OK;
    }
    sprintf(base, "%.24s_", db_bare_name(s->table_name));
    if (def->column) sprintf(base + strlen(base), "%.24s_", def->column);
    strcat(base, "check");
    n = strlen(base);
    strcpy(name, base);
    for (suffix = 1; check_name_taken(s, name, ds_vec_size(&s->check_defs)); suffix++) {
        strcpy(name, base);
        sprintf(name + n, "%lu", suffix);
    }
    def->name = db_arena_copy(s, name, strlen(name));
    return def->name ? DB_OK : db_alloc_error(s->db);
}

static db_status_t generated_program(db_stmt_t *s, db_expr_t *expr, size_t column, db_program_t **out);

/* Validate at CREATE against the declared columns, then drop the
 * programs: the table owns only the source text. */
static db_status_t create_checks(db_stmt_t *s)
{
    db_table_t shape;
    db_check_def_t *def;
    db_generated_def_t *gen;
    db_generated_t marks[DB_MAX_COLUMNS];
    db_column_t *col;
    db_program_t *program;
    size_t i, mark;
    db_status_t status;
    memset(&shape, 0, sizeof(shape));
    shape.columns = s->columns;
    shape.primary = DB_NONE;
    /* The shape marks generated columns, so expressions cannot read them. */
    ds_vec_init_buffer(&shape.generated, sizeof(db_generated_t), marks, DB_MAX_COLUMNS);
    for (i = 0; i < ds_vec_size(&s->generated_defs); i++) {
        gen = (db_generated_def_t *)ds_vec_at(&s->generated_defs, i);
        col = (db_column_t *)ds_vec_at(&s->columns, gen->column);
        if (col->primary || col->has_default || (s->sequence_def && s->identity_column == gen->column))
            return db_fail(s->db, DB_CONSTRAINT, gen->offset,
                           "a generated column cannot be a key, have a DEFAULT or be an identity");
        {
            db_generated_t m;
            m.column = gen->column;
            m.text = NULL;
            ds_vec_push(&shape.generated, &m);
        }
    }
    s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 1, sizeof(db_value_t));
    if (!s->stack) return db_alloc_error(s->db);
    mark = ds_vec_size(&s->programs);
    s->table = &shape; s->alias = (char *)db_bare_name(s->table_name);
    s->left_width = ds_vec_size(&s->columns);
    status = DB_OK;
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->check_defs); i++) {
        def = (db_check_def_t *)ds_vec_at(&s->check_defs, i);
        /* A subquery is checked per statement, over the whole table (F671). */
        s->check_subqueries = def->subquery;
        if (def->subquery) s->db->has_assertions = 1;
        status = check_program(s, def->expr, &program);
        /* Named by the one column it reads, wherever it was written. */
        if (status == DB_OK) def->column = check_column(program, &s->columns);
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->generated_defs); i++) {
        gen = (db_generated_def_t *)ds_vec_at(&s->generated_defs, i);
        status = generated_program(s, gen->expr, gen->column, &program);
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&s->check_defs); i++)
        status = name_check(s, i);
    s->table = NULL; s->alias = NULL; s->left_width = 0;
    for (i = mark; i < ds_vec_size(&s->programs); i++)
        ds_vec_destroy(&(*(db_program_t **)ds_vec_at(&s->programs, i))->code);
    ds_vec_resize(&s->programs, mark, NULL);
    return status;
}

static int index_name_taken(db_stmt_t *s, const char *name);

static int constraint_name_taken(db_stmt_t *s, const char *name, size_t uniques)
{
    size_t i;
    db_unique_def_t *u;
    if (s->primary_name && !strcmp(s->primary_name, name)) return 1;
    if (check_name_taken(s, name, ds_vec_size(&s->check_defs))) return 1;
    for (i = 0; i < uniques; i++) {
        u = (db_unique_def_t *)ds_vec_at(&s->unique_defs, i);
        /* A plain index (MySQL's KEY) is not a constraint. */
        if (u->name && u->index_kind != 1 && !strcmp(u->name, name)) return 1;
    }
    return 0;
}

/* table_col1_col2_kind in at most 59 bytes, so a counter still fits in
 * an identifier. */
/* An EXCLUDE constraint's operators against its columns' types: && and
 * -|- between ranges (42883 otherwise, PostgreSQL's operator not found). */
static db_status_t exclusion_columns(db_stmt_t *s, const db_unique_def_t *u, ds_vec_t *columns)
{
    const db_column_t *c;
    size_t j;
    char message[160];
    for (j = 0; u->exclusion && j < u->count; j++) {
        if (u->exclude[j] != DB_EXCLUDE_OVERLAP && u->exclude[j] != DB_EXCLUDE_ADJACENT) continue;
        c = (const db_column_t *)ds_vec_at(columns, u->index[j]);
        if (c->type == DB_TEXT && db_pg_ranged(c->pg_type)) continue;
        sprintf(message, "operator %s does not exist for column \"%.63s\"",
                u->exclude[j] == DB_EXCLUDE_OVERLAP ? "&&" : "-|-", c->name);
        return db_fail_state(s->db, "42883", DB_TYPE, u->offset, message);
    }
    return DB_OK;
}

static void default_constraint_name(char *base, const char *table, char **columns, size_t count,
                                    const char *kind)
{
    size_t j, length, room;
    table = db_bare_name(table);
    if (!strcmp(kind, "pk")) {
        sprintf(base, "%.54s_pkey", table);
        return;
    }
    sprintf(base, "%.24s", table);
    room = 59 - 1 - strlen(kind);
    for (j = 0; j < count; j++) {
        length = strlen(columns[j]);
        if (length > 16) length = 16;
        if (strlen(base) + 1 + length > room) break;
        sprintf(base + strlen(base), "_%.16s", columns[j]);
    }
    strcat(base, "_");
    strcat(base, kind);
}

/* Whether a hidden key column's expression or condition is the text. */
static int written_as(const db_text_t *part, const char *text)
{
    return part->data && text && db_sql_same_text(part->data, part->size, text, strlen(text));
}

/* ON CONFLICT ON CONSTRAINT name: the primary key or a UNIQUE constraint. */
static db_status_t conflict_constraint(db_stmt_t *s, const char *name)
{
    db_table_t *t;
    db_unique_t *u;
    char pk[72], message[200];
    size_t i;
    t = s->table;
    if (t->primary != DB_NONE) {
        db_primary_name(t, pk);
        if (!strcmp(pk, name)) {
            s->conflict_unique = 0;
            return DB_OK;
        }
    }
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (u->index || strcmp(u->name, name)) continue;
        /* An EXCLUDE constraint is DO NOTHING's arbiter (db_unique_check). */
        if (u->exclusion && s->upsert)
            return db_fail_state(s->db, "42809", DB_CONSTRAINT, 0,
                                 "ON CONFLICT DO UPDATE not supported with exclusion constraints");
        if (u->overlaps && !u->exclusion)
            return db_fail_state(s->db, "0A000", DB_CONSTRAINT, 0,
                                 "ON CONFLICT is not supported with a WITHOUT OVERLAPS constraint");
        if (u->deferrable) return deferrable_arbiter(s);
        s->conflict_unique = i + 1;
        return DB_OK;
    }
    if (db_has_constraint(t, name))
        return db_fail_state(s->db, "42809", DB_CONSTRAINT, 0,
                             "constraint in ON CONFLICT clause has no associated index");
    sprintf(message, "constraint \"%.63s\" for table \"%.63s\" does not exist", name, db_bare_name(t->name));
    return db_fail_state(s->db, "42704", DB_NOT_FOUND, 0, message);
}

/* ON CONFLICT's target (conflict_columns, sql.c) names the INTEGER primary
 * key or a UNIQUE map whose key is exactly its columns and expressions:
 * an expression matches a key's written alike, and a UNIQUE index with a
 * WHERE condition is one only for a target with that condition. DO UPDATE
 * without a target takes the primary key. */
static db_status_t conflict_target(db_stmt_t *s)
{
    db_table_t *t;
    db_unique_t *u;
    db_column_t *column;
    db_text_t expr, condition;
    unsigned char wanted[DB_MAX_COLUMNS];
    const char *item, *where, *exprs[DB_MAX_COLUMNS];
    size_t i, j, k, m, plain, expr_count, covered;
    int matched;
    t = s->table;
    if (!s->conflict_count) {
        u = db_unique_primary(t);
        if (u && u->overlaps) u = NULL;
        for (i = 0; u && *(db_unique_t **)ds_vec_at(&t->uniques, i) != u; i++) {}
        if (t->primary == DB_NONE && !u)
            return db_fail(s->db, DB_CONSTRAINT, 0, "DO UPDATE needs a conflict target or a primary key");
        if (t->primary == DB_NONE && u->deferrable) return deferrable_arbiter(s);
        s->conflict_unique = t->primary != DB_NONE ? 0 : i + 1;
        return DB_OK;
    }
    memset(wanted, 0, sizeof(wanted));
    where = NULL;
    plain = expr_count = 0;
    for (j = 0; j < s->conflict_count; j++) {
        item = s->conflict_columns[j];
        if (item[0] == '.' && item[1] == 'c') return conflict_constraint(s, item + 2);
        if (item[0] == '.' && item[1] == 'w') { where = item + 2; continue; }
        if (item[0] == '.' && item[1] == 'e') { exprs[expr_count++] = item + 2; continue; }
        for (k = 0; k < ds_vec_size(&t->columns); k++) {
            column = (db_column_t *)ds_vec_at(&t->columns, k);
            if (!strcmp(column->name, item) && !db_hidden_column(column)) break;
        }
        if (k == ds_vec_size(&t->columns)) return db_fail(s->db, DB_NOT_FOUND, 0, "unknown conflict target column");
        if (!wanted[k]) plain++;
        wanted[k] = 1;
    }
    if (plain == 1 && !expr_count && t->primary != DB_NONE && wanted[t->primary]) {
        s->conflict_unique = 0;
        return DB_OK;
    }
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (u->overlaps) continue;
        matched = 1;
        covered = 0;
        for (j = 0; j < u->count && matched; j++) {
            column = (db_column_t *)ds_vec_at(&t->columns, u->columns[j]);
            if (!db_hidden_column(column)) {
                matched = wanted[u->columns[j]];
                covered++;
                continue;
            }
            /* An index's expression, or the TRUE of its condition. */
            if (db_index_hidden_part(t, u->columns[j], &expr, &condition)) {
                for (m = 0; m < expr_count && !written_as(&expr, exprs[m]); m++) {}
                matched = m < expr_count;
                covered++;
            }
            if (matched && condition.data && !written_as(&condition, where)) matched = 0;
            if (!expr.data && !condition.data) matched = 0;
        }
        if (matched && covered == plain + expr_count) {
            if (u->deferrable) return deferrable_arbiter(s);
            s->conflict_unique = i + 1;
            return DB_OK;
        }
    }
    return db_fail_state(s->db, "42P10", DB_CONSTRAINT, 0,
                         "there is no unique or exclusion constraint matching the ON CONFLICT specification");
}

/* A key's INCLUDE names: each a column of columns (repeated, or a key
 * column too, as PostgreSQL allows), 42703 for another (what PostgreSQL
 * says for a constraint's, or for an index's). */
static db_status_t include_columns(db_stmt_t *s, db_unique_def_t *u, const ds_vec_t *columns, int constraint)
{
    size_t i, k;
    char message[120];
    for (i = 0; i < u->include_count; i++) {
        for (k = 0; k < ds_vec_size(columns); k++)
            if (!strcmp(((const db_column_t *)ds_vec_at((ds_vec_t *)columns, k))->name, u->include[i])) break;
        if (k == ds_vec_size(columns)) {
            sprintf(message, constraint ? "column \"%.63s\" named in key does not exist" :
                    "column \"%.63s\" does not exist", u->include[i]);
            return db_fail_state(s->db, "42703", DB_NOT_FOUND, u->offset, message);
        }
        u->include_index[i] = k;
    }
    return DB_OK;
}

/* The names a key's default name joins: its columns', then its INCLUDE
 * columns', a name already there numbered (PostgreSQL's b1, b2). */
static size_t key_name_parts(db_stmt_t *s, const db_unique_def_t *u, char **parts)
{
    char numbered[80], *name;
    size_t i, j, n;
    unsigned long k;
    for (n = 0; n < u->count; n++) parts[n] = u->columns[n];
    for (i = 0; i < u->include_count && n < DB_MAX_COLUMNS; i++) {
        name = u->include[i];
        for (k = 1; name; k++) {
            for (j = 0; j < n && strcmp(parts[j], name); j++) {}
            if (j == n) break;
            sprintf(numbered, "%.63s%lu", u->include[i], k);
            name = db_arena_copy(s, numbered, strlen(numbered));
        }
        if (!name) break;
        parts[n++] = name;
    }
    return n;
}

/* Resolve UNIQUE columns and name the constraints table_col_key. */
static db_status_t create_uniques(db_stmt_t *s)
{
    db_unique_def_t *u;
    db_column_t *column;
    char base[64], name[64], *parts[DB_MAX_COLUMNS];
    size_t i, j, k, n, parts_count, primaries;
    unsigned long suffix;
    db_status_t status;
    /* One primary key, however written (LIKE ... INCLUDING INDEXES too). */
    for (k = primaries = 0; k < ds_vec_size(&s->columns); k++)
        primaries += ((db_column_t *)ds_vec_at(&s->columns, k))->primary != 0;
    for (i = 0; i < ds_vec_size(&s->unique_defs); i++)
        primaries += ((db_unique_def_t *)ds_vec_at(&s->unique_defs, i))->primary != 0;
    if (primaries > 1) {
        char message[128];
        sprintf(message, "multiple primary keys for table \"%.63s\" are not allowed", db_bare_name(s->table_name));
        return db_fail_state(s->db, "42P16", DB_CONSTRAINT, 0, message);
    }
    for (i = 0; i < ds_vec_size(&s->unique_defs); i++) {
        u = (db_unique_def_t *)ds_vec_at(&s->unique_defs, i);
        for (j = 0; j < u->count; j++) {
            for (k = 0; k < ds_vec_size(&s->columns); k++) {
                column = (db_column_t *)ds_vec_at(&s->columns, k);
                if (!strcmp(column->name, u->columns[j])) break;
            }
            if (k == ds_vec_size(&s->columns))
                return db_fail(s->db, DB_NOT_FOUND, u->offset, u->index_kind == 1 ? "unknown index column" :
                               "unknown UNIQUE column");
            for (n = 0; n < j; n++)
                if (u->index[n] == k)
                    return db_fail(s->db, DB_CONSTRAINT, u->offset, u->primary ? "duplicate PRIMARY KEY column" :
                                   u->index_kind == 1 ? "duplicate index column" : "duplicate UNIQUE column");
            u->index[j] = k;
        }
        status = include_columns(s, u, &s->columns, 1);
        if (status == DB_OK) status = exclusion_columns(s, u, &s->columns);
        if (status != DB_OK) return status;
        parts_count = key_name_parts(s, u, parts);
        if (u->index_kind) {
            /* MySQL's index names belong to their table; here indexes
             * share one name space, so a taken name gets a number. */
            if (u->name && !index_name_taken(s, u->name) && !constraint_name_taken(s, u->name, i)) continue;
            if (u->name) sprintf(base, "%.28s_%.28s", db_bare_name(s->table_name), u->name);
            else default_constraint_name(base, s->table_name, u->columns, u->count,
                                         u->index_kind == 1 || u->cloned ? "idx" : "key");
            n = strlen(base);
            strcpy(name, base);
            for (suffix = 2; index_name_taken(s, name) || constraint_name_taken(s, name, ds_vec_size(&s->unique_defs));
                 suffix++) {
                strcpy(name, base);
                sprintf(name + n, "%lu", suffix);
            }
            u->name = db_arena_copy(s, name, strlen(name));
            if (!u->name) return db_alloc_error(s->db);
            continue;
        }
        if (u->overlaps) {
            if (!s->period_name || strcmp(u->overlaps, s->period_name))
                return db_fail(s->db, DB_NOT_FOUND, u->offset, "WITHOUT OVERLAPS names the table's period");
            if (!u->count) return db_fail(s->db, DB_CONSTRAINT, u->offset, "WITHOUT OVERLAPS needs another key column");
        }
        if (u->name) {
            if (constraint_name_taken(s, u->name, i))
                return db_fail(s->db, DB_CONSTRAINT, u->offset, "duplicate constraint name");
            continue;
        }
        default_constraint_name(base, s->table_name, parts, parts_count, u->primary ? "pk" :
                                u->exclusion ? "excl" : "key");
        n = strlen(base);
        strcpy(name, base);
        for (suffix = 1; constraint_name_taken(s, name, ds_vec_size(&s->unique_defs)); suffix++) {
            strcpy(name, base);
            sprintf(name + n, "%lu", suffix);
        }
        u->name = db_arena_copy(s, name, strlen(name));
        if (!u->name) return db_alloc_error(s->db);
    }
    return DB_OK;
}

static int foreign_name_taken(db_stmt_t *s, const char *name, size_t keys)
{
    db_foreign_key_def_t *f;
    size_t i;
    if (constraint_name_taken(s, name, ds_vec_size(&s->unique_defs))) return 1;
    for (i = 0; i < keys; i++) {
        f = (db_foreign_key_def_t *)ds_vec_at(&s->foreign_key_defs, i);
        if (f->name && !strcmp(f->name, name)) return 1;
    }
    return 0;
}

/* Resolve the referencing columns and name the constraints
 * table_col_fkey. Parent tables are bound when the table is created. */
static db_status_t create_foreign_keys(db_stmt_t *s)
{
    db_foreign_key_def_t *f;
    db_column_t *column;
    db_generated_def_t *gen;
    char base[64], name[64];
    size_t i, j, k, n, g;
    unsigned long suffix;
    for (i = 0; i < ds_vec_size(&s->foreign_key_defs); i++) {
        f = (db_foreign_key_def_t *)ds_vec_at(&s->foreign_key_defs, i);
        for (j = 0; j < f->count; j++) {
            for (k = 0; k < ds_vec_size(&s->columns); k++) {
                column = (db_column_t *)ds_vec_at(&s->columns, k);
                if (!strcmp(column->name, f->columns[j])) break;
            }
            if (k == ds_vec_size(&s->columns))
                return db_fail(s->db, DB_NOT_FOUND, f->offset, "unknown FOREIGN KEY column");
            for (n = 0; n < j; n++)
                if (f->index[n] == k) return db_fail(s->db, DB_CONSTRAINT, f->offset, "duplicate FOREIGN KEY column");
            f->index[j] = k;
            for (g = 0; g < ds_vec_size(&s->generated_defs); g++) {
                gen = (db_generated_def_t *)ds_vec_at(&s->generated_defs, g);
                if (gen->column == k && ((f->on_update != REF_NO_ACTION && f->on_update != REF_RESTRICT) ||
                                         f->on_delete == REF_SET_NULL || f->on_delete == REF_SET_DEFAULT))
                    return db_fail(s->db, DB_CONSTRAINT, f->offset,
                                   "a referential action cannot change a generated column");
            }
        }
        if (f->name) {
            if (foreign_name_taken(s, f->name, i))
                return db_fail(s->db, DB_CONSTRAINT, f->offset, "duplicate constraint name");
            continue;
        }
        default_constraint_name(base, s->table_name, f->columns, f->count, "fkey");
        n = strlen(base);
        strcpy(name, base);
        for (suffix = 1; foreign_name_taken(s, name, ds_vec_size(&s->foreign_key_defs)); suffix++) {
            strcpy(name, base);
            sprintf(name + n, "%lu", suffix);
        }
        f->name = db_arena_copy(s, name, strlen(name));
        if (!f->name) return db_alloc_error(s->db);
    }
    return DB_OK;
}

/* ALTER TABLE ... ADD CONSTRAINT: a name not used by the table yet, nor
 * by an index. */
static int alter_name_taken(db_t *db, const db_table_t *t, const char *name)
{
    db_table_t *owner;
    db_unique_t *u;
    return db_has_constraint(t, name) || db_index_named(db, name, &owner, &u) || u;
}

static db_status_t alter_constraint_name(db_stmt_t *s, char **name, char **columns, size_t count,
                                         const char *kind, size_t offset)
{
    char base[64], candidate[64];
    size_t n;
    unsigned long suffix;
    if (*name) {
        /* A CHECK or FOREIGN KEY constraint makes no index: an index may
         * have its name, as MySQL's KEY fk (col) beside CONSTRAINT fk. */
        if (strcmp(kind, "key") && strcmp(kind, "pk") ? db_has_constraint(s->table, *name) :
            alter_name_taken(s->db, s->table, *name))
            return db_fail(s->db, DB_CONSTRAINT, offset, "duplicate constraint name");
        return DB_OK;
    }
    default_constraint_name(base, s->table_name, columns, count, kind);
    n = strlen(base);
    strcpy(candidate, base);
    for (suffix = 1; alter_name_taken(s->db, s->table, candidate); suffix++) {
        strcpy(candidate, base);
        sprintf(candidate + n, "%lu", suffix);
    }
    *name = db_arena_copy(s, candidate, strlen(candidate));
    return *name ? DB_OK : db_alloc_error(s->db);
}

static db_status_t alter_columns_index(db_stmt_t *s, char **names, size_t *index, size_t count,
                                       size_t offset, const char *what)
{
    db_column_t *column;
    size_t j, k, n;
    char message[64];
    for (j = 0; j < count; j++) {
        for (k = 0; k < ds_vec_size(&s->table->columns); k++) {
            column = (db_column_t *)ds_vec_at(&s->table->columns, k);
            if (!strcmp(column->name, names[j])) break;
        }
        if (k == ds_vec_size(&s->table->columns)) {
            sprintf(message, "unknown %s column", what);
            return db_fail(s->db, DB_NOT_FOUND, offset, message);
        }
        for (n = 0; n < j; n++)
            if (index[n] == k) {
                sprintf(message, "duplicate %s column", what);
                return db_fail(s->db, DB_CONSTRAINT, offset, message);
            }
        index[j] = k;
    }
    return DB_OK;
}

/* ALTER TABLE ... ADD/DROP CONSTRAINT binds its table, so a later layout
 * change asks for a new prepare. What ADD names is validated and named
 * here; existing rows are checked when it runs. */
/* An index name is new to the database: no index, table or constraint of
 * the indexed table has it. */
static int index_name_taken(db_stmt_t *s, const char *name)
{
    db_table_t *owner;
    db_unique_t *u;
    if (db_index_named(s->db, name, &owner, &u) || u) return 1;
    if (ds_rh_map_contains(&s->db->catalog, &name)) return 1;
    return s->table && db_has_constraint(s->table, name);
}

static db_status_t compile_index(db_stmt_t *s)
{
    db_table_t *t, *owner;
    db_unique_def_t *def;
    db_unique_t *u;
    char base[64], candidate[64];
    size_t n;
    unsigned long suffix;
    db_status_t status;
    if (s->kind == ST_DROP_INDEX) {
        s->plan = "DROP INDEX";
        if (!db_index_named(s->db, s->constraint_name, &owner, &u) && !u) {
            if (s->if_exists) return DB_OK;
            return db_fail(s->db, DB_NOT_FOUND, 0, "unknown index");
        }
        status = bind_table(s, owner->name, NULL, INFO_NONE, &s->table, &s->left_width);
        if (status == DB_OK) s->table_version = s->table->version;
        return status;
    }
    s->plan = "CREATE INDEX";
    status = bind_table(s, s->table_name, NULL, INFO_NONE, &s->table, &s->left_width);
    if (status != DB_OK) return status;
    t = s->table;
    s->table_version = t->version;
    def = (db_unique_def_t *)ds_vec_at(&s->unique_defs, 0);
    if (s->index_unique ? ds_vec_size(&t->uniques) == DB_MAX_UNIQUES : ds_vec_size(&t->indexes) == DB_MAX_INDEXES)
        return db_fail(s->db, DB_LIMIT, def->offset, "too many indexes on the table");
    status = alter_columns_index(s, def->columns, def->index, def->count, def->offset, "index");
    if (status == DB_OK) status = include_columns(s, def, &t->columns, 0);
    if (status != DB_OK) return status;
    if (def->name) {
        if (index_name_taken(s, def->name) && !s->if_not_exists)
            return db_fail(s->db, DB_CONSTRAINT, def->offset, "index name already exists");
        return DB_OK;
    }
    {
        char *parts[DB_MAX_COLUMNS];
        default_constraint_name(base, s->table_name, parts, key_name_parts(s, def, parts), "idx");
    }
    n = strlen(base);
    strcpy(candidate, base);
    for (suffix = 1; index_name_taken(s, candidate); suffix++) {
        strcpy(candidate, base);
        sprintf(candidate + n, "%lu", suffix);
    }
    def->name = db_arena_copy(s, candidate, strlen(candidate));
    return def->name ? DB_OK : db_alloc_error(s->db);
}

static db_status_t compile_constraint(db_stmt_t *s)
{
    db_table_t *t;
    db_check_def_t *check;
    db_unique_def_t *u;
    db_foreign_key_def_t *f;
    db_program_t *program;
    size_t mark, i, j;
    db_status_t status;
    if (s->kind == ST_CREATE_INDEX || s->kind == ST_DROP_INDEX) return compile_index(s);
    s->plan = "ALTER TABLE";
    status = bind_table(s, s->table_name, NULL, INFO_NONE, &s->table, &s->left_width);
    if (status != DB_OK) return status;
    t = s->table;
    s->table_version = t->version;
    if (s->kind == ST_DROP_CONSTRAINT) return DB_OK;
    if (s->identity_add) {
        /* ADD GENERATED ... AS IDENTITY: checked as it runs. */
        if (t->view_text || t->sequence) return db_fail(s->db, DB_TYPE, 0, "not a base table");
        return DB_OK;
    }
    if (ds_vec_size(&s->check_defs)) {
        check = (db_check_def_t *)ds_vec_at(&s->check_defs, 0);
        if (ds_vec_size(&t->checks) == DB_MAX_CHECKS)
            return db_fail(s->db, DB_LIMIT, check->offset, "too many CHECK constraints");
        s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 1, sizeof(db_value_t));
        if (!s->stack) return db_alloc_error(s->db);
        mark = ds_vec_size(&s->programs);
        s->alias = (char *)db_bare_name(s->table_name);
        s->check_subqueries = check->subquery;
        if (check->subquery) s->db->has_assertions = 1;
        status = check_program(s, check->expr, &program);
        if (status == DB_OK) check->column = check_column(program, &t->columns);
        for (i = mark; i < ds_vec_size(&s->programs); i++)
            ds_vec_destroy(&(*(db_program_t **)ds_vec_at(&s->programs, i))->code);
        ds_vec_resize(&s->programs, mark, NULL);
        if (status != DB_OK) return status;
        {
            char *only;
            only = (char *)check->column;
            return alter_constraint_name(s, &check->name, only ? &only : NULL, only ? 1 : 0, "check",
                                         check->offset);
        }
    }
    if (ds_vec_size(&s->unique_defs)) {
        u = (db_unique_def_t *)ds_vec_at(&s->unique_defs, 0);
        if (ds_vec_size(&t->uniques) == DB_MAX_UNIQUES)
            return db_fail(s->db, DB_LIMIT, u->offset, "too many UNIQUE constraints");
        if (u->overlaps && (!t->period_name || strcmp(u->overlaps, t->period_name)))
            return db_fail(s->db, DB_NOT_FOUND, u->offset, "WITHOUT OVERLAPS names the table's period");
        if (u->overlaps && !u->count)
            return db_fail(s->db, DB_CONSTRAINT, u->offset, "WITHOUT OVERLAPS needs another key column");
        status = alter_columns_index(s, u->columns, u->index, u->count, u->offset,
                                     u->primary ? "PRIMARY KEY" : u->exclusion ? "EXCLUDE" : "UNIQUE");
        if (status == DB_OK) status = include_columns(s, u, &t->columns, 1);
        if (status == DB_OK) status = exclusion_columns(s, u, &t->columns);
        if (status == DB_OK) {
            char *parts[DB_MAX_COLUMNS];
            size_t n;
            n = key_name_parts(s, u, parts);
            status = alter_constraint_name(s, &u->name, parts, n, u->primary ? "pk" : u->exclusion ? "excl" : "key",
                                           u->offset);
        }
        return status;
    }
    f = (db_foreign_key_def_t *)ds_vec_at(&s->foreign_key_defs, 0);
    if (ds_vec_size(&t->foreign_keys) == DB_MAX_FOREIGN_KEYS)
        return db_fail(s->db, DB_LIMIT, f->offset, "too many FOREIGN KEY constraints");
    status = alter_columns_index(s, f->columns, f->index, f->count, f->offset, "FOREIGN KEY");
    if (status != DB_OK) return status;
    for (j = 0; j < f->count; j++)
        if (db_is_generated(t, f->index[j]) &&
            ((f->on_update != REF_NO_ACTION && f->on_update != REF_RESTRICT) ||
             f->on_delete == REF_SET_NULL || f->on_delete == REF_SET_DEFAULT))
            return db_fail(s->db, DB_CONSTRAINT, f->offset, "a referential action cannot change a generated column");
    return alter_constraint_name(s, &f->name, f->columns, f->count, "fkey", f->offset);
}

/* Reparse the stored sources before the evaluation stack is sized: CHECK
 * expressions, then generated column expressions. */
static db_status_t parse_checks(db_stmt_t *s, db_expr_t **exprs)
{
    db_check_t *check;
    size_t i, n;
    db_status_t status;
    if (s->kind == ST_INSERT || s->kind == ST_UPDATE || s->kind == ST_MERGE) {
        status = parse_defaults(s);
        if (status != DB_OK) return status;
    }
    n = ds_vec_size(&s->table->checks);
    for (i = 0; i < n; i++) {
        check = (db_check_t *)ds_vec_at(&s->table->checks, i);
        /* A subquery's CHECK is the statement's, not each row's (F671). */
        if (db_check_subquery(check->text)) { exprs[i] = NULL; continue; }
        status = db_parse_expression(s, s->table->name, check->text, &exprs[i]);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&s->table->generated); i++) {
        const db_generated_t *g;
        g = (const db_generated_t *)ds_vec_at(&s->table->generated, i);
        if (!strcmp(g->text, "ROW START") || !strcmp(g->text, "ROW END")) {
            /* A system-versioned row's start and end are not SQL. */
            exprs[n + i] = db_row_version_node(s, g->text[4] == 'E',
                ((db_column_t *)ds_vec_at(&s->table->columns, g->column))->precision, 0);
            if (!exprs[n + i]) return db_alloc_error(s->db);
            continue;
        }
        status = db_parse_expression(s, s->table->name, g->text, &exprs[n + i]);
        if (status != DB_OK) return status;
    }
    /* The application-time period starts before it ends. */
    if (s->table->period_name) {
        const char *names[2];
        char *text, *out;
        size_t k;
        names[0] = ((db_column_t *)ds_vec_at(&s->table->columns, s->table->period_start))->name;
        names[1] = ((db_column_t *)ds_vec_at(&s->table->columns, s->table->period_end))->name;
        text = (char *)db_arena_alloc(s, 2 * (2 * 63 + 2) + 4);
        if (!text) return db_alloc_error(s->db);
        out = text;
        for (k = 0; k < 2; k++) {
            const char *c;
            if (k) { strcpy(out, " < "); out += 3; }
            *out++ = '"';
            for (c = names[k]; *c; c++) {
                if (*c == '"') *out++ = '"';
                *out++ = *c;
            }
            *out++ = '"';
        }
        *out = '\0';
        return db_parse_expression(s, NULL, text, &s->period_check);
    }
    return DB_OK;
}

/* A generation expression follows the CHECK rules, reads no generated
 * column and yields a value the column accepts. */
/* A date, time or interval: its text, zone or parts may follow the
 * session's settings, so a program of one is not taken as pure. */
static int session_typed(int type)
{
    type = db_base_type(type);
    return db_is_temporal(type) || type == DB_INTERVAL || type == DB_INTERVAL_YM || type == DB_INTERVAL_DT;
}

/* The columns a generated column's program reads, and whether they alone
 * decide its value (db_generated_program_t). */
static void generated_inputs(db_generated_program_t *g)
{
    const db_instruction_t *ins;
    size_t i;
    memset(g->inputs, 0, sizeof(g->inputs));
    g->pure = 1;
    for (i = 0; i < ds_vec_size(&g->program->code); i++) {
        ins = (const db_instruction_t *)ds_vec_at(&g->program->code, i);
        if (session_typed(ins->result_type)) g->pure = 0;
        switch (ins->op) {
        case OP_COLUMN:
            if (ins->index < DB_MAX_COLUMNS) g->inputs[ins->index / 8] |= (unsigned char)(1 << (ins->index % 8));
            else g->pure = 0;
            break;
        /* Read the clock, the session, the catalog, a sequence or the
         * row's version or place, or more than named columns. */
        case OP_PARAM: case OP_STAR: case OP_CLOCK: case OP_ROW_ID: case OP_ROW_START: case OP_SLOT:
        case OP_OUTPUT: case OP_OUTER: case OP_SUBQUERY: case OP_VARIABLE: case OP_RANDOM: case OP_UUID:
        case OP_TO_CHAR: case OP_TO_DATE: case OP_TO_TIMESTAMP: case OP_AGE: case OP_SQLITE_DATE:
        case OP_SQLITE_TIME: case OP_SQLITE_DATETIME: case OP_SQLITE_JULIANDAY: case OP_SQLITE_UNIXEPOCH:
        case OP_SQLITE_STRFTIME: case OP_MYSQL_WEEK: case OP_MYSQL_YEARWEEK: case OP_DATEPART: case OP_DATENAME:
        case OP_MYSQL_DATE_ADD: case OP_AT_ZONE: case OP_SAMPLE: case OP_CALL: case OP_ENUM: case OP_TO_TSVECTOR:
        case OP_TO_TSQUERY: case OP_PLAINTO_TSQUERY: case OP_PHRASETO_TSQUERY: case OP_WEBSEARCH_TO_TSQUERY:
        case OP_TS_HEADLINE: case OP_SET_CONFIG: case OP_CURRENT_SETTING: case OP_PG_CATALOG: case OP_ADVISORY:
        case OP_CQL: case OP_NEXTVAL: case OP_CURRVAL: case OP_SETVAL: case OP_AGG: case OP_WINDOW: case OP_GROUP:
        case OP_GROUPING: case OP_DOMAIN:
            g->pure = 0;
            break;
        case OP_CONTRIB:
            if (db_contrib_volatile((int)ins->value.u.basic.integer)) g->pure = 0;
            break;
        default: break;
        }
    }
}

static db_status_t generated_program(db_stmt_t *s, db_expr_t *expr, size_t column, db_program_t **out)
{
    db_column_t *col;
    db_instruction_t *ins;
    size_t i;
    db_status_t status;
    status = check_allowed(s, expr, 0);
    if (status != DB_OK) return status;
    s->binding_row = 1;
    status = program_new(s, expr, out, 0, 0);
    s->binding_row = 0;
    if (status != DB_OK) return status;
    for (i = 0; i < ds_vec_size(&(*out)->code); i++) {
        ins = (db_instruction_t *)ds_vec_at(&(*out)->code, i);
        if (ins->op != OP_COLUMN) continue;
        if (ins->index == column || db_is_generated(s->table, ins->index))
            return db_fail(s->db, DB_TYPE, expr->offset, "a generated column cannot read generated columns");
    }
    col = (db_column_t *)ds_vec_at(&s->table->columns, column);
    if ((*out)->type != DB_NULL && (*out)->type != DB_UNKNOWN && !db_can_store_type((*out)->type, col->type))
        return db_fail(s->db, DB_TYPE, expr->offset, "generation expression type differs from its column");
    return DB_OK;
}

/* A domain's rules: its CHECK conditions compiled over the domain's one
 * column, value, so db_domain_check can run them on any value. */
db_status_t db_domain_rules(db_t *db, db_table_t *domain, db_stmt_t **out)
{
    db_stmt_t *s;
    db_domain_def_t *def;
    db_expr_t *exprs[DB_MAX_DOMAIN_CHECKS];
    db_check_program_t entry;
    size_t i;
    db_status_t status;
    *out = NULL;
    status = db_statement_new(db, &s);
    if (status != DB_OK) return status;
    s->table = domain;
    domain->plan_refs++;
    s->left_width = 1;
    s->alias = (char *)db_bare_name(domain->name);
    s->plan = "DOMAIN";
    def = (db_domain_def_t *)db_arena_alloc(s, sizeof(*def));
    status = def ? db_domain_parse(s, domain->name, domain->view_text, def) : db_alloc_error(db);
    for (i = 0; status == DB_OK && i < def->check_count; i++)
        status = db_parse_expression(s, domain->name, def->check_texts[i], &exprs[i]);
    if (status == DB_OK) {
        s->stack = (db_value_t *)db_calloc(db, s->nodes + 1, sizeof(db_value_t));
        if (!s->stack) status = db_alloc_error(db);
    }
    memset(&entry, 0, sizeof(entry));
    for (i = 0; status == DB_OK && i < def->check_count; i++) {
        entry.name = def->check_names[i];
        status = check_program(s, exprs[i], &entry.program);
        if (status == DB_OK && ds_vec_push(&s->checks, &entry) != DS_OK) status = db_alloc_error(db);
    }
    if (status != DB_OK) { db_finalize(s); return status; }
    s->domain_name = domain->name;
    s->domain_not_null = def->not_null;
    *out = s;
    return DB_OK;
}

/* The target's domain columns: each domain's rules, and the statement
 * depends on the domain. */
static db_status_t domain_checks(db_stmt_t *s)
{
    db_domain_rules_t entry;
    db_column_t *col;
    db_table_t **found;
    const char *key;
    size_t i;
    db_status_t status;
    for (i = 0; i < ds_vec_size(&s->table->columns); i++) {
        col = (db_column_t *)ds_vec_at(&s->table->columns, i);
        if (!col->domain) continue;
        key = col->domain;
        found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
        if (!found || !db_is_domain(*found)) return db_fail(s->db, DB_CORRUPT, 0, "unknown domain of a column");
        if (ds_vec_reserve(&s->domain_checks, ds_vec_size(&s->domain_checks) + 1) != DS_OK ||
            ds_vec_reserve(&s->definitions, ds_vec_size(&s->definitions) + 1) != DS_OK) return db_alloc_error(s->db);
        entry.column = i;
        status = db_domain_rules(s->db, *found, &entry.rules);
        if (status != DB_OK) return status;
        ds_vec_push(&s->domain_checks, &entry);
        ds_vec_push(&s->definitions, found);
        (*found)->plan_refs++;
    }
    return DB_OK;
}

static db_status_t base_checks(db_stmt_t *s, db_expr_t **exprs)
{
    db_check_program_t entry;
    db_generated_program_t g;
    size_t i, n;
    db_status_t status;
    status = domain_checks(s);
    if (status != DB_OK) return status;
    memset(&entry, 0, sizeof(entry));
    n = ds_vec_size(&s->table->checks);
    for (i = 0; i < n; i++) {
        entry.name = ((db_check_t *)ds_vec_at(&s->table->checks, i))->name;
        /* NOT ENFORCED: parsed above, never checked; a subquery's: as the
         * statement ends. */
        if (!exprs[i] || !db_check_enforced(((db_check_t *)ds_vec_at(&s->table->checks, i))->text)) continue;
        status = check_program(s, exprs[i], &entry.program);
        if (status != DB_OK) return status;
        if (ds_vec_push(&s->checks, &entry) != DS_OK) return db_alloc_error(s->db);
    }
    for (i = 0; i < ds_vec_size(&s->table->generated); i++) {
        g.column = ((db_generated_t *)ds_vec_at(&s->table->generated, i))->column;
        status = generated_program(s, exprs[n + i], g.column, &g.program);
        if (status != DB_OK) return status;
        generated_inputs(&g);
        if (ds_vec_push(&s->generated, &g) != DS_OK) return db_alloc_error(s->db);
    }
    /* The expression defaults the rows it writes may take. */
    return compile_defaults(s);
}

/* The base table's rules, then WITH CHECK OPTION: each view's condition
 * must hold for the new row, innermost view first. */
static db_status_t compile_checks(db_stmt_t *s, db_expr_t **exprs)
{
    db_check_program_t entry;
    db_status_t status;
    size_t i;
    status = base_checks(s, exprs);
    memset(&entry, 0, sizeof(entry));
    if (status == DB_OK && s->period_check) {
        entry.name = s->table->period_name;
        entry.view_option = 2;
        s->binding_row = 1;
        status = program_new(s, s->period_check, &entry.program, 0, 0);
        s->binding_row = 0;
        if (status == DB_OK && ds_vec_push(&s->checks, &entry) != DS_OK) status = db_alloc_error(s->db);
    }
    for (i = 0; status == DB_OK && i < s->view_check_count; i++) {
        entry.view_option = s->view_checks[i].policy == 2 ? 4 : s->view_checks[i].policy ? 3 : 1;
        entry.name = s->view_checks[i].view;
        s->binding_row = 1;
        status = program_new(s, s->view_checks[i].cond, &entry.program, 0, 0);
        s->binding_row = 0;
        if (status == DB_OK && ds_vec_push(&s->checks, &entry) != DS_OK) status = db_alloc_error(s->db);
    }
    return status;
}

/* MERGE: bind the target, resolve each clause's columns against it, check
 * the query's types and compile the target's CHECK constraints. */
static db_status_t compile_merge(db_stmt_t *s)
{
    db_merge_clause_t *c;
    db_projection_t *p;
    db_column_t *col;
    db_expr_t *check_exprs[DB_MAX_CHECKS + DB_MAX_COLUMNS];
    unsigned char seen[DB_MAX_COLUMNS];
    size_t i, j, k, width, visible;
    int type;
    db_status_t status;
    s->plan = s->delta == DELTA_OLD ? "MERGE | OLD TABLE" : s->delta == DELTA_NEW ? "MERGE | NEW TABLE" :
              s->delta == DELTA_FINAL ? "MERGE | FINAL TABLE" : "MERGE";
    status = bind_table(s, s->table_name, NULL, INFO_NONE, &s->table, &s->left_width);
    if (status != DB_OK) return status;
    width = ds_vec_size(&s->table->columns);
    for (i = 0; i < ds_vec_size(&s->merge_clauses); i++) {
        c = (db_merge_clause_t *)ds_vec_at(&s->merge_clauses, i);
        if (c->condition != DB_NONE) {
            p = (db_projection_t *)ds_vec_at(&s->insert_source->projections, c->condition);
            type = p->program->type;
            if (type != DB_BOOLEAN && type != DB_NULL && type != DB_UNKNOWN)
                return db_fail(s->db, DB_TYPE, c->offset, "MERGE condition requires BOOLEAN");
        }
        if (c->action == MERGE_DELETE) db_require(s, s->table_name, NULL, PRIV_DELETE);
        if (c->action != MERGE_UPDATE && c->action != MERGE_INSERT) continue;
        /* Without names, the values go to the columns statements see, the
         * first of them when they are fewer (PostgreSQL's rule). */
        for (k = visible = 0; k < width; k++)
            visible += !db_hidden_column((db_column_t *)ds_vec_at(&s->table->columns, k));
        if (c->action == MERGE_INSERT && (c->named ? c->named != c->count : c->count > visible))
            return db_fail(s->db, DB_TYPE, c->offset, "VALUES width does not match target columns");
        memset(seen, 0, sizeof(seen));
        for (j = 0; j < c->count; j++) {
            if (c->named) {
                for (k = 0; k < width; k++) {
                    const db_column_t *column;
                    column = (const db_column_t *)ds_vec_at(&s->table->columns, k);
                    if ((!db_hidden_column(column) || db_system_column_name(column->name)) &&
                        !strcmp(column->name, c->names[j])) break;
                }
                if (k == width) return db_fail(s->db, DB_NOT_FOUND, c->offset, "unknown target column");
            } else {
                size_t n;
                for (k = n = 0; k < width; k++) {
                    if (db_hidden_column((db_column_t *)ds_vec_at(&s->table->columns, k))) continue;
                    if (n++ == j) break;
                }
            }
            if (seen[k]) return db_fail(s->db, DB_CONSTRAINT, c->offset, "duplicate target column");
            if (!c->defaults[j] && s->table->identity && s->table->identity_always && k == s->table->identity_column)
                return db_fail(s->db, DB_CONSTRAINT, c->offset, "a GENERATED ALWAYS identity column takes only DEFAULT");
            if (!c->defaults[j] && db_is_generated(s->table, k))
                return db_fail(s->db, DB_CONSTRAINT, c->offset, "a generated column takes only DEFAULT");
            seen[k] = 1;
            c->targets[j] = k;
            col = (db_column_t *)ds_vec_at(&s->table->columns, k);
            db_require(s, s->table_name, col->name, c->action == MERGE_INSERT ? PRIV_INSERT : PRIV_UPDATE);
            if (c->defaults[j]) {
                if (col->clock_default) s->uses_clock = 1;
                continue;
            }
            p = (db_projection_t *)ds_vec_at(&s->insert_source->projections, c->first + j);
            type = p->program->type;
            if (type != DB_NULL && type != DB_UNKNOWN && !db_can_store_type(type, col->type))
                return db_fail(s->db, DB_TYPE, c->offset, "MERGE value type differs from target column");
        }
        for (k = 0; c->action == MERGE_INSERT && k < width; k++) {
            col = (db_column_t *)ds_vec_at(&s->table->columns, k);
            if (col->clock_default) s->uses_clock = 1;
            if (!seen[k] && col->not_null && !col->has_default && !col->primary &&
                !(s->table->identity && k == s->table->identity_column) && !db_is_generated(s->table, k))
                return omitted_column(s, s->table, k);
        }
    }
    status = parse_checks(s, check_exprs);
    if (status != DB_OK) return status;
    s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 1, sizeof(db_value_t));
    if (!s->stack) return db_alloc_error(s->db);
    /* The rows of a delta table: every column of the target. */
    if (s->star) {
        status = expand_star(s);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&s->projections); i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        status = program_new(s, p->expr, &p->program, 0, 0);
        if (status != DB_OK) return status;
    }
    status = compile_checks(s, check_exprs);
    s->table_version = s->table->version;
    return status;
}
/* Whether a program reads an enclosing query's row. */
static int reads_outer(db_program_t *program)
{
    const db_instruction_t *code;
    size_t i;
    code = (const db_instruction_t *)ds_vec_data(&program->code);
    for (i = 0; i < ds_vec_size(&program->code); i++)
        if (code[i].op == OP_OUTER) return 1;
    return 0;
}

/* GENERATE_SERIES's type from its bounds': an INTEGER series, or one of
 * DATEs or TIMESTAMPs (with a time zone when either end has one). */
void db_series_settle(db_stmt_t *s)
{
    int type;
    size_t i;
    if (s->series->type == DB_UNKNOWN) s->series->type = DB_INTEGER;
    type = s->series->program[0]->type;
    for (i = 0; s->series->type == DB_INTEGER && type != DB_DATE && db_zoneless(type) != DB_TIMESTAMP && i < 3 &&
                s->series->program[i]; i++)
        if (s->series->program[i]->type == DB_DECIMAL) {
            /* A NUMERIC bound or step makes a NUMERIC series, as in
             * PostgreSQL, stepped by value as a datetime's is. */
            s->series->type = DB_DECIMAL;
            ((db_column_t *)ds_vec_at(&s->table->columns, 0))->type = DB_DECIMAL;
            s->series->temporal = 1;
            return;
        }
    if (s->series->type != DB_INTEGER || (type != DB_DATE && type != DB_TIMESTAMP && type != DB_TIMESTAMP_TZ)) {
        /* A BIGINT bound or step makes a BIGINT series, as in PostgreSQL. */
        for (i = 0; s->series->type == DB_INTEGER && i < 3 && s->series->program[i]; i++)
            if (s->series->program[i]->type == DB_BIGINT) s->series->type = DB_BIGINT;
        ((db_column_t *)ds_vec_at(&s->table->columns, 0))->type = s->series->type;
        return;
    }
    if (s->series->program[1] && db_zone_mixed(type, s->series->program[1]->type)) type = DB_TIMESTAMP_TZ;
    if (type == DB_DATE && s->series->program[2] && db_is_any_interval(s->series->program[2]->type)) {
        /* Dates by an interval: PostgreSQL's timestamptz series under
         * interval_model postgresql (prepared again when it changes). */
        s->resolves = 1;
        s->resolution_serial = s->db->resolution_serial;
        if (s->db->settings[DB_SETTING_INTERVAL_MODEL]) type = DB_TIMESTAMP_TZ;
    }
    s->series->type = (db_type_t)type;
    ((db_column_t *)ds_vec_at(&s->table->columns, 0))->type = s->series->type;
    s->series->temporal = 1;
}


/* Whether d is a view or a FROM subquery whose query reads a table, or
 * a view or FROM subquery of the same kind (merged into that query or
 * not), and nothing else: no subquery, no row security's derived table. */
static int plain_view_chain(const db_derived_t *d, size_t depth)
{
    const db_derived_t *x;
    if (depth > 32 || !(d->view_key || d->from_text) || !d->query || d->query->kind != ST_SELECT) return 0;
    for (x = d->query->sources; x; x = x->next)
        if ((!x->merged && x != d->query->left_derived) || !plain_view_chain(x, depth + 1)) return 0;
    return 1;
}

/* The base-marked columns of a merged view's condition name the FROM
 * item it merged into, so that only that item's base columns read them. */
static void qualify_base(db_expr_t *e, char *alias, size_t depth)
{
    db_expr_t *arg;
    for (; e && depth < 4096; e = e->right, depth++) {
        if (e->op == OP_COLUMN && e->base && !e->qualifier) e->qualifier = alias;
        for (arg = e->left; arg; arg = arg->next) qualify_base(arg, alias, depth + 1);
    }
}

/* The view a FROM item d reads, when the item can read its base table in
 * its place: the view, its base table's key, each view column's base
 * column, and the view's condition over the base columns, qualified by
 * alias. 1 found, 0 not, -1 an error. */
static int view_merge_shape(db_stmt_t *s, db_derived_t *d, char *alias, db_table_t **view_out, char **key,
                            size_t **map_out, db_expr_t **where)
{
    db_table_t **found, *view, *base;
    db_column_t *column, *shown;
    char *names[DB_MAX_COLUMNS];
    const char *view_key;
    size_t i, j, count, *map;
    if (s->kind != ST_SELECT || s->has_named_joins || s->compound || s->lock_mode || s->info || s->series ||
        s->db->ivm_shadows || db_rls_present(s->db) || !d || !(d->view_key || d->from_text) ||
        d->kind != SOURCE_TABLE || d->merged || d->parameters ||
        d->recursive || d->match || d->reach || d->file || d->call || d->time_arm || d->system_time || d->changes ||
        d->search || d->transparent || d->lazy || d->loop_column || d->arm_label || d->correlated || d->readers > 1 ||
        !d->table || !plain_view_chain(d, 0))
        return 0;
    view_key = d->view_key;
    if (view_key) {
        found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &view_key);
        if (!found || !(*found)->view_text) return 0;
        view = *found;
    } else view = d->table;         /* A FROM subquery: its own columns' names. */
    count = ds_vec_size(&view->columns);
    if (!count || count > DB_MAX_COLUMNS || count != ds_vec_size(&d->table->columns)) return 0;
    if (!db_view_merge(s, view_key ? view->name : NULL, view_key ? view->view_text : d->from_text, &view->columns,
                       key, names, where))
        return s->db->error.code == DB_NOMEM ? -1 : 0;
    if (db_foreign_present(s->db) && db_is_foreign_table(s->db, *key)) return 0;
    found = (db_table_t **)ds_rh_map_get(&s->db->catalog, (const char **)key);
    if (!found) return 0;
    base = *found;
    if (base->view_text || base->sequence || base->info || db_is_function(base) || db_is_trigger(base) ||
        db_is_domain(base) || db_is_assertion(base) || db_is_schema(base) || db_is_module(base) ||
        (base->temporary && s->db->defining) || db_transition_table(s->db, *key))
        return 0;
    map = (size_t *)db_arena_alloc(s, count * sizeof(*map));
    if (!map || !stmt_rare(s)) return (void)db_alloc_error(s->db), -1;
    for (i = 0; i < count; i++) {
        shown = (db_column_t *)ds_vec_at(&d->table->columns, i);
        column = NULL;
        for (j = 0; j < ds_vec_size(&base->columns); j++) {
            column = (db_column_t *)ds_vec_at(&base->columns, j);
            if (!db_hidden_column(column) && !strcmp(column->name, names[i])) break;
        }
        /* A column of the view's own type (a domain's, a cast's) is not
         * the base column's. */
        if (!column || j == ds_vec_size(&base->columns) || column->type != shown->type) return 0;
        map[i] = j;
    }
    qualify_base(*where, alias, 0);
    *view_out = view;
    *map_out = map;
    return 1;
}

/* SELECT ... FROM v, v a view of plain columns of one table (or of such
 * a view): the query reads the base table in v's place, as PostgreSQL
 * pulls a simple view up into the query that reads it, so that the base
 * table's keys and indexes serve it and no rows are made first. The
 * view's names read its columns (bind_column, whole_row, expand_star),
 * its condition joins the WHERE, and its query, never run, keeps the
 * privileges it records for the view's owner; the user's are the view's.
 * The first FROM item is read so when no RIGHT or FULL JOIN follows, whose
 * NULLs its condition would change. 1 merged, 0 not, -1 an error. */
static int merge_view(db_stmt_t *s)
{
    db_derived_t *d;
    db_table_t *view;
    db_expr_t *where;
    char *key;
    size_t i, *map;
    db_join_t *join;
    int found;
    d = s->left_derived;
    if (s->left_refs || s->left_programs) return 0;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->kind == JOIN_RIGHT || join->kind == JOIN_FULL) return 0;
    }
    found = view_merge_shape(s, d, s->alias, &view, &key, &map, &where);
    if (found <= 0) return found;
    if (bind_table(s, key, s->alias, INFO_NONE, &s->table, &s->left_width) != DB_OK) return -1;
    s->rare->merged_view = view;
    s->rare->merged_map = map;
    s->rare->merged_key = d->view_key;
    s->rare->merged_any = 1;
    d->merged = 1;
    d->ready = 1;
    s->left_derived = NULL;
    s->table_name = key;
    if (where && s->where) {
        s->where = and_node(s, where, s->where);
        if (!s->where) return (void)db_alloc_error(s->db), -1;
        s->nodes++;
    } else if (where) s->where = where;
    return 1;
}

/* A joined view read the same way: its condition joins its ON, which
 * keeps the left rows it would not have matched (LEFT, SEMI and ANTI as
 * INNER and CROSS); a view with a condition stays whole on the preserved
 * side of a RIGHT or FULL JOIN. */
static int merge_join_view(db_stmt_t *s, db_join_t *join)
{
    db_derived_t *d;
    db_table_t *view;
    db_expr_t *where;
    char *key;
    size_t *map, nodes;
    int found;
    d = join->derived;
    if (join->hidden || join->lateral_refs || join->natural || join->using_columns || join->info) return 0;
    nodes = s->nodes;
    found = view_merge_shape(s, d, join->alias, &view, &key, &map, &where);
    if (s->nodes != nodes && s->stack) {
        /* The view's nodes: room on the type stack, sized before joins bind. */
        db_free(s->db, s->stack);
        s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 2, sizeof(db_value_t));
        if (!s->stack) return (void)db_alloc_error(s->db), -1;
    }
    if (found <= 0) return found;
    if (where && join->kind != JOIN_INNER && join->kind != JOIN_CROSS && join->kind != JOIN_LEFT &&
        join->kind != JOIN_SEMI && join->kind != JOIN_ANTI)
        return 0;
    if (bind_table(s, key, join->alias, INFO_NONE, &join->table, &join->width) != DB_OK) return -1;
    join->merged_view = view;
    join->merged_map = map;
    join->merged_key = d->view_key;
    s->rare->merged_any = 1;
    d->merged = 1;
    d->ready = 1;
    join->derived = NULL;
    join->name = key;
    if (where) {
        join->on = join->on ? and_node(s, join->on, where) : where;
        if (!join->on) return (void)db_alloc_error(s->db), -1;
        s->nodes++;
        if (join->kind == JOIN_CROSS) join->kind = JOIN_INNER;
    }
    return 1;
}

db_status_t db_compile(db_stmt_t *s)
{
    db_projection_t *p;
    db_expr_t *check_exprs[DB_MAX_CHECKS + DB_MAX_COLUMNS];
    db_expr_t *expr;
    db_program_t *program;
    db_status_t status;
    size_t i;
    int hybrid;
    if (s->kind == ST_CALL) {
        s->plan = "CALL";
        return db_call_prepare(s);
    }
    if (s->kind == ST_PROPERTY_GRAPH) {
        s->plan = s->graph_definition ? "CREATE PROPERTY GRAPH" : "DROP PROPERTY GRAPH";
        return DB_OK;
    }
    if (s->kind == ST_CUBE) {
        s->plan = (s->cube_flags & 16) ? ((s->cube_flags & 1) ? "CREATE GRAPH TYPE" : "DROP GRAPH TYPE") :
                  (s->cube_flags & 1) ? "CREATE CUBE" : "DROP CUBE";
        return DB_OK;
    }
    if (s->kind == ST_MATVIEW || s->kind == ST_COMMENT || s->kind == ST_COLLATION || s->kind == ST_POLICY ||
        s->kind == ST_PARTITION || s->kind == ST_FOREIGN || s->kind == ST_DROP_LIST || s->kind == ST_OWNED ||
        s->kind == ST_EXPR_INDEX || s->kind == ST_ALTER_INDEX || s->kind == ST_TABLE_STORAGE) {
        s->plan = s->kind == ST_COMMENT ? "COMMENT" : s->kind == ST_COLLATION ? "COLLATION" :
                  s->kind == ST_POLICY ? "POLICY" : s->kind == ST_PARTITION ? "PARTITION" :
                  s->kind == ST_FOREIGN ? "FOREIGN DATA" : s->kind == ST_DROP_LIST ? "DROP" :
                  s->kind == ST_OWNED ? "ALTER SEQUENCE" : s->kind == ST_EXPR_INDEX ? "CREATE INDEX" :
                  s->kind == ST_ALTER_INDEX ? "ALTER INDEX" :
                  s->kind == ST_TABLE_STORAGE ? "ALTER TABLE" : "MATERIALIZED VIEW";
        return DB_OK;
    }
    if (s->kind >= ST_BEGIN) {
        s->plan = s->kind == ST_CHECKPOINT ? "CHECKPOINT" :
                  s->kind == ST_VACUUM ? "VACUUM" : "TRANSACTION CONTROL";
        if (s->kind == ST_SET_TRANSACTION && !s->access_mode) s->plan = "SET TRANSACTION";
        if (s->kind == ST_SET_CONSTRAINTS) s->plan = "SET CONSTRAINTS";
        if (s->kind == ST_PREPARE) s->plan = "PREPARE";
        if (s->kind == ST_DEALLOCATE) s->plan = "DEALLOCATE";
        if (s->kind == ST_DISCARD) s->plan = "DISCARD";
        if (s->kind == ST_SET_ZONE) s->plan = "SET TIME ZONE";
        if (s->kind == ST_SET_AUTHORIZATION) s->plan = "SET AUTHORIZATION";
        if (s->kind == ST_SET_SCHEMA) s->plan = "SET SCHEMA";
        if (s->kind == ST_AUTHORIZATION) s->plan = "AUTHORIZATION";
        if (s->kind == ST_LOCK) s->plan = "LOCK TABLE";
        if (s->kind == ST_MAINTENANCE) s->plan = s->cursor_flags == 1 ? "CLUSTER" : s->cursor_flags == 2 ? "OPTIMIZE" :
                                                 s->cursor_flags == 3 ? "SET" : s->cursor_flags == 4 ? "ALTER OWNER" :
                                                 "ANALYZE";
        if (s->kind >= ST_DECLARE_CURSOR && s->kind <= ST_MOVE_CURSOR) s->plan = "CURSOR";
        if (s->kind == ST_COPY_OUT) s->plan = "COPY";
        return DB_OK;
    }
    if (s->kind == ST_ADD_CONSTRAINT || s->kind == ST_DROP_CONSTRAINT || s->kind == ST_CREATE_INDEX ||
        s->kind == ST_DROP_INDEX) return compile_constraint(s);
    if (db_schema_edit(s->kind) || db_column_edit(s->kind)) {
        s->plan = s->kind == ST_DROP ? (s->drop_domain == 1 ? "DROP DOMAIN" : s->drop_domain ? "DROP TYPE" :
                                        s->drop_assertion ? "DROP ASSERTION" :
                                        s->drop_schema ? "DROP SCHEMA" :
                                        s->drop_view ? "DROP VIEW" :
                                        s->drop_sequence ? "DROP SEQUENCE" :
                                        "DROP TABLE") : "ALTER TABLE";
        return DB_OK;
    }
    if (s->kind == ST_MERGE) return compile_merge(s);
    if (s->kind == ST_ALTER_SEQUENCE) {
        s->plan = s->identity_target ? "ALTER TABLE" : "ALTER SEQUENCE";
        return DB_OK;
    }
    if (s->kind == ST_CREATE && s->sequence_def && !ds_vec_size(&s->columns)) {
        s->plan = "CREATE SEQUENCE";
        return DB_OK;
    }
    if (s->kind == ST_CREATE) {
        s->plan = s->view_text ? (s->insert_source ? "CREATE VIEW" : !strncmp(s->view_text, "SCHEMA ", 7) ?
                                  "CREATE SCHEMA" : !strncmp(s->view_text, "DOMAIN ", 7) ?
                                  (s->or_replace ? "ALTER DOMAIN" : "CREATE DOMAIN") :
                                  !strncmp(s->view_text, "ASSERTION ", 10) ? "CREATE ASSERTION" : "CREATE FUNCTION") :
                  s->insert_source ? "CREATE TABLE AS" : "CREATE TABLE";
        status = ds_vec_size(&s->check_defs) || ds_vec_size(&s->generated_defs) ? create_checks(s) : DB_OK;
        if (status == DB_OK && s->primary_name && check_name_taken(s, s->primary_name, ds_vec_size(&s->check_defs)))
            status = db_fail(s->db, DB_CONSTRAINT, 0, "duplicate constraint name");
        if (status == DB_OK) status = create_uniques(s);
        return status == DB_OK ? create_foreign_keys(s) : status;
    }
    if (s->kind == ST_SELECT && !s->compound) {
        status = factor_disjunctions(s);
        if (status != DB_OK) return status;
    }
    if (s->kind == ST_SELECT && ds_vec_size(&s->joins)) {
        status = db_reorder_joins(s);
        if (status != DB_OK) return status;
    }
    if (s->table_name) {
        if (!s->alias) s->alias = (char *)db_bare_name(s->table_name);
        if (s->series) {
            db_column_t column;
            memset(&column,0,sizeof(column));
            column.name=s->series->column;
            column.type=s->series->type;
            s->table=&s->series->schema;
            s->table->primary=DB_NONE;
            s->left_width=1;
            ds_vec_init(&s->table->columns,sizeof(column),&s->db->context);
            if (ds_vec_push(&s->table->columns,&column)!=DS_OK) return db_alloc_error(s->db);
            if (s->series->ordinal_name) {
                column.name=s->series->ordinal_name;
                column.type=DB_BIGINT;
                if (ds_vec_push(&s->table->columns,&column)!=DS_OK) return db_alloc_error(s->db);
                s->left_width=2;
            }
        } else if (s->left_derived) {
            int merged;
            merged = merge_view(s);
            if (merged < 0) return s->db->error.code;
            if (!merged) {
                s->table = s->left_derived->table;
                s->left_width = ds_vec_size(&s->table->columns);
            }
        } else if (s->instead) {
            /* INSERT through INSTEAD OF triggers builds rows of the view. */
            s->table = s->view_table;
            s->table->plan_refs++;
            s->left_width = ds_vec_size(&s->table->columns);
        } else {
            status = bind_table(s, s->table_name, s->alias, s->info, &s->table, &s->left_width);
            if (status != DB_OK) return status;
        }
    }
    if (s->kind == ST_INSERT || s->kind == ST_UPDATE) {
        status = bind_targets(s);
        if (status == DB_OK) status = check_identity_writes(s);
        if (status != DB_OK) return status;
        require_change(s, s->kind == ST_INSERT ? PRIV_INSERT : PRIV_UPDATE);
    }
    if (s->kind == ST_DELETE) require_change(s, PRIV_DELETE);
    /* Reading a FROM item needs SELECT on some column of it. */
    if (s->kind == ST_SELECT && s->table) {
        const char *key;
        key = MERGED_VIEW(s) ? s->rare->merged_key : source_key(s, s->left_derived ? NULL : s->table, s->left_derived);
        if (key && !s->info && !s->series) db_require(s, key, NULL, PRIV_SELECT);
    }
    /* FOR PORTION OF inserts what is left of the rows: DELETE checks them too. */
    if (s->kind == ST_INSERT || s->kind == ST_UPDATE || s->portion_name) {
        status = s->portion_name ? portion_period(s) : DB_OK;
        if (status == DB_OK) status = parse_checks(s, check_exprs);
        if (status != DB_OK) return status;
    }
    s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 1, sizeof(db_value_t));
    if (!s->stack) return db_alloc_error(s->db);
    if (s->series) {
        /* The bounds first: GENERATE_SERIES of DATEs or TIMESTAMPs yields
         * their type, which the joins and projections then read. */
        for (i=0;i<3 && s->series->arg[i];i++) {
            size_t j;
            db_instruction_t *code;
            status=program_new(s,s->series->arg[i],&program,0,0);
            if (status!=DB_OK) return status;
            code=(db_instruction_t *)ds_vec_data(&program->code);
            for (j=0;j<ds_vec_size(&program->code);j++)
                if (code[j].op==OP_COLUMN || code[j].op==OP_ROW_ID)
                    return db_fail(s->db,DB_TYPE,code[j].offset,"series bounds must be independent of input rows");
            s->series->program[i]=program;
        }
        for (i = 0; i < 3 && s->series->program[i]; i++)
            if (s->series->program[i]->type == DB_UNKNOWN && reads_outer(s->series->program[i])) break;
        if (s->series->type == DB_INTEGER && i < 3 && s->series->program[i]) {
            /* Bounds of the rows before it (LATERAL): typed when those
             * are, which settles the series (db_series_settle). */
            s->series->type = DB_UNKNOWN;
            ((db_column_t *)ds_vec_at(&s->table->columns, 0))->type = DB_UNKNOWN;
        } else db_series_settle(s);
    }
    status = s->left_refs ? bind_left_refs(s) : DB_OK;
    if (status == DB_OK) status = bind_joins(s);
    if (status == DB_OK && s->compound) status = bind_arm_refs(s);
    if (status != DB_OK) return status;
    if (s->star) {
        status = expand_star(s);
        if (status != DB_OK) return status;
    }
    if (s->table) {
        size_t nodes;
        nodes = s->nodes;
        for (i = 0; i < ds_vec_size(&s->projections); i++) {
            status = json_rows(s, ((db_projection_t *)ds_vec_at(&s->projections, i))->expr, 0);
            if (status != DB_OK) return status;
        }
        if (s->nodes != nodes) {
            /* The rows' objects' nodes: room on the type stack for them. */
            db_free(s->db, s->stack);
            s->stack = (db_value_t *)db_calloc(s->db, s->nodes + 1, sizeof(db_value_t));
            if (!s->stack) return db_alloc_error(s->db);
        }
    }
    if (s->view_columns) {
        status = view_statement(s);
        if (status != DB_OK) return status;
    }
    status = expand_all_keys(s);
    if (status != DB_OK) return status;
    status = compile_group_keys(s);
    if (status != DB_OK) return status;
    if (s->kind == ST_SELECT && s->table && !s->table->disk && !s->left_derived && !s->series && !s->info &&
        !ds_vec_size(&s->joins) && ds_vec_size(&s->table->indexes) && s->left_width <= DB_MAX_COLUMNS) {
        /* BM25's statistics come from the table's text index. */
        hidden_key_t keys[DB_MAX_COLUMNS];
        size_t key_count;
        key_count = ds_vec_size(&s->table->generated) ? hidden_keys(s, keys) : 0;
        for (i = 0; i < ds_vec_size(&s->projections); i++)
            bind_bm25(s, ((db_projection_t *)ds_vec_at(&s->projections, i))->expr, keys, key_count, 0);
        for (i = 0; i < ds_vec_size(&s->order); i++)
            bind_bm25(s, ((db_order_t *)ds_vec_at(&s->order, i))->expr, keys, key_count, 0);
    }
    for (i = 0; i < ds_vec_size(&s->projections); i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (s->returning) continue;  /* After the write programs, see below. */
        if (!s->values_query && db_has_window(p->expr)) {
            p->window = 1;
            status = db_window_program(s, p->expr, &p->program, 0);
        } else status = program_new(s, p->expr, &p->program, !s->values_query, 0);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&s->write_exprs); i++) {
        expr = *(db_expr_t **)ds_vec_at(&s->write_exprs, i);
        if (expr->op == OP_DEFAULT || (expr->op == OP_LITERAL && expr->untyped && s->table) ||
            (expr->op == OP_PARAM && s->table)) {
            size_t slot;
            slot = s->kind == ST_UPDATE ? i : i % s->insert_width;
            if (ds_vec_size(&s->targets))
                slot = ((db_target_t *)ds_vec_at(&s->targets, slot))->column;
            if (expr->op == OP_PARAM) parameter_assignment(s, expr, slot);
            else status = expr->op == OP_DEFAULT ? bind_default(s, expr, slot) : untyped_assignment(s, expr, slot);
            if (status != DB_OK) return status;
        }
        status = program_new(s, expr, &program, 0, 0);
        if (status != DB_OK) return status;
    }
    if (s->upsert) {
        db_upsert_set_t *assignment;
        s->binding_upsert = 1;
        for (assignment = s->upsert; assignment; assignment = assignment->next) {
            if (assignment->expr->op == OP_DEFAULT) {
                status = bind_default(s, assignment->expr, assignment->dst);
                if (status != DB_OK) return status;
            } else if (assignment->expr->op == OP_LITERAL && assignment->expr->untyped) {
                status = untyped_assignment(s, assignment->expr, assignment->dst);
                if (status != DB_OK) return status;
            } else if (assignment->expr->op == OP_PARAM) parameter_assignment(s, assignment->expr, assignment->dst);
            status = program_new(s, assignment->expr, &assignment->program, 0, 0);
            if (status != DB_OK) return status;
        }
        status = bind_predicate(s, s->upsert_where, &s->upsert_predicate, 0, 0);
        s->binding_upsert = 0;
        if (status != DB_OK) return status;
    }
    if (s->kind == ST_UPDATE || s->upsert) {
        status = db_check_assignments(s);
        if (status != DB_OK) return status;
    }
    if (s->kind == ST_INSERT || s->kind == ST_UPDATE || s->portion_name) {
        status = compile_checks(s, check_exprs);
        if (status != DB_OK) return status;
    }
    for (i = 0; s->portion_name && i < 2; i++) {
        status = portion_bound(s, i);
        if (status != DB_OK) return status;
    }
    status = system_time_bounds(s);
    if (status != DB_OK) return status;
    /* Writers index their VALUES and SET programs from the start of
     * s->programs, so RETURNING compiles last. It has no grouping or
     * window phase. */
    for (i = 0; s->returning && i < ds_vec_size(&s->projections); i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        s->binding_row = s->binding_returning = 1;
        status = program_new(s, p->expr, &p->program, 0, 0);
        s->binding_row = s->binding_returning = 0;
        if (status != DB_OK) return status;
    }
    status = bind_predicate(s, s->where, &s->predicate, 0, 0);
    if (status == DB_OK) status = plan_pushdown(s);
    /* Compiled, its operators compare with an index's expression: those
     * a stored column holds are read from it, and it is compiled again. */
    if (status == DB_OK && s->predicate && s->table && !s->left_derived && !s->series &&
        !s->info && ds_vec_size(&s->table->generated) && s->left_width <= DB_MAX_COLUMNS &&
        reads_text_search(s->where, 0)) {
        hidden_key_t keys[DB_MAX_COLUMNS];
        size_t key_count;
        key_count = hidden_keys(s, keys);
        if (stored_vectors(s, s->where, keys, key_count, 0))
            status = bind_predicate(s, s->where, &s->predicate, 0, 0);
    }
    if (status == DB_OK && s->predicate && s->where->op == OP_AND && reads_subquery(s->where, 0)) {
        /* The conjuncts without subqueries, as a cheap test first. */
        db_expr_t *stack[64], *expr, *cheap;
        size_t depth, kept, all;
        cheap = NULL;
        depth = kept = all = 0;
        stack[depth++] = s->where;
        while (depth && status == DB_OK) {
            expr = stack[--depth];
            if (expr->op == OP_AND && depth + 2 <= 64) {
                stack[depth++] = expr->right;
                stack[depth++] = expr->left;
                continue;
            }
            all++;
            if (reads_subquery(expr, 0)) continue;
            cheap = and_node(s, cheap, expr);
            if (!cheap) status = db_alloc_error(s->db);
            kept++;
        }
        if (status == DB_OK && cheap && kept < all)
            status = bind_predicate(s, cheap, &s->predicate->prefilter, 0, 0);
    }
    if (status == DB_OK) status = bind_predicate(s, s->having, &s->having_predicate, 1, 0);
    if (status != DB_OK) return status;
    s->result_width = ds_vec_size(&s->projections);
    for (i = 0; !s->order_all && i < ds_vec_size(&s->order); i++) {
        status = bind_order(s, (db_order_t *)ds_vec_at(&s->order, i));
        if (status != DB_OK) return status;
    }
    if (s->qualify) {
        status = qualify_aliases(s, s->qualify, 0);
        if (status == DB_OK) status = db_window_program(s, s->qualify, &s->qualify_predicate, 1);
        if (status != DB_OK) return status;
    }
    status = db_window_finish_binding(s);
    if (status != DB_OK) return status;
    s->grouped = s->group_all || s->empty_group || ds_vec_size(&s->groups) || ds_vec_size(&s->aggregates) || s->having;
    if (s->grouped) {
        status = bind_grouping(s);
        if (status != DB_OK) return status;
        /* Every key left out: one group even for empty input, as with no GROUP BY. */
        if (s->nulled_keys && s->nulled_keys == ds_vec_size(&s->groups)) {
            s->null_keys = (db_value_t *)db_arena_alloc(s, s->nulled_keys * sizeof(db_value_t));
            if (!s->null_keys) return db_alloc_error(s->db);
        }
    }
    for (i = 0; i < ds_vec_size(&s->projections); i++) {
        p = (db_projection_t *)ds_vec_at(&s->projections, i);
        status = grouping_masks(s, p->program, s->grouped && !p->window);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&s->order); i++) {
        db_order_t *key;
        key = (db_order_t *)ds_vec_at(&s->order, i);
        status = grouping_masks(s, key->program, s->grouped && !key->window);
        if (status != DB_OK) return status;
    }
    status = grouping_masks(s, s->having_predicate, s->grouped);
    if (status == DB_OK) status = grouping_masks(s, s->predicate, 0);
    if (status != DB_OK) return status;
    plan_unique_input(s);
    plan_group_input(s);
    plan_group_order(s);
    if (s->table) s->table_version = s->table->version;
    for (i = 0; i < ds_vec_size(&s->joins); i++) {
        db_join_t *join;
        join = (db_join_t *)ds_vec_at(&s->joins, i);
        if (join->table) join->table_version = join->table->version;
    }
    /* A locking clause (concurrency.c): not over groups, DISTINCT, window
     * functions or set operations, whose rows are no table's; the locked
     * rows' ids ride hidden after the sort keys, through any sort. */
    if (s->lock_mode && s->kind == ST_SELECT) {
        static const char *const names[] = { "", "FOR KEY SHARE", "FOR SHARE", "FOR NO KEY UPDATE", "FOR UPDATE" };
        char message[120];
        const char *with;
        with = s->grouped ? "GROUP BY clause or aggregate functions" : s->distinct ? "DISTINCT clause" :
               s->windowed ? "window functions" : s->compound ? "UNION, INTERSECT or EXCEPT" : NULL;
        if (with) {
            sprintf(message, "%s is not allowed with %s", names[s->lock_mode], with);
            return db_fail_state(s->db, "0A000", DB_STATE, 0, message);
        }
        s->lock_slot = s->result_width;
        s->result_width += 1 + ds_vec_size(&s->joins);
    }
    if (s->result_width)
        ds_vec_init(&s->results, sizeof(db_value_t) * s->result_width, &s->db->context);
    if (s->compound && s->compound->op == SET_UNION && !s->compound->all && s->sort_memory) {
        concatenate_unions(s->compound);
        s->distinct = 1;
    }
    s->sorted_distinct = s->distinct && s->sort_memory != 0;
    if (!s->limit_parameter && !s->offset_parameter && s->result_width && s->limit != DB_NONE && s->limit > 0 &&
        s->offset <= DB_NONE - s->limit) {
        size_t window;
        int fits;
        window = s->limit + s->offset;
        fits = !s->sort_memory || window <= s->sort_memory / s->results.elem_size;
        /* An unordered stream stops as soon as its bounded set is full.
         * Grouped output must visit every group before applying its window. */
        if (fits && !s->grouped && !s->transient_rows && !ds_vec_size(&s->order)) s->sorted_distinct = 0;
    }
    if (!s->limit_parameter && !s->offset_parameter) db_plan_select_window(s);
    /* Pruning a left row could make its matching right row appear unmatched,
     * which matters for null-safe WHERE conditions on the extended prefix. */
    status = plan_join_filters(s);
    if (status != DB_OK) return status;
    if (!s->preserves_right) {
        status = plan_equality(s, NULL, s->where);
        if (status != DB_OK) return status;
    }
    s->count_blocks = plan_block_counts(s);
    status = plan_membership(s, s->where);
    if (status != DB_OK) return status;
    /* Every row in an identity group shares the same left key. HAVING can
     * narrow its lookup just like WHERE. Both predicates still run. */
    if (s->group_input && s->having && !s->lookup && !s->probe_list) {
        status = plan_equality(s, NULL, s->having);
        if (status == DB_OK) status = plan_membership(s, s->having);
        if (status != DB_OK) return status;
    }
    /* After HAVING, which can move the bounds: still the WHERE's own? */
    s->range_decides = !s->preserves_right && plan_range_decides(s);
    plan_query_probes(s, s->where);
    if (s->group_input) plan_query_probes(s, s->having);
    if (!s->probe_query) plan_key_range(s, 0);
    status = plan_index(s);
    if (status != DB_OK) return status;
    if (!s->group_input || !s->having) {
        status = plan_auto_index(s, s->where);
        if (status != DB_OK) return status;
    }
    plan_key_range(s, 1);
    hybrid = hybrid_input(s);
    plan_period(s);
    if (!DB_PERIOD_INDEX(s)) plan_index_range(s, hybrid);
    plan_query_text(s, hybrid);
    /* No other access: a disjunction over indexes, a bitmap OR. */
    if (s->table && !s->table->disk && !s->info && !s->series && !s->lookup && !s->probe_list &&
        !s->probe_query && !s->key_range && !s->index_probe && !s->unique_probe && !s->range_index &&
        !s->order_index && !s->auto_value && !s->lower_id && !s->upper_id && !s->preserves_right &&
        !s->group_input) {
        status = plan_bitmap(s, s->where);
        if (status != DB_OK) return status;
    }
    status = plan_spatial(s, hybrid);
    if (status != DB_OK) return status;
    if (s->range_index && s->range_lower && !is_bound_value(s->range_lower))
        status = program_new(s, s->range_lower, &s->range_lower_program, 0, 0);
    if (status == DB_OK && s->range_index && s->range_upper && !is_bound_value(s->range_upper))
        status = s->range_upper == s->range_lower ? (s->range_upper_program = s->range_lower_program, DB_OK) :
                 program_new(s, s->range_upper, &s->range_upper_program, 0, 0);
    if (status == DB_OK && s->range_like) {
        db_expr_t *pattern;
        pattern = s->range_like->left->next;
        if (!is_bound_value(pattern)) status = program_new(s, pattern, &s->like_pattern_program, 0, 0);
        if (status == DB_OK && pattern->next && !is_bound_value(pattern->next))
            status = program_new(s, pattern->next, &s->like_escape_program, 0, 0);
    }
    if (status == DB_OK && s->filter_text && !is_bound_value(s->filter_text->left->next))
        status = program_new(s, s->filter_text->left->next, &s->text_query_program, 0, 0);
    if (status == DB_OK && s->range_text && !is_bound_value(s->range_text->left->next))
        status = program_new(s, s->range_text->left->next, &s->text_query_program, 0, 0);
    if (status == DB_OK && s->range_in) {
        db_expr_t *arg;
        size_t i, n;
        for (arg = s->range_in->left->next, n = 0, i = 0; arg; arg = arg->next, n++)
            if (!is_bound_value(arg)) i++;
        if (i) {
            s->in_programs = (db_program_t **)db_arena_alloc(s, n * sizeof(db_program_t *));
            if (!s->in_programs) return db_alloc_error(s->db);
            for (arg = s->range_in->left->next, i = 0; status == DB_OK && arg; arg = arg->next, i++) {
                s->in_programs[i] = NULL;
                if (!is_bound_value(arg)) status = program_new(s, arg, &s->in_programs[i], 0, 0);
            }
        }
    }
    if (status != DB_OK) return status;
    plan_key_order(s);
    plan_index_order(s);
    plan_index_extremes(s);
    plan_paged_secondary(s);
    if (s->page_secondary && s->page_secondary->op == OP_TS_MATCH && !s->text_query_program &&
        !is_bound_value(s->page_secondary->left->next)) {
        status = program_new(s, s->page_secondary->left->next, &s->text_query_program, 0, 0);
        if (status != DB_OK) return status;
    }
    status=plan_point_projection(s);
    if (status!=DB_OK) return status;
    if (s->transient_rows && !s->sort_memory && !s->group_input && (s->grouped || s->distinct)) {
        s->hash_view = (db_value_t *)db_arena_alloc(s, s->input_width * sizeof(db_value_t));
        if (!s->hash_view) return db_alloc_error(s->db);
    }
    ds_vec_destroy(&s->visible);
    if (s->grouped) {
        size_t count;
        db_aggregate_t *agg;
        count = ds_vec_size(&s->aggregates);
        s->aggregate_state_bytes = (count ? count : 1) * sizeof(db_value_t);
        for (i = 0; i < count; i++) {
            agg = (db_aggregate_t *)ds_vec_at(&s->aggregates, i);
            if (DB_AVERAGE_STATE(agg->kind)) {
                s->has_average = 1;
                agg->average_offset = s->aggregate_state_bytes - i * sizeof(db_value_t);
                s->aggregate_state_bytes += DB_AVERAGE_BYTES(agg->kind);
            } else if (DB_SKETCH_STATE(agg->kind)) {
                /* 2^precision bytes, at least 16: what follows stays aligned. */
                s->has_average = 1;
                agg->average_offset = s->aggregate_state_bytes - i * sizeof(db_value_t);
                s->aggregate_state_bytes += (size_t)1 << agg->precision;
            }
        }
    }
    if (s->values_query) {
        status = db_values_types(s);
        if (status != DB_OK) return status;
    }
    status = describe_plan(s);
    if (status == DB_OK && s->explain_costs) status = db_plan_costs(s);
    return status;
}
