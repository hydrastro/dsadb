#include "internal.h"

enum token_kind {
    TK_END, TK_NAME, TK_STRING, TK_NUMBER, TK_PARAMETER,
    TK_LPAREN, TK_RPAREN, TK_COMMA, TK_SEMI, TK_PLUS, TK_MINUS,
    TK_STAR, TK_SLASH, TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE
};

typedef struct parser {
    db_stmt_t *stmt;
    const char *sql;
    size_t size;
    size_t position;
    size_t start;
    size_t end;
    size_t depth;
    enum token_kind token;
    unsigned long number;
    int quoted;
    db_status_t status;
} parser_t;

static int lower_ascii(int ch)
{
    return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
}

static int name_start(int ch)
{
    ch = lower_ascii(ch);
    return (ch >= 'a' && ch <= 'z') || ch == '_';
}

static int digit(int ch) { return ch >= '0' && ch <= '9'; }
static int space(int ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f';
}

static void parse_fail(parser_t *p, db_status_t code, const char *message)
{
    if (p->status == DB_OK)
        p->status = db_fail(p->stmt->db, code, p->start, message);
}

static void advance(parser_t *p)
{
    int ch;
    int quote;
    size_t begin;
    unsigned long value;
    if (p->status != DB_OK) return;
    for (;;) {
        while (p->position < p->size && space((unsigned char)p->sql[p->position]))
            p->position++;
        if (p->position + 1 < p->size && p->sql[p->position] == '-' &&
            p->sql[p->position + 1] == '-') {
            while (p->position < p->size && p->sql[p->position] != '\n')
                p->position++;
        } else if (p->position + 1 < p->size && p->sql[p->position] == '/' &&
                   p->sql[p->position + 1] == '*') {
            begin = p->position;
            p->position += 2;
            while (p->position + 1 < p->size &&
                   !(p->sql[p->position] == '*' && p->sql[p->position + 1] == '/'))
                p->position++;
            if (p->position + 1 >= p->size) {
                p->start = begin;
                parse_fail(p, DB_SYNTAX, "unterminated block comment");
                return;
            }
            p->position += 2;
        } else break;
    }
    p->start = p->position;
    p->quoted = 0;
    p->token = TK_END;
    if (p->position == p->size) { p->end = p->position; return; }
    ch = (unsigned char)p->sql[p->position++];
    if (name_start(ch)) {
        p->token = TK_NAME;
        while (p->position < p->size &&
               (name_start((unsigned char)p->sql[p->position]) ||
                digit((unsigned char)p->sql[p->position]))) p->position++;
    } else if (ch == '\'' || ch == '"') {
        quote = ch;
        p->quoted = 1;
        p->token = quote == '\'' ? TK_STRING : TK_NAME;
        for (;;) {
            if (p->position == p->size) {
                parse_fail(p, DB_SYNTAX, "unterminated quoted value"); return;
            }
            ch = (unsigned char)p->sql[p->position++];
            if (ch == quote) {
                if (p->position < p->size && p->sql[p->position] == quote)
                    p->position++;
                else break;
            }
        }
    } else if (digit(ch)) {
        p->token = TK_NUMBER;
        value = (unsigned long)(ch - '0');
        while (p->position < p->size && digit((unsigned char)p->sql[p->position])) {
            ch = p->sql[p->position++] - '0';
            if (value > (2147483648UL - (unsigned long)ch) / 10UL) {
                parse_fail(p, DB_RANGE, "INTEGER literal out of range"); return;
            }
            value = value * 10UL + (unsigned long)ch;
        }
        p->number = value;
    } else {
        switch (ch) {
        case '?': p->token = TK_PARAMETER; break;
        case '(': p->token = TK_LPAREN; break;
        case ')': p->token = TK_RPAREN; break;
        case ',': p->token = TK_COMMA; break;
        case ';': p->token = TK_SEMI; break;
        case '+': p->token = TK_PLUS; break;
        case '-': p->token = TK_MINUS; break;
        case '*': p->token = TK_STAR; break;
        case '/': p->token = TK_SLASH; break;
        case '=': p->token = TK_EQ; break;
        case '<':
            p->token = TK_LT;
            if (p->position < p->size && p->sql[p->position] == '=') {
                p->token = TK_LE; p->position++;
            } else if (p->position < p->size && p->sql[p->position] == '>') {
                p->token = TK_NE; p->position++;
            }
            break;
        case '>':
            p->token = TK_GT;
            if (p->position < p->size && p->sql[p->position] == '=') {
                p->token = TK_GE; p->position++;
            }
            break;
        case '!':
            if (p->position < p->size && p->sql[p->position] == '=') {
                p->token = TK_NE; p->position++;
            } else parse_fail(p, DB_SYNTAX, "expected !=");
            break;
        default: parse_fail(p, DB_SYNTAX, "unsupported SQL character"); break;
        }
    }
    p->end = p->position;
}

static int keyword(const parser_t *p, const char *word)
{
    size_t i;
    size_t n;
    if (p->token != TK_NAME || p->quoted) return 0;
    n = strlen(word);
    if (n != p->end - p->start) return 0;
    for (i = 0; i < n; i++)
        if (lower_ascii((unsigned char)p->sql[p->start + i]) != word[i]) return 0;
    return 1;
}

static int take_keyword(parser_t *p, const char *word)
{
    if (!keyword(p, word)) return 0;
    advance(p);
    return 1;
}

static void expect_keyword(parser_t *p, const char *word)
{
    if (!take_keyword(p, word)) parse_fail(p, DB_SYNTAX, "expected SQL keyword");
}

static void expect(parser_t *p, enum token_kind token)
{
    if (p->token != token) parse_fail(p, DB_SYNTAX, "unexpected SQL token");
    else advance(p);
}

static char *token_text(parser_t *p, size_t *length)
{
    char *text;
    size_t i;
    size_t n;
    size_t end;
    int quote;
    text = (char *)db_arena_alloc(p->stmt, p->end - p->start + 1);
    if (text == NULL) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    n = 0;
    i = p->start + (p->quoted ? 1 : 0);
    end = p->end - (p->quoted ? 1 : 0);
    quote = p->quoted ? p->sql[p->start] : 0;
    while (i < end) {
        text[n++] = (char)(p->quoted ? (unsigned char)p->sql[i] :
                                      lower_ascii((unsigned char)p->sql[i]));
        if (p->quoted && p->sql[i] == quote) i++;
        i++;
    }
    if (length != NULL) *length = n;
    return text;
}

static char *identifier(parser_t *p)
{
    char *text;
    size_t size;
    if (p->status != DB_OK) return NULL;
    if (p->token != TK_NAME) {
        parse_fail(p, DB_SYNTAX, "expected identifier"); return NULL;
    }
    text = token_text(p, &size);
    if (text == NULL) return NULL;
    if (size == 0 || size > 63) {
        parse_fail(p, DB_LIMIT, "identifiers must contain 1 to 63 bytes"); return NULL;
    }
    advance(p);
    return text;
}

static db_expr_t *expression(parser_t *p, int minimum);

static db_expr_t *node(parser_t *p, db_op_t op, size_t offset)
{
    db_expr_t *expr;
    if (p->status != DB_OK) return NULL;
    if (p->stmt->nodes == p->stmt->db->config.max_expression_nodes) {
        parse_fail(p, DB_LIMIT, "expression node limit exceeded"); return NULL;
    }
    expr = (db_expr_t *)db_arena_alloc(p->stmt, sizeof(*expr));
    if (expr == NULL) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    p->stmt->nodes++;
    expr->op = op;
    expr->offset = offset;
    return expr;
}

static db_expr_t *prefix(parser_t *p)
{
    db_expr_t *expr;
    db_expr_t *child;
    db_op_t op;
    size_t offset;
    db_parameter_t parameter;
    offset = p->start;
    if (p->token == TK_MINUS || p->token == TK_PLUS || keyword(p, "not")) {
        op = p->token == TK_MINUS ? OP_NEG : p->token == TK_PLUS ? OP_POS : OP_NOT;
        advance(p);
        /* -2147483648 is representable even on a 32-bit-long C89 host. */
        if (op == OP_NEG && p->token == TK_NUMBER && p->number == 2147483648UL) {
            expr = node(p, OP_LITERAL, offset);
            if (expr == NULL) return NULL;
            expr->value.type = DB_INTEGER;
            expr->value.integer = DB_INTEGER_MIN;
            advance(p);
            return expr;
        }
        child = expression(p, op == OP_NOT ? 30 : 70);
        expr = node(p, op, offset);
        if (expr != NULL) expr->left = child;
        return expr;
    }
    if (p->token == TK_LPAREN) {
        advance(p);
        expr = expression(p, 0);
        expect(p, TK_RPAREN);
        return expr;
    }
    expr = node(p, OP_LITERAL, offset);
    if (expr == NULL) return NULL;
    if (p->token == TK_NUMBER) {
        if (p->number > (unsigned long)DB_INTEGER_MAX) {
            parse_fail(p, DB_RANGE, "INTEGER literal out of range"); return NULL;
        }
        expr->value.type = DB_INTEGER;
        expr->value.integer = (long)p->number;
        advance(p);
    } else if (p->token == TK_STRING) {
        expr->value.type = DB_TEXT;
        expr->value.text.data = token_text(p, &expr->value.text.size);
        advance(p);
    } else if (take_keyword(p, "null")) {
        expr->value.type = DB_NULL;
    } else if (keyword(p, "true") || keyword(p, "false")) {
        expr->value.type = DB_BOOLEAN;
        expr->value.integer = keyword(p, "true");
        advance(p);
    } else if (p->token == TK_PARAMETER) {
        memset(&parameter, 0, sizeof(parameter));
        expr->op = OP_PARAM;
        expr->index = ds_vec_size(&p->stmt->parameters);
        if (ds_vec_push(&p->stmt->parameters, &parameter) != DS_OK) {
            p->status = db_alloc_error(p->stmt->db); return NULL;
        }
        advance(p);
    } else if (p->token == TK_NAME) {
        expr->op = OP_COLUMN;
        expr->name = identifier(p);
    } else parse_fail(p, DB_SYNTAX, "expected expression");
    return expr;
}

static int infix(parser_t *p, db_op_t *op)
{
    switch (p->token) {
    case TK_PLUS: *op = OP_ADD; return 50;
    case TK_MINUS: *op = OP_SUB; return 50;
    case TK_STAR: *op = OP_MUL; return 60;
    case TK_SLASH: *op = OP_DIV; return 60;
    case TK_EQ: *op = OP_EQ; return 40;
    case TK_NE: *op = OP_NE; return 40;
    case TK_LT: *op = OP_LT; return 40;
    case TK_LE: *op = OP_LE; return 40;
    case TK_GT: *op = OP_GT; return 40;
    case TK_GE: *op = OP_GE; return 40;
    default: break;
    }
    if (keyword(p, "and")) { *op = OP_AND; return 20; }
    if (keyword(p, "or")) { *op = OP_OR; return 10; }
    if (keyword(p, "is")) { *op = OP_IS_NULL; return 40; }
    return -1;
}

static db_expr_t *expression(parser_t *p, int minimum)
{
    db_expr_t *left;
    db_expr_t *parent;
    db_expr_t *right;
    db_op_t op;
    int precedence;
    size_t offset;
    if (p->status != DB_OK) return NULL;
    if (p->depth >= p->stmt->db->config.max_expression_depth) {
        parse_fail(p, DB_LIMIT, "expression nesting limit exceeded"); return NULL;
    }
    p->depth++;
    left = prefix(p);
    while (p->status == DB_OK) {
        precedence = infix(p, &op);
        if (precedence < minimum) break;
        offset = p->start;
        advance(p);
        right = NULL;
        if (op == OP_IS_NULL) {
            if (take_keyword(p, "not")) op = OP_IS_NOT_NULL;
            expect_keyword(p, "null");
        } else right = expression(p, precedence + 1);
        parent = node(p, op, offset);
        if (parent == NULL) break;
        parent->left = left;
        parent->right = right;
        left = parent;
    }
    p->depth--;
    return p->status == DB_OK ? left : NULL;
}

static void create_table(parser_t *p)
{
    db_column_t column;
    db_column_t *previous;
    size_t i;
    int primary;
    p->stmt->kind = ST_CREATE;
    expect_keyword(p, "table");
    p->stmt->table_name = identifier(p);
    expect(p, TK_LPAREN);
    primary = 0;
    while (p->status == DB_OK) {
        memset(&column, 0, sizeof(column));
        column.name = identifier(p);
        if (take_keyword(p, "integer") || take_keyword(p, "int")) column.type = DB_INTEGER;
        else if (take_keyword(p, "text")) column.type = DB_TEXT;
        else if (take_keyword(p, "boolean")) column.type = DB_BOOLEAN;
        else parse_fail(p, DB_SYNTAX, "supported types are INTEGER, TEXT and BOOLEAN");
        while (p->status == DB_OK) {
            if (take_keyword(p, "not")) {
                expect_keyword(p, "null"); column.not_null = 1;
            } else if (take_keyword(p, "primary")) {
                expect_keyword(p, "key");
                if (primary || column.type != DB_INTEGER)
                    parse_fail(p, DB_CONSTRAINT, "one INTEGER primary key is supported");
                column.primary = column.not_null = primary = 1;
            } else break;
        }
        if (p->status != DB_OK) break;
        if (ds_vec_size(&p->stmt->columns) == DB_MAX_COLUMNS) {
            parse_fail(p, DB_LIMIT, "column limit exceeded"); break;
        }
        for (i = 0; i < ds_vec_size(&p->stmt->columns); i++) {
            previous = (db_column_t *)ds_vec_at(&p->stmt->columns, i);
            if (strcmp(previous->name, column.name) == 0)
                parse_fail(p, DB_CONSTRAINT, "duplicate column name");
        }
        if (p->status != DB_OK) break;
        if (ds_vec_push(&p->stmt->columns, &column) != DS_OK) {
            p->status = db_alloc_error(p->stmt->db); break;
        }
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

static void insert_rows(parser_t *p)
{
    db_expr_t *expr;
    size_t count;
    p->stmt->kind = ST_INSERT;
    expect_keyword(p, "into");
    p->stmt->table_name = identifier(p);
    if (p->token == TK_LPAREN) {
        db_target_t target;
        advance(p);
        while (p->status == DB_OK) {
            target.offset = p->start;
            target.name = identifier(p);
            target.column = DB_NONE;
            if (p->status != DB_OK) break;
            if (ds_vec_size(&p->stmt->targets) == DB_MAX_COLUMNS) {
                parse_fail(p, DB_LIMIT, "too many INSERT columns"); break;
            }
            if (ds_vec_push(&p->stmt->targets, &target) != DS_OK) {
                p->status = db_alloc_error(p->stmt->db); break;
            }
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    }
    expect_keyword(p, "values");
    while (p->status == DB_OK) {
        expect(p, TK_LPAREN);
        count = 0;
        while (p->status == DB_OK) {
            expr = expression(p, 0);
            if (p->status != DB_OK) break;
            if (ds_vec_push(&p->stmt->write_exprs, &expr) != DS_OK) {
                p->status = db_alloc_error(p->stmt->db); break;
            }
            count++;
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
        if (p->stmt->insert_width == 0) p->stmt->insert_width = count;
        else if (count != p->stmt->insert_width)
            parse_fail(p, DB_TYPE, "VALUES rows must have the same width");
        if (p->token != TK_COMMA) break;
        advance(p);
    }
}

static void modify_rows(parser_t *p, db_kind_t kind)
{
    db_target_t target;
    db_expr_t *expr;
    p->stmt->kind = kind;
    if (kind == ST_DELETE) expect_keyword(p, "from");
    p->stmt->table_name = identifier(p);
    if (kind == ST_UPDATE) {
        expect_keyword(p, "set");
        while (p->status == DB_OK) {
            target.offset = p->start; target.column = DB_NONE;
            target.name = identifier(p);
            expect(p, TK_EQ);
            expr = expression(p, 0);
            if (p->status != DB_OK) break;
            if (ds_vec_size(&p->stmt->targets) == DB_MAX_COLUMNS) {
                parse_fail(p, DB_LIMIT, "too many assignments"); break;
            }
            if (ds_vec_push(&p->stmt->targets, &target) != DS_OK ||
                ds_vec_push(&p->stmt->write_exprs, &expr) != DS_OK) {
                p->status = db_alloc_error(p->stmt->db); break;
            }
            if (p->token != TK_COMMA) break;
            advance(p);
        }
    }
    if (take_keyword(p, "where")) p->stmt->where = expression(p, 0);
}

static void select_rows(parser_t *p)
{
    db_projection_t projection;
    p->stmt->kind = ST_SELECT;
    if (p->token == TK_STAR) { p->stmt->star = 1; advance(p); }
    else while (p->status == DB_OK) {
        memset(&projection, 0, sizeof(projection));
        projection.expr = expression(p, 0);
        if (p->status != DB_OK) break;
        if (take_keyword(p, "as")) projection.name = identifier(p);
        else if (projection.expr->op == OP_COLUMN) projection.name = projection.expr->name;
        else projection.name = db_arena_copy(p->stmt, "expr", 4);
        if (p->status != DB_OK) break;
        if (projection.name == NULL || ds_vec_push(&p->stmt->projections, &projection) != DS_OK) {
            p->status = db_alloc_error(p->stmt->db); break;
        }
        if (ds_vec_size(&p->stmt->projections) > DB_MAX_COLUMNS) {
            parse_fail(p, DB_LIMIT, "projection column limit exceeded"); break;
        }
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    if (take_keyword(p, "from")) p->stmt->table_name = identifier(p);
    if (take_keyword(p, "where")) p->stmt->where = expression(p, 0);
    if (take_keyword(p, "limit")) {
        if (p->token != TK_NUMBER || p->number > (unsigned long)DB_INTEGER_MAX ||
            p->number > (unsigned long)DB_NONE)
            parse_fail(p, DB_RANGE, "LIMIT requires a nonnegative INTEGER literal");
        else { p->stmt->limit = (size_t)p->number; advance(p); }
    }
    if (take_keyword(p, "offset")) {
        if (p->token != TK_NUMBER || p->number > (unsigned long)DB_INTEGER_MAX ||
            p->number > (unsigned long)DB_NONE)
            parse_fail(p, DB_RANGE, "OFFSET requires a nonnegative INTEGER literal");
        else { p->stmt->offset = (size_t)p->number; advance(p); }
    }
}

static void transaction_statement(parser_t *p)
{
    db_stmt_t *s;
    s = p->stmt;
    if (take_keyword(p, "start")) {
        expect_keyword(p, "transaction"); s->kind = ST_BEGIN;
    } else if (take_keyword(p, "begin")) {
        if (!take_keyword(p, "work")) take_keyword(p, "transaction");
        s->kind = ST_BEGIN;
    } else if (take_keyword(p, "commit")) {
        take_keyword(p, "work"); s->kind = ST_COMMIT;
    } else if (take_keyword(p, "rollback")) {
        take_keyword(p, "work"); s->kind = ST_ROLLBACK;
        if (take_keyword(p, "to")) {
            take_keyword(p, "savepoint");
            s->kind = ST_ROLLBACK_TO; s->savepoint_name = identifier(p);
        }
    } else if (take_keyword(p, "savepoint")) {
        s->kind = ST_SAVEPOINT; s->savepoint_name = identifier(p);
    } else if (take_keyword(p, "release")) {
        take_keyword(p, "savepoint");
        s->kind = ST_RELEASE; s->savepoint_name = identifier(p);
    } else if (take_keyword(p, "checkpoint")) s->kind = ST_CHECKPOINT;
    else parse_fail(p, DB_SYNTAX, "unknown SQL statement");
}

db_status_t db_parse(db_stmt_t *stmt, const char *sql, size_t size)
{
    parser_t p;
    memset(&p, 0, sizeof(p));
    p.stmt = stmt; p.sql = sql; p.size = size;
    advance(&p);
    if (take_keyword(&p, "explain")) stmt->explain_only = 1;
    if (take_keyword(&p, "select")) select_rows(&p);
    else if (!stmt->explain_only && take_keyword(&p, "create")) create_table(&p);
    else if (!stmt->explain_only && take_keyword(&p, "insert")) insert_rows(&p);
    else if (!stmt->explain_only && take_keyword(&p, "update")) modify_rows(&p, ST_UPDATE);
    else if (!stmt->explain_only && take_keyword(&p, "delete")) modify_rows(&p, ST_DELETE);
    else if (!stmt->explain_only) transaction_statement(&p);
    else parse_fail(&p, DB_SYNTAX, "EXPLAIN requires SELECT");
    if (p.status == DB_OK && p.token == TK_SEMI) advance(&p);
    if (p.status == DB_OK && p.token != TK_END)
        parse_fail(&p, DB_SYNTAX, "unsupported clause or extra SQL statement");
    return p.status;
}

static db_status_t emit(db_stmt_t *stmt, db_program_t *program,
                         db_expr_t *expr, size_t depth)
{
    db_instruction_t instruction;
    db_column_t *column;
    size_t i;
    db_status_t status;
    if (depth >= stmt->db->config.max_expression_depth)
        return db_fail(stmt->db, DB_LIMIT, expr->offset, "expression tree depth limit exceeded");
    if (expr->left != NULL) {
        status = emit(stmt, program, expr->left, depth + 1);
        if (status != DB_OK) return status;
    }
    if (expr->right != NULL) {
        status = emit(stmt, program, expr->right, depth + 1);
        if (status != DB_OK) return status;
    }
    if (expr->op == OP_COLUMN) {
        if (stmt->table == NULL || stmt->kind == ST_INSERT)
            return db_fail(stmt->db, DB_NOT_FOUND, expr->offset, "column not available in this expression");
        for (i = 0; i < ds_vec_size(&stmt->table->columns); i++) {
            column = (db_column_t *)ds_vec_at(&stmt->table->columns, i);
            if (strcmp(column->name, expr->name) == 0) break;
        }
        if (i == ds_vec_size(&stmt->table->columns))
            return db_fail(stmt->db, DB_NOT_FOUND, expr->offset, "unknown column");
        expr->index = i;
    }
    memset(&instruction, 0, sizeof(instruction));
    instruction.op = expr->op;
    instruction.value = expr->value;
    instruction.index = expr->index;
    instruction.offset = expr->offset;
    if (ds_vec_push(&program->code, &instruction) != DS_OK) return db_alloc_error(stmt->db);
    return DB_OK;
}

static db_status_t program_new(db_stmt_t *stmt, db_expr_t *expr, db_program_t **out)
{
    db_program_t *program;
    db_status_t status;
    program = (db_program_t *)db_arena_alloc(stmt, sizeof(*program));
    if (program == NULL) return db_alloc_error(stmt->db);
    ds_vec_init(&program->code, sizeof(db_instruction_t), &stmt->db->context);
    if (ds_vec_push(&stmt->programs, &program) != DS_OK) return db_alloc_error(stmt->db);
    status = emit(stmt, program, expr, 0);
    if (status != DB_OK) return status;
    status = db_check_program(stmt, program, 0);
    if (status != DB_OK) return status;
    *out = program;
    return DB_OK;
}

static db_status_t bind_targets(db_stmt_t *stmt)
{
    size_t i, j, count, width;
    db_column_t *columns;
    db_target_t *target;
    unsigned char assigned[DB_MAX_COLUMNS];
    width = ds_vec_size(&stmt->table->columns);
    count = ds_vec_size(&stmt->targets);
    if (stmt->kind == ST_INSERT && stmt->insert_width != (count ? count : width))
        return db_fail(stmt->db, DB_TYPE, 0, "VALUES width does not match target columns");
    if (count == 0) return DB_OK;
    memset(assigned, 0, sizeof(assigned));
    columns = (db_column_t *)ds_vec_data(&stmt->table->columns);
    for (i = 0; i < count; i++) {
        target = (db_target_t *)ds_vec_at(&stmt->targets, i);
        for (j = 0; j < width; j++)
            if (strcmp(columns[j].name, target->name) == 0) break;
        if (j == width)
            return db_fail(stmt->db, DB_NOT_FOUND, target->offset, "unknown target column");
        if (assigned[j])
            return db_fail(stmt->db, DB_CONSTRAINT, target->offset, "duplicate target column");
        target->column = j;
        assigned[j] = 1;
    }
    if (stmt->kind != ST_INSERT) return DB_OK;
    for (j = 0; j < width; j++)
        if (!assigned[j] && columns[j].not_null)
            return db_fail(stmt->db, DB_CONSTRAINT, 0, "required INSERT column omitted");
    return DB_OK;
}

db_status_t db_compile(db_stmt_t *stmt)
{
    db_table_t **found;
    db_column_t *column;
    db_projection_t projection;
    db_projection_t *item;
    db_expr_t *expr;
    db_expr_t *key;
    db_program_t *program;
    db_status_t status;
    size_t i;
    if (stmt->kind >= ST_BEGIN) {
        stmt->plan = stmt->kind == ST_CHECKPOINT ? "CHECKPOINT" : "TRANSACTION CONTROL";
        return DB_OK;
    }
    if (stmt->kind == ST_CREATE) {
        stmt->plan = db_arena_copy(stmt, "CREATE TABLE", 12);
        return stmt->plan != NULL ? DB_OK : db_alloc_error(stmt->db);
    }
    if (stmt->table_name != NULL) {
        found = (db_table_t **)ds_swiss_map_get(&stmt->db->catalog, &stmt->table_name);
        if (found == NULL) return db_fail(stmt->db, DB_NOT_FOUND, 0, "unknown table");
        stmt->table = *found;
        stmt->table->plan_refs++;
    }
    if (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE) {
        status = bind_targets(stmt);
        if (status != DB_OK) return status;
    }
    if (stmt->star) {
        if (stmt->table == NULL) return db_fail(stmt->db, DB_TYPE, 0, "SELECT * requires FROM");
        for (i = 0; i < ds_vec_size(&stmt->table->columns); i++) {
            column = (db_column_t *)ds_vec_at(&stmt->table->columns, i);
            expr = (db_expr_t *)db_arena_alloc(stmt, sizeof(*expr));
            if (expr == NULL) return db_alloc_error(stmt->db);
            expr->op = OP_COLUMN;
            expr->name = column->name;
            memset(&projection, 0, sizeof(projection));
            projection.expr = expr;
            projection.name = column->name;
            if (ds_vec_push(&stmt->projections, &projection) != DS_OK) return db_alloc_error(stmt->db);
        }
    }
    stmt->stack = (db_value_t *)db_calloc(stmt->db,
        stmt->nodes + 1, sizeof(db_value_t));
    if (stmt->stack == NULL) return db_alloc_error(stmt->db);
    for (i = 0; i < ds_vec_size(&stmt->projections); i++) {
        item = (db_projection_t *)ds_vec_at(&stmt->projections, i);
        status = program_new(stmt, item->expr, &item->program);
        if (status != DB_OK) return status;
    }
    for (i = 0; i < ds_vec_size(&stmt->write_exprs); i++) {
        expr = *(db_expr_t **)ds_vec_at(&stmt->write_exprs, i);
        status = program_new(stmt, expr, &program);
        if (status != DB_OK) return status;
    }
    if (stmt->kind == ST_UPDATE) {
        status = db_check_assignments(stmt);
        if (status != DB_OK) return status;
    }
    if (stmt->where != NULL) {
        status = program_new(stmt, stmt->where, &stmt->predicate);
        if (status != DB_OK) return status;
        if (stmt->predicate->type != DB_BOOLEAN && stmt->predicate->type != DB_NULL &&
            stmt->predicate->type != DB_UNKNOWN)
            return db_fail(stmt->db, DB_TYPE, stmt->where->offset, "WHERE requires BOOLEAN");
    }
    if (stmt->where != NULL && stmt->where->op == OP_EQ && stmt->table != NULL &&
        stmt->table->primary != DB_NONE) {
        expr = stmt->where->left; key = stmt->where->right;
        if (key->op == OP_COLUMN) { expr = stmt->where->right; key = stmt->where->left; }
        if (expr->op == OP_COLUMN && expr->index == stmt->table->primary &&
            (key->op == OP_LITERAL || key->op == OP_PARAM)) stmt->lookup = key;
    }
    if (stmt->kind == ST_INSERT) stmt->plan = db_arena_copy(stmt, "INSERT VALUES", 13);
    else if (stmt->lookup != NULL) stmt->plan = db_arena_copy(stmt, "SEARCH USING INTEGER PRIMARY KEY", 32);
    else if (stmt->table != NULL) stmt->plan = db_arena_copy(stmt, "SCAN TABLE", 10);
    else stmt->plan = db_arena_copy(stmt, "CONSTANT ROW", 12);
    return stmt->plan != NULL ? DB_OK : db_alloc_error(stmt->db);
}
