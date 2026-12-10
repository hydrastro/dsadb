#include "internal.h"
#include <stdio.h>

enum token_kind {
    TK_END, TK_NAME, TK_STRING, TK_NUMBER, TK_WIDE, TK_DECIMAL, TK_FLOAT, TK_PARAMETER,
    TK_LPAREN, TK_RPAREN, TK_DOT, TK_COMMA, TK_SEMI, TK_PIPE, TK_PLUS, TK_MINUS,
    TK_STAR, TK_SLASH, TK_PERCENT, TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE
};

/* A WITH RECURSIVE definition being parsed. Its working table is created
 * from the first union arm so later arms can reference the name. */
typedef struct recursion {
    db_derived_t *cte;
    char *name, **names;
    size_t count, depth, references;
    int pending, ready;
} recursion_t;

typedef struct parser {
    db_stmt_t *stmt;
    const char *sql;
    size_t size;
    size_t position;
    size_t start;
    size_t end;
    size_t depth, query_depth, queries;
    db_derived_t *scope;
    recursion_t recursion;
    enum token_kind token;
    unsigned long number;
    int quoted, in_conflict;
    int correlate;                 /* The next nested query may read outer rows. */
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
    } else if (digit(ch) || (ch == '.' && p->position < p->size && digit(p->sql[p->position]))) {
        p->token = ch == '.' ? TK_DECIMAL : TK_NUMBER;
        value = ch == '.' ? 0 : (unsigned long)(ch - '0');
        while (p->position < p->size && digit(p->sql[p->position])) {
            ch = p->sql[p->position++] - '0';
            if (value <= 2147483648UL) {
                if (value > (2147483648UL - (unsigned long)ch) / 10UL) value = 2147483649UL;
                else value = value * 10UL + (unsigned long)ch;
            }
        }
        if (p->token == TK_NUMBER && p->position < p->size && p->sql[p->position] == '.') {
            p->token = TK_DECIMAL;
            p->position++;
            while (p->position < p->size && digit(p->sql[p->position])) p->position++;
        }
        if (p->token == TK_NUMBER && value > 2147483647UL) p->token = TK_WIDE;
        /* An exponent makes an approximate (DOUBLE PRECISION) literal. */
        if (p->position < p->size && (p->sql[p->position] == 'e' || p->sql[p->position] == 'E')) {
            size_t look;
            look = p->position + 1;
            if (look < p->size && (p->sql[look] == '+' || p->sql[look] == '-')) look++;
            if (look < p->size && digit(p->sql[look])) {
                p->token = TK_FLOAT;
                p->position = look;
                while (p->position < p->size && digit(p->sql[p->position])) p->position++;
            }
        }
        p->number = value;
    } else {
        switch (ch) {
        case '.': p->token = TK_DOT; break;
        case '?': p->token = TK_PARAMETER; break;
        case '(': p->token = TK_LPAREN; break;
        case ')': p->token = TK_RPAREN; break;
        case ',': p->token = TK_COMMA; break;
        case ';': p->token = TK_SEMI; break;
        case '|':
            if (p->position < p->size && p->sql[p->position]=='|') {
                p->position++; p->token=TK_PIPE;
            } else parse_fail(p,DB_SYNTAX,"expected ||");
            break;
        case '+': p->token = TK_PLUS; break;
        case '-': p->token = TK_MINUS; break;
        case '*': p->token = TK_STAR; break;
        case '%': p->token = TK_PERCENT; break;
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

/* FILTER is also a legal unquoted alias unless followed by a clause. */
static int take_filter_clause(parser_t *p)
{
    parser_t next;
    if (!keyword(p, "filter")) return 0;
    next = *p;
    advance(&next);
    if (next.status != DB_OK || next.token != TK_LPAREN) return 0;
    *p = next;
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

static char *relation_name(parser_t *p, db_info_kind_t *info)
{
    char *schema, *name;
    schema = identifier(p);
    if (p->status != DB_OK || p->token != TK_DOT) return schema;
    advance(p);
    name = identifier(p);
    if (p->status != DB_OK || !strcmp(schema, "public")) return name;
    if (strcmp(schema, "information_schema")) parse_fail(p, DB_NOT_FOUND, "unknown schema");
    else if (!info) parse_fail(p, DB_TYPE, "information_schema is read-only");
    else if (!strcmp(name, "tables")) *info = INFO_TABLES;
    else if (!strcmp(name, "columns")) *info = INFO_COLUMNS;
    else if (!strcmp(name, "table_constraints")) *info = INFO_CONSTRAINTS;
    else if (!strcmp(name, "key_column_usage")) *info = INFO_KEYS;
    else if (!strcmp(name, "check_constraints")) *info = INFO_CHECKS;
    else parse_fail(p, DB_NOT_FOUND, "unknown information_schema view");
    return name;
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

/* Variadic operands are siblings, so a long IN list does not consume
 * expression nesting depth or duplicate the expression on its left. */
static void add_arg(db_expr_t *parent, db_expr_t **tail, db_expr_t *arg)
{
    if (!arg) return;
    if (*tail) (*tail)->next = arg;
    else parent->left = arg;
    *tail = arg;
    parent->index++;
}

static void arg_list(parser_t *p, db_expr_t *expr, db_expr_t **tail)
{
    expect(p, TK_LPAREN);
    do {
        add_arg(expr, tail, expression(p, 0));
        if (p->status != DB_OK || p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    expect(p, TK_RPAREN);
}

static db_type_t temporal_keyword(const parser_t *p)
{
    if (keyword(p,"date")) return DB_DATE;
    if (keyword(p,"time")) return DB_TIME;
    if (keyword(p,"timestamp")) return DB_TIMESTAMP;
    return DB_NULL;
}

static db_type_t clock_keyword(const parser_t *p)
{
    if (keyword(p,"current_date")) return DB_DATE;
    if (keyword(p,"current_time")) return DB_TIME;
    if (keyword(p,"current_timestamp")) return DB_TIMESTAMP;
    return DB_NULL;
}

/* A type name followed by a quoted value is a literal. Otherwise the name
 * stays available for ordinary column and table references. */
static int temporal_literal(parser_t *p, db_value_t *out)
{
    db_type_t type;
    parser_t next;
    type = temporal_keyword(p);
    if (type == DB_NULL) return 0;
    next = *p;
    advance(&next);
    if (next.status != DB_OK || next.token != TK_STRING) return 0;
    *p = next;
    p->status = db_parse_temporal(p->stmt->db,p->sql+p->start+1,p->end-p->start-2,
                                  type,p->start,out);
    advance(p);
    return 1;
}

static int scalar_target_type(parser_t *p, db_column_t *column)
{
    db_type_t temporal;
    temporal = temporal_keyword(p);
    if (temporal != DB_NULL) {
        column->type = temporal;
        advance(p);
        if (temporal != DB_DATE) {
            column->precision = 6;
            if (p->token == TK_LPAREN) {
                advance(p);
                if (p->token != TK_NUMBER || p->number > 6) {
                    parse_fail(p,DB_RANGE,"fractional seconds precision must be 0 through 6");
                    return 1;
                }
                column->precision = (unsigned char)p->number;
                advance(p);
                expect(p,TK_RPAREN);
            }
        }
        if (temporal != DB_DATE && take_keyword(p,"without")) {
            expect_keyword(p,"time");
            expect_keyword(p,"zone");
        }
    } else if (take_keyword(p, "double")) {
        take_keyword(p, "precision");
        column->type = DB_DOUBLE;
    } else if (keyword(p, "float") || keyword(p, "float8") || keyword(p, "float4") || keyword(p, "real")) {
        int precise;
        precise = keyword(p, "float");
        advance(p);
        column->type = DB_DOUBLE;
        if (precise && p->token == TK_LPAREN) {
            advance(p);
            if (p->token != TK_NUMBER || !p->number || p->number > 53) {
                parse_fail(p, DB_RANGE, "FLOAT precision must be between 1 and 53"); return 1;
            }
            advance(p);
            expect(p, TK_RPAREN);
        }
    } else if (take_keyword(p, "integer") || take_keyword(p, "int")) column->type = DB_INTEGER;
    else if (take_keyword(p, "smallint")) { column->type = DB_INTEGER; column->smallint = 1; }
    else if (take_keyword(p, "bigint")) column->type = DB_BIGINT;
    else if (take_keyword(p, "decimal") || take_keyword(p, "numeric")) {
        column->type = DB_DECIMAL;
        column->precision = DB_PRECISION;
        if (p->token != TK_LPAREN) return 1;
        advance(p);
        if (p->token != TK_NUMBER || !p->number || p->number > DB_PRECISION) {
            parse_fail(p, DB_RANGE, "DECIMAL precision must be between 1 and 38"); return 1;
        }
        column->precision = (unsigned char)p->number;
        advance(p);
        if (p->token == TK_COMMA) {
            advance(p);
            if (p->token != TK_NUMBER || p->number > column->precision) {
                parse_fail(p, DB_RANGE, "DECIMAL scale must be between zero and precision"); return 1;
            }
            column->scale = (unsigned char)p->number;
            advance(p);
        }
        expect(p, TK_RPAREN);
    } else return 0;
    return 1;
}

static int scalar_call(parser_t *p, db_expr_t *expr)
{
    static const struct { const char *name; db_op_t op; size_t lo, hi; } funcs[] = {
        { "gcd", OP_GCD, 2, 2 }, { "lcm", OP_LCM, 2, 2 },
        { "power", OP_POWER, 2, 2 }, { "pow", OP_POWER, 2, 2 },
        { "factorial", OP_FACTORIAL, 1, 1 },
        { "last_day", OP_LAST_DAY, 1, 1 }, { "days_in_month", OP_DAYS_IN_MONTH, 1, 1 },
        { "is_leap_year", OP_LEAP_YEAR, 1, 1 },
        { "concat", OP_CONCAT, 1, DB_NONE }, { "concat_ws", OP_CONCAT_WS, 2, DB_NONE },
        { "upper", OP_UPPER, 1, 1 }, { "lower", OP_LOWER, 1, 1 },
        { "repeat", OP_REPEAT, 2, 2 }, { "reverse", OP_REVERSE, 1, 1 },
        { "replace", OP_REPLACE, 3, 3 }, { "split_part", OP_SPLIT_PART, 3, 3 },
        { "lpad", OP_LPAD, 2, 3 }, { "rpad", OP_RPAD, 2, 3 },
        { "typeof", OP_TYPEOF, 1, 1 },
        { "hex", OP_HEX, 1, 1 }, { "unhex", OP_UNHEX, 1, 1 },
        { "make_date", OP_MAKE_DATE, 3, 3 }, { "make_time", OP_MAKE_TIME, 3, 4 },
        { "make_timestamp", OP_MAKE_TIMESTAMP, 2, 2 }, { "date_trunc", OP_DATE_TRUNC, 2, 2 },
        { "year", OP_YEAR, 1, 1 }, { "month", OP_MONTH, 1, 1 }, { "day", OP_DAY, 1, 1 },
        { "quarter", OP_QUARTER, 1, 1 }, { "dayofyear", OP_DOY, 1, 1 },
        { "hour", OP_HOUR, 1, 1 }, { "minute", OP_MINUTE, 1, 1 }, { "second", OP_SECOND, 1, 1 },
        { "if", OP_CASE, 3, 3 }, { "iif", OP_CASE, 3, 3 },
        { "ifnull", OP_COALESCE, 2, 2 }, { "nvl", OP_COALESCE, 2, 2 },
        { "length", OP_CHARS, 1, 1 }, { "substr", OP_SUBSTRING, 2, 3 },
        { "bitand", OP_BITAND, 2, 2 }, { "bitor", OP_BITOR, 2, 2 },
        { "bitxor", OP_BITXOR, 2, 2 }, { "bitnot", OP_BITNOT, 1, 1 },
        { "bit_count", OP_BIT_COUNT, 1, 1 },
        { "round", OP_ROUND, 1, 2 }, { "trunc", OP_TRUNC, 1, 2 },
        { "truncate", OP_TRUNC, 1, 2 }, { "floor", OP_FLOOR, 1, 1 },
        { "ceil", OP_CEIL, 1, 1 }, { "ceiling", OP_CEIL, 1, 1 },
        { "abs", OP_ABS, 1, 1 }, { "sign", OP_SIGN, 1, 1 }, { "mod", OP_MOD, 2, 2 },
        { "char_length", OP_CHARS, 1, 1 }, { "character_length", OP_CHARS, 1, 1 },
        { "octet_length", OP_OCTETS, 1, 1 }, { "bit_length", OP_BITS, 1, 1 },
        { "left", OP_LEFT, 2, 2 }, { "right", OP_RIGHT, 2, 2 },
        { "starts_with", OP_STARTS_WITH, 2, 2 }, { "ends_with", OP_ENDS_WITH, 2, 2 },
        { "ltrim", OP_LTRIM, 1, 1 }, { "rtrim", OP_RTRIM, 1, 1 },
        { "sqrt", OP_SQRT, 1, 1 }, { "cbrt", OP_CBRT, 1, 1 }, { "exp", OP_EXP, 1, 1 },
        { "ln", OP_LN, 1, 1 }, { "log10", OP_LOG10, 1, 1 }, { "log", OP_LOG, 1, 2 },
        { "sin", OP_SIN, 1, 1 }, { "cos", OP_COS, 1, 1 }, { "tan", OP_TAN, 1, 1 },
        { "cot", OP_COT, 1, 1 }, { "asin", OP_ASIN, 1, 1 }, { "acos", OP_ACOS, 1, 1 },
        { "atan", OP_ATAN, 1, 1 }, { "atan2", OP_ATAN2, 2, 2 },
        { "degrees", OP_DEGREES, 1, 1 }, { "radians", OP_RADIANS, 1, 1 },
        { "nullif", OP_NULLIF, 2, 2 }, { "coalesce", OP_COALESCE, 2, DB_NONE },
        { "greatest", OP_GREATEST, 2, DB_NONE }, { "least", OP_LEAST, 2, DB_NONE }
    };
    db_expr_t *tail;
    size_t i;
    if (!strcmp(expr->name,"timestampadd") || !strcmp(expr->name,"timestampdiff")) {
        db_time_unit_t unit;
        expr->op = !strcmp(expr->name,"timestampadd") ? OP_TIMESTAMPADD : OP_TIMESTAMPDIFF;
        advance(p);
        unit = db_time_unit(p->sql+p->start,p->end-p->start);
        if (p->token != TK_NAME || p->quoted || unit == UNIT_INVALID) {
            parse_fail(p,DB_SYNTAX,"expected a timestamp unit"); return 1;
        }
        expr->value.u.basic.integer = unit;
        advance(p);
        tail = NULL;
        expect(p,TK_COMMA);
        add_arg(expr,&tail,expression(p,0));
        expect(p,TK_COMMA);
        add_arg(expr,&tail,expression(p,0));
        expect(p,TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "pi")) {
        expr->op = OP_PI;
        advance(p);
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "extract")) {
        static const struct { const char *name; db_op_t op; } fields[] = {
            {"year",OP_YEAR}, {"month",OP_MONTH}, {"day",OP_DAY}, {"quarter",OP_QUARTER},
            {"doy",OP_DOY}, {"isodow",OP_ISODOW}, {"week",OP_WEEK}, {"isoyear",OP_ISOYEAR},
            {"hour",OP_HOUR}, {"minute",OP_MINUTE}, {"second",OP_SECOND},
            {"microsecond",OP_MICROSECOND}, {"microseconds",OP_MICROSECOND}
        };
        advance(p);
        for (i=0; i<sizeof(fields)/sizeof(fields[0]); i++) {
            if (take_keyword(p,fields[i].name)) break;
        }
        if (i == sizeof(fields)/sizeof(fields[0])) {
            parse_fail(p,DB_SYNTAX,"unknown EXTRACT field"); return 1;
        }
        expr->op = fields[i].op;
        expr->index = 1;
        expect_keyword(p,"from");
        expr->left = expression(p,0);
        expect(p,TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name,"overlay")) {
        expr->op=OP_OVERLAY;
        tail=NULL;
        advance(p);
        add_arg(expr,&tail,expression(p,0));
        expect_keyword(p,"placing");
        add_arg(expr,&tail,expression(p,0));
        expect_keyword(p,"from");
        add_arg(expr,&tail,expression(p,0));
        if (take_keyword(p,"for")) add_arg(expr,&tail,expression(p,0));
        expect(p,TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "trim")) {
        db_expr_t *first, *source;
        int direction;
        parser_t look;
        advance(p);
        expr->op = OP_TRIM;
        direction = 0;
        if (keyword(p, "leading") || keyword(p, "trailing") || keyword(p, "both")) {
            look = *p;
            advance(&look);
            if (look.token != TK_RPAREN) {
                direction = 1;
                if (keyword(p, "leading")) expr->op = OP_LTRIM;
                if (keyword(p, "trailing")) expr->op = OP_RTRIM;
                advance(p);
            }
        }
        first = keyword(p, "from") ? NULL : expression(p, 0);
        tail = NULL;
        if (take_keyword(p, "from")) {
            source = expression(p, 0);
            add_arg(expr, &tail, source);
            add_arg(expr, &tail, first);
        } else {
            if (direction) parse_fail(p, DB_SYNTAX, "expected FROM in TRIM");
            add_arg(expr, &tail, first);
        }
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "cast") || !strcmp(expr->name,"try_cast")) {
        db_column_t target;
        memset(&target,0,sizeof(target));
        expr->op = !strcmp(expr->name,"cast") ? OP_CAST : OP_TRY_CAST;
        expr->index = 1;
        advance(p);
        expr->left = expression(p,0);
        expect_keyword(p,"as");
        if (take_keyword(p,"text")) target.type = DB_TEXT;
        else if (take_keyword(p,"boolean") || take_keyword(p,"bool")) target.type = DB_BOOLEAN;
        else if (!scalar_target_type(p,&target)) parse_fail(p,DB_SYNTAX,"expected CAST target type");
        expr->value.type = target.type;
        expr->value.u.cast.precision = target.precision;
        expr->value.u.cast.scale = target.scale;
        expr->value.u.cast.smallint = (unsigned char)target.smallint;
        expect(p,TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "substring") || !strcmp(expr->name, "position")) {
        expr->op = !strcmp(expr->name, "position") ? OP_POSITION : OP_SUBSTRING;
        tail = NULL;
        advance(p);
        if (expr->op == OP_POSITION) {
            /* Stop before the IN separator at comparison precedence. */
            add_arg(expr, &tail, expression(p, 41));
            expect_keyword(p, "in");
            add_arg(expr, &tail, expression(p, 0));
        } else {
            add_arg(expr, &tail, expression(p, 0));
            if (p->token == TK_COMMA) {
                advance(p);
                add_arg(expr, &tail, expression(p, 0));
                if (p->token == TK_COMMA) {
                    advance(p);
                    add_arg(expr, &tail, expression(p, 0));
                }
            } else {
                if (keyword(p, "for")) {
                    db_expr_t *first;
                    first = node(p, OP_LITERAL, p->start);
                    if (first) { first->value.type = DB_INTEGER; first->value.u.basic.integer = 1; }
                    add_arg(expr, &tail, first);
                } else {
                    expect_keyword(p, "from");
                    add_arg(expr, &tail, expression(p, 0));
                }
                if (take_keyword(p, "for")) add_arg(expr, &tail, expression(p, 0));
            }
        }
        expect(p, TK_RPAREN);
        return 1;
    }
    for (i = 0; i < sizeof(funcs)/sizeof(funcs[0]); i++) {
        if (strcmp(expr->name, funcs[i].name)) continue;
        expr->op = funcs[i].op;
        tail = NULL;
        arg_list(p, expr, &tail);
        if (expr->index < funcs[i].lo || expr->index > funcs[i].hi)
            parse_fail(p, DB_SYNTAX, "wrong scalar function argument count");
        return 1;
    }
    return 0;
}

/* PARTITION BY and window ORDER BY lists. */
static db_window_key_t *window_keys(parser_t *p, int ordered)
{
    db_window_key_t *head, **tail, *key;
    size_t count;
    head = NULL;
    tail = &head;
    count = 0;
    while (p->status == DB_OK) {
        if (++count > DB_MAX_COLUMNS) {
            parse_fail(p, DB_LIMIT, "too many window keys"); return NULL;
        }
        key = (db_window_key_t *)db_arena_alloc(p->stmt, sizeof(*key));
        if (!key) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        key->expr = expression(p, 0);
        if (ordered) {
            key->descending = take_keyword(p, "desc");
            if (!key->descending) take_keyword(p, "asc");
            key->nulls_first = !key->descending;
            if (take_keyword(p, "nulls")) {
                key->nulls_first = take_keyword(p, "first");
                if (!key->nulls_first) expect_keyword(p, "last");
            }
        } else key->nulls_first = 1;
        *tail = key;
        tail = &key->next;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    return head;
}

static void frame_bound(parser_t *p, db_frame_bound_t *bound, db_expr_t **offset)
{
    if (take_keyword(p, "unbounded")) {
        if (take_keyword(p, "preceding")) *bound = BOUND_UNBOUNDED_PRECEDING;
        else { expect_keyword(p, "following"); *bound = BOUND_UNBOUNDED_FOLLOWING; }
    } else if (take_keyword(p, "current")) {
        expect_keyword(p, "row");
        *bound = BOUND_CURRENT_ROW;
    } else {
        *offset = expression(p, 0);
        if (take_keyword(p, "preceding")) *bound = BOUND_PRECEDING;
        else { expect_keyword(p, "following"); *bound = BOUND_FOLLOWING; }
    }
}

/* The opening parenthesis has been consumed. */
static db_window_def_t *window_spec(parser_t *p)
{
    db_window_def_t *def;
    if (p->status != DB_OK) return NULL;
    def = (db_window_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    def->offset = p->start;
    if (p->token == TK_NAME && !keyword(p, "partition") && !keyword(p, "order") &&
        !keyword(p, "rows") && !keyword(p, "range") && !keyword(p, "groups"))
        def->base = identifier(p);
    if (take_keyword(p, "partition")) {
        expect_keyword(p, "by");
        def->partition = window_keys(p, 0);
    }
    if (take_keyword(p, "order")) {
        expect_keyword(p, "by");
        def->order = window_keys(p, 1);
    }
    if (keyword(p, "rows") || keyword(p, "range") || keyword(p, "groups")) {
        def->mode = keyword(p, "rows") ? FRAME_ROWS : keyword(p, "range") ? FRAME_RANGE : FRAME_GROUPS;
        advance(p);
        if (take_keyword(p, "between")) {
            frame_bound(p, &def->start, &def->start_offset);
            expect_keyword(p, "and");
            frame_bound(p, &def->end, &def->end_offset);
        } else {
            frame_bound(p, &def->start, &def->start_offset);
            def->end = BOUND_CURRENT_ROW;
        }
        if (take_keyword(p, "exclude")) {
            if (take_keyword(p, "current")) {
                expect_keyword(p, "row");
                def->exclude = EXCLUDE_CURRENT_ROW;
            } else if (take_keyword(p, "group")) def->exclude = EXCLUDE_GROUP;
            else if (take_keyword(p, "ties")) def->exclude = EXCLUDE_TIES;
            else {
                expect_keyword(p, "no");
                expect_keyword(p, "others");
            }
        }
        if (p->status != DB_OK) return NULL;
        if (def->start == BOUND_UNBOUNDED_FOLLOWING)
            parse_fail(p, DB_SYNTAX, "frame start cannot be UNBOUNDED FOLLOWING");
        else if (def->end == BOUND_UNBOUNDED_PRECEDING)
            parse_fail(p, DB_SYNTAX, "frame end cannot be UNBOUNDED PRECEDING");
        else if (def->start == BOUND_CURRENT_ROW && def->end == BOUND_PRECEDING)
            parse_fail(p, DB_SYNTAX, "frame starting from current row cannot have preceding rows");
        else if (def->start == BOUND_FOLLOWING &&
                 (def->end == BOUND_PRECEDING || def->end == BOUND_CURRENT_ROW))
            parse_fail(p, DB_SYNTAX, "frame starting from following row cannot have preceding rows");
    }
    expect(p, TK_RPAREN);
    return p->status == DB_OK ? def : NULL;
}

/* A call followed by OVER becomes a window call. The function name selects
 * its kind at compile time. IGNORE NULLS reuses the DISTINCT flag. */
static void over_clause(parser_t *p, db_expr_t *expr)
{
    db_window_def_t *def;
    if (expr->distinct) {
        parse_fail(p, DB_SYNTAX, "DISTINCT is not supported for window functions"); return;
    }
    if (keyword(p, "ignore") || keyword(p, "respect")) {
        expr->distinct = keyword(p, "ignore");
        advance(p);
        expect_keyword(p, "nulls");
    }
    expect_keyword(p, "over");
    if (p->status != DB_OK) return;
    if (p->token == TK_LPAREN) {
        advance(p);
        def = window_spec(p);
    } else {
        def = (db_window_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
        if (!def) { p->status = db_alloc_error(p->stmt->db); return; }
        def->offset = p->start;
        def->reference = 1;
        def->base = identifier(p);
    }
    if (p->status != DB_OK) return;
    if (expr->op == OP_AGG) expr->index = expr->left ? 1 : 0;
    expr->op = OP_WINDOW;
    expr->value.u.window_def = def;
}

static int window_call(parser_t *p, db_expr_t *expr)
{
    db_window_fn_t fn;
    size_t lo, hi;
    db_expr_t *tail;
    if (!db_window_function(expr->name, &fn, &lo, &hi)) return 0;
    tail = NULL;
    expect(p, TK_LPAREN);
    if (p->token != TK_RPAREN) {
        while (p->status == DB_OK) {
            add_arg(expr, &tail, expression(p, 0));
            if (p->status != DB_OK || p->token != TK_COMMA) break;
            advance(p);
        }
    }
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return 1;
    if (expr->index < lo || expr->index > hi) {
        parse_fail(p, DB_SYNTAX, "wrong window function argument count"); return 1;
    }
    if (fn == WIN_NTH_VALUE && take_keyword(p, "from")) {
        if (!take_keyword(p, "first")) {
            expect_keyword(p, "last");
            if (p->status == DB_OK) parse_fail(p, DB_SYNTAX, "NTH_VALUE FROM LAST is unsupported");
            return 1;
        }
    }
    if (!keyword(p, "over") && !keyword(p, "ignore") && !keyword(p, "respect")) {
        parse_fail(p, DB_SYNTAX, "window function requires an OVER clause"); return 1;
    }
    over_clause(p, expr);
    return 1;
}

static void window_clause(parser_t *p)
{
    db_window_def_t *def, *other, **tail;
    char *name;
    tail = &p->stmt->window_defs;
    while (*tail) tail = &(*tail)->next;
    while (p->status == DB_OK) {
        name = identifier(p);
        if (!name) return;
        for (other = p->stmt->window_defs; other; other = other->next)
            if (!strcmp(other->name, name)) {
                parse_fail(p, DB_CONSTRAINT, "duplicate window name"); return;
            }
        expect_keyword(p, "as");
        expect(p, TK_LPAREN);
        def = window_spec(p);
        if (!def) return;
        def->name = name;
        *tail = def;
        tail = &def->next;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
}

static void case_expr(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail;
    tail = NULL;
    expr->op = OP_CASE;
    if (!keyword(p, "when")) {
        expr->op = OP_SIMPLE_CASE;
        add_arg(expr, &tail, expression(p, 0));
    }
    expect_keyword(p, "when");
    do {
        add_arg(expr, &tail, expression(p, 0));
        expect_keyword(p, "then");
        add_arg(expr, &tail, expression(p, 0));
    } while (p->status == DB_OK && take_keyword(p, "when"));
    if (take_keyword(p, "else")) add_arg(expr, &tail, expression(p, 0));
    else add_arg(expr, &tail, node(p, OP_LITERAL, p->start));
    expect_keyword(p, "end");
}

static void tuple_operand(parser_t *p, db_expr_t *expr, db_expr_t **tail, size_t width)
{
    size_t before;
    before = expr->index;
    take_keyword(p, "row");
    arg_list(p, expr, tail);
    if (p->status == DB_OK && expr->index - before != width)
        parse_fail(p, DB_TYPE, "row comparison widths differ");
}

/* The caller consumed the opening parenthesis and optional VALUES keyword.
 * Keep tuple components adjacent so the evaluator computes the left side once. */
static void tuple_list(parser_t *p, db_expr_t *expr, db_expr_t **tail,
                       size_t width, db_op_t cmp, db_op_t quantifier)
{
    expr->op = quantifier;
    expr->value.u.row_test.width = width;
    expr->value.u.row_test.comparison = cmp;
    do {
        tuple_operand(p, expr, tail, width);
        if (p->status != DB_OK) return;
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    expect(p, TK_RPAREN);
}

static db_expr_t *row_compare(parser_t *p, db_expr_t *first, size_t offset)
{
    db_expr_t *expr,*tail;
    db_op_t cmp;
    size_t width;
    expr=node(p,OP_ROW_COMPARE,offset);
    if (!expr) return NULL;
    tail=NULL;
    add_arg(expr,&tail,first);
    while (p->status==DB_OK && p->token==TK_COMMA) {
        advance(p);
        add_arg(expr,&tail,expression(p,0));
    }
    expect(p,TK_RPAREN);
    if (p->status!=DB_OK) return NULL;
    width=expr->index;
    if (keyword(p, "in") || keyword(p, "not") || keyword(p, "between")) {
        db_expr_t *negation;
        int negative;
        negative = take_keyword(p, "not");
        if (take_keyword(p, "between")) {
            expr->op = take_keyword(p, "symmetric") ? OP_ROW_BETWEEN_SYMMETRIC : OP_ROW_BETWEEN;
            if (expr->op == OP_ROW_BETWEEN) take_keyword(p, "asymmetric");
            expr->value.u.row_test.width = width;
            tuple_operand(p, expr, &tail, width);
            expect_keyword(p, "and");
            tuple_operand(p, expr, &tail, width);
        } else {
            expect_keyword(p, "in");
            expect(p, TK_LPAREN);
            take_keyword(p, "values");
            tuple_list(p, expr, &tail, width, OP_EQ, OP_ROW_ANY);
        }
        if (p->status != DB_OK) return NULL;
        if (!negative) return expr;
        negation = node(p, OP_NOT, offset);
        if (negation) negation->left = expr;
        return negation;
    }
    if (take_keyword(p,"is")) {
        cmp=take_keyword(p,"not") ? OP_NOT_DISTINCT : OP_DISTINCT;
        expect_keyword(p,"distinct");
        expect_keyword(p,"from");
    } else {
        switch (p->token) {
        case TK_EQ: cmp=OP_EQ; break;
        case TK_NE: cmp=OP_NE; break;
        case TK_LT: cmp=OP_LT; break;
        case TK_LE: cmp=OP_LE; break;
        case TK_GT: cmp=OP_GT; break;
        case TK_GE: cmp=OP_GE; break;
        default: parse_fail(p,DB_SYNTAX,"expected row comparison"); return NULL;
        }
        advance(p);
    }
    if (keyword(p, "any") || keyword(p, "some") || keyword(p, "all")) {
        db_op_t quantifier;
        quantifier = keyword(p, "all") ? OP_ROW_ALL : OP_ROW_ANY;
        advance(p);
        expect(p, TK_LPAREN);
        expect_keyword(p, "values");
        tuple_list(p, expr, &tail, width, cmp, quantifier);
        return expr;
    }
    expr->value.u.basic.integer=cmp;
    tuple_operand(p, expr, &tail, width);
    return expr;
}

static int starts_query(const parser_t *p)
{
    return keyword(p, "select") || keyword(p, "table") || keyword(p, "with");
}

/* Distinguish SELECT * EXCEPT (column, ...) from a set difference. */
static int except_query(const parser_t *p)
{
    parser_t look;
    look = *p;
    advance(&look);
    if (keyword(&look, "all") || keyword(&look, "distinct")) return 1;
    while (look.status == DB_OK && look.token == TK_LPAREN) advance(&look);
    return starts_query(&look) || keyword(&look, "values");
}

/* Only compound queries need a wrapper statement. Ignore operators inside
 * nested queries, strings, comments and quoted identifiers. */
static int has_set_operator(const parser_t *p)
{
    parser_t look;
    int depth, star;
    look = *p;
    depth = star = 0;
    while (look.status == DB_OK && look.token != TK_END && look.token != TK_SEMI) {
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN) {
            if (!depth) break;
            depth--;
        } else if (!depth && (keyword(&look, "union") || keyword(&look, "intersect") ||
                   (keyword(&look, "except") && (!star || except_query(&look))))) return 1;
        star = look.token == TK_STAR;
        advance(&look);
    }
    return 0;
}

static db_expr_t *subquery(parser_t *p, db_source_kind_t kind, db_expr_t *arg,
                           db_op_t comparison, size_t offset);

static db_expr_t *prefix(parser_t *p)
{
    db_expr_t *expr;
    db_expr_t *child;
    db_op_t op;
    size_t offset;
    db_parameter_t parameter;
    int quoted;
    offset = p->start;
    if (p->token == TK_MINUS || p->token == TK_PLUS || keyword(p, "not")) {
        op = p->token == TK_MINUS ? OP_NEG : p->token == TK_PLUS ? OP_POS : OP_NOT;
        advance(p);
        if (op == OP_NEG && p->token == TK_WIDE) {
            expr = node(p, OP_LITERAL, offset);
            if (!expr) return NULL;
            if (p->number == 2147483648UL) {
                expr->value.type = DB_INTEGER;
                expr->value.u.basic.integer = DB_INTEGER_MIN;
            } else p->status = db_parse_number(p->stmt->db, p->sql+p->start,
                       p->end-p->start, 1, DB_BIGINT, offset, &expr->value);
            advance(p);
            return expr;
        }
        child = expression(p, op == OP_NOT ? 30 : 70);
        expr = node(p, op, offset);
        if (expr != NULL) expr->left = child;
        return expr;
    }
    if (keyword(p, "exists")) {
        parser_t next;
        next = *p;
        advance(&next);
        if (next.token == TK_LPAREN) {
            *p = next;
            advance(p);
            return subquery(p, SOURCE_EXISTS, NULL, OP_EQ, offset);
        }
    }
    if (p->token == TK_LPAREN) {
        advance(p);
        if (starts_query(p) || keyword(p, "values"))
            return subquery(p, SOURCE_SCALAR, NULL, OP_EQ, offset);
        expr = expression(p, 0);
        if (p->status==DB_OK && p->token==TK_COMMA) return row_compare(p,expr,offset);
        expect(p, TK_RPAREN);
        return expr;
    }
    expr = node(p, OP_LITERAL, offset);
    if (expr == NULL) return NULL;
    if (p->token == TK_STAR) {
        expr->op = OP_STAR;
        advance(p);
    } else if (p->token == TK_NUMBER) {
        if (p->number > (unsigned long)DB_INTEGER_MAX) {
            parse_fail(p, DB_RANGE, "INTEGER literal out of range"); return NULL;
        }
        expr->value.type = DB_INTEGER;
        expr->value.u.basic.integer = (long)p->number;
        advance(p);
    } else if (p->token == TK_WIDE || p->token == TK_DECIMAL) {
        p->status = db_parse_number(p->stmt->db, p->sql+p->start, p->end-p->start, 0,
            p->token == TK_WIDE ? DB_BIGINT : DB_DECIMAL, offset, &expr->value);
        advance(p);
    } else if (p->token == TK_FLOAT) {
        p->status = db_parse_double(p->stmt->db, p->sql+p->start, p->end-p->start, offset, &expr->value);
        advance(p);
    } else if (p->token == TK_STRING) {
        expr->value.type = DB_TEXT;
        expr->value.u.basic.text.data = token_text(p, &expr->value.u.basic.text.size);
        advance(p);
    } else if (temporal_literal(p,&expr->value)) {
        return expr;
    } else if (clock_keyword(p) != DB_NULL) {
        expr->op = OP_CLOCK;
        expr->value.type = clock_keyword(p);
        p->stmt->uses_clock = 1;
        advance(p);
    } else if (take_keyword(p, "case")) {
        case_expr(p, expr);
    } else if (take_keyword(p, "null")) {
        expr->value.type = DB_NULL;
    } else if (keyword(p, "true") || keyword(p, "false")) {
        expr->value.type = DB_BOOLEAN;
        expr->value.u.basic.integer = keyword(p, "true");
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
        quoted = p->quoted;
        expr->op = OP_COLUMN;
        expr->name = identifier(p);
        if (p->status != DB_OK) return NULL;
        if (p->token == TK_DOT) {
            advance(p);
            expr->qualifier = expr->name;
            if (p->token == TK_STAR) {
                expr->op = OP_STAR;
                expr->name = NULL;
                advance(p);
            } else expr->name = identifier(p);
        } else if (p->token == TK_LPAREN && !quoted) {
            if (!strcmp(expr->name, "row")) {
                advance(p);
                child = expression(p, 0);
                if (p->status != DB_OK) return NULL;
                return row_compare(p, child, offset);
            }
            if (!strcmp(expr->name, "row_id")) {
                expr->op = OP_ROW_ID;
                advance(p);
                if (p->token != TK_RPAREN) expr->qualifier = identifier(p);
                expect(p, TK_RPAREN);
                return expr;
            }
            if (scalar_call(p, expr)) return expr;
            if (window_call(p, expr)) return p->status == DB_OK ? expr : NULL;
            expr->op = OP_AGG;
            if (strcmp(expr->name, "count") == 0) expr->aggregate = AGG_COUNT;
            else if (!strcmp(expr->name,"count_if")) expr->aggregate = AGG_COUNT_IF;
            else if (!strcmp(expr->name, "avg")) expr->aggregate = AGG_AVG;
            else if (strcmp(expr->name, "sum") == 0) expr->aggregate = AGG_SUM;
            else if (strcmp(expr->name, "min") == 0 || !strcmp(expr->name, "any_value"))
                expr->aggregate = AGG_MIN;
            else if (strcmp(expr->name, "max") == 0) expr->aggregate = AGG_MAX;
            else if (!strcmp(expr->name, "every") || !strcmp(expr->name, "bool_and"))
                expr->aggregate = AGG_EVERY;
            else if (!strcmp(expr->name, "bit_and")) expr->aggregate = AGG_BIT_AND;
            else if (!strcmp(expr->name, "bit_or")) expr->aggregate = AGG_BIT_OR;
            else if (!strcmp(expr->name, "bit_xor")) expr->aggregate = AGG_BIT_XOR;
            else if (!strcmp(expr->name, "bool_or") || !strcmp(expr->name, "any") ||
                     !strcmp(expr->name, "some")) expr->aggregate = AGG_BOOL_OR;
            else if (!strcmp(expr->name, "var_pop")) expr->aggregate = AGG_VAR_POP;
            else if (!strcmp(expr->name, "var_samp") || !strcmp(expr->name, "variance"))
                expr->aggregate = AGG_VAR_SAMP;
            else if (!strcmp(expr->name, "stddev_pop")) expr->aggregate = AGG_STDDEV_POP;
            else if (!strcmp(expr->name, "stddev_samp") || !strcmp(expr->name, "stddev"))
                expr->aggregate = AGG_STDDEV_SAMP;
            else { parse_fail(p, DB_SYNTAX, "unknown SQL function"); return NULL; }
            advance(p);
            if (expr->aggregate == AGG_COUNT && p->token == TK_STAR) advance(p);
            else {
                expr->distinct = take_keyword(p, "distinct");
                if (!expr->distinct) take_keyword(p, "all");
                expr->left = expression(p, 0);
            }
            expect(p, TK_RPAREN);
            if (take_filter_clause(p)) {
                expect_keyword(p, "where");
                expr->right = expression(p, 0);
                expect(p, TK_RPAREN);
            }
            if (p->status == DB_OK && keyword(p, "over")) over_clause(p, expr);
        }
    } else parse_fail(p, DB_SYNTAX, "expected expression");
    return expr;
}

static int infix(parser_t *p, db_op_t *op)
{
    switch (p->token) {
    case TK_PIPE: *op = OP_PIPE; return 45;
    case TK_PLUS: *op = OP_ADD; return 50;
    case TK_MINUS: *op = OP_SUB; return 50;
    case TK_STAR: *op = OP_MUL; return 60;
    case TK_PERCENT: *op = OP_REM; return 60;
    case TK_SLASH: *op = OP_DIV; return 60;
    case TK_EQ: *op = OP_EQ; return 40;
    case TK_NE: *op = OP_NE; return 40;
    case TK_LT: *op = OP_LT; return 40;
    case TK_LE: *op = OP_LE; return 40;
    case TK_GT: *op = OP_GT; return 40;
    case TK_GE: *op = OP_GE; return 40;
    default: break;
    }
    if (keyword(p, "between")) { *op = OP_BETWEEN; return 40; }
    if (keyword(p, "in")) { *op = OP_IN; return 40; }
    if (keyword(p,"ilike")) { *op = OP_ILIKE; return 40; }
    if (keyword(p, "like")) { *op = OP_LIKE; return 40; }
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
    int precedence, negative;
    parser_t look;
    db_expr_t *tail;
    size_t offset;
    if (p->status != DB_OK) return NULL;
    if (p->depth >= p->stmt->db->config.max_expression_depth) {
        parse_fail(p, DB_LIMIT, "expression nesting limit exceeded"); return NULL;
    }
    p->depth++;
    left = prefix(p);
    while (p->status == DB_OK) {
        negative = 0;
        if (keyword(p, "not")) {
            look = *p;
            advance(&look);
            if (!keyword(&look, "in") && !keyword(&look, "between") && !keyword(&look, "like") && !keyword(&look,"ilike"))
                break;
            if (minimum > 40) break;
            negative = 1;
            *p = look;
        }
        precedence = infix(p, &op);
        if (precedence < minimum) break;
        offset = p->start;
        advance(p);
        right = NULL;
        if (op >= OP_EQ && op <= OP_GE && (keyword(p,"any") || keyword(p,"some") || keyword(p,"all"))) {
            int all;
            all = keyword(p,"all");
            look = *p;
            advance(&look);
            if (look.token == TK_LPAREN) {
                advance(&look);
                if (starts_query(&look) || (keyword(&look, "values") && has_set_operator(&look))) {
                    *p = look;
                    left = subquery(p, all ? SOURCE_ALL : SOURCE_ANY, left, op, offset);
                    continue;
                }
                if (take_keyword(&look,"values")) {
                    *p = look;
                    parent = node(p,all ? OP_ALL_VALUES : OP_ANY_VALUES,offset);
                    if (!parent) break;
                    parent->value.u.basic.integer = op;
                    tail = NULL;
                    add_arg(parent,&tail,left);
                    do {
                        expect(p,TK_LPAREN);
                        add_arg(parent,&tail,expression(p,0));
                        expect(p,TK_RPAREN);
                        if (p->status != DB_OK || p->token != TK_COMMA) break;
                        advance(p);
                    } while (p->status == DB_OK);
                    expect(p,TK_RPAREN);
                    left = parent;
                    continue;
                }
            }
        }
        if (op == OP_IN || op == OP_BETWEEN || op == OP_LIKE || op == OP_ILIKE) {
            if (op == OP_BETWEEN) {
                if (take_keyword(p,"symmetric")) op = OP_BETWEEN_SYMMETRIC;
                else take_keyword(p,"asymmetric");
            }
            parent = node(p, op, offset);
            if (!parent) break;
            tail = NULL;
            add_arg(parent, &tail, left);
            if (op == OP_IN) {
                look = *p;
                if (look.token == TK_LPAREN) advance(&look);
                if (p->token == TK_LPAREN && (starts_query(&look) ||
                    (keyword(&look, "values") && has_set_operator(&look)))) {
                    *p = look;
                    parent = subquery(p, SOURCE_ANY, left, OP_EQ, offset);
                    if (!parent) break;
                } else if (p->token == TK_LPAREN && take_keyword(&look, "values") && look.token == TK_LPAREN) {
                    *p = look;
                    do {
                        expect(p, TK_LPAREN);
                        add_arg(parent, &tail, expression(p, 0));
                        expect(p, TK_RPAREN);
                        if (p->status != DB_OK || p->token != TK_COMMA) break;
                        advance(p);
                    } while (p->status == DB_OK);
                    expect(p, TK_RPAREN);
                } else arg_list(p, parent, &tail);
            } else {
                add_arg(parent, &tail, expression(p, precedence + 1));
                if (op == OP_BETWEEN || op == OP_BETWEEN_SYMMETRIC) {
                    expect_keyword(p, "and");
                    add_arg(parent, &tail, expression(p, precedence + 1));
                } else if (take_keyword(p, "escape"))
                    add_arg(parent, &tail, expression(p, precedence + 1));
            }
            left = parent;
            if (negative) {
                parent = node(p, OP_NOT, offset);
                if (!parent) break;
                parent->left = left;
                left = parent;
            }
            continue;
        }
        if (op == OP_PIPE) {
            parent = node(p,op,offset);
            if (!parent) break;
            tail = NULL;
            add_arg(parent,&tail,left);
            add_arg(parent,&tail,expression(p,precedence+1));
            left = parent;
            continue;
        }
        if (op == OP_IS_NULL) {
            int negated;
            negated = take_keyword(p, "not");
            if (take_keyword(p, "distinct")) {
                expect_keyword(p, "from");
                op = negated ? OP_NOT_DISTINCT : OP_DISTINCT;
                right = expression(p, precedence + 1);
            } else if (take_keyword(p, "true")) op = negated ? OP_IS_NOT_TRUE : OP_IS_TRUE;
            else if (take_keyword(p, "false")) op = negated ? OP_IS_NOT_FALSE : OP_IS_FALSE;
            else if (take_keyword(p, "unknown")) op = negated ? OP_IS_NOT_UNKNOWN : OP_IS_UNKNOWN;
            else {
                expect_keyword(p, "null");
                op = negated ? OP_IS_NOT_NULL : OP_IS_NULL;
            }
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

static void column_default(parser_t *p, db_column_t *column)
{
    db_expr_t *literal;
    db_value_t *value;
    int negative, signed_literal;
    if (column->has_default) { parse_fail(p, DB_SYNTAX, "duplicate DEFAULT clause"); return; }
    column->has_default = 1;
    value = &column->default_value;
    negative = p->token == TK_MINUS;
    signed_literal = negative || p->token == TK_PLUS;
    if (signed_literal) advance(p);
    if (p->token == TK_WIDE || p->token == TK_DECIMAL || p->token == TK_NUMBER || p->token == TK_FLOAT) {
        if (p->token == TK_NUMBER) {
            value->type = DB_INTEGER;
            value->u.basic.integer = negative ? -(long)p->number : (long)p->number;
        } else if (p->token == TK_FLOAT) {
            p->status = db_parse_double(p->stmt->db, p->sql + p->start, p->end - p->start, p->start, value);
            if (p->status == DB_OK && negative && value->u.real != 0.0) value->u.real = -value->u.real;
        } else {
            p->status = db_parse_number(p->stmt->db, p->sql + p->start, p->end - p->start,
                negative, p->token == TK_WIDE ? DB_BIGINT : DB_DECIMAL, p->start, value);
        }
        advance(p);
    } else if (!signed_literal && clock_keyword(p) != DB_NULL) {
        if (column->type != clock_keyword(p)) {
            parse_fail(p,DB_TYPE,"current time default must match column type"); return;
        }
        column->clock_default = 1;
        advance(p);
    } else if (!signed_literal && temporal_literal(p,value)) {
        return;
    } else if (!signed_literal && (p->token == TK_STRING || keyword(p,"true") ||
               keyword(p,"false") || keyword(p,"null"))) {
        literal = prefix(p);
        if (literal) *value = literal->value;
    } else parse_fail(p, DB_SYNTAX, "expected literal column default");
}

static void read_query(parser_t *p);
static void query_head(parser_t *p);

/* Keep query bindings, cursor state and plans on a separate statement. */
static void nested_query(parser_t *p, db_stmt_t **out, int arm)
{
    db_stmt_t *outer;
    if (p->status != DB_OK) return;
    outer = p->stmt;
    if (p->query_depth >= 32 || ++p->queries > 64) {
        parse_fail(p, DB_LIMIT, "too many nested queries"); return;
    }
    p->status = db_statement_new(outer->db, out);
    if (p->status != DB_OK) return;
    (*out)->correlated_scope = p->correlate;
    p->correlate = 0;
    p->query_depth++;
    p->stmt = *out;
    if (arm) query_head(p);
    else read_query(p);
    if (p->status == DB_OK) p->status = db_compile(p->stmt);
    p->stmt = outer;
    p->query_depth--;
}

static void query_source(parser_t *p)
{
    nested_query(p, &p->stmt->insert_source, 0);
    p->stmt->insert_width = db_column_count(p->stmt->insert_source);
}

static void add_column(parser_t *p, db_column_t *column)
{
    size_t i;
    db_column_t *previous;
    if (p->status != DB_OK) return;
    if (ds_vec_size(&p->stmt->columns) == DB_MAX_COLUMNS) {
        parse_fail(p, DB_LIMIT, "column limit exceeded"); return;
    }
    for (i = 0; i < ds_vec_size(&p->stmt->columns); i++) {
        previous = (db_column_t *)ds_vec_at(&p->stmt->columns, i);
        if (!strcmp(previous->name, column->name)) {
            parse_fail(p, DB_CONSTRAINT, "duplicate column name"); return;
        }
    }
    if (ds_vec_push(&p->stmt->columns, column) != DS_OK)
        p->status = db_alloc_error(p->stmt->db);
}

static void create_as(parser_t *p, int names)
{
    db_column_t column;
    db_projection_t *projection;
    size_t i;
    int wrapped;
    memset(&column, 0, sizeof(column));
    if (names) {
        while (p->status == DB_OK) {
            column.name = identifier(p);
            add_column(p, &column);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    }
    expect_keyword(p, "as");
    wrapped = p->token == TK_LPAREN && !has_set_operator(p);
    if (wrapped) advance(p);
    query_source(p);
    if (p->status != DB_OK) return;
    if (wrapped) expect(p, TK_RPAREN);
    if (take_keyword(p, "with")) {
        p->stmt->no_data = take_keyword(p, "no");
        expect_keyword(p, "data");
    }
    if (names && ds_vec_size(&p->stmt->columns) != p->stmt->insert_width)
        parse_fail(p, DB_TYPE, "CREATE TABLE AS column count differs from query");
    if (!names) for (i = 0; i < p->stmt->insert_width && p->status == DB_OK; i++) {
        projection = (db_projection_t *)ds_vec_at(&p->stmt->insert_source->projections, i);
        column.name = projection->name;
        add_column(p, &column);
    }
}

/* Keep the source of the parenthesized expression. Writes reparse it
 * against their own row layout; plan.c validates it at CREATE. */
static void check_constraint(parser_t *p, char *name, const char *column)
{
    db_check_def_t def;
    size_t begin, end;
    memset(&def, 0, sizeof(def));
    def.name = name;
    def.column = column;
    def.offset = p->start;
    expect(p, TK_LPAREN);
    begin = p->start;
    def.expr = expression(p, 0);
    end = p->start;
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
    if (ds_vec_size(&p->stmt->check_defs) == DB_MAX_CHECKS) {
        parse_fail(p, DB_LIMIT, "too many CHECK constraints"); return;
    }
    def.text = db_arena_copy(p->stmt, p->sql + begin, end - begin);
    if (!def.text || ds_vec_push(&p->stmt->check_defs, &def) != DS_OK)
        p->status = db_alloc_error(p->stmt->db);
}

static void create_table(parser_t *p)
{
    db_column_t column;
    db_column_t *previous;
    size_t i;
    int primary;
    char *primary_column, *constraint;
    parser_t look;
    primary_column = NULL;
    p->stmt->kind = ST_CREATE;
    expect_keyword(p, "table");
    if (keyword(p, "if")) {
        look = *p;
        advance(&look);
        if (keyword(&look, "not")) {
            *p = look;
            advance(p);
            expect_keyword(p, "exists");
            p->stmt->if_not_exists = 1;
        }
    }
    p->stmt->table_name = relation_name(p, NULL);
    if (keyword(p, "as")) { create_as(p, 0); return; }
    expect(p, TK_LPAREN);
    if (p->status == DB_OK && p->token == TK_NAME) {
        look = *p;
        advance(&look);
        if (look.token == TK_COMMA || look.token == TK_RPAREN) {
            create_as(p, 1); return;
        }
    }
    primary = 0;
    while (p->status == DB_OK) {
        constraint = NULL;
        if (take_keyword(p, "constraint")) constraint = identifier(p);
        if (take_keyword(p, "check")) {
            check_constraint(p, constraint, NULL);
            if (p->token != TK_COMMA) break;
            advance(p);
            continue;
        }
        if (keyword(p, "primary")) {
            look = *p;
            advance(&look);
            if (take_keyword(&look, "key")) {
                *p = look;
                if (primary) { parse_fail(p, DB_CONSTRAINT, "multiple primary keys"); return; }
                primary = 1;
                expect(p, TK_LPAREN);
                primary_column = identifier(p);
                expect(p, TK_RPAREN);
                if (p->token != TK_COMMA) break;
                advance(p);
                continue;
            }
        }
        if (constraint) { parse_fail(p, DB_SYNTAX, "expected CHECK or PRIMARY KEY"); return; }
        memset(&column, 0, sizeof(column));
        column.name = identifier(p);
        if (scalar_target_type(p, &column)) { /* Parsed the scalar declaration. */ }
        else if (take_keyword(p, "text")) column.type = DB_TEXT;
        else if (keyword(p, "varchar") || keyword(p, "character") || keyword(p, "char")) {
            if (!take_keyword(p, "varchar")) {
                advance(p);
                column.fixed_char = !take_keyword(p, "varying");
            }
            column.type = DB_TEXT;
            column.char_limit = column.fixed_char ? 1 : -1;
            if (p->token == TK_LPAREN) {
                advance(p);
                if (p->token != TK_NUMBER || !p->number || p->number > (unsigned long)DB_INTEGER_MAX) {
                    parse_fail(p, DB_RANGE, "character width must be between 1 and 2147483647");
                    return;
                }
                column.char_limit = (long)p->number;
                advance(p);
                expect(p, TK_RPAREN);
            }
        }
        else if (take_keyword(p, "boolean")) column.type = DB_BOOLEAN;
        else parse_fail(p, DB_SYNTAX, "unknown column type");
        while (p->status == DB_OK) {
            constraint = NULL;
            if (take_keyword(p, "constraint")) constraint = identifier(p);
            if (take_keyword(p, "default")) column_default(p, &column);
            else if (take_keyword(p, "check")) check_constraint(p, constraint, column.name);
            else if (take_keyword(p, "null")) {
                if (column.not_null) parse_fail(p, DB_SYNTAX, "conflicting NULL and NOT NULL");
            } else if (take_keyword(p, "not")) {
                expect_keyword(p, "null"); column.not_null = 1;
            } else if (take_keyword(p, "primary")) {
                expect_keyword(p, "key");
                if (primary || (column.type != DB_INTEGER && column.type != DB_BIGINT))
                    parse_fail(p, DB_CONSTRAINT, "one INTEGER primary key is supported");
                column.primary = column.not_null = primary = 1;
            } else {
                if (constraint) parse_fail(p, DB_SYNTAX, "expected a column constraint");
                break;
            }
        }
        if (p->status != DB_OK) break;
        add_column(p, &column);
        if (p->status != DB_OK) return;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    if (p->status == DB_OK && primary_column) {
        for (i = 0; i < ds_vec_size(&p->stmt->columns); i++) {
            previous = (db_column_t *)ds_vec_at(&p->stmt->columns, i);
            if (strcmp(primary_column, previous->name)) continue;
            if (previous->type != DB_INTEGER && previous->type != DB_BIGINT) {
                parse_fail(p, DB_CONSTRAINT, "primary key requires INTEGER"); return;
            }
            previous->primary = previous->not_null = 1;
            break;
        }
        if (i == ds_vec_size(&p->stmt->columns))
            parse_fail(p, DB_NOT_FOUND, "unknown primary key column");
    }
    expect(p, TK_RPAREN);
}

static db_expr_t *write_expression(parser_t *p)
{
    size_t offset;
    offset = p->start;
    if (take_keyword(p, "default")) return node(p, OP_DEFAULT, offset);
    return expression(p, 0);
}

static void insert_rows(parser_t *p)
{
    db_expr_t *expr;
    size_t count;
    p->stmt->kind = ST_INSERT;
    expect_keyword(p, "into");
    p->stmt->table_name = relation_name(p, NULL);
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
    if (p->status != DB_OK) return;
    if (starts_query(p) || (keyword(p, "values") && has_set_operator(p))) {
        query_source(p);
        return;
    }
    if (!ds_vec_size(&p->stmt->targets) && take_keyword(p, "default")) {
        expect_keyword(p, "values");
        p->stmt->default_values = 1;
        return;
    }
    expect_keyword(p, "values");
    while (p->status == DB_OK) {
        expect(p, TK_LPAREN);
        count = 0;
        while (p->status == DB_OK) {
            expr = write_expression(p);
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
    p->stmt->table_name = relation_name(p, NULL);
    if (kind == ST_UPDATE) {
        expect_keyword(p, "set");
        while (p->status == DB_OK) {
            target.offset = p->start; target.column = DB_NONE;
            target.name = identifier(p);
            expect(p, TK_EQ);
            expr = write_expression(p);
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

static int bare_alias(const parser_t *p)
{
    static const char *const reserved[] = {
        "from", "where", "group", "having", "order", "limit", "offset",
        "join", "inner", "semi", "anti", "left", "cross", "on", "right", "full", "outer",
        "natural", "using", "union", "intersect", "except", "window", "fetch", "qualify",
        "returning"
    };
    size_t i;
    if (p->token != TK_NAME) return 0;
    if (keyword(p, "with")) {
        parser_t next;
        next = *p;
        advance(&next);
        if (keyword(&next, "data") || keyword(&next, "no")) return 0;
    }
    for (i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++)
        if (keyword(p, reserved[i])) return 0;
    return 1;
}

static char *table_alias(parser_t *p)
{
    return take_keyword(p, "as") || bare_alias(p) ? identifier(p) : NULL;
}

static void using_columns(parser_t *p, db_join_t *join)
{
    size_t count;
    db_using_column_t *item, **next;
    next = &join->using_columns;
    count = 0;
    expect(p, TK_LPAREN);
    while (p->status == DB_OK) {
        if (count++ == DB_MAX_COLUMNS) {
            parse_fail(p, DB_LIMIT, "too many USING columns");
            return;
        }
        item = (db_using_column_t *)db_arena_alloc(p->stmt, sizeof(*item));
        if (!item) { p->status = db_alloc_error(p->stmt->db); return; }
        item->offset = p->start;
        item->name = identifier(p);
        *next = item;
        next = &item->next;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

static void series_source(parser_t *p, db_type_t type)
{
    size_t i;
    db_series_t *series;
    series=(db_series_t *)db_arena_alloc(p->stmt,sizeof(*series));
    if (!series) { p->status=db_alloc_error(p->stmt->db); return; }
    series->type=type;
    series->column="value";
    p->stmt->series=series;
    advance(p);
    for (i=0;i<3;i++) {
        series->arg[i]=expression(p,0);
        if (p->status!=DB_OK || p->token!=TK_COMMA) break;
        if (i==2) { parse_fail(p,DB_SYNTAX,"too many series arguments"); return; }
        advance(p);
    }
    if (!series->arg[1]) parse_fail(p,DB_SYNTAX,"series needs start and stop");
    expect(p,TK_RPAREN);
}

static size_t derived_names(parser_t *p, char **names)
{
    size_t n;
    n = 0;
    if (p->token != TK_LPAREN) return 0;
    advance(p);
    while (p->status == DB_OK) {
        if (n == DB_MAX_COLUMNS) {
            parse_fail(p, DB_LIMIT, "too many derived column names"); return 0;
        }
        names[n++] = identifier(p);
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    return n;
}

static db_derived_t *child_source(parser_t *p, int arm)
{
    db_derived_t *d, **tail;
    if (p->status != DB_OK) return NULL;
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    if (!d) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    if (p->recursion.pending) {
        p->recursion.pending = 0;
        p->recursion.cte = d;
        p->recursion.depth = p->query_depth + 1;
    }
    nested_query(p, &d->query, arm);
    if (!arm) expect(p, TK_RPAREN);
    if (p->status != DB_OK) return NULL;
    d->parameters = db_parameter_count(d->query);
    if (d->query->uses_clock) p->stmt->uses_clock = 1;
    return d;
}

/* The opening parenthesis has been consumed. A name the child cannot bind
 * becomes an outer reference; it reappears here as a column operand of the
 * subquery node, so the enclosing query binds it in its own scope (and may
 * pass it further out). Set-operation arms and FROM items stay closed. */
static db_expr_t *outer_operands(parser_t *p, db_derived_t *d, db_expr_t *arg)
{
    db_outer_ref_t *ref;
    db_expr_t *head, **tail, *column;
    size_t i;
    head = arg;
    tail = arg ? &arg->next : &head;
    for (i = 0; i < ds_vec_size(&d->query->outer_refs); i++) {
        ref = (db_outer_ref_t *)ds_vec_at(&d->query->outer_refs, i);
        column = node(p, OP_COLUMN, ref->offset);
        if (!column) return NULL;
        column->name = db_arena_copy(p->stmt, ref->name, strlen(ref->name));
        if (ref->qualifier)
            column->qualifier = db_arena_copy(p->stmt, ref->qualifier, strlen(ref->qualifier));
        if (!column->name || (ref->qualifier && !column->qualifier)) {
            p->status = db_alloc_error(p->stmt->db); return NULL;
        }
        *tail = column;
        tail = &column->next;
    }
    d->correlated = ds_vec_size(&d->query->outer_refs);
    return head;
}

static db_expr_t *subquery(parser_t *p, db_source_kind_t kind, db_expr_t *arg,
                           db_op_t comparison, size_t offset)
{
    db_derived_t *d;
    db_expr_t *expr;
    char *label;
    if (p->in_conflict) {
        parse_fail(p, DB_SYNTAX, "subqueries in ON CONFLICT actions are unsupported");
        return NULL;
    }
    p->correlate = 1;
    d = child_source(p, 0);
    p->correlate = 0;
    if (!d) return NULL;
    d->kind = kind;
    d->comparison = comparison;
    if (kind == SOURCE_EXISTS) {
        d->query->existence_only = 1;
        d->query->batch_capacity = 1;
        p->status = db_make_table(p->stmt->db, "EXISTS", NULL, 0, &d->table);
    } else {
        if (db_column_count(d->query) != 1) {
            parse_fail(p, DB_TYPE, "subquery must return one column"); return NULL;
        }
        label = kind == SOURCE_SCALAR ? "SCALAR" : kind == SOURCE_ALL ? "ALL" : "ANY";
        if (kind == SOURCE_SCALAR) d->query->batch_capacity = 1;
        p->status = db_derived_schema(d, label, NULL, 0);
    }
    if (p->status != DB_OK) return NULL;
    expr = node(p, OP_SUBQUERY, offset);
    if (!expr) return NULL;
    expr->value.u.query = d;
    expr->left = outer_operands(p, d, arg);
    if (p->status != DB_OK) return NULL;
    expr->index = (arg ? 1 : 0) + d->correlated;
    return expr;
}

/* A recursive body combines a first (anchor) arm with arms that read the
 * working table, using one kind of UNION throughout. */
static void check_recursion(parser_t *p, db_derived_t *d)
{
    db_set_t *node;
    db_column_t *column;
    size_t i;
    int all;
    node = d->query->compound;
    if (ds_vec_size(&d->query->order)) {
        parse_fail(p, DB_SYNTAX, "ORDER BY in a recursive query is unsupported"); return;
    }
    all = node->all;
    for (; node->op != SET_INPUT; node = node->left) {
        if (node->op != SET_UNION || node->all != all || node->right->op != SET_INPUT) {
            parse_fail(p, DB_SYNTAX, "recursive query must join its terms with one kind of UNION");
            return;
        }
    }
    /* The compiler may have rewritten UNION as UNION ALL plus DISTINCT. */
    if (d->query->distinct) all = 0;
    for (i = 0; i < d->query->compound->width; i++) {
        column = (db_column_t *)ds_vec_at(&d->table->columns, i);
        if (d->query->compound->types[i] != DB_UNKNOWN &&
            d->query->compound->types[i] != (int)column->type) {
            parse_fail(p, DB_TYPE, "recursive term changes a column type; use CAST in the first term");
            return;
        }
    }
    d->recursive = 1;
    d->union_all = all;
}

/* WITH names precede the query. A FROM subquery takes its alias after it. */
static db_derived_t *derived_source(parser_t *p, char **alias, int named, int recursive)
{
    db_derived_t *d;
    char *names[DB_MAX_COLUMNS];
    size_t n;
    recursion_t saved;
    n = 0;
    if (named) {
        n = derived_names(p, names);
        expect_keyword(p, "as");
    }
    if (p->status != DB_OK) return NULL;
    expect(p, TK_LPAREN);
    saved = p->recursion;
    if (recursive) {
        memset(&p->recursion, 0, sizeof(p->recursion));
        p->recursion.pending = 1;
        p->recursion.name = *alias;
        p->recursion.names = names;
        p->recursion.count = n;
    }
    d = child_source(p, 0);
    if (recursive && d && p->status == DB_OK && d->table) {
        if (p->recursion.references) check_recursion(p, d);
        else {
            /* Not self-referencing: type the ordinary compound as usual. */
            db_table_destroy(p->stmt->db, d->table);
            d->table = NULL;
        }
    }
    p->recursion = saved;
    if (!d) return NULL;
    if (!named) {
        *alias = table_alias(p);
        if (!*alias) { parse_fail(p, DB_SYNTAX, "derived table requires an alias"); return NULL; }
        n = derived_names(p, names);
    }
    if (p->status == DB_OK && !d->recursive) p->status = db_derived_schema(d, *alias, names, n);
    if (p->status == DB_OK && d->recursive) {
        char *plan;
        plan = (char *)db_arena_alloc(d->query, strlen(d->query->plan) + 11);
        if (!plan) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        strcpy(plan, "RECURSIVE ");
        strcat(plan, d->query->plan);
        d->query->plan = plan;
    }
    return d;
}

static char *read_relation(parser_t *p, db_info_kind_t *info, db_derived_t **source)
{
    parser_t look;
    char *name;
    db_derived_t *d;
    if (!p->scope) return relation_name(p, info);
    look = *p;
    advance(&look);
    name = relation_name(p, info);
    if (p->status != DB_OK || look.token == TK_DOT) return name;
    for (d = p->scope; d; d = d->outer) {
        if (!strcmp(name, d->table->name)) {
            *source = d;
            if (d == p->recursion.cte) p->recursion.references++;
            break;
        }
    }
    return name;
}

static void from_clause(parser_t *p)
{
    db_stmt_t *s;
    db_join_t join;
    s = p->stmt;
    if (p->token == TK_LPAREN) {
        s->left_derived = derived_source(p, &s->alias, 0, 0);
        if (p->status != DB_OK) return;
        s->table_name = s->alias;
    } else {
        db_type_t type;
        type=keyword(p,"generate_series") ? DB_INTEGER : keyword(p,"generate_dates") ? DB_DATE : DB_NULL;
        s->table_name=read_relation(p, &s->info, &s->left_derived);
        if (type!=DB_NULL && p->token==TK_LPAREN) {
            s->left_derived = NULL;
            series_source(p,type);
        }
    }
    if (s->series && keyword(p,"with")) {
        parser_t next;
        next = *p;
        advance(&next);
        if (take_keyword(&next,"ordinality")) {
            *p = next;
            s->series->ordinal_name="ordinality";
        }
    }
    if (!s->alias) s->alias = table_alias(p);
    if (s->series && s->alias && p->token==TK_LPAREN) {
        advance(p);
        s->series->column=identifier(p);
        if (s->series->ordinal_name && p->token==TK_COMMA) {
            advance(p);
            s->series->ordinal_name=identifier(p);
        }
        if (p->status==DB_OK && s->series->ordinal_name &&
            !strcmp(s->series->column,s->series->ordinal_name))
            parse_fail(p,DB_TYPE,"duplicate series column name");
        expect(p,TK_RPAREN);
    }
    while (p->status == DB_OK) {
        int comma;
        memset(&join, 0, sizeof(join));
        join.probe = join.hash_column = DB_NONE;
        /* A comma-separated FROM item is a CROSS JOIN, evaluated left-deep. */
        comma = p->token == TK_COMMA;
        if (comma) {
            advance(p);
            join.kind = JOIN_CROSS;
        } else join.natural = take_keyword(p, "natural");
        if (comma) { /* The relation follows directly. */ }
        else if (keyword(p, "left") || keyword(p, "semi") || keyword(p, "anti")) {
            take_keyword(p, "left");
            if (keyword(p, "semi") || keyword(p, "anti")) {
                join.kind = keyword(p, "semi") ? JOIN_SEMI : JOIN_ANTI;
                advance(p);
                s->has_named_joins = 1;
            } else {
                take_keyword(p, "outer");
                join.kind = JOIN_LEFT;
            }
        } else if (keyword(p, "right") || keyword(p, "full")) {
            join.kind = keyword(p, "right") ? JOIN_RIGHT : JOIN_FULL;
            advance(p);
            take_keyword(p, "outer");
            s->preserves_right = 1;
        } else if (take_keyword(p, "cross")) join.kind = JOIN_CROSS;
        else if (take_keyword(p, "inner") || keyword(p, "join")) join.kind = JOIN_INNER;
        else {
            if (join.natural) parse_fail(p, DB_SYNTAX, "expected JOIN after NATURAL");
            return;
        }
        if (join.natural && join.kind == JOIN_CROSS) {
            parse_fail(p, DB_SYNTAX, "NATURAL CROSS JOIN is unsupported");
            return;
        }
        if (!comma) expect_keyword(p, "join");
        if (p->token == TK_LPAREN) {
            join.derived = derived_source(p, &join.alias, 0, 0);
            if (p->status != DB_OK) return;
            join.name = join.alias;
        } else {
            join.name = read_relation(p, &join.info, &join.derived);
            join.alias = table_alias(p);
            if (!join.alias) join.alias = join.name;
        }
        if (join.natural) s->has_named_joins = 1;
        else if (join.kind != JOIN_CROSS && take_keyword(p, "using")) {
            s->has_named_joins = 1;
            using_columns(p, &join);
        } else if (join.kind != JOIN_CROSS) {
            expect_keyword(p, "on");
            join.on = expression(p, 0);
        }
        if (p->status != DB_OK) return;
        if (ds_vec_size(&s->joins) == DB_MAX_COLUMNS - 1) {
            parse_fail(p, DB_LIMIT, "too many tables in FROM"); return;
        }
        if (ds_vec_push(&s->joins, &join) != DS_OK) {
            p->status = db_alloc_error(s->db); return;
        }
    }
}

static void group_clause(parser_t *p)
{
    db_group_key_t key;
    expect_keyword(p, "by");
    if (take_keyword(p, "all")) { p->stmt->group_all = 1; return; }
    if (p->token == TK_LPAREN) {
        parser_t next;
        next = *p;
        advance(&next);
        if (next.token == TK_RPAREN) {
            *p = next;
            advance(p);
            p->stmt->empty_group = 1;
            return;
        }
    }
    while (p->status == DB_OK) {
        key.expr = expression(p, 0);
        key.program = NULL;
        if (!key.expr) return;
        if (ds_vec_size(&p->stmt->groups) == DB_MAX_COLUMNS) {
            parse_fail(p, DB_LIMIT, "too many grouping columns"); return;
        }
        if (ds_vec_push(&p->stmt->groups, &key) != DS_OK) {
            p->status = db_alloc_error(p->stmt->db); return;
        }
        if (p->token != TK_COMMA) break;
        advance(p);
    }
}

static void order_clause(parser_t *p)
{
    db_order_t key;
    expect_keyword(p, "by");
    while (p->status == DB_OK) {
        memset(&key, 0, sizeof(key));
        if (!ds_vec_size(&p->stmt->order) && take_keyword(p, "all"))
            p->stmt->order_all = 1;
        else {
            key.expr = expression(p, 0);
            if (!key.expr) return;
        }
        key.descending = take_keyword(p, "desc");
        if (!key.descending) take_keyword(p, "asc");
        key.nulls_first = !key.descending;
        if (take_keyword(p, "nulls")) {
            key.nulls_first = take_keyword(p, "first");
            if (!key.nulls_first) expect_keyword(p, "last");
        }
        if (ds_vec_size(&p->stmt->order) == DB_MAX_COLUMNS) {
            parse_fail(p, DB_LIMIT, "too many ordering expressions"); return;
        }
        if (ds_vec_push(&p->stmt->order, &key) != DS_OK) {
            p->status = db_alloc_error(p->stmt->db); return;
        }
        if (p->stmt->order_all) return;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
}

static size_t window_count(parser_t *p, size_t *parameter)
{
    size_t count;
    db_parameter_t slot;
    if (p->token == TK_PARAMETER) {
        memset(&slot, 0, sizeof(slot));
        if (ds_vec_push(&p->stmt->parameters, &slot) != DS_OK)
            p->status = db_alloc_error(p->stmt->db);
        *parameter = ds_vec_size(&p->stmt->parameters);
        advance(p);
        return 0;
    }
    if (p->token != TK_NUMBER || p->number > (unsigned long)DB_INTEGER_MAX ||
        p->number > (unsigned long)DB_NONE) {
        parse_fail(p, DB_RANGE, "row count requires a nonnegative INTEGER literal"); return 0;
    }
    count = (size_t)p->number;
    advance(p);
    return count;
}

static void query_tail(parser_t *p)
{
    int limited;
    if (take_keyword(p, "order")) order_clause(p);
    limited = take_keyword(p, "limit");
    if (limited && !take_keyword(p, "all"))
        p->stmt->limit = window_count(p, &p->stmt->limit_parameter);
    if (take_keyword(p, "offset")) {
        p->stmt->offset = window_count(p, &p->stmt->offset_parameter);
        if (!take_keyword(p, "row")) take_keyword(p, "rows");
    }
    if (!limited && take_keyword(p, "fetch")) {
        if (!take_keyword(p, "first")) expect_keyword(p, "next");
        p->stmt->limit = keyword(p, "row") || keyword(p, "rows") ? 1 : window_count(p, &p->stmt->limit_parameter);
        if (!take_keyword(p, "row")) expect_keyword(p, "rows");
        if (take_keyword(p, "with")) {
            expect_keyword(p, "ties");
            if (!ds_vec_size(&p->stmt->order)) parse_fail(p, DB_SYNTAX, "WITH TIES requires ORDER BY");
            p->stmt->with_ties = 1;
        } else expect_keyword(p, "only");
    }
}

static void star_modifiers(parser_t *p, db_projection_t *projection)
{
    db_star_edit_t *edit, *existing;
    int replace, rename, list;
    while (keyword(p, "exclude") || keyword(p, "except") ||
           keyword(p, "replace") || keyword(p, "rename")) {
        if (keyword(p, "except") && except_query(p)) break;
        replace = keyword(p, "replace");
        rename = keyword(p, "rename");
        advance(p);
        list = !rename || p->token == TK_LPAREN;
        if (list) expect(p, TK_LPAREN);
        while (p->status == DB_OK) {
            edit = (db_star_edit_t *)db_arena_alloc(p->stmt, sizeof(*edit));
            if (!edit) { p->status = db_alloc_error(p->stmt->db); return; }
            if (replace) {
                edit->replacement = expression(p, 0);
                expect_keyword(p, "as");
            }
            if (p->status != DB_OK) return;
            edit->name = identifier(p);
            if (rename && p->status == DB_OK) {
                expect_keyword(p, "as");
                if (p->status == DB_OK) edit->output_name = identifier(p);
            }
            if (p->status != DB_OK) return;
            for (existing = projection->star_edits; existing; existing = existing->next)
                if (!strcmp(existing->name, edit->name)) break;
            if (!existing) {
                edit->next = projection->star_edits;
                projection->star_edits = edit;
            } else if (rename && existing->replacement && !existing->output_name) {
                existing->output_name = edit->output_name;
            } else if (replace && existing->output_name && !existing->replacement) {
                existing->replacement = edit->replacement;
            } else {
                parse_fail(p, DB_TYPE, "duplicate wildcard modifier target");
                return;
            }
            if (!list || p->token != TK_COMMA) break;
            advance(p);
        }
        if (list) expect(p, TK_RPAREN);
    }
}

static void projection_list(parser_t *p)
{
    db_projection_t projection;
    while (p->status == DB_OK) {
        memset(&projection, 0, sizeof(projection));
        projection.expr = expression(p, 0);
        if (p->status != DB_OK) break;
        if (projection.expr->op == OP_STAR) {
            p->stmt->star = 1;
            projection.name = "*";
            star_modifiers(p, &projection);
        } else if (take_keyword(p, "as") || bare_alias(p)) {
            projection.name = identifier(p);
            projection.named = 1;
        } else if (projection.expr->op == OP_COLUMN || projection.expr->op == OP_AGG) {
            projection.name = projection.expr->name;
            projection.named = projection.expr->op == OP_COLUMN;
        } else projection.name = db_arena_copy(p->stmt, "expr", 4);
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
}

static void select_rows(parser_t *p)
{
    p->stmt->kind = ST_SELECT;
    p->stmt->distinct = take_keyword(p, "distinct");
    if (!p->stmt->distinct) take_keyword(p, "all");
    projection_list(p);
    if (take_keyword(p, "from")) from_clause(p);
    if (take_keyword(p, "where")) p->stmt->where = expression(p, 0);
    if (take_keyword(p, "group")) group_clause(p);
    if (take_keyword(p, "having")) p->stmt->having = expression(p, 0);
    if (take_keyword(p, "window")) window_clause(p);
    if (take_keyword(p, "qualify")) p->stmt->qualify = expression(p, 0);
}

static void table_query(parser_t *p)
{
    db_projection_t projection;
    memset(&projection,0,sizeof(projection));
    p->stmt->kind=ST_SELECT;
    p->stmt->star=1;
    projection.name="*";
    projection.expr=node(p,OP_STAR,p->start);
    if (!projection.expr) return;
    if (ds_vec_push(&p->stmt->projections,&projection)!=DS_OK) {
        p->status=db_alloc_error(p->stmt->db); return;
    }
    p->stmt->table_name=read_relation(p, &p->stmt->info, &p->stmt->left_derived);
}

static void values_query(parser_t *p)
{
    size_t width, count;
    db_projection_t projection;
    db_expr_t *expr;
    char name[24];
    width = 0;
    p->stmt->kind = ST_SELECT;
    p->stmt->values_query = 1;
    do {
        count = 0;
        expect(p,TK_LPAREN);
        do {
            expr = expression(p,0);
            if (!expr || p->status != DB_OK) return;
            if (++count > DB_MAX_COLUMNS) {
                parse_fail(p,DB_LIMIT,"too many VALUES columns"); return;
            }
            if (!width) {
                memset(&projection,0,sizeof(projection));
                projection.expr = expr;
                sprintf(name,"column%lu",(unsigned long)count);
                projection.name = db_arena_copy(p->stmt,name,strlen(name));
                projection.named = 1;
                if (!projection.name || ds_vec_push(&p->stmt->projections,&projection)!=DS_OK)
                    goto allocation;
            } else if (ds_vec_push(&p->stmt->write_exprs,&expr)!=DS_OK) goto allocation;
            if (p->token != TK_COMMA) break;
            advance(p);
        } while (p->status==DB_OK);
        expect(p,TK_RPAREN);
        if (!width) width=count;
        if (width!=count) { parse_fail(p,DB_TYPE,"VALUES rows have different widths"); return; }
        if (p->token!=TK_COMMA) break;
        advance(p);
    } while (p->status==DB_OK);
    return;
allocation:
    p->status=db_alloc_error(p->stmt->db);
}

static void query_head(parser_t *p)
{
    if (take_keyword(p, "table")) table_query(p);
    else if (take_keyword(p, "select")) select_rows(p);
    else if (take_keyword(p, "values")) values_query(p);
    else parse_fail(p, DB_SYNTAX, "expected SELECT, TABLE or VALUES");
}

static db_set_t *set_node(parser_t *p, size_t width)
{
    db_set_t *n;
    n = (db_set_t *)db_arena_alloc(p->stmt, sizeof(*n));
    if (n) {
        n->width = width;
        n->types = (int *)db_arena_alloc(p->stmt, width * sizeof(int));
        if (n->types) return n;
    }
    p->status = db_alloc_error(p->stmt->db);
    return NULL;
}

/* INTERSECT binds more tightly. Equal precedences associate to the left.
 * Only a parenthesized operand consumes its own ORDER BY and row window. */
static db_set_t *set_expression(parser_t *p, int minimum, const char *label)
{
    db_set_t *left, *right, *parent;
    db_derived_t *d;
    db_set_op_t op;
    size_t i;
    int precedence, all;
    if (p->token == TK_LPAREN) {
        advance(p);
        d = child_source(p, 0);
    } else d = child_source(p, 1);
    if (!d) return NULL;
    d->arm_label = label;
    left = set_node(p, db_column_count(d->query));
    if (!left) return NULL;
    left->input = d->query;
    if (p->recursion.cte && !p->recursion.ready && p->query_depth == p->recursion.depth) {
        db_derived_t *cte;
        /* The first arm types the working table that later arms read. */
        cte = p->recursion.cte;
        p->recursion.ready = 1;
        p->status = db_query_schema(d->query, p->recursion.name, p->recursion.names,
                                    p->recursion.count, &cte->table);
        if (p->status != DB_OK) return NULL;
        for (i = 0; i < left->width; i++)
            if (((db_column_t *)ds_vec_at(&cte->table->columns, i))->type == DB_NULL) {
                parse_fail(p, DB_TYPE, "use CAST to type a NULL column of a recursive query");
                return NULL;
            }
        cte->outer = p->scope;
        p->scope = cte;
    }
    while (p->status == DB_OK) {
        if (keyword(p, "intersect")) op = SET_INTERSECT;
        else if (keyword(p, "union")) op = SET_UNION;
        else if (keyword(p, "except")) op = SET_EXCEPT;
        else break;
        precedence = op == SET_INTERSECT ? 2 : 1;
        if (precedence < minimum) break;
        advance(p);
        all = take_keyword(p, "all");
        if (!all) take_keyword(p, "distinct");
        if (op == SET_UNION) label = all ? "UNION ALL" : "UNION";
        else if (op == SET_INTERSECT) label = all ? "INTERSECT ALL" : "INTERSECT";
        else label = all ? "EXCEPT ALL" : "EXCEPT";
        right = set_expression(p, precedence + 1, label);
        if (!right) return NULL;
        if (left->width != right->width) {
            parse_fail(p, DB_TYPE, "set operation column counts differ"); return NULL;
        }
        parent = set_node(p, left->width);
        if (!parent) return NULL;
        parent->op = op;
        parent->all = all;
        parent->left = left;
        parent->right = right;
        left = parent;
    }
    return left;
}

static void compound_query(parser_t *p)
{
    db_stmt_t *s;
    db_set_t *first;
    db_projection_t projection, *original;
    size_t i;
    s = p->stmt;
    s->kind = ST_SELECT;
    s->compound = set_expression(p, 1, "INPUT");
    if (p->status != DB_OK) return;
    first = s->compound;
    while (first->left) first = first->left;
    p->status = db_set_types(s, s->compound);
    if (p->status != DB_OK) return;
    s->set_row = (db_value_t *)db_arena_alloc(s, first->width * sizeof(db_value_t));
    if (!s->set_row) { p->status = db_alloc_error(s->db); return; }
    for (i = 0; i < first->width; i++) {
        original = (db_projection_t *)ds_vec_at(&first->input->projections, i);
        memset(&projection, 0, sizeof(projection));
        projection.expr = node(p, OP_SET_FIELD, p->start);
        if (!projection.expr) return;
        projection.expr->index = i;
        projection.name = original->name;
        projection.named = 1;
        if (ds_vec_push(&s->projections, &projection) != DS_OK) {
            p->status = db_alloc_error(s->db); return;
        }
    }
}

static void read_query(parser_t *p)
{
    db_derived_t *saved, *d;
    char *name;
    int recursive;
    saved = p->scope;
    if (take_keyword(p, "with")) {
        recursive = take_keyword(p, "recursive");
        while (p->status == DB_OK) {
            name = identifier(p);
            if (!name) break;
            for (d = p->scope; d != saved; d = d->outer)
                if (!strcmp(name, d->table->name)) {
                    parse_fail(p, DB_CONSTRAINT, "duplicate WITH name"); break;
                }
            d = derived_source(p, &name, 1, recursive);
            if (p->status != DB_OK) break;
            d->outer = p->scope;
            p->scope = d;
            if (p->token != TK_COMMA) break;
            advance(p);
        }
    }
    if (p->status == DB_OK) {
        if (p->token == TK_LPAREN || has_set_operator(p)) compound_query(p);
        else query_head(p);
        if (p->status == DB_OK) query_tail(p);
    }
    p->scope = saved;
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
    } else if (take_keyword(p, "commit") || take_keyword(p, "end")) {
        if (!take_keyword(p, "work")) take_keyword(p, "transaction");
        s->kind = ST_COMMIT;
    } else if (take_keyword(p, "rollback")) {
        if (!take_keyword(p, "work")) take_keyword(p, "transaction");
        s->kind = ST_ROLLBACK;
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
    else if (take_keyword(p, "vacuum")) s->kind = ST_VACUUM;
    else parse_fail(p, DB_SYNTAX, "unknown SQL statement");
}

static void conflict_update(parser_t *p)
{
    db_upsert_set_t *assign, **next;
    p->in_conflict = 1;
    next = &p->stmt->upsert;
    expect_keyword(p, "update");
    expect_keyword(p, "set");
    while (p->status == DB_OK) {
        assign = (db_upsert_set_t *)db_arena_alloc(p->stmt, sizeof(*assign));
        if (!assign) { p->status = db_alloc_error(p->stmt->db); return; }
        assign->target = identifier(p);
        expect(p, TK_EQ);
        assign->expr = write_expression(p);
        *next = assign;
        next = &assign->next;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    if (p->status == DB_OK && take_keyword(p, "where"))
        p->stmt->upsert_where = expression(p, 0);
    p->in_conflict = 0;
}

db_status_t db_parse_expression(db_stmt_t *stmt, const char *text, db_expr_t **out)
{
    parser_t p;
    memset(&p, 0, sizeof(p));
    p.stmt = stmt; p.sql = text; p.size = strlen(text);
    advance(&p);
    *out = expression(&p, 0);
    if (p.status == DB_OK && p.token != TK_END)
        parse_fail(&p, DB_CORRUPT, "invalid stored CHECK expression");
    return p.status;
}

/* Conservative: any identifier token spelled like name counts, including
 * function and type names. A lexical failure also counts. */
int db_text_mentions(db_stmt_t *stmt, const char *text, const char *name)
{
    parser_t p;
    char *word;
    size_t size;
    memset(&p, 0, sizeof(p));
    p.stmt = stmt; p.sql = text; p.size = strlen(text);
    advance(&p);
    while (p.status == DB_OK && p.token != TK_END) {
        if (p.token == TK_NAME) {
            word = token_text(&p, &size);
            if (word == NULL) return 1;
            if (size == strlen(name) && !memcmp(word, name, size)) return 1;
        }
        advance(&p);
    }
    return p.status != DB_OK;
}

db_status_t db_parse(db_stmt_t *stmt, const char *sql, size_t size)
{
    parser_t p;
    memset(&p, 0, sizeof(p));
    p.stmt = stmt; p.sql = sql; p.size = size;
    advance(&p);
    if (take_keyword(&p, "explain")) {
        if (take_keyword(&p, "analyze")) p.status = db_prepare_profile(stmt);
        else stmt->explain_only = 1;
        if (p.status != DB_OK) return p.status;
        if (!starts_query(&p) && !keyword(&p, "values") && p.token != TK_LPAREN)
            return db_fail(stmt->db, DB_SYNTAX, p.start, "EXPLAIN requires a query");
    }
    if (starts_query(&p) || keyword(&p,"values") || p.token == TK_LPAREN)
        read_query(&p);
    else if (!stmt->explain_only && take_keyword(&p,"truncate")) {
        take_keyword(&p,"table");
        stmt->kind = ST_TRUNCATE;
        stmt->table_name = relation_name(&p, NULL);
        if (take_keyword(&p,"continue")) expect_keyword(&p,"identity");
        else if (take_keyword(&p,"restart")) {
            expect_keyword(&p,"identity");
            stmt->restart_identity = 1;
        }
    }
    else if (!stmt->explain_only && take_keyword(&p, "drop")) {
        expect_keyword(&p, "table");
        stmt->kind = ST_DROP;
        if (take_keyword(&p, "if")) {
            expect_keyword(&p, "exists");
            stmt->if_exists = 1;
        }
        stmt->table_name = relation_name(&p, NULL);
    } else if (!stmt->explain_only && take_keyword(&p, "alter")) {
        expect_keyword(&p, "table");
        stmt->table_name = relation_name(&p, NULL);
        expect_keyword(&p, "rename");
        if (take_keyword(&p, "to")) stmt->kind = ST_RENAME_TABLE;
        else {
            stmt->kind = ST_RENAME_COLUMN;
            take_keyword(&p, "column");
            stmt->old_column = identifier(&p);
            expect_keyword(&p, "to");
        }
        stmt->new_name = identifier(&p);
    }
    else if (!stmt->explain_only && take_keyword(&p, "create")) create_table(&p);
    else if (!stmt->explain_only && take_keyword(&p, "insert")) {
        insert_rows(&p);
        if (p.status == DB_OK && take_keyword(&p, "on")) {
            expect_keyword(&p, "conflict");
            if (p.token == TK_LPAREN) {
                advance(&p);
                stmt->conflict_column = identifier(&p);
                expect(&p, TK_RPAREN);
            }
            expect_keyword(&p, "do");
            if (take_keyword(&p, "nothing")) stmt->skip_conflict = 1;
            else conflict_update(&p);
        }
    }
    else if (!stmt->explain_only && take_keyword(&p, "update")) modify_rows(&p, ST_UPDATE);
    else if (!stmt->explain_only && take_keyword(&p, "delete")) modify_rows(&p, ST_DELETE);
    else if (!stmt->explain_only) transaction_statement(&p);
    else parse_fail(&p, DB_SYNTAX, "EXPLAIN requires SELECT");
    if (p.status == DB_OK && (stmt->kind == ST_INSERT || stmt->kind == ST_UPDATE ||
        stmt->kind == ST_DELETE) && take_keyword(&p, "returning")) {
        stmt->returning = 1;
        projection_list(&p);
    }
    if (p.status == DB_OK && p.token == TK_SEMI) advance(&p);
    if (p.status == DB_OK && p.token != TK_END)
        parse_fail(&p, DB_SYNTAX, "unsupported clause or extra SQL statement");
    return p.status;
}
