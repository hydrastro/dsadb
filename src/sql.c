#include "internal.h"
#include "graph_match.h"
#include <ctype.h>
#include <stdio.h>

enum token_kind {
    TK_END, TK_NAME, TK_STRING, TK_NUMBER, TK_WIDE, TK_DECIMAL, TK_FLOAT, TK_PARAMETER,
    TK_LPAREN, TK_RPAREN, TK_DOT, TK_COMMA, TK_SEMI, TK_PIPE, TK_PLUS, TK_MINUS,
    TK_STAR, TK_SLASH, TK_PERCENT, TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE, TK_LBRACKET, TK_RBRACKET,
    TK_COLON, TK_AT, TK_ATAT,
    TK_TILDE, TK_TILDE_STAR, TK_NOT_TILDE, TK_NOT_TILDE_STAR,   /* ~ ~* !~ !~* */
    TK_L2, TK_SPACESHIP, TK_NEG_IP, TK_L1,  /* <-> <=> <#> <+> */
    TK_LBRACE, TK_RBRACE,                   /* { }, path quantifiers */
    /* JSONB's -> ->> #> #>> #- @> <@ ?| ?& (? is TK_PARAMETER there). */
    TK_ARROW, TK_ARROW_TEXT, TK_HASH_ARROW, TK_HASH_ARROW_TEXT, TK_HASH_MINUS, TK_CONTAINS, TK_CONTAINED,
    TK_EXISTS_ANY, TK_EXISTS_ALL
};

/* Oracle's hierarchical query clauses, found ahead of the select list:
 * the text of each clause, and each PRIOR c, CONNECT_BY_ROOT c and
 * SYS_CONNECT_BY_PATH (x, s) outside START WITH and CONNECT BY, which
 * read columns the hierarchy adds (see hierarchy_from). */
#define HIER_ITEMS 32
enum { HIER_PRIOR = 1, HIER_ROOT, HIER_PATH };
typedef struct hier_item {
    size_t start, end;                 /* The operator with its operand. */
    size_t operand, operand_end;       /* The column, or the path's value. */
    size_t separator, separator_end;   /* The path's separator literal. */
    int kind;
} hier_item_t;
typedef struct hierarchy {
    size_t from, from_end, where, where_end;
    size_t start_with, start_with_end, connect, connect_end;
    size_t clauses, clauses_end;       /* START WITH and CONNECT BY, skipped after WHERE. */
    size_t siblings_at, siblings, siblings_end; /* ORDER SIBLINGS BY and its list. */
    int nocycle, isleaf, iscycle;
    size_t count;
    hier_item_t items[HIER_ITEMS];
} hierarchy_t;

/* SEARCH and CYCLE clauses as written after a WITH RECURSIVE body. */
typedef struct search_cycle_parse {
    int search, cycle;
    char *by[DB_MAX_COLUMNS], *cols[DB_MAX_COLUMNS];
    unsigned char by_flags[DB_MAX_COLUMNS];
    size_t by_count, count;
    char *seq, *mark, *path;
    db_value_t to, otherwise;
} search_cycle_parse_t;

/* A WITH RECURSIVE definition being parsed. Its working table is created
 * from the first union arm so later arms can reference the name. With
 * SEARCH or CYCLE, each arm also returns the parent row's sequence, mark
 * and path, read through `alias`, the recursive reference in its FROM. */
typedef struct recursion {
    db_derived_t *cte;
    char *name, **names;
    size_t count, depth, references;
    int pending, ready;
    search_cycle_parse_t *sc;
    char *alias;
    size_t arm_references;         /* References in the arm being parsed. */
} recursion_t;

/* Grouping sets expand into UNION ALL arms parsed from the same text. */
typedef struct grouping {
    int active;
    size_t depth;                  /* Query depth of the arms' own GROUP BY. */
    size_t arm, count;
} grouping_t;

/* Only attached to the compiler-generated GRAPH_TABLE parser. Each
 * FROM offset identifies one scan, even with repeated vertex labels.
 * Its policy wrapper must not widen the graph's column projection. */
typedef struct graph_scan {
    size_t start, count;
    const char *columns[DB_GRAPH_PROPERTY_LIMIT + 3];
} graph_scan_t;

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
    grouping_t grouping;
    db_status_t status;
    /* A numeric literal with digit separators or a radix prefix (SQL:2023
     * T661/T662) is rewritten here as plain decimal text. */
    char literal[96];
    size_t literal_size;
    int unicode;                   /* The token is U&'...' (F393) or U&"..." (F392). */
    int binary;                    /* The token is X'...', a binary string literal. */
    int escapes;                   /* The token is E'...', with backslash escapes (PostgreSQL). */
    size_t dollar;                 /* The token is $tag$...$tag$: the delimiter's length. */
    int name_escape;               /* A U&"..." name's escape character. */
    size_t name_end;               /* A U&"..." name ends here, before UESCAPE. */
    const char *replacing;         /* CREATE OR REPLACE VIEW: the view's name. */
    size_t pending_row_width;      /* The next ANY subquery compares rows of this width. */
    size_t pending_fields, pending_field; /* The next subquery yields this field of a row. */
    struct function_def *pending_function; /* Parameters for the next nested statement. */
    int in_function;               /* Parsing an SQL-invoked function's body. */
    int probing;                   /* Looking for a built-in name: skip user functions. */
    int base_columns;              /* Columns read here belong to a view's base table. */
    db_match_t *pattern;           /* Parsing MEASURES or DEFINE of this MATCH_RECOGNIZE. */
    int match_input;               /* The FROM item is the input of a MATCH_RECOGNIZE. */
    int pivot_input;               /* The FROM items are the input of a PIVOT or UNPIVOT. */
    int duplicate_key;             /* ON DUPLICATE KEY UPDATE: VALUES(c) is excluded.c. */
    int no_domain;                 /* A domain's own type: built-in types only. */
    int module_name;               /* DECLARE LOCAL TEMPORARY: names are MODULE's. */
    int qualified_call;            /* The function's name came with its schema. */
    int unnesting;                 /* UNNEST's reading: c[[n]] is NULL past the end. */
    int closed;                    /* A view's query: no routine variables. */
    int top;                       /* SELECT TOP: 1, or 2 with PERCENT or WITH TIES. */
    hierarchy_t *hier;             /* The query's CONNECT BY, while its clauses parse. */
    hierarchy_t *hier_tail;        /* The last query's, for ORDER [SIBLINGS] BY. */
    struct distinct_on *distinct_on; /* The last query's DISTINCT ON, for its ORDER BY. */
    db_stmt_t *tail_stmt;          /* read_query's statement: its ORDER BY is query_tail's. */
    int advisory;                   /* An advisory lock function was called. */
    int with_modify;               /* The statement's read_query may be WITH ... INSERT, UPDATE, DELETE or MERGE. */
    db_stmt_t *merge_target;       /* MERGE's statement while its WHEN clauses parse. */
    struct srf_item *srf;          /* The select list being read takes a set-returning call. */
    const char *rls_skip;          /* A row security policy's own query: its table read whole. */
    const graph_scan_t *graph_scans; /* Exact FROM offsets, only in generated GRAPH_TABLE SQL. */
    size_t graph_scan_count;
} parser_t;

/* SELECT DISTINCT ON (expressions): the query's statement and the
 * expressions' text, which becomes QUALIFY ROW_NUMBER() OVER (PARTITION BY
 * them ORDER BY the query's ORDER BY) = 1 once ORDER BY has been read. */
typedef struct distinct_on {
    db_stmt_t *stmt;
    size_t start, end;
} distinct_on_t;

/* Text built for a statement read again (rewrites), and for stored text. */
typedef struct text_buffer {
    db_t *db;
    char *data;
    size_t size, capacity;
    int failed;
} text_buffer_t;

static void text_add(text_buffer_t *b, const char *text, size_t n)
{
    char *grown;
    size_t want;
    if (b->failed) return;
    if (n > DB_NONE / 4 || b->size > DB_NONE / 4) { b->failed = 1; return; }
    if (b->size + n + 1 > b->capacity) {
        want = b->capacity ? b->capacity : 256;
        while (want < b->size + n + 1) want *= 2;
        grown = (char *)db_alloc(b->db, want);
        if (!grown) { b->failed = 1; return; }
        if (b->size) memcpy(grown, b->data, b->size);
        db_free(b->db, b->data);
        b->data = grown;
        b->capacity = want;
    }
    memcpy(b->data + b->size, text, n);
    b->size += n;
    b->data[b->size] = '\0';
}

static void text_put(text_buffer_t *b, const char *text)
{
    text_add(b, text, strlen(text));
}

/* A delimited identifier ("), or a character string literal ('). */
static void text_quoted(text_buffer_t *b, const char *text, char quote)
{
    const char *at;
    text_add(b, &quote, 1);
    for (at = text; *at; at++) {
        text_add(b, at, 1);
        if (*at == quote) text_add(b, at, 1);
    }
    text_add(b, &quote, 1);
}

/* A function's signature as parsed from CREATE FUNCTION or its stored text. */
typedef struct function_def {
    const char *name;
    size_t count;
    char *names[DB_MAX_COLUMNS];
    db_column_t types[DB_MAX_COLUMNS];
    db_column_t returns;
    size_t returns_start, returns_end, body_start;
    int null_input, deterministic;
    const char *access;
    int procedure;                 /* CREATE PROCEDURE: modes, no RETURNS. */
    int compound;                  /* A function whose body is SQL/PSM, not RETURN value. */
    int modes[DB_MAX_COLUMNS];     /* 1 IN, 2 OUT, 3 INOUT */
    /* RETURNS TABLE (name type, ...): a table function (T326), its body
     * RETURN [TABLE] (query). */
    int table;
    size_t table_count;
    char **table_names;
    db_column_t *table_types;
    size_t result_sets;            /* DYNAMIC RESULT SETS n: a procedure's at most (T471). */
} function_def_t;
static void procedure_signature(parser_t *p, function_def_t *def);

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

static void parse_fail(parser_t *p, db_status_t code, const char *message);


static int radix_digit(int ch, int radix)
{
    int value;
    ch = lower_ascii(ch);
    value = digit(ch) ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : 99;
    return value < radix ? value : -1;
}

/* SQL:2023 T661: 0x, 0o and 0b integers, optionally with T662 underscores
 * between digits, up to the BIGINT range. Returns 0 if no prefix starts here. */
static int radix_literal(parser_t *p)
{
    unsigned char bytes[8], digits[24];
    size_t i, n;
    int radix, d, previous;
    unsigned carry, remainder;
    char kind;
    if (p->position + 1 >= p->size || p->sql[p->position - 1] != '0') return 0;
    kind = (char)lower_ascii((unsigned char)p->sql[p->position]);
    radix = kind == 'x' ? 16 : kind == 'o' ? 8 : kind == 'b' ? 2 : 0;
    if (!radix || radix_digit((unsigned char)p->sql[p->position + 1], radix) < 0) return 0;
    p->position++;
    memset(bytes, 0, sizeof(bytes));
    previous = 0;
    while (p->position < p->size) {
        if (p->sql[p->position] == '_' && previous &&
            p->position + 1 < p->size && radix_digit((unsigned char)p->sql[p->position + 1], radix) >= 0) {
            p->position++;
            continue;
        }
        d = radix_digit((unsigned char)p->sql[p->position], radix);
        if (d < 0) break;
        p->position++;
        previous = 1;
        carry = (unsigned)d;
        for (i = 0; i < 8; i++) {
            carry += (unsigned)bytes[i] * (unsigned)radix;
            bytes[i] = (unsigned char)(carry & 255u);
            carry >>= 8;
        }
        if (carry || bytes[7] & 128) {
            parse_fail(p, DB_RANGE, "numeric literal exceeds BIGINT range");
            return 1;
        }
    }
    /* Decimal text by repeated division of the little-endian bytes. */
    n = 0;
    do {
        remainder = 0;
        for (i = 8; i-- > 0;) {
            carry = (remainder << 8) | bytes[i];
            bytes[i] = (unsigned char)(carry / 10u);
            remainder = carry % 10u;
        }
        digits[n++] = (unsigned char)('0' + remainder);
        for (i = 0; i < 8 && !bytes[i]; i++) {}
    } while (i < 8);
    p->literal_size = n;
    p->number = 0;
    for (i = 0; i < n; i++) {
        p->literal[i] = (char)digits[n - 1 - i];
        if (p->number <= 2147483648UL)
            p->number = p->number * 10UL + (unsigned long)(p->literal[i] - '0') > 2147483648UL ?
                        2147483649UL : p->number * 10UL + (unsigned long)(p->literal[i] - '0');
    }
    p->token = p->number > 2147483647UL ? TK_WIDE : TK_NUMBER;
    return 1;
}

/* Digits with T662 separators: an underscore must sit between two digits. */
static void separated_digits(parser_t *p, int *separated)
{
    while (p->position < p->size) {
        if (p->sql[p->position] == '_' && p->position > p->start && digit(p->sql[p->position - 1]) &&
            p->position + 1 < p->size && digit(p->sql[p->position + 1])) {
            *separated = 1;
            p->position++;
        } else if (digit(p->sql[p->position])) p->position++;
        else break;
    }
}

static const char *literal_text(const parser_t *p, size_t *size)
{
    if (p->literal_size) { *size = p->literal_size; return p->literal; }
    *size = p->end - p->start;
    return p->sql + p->start;
}

/* An integer literal past INTEGER's range: BIGINT, or past BIGINT's an
 * exact DECIMAL of up to 38 digits, as PostgreSQL reads one. */
static db_status_t wide_literal(parser_t *p, const char *text, size_t size, int negative, size_t offset,
                                db_value_t *out)
{
    char digits[20];
    size_t i, n;
    int leading;
    for (i = 0, n = 0, leading = 1; i < size; i++) {
        if (text[i] < '0' || text[i] > '9' || (leading && text[i] == '0')) continue;
        leading = 0;
        if (n < sizeof(digits)) digits[n] = text[i];
        n++;
    }
    if (n < 19 || (n == 19 && memcmp(digits, negative ? "9223372036854775808" : "9223372036854775807", 19) <= 0))
        return db_parse_number(p->stmt->db, text, size, negative, DB_BIGINT, offset, out);
    return db_parse_number(p->stmt->db, text, size, negative, DB_DECIMAL, offset, out);
}

static int space(int ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f';
}

/* Skip white space and comments; report whether a newline was crossed. */
/* The position after a bracketed comment starting at begin; comments
 * nest (SQL:2023 5.2). DB_NONE when it does not end. */
static size_t comment_end(const char *sql, size_t size, size_t begin)
{
    size_t look, depth;
    depth = 0;
    look = begin;
    while (look + 1 < size) {
        if (sql[look] == '/' && sql[look + 1] == '*') { depth++; look += 2; }
        else if (sql[look] == '*' && sql[look + 1] == '/') {
            look += 2;
            if (!--depth) return look;
        } else look++;
    }
    return DB_NONE;
}

static size_t separator_end(const char *sql, size_t size, size_t look, int *newline)
{
    *newline = 0;
    while (look < size) {
        if (space((unsigned char)sql[look])) {
            if (sql[look++] == '\n') *newline = 1;
        } else if (look + 1 < size && sql[look] == '-' && sql[look + 1] == '-') {
            while (look < size && sql[look] != '\n') look++;
        } else if (look + 1 < size && sql[look] == '/' && sql[look + 1] == '*') {
            look = comment_end(sql, size, look);
            if (look == DB_NONE) return size;
        } else break;
    }
    return look;
}

static void parse_fail(parser_t *p, db_status_t code, const char *message)
{
    if (p->status == DB_OK)
        p->status = db_fail(p->stmt->db, code, p->start, message);
}

/* A U&"..." name takes an optional UESCAPE 'c' into its token. */
static void unicode_name(parser_t *p)
{
    size_t look, i;
    int newline;
    p->name_escape = '\\';
    p->name_end = p->end;
    look = separator_end(p->sql, p->size, p->end, &newline);
    for (i = 0; i < 7 && look + i < p->size; i++)
        if (lower_ascii((unsigned char)p->sql[look + i]) != "uescape"[i]) return;
    if (i < 7 || (look + 7 < p->size && (name_start((unsigned char)p->sql[look + 7]) ||
                                         digit((unsigned char)p->sql[look + 7]))))
        return;
    look = separator_end(p->sql, p->size, look + 7, &newline);
    if (look + 2 >= p->size || p->sql[look] != '\'' || p->sql[look + 2] != '\'' ||
        (look + 3 < p->size && p->sql[look + 3] == '\'') ||
        radix_digit((unsigned char)p->sql[look + 1], 16) >= 0 || p->sql[look + 1] == '+' ||
        p->sql[look + 1] == '\'' || p->sql[look + 1] == '"' || space((unsigned char)p->sql[look + 1])) {
        p->start = look;
        parse_fail(p, DB_SYNTAX, "invalid UESCAPE character");
        return;
    }
    p->name_escape = (unsigned char)p->sql[look + 1];
    p->position = p->end = look + 3;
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
            p->position = comment_end(p->sql, p->size, begin);
            if (p->position == DB_NONE) {
                p->position = p->size;
                p->start = begin;
                parse_fail(p, DB_SYNTAX, "unterminated block comment");
                return;
            }
        } else break;
    }
    p->start = p->position;
    p->quoted = 0;
    p->literal_size = 0;
    p->unicode = 0;
    p->binary = 0;
    p->escapes = 0;
    p->dollar = 0;
    p->token = TK_END;
    if (p->position == p->size) { p->end = p->position; return; }
    ch = (unsigned char)p->sql[p->position++];
    if (ch == '$' && p->position < p->size && digit((unsigned char)p->sql[p->position])) {
        /* $n: a function's n-th parameter (PostgreSQL), a name. */
        while (p->position < p->size && digit((unsigned char)p->sql[p->position])) p->position++;
        p->token = TK_NAME;
        p->end = p->position;
        return;
    }
    if (ch == '$') {
        /* PostgreSQL's dollar quoting: $$...$$ or $tag$...$tag$, the text
         * between taken as it is. */
        size_t tag, at;
        tag = p->position;
        while (tag < p->size && (name_start((unsigned char)p->sql[tag]) || (tag > p->position &&
               digit((unsigned char)p->sql[tag])))) tag++;
        if (tag < p->size && p->sql[tag] == '$') {
            size_t length;
            length = tag + 1 - p->start;
            for (at = tag + 1; at + length <= p->size; at++)
                if (p->sql[at] == '$' && !memcmp(p->sql + at, p->sql + p->start, length)) break;
            if (at + length > p->size) { parse_fail(p, DB_SYNTAX, "unterminated dollar-quoted string"); return; }
            p->dollar = length;
            p->quoted = 1;
            p->token = TK_STRING;
            p->position = at + length;
            p->end = p->position;
            return;
        }
        if (tag > p->position) {
            /* $name: a named parameter (parameter_slot). */
            p->position = tag;
            p->token = TK_PARAMETER;
            p->end = p->position;
            return;
        }
    }
    if ((ch == 'e' || ch == 'E') && p->position < p->size && p->sql[p->position] == '\'') {
        /* E'...': backslash escapes (PostgreSQL). */
        p->escapes = 1;
        ch = (unsigned char)p->sql[p->position++];
    }
    /* U&'...' and U&"..." Unicode escapes (F393, F392) and N'...' national literals. */
    if ((ch == 'u' || ch == 'U') && p->position + 1 < p->size && p->sql[p->position] == '&' &&
        (p->sql[p->position + 1] == '\'' || p->sql[p->position + 1] == '"')) {
        p->unicode = 1;
        p->position += 1;
        ch = (unsigned char)p->sql[p->position++];
    } else if ((ch == 'n' || ch == 'N') && p->position < p->size && p->sql[p->position] == '\'')
        ch = (unsigned char)p->sql[p->position++];
    else if ((ch == 'x' || ch == 'X') && p->position < p->size && p->sql[p->position] == '\'') {
        /* X'...': a binary string literal (5.3), hexadecimal digits. */
        p->binary = 1;
        ch = (unsigned char)p->sql[p->position++];
    }
    if (name_start(ch)) {
        p->token = TK_NAME;
        while (p->position < p->size &&
               (name_start((unsigned char)p->sql[p->position]) ||
                digit((unsigned char)p->sql[p->position]))) p->position++;
    } else if (ch == '\'' || ch == '"' || (ch == '`' && !p->binary && !p->unicode && !p->escapes)) {
        /* `name`: MySQL's delimited identifier, as "name". */
        quote = ch;
        p->quoted = 1;
        p->token = quote == '\'' ? TK_STRING : TK_NAME;
        for (;;) {
            if (p->position == p->size) {
                parse_fail(p, DB_SYNTAX, "unterminated quoted value"); return;
            }
            ch = (unsigned char)p->sql[p->position++];
            if (ch == '\\' && p->escapes) {
                if (p->position < p->size) p->position++;
                continue;
            }
            if (ch == quote) {
                if (p->position < p->size && p->sql[p->position] == quote)
                    p->position++;
                else if (quote == '\'') {
                    /* Literals separated by white space with a newline
                     * continue one another (SQL:2023 5.3). */
                    size_t look;
                    int newline;
                    look = separator_end(p->sql, p->size, p->position, &newline);
                    if (!newline || look >= p->size || p->sql[look] != '\'') break;
                    p->position = look + 1;
                } else break;
            }
        }
    } else if (ch == '0' && radix_literal(p)) {
        if (p->status == DB_OK && p->position < p->size &&
            (name_start((unsigned char)p->sql[p->position]) || digit(p->sql[p->position])))
            parse_fail(p, DB_SYNTAX, "trailing junk after numeric literal");
    } else if (digit(ch) || (ch == '.' && p->position < p->size && digit(p->sql[p->position]))) {
        int separated;
        size_t i, j;
        separated = 0;
        p->token = ch == '.' ? TK_DECIMAL : TK_NUMBER;
        separated_digits(p, &separated);
        if (p->token == TK_NUMBER && p->position < p->size && p->sql[p->position] == '.') {
            p->token = TK_DECIMAL;
            p->position++;
            if (p->position < p->size && digit(p->sql[p->position])) {
                p->position++;
                separated_digits(p, &separated);
            }
        }
        /* An exponent makes an approximate (DOUBLE PRECISION) literal. */
        if (p->position < p->size && (p->sql[p->position] == 'e' || p->sql[p->position] == 'E')) {
            size_t look;
            look = p->position + 1;
            if (look < p->size && (p->sql[look] == '+' || p->sql[look] == '-')) look++;
            if (look < p->size && digit(p->sql[look])) {
                p->token = TK_FLOAT;
                p->position = look + 1;
                separated_digits(p, &separated);
            }
        }
        if (separated) {
            if (p->position - p->start > sizeof(p->literal)) {
                parse_fail(p, DB_LIMIT, "numeric literal too long"); return;
            }
            for (i = p->start, j = 0; i < p->position; i++)
                if (p->sql[i] != '_') p->literal[j++] = p->sql[i];
            p->literal_size = j;
        }
        value = 0;
        for (i = p->start; p->token != TK_DECIMAL && p->token != TK_FLOAT && i < p->position; i++) {
            if (p->sql[i] == '_') continue;
            ch = p->sql[i] - '0';
            if (value <= 2147483648UL) {
                if (value > (2147483648UL - (unsigned long)ch) / 10UL) value = 2147483649UL;
                else value = value * 10UL + (unsigned long)ch;
            }
        }
        if (p->token == TK_NUMBER && value > 2147483647UL) p->token = TK_WIDE;
        p->number = value;
        if (p->position < p->size && name_start((unsigned char)p->sql[p->position]))
            parse_fail(p, DB_SYNTAX, "trailing junk after numeric literal");
    } else {
        switch (ch) {
        case '.': p->token = TK_DOT; break;
        case '?':
            /* ?| and ?& (JSONB), unless ?|| (a parameter, then ||). */
            p->token = TK_PARAMETER;
            if (p->position < p->size && p->sql[p->position] == '&') {
                p->token = TK_EXISTS_ALL;
                p->position++;
            } else if (p->position < p->size && p->sql[p->position] == '|' &&
                       (p->position + 1 >= p->size || p->sql[p->position + 1] != '|')) {
                p->token = TK_EXISTS_ANY;
                p->position++;
            }
            break;
        case '#':
            /* JSONB's #>, #>> and #-. */
            if (p->position < p->size && p->sql[p->position] == '>') {
                p->position++;
                p->token = TK_HASH_ARROW;
                if (p->position < p->size && p->sql[p->position] == '>') {
                    p->position++;
                    p->token = TK_HASH_ARROW_TEXT;
                }
            } else if (p->position < p->size && p->sql[p->position] == '-') {
                p->position++;
                p->token = TK_HASH_MINUS;
            } else parse_fail(p, DB_SYNTAX, "unsupported SQL character");
            break;
        case '(': p->token = TK_LPAREN; break;
        case ')': p->token = TK_RPAREN; break;
        case '[': p->token = TK_LBRACKET; break;
        case ']': p->token = TK_RBRACKET; break;
        case '{': p->token = TK_LBRACE; break;
        case '}': p->token = TK_RBRACE; break;
        case ',': p->token = TK_COMMA; break;
        case ';': p->token = TK_SEMI; break;
        case ':': p->token = TK_COLON; break;
        case '@':
            p->token = TK_AT;
            if (p->position < p->size && p->sql[p->position] == '@') {
                p->token = TK_ATAT;
                p->position++;
            } else if (p->position < p->size && p->sql[p->position] == '>') {
                /* JSONB's @> (contains). */
                p->token = TK_CONTAINS;
                p->position++;
            }
            break;
        case '|':
            if (p->position < p->size && p->sql[p->position]=='|') {
                p->position++; p->token=TK_PIPE;
            } else parse_fail(p,DB_SYNTAX,"expected ||");
            break;
        case '+': p->token = TK_PLUS; break;
        case '-':
            /* JSONB's -> and ->>. */
            p->token = TK_MINUS;
            if (p->position < p->size && p->sql[p->position] == '>') {
                p->position++;
                p->token = TK_ARROW;
                if (p->position < p->size && p->sql[p->position] == '>') {
                    p->position++;
                    p->token = TK_ARROW_TEXT;
                }
            }
            break;
        case '*': p->token = TK_STAR; break;
        case '%': p->token = TK_PERCENT; break;
        case '/': p->token = TK_SLASH; break;
        case '=': p->token = TK_EQ; break;
        case '<':
            p->token = TK_LT;
            if (p->position + 1 < p->size && p->sql[p->position + 1] == '>' &&
                (p->sql[p->position] == '-' || p->sql[p->position] == '=' || p->sql[p->position] == '#' ||
                 p->sql[p->position] == '+')) {
                /* pgvector's distance operators, and MySQL's <=>. */
                p->token = p->sql[p->position] == '-' ? TK_L2 : p->sql[p->position] == '=' ? TK_SPACESHIP :
                           p->sql[p->position] == '#' ? TK_NEG_IP : TK_L1;
                p->position += 2;
            } else if (p->position < p->size && p->sql[p->position] == '=') {
                p->token = TK_LE; p->position++;
            } else if (p->position < p->size && p->sql[p->position] == '>') {
                p->token = TK_NE; p->position++;
            } else if (p->position < p->size && p->sql[p->position] == '@') {
                /* JSONB's <@ (is contained by). */
                p->token = TK_CONTAINED; p->position++;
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
            } else if (p->position < p->size && p->sql[p->position] == '~') {
                p->position++;
                p->token = TK_NOT_TILDE;
                if (p->position < p->size && p->sql[p->position] == '*') { p->token = TK_NOT_TILDE_STAR; p->position++; }
            } else parse_fail(p, DB_SYNTAX, "expected !=");
            break;
        case '~':
            p->token = TK_TILDE;
            if (p->position < p->size && p->sql[p->position] == '*') { p->token = TK_TILDE_STAR; p->position++; }
            break;
        default: parse_fail(p, DB_SYNTAX, "unsupported SQL character"); break;
        }
    }
    p->end = p->position;
    if (p->unicode && p->token == TK_NAME) unicode_name(p);
}

static int followed_by(const parser_t *p, enum token_kind token, const char *word);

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

static void unicode_escapes(parser_t *p, char *text, size_t *length, int escape, size_t offset);

/* E'...' (PostgreSQL): \b \f \n \r \t, \ooo octal, \xhh hexadecimal,
 * \uXXXX and \UXXXXXXXX code points; a backslash before any other
 * character keeps that character. A doubled quote is a quote. */
static char *escaped_text(parser_t *p, char *text, size_t *length)
{
    size_t i, n, end, k;
    unsigned long code;
    int newline;
    char ch;
    i = p->start + 2;
    end = p->end;
    n = 0;
    while (i < end) {
        ch = p->sql[i];
        if (ch == '\'') {
            if (i + 1 < end && p->sql[i + 1] == '\'') { text[n++] = '\''; i += 2; continue; }
            /* A continued segment after white space with a newline. */
            i = separator_end(p->sql, end, i + 1, &newline) + 1;
            continue;
        }
        if (ch != '\\' || i + 1 >= end) { text[n++] = ch; i++; continue; }
        ch = p->sql[++i];
        i++;
        if (ch == 'b') text[n++] = '\b';
        else if (ch == 'f') text[n++] = '\f';
        else if (ch == 'n') text[n++] = '\n';
        else if (ch == 'r') text[n++] = '\r';
        else if (ch == 't') text[n++] = '\t';
        else if (ch >= '0' && ch <= '7') {
            code = (unsigned long)(ch - '0');
            for (k = 0; k < 2 && i < end && p->sql[i] >= '0' && p->sql[i] <= '7'; k++, i++)
                code = code * 8 + (unsigned long)(p->sql[i] - '0');
            text[n++] = (char)(code & 0xFF);
        } else if (ch == 'x' && i < end && radix_digit((unsigned char)p->sql[i], 16) >= 0) {
            code = 0;
            for (k = 0; k < 2 && i < end && radix_digit((unsigned char)p->sql[i], 16) >= 0; k++, i++)
                code = code * 16 + (unsigned long)radix_digit((unsigned char)p->sql[i], 16);
            text[n++] = (char)code;
        } else if (ch == 'u' || ch == 'U') {
            size_t digits;
            digits = ch == 'u' ? 4 : 8;
            code = 0;
            for (k = 0; k < digits; k++, i++) {
                if (i >= end || radix_digit((unsigned char)p->sql[i], 16) < 0) {
                    parse_fail(p, DB_SYNTAX, "invalid Unicode escape");
                    return NULL;
                }
                code = code * 16 + (unsigned long)radix_digit((unsigned char)p->sql[i], 16);
            }
            if (!code || code > 0x10FFFFUL || (code >= 0xD800UL && code <= 0xDFFFUL)) {
                parse_fail(p, DB_SYNTAX, "invalid Unicode escape");
                return NULL;
            }
            if (code < 0x80UL) text[n++] = (char)code;
            else if (code < 0x800UL) {
                text[n++] = (char)(0xC0 | (code >> 6));
                text[n++] = (char)(0x80 | (code & 0x3F));
            } else if (code < 0x10000UL) {
                text[n++] = (char)(0xE0 | (code >> 12));
                text[n++] = (char)(0x80 | ((code >> 6) & 0x3F));
                text[n++] = (char)(0x80 | (code & 0x3F));
            } else {
                text[n++] = (char)(0xF0 | (code >> 18));
                text[n++] = (char)(0x80 | ((code >> 12) & 0x3F));
                text[n++] = (char)(0x80 | ((code >> 6) & 0x3F));
                text[n++] = (char)(0x80 | (code & 0x3F));
            }
        } else text[n++] = ch;
    }
    text[n] = '\0';
    if (length != NULL) *length = n;
    return text;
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
    if (!p->quoted) {
        for (i = p->start; i < p->end; i++) text[n++] = (char)lower_ascii((unsigned char)p->sql[i]);
        if (length != NULL) *length = n;
        return text;
    }
    if (p->dollar) {
        /* $tag$text$tag$: the text as written. */
        n = p->end - p->start - 2 * p->dollar;
        memcpy(text, p->sql + p->start + p->dollar, n);
        text[n] = '\0';
        if (length != NULL) *length = n;
        return text;
    }
    if (p->escapes) return escaped_text(p, text, length);
    /* Skip a U& or N prefix; join continued segments; undouble quotes. */
    for (i = p->start; p->sql[i] != '\'' && p->sql[i] != '"' && p->sql[i] != '`'; i++) {}
    quote = p->sql[i++];
    end = p->unicode && quote == '"' ? p->name_end : p->end;
    while (i < end) {
        if (p->sql[i] != quote) { text[n++] = p->sql[i++]; continue; }
        if (i + 1 < end && p->sql[i + 1] == quote) { text[n++] = (char)quote; i += 2; continue; }
        {
            int newline;
            i = separator_end(p->sql, end, i + 1, &newline) + 1;
        }
    }
    if (p->unicode && quote == '"') {
        unicode_escapes(p, text, &n, p->name_escape, p->start);
        text[n] = '\0';
    }
    if (length != NULL) *length = n;
    return p->status == DB_OK ? text : NULL;
}

/* Decode the escapes of a U&'...' literal in place: \XXXX, \+XXXXXX and
 * a doubled escape character. Each escape is longer than its UTF-8 form. */
static void unicode_escapes(parser_t *p, char *text, size_t *length, int escape, size_t offset)
{
    size_t i, n, digits, k;
    unsigned long code;
    int value;
    for (i = n = 0; i < *length;) {
        if ((unsigned char)text[i] != escape) { text[n++] = text[i++]; continue; }
        if (i + 1 < *length && (unsigned char)text[i + 1] == escape) { text[n++] = (char)escape; i += 2; continue; }
        digits = i + 1 < *length && text[i + 1] == '+' ? 6 : 4;
        k = i + 1 + (digits == 6);
        if (k + digits > *length) goto invalid;
        for (code = 0; digits > 0; digits--, k++) {
            value = radix_digit((unsigned char)text[k], 16);
            if (value < 0) goto invalid;
            code = code * 16UL + (unsigned long)value;
        }
        if (!code || code > 0x10FFFFUL || (code >= 0xD800UL && code <= 0xDFFFUL)) goto invalid;
        if (code < 0x80UL) text[n++] = (char)code;
        else if (code < 0x800UL) {
            text[n++] = (char)(0xC0 | (code >> 6));
            text[n++] = (char)(0x80 | (code & 0x3F));
        } else if (code < 0x10000UL) {
            text[n++] = (char)(0xE0 | (code >> 12));
            text[n++] = (char)(0x80 | ((code >> 6) & 0x3F));
            text[n++] = (char)(0x80 | (code & 0x3F));
        } else {
            text[n++] = (char)(0xF0 | (code >> 18));
            text[n++] = (char)(0x80 | ((code >> 12) & 0x3F));
            text[n++] = (char)(0x80 | ((code >> 6) & 0x3F));
            text[n++] = (char)(0x80 | (code & 0x3F));
        }
        i = k;
    }
    *length = n;
    return;
invalid:
    if (p->status == DB_OK) p->status = db_fail(p->stmt->db, DB_SYNTAX, offset, "invalid Unicode escape");
}

/* A character string literal, with an optional UESCAPE after U&'...'. */
static char *string_literal(parser_t *p, size_t *length)
{
    char *text;
    const char *escape;
    size_t offset, size;
    int unicode, code;
    unicode = p->unicode;
    offset = p->start;
    text = token_text(p, length);
    advance(p);
    if (!unicode || !text) return text;
    code = '\\';
    if (keyword(p, "uescape")) {
        advance(p);
        if (p->token != TK_STRING || p->unicode) { parse_fail(p, DB_SYNTAX, "expected UESCAPE character"); return NULL; }
        escape = token_text(p, &size);
        if (!escape) return NULL;
        if (size != 1 || radix_digit((unsigned char)escape[0], 16) >= 0 || escape[0] == '+' ||
            escape[0] == '\'' || escape[0] == '"' || space((unsigned char)escape[0])) {
            parse_fail(p, DB_SYNTAX, "invalid UESCAPE character"); return NULL;
        }
        code = (unsigned char)escape[0];
        advance(p);
    }
    unicode_escapes(p, text, length, code, offset);
    return p->status == DB_OK ? text : NULL;
}

/* X'...' (5.3): pairs of hexadecimal digits, which spaces may separate;
 * literals separated by a newline continue one another, as for strings. */
static int binary_literal(parser_t *p, db_value_t *out)
{
    char *text, *bytes;
    size_t size, i, n;
    int high, digit_value;
    text = string_literal(p, &size);
    if (!text) return 0;
    bytes = (char *)db_arena_alloc(p->stmt, size / 2 + 1);
    if (!bytes) { p->status = db_alloc_error(p->stmt->db); return 0; }
    n = 0;
    high = -1;
    for (i = 0; i < size; i++) {
        if (space((unsigned char)text[i]) && high < 0) continue;
        digit_value = radix_digit((unsigned char)text[i], 16);
        if (digit_value < 0) {
            parse_fail(p, DB_SYNTAX, "a binary string literal holds pairs of hexadecimal digits");
            return 0;
        }
        if (high < 0) high = digit_value;
        else {
            bytes[n++] = (char)(high * 16 + digit_value);
            high = -1;
        }
    }
    if (high >= 0) {
        parse_fail(p, DB_SYNTAX, "a binary string literal holds pairs of hexadecimal digits");
        return 0;
    }
    db_value_clear(out);
    out->type = DB_BINARY;
    out->u.basic.text.data = bytes;
    out->u.basic.text.size = n;
    return 1;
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

/* "schema.name", the catalog key of name in schema (5.4): at most 63
 * bytes, like every name a snapshot keeps. */
static char *schema_key(parser_t *p, const char *schema, size_t length, const char *name)
{
    char *key;
    size_t n;
    if (p->status != DB_OK) return NULL;
    n = strlen(name);
    if (length + 1 + n > 63) {
        parse_fail(p, DB_LIMIT, "a schema-qualified name has at most 63 bytes"); return NULL;
    }
    key = (char *)db_arena_alloc(p->stmt, length + n + 2);
    if (!key) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memcpy(key, schema, length);
    key[length] = '.';
    memcpy(key + length + 1, name, n + 1);
    return key;
}

/* An information_schema view by name. */
static void info_view(parser_t *p, const char *name, db_info_kind_t *info)
{
    if (!info) parse_fail(p, DB_TYPE, "information_schema is read-only");
    else if (!strcmp(name, "tables")) *info = INFO_TABLES;
    else if (!strcmp(name, "columns")) *info = INFO_COLUMNS;
    else if (!strcmp(name, "table_constraints")) *info = INFO_CONSTRAINTS;
    else if (!strcmp(name, "key_column_usage")) *info = INFO_KEYS;
    else if (!strcmp(name, "check_constraints")) *info = INFO_CHECKS;
    else if (!strcmp(name, "views")) *info = INFO_VIEWS;
    else if (!strcmp(name, "sequences")) *info = INFO_SEQUENCES;
    else if (!strcmp(name, "referential_constraints")) *info = INFO_REFERENTIAL;
    else if (!strcmp(name, "indexes")) *info = INFO_INDEXES;
    else if (!strcmp(name, "routines")) *info = INFO_ROUTINES;
    else if (!strcmp(name, "parameters")) *info = INFO_PARAMETERS;
    else if (!strcmp(name, "triggers")) *info = INFO_TRIGGERS;
    else if (!strcmp(name, "modules")) *info = INFO_MODULES;
    else if (!strcmp(name, "comments")) *info = INFO_COMMENTS;
    else if (!strcmp(name, "collations")) *info = INFO_COLLATIONS;
    else if (!strcmp(name, "character_sets")) *info = INFO_CHARACTER_SETS;
    else if (!strcmp(name, "collation_character_set_applicability")) *info = INFO_COLLATION_APPLICABILITY;
    else if (!strcmp(name, "domains")) *info = INFO_DOMAINS;
    else if (!strcmp(name, "domain_constraints")) *info = INFO_DOMAIN_CONSTRAINTS;
    else if (!strcmp(name, "assertions")) *info = INFO_ASSERTIONS;
    else if (!strcmp(name, "periods")) *info = INFO_PERIODS;
    else if (!strcmp(name, "schemata")) *info = INFO_SCHEMATA;
    else if (!strcmp(name, "element_types")) *info = INFO_ELEMENT_TYPES;
    else if (!strcmp(name, "table_privileges")) *info = INFO_TABLE_PRIVILEGES;
    else if (!strcmp(name, "column_privileges")) *info = INFO_COLUMN_PRIVILEGES;
    else if (!strcmp(name, "usage_privileges")) *info = INFO_USAGE_PRIVILEGES;
    else if (!strcmp(name, "routine_privileges")) *info = INFO_ROUTINE_PRIVILEGES;
    else if (!strcmp(name, "role_table_grants")) *info = INFO_ROLE_TABLE_GRANTS;
    else if (!strcmp(name, "applicable_roles")) *info = INFO_APPLICABLE_ROLES;
    else if (!strcmp(name, "enabled_roles")) *info = INFO_ENABLED_ROLES;
    else if (!strcmp(name, "administrable_role_authorizations")) *info = INFO_ADMINISTRABLE_ROLES;
    else if (!strcmp(name, "sql_features")) *info = INFO_SQL_FEATURES;
    else if (!strcmp(name, "sql_parts")) *info = INFO_SQL_PARTS;
    else if (!strcmp(name, "sql_implementation_info")) *info = INFO_SQL_IMPLEMENTATION_INFO;
    else if (!strcmp(name, "sql_sizing")) *info = INFO_SQL_SIZING;
    else parse_fail(p, DB_NOT_FOUND, "unknown information_schema view");
}

static char *temp_key(parser_t *p, const char *name);

/* [catalog.][schema.]name (5.4, 6.6): the catalog key of a qualified name,
 * or, with *qualified 0, the bare name for the caller to resolve, since a
 * WITH query or a transition table may have it. The catalog is dsadb;
 * public and MODULE (a declared local temporary table's) name bare keys. */
static char *qualified_name(parser_t *p, db_info_kind_t *info, int *qualified)
{
    char *first, *second, *third;
    *qualified = 0;
    first = identifier(p);
    /* The hidden tables of roles and privileges are no statement's. */
    if (p->status == DB_OK && first && first[0] == '.' && !p->stmt->db->internal_auth) {
        parse_fail(p, DB_NOT_FOUND, "unknown table"); return NULL;
    }
    if (p->status == DB_OK && p->token != TK_DOT && info && first &&
        (!strncmp(first, "pg_", 3) || !strncmp(first, "dsadb_", 6)) &&
        !ds_rh_map_contains(&p->stmt->db->catalog, &first)) {
        /* PostgreSQL searches pg_catalog first: pg_class is pg_catalog.pg_class. */
        db_info_kind_t kind;
        kind = db_pg_catalog_view(first);
        if (kind != INFO_NONE) {
            *info = kind;
            *qualified = 1;
            return first;
        }
    }
    if (p->status != DB_OK || p->token != TK_DOT) return first;
    advance(p);
    second = identifier(p);
    if (p->status != DB_OK) return NULL;
    *qualified = 1;
    if (p->token == TK_DOT) {
        advance(p);
        third = identifier(p);
        if (p->status != DB_OK) return NULL;
        if (strcmp(first, "dsadb")) { parse_fail(p, DB_NOT_FOUND, "unknown catalog"); return NULL; }
        first = second;
        second = third;
    }
    if (second[0] == '.' && !p->stmt->db->internal_auth) {
        parse_fail(p, DB_NOT_FOUND, "unknown table"); return NULL;
    }
    if (!strcmp(first, "public") || !strcmp(first, "module")) return second;
    if (!strcmp(first, "pg_temp")) return temp_key(p, second);
    if (!strcmp(first, "information_schema")) {
        info_view(p, second, info);
        return second;
    }
    if (!strcmp(first, "pg_catalog")) {
        /* PostgreSQL's catalog: the views drivers read. */
        db_info_kind_t kind;
        kind = db_pg_catalog_view(second);
        if (kind == INFO_NONE) { parse_fail(p, DB_NOT_FOUND, "unknown pg_catalog view"); return NULL; }
        if (!info) { parse_fail(p, DB_TYPE, "pg_catalog is read-only"); return NULL; }
        *info = kind;
        return second;
    }
    if (!db_schema_exists(p->stmt->db, first, strlen(first))) {
        parse_fail(p, DB_NOT_FOUND, "unknown schema"); return NULL;
    }
    /* Dropping the schema prepares the statement again. */
    p->stmt->db->resolved_names++;
    return schema_key(p, first, strlen(first), second);
}

/* A name in the session's temporary namespace (pg_temp_<n>.name); the
 * bare name in the handle's own. */
static char *temp_key(parser_t *p, const char *name)
{
    char schema[32];
    if (!p->stmt->db->temp_id) {
        char *copy;
        copy = db_arena_copy(p->stmt, name, strlen(name));
        if (!copy) p->status = db_alloc_error(p->stmt->db);
        return copy;
    }
    sprintf(schema, "pg_temp_%lu", p->stmt->db->temp_id);
    return schema_key(p, schema, strlen(schema), name);
}

/* An unqualified name: the session's temporary table if it has one, else
 * the default schema's object if it has one, else public's (4.20: the
 * default schema, then public as a path; PostgreSQL's pg_temp first). */
static char *resolve_name(parser_t *p, char *name)
{
    const char *schema;
    char key[64];
    const char *k;
    char *copy;
    if (!name || p->status != DB_OK) return name;
    p->stmt->db->resolved_names++;
    if (p->stmt->db->temp_id && strlen(name) < 32) {
        sprintf(key, "pg_temp_%lu.%s", p->stmt->db->temp_id, name);
        k = key;
        if (ds_rh_map_contains(&p->stmt->db->catalog, &k)) {
            copy = db_arena_copy(p->stmt, key, strlen(key));
            if (!copy) p->status = db_alloc_error(p->stmt->db);
            return copy;
        }
    }
    schema = db_name_schema(p->stmt->db);
    if (!schema || strlen(schema) + 1 + strlen(name) > 63) return name;
    strcpy(key, schema);
    strcat(key, ".");
    strcat(key, name);
    k = key;
    if (!ds_rh_map_contains(&p->stmt->db->catalog, &k)) return name;
    copy = db_arena_copy(p->stmt, key, strlen(key));
    if (!copy) p->status = db_alloc_error(p->stmt->db);
    return copy;
}

/* The key of an object a statement reads or changes. */
static char *relation_name(parser_t *p, db_info_kind_t *info)
{
    char *name;
    int qualified;
    name = qualified_name(p, info, &qualified);
    return qualified ? name : resolve_name(p, name);
}

/* The key a CREATE gives its object: an unqualified name goes to the
 * default schema. A definition kept as text (a view's query, a function's
 * body, a trigger, an assertion, a domain; defines 1) is read again in the
 * object's schema whenever it is used, so names inside it look there first
 * from the start. A table's LIKE, REFERENCES and AS query keep the
 * statement's scope: they are resolved once. */
static char *object_name(parser_t *p, int defines)
{
    const char *schema;
    char *name, *copy;
    size_t n;
    int qualified;
    name = qualified_name(p, NULL, &qualified);
    if (p->status != DB_OK || !name) return NULL;
    if (!qualified && name[0] == '.' && p->stmt->db->internal_auth) return name;
    if (strchr(qualified ? db_bare_name(name) : name, '.')) {
        parse_fail(p, DB_SYNTAX, "a schema object's name cannot contain '.'"); return NULL;
    }
    schema = p->module_name ? NULL : db_name_schema(p->stmt->db);
    /* The key depends on the default schema: SET SCHEMA prepares it again. */
    if (!qualified) p->stmt->db->resolved_names++;
    if (!qualified && schema) {
        if (!db_schema_exists(p->stmt->db, schema, strlen(schema))) {
            parse_fail(p, DB_NOT_FOUND, "unknown schema"); return NULL;
        }
        name = schema_key(p, schema, strlen(schema), name);
        if (!name) return NULL;
    }
    if (!defines) return name;
    n = db_schema_length(name);
    copy = NULL;
    if (n) {
        copy = db_arena_copy(p->stmt, name, n);
        if (!copy) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    }
    p->stmt->db->scope_schema = copy;
    p->stmt->db->scope_set = 1;
    return name;
}

static db_expr_t *expression(parser_t *p, int minimum);
static int function_call(parser_t *p, db_expr_t *expr);

/* The schema part of [catalog.]schema: public (*bare 1) or an existing
 * schema. */
static int known_schema(parser_t *p, const char *catalog, const char *schema, int *bare)
{
    if (catalog && strcmp(catalog, "dsadb")) { parse_fail(p, DB_NOT_FOUND, "unknown catalog"); return 0; }
    *bare = !strcmp(schema, "public");
    if (*bare || db_schema_exists(p->stmt->db, schema, strlen(schema))) return 1;
    parse_fail(p, DB_NOT_FOUND, "unknown schema");
    return 0;
}

/* After qualifier.name and another '.' or '(' (6.6, 6.38): schema.table.
 * column, catalog.schema.table.column, schema.table.*, or a function
 * called with its schema, [catalog.]schema.function(...). A column keeps
 * the table's name as its qualifier, as a FROM item's alias is its bare
 * name. 0 if no function has the qualified name. */
static int schema_reference(parser_t *p, db_expr_t *expr)
{
    char *parts[4];
    size_t n;
    int bare;
    parts[0] = expr->qualifier;
    parts[1] = expr->name;
    n = 2;
    while (p->status == DB_OK && p->token == TK_DOT) {
        advance(p);
        if (p->token == TK_STAR && n <= 3) {
            /* [catalog.]schema.table.* */
            advance(p);
            if (!known_schema(p, n == 3 ? parts[0] : NULL, parts[n - 2], &bare)) return 1;
            expr->op = OP_STAR;
            expr->qualifier = parts[n - 1];
            expr->name = NULL;
            return 1;
        }
        if (n == 4) { parse_fail(p, DB_SYNTAX, "a name has at most four parts"); return 1; }
        parts[n++] = identifier(p);
    }
    if (p->status != DB_OK) return 1;
    if (p->token == TK_LPAREN) {
        char *key;
        if (n > 3) { parse_fail(p, DB_SYNTAX, "a function name has at most three parts"); return 1; }
        if (!known_schema(p, n == 3 ? parts[0] : NULL, parts[n - 2], &bare)) return 1;
        key = bare ? parts[n - 1] : schema_key(p, parts[n - 2], strlen(parts[n - 2]), parts[n - 1]);
        if (!key) return 1;
        expr->name = key;
        expr->qualifier = NULL;
        p->qualified_call = 1;
        n = (size_t)function_call(p, expr);
        p->qualified_call = 0;
        return (int)n;
    }
    if (n == 2) return 1;
    if (!known_schema(p, n == 4 ? parts[0] : NULL, parts[n - 3], &bare)) return 1;
    expr->qualifier = parts[n - 2];
    expr->name = parts[n - 1];
    return 1;
}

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
    expr->base = p->base_columns;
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

/* Spatial column types: their values are geometries' well-known text. */
static int spatial_type(parser_t *p)
{
    static const char *const names[] = {
        "geometry", "geography", "point", "linestring", "polygon", "multipoint", "multilinestring",
        "multipolygon", "geometrycollection", "geomcollection"
    };
    size_t i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) if (take_keyword(p, names[i])) return 1;
    return 0;
}

static db_type_t temporal_keyword(const parser_t *p)
{
    if (keyword(p,"date")) return DB_DATE;
    if (keyword(p,"time")) return DB_TIME;
    if (keyword(p,"timestamp")) return DB_TIMESTAMP;
    /* MySQL's DATETIME: a TIMESTAMP without a time zone. */
    if (keyword(p,"datetime")) return DB_TIMESTAMP;
    return DB_NULL;
}

/* TIMESTAMPTZ and TIMETZ, as PostgreSQL abbreviates WITH TIME ZONE. */
static db_type_t zoned_keyword(const parser_t *p)
{
    if (keyword(p,"timestamptz")) return DB_TIMESTAMP_TZ;
    if (keyword(p,"timetz")) return DB_TIME_TZ;
    return DB_NULL;
}

static int session_value(const parser_t *p)
{
    return keyword(p, "current_user") || keyword(p, "session_user") || keyword(p, "system_user") ||
           keyword(p, "current_role") || keyword(p, "current_schema") || keyword(p, "current_catalog");
}

static db_type_t clock_keyword(const parser_t *p)
{
    if (keyword(p,"current_date")) return DB_DATE;
    if (keyword(p,"current_time") || keyword(p,"localtime")) return DB_TIME;
    if (keyword(p,"current_timestamp") || keyword(p,"localtimestamp")) return DB_TIMESTAMP;
    return DB_NULL;
}

/* A type name followed by a quoted value is a literal. Otherwise the name
 * stays available for ordinary column and table references. */
static int interval_field(const parser_t *p)
{
    static const char *const names[] = {"year", "month", "day", "hour", "minute", "second"};
    int i;
    for (i = 0; i < 6; i++) if (keyword(p, names[i])) return i + 1;
    return 0;
}

static unsigned char precision_argument(parser_t *p, unsigned long limit, unsigned char fallback)
{
    unsigned char value;
    if (p->token != TK_LPAREN) return fallback;
    advance(p);
    if (p->token != TK_NUMBER || p->number > limit) { parse_fail(p, DB_RANGE, "interval precision out of range"); return 0; }
    value = (unsigned char)p->number;
    advance(p);
    return value;
}

/* An interval qualifier: YEAR [(p)] [TO MONTH] | MONTH [(p)] |
 * DAY [(p)] [TO HOUR | TO MINUTE | TO SECOND [(s)]] | HOUR ... | MINUTE ... |
 * SECOND [(p [, s])]. Leading precisions up to 15 digits are accepted and
 * not enforced. Returns 0 when no field name follows. */
static int interval_qualifier(parser_t *p, int *qualifier, int *fraction)
{
    int start, end;
    start = interval_field(p);
    if (!start) return 0;
    advance(p);
    *fraction = 6;
    if (start == DB_FIELD_SECOND) {
        if (p->token == TK_LPAREN) {
            advance(p);
            if (p->token != TK_NUMBER || p->number > 15) { parse_fail(p, DB_RANGE, "interval precision out of range"); return 1; }
            advance(p);
            if (p->token == TK_COMMA) {
                advance(p);
                if (p->token != TK_NUMBER || p->number > 6) {
                    parse_fail(p, DB_RANGE, "fractional seconds precision must be 0 through 6"); return 1;
                }
                *fraction = (int)p->number;
                advance(p);
            }
            expect(p, TK_RPAREN);
        }
        *qualifier = DB_QUALIFIER(start, start);
        return 1;
    }
    if (p->token == TK_LPAREN) { precision_argument(p, 15, 0); expect(p, TK_RPAREN); }
    end = start;
    if (take_keyword(p, "to")) {
        end = interval_field(p);
        if (end <= start || (start <= DB_FIELD_MONTH) != (end <= DB_FIELD_MONTH)) {
            parse_fail(p, DB_SYNTAX, "invalid interval qualifier"); return 1;
        }
        advance(p);
        if (end == DB_FIELD_SECOND && p->token == TK_LPAREN) {
            *fraction = precision_argument(p, 6, 6);
            expect(p, TK_RPAREN);
        }
    }
    *qualifier = DB_QUALIFIER(start, end);
    return 1;
}

/* INTERVAL 'text' [qualifier]: the qualifier's format, or quantities with
 * units ('1 day 2 hours') whose class decides the type. */
static int interval_literal(parser_t *p, db_value_t *out)
{
    parser_t next;
    char *text;
    size_t size, offset;
    int qualifier, fraction;
    if (!keyword(p, "interval")) return 0;
    next = *p;
    advance(&next);
    if (next.status != DB_OK || next.token != TK_STRING) return 0;
    *p = next;
    offset = p->start;
    text = string_literal(p, &size);
    if (!text) return 1;
    if (interval_qualifier(p, &qualifier, &fraction)) {
        if (p->status != DB_OK) return 1;
        p->status = db_parse_interval(p->stmt->db, text, size, qualifier, offset, out);
        if (p->status == DB_OK) p->status = db_interval_assign(p->stmt->db, qualifier, fraction, out, offset);
    } else p->status = db_parse_interval_units(p->stmt->db, text, size, 0, offset, out);
    return 1;
}

static int temporal_literal(parser_t *p, db_value_t *out)
{
    db_type_t type;
    parser_t next;
    int zoned;
    if (interval_literal(p, out)) return 1;
    /* TIME and TIMESTAMP literals; WITH TIME ZONE, WITHOUT TIME ZONE, or
     * PostgreSQL's TIMETZ and TIMESTAMPTZ, say which. */
    zoned = 0;
    type = temporal_keyword(p);
    if (type == DB_NULL && zoned_keyword(p) != DB_NULL) {
        type = zoned_keyword(p) == DB_TIME_TZ ? DB_TIME : DB_TIMESTAMP;
        zoned = 1;
    }
    if (type == DB_NULL) return 0;
    next = *p;
    advance(&next);
    if ((type == DB_TIME || type == DB_TIMESTAMP) && !zoned && (keyword(&next, "with") || keyword(&next, "without"))) {
        parser_t look;
        int with;
        look = next;
        with = keyword(&look, "with");
        advance(&look);
        if (keyword(&look, "time")) {
            advance(&look);
            if (keyword(&look, "zone")) {
                advance(&look);
                if (look.token == TK_STRING) {
                    next = look;
                    zoned = with ? 1 : -1;
                }
            }
        }
    }
    if (next.status != DB_OK || next.token != TK_STRING) return 0;
    *p = next;
    {
        char *text;
        size_t size, offset;
        offset = p->start;
        text = string_literal(p, &size);
        if (text && type != DB_DATE &&
            (zoned > 0 || (!zoned && db_temporal_zoned(text, size, type == DB_TIMESTAMP))))
            type = type == DB_TIME ? DB_TIME_TZ : DB_TIMESTAMP_TZ;
        if (text) p->status = db_parse_temporal(p->stmt->db, text, size, type, offset, out);
    }
    return 1;
}

static void column_type(parser_t *p, db_column_t *column);
static void collection_suffix(parser_t *p, db_column_t *column);
static db_table_t *domain_type(parser_t *p, db_column_t *column);
static int match_predicate_follows(const parser_t *p);
static int normal_form(parser_t *p);
static void chain_clause(parser_t *p);
static void declare_cursor(parser_t *p);
static void fetch_orientation(parser_t *p);
static int constraint_enforcement(parser_t *p);
static void lob_length(parser_t *p);
static int binary_literal(parser_t *p, db_value_t *out);
static db_expr_t *match_predicate(parser_t *p, db_expr_t *row, size_t width, size_t offset);
static int pattern_call(parser_t *p, db_expr_t *expr);
static void from_clause(parser_t *p);
static db_derived_t *view_source(parser_t *p, db_table_t *view, char *name);
static void through_view(parser_t *p);
static void view_targets(parser_t *p);

/* BINARY [(n)], BINARY VARYING (n), VARBINARY [(n)], BINARY LARGE OBJECT
 * [(n K|M|G)], BLOB [(...)] and BYTEA: octet strings, fixed (padded with
 * X'00') or varying, with a maximum length in octets or none. */
static void binary_type(parser_t *p, db_column_t *column)
{
    int fixed, sized;
    column->type = DB_BINARY;
    column->char_limit = -1;
    column->fixed_char = 0;
    fixed = sized = 0;
    if (take_keyword(p, "blob") || take_keyword(p, "bytea") || take_keyword(p, "tinyblob") ||
        take_keyword(p, "mediumblob") || take_keyword(p, "longblob")) {
        if (p->token == TK_LPAREN) lob_length(p);
        return;
    }
    if (take_keyword(p, "varbinary")) sized = 1;
    else {
        expect_keyword(p, "binary");
        if (take_keyword(p, "large")) {
            expect_keyword(p, "object");
            if (p->token == TK_LPAREN) lob_length(p);
            return;
        }
        if (take_keyword(p, "varying")) sized = 1;
        else fixed = 1;
    }
    column->fixed_char = fixed;
    if (fixed) column->char_limit = 1;
    if (p->status != DB_OK || p->token != TK_LPAREN) return;
    advance(p);
    if (p->token != TK_NUMBER || !p->number || p->number > (unsigned long)DB_INTEGER_MAX) {
        parse_fail(p, DB_RANGE, "binary length must be between 1 and 2147483647");
        return;
    }
    column->char_limit = (long)p->number;
    advance(p);
    take_keyword(p, "octets");
    expect(p, TK_RPAREN);
    (void)sized;
}

/* MySQL's display width, INT(11), or (M, D) after FLOAT and DOUBLE:
 * read and dropped. */
static int display_width(parser_t *p, int pair)
{
    parser_t look;
    look = *p;
    advance(&look);
    if (look.token != TK_NUMBER) return 0;
    advance(&look);
    if (pair && look.token == TK_COMMA) {
        advance(&look);
        if (look.token != TK_NUMBER) return 0;
        advance(&look);
    }
    if (look.token != TK_RPAREN) return 0;
    advance(&look);
    *p = look;
    return 1;
}

static int scalar_target_type(parser_t *p, db_column_t *column)
{
    db_type_t temporal;
    if (keyword(p, "jsonb") && !p->quoted) {
        /* PostgreSQL's jsonb: a document in binary form (jsonb.c). */
        advance(p);
        column->type = DB_JSONB;
        return 1;
    }
    if (keyword(p, "vector") && !p->quoted) {
        /* pgvector's VECTOR [(dimensions)]: DOUBLE PRECISION ARRAY[n]. */
        advance(p);
        column->type = (db_type_t)(DB_ARRAY + DB_DOUBLE);
        column->cardinality = 16000;
        if (p->token == TK_LPAREN) {
            advance(p);
            if (p->status == DB_OK && (p->token != TK_NUMBER || !p->number || p->number > 16000)) {
                parse_fail(p, DB_RANGE, "a vector has 1 to 16000 dimensions");
                return 1;
            }
            column->cardinality = (long)p->number;
            advance(p);
            expect(p, TK_RPAREN);
        }
        return 1;
    }
    if (zoned_keyword(p) != DB_NULL) {
        column->type = zoned_keyword(p);
        column->precision = 6;
        advance(p);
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
        return 1;
    }
    temporal = temporal_keyword(p);
    if (take_keyword(p, "interval")) {
        int qualifier, fraction;
        /* A bare INTERVAL is DAY TO SECOND and reads text with units. */
        if (interval_qualifier(p, &qualifier, &fraction)) {
            column->precision = (unsigned char)qualifier;
            column->scale = (unsigned char)fraction;
        } else {
            column->precision = 0;
            column->scale = 6;
            qualifier = DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND);
        }
        column->type = (db_type_t)db_interval_class(qualifier);
        return 1;
    }
    if (temporal != DB_NULL) {
        int mysql;
        /* MySQL's DATETIME has whole seconds unless it says otherwise. */
        mysql = keyword(p, "datetime");
        column->type = temporal;
        advance(p);
        if (temporal != DB_DATE) {
            column->precision = mysql ? 0 : 6;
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
        } else if (temporal != DB_DATE && keyword(p,"with")) {
            /* WITH TIME ZONE: an instant with its displacement. */
            parser_t look;
            look = *p;
            advance(&look);
            if (keyword(&look, "time")) {
                *p = look;
                advance(p);
                expect_keyword(p,"zone");
                column->type = temporal == DB_TIME ? DB_TIME_TZ : DB_TIMESTAMP_TZ;
            }
        }
    } else if (take_keyword(p, "double")) {
        take_keyword(p, "precision");
        column->type = DB_DOUBLE;
        if (p->token == TK_LPAREN && display_width(p, 1)) return 1;
    } else if (keyword(p, "float") || keyword(p, "float8") || keyword(p, "float4") || keyword(p, "real")) {
        int precise;
        precise = keyword(p, "float");
        advance(p);
        column->type = DB_DOUBLE;
        if (precise && p->token == TK_LPAREN) {
            parser_t look;
            look = *p;
            advance(&look);
            advance(&look);
            if (look.token == TK_COMMA) {
                /* MySQL's FLOAT(M, D): a DOUBLE PRECISION here. */
                display_width(p, 1);
                return 1;
            }
            advance(p);
            if (p->token != TK_NUMBER || !p->number || p->number > 53) {
                parse_fail(p, DB_RANGE, "FLOAT precision must be between 1 and 53"); return 1;
            }
            advance(p);
            expect(p, TK_RPAREN);
        }
    } else if (keyword(p, "binary") || keyword(p, "varbinary") || keyword(p, "blob") || keyword(p, "bytea") ||
               keyword(p, "tinyblob") || keyword(p, "mediumblob") || keyword(p, "longblob")) {
        binary_type(p, column);
    } else if (take_keyword(p, "integer") || take_keyword(p, "int") || take_keyword(p, "int4") ||
               take_keyword(p, "mediumint")) {
        column->type = DB_INTEGER;
        if (p->token == TK_LPAREN) display_width(p, 0);
    } else if (take_keyword(p, "smallint") || take_keyword(p, "int2") || take_keyword(p, "tinyint")) {
        /* PostgreSQL's INT2 and MySQL's TINYINT: SMALLINT. */
        column->type = DB_INTEGER;
        column->smallint = 1;
        if (p->token == TK_LPAREN) display_width(p, 0);
    } else if (take_keyword(p, "bigint") || take_keyword(p, "int8")) {
        column->type = DB_BIGINT;
        if (p->token == TK_LPAREN) display_width(p, 0);
    }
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

/* A literal operand supplied for an omitted clause. */
static db_expr_t *default_operand(parser_t *p, int text, long integer)
{
    db_expr_t *x;
    x = node(p, OP_LITERAL, p->start);
    if (!x) return NULL;
    if (text) {
        x->value.type = DB_TEXT;
        x->value.u.basic.text.data = "";
    } else {
        x->value.type = DB_INTEGER;
        x->value.u.basic.integer = integer;
    }
    return x;
}

/* Operand layouts after subject, pattern and flags (see db_op_t). */
static void regex_operands(parser_t *p, db_expr_t *expr, db_expr_t **v)
{
    db_expr_t *tail;
    size_t i, n;
    n = expr->op == OP_LIKE_REGEX ? 3 : expr->op == OP_OCCURRENCES_REGEX ? 4 :
        expr->op == OP_POSITION_REGEX ? 7 : 6;
    tail = NULL;
    expr->left = NULL;
    expr->index = 0;
    for (i = 0; i < n && p->status == DB_OK; i++) {
        if (!v[i]) {
            /* flags, replacement: ''; start, occurrence: 1; group, AFTER: 0. */
            int text;
            long value;
            text = i == 2 || (expr->op == OP_TRANSLATE_REGEX && i == 3);
            value = i == 3 || i == 4 ? 1 : 0;
            if (expr->op == OP_TRANSLATE_REGEX) value = i == 4 ? 1 : 0;
            v[i] = default_operand(p, text, value);
            if (!v[i]) return;
        }
        v[i]->next = NULL;
        add_arg(expr, &tail, v[i]);
    }
}

/* OCCURRENCES_REGEX, POSITION_REGEX, SUBSTRING_REGEX and TRANSLATE_REGEX
 * (SQL:2023 6.30, 6.31). */
static void regex_call(parser_t *p, db_expr_t *expr)
{
    db_expr_t *v[7];
    parser_t look;
    db_op_t op;
    op = expr->name[0] == 'o' ? OP_OCCURRENCES_REGEX : expr->name[0] == 'p' ? OP_POSITION_REGEX :
         expr->name[0] == 's' ? OP_SUBSTRING_REGEX : OP_TRANSLATE_REGEX;
    expr->op = op;
    memset(v, 0, sizeof(v));
    advance(p);
    if (op == OP_POSITION_REGEX && (keyword(p, "start") || keyword(p, "after"))) {
        look = *p;
        advance(&look);
        if (!keyword(&look, "in") && !keyword(&look, "flag")) {
            v[6] = default_operand(p, 0, keyword(p, "after"));
            advance(p);
        }
    }
    v[1] = expression(p, 41);
    if (take_keyword(p, "flag")) v[2] = expression(p, 41);
    expect_keyword(p, "in");
    v[0] = expression(p, 0);
    if (op == OP_TRANSLATE_REGEX && take_keyword(p, "with")) v[3] = expression(p, 0);
    if (take_keyword(p, "from")) v[op == OP_TRANSLATE_REGEX ? 4 : 3] = expression(p, 0);
    if (take_keyword(p, "using")) {
        if (take_keyword(p, "octets")) expr->value.u.basic.integer |= 1;
        else if (!take_keyword(p, "characters")) parse_fail(p, DB_SYNTAX, "expected CHARACTERS or OCTETS");
    }
    if (op == OP_TRANSLATE_REGEX) expr->value.u.basic.integer |= 2;
    if (op != OP_OCCURRENCES_REGEX && take_keyword(p, "occurrence")) {
        if (op == OP_TRANSLATE_REGEX) {
            if (!take_keyword(p, "all")) {
                expr->value.u.basic.integer &= ~2L;
                v[5] = expression(p, 0);
            }
        } else v[4] = expression(p, 0);
    }
    if ((op == OP_POSITION_REGEX || op == OP_SUBSTRING_REGEX) && take_keyword(p, "group"))
        v[5] = expression(p, 0);
    expect(p, TK_RPAREN);
    if (op == OP_TRANSLATE_REGEX && (expr->value.u.basic.integer & 2) && !v[5])
        v[5] = default_operand(p, 0, 0);
    regex_operands(p, expr, v);
}

/* Oracle-style REGEXP_LIKE, REGEXP_COUNT, REGEXP_INSTR, REGEXP_SUBSTR and
 * REGEXP_REPLACE, mapped onto the standard functions. */
static int regexp_alias(parser_t *p, db_expr_t *expr)
{
    static const struct { const char *name; db_op_t op; size_t hi; int map[7]; } aliases[] = {
        /* map[i]: layout slot of the i-th argument. */
        { "regexp_like", OP_LIKE_REGEX, 3, {0, 1, 2, -1, -1, -1, -1} },
        { "regexp_count", OP_OCCURRENCES_REGEX, 4, {0, 1, 3, 2, -1, -1, -1} },
        { "regexp_instr", OP_POSITION_REGEX, 7, {0, 1, 3, 4, 6, 2, 5} },
        { "regexp_substr", OP_SUBSTRING_REGEX, 6, {0, 1, 3, 4, 2, 5, -1} },
        { "regexp_replace", OP_TRANSLATE_REGEX, 6, {0, 1, 3, 4, 5, 2, -1} }
    };
    db_expr_t *v[7], *arg, *tail;
    size_t i, k;
    for (k = 0; k < sizeof(aliases) / sizeof(aliases[0]); k++)
        if (!strcmp(expr->name, aliases[k].name)) break;
    if (k == sizeof(aliases) / sizeof(aliases[0])) return 0;
    expr->op = aliases[k].op;
    tail = NULL;
    arg_list(p, expr, &tail);
    if (p->status != DB_OK) return 1;
    if (expr->index < 2 || expr->index > aliases[k].hi) {
        parse_fail(p, DB_SYNTAX, "wrong scalar function argument count");
        return 1;
    }
    memset(v, 0, sizeof(v));
    for (i = 0, arg = expr->left; arg; arg = arg->next, i++) v[aliases[k].map[i]] = arg;
    if (expr->op == OP_TRANSLATE_REGEX) {
        expr->value.u.basic.integer = 2;
        if (!v[5]) v[5] = default_operand(p, 0, 0);
    }
    regex_operands(p, expr, v);
    return 1;
}

/* [USING CHARACTERS | OCTETS] (T061): 1 for OCTETS. */
static int length_units(parser_t *p)
{
    if (!take_keyword(p, "using")) return 0;
    if (take_keyword(p, "octets")) return 1;
    expect_keyword(p, "characters");
    return 0;
}

/* A collation's name after COLLATE: an identifier, quoted or not, or a
 * string, schema-qualified or not (the schema is not checked); -1 and an
 * error (42704) when no collation has the name. */
static int collation_clause(parser_t *p)
{
    char *name;
    size_t offset;
    int collation;
    offset = p->start;
    if (p->token == TK_STRING && !p->binary) {
        name = token_text(p, NULL);
        advance(p);
    } else {
        name = identifier(p);
        while (p->status == DB_OK && p->token == TK_DOT) {
            advance(p);
            name = identifier(p);
        }
    }
    if (p->status != DB_OK || !name) return -1;
    collation = db_collation_find(p->stmt->db, name);
    if (collation < 0) {
        p->status = db_fail_state(p->stmt->db, "42704", DB_NOT_FOUND, offset, "unknown collation");
        return -1;
    }
    return collation;
}

/* COLLATE name after a column's or domain's type: the type must be a
 * character string. */
static void column_collation(parser_t *p, db_column_t *column, size_t offset)
{
    int collation;
    collation = collation_clause(p);
    if (collation < 0) return;
    if (column->type != DB_TEXT) {
        p->status = db_fail_state(p->stmt->db, "42804", DB_TYPE, offset, "COLLATE applies to character strings");
        return;
    }
    column->collation = collation;
}

/* The target of CAST (x AS type) or x::type into expr, an OP_CAST or
 * OP_TRY_CAST node whose operand is parsed: the type, then the closing
 * parenthesis when close is set. A domain makes expr OP_DOMAIN over the
 * cast, which must satisfy the domain's constraints. */
static void cast_target(parser_t *p, db_expr_t *expr, int close)
{
    db_column_t target;
    db_table_t *domain;
    int reg;
    memset(&target,0,sizeof(target));
    domain = NULL;
    /* PostgreSQL's pg_catalog.type names the type. */
    if (keyword(p, "pg_catalog") && followed_by(p, TK_DOT, NULL)) {
        advance(p);
        advance(p);
    }
    reg = keyword(p, "regclass") ? PGF_REGCLASS : keyword(p, "regtype") ? PGF_REGTYPE :
          keyword(p, "regnamespace") ? PGF_REGNAMESPACE : keyword(p, "regrole") ? PGF_REGROLE :
          keyword(p, "regproc") || keyword(p, "regprocedure") ? PGF_REGPROC : -1;
    if (reg >= 0 && (expr->op == OP_CAST || expr->op == OP_TRY_CAST) && expr->left) {
        /* oid alias types: a quoted name is the oid of what it names; an
         * oid otherwise reads as the name (as regclass's output is). */
        db_expr_t *operand;
        operand = expr->left;
        advance(p);
        if (close) expect(p, TK_RPAREN);
        if (p->status != DB_OK) return;
        if (operand->op == OP_LITERAL && operand->value.type == DB_TEXT) {
            char name[200];
            size_t n, i, w;
            long oid;
            n = operand->value.u.basic.text.size;
            if (n >= sizeof(name)) n = sizeof(name) - 1;
            for (i = w = 0; i < n; i++)
                if (operand->value.u.basic.text.data[i] != '"') name[w++] = operand->value.u.basic.text.data[i];
            name[w] = '\0';
            p->status = db_pg_lookup_oid(p->stmt->db, reg, name, &oid);
            if (p->status != DB_OK) return;
            expr->op = OP_LITERAL;
            expr->left = NULL;
            expr->index = 0;
            expr->untyped = 0;
            db_value_clear(&expr->value);
            expr->value.type = DB_INTEGER;
            expr->value.u.basic.integer = oid;
            /* Cast on to text, it reads as the name again. */
            expr->name = reg == PGF_REGCLASS ? (char *)"dsadb regclass" : reg == PGF_REGTYPE ? (char *)"dsadb regtype" :
                         reg == PGF_REGNAMESPACE ? (char *)"dsadb regnamespace" :
                         reg == PGF_REGROLE ? (char *)"dsadb regrole" : (char *)"dsadb regproc";
            return;
        }
        expr->op = OP_PG_CATALOG;
        expr->index = 1;
        db_value_clear(&expr->value);
        expr->value.u.basic.integer = reg;
        return;
    }
    if (keyword(p, "oid") || keyword(p, "xid") || keyword(p, "cid") || keyword(p, "regoper")) {
        advance(p);
        target.type = DB_INTEGER;
        goto made;
    }
    if (keyword(p, "name") || (p->token == TK_NAME && p->quoted && p->end - p->start == 6 &&
                               !memcmp(p->sql + p->start, "\"char\"", 6))) {
        /* PostgreSQL's name and its one-byte "char". */
        advance(p);
        target.type = DB_TEXT;
        target.char_limit = -1;
        goto made;
    }
    if ((keyword(p, "tsvector") || keyword(p, "tsquery")) && !p->quoted && expr->op == OP_CAST) {
        /* PostgreSQL's text search types: the text form, checked and
         * written as PostgreSQL writes it. */
        expr->op = keyword(p, "tsvector") ? OP_TSVECTOR_IN : OP_TSQUERY_IN;
        expr->index = 1;
        advance(p);
        if (close) expect(p, TK_RPAREN);
        return;
    }
    if (take_keyword(p,"text") || take_keyword(p, "regconfig")) target.type = DB_TEXT;
    else if (take_keyword(p,"boolean") || take_keyword(p,"bool")) target.type = DB_BOOLEAN;
    else if (keyword(p, "varchar") || keyword(p, "character") || keyword(p, "char") || keyword(p, "nchar") ||
             keyword(p, "nvarchar") || keyword(p, "national") || keyword(p, "clob") || keyword(p, "nclob") ||
             keyword(p, "uuid"))
        column_type(p, &target);
    else if (!scalar_target_type(p,&target) && !(domain = domain_type(p, &target)) && p->status == DB_OK)
        parse_fail(p,DB_SYNTAX,"expected CAST target type");
made:
    if (!domain) collection_suffix(p, &target);
    if (target.type == DB_TEXT && expr->op == OP_CAST && expr->left && expr->left->op == OP_LITERAL &&
        expr->left->name && !strncmp(expr->left->name, "dsadb reg", 9) && !expr->left->next) {
        /* 'name'::regclass::text: the name, as regclass writes it. */
        const char *kind;
        kind = expr->left->name + 9;
        expr->op = OP_PG_CATALOG;
        expr->index = 1;
        db_value_clear(&expr->value);
        expr->value.u.basic.integer = !strcmp(kind, "class") ? PGF_REGCLASS : !strcmp(kind, "type") ? PGF_REGTYPE :
                                      !strcmp(kind, "namespace") ? PGF_REGNAMESPACE :
                                      !strcmp(kind, "role") ? PGF_REGROLE : PGF_REGPROC;
        if (close) expect(p, TK_RPAREN);
        return;
    }
    expr->value.type = target.type;
    expr->value.u.cast.precision = target.precision;
    expr->value.u.cast.scale = target.scale;
    expr->value.u.cast.smallint = (unsigned char)target.smallint;
    expr->value.u.cast.fixed_char = (unsigned char)target.fixed_char;
    expr->value.u.cast.char_limit = target.char_limit;
    expr->value.u.cast.cardinality = target.cardinality;
    if (close) expect(p,TK_RPAREN);
    if (domain && p->status == DB_OK) {
        db_expr_t *cast;
        db_stmt_t *rules;
        if (expr->op == OP_TRY_CAST) { parse_fail(p, DB_TYPE, "TRY_CAST cannot target a domain"); return; }
        cast = node(p, OP_CAST, expr->offset);
        if (!cast) return;
        *cast = *expr;
        cast->next = NULL;
        p->status = db_domain_rules(p->stmt->db, domain, &rules);
        if (p->status != DB_OK) return;
        if (ds_vec_push(&p->stmt->domain_rules, &rules) != DS_OK) {
            db_finalize(rules);
            p->status = db_alloc_error(p->stmt->db);
            return;
        }
        expr->op = OP_DOMAIN;
        expr->index = 1;
        expr->left = cast;
        db_value_clear(&expr->value);
        expr->value.u.rules = rules;
    }
}

/* A datepart of SQL Server's DATEADD and DATEDIFF: a unit's name or its
 * abbreviation; UNIT_INVALID otherwise. */
static db_time_unit_t datepart_unit(const parser_t *p)
{
    static const struct { const char *name; db_time_unit_t unit; } parts[] = {
        {"yy", UNIT_YEAR}, {"yyyy", UNIT_YEAR}, {"qq", UNIT_QUARTER}, {"q", UNIT_QUARTER},
        {"mm", UNIT_MONTH}, {"m", UNIT_MONTH}, {"wk", UNIT_WEEK}, {"ww", UNIT_WEEK},
        {"dd", UNIT_DAY}, {"d", UNIT_DAY}, {"dy", UNIT_DAY}, {"y", UNIT_DAY}, {"dayofyear", UNIT_DAY},
        {"hh", UNIT_HOUR}, {"mi", UNIT_MINUTE}, {"n", UNIT_MINUTE}, {"ss", UNIT_SECOND}, {"s", UNIT_SECOND},
        {"ms", UNIT_MILLISECOND}, {"mcs", UNIT_MICROSECOND}
    };
    size_t i;
    if (p->token != TK_NAME || p->quoted) return UNIT_INVALID;
    for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        if (keyword(p, parts[i].name)) return parts[i].unit;
    return db_time_unit(p->sql + p->start, p->end - p->start);
}

/* A node applying op to one operand, as a one-argument function. */
static db_expr_t *unary_call(parser_t *p, db_op_t op, db_expr_t *operand, size_t offset)
{
    db_expr_t *call, *tail;
    call = node(p, op, offset);
    if (!call || !operand) return NULL;
    tail = NULL;
    add_arg(call, &tail, operand);
    return call;
}

/* Calls spelled in other engines' ways, rewritten here: Oracle's DECODE,
 * SQL Server's DATEADD and DATEDIFF, MySQL's DATEDIFF, DATE_ADD,
 * DATE_SUB, DAYOFWEEK, WEEKDAY, DAYNAME and MONTHNAME. 1 when the name
 * was one of them. */
/* Arguments of the call whose ( is current, counted ahead. */
static size_t call_arguments(const parser_t *p)
{
    parser_t look;
    size_t depth, n;
    look = *p;
    advance(&look);
    if (look.token == TK_RPAREN) return 0;
    depth = 0;
    n = 1;
    while (look.status == DB_OK && look.token != TK_END) {
        if (look.token == TK_LPAREN || look.token == TK_LBRACKET) depth++;
        else if (look.token == TK_RPAREN || look.token == TK_RBRACKET) {
            if (!depth) break;
            depth--;
        } else if (!depth && look.token == TK_COMMA) n++;
        advance(&look);
    }
    return n;
}

/* Put argument k where the template says "$k" (once each). */
static int macro_substitute(db_expr_t *e, db_expr_t **args, size_t n, unsigned char *used, size_t depth)
{
    db_expr_t *next;
    size_t k;
    if (depth > 64) return 0;
    for (; e; e = e->next) {
        if (e->op == OP_COLUMN && !e->qualifier && e->name && e->name[0] == '$' && e->name[1] >= '1' &&
            e->name[1] <= '9' && !e->name[2]) {
            k = (size_t)(e->name[1] - '1');
            if (k >= n || used[k]) return 0;
            used[k] = 1;
            next = e->next;
            *e = *args[k];
            e->next = next;
            continue;
        }
        if (!macro_substitute(e->left, args, n, used, depth + 1)) return 0;
        if (e->right && !macro_substitute(e->right, args, n, used, depth + 1)) return 0;
    }
    return 1;
}

/* MySQL's DATE_FORMAT and STR_TO_DATE format: the format model TO_CHAR
 * and TO_TIMESTAMP read (format.c). *timed when it has time fields. */
static char *mysql_format(parser_t *p, const char *format, int *timed)
{
    static const struct { char c; const char *model; int time; } map[] = {
        {'Y', "YYYY", 0}, {'y', "YY", 0}, {'m', "MM", 0}, {'c', "FMMM", 0}, {'d', "DD", 0}, {'e', "FMDD", 0},
        {'H', "HH24", 1}, {'k', "FMHH24", 1}, {'h', "HH12", 1}, {'I', "HH12", 1}, {'l', "FMHH12", 1},
        {'i', "MI", 1}, {'s', "SS", 1}, {'S', "SS", 1}, {'f', "US", 1}, {'p', "AM", 1},
        {'M', "FMMonth", 0}, {'b', "Mon", 0}, {'W', "FMDay", 0}, {'a', "Dy", 0}, {'j', "DDD", 0},
        {'T', "HH24:MI:SS", 1}, {'r', "HH12:MI:SS AM", 1}
    };
    text_buffer_t b;
    const char *c;
    char *out;
    size_t i;
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    *timed = 0;
    for (c = format; *c; c++) {
        if (*c == '%' && c[1]) {
            c++;
            if (*c == '%') { text_put(&b, "%"); continue; }
            for (i = 0; i < sizeof(map) / sizeof(map[0]) && map[i].c != *c; i++) {}
            if (i == sizeof(map) / sizeof(map[0])) {
                db_free(p->stmt->db, b.data);
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start,
                                          "unsupported MySQL format specifier");
                return NULL;
            }
            text_put(&b, map[i].model);
            if (map[i].time) *timed = 1;
        } else if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')) {
            /* Letters and digits are text in a format model when quoted. */
            text_put(&b, "\"");
            text_add(&b, c, 1);
            text_put(&b, "\"");
        } else text_add(&b, c, 1);
    }
    if (b.failed) { db_free(p->stmt->db, b.data); p->status = db_alloc_error(p->stmt->db); return NULL; }
    out = db_arena_copy(p->stmt, b.data ? b.data : "", b.size);
    db_free(p->stmt->db, b.data);
    if (!out) p->status = db_alloc_error(p->stmt->db);
    return out;
}

/* Other engines' functions written in standard SQL. In a template "$k"
 * stands for the k-th argument, which it uses once: the arguments are
 * read where they are written, so their parameters keep their places. */
static int compat_call(parser_t *p, db_expr_t *expr)
{
    static const struct { const char *name; size_t count; const char *body; } macros[] = {
        { "log2", 1, "LOG(2, \"$1\")" },
        { "div", 2, "(\"$1\" DIV \"$2\")" },
        { "len", 1, "CHAR_LENGTH(RTRIM(\"$1\"))" },
        { "locate", 2, "POSITION(\"$1\" IN \"$2\")" },
        { "charindex", 2, "POSITION(\"$1\" IN \"$2\")" },
        { "ucase", 1, "UPPER(\"$1\")" }, { "lcase", 1, "LOWER(\"$1\")" },
        { "space", 1, "REPEAT(' ', \"$1\")" },
        { "char", 1, "CHR(\"$1\")" },
        { "database", 0, "CURRENT_SCHEMA" }, { "schema", 0, "CURRENT_SCHEMA" },
        { "version", 0, "'DSA DB " DB_VERSION "'" },
        { "current_database", 0, "'dsadb'" }, { "current_catalog", 0, "'dsadb'" },
        { "current_schemas", 1, "CASE WHEN \"$1\" THEN ARRAY['pg_catalog', CURRENT_SCHEMA] "
          "ELSE ARRAY[CURRENT_SCHEMA] END" },
        { "pg_my_temp_schema", 0, "0" },
        { "pg_is_other_temp_schema", 1, "(\"$1\" < 0)" },
        { "has_table_privilege", 2, "(\"$1\" IS NOT NULL AND \"$2\" IS NOT NULL)" },
        { "has_schema_privilege", 2, "(\"$1\" IS NOT NULL AND \"$2\" IS NOT NULL)" },
        { "has_database_privilege", 2, "(\"$1\" IS NOT NULL AND \"$2\" IS NOT NULL)" },
        { "inet_server_addr", 0, "CAST(NULL AS VARCHAR)" }, { "inet_server_port", 0, "CAST(NULL AS INTEGER)" },
        { "curdate", 0, "CURRENT_DATE" },
        { "curtime", 0, "LOCALTIME" },
        { "getdate", 0, "LOCALTIMESTAMP" }, { "sysdatetime", 0, "LOCALTIMESTAMP" },
        { "sysdate", 0, "LOCALTIMESTAMP" },
        { "statement_timestamp", 0, "CURRENT_TIMESTAMP" }, { "transaction_timestamp", 0, "CURRENT_TIMESTAMP" },
        { "newid", 0, "UUID()" },
        { "isnull", 1, "(\"$1\" IS NULL)" }, { "isnull", 2, "COALESCE(\"$1\", \"$2\")" },
        { "pg_typeof", 1, "TYPEOF(\"$1\")" },
        { "eomonth", 1, "LAST_DAY(\"$1\")" }, { "eomonth", 2, "LAST_DAY(ADD_MONTHS(\"$1\", \"$2\"))" },
        { "unix_timestamp", 0, "CAST(EXTRACT(EPOCH FROM LOCALTIMESTAMP) AS BIGINT)" },
        { "unix_timestamp", 1, "CAST(EXTRACT(EPOCH FROM \"$1\") AS BIGINT)" },
        { "unixepoch", 0, "CAST(EXTRACT(EPOCH FROM LOCALTIMESTAMP) AS BIGINT)" },
        { "unixepoch", 1, "CAST(EXTRACT(EPOCH FROM \"$1\") AS BIGINT)" },
        { "from_unixtime", 1, "(TIMESTAMP '1970-01-01 00:00:00' + \"$1\" * INTERVAL '1' SECOND)" },
        { "to_timestamp", 1, "(TIMESTAMP '1970-01-01 00:00:00' + \"$1\" * INTERVAL '1' SECOND)" },
        { "sha2", 2, "CASE WHEN \"$2\" IN (0, 256) THEN ENCODE(SHA256(\"$1\"), 'hex') END" },
        { "quote_literal", 1, "('''' || REPLACE(CAST(\"$1\" AS VARCHAR(65535)), '''', '''''') || '''')" },
        { "quote_nullable", 1,
          "COALESCE('''' || REPLACE(CAST(\"$1\" AS VARCHAR(65535)), '''', '''''') || '''', 'NULL')" },
        { "date_format", 2, NULL }, { "str_to_date", 2, NULL }
    };
    db_expr_t *args[9], *tree, *next;
    unsigned char used[9];
    const char *body;
    char *made;
    parser_t q;
    size_t i, n;
    if (p->token != TK_LPAREN) return 0;
    for (i = 0; i < sizeof(macros) / sizeof(macros[0]) && strcmp(macros[i].name, expr->name); i++) {}
    if (i == sizeof(macros) / sizeof(macros[0])) return 0;
    n = call_arguments(p);
    for (; i < sizeof(macros) / sizeof(macros[0]) && !strcmp(macros[i].name, expr->name); i++)
        if (macros[i].count == n) break;
    if (i == sizeof(macros) / sizeof(macros[0]) || strcmp(macros[i].name, expr->name)) return 0;
    body = macros[i].body;
    made = NULL;
    advance(p);
    for (i = 0; i < n && p->status == DB_OK; i++) {
        if (i) expect(p, TK_COMMA);
        if (p->status != DB_OK) break;
        if (!body && i == 1) {
            /* A MySQL format: a string literal, rewritten as a format model. */
            char *format, *model, *at;
            const char *c;
            int timed;
            if (p->token != TK_STRING || p->binary) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start,
                                          "the format is a string literal");
                return 1;
            }
            format = token_text(p, NULL);
            if (!format) return 1;
            model = mysql_format(p, format, &timed);
            if (!model) return 1;
            advance(p);
            made = (char *)db_arena_alloc(p->stmt, strlen(model) * 2 + 48);
            if (!made) { p->status = db_alloc_error(p->stmt->db); return 1; }
            strcpy(made, !strcmp(expr->name, "date_format") ? "TO_CHAR(\"$1\", '" :
                         timed ? "TO_TIMESTAMP(\"$1\", '" : "TO_DATE(\"$1\", '");
            at = made + strlen(made);
            for (c = model; *c; c++) {
                *at++ = *c;
                if (*c == '\'') *at++ = '\'';
            }
            strcpy(at, "')");
            continue;
        }
        args[i] = expression(p, 0);
    }
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return 1;
    if (!body) {
        body = made;
        n = 1;
    }
    q = *p;
    q.sql = body;
    q.size = strlen(body);
    q.position = 0;
    advance(&q);
    tree = expression(&q, 0);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_ERROR, "invalid compatibility template");
    if (q.status != DB_OK) { p->status = q.status; return 1; }
    memset(used, 0, sizeof(used));
    if (!macro_substitute(tree, args, n, used, 0)) { parse_fail(p, DB_ERROR, "invalid compatibility template"); return 1; }
    for (i = 0; i < n; i++)
        if (!used[i]) { parse_fail(p, DB_ERROR, "invalid compatibility template"); return 1; }
    next = expr->next;
    *expr = *tree;
    expr->next = next;
    return 1;
}

static int foreign_call(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail, *first, *second, *arg, *next, *test, *operand;
    db_time_unit_t unit;
    parser_t look;
    if (!strcmp(expr->name, "decode")) {
        /* DECODE (x, search, result, ..., [default]): the first search
         * IS NOT DISTINCT FROM x gives its result, so NULL finds NULL.
         * Two arguments are PostgreSQL's DECODE (text, format). */
        expr->op = OP_DECODE;
        tail = NULL;
        arg_list(p, expr, &tail);
        if (p->status != DB_OK || expr->index == 2) return 1;
        if (expr->index < 3) { parse_fail(p, DB_SYNTAX, "wrong scalar function argument count"); return 1; }
        first = expr->left;
        next = first->next;
        first->next = NULL;
        expr->op = OP_EXTENDED_CASE;
        expr->left = NULL;
        expr->index = 0;
        tail = NULL;
        add_arg(expr, &tail, first);
        while (next && p->status == DB_OK) {
            arg = next;
            next = arg->next;
            arg->next = NULL;
            if (!next) { add_arg(expr, &tail, arg); return 1; }
            test = node(p, OP_NOT_DISTINCT, arg->offset);
            operand = node(p, OP_CASE_VALUE, arg->offset);
            if (!test || !operand) return 1;
            test->left = operand;
            test->right = arg;
            add_arg(expr, &tail, test);
            arg = next;
            next = arg->next;
            arg->next = NULL;
            add_arg(expr, &tail, arg);
        }
        add_arg(expr, &tail, node(p, OP_LITERAL, expr->offset));
        return 1;
    }
    if (!strcmp(expr->name, "dateadd") || !strcmp(expr->name, "datediff")) {
        advance(p);
        unit = datepart_unit(p);
        look = *p;
        advance(&look);
        tail = NULL;
        if (unit != UNIT_INVALID && look.token == TK_COMMA) {
            /* DATEADD (part, n, d) is TIMESTAMPADD; DATEDIFF (part, a, b)
             * counts part's boundaries from a to b. */
            *p = look;
            advance(p);
            expr->op = !strcmp(expr->name, "dateadd") ? OP_TIMESTAMPADD : OP_DATEDIFF;
            expr->value.u.basic.integer = unit;
            add_arg(expr, &tail, expression(p, 0));
            expect(p, TK_COMMA);
            add_arg(expr, &tail, expression(p, 0));
            expect(p, TK_RPAREN);
            return 1;
        }
        if (!strcmp(expr->name, "dateadd")) { parse_fail(p, DB_SYNTAX, "expected a datepart"); return 1; }
        /* MySQL's DATEDIFF (a, b): the days from b to a. */
        first = node(p, OP_CAST, p->start);
        if (!first) return 1;
        first->index = 1;
        first->left = expression(p, 0);
        first->value.type = DB_DATE;
        expect(p, TK_COMMA);
        second = node(p, OP_CAST, p->start);
        if (!second) return 1;
        second->index = 1;
        second->left = expression(p, 0);
        second->value.type = DB_DATE;
        expect(p, TK_RPAREN);
        expr->op = OP_SUB;
        expr->left = first;
        expr->right = second;
        return 1;
    }
    if (!strcmp(expr->name, "date_add") || !strcmp(expr->name, "date_sub") || !strcmp(expr->name, "adddate") ||
        !strcmp(expr->name, "subdate")) {
        /* DATE_ADD (d, INTERVAL ...) is d + INTERVAL ...; a number is days. */
        expr->op = expr->name[0] == 'a' || expr->name[5] == 'a' ? OP_ADD : OP_SUB;
        advance(p);
        expr->left = expression(p, 0);
        expect(p, TK_COMMA);
        expr->right = expression(p, 0);
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "dayofweek") || !strcmp(expr->name, "weekday")) {
        /* DAYOFWEEK: 1 for Sunday to 7; WEEKDAY: 0 for Monday to 6. */
        int week;
        week = !strcmp(expr->name, "dayofweek");
        advance(p);
        expr->op = week ? OP_ADD : OP_SUB;
        expr->left = unary_call(p, week ? OP_DOW : OP_ISODOW, expression(p, 0), expr->offset);
        expr->right = node(p, OP_LITERAL, expr->offset);
        if (expr->right) {
            expr->right->value.type = DB_INTEGER;
            expr->right->value.u.basic.integer = 1;
        }
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "array_length") || !strcmp(expr->name, "array_upper") ||
        !strcmp(expr->name, "array_lower")) {
        /* PostgreSQL's (array, 1): NULLIF (CARDINALITY (a), 0), and 1 or NULL
         * for the lower bound; arrays here have one dimension. */
        db_expr_t *count, *zero;
        int lower;
        lower = !strcmp(expr->name, "array_lower");
        advance(p);
        count = unary_call(p, OP_CARDINALITY, expression(p, 0), expr->offset);
        expect(p, TK_COMMA);
        if (p->status == DB_OK && (p->token != TK_NUMBER || p->number != 1)) {
            parse_fail(p, DB_SYNTAX, "arrays have one dimension: the dimension must be 1"); return 1;
        }
        advance(p);
        expect(p, TK_RPAREN);
        if (lower) count = unary_call(p, OP_SIGN, count, expr->offset);
        zero = node(p, OP_LITERAL, expr->offset);
        if (!zero || !count) return 1;
        zero->value.type = DB_INTEGER;
        zero->value.u.basic.integer = 0;
        expr->op = OP_NULLIF;
        tail = NULL;
        add_arg(expr, &tail, count);
        add_arg(expr, &tail, zero);
        return 1;
    }
    if (!strcmp(expr->name, "array_append") || !strcmp(expr->name, "array_prepend") ||
        !strcmp(expr->name, "array_cat")) {
        /* a || ARRAY[x], ARRAY[x] || a and a || b. */
        int kind;
        kind = !strcmp(expr->name, "array_append") ? 0 : !strcmp(expr->name, "array_prepend") ? 1 : 2;
        advance(p);
        first = expression(p, 0);
        expect(p, TK_COMMA);
        second = expression(p, 0);
        expect(p, TK_RPAREN);
        if (p->status != DB_OK) return 1;
        if (kind == 0) second = unary_call(p, OP_ARRAY, second, expr->offset);
        if (kind == 1) first = unary_call(p, OP_ARRAY, first, expr->offset);
        expr->op = OP_PIPE;
        tail = NULL;
        add_arg(expr, &tail, first);
        add_arg(expr, &tail, second);
        return 1;
    }
    if (!strcmp(expr->name, "dayname") || !strcmp(expr->name, "monthname")) {
        /* The name in English, as TO_CHAR (d, 'FMDay') or 'FMMonth'. */
        advance(p);
        expr->op = OP_TO_CHAR;
        tail = NULL;
        add_arg(expr, &tail, expression(p, 0));
        second = node(p, OP_LITERAL, expr->offset);
        if (second) {
            second->value.type = DB_TEXT;
            second->value.u.basic.text.data = expr->name[0] == 'd' ? "FMDay" : "FMMonth";
            second->value.u.basic.text.size = expr->name[0] == 'd' ? 5 : 7;
        }
        add_arg(expr, &tail, second);
        expect(p, TK_RPAREN);
        return 1;
    }
    return 0;
}

/* MATCH (columns) AGAINST: the parenthesized list, then AGAINST. */
static int against_follows(const parser_t *p)
{
    parser_t look;
    size_t depth;
    if (p->token != TK_LPAREN) return 0;
    look = *p;
    depth = 0;
    do {
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN) depth--;
        advance(&look);
    } while (look.status == DB_OK && depth && look.token != TK_END);
    return look.status == DB_OK && keyword(&look, "against");
}

/* MySQL's MATCH (columns) AGAINST (text [IN NATURAL LANGUAGE MODE |
 * IN BOOLEAN MODE] [WITH QUERY EXPANSION]): the relevance of the
 * columns' words, a DOUBLE (above zero as a condition). */
static void match_against(parser_t *p, db_expr_t *expr)
{
    db_expr_t *mode, *columns, *query, *tail_column, *column;
    size_t count;
    expr->op = OP_MATCH_AGAINST;
    expr->index = 0;
    advance(p);
    columns = tail_column = NULL;
    count = 0;
    while (p->status == DB_OK) {
        column = expression(p, 0);
        if (!column) return;
        if (tail_column) tail_column->next = column;
        else columns = column;
        tail_column = column;
        count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    expect_keyword(p, "against");
    expect(p, TK_LPAREN);
    query = expression(p, 45);
    mode = node(p, OP_LITERAL, p->start);
    if (!query || !mode) return;
    mode->value.type = DB_INTEGER;
    mode->value.u.basic.integer = 0;
    if (take_keyword(p, "in")) {
        if (take_keyword(p, "boolean")) mode->value.u.basic.integer = 1;
        else {
            expect_keyword(p, "natural");
            expect_keyword(p, "language");
        }
        expect_keyword(p, "mode");
    }
    if (p->status == DB_OK && take_keyword(p, "with")) {
        expect_keyword(p, "query");
        expect_keyword(p, "expansion");
    }
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    expr->left = mode;
    mode->next = query;
    query->next = columns;
    expr->index = count + 2;
}

/* A pg_catalog function's name at the token (in FROM, a row of its value). */
static int pg_function_named(const parser_t *p)
{
    char name[64];
    size_t n, k;
    n = p->end - p->start;
    if (n >= sizeof(name)) return 0;
    for (k = 0; k < n; k++) name[k] = (char)tolower((unsigned char)p->sql[p->start + k]);
    name[n] = '\0';
    for (k = 0; k < 4; k++)
        if (db_pg_function(name, k) >= 0) return 1;
    return 0;
}

/* pg_catalog's functions (pg_catalog.c), by name: format_type,
 * pg_get_indexdef, pg_get_constraintdef, ... */
static int pg_catalog_call(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail;
    int code;
    if (db_pg_function(expr->name, 0) < 0 && db_pg_function(expr->name, 1) < 0 && db_pg_function(expr->name, 2) < 0 &&
        db_pg_function(expr->name, 3) < 0)
        return 0;
    expr->op = OP_PG_CATALOG;
    tail = NULL;
    if (followed_by(p, TK_RPAREN, NULL)) {
        advance(p);
        advance(p);
    } else arg_list(p, expr, &tail);
    if (p->status != DB_OK) return 1;
    code = db_pg_function(expr->name, expr->index);
    if (code < 0) {
        parse_fail(p, DB_SYNTAX, "wrong argument count for a pg_catalog function");
        return 1;
    }
    db_value_clear(&expr->value);
    expr->value.u.basic.integer = code;
    return 1;
}

/* The CQL front end's functions (cql_functions.c): cql_token and the others. */
static int cql_call(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail;
    int code;
    if (strncmp(expr->name, "cql_", 4) || db_cql_function(expr->name, 0) == -1) return 0;
    expr->op = OP_CQL;
    tail = NULL;
    if (followed_by(p, TK_RPAREN, NULL)) {
        advance(p);
        advance(p);
    } else arg_list(p, expr, &tail);
    if (p->status != DB_OK) return 1;
    code = db_cql_function(expr->name, expr->index);
    if (code < 0) {
        parse_fail(p, DB_SYNTAX, "wrong argument count for a CQL function");
        return 1;
    }
    db_value_clear(&expr->value);
    expr->value.u.basic.integer = code;
    return 1;
}

/* Advisory locks (advisory.c): pg_advisory_lock and the others. */
static int advisory_call(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail;
    int code;
    if (db_advisory_function(expr->name, 0) < 0 && db_advisory_function(expr->name, 1) < 0 &&
        db_advisory_function(expr->name, 2) < 0)
        return 0;
    expr->op = OP_ADVISORY;
    p->advisory = 1;
    tail = NULL;
    if (followed_by(p, TK_RPAREN, NULL)) {
        advance(p);
        advance(p);
    } else arg_list(p, expr, &tail);
    if (p->status != DB_OK) return 1;
    code = db_advisory_function(expr->name, expr->index);
    if (code < 0) {
        parse_fail(p, DB_SYNTAX, "wrong argument count for an advisory lock function");
        return 1;
    }
    db_value_clear(&expr->value);
    expr->value.u.basic.integer = code;
    return 1;
}

/* The shared CAST representation lets JSON_VALUE use the same precision,
 * conversion diagnostics and character width rules as an explicit cast. */
static void sql_json_call(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail;
    db_column_t target;
    int seen_empty, seen_error, policy;
    tail = NULL;
    seen_empty = seen_error = 0;
    expr->op = !strcmp(expr->name, "json_value") ? OP_JSON_VALUE :
               !strcmp(expr->name, "json_query") ? OP_JSON_QUERY : OP_JSON_EXISTS;
    expr->value.type = expr->op == OP_JSON_EXISTS ? DB_BOOLEAN : DB_TEXT;
    advance(p);
    add_arg(expr, &tail, expression(p, 0));
    expect(p, TK_COMMA);
    add_arg(expr, &tail, expression(p, 0));
    if (expr->op == OP_JSON_VALUE && take_keyword(p, "returning")) {
        memset(&target, 0, sizeof(target));
        if (take_keyword(p, "text")) target.type = DB_TEXT;
        else if (take_keyword(p, "boolean")) target.type = DB_BOOLEAN;
        else if (keyword(p, "varchar") || keyword(p, "char") || keyword(p, "character"))
            column_type(p, &target);
        else if (!scalar_target_type(p, &target))
            parse_fail(p, DB_SYNTAX, "expected JSON_VALUE RETURNING type");
        if (p->status == DB_OK && target.type != DB_TEXT && target.type != DB_BOOLEAN &&
            !db_is_numeric(target.type))
            parse_fail(p, DB_TYPE, "unsupported JSON_VALUE RETURNING type");
        expr->value.type = target.type;
        expr->value.u.cast.precision = target.precision;
        expr->value.u.cast.scale = target.scale;
        expr->value.u.cast.smallint = (unsigned char)target.smallint;
        expr->value.u.cast.fixed_char = (unsigned char)target.fixed_char;
        expr->value.u.cast.char_limit = target.char_limit;
    }
    if (expr->op == OP_JSON_QUERY) {
        if (take_keyword(p, "returning")) {
            expect_keyword(p, "text");
            if (take_keyword(p, "format")) expect_keyword(p, "json");
        }
        if (take_keyword(p, "with")) {
            if (take_keyword(p, "conditional")) expr->value.zone |= DB_JSON_WRAP_CONDITIONAL;
            else {
                take_keyword(p, "unconditional");
                expr->value.zone |= DB_JSON_WRAP;
            }
            take_keyword(p, "array");
            expect_keyword(p, "wrapper");
        } else if (take_keyword(p, "without")) {
            take_keyword(p, "array");
            expect_keyword(p, "wrapper");
        }
        if (take_keyword(p, "keep")) {
            expect_keyword(p, "quotes");
            if (keyword(p, "on")) {
                parser_t look;
                look = *p;
                advance(&look);
                if (take_keyword(&look, "scalar")) {
                    *p = look;
                    expect_keyword(p, "string");
                }
            }
        }
    }
    while (p->status == DB_OK && p->token != TK_RPAREN) {
        if (take_keyword(p, "error")) policy = DB_JSON_ERROR;
        else if (expr->op != OP_JSON_EXISTS && take_keyword(p, "null")) policy = 0;
        else if (expr->op == OP_JSON_QUERY && take_keyword(p, "empty")) {
            policy = take_keyword(p, "object") ? DB_JSON_OBJECT_ERROR : DB_JSON_ARRAY_ERROR;
            if (policy == DB_JSON_ARRAY_ERROR) take_keyword(p, "array");
        }
        else if (expr->op == OP_JSON_EXISTS && take_keyword(p, "false")) policy = 0;
        else if (expr->op == OP_JSON_EXISTS && take_keyword(p, "true")) policy = DB_JSON_TRUE_ERROR;
        else if (expr->op == OP_JSON_EXISTS && take_keyword(p, "unknown")) policy = DB_JSON_UNKNOWN_ERROR;
        else { parse_fail(p, DB_SYNTAX, "unsupported SQL/JSON clause"); break; }
        expect_keyword(p, "on");
        if (take_keyword(p, "empty")) {
            if (expr->op == OP_JSON_EXISTS || seen_empty || seen_error)
                parse_fail(p, DB_SYNTAX, "expected optional ON EMPTY before ON ERROR");
            seen_empty = 1;
            if (policy == DB_JSON_ERROR) expr->value.zone |= DB_JSON_EMPTY;
            else if (policy == DB_JSON_OBJECT_ERROR) expr->value.zone |= DB_JSON_OBJECT_EMPTY;
            else if (policy == DB_JSON_ARRAY_ERROR) expr->value.zone |= DB_JSON_ARRAY_EMPTY;
        } else {
            expect_keyword(p, "error");
            if (seen_error) parse_fail(p, DB_SYNTAX, "duplicate SQL/JSON ON ERROR clause");
            seen_error = 1;
            expr->value.zone |= (short)policy;
        }
    }
    expect(p, TK_RPAREN);
}

/* KEY is contextual. Preserve a column called key (e.g. key VALUE 1,
 * key: 1, key || 'suffix' VALUE 1, or key COLLATE ... VALUE 1). */
static int sql_json_key_prefix(const parser_t *p)
{
    parser_t look;
    if (!keyword(p, "key")) return 0;
    look = *p;
    advance(&look);
    return look.token == TK_STRING || look.token == TK_PARAMETER || look.token == TK_LPAREN ||
           (look.token == TK_NAME && !keyword(&look, "value") && !keyword(&look, "collate"));
}

/* A postfix FORMAT clause belongs to an individual constructor value,
 * never to its key or to the result type. Keep it as a unary child so
 * binders, expression matching and persisted expressions see the distinction. */
static db_expr_t *sql_json_constructor_value(parser_t *p)
{
    db_expr_t *item, *format;
    size_t offset;
    item = expression(p, 0);
    if (!item || p->status != DB_OK || !keyword(p, "format")) return item;
    offset = p->start;
    advance(p);
    expect_keyword(p, "json");
    format = node(p, OP_JSON_FORMAT, offset);
    if (!format) return item;
    format->left = item;
    format->index = 1;
    return format;
}

static void sql_json_construct(parser_t *p, db_expr_t *expr, int object)
{
    db_expr_t *tail;
    int prefixed;
    tail = NULL;
    expr->op = object ? OP_JSON_OBJECT : OP_JSON_ARRAY;
    expr->value.type = DB_TEXT;
    expr->value.zone = object ? DB_JSON_KEEP_NULLS : 0;
    advance(p);
    if (p->token != TK_RPAREN && !keyword(p, "returning")) {
        do {
            if (object) {
                prefixed = sql_json_key_prefix(p);
                if (prefixed) advance(p);
                add_arg(expr, &tail, expression(p, 0));
                if (prefixed || p->token != TK_COLON) expect_keyword(p, "value");
                else advance(p);
            }
            add_arg(expr, &tail, sql_json_constructor_value(p));
            if (p->status != DB_OK || p->token != TK_COMMA) break;
            advance(p);
        } while (p->status == DB_OK);
        if (keyword(p, "null") || keyword(p, "absent")) {
            if (take_keyword(p, "null")) expr->value.zone |= DB_JSON_KEEP_NULLS;
            else { advance(p); expr->value.zone &= ~DB_JSON_KEEP_NULLS; }
            expect_keyword(p, "on");
            expect_keyword(p, "null");
        }
        if (object && (keyword(p, "with") || keyword(p, "without"))) {
            if (take_keyword(p, "with")) expr->value.zone |= DB_JSON_UNIQUE_NAMES;
            else advance(p);
            expect_keyword(p, "unique");
            take_keyword(p, "keys");
        }
    }
    if (take_keyword(p, "returning")) {
        expect_keyword(p, "text");
        if (take_keyword(p, "format")) expect_keyword(p, "json");
    }
    expect(p, TK_RPAREN);
}

static void sql_json_serialize(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail;
    tail = NULL;
    expr->op = OP_JSON_SERIALIZE;
    expr->value.type = DB_TEXT;
    advance(p);
    add_arg(expr, &tail, expression(p, 0));
    if (take_keyword(p, "format")) expect_keyword(p, "json");
    if (take_keyword(p, "returning")) {
        if (take_keyword(p, "blob")) expr->value.type = DB_BINARY;
        else expect_keyword(p, "text");
        if (take_keyword(p, "format")) expect_keyword(p, "json");
    }
    expect(p, TK_RPAREN);
}

static int scalar_call(parser_t *p, db_expr_t *expr)
{
    static const struct { const char *name; db_op_t op; size_t lo, hi; } funcs[] = {
        { "gcd", OP_GCD, 2, 2 }, { "lcm", OP_LCM, 2, 2 },
        { "grouping", OP_GROUPING, 1, DB_MAX_GROUPING_ELEMENTS },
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
        { "initcap", OP_INITCAP, 1, 1 }, { "translate", OP_TRANSLATE, 3, 3 },
        { "ascii", OP_ASCII, 1, 1 }, { "chr", OP_CHR, 1, 1 }, { "width_bucket", OP_WIDTH_BUCKET, 4, 4 },
        { "encode", OP_ENCODE, 2, 2 }, { "decode", OP_DECODE, 2, 2 },
        { "hex", OP_HEX, 1, 1 }, { "unhex", OP_UNHEX, 1, 1 },
        { "make_date", OP_MAKE_DATE, 3, 3 }, { "make_time", OP_MAKE_TIME, 3, 4 },
        { "make_timestamp", OP_MAKE_TIMESTAMP, 2, 2 }, { "date_trunc", OP_DATE_TRUNC, 2, 2 },
        { "date_bin", OP_DATE_BIN, 3, 3 }, { "time_bucket", OP_TIME_BUCKET, 2, 3 },
        { "year", OP_YEAR, 1, 1 }, { "month", OP_MONTH, 1, 1 }, { "day", OP_DAY, 1, 1 },
        { "quarter", OP_QUARTER, 1, 1 }, { "dayofyear", OP_DOY, 1, 1 },
        { "hour", OP_HOUR, 1, 1 }, { "minute", OP_MINUTE, 1, 1 }, { "second", OP_SECOND, 1, 1 },
        { "if", OP_CASE, 3, 3 }, { "iif", OP_CASE, 3, 3 },
        { "ifnull", OP_COALESCE, 2, 2 }, { "nvl", OP_COALESCE, 2, 2 },
        { "length", OP_CHARS, 1, 1 }, { "substr", OP_SUBSTRING, 2, 3 },
        { "bitand", OP_BITAND, 2, 2 }, { "bitor", OP_BITOR, 2, 2 },
        { "bitxor", OP_BITXOR, 2, 2 }, { "bitnot", OP_BITNOT, 1, 1 },
        { "bit_count", OP_BIT_COUNT, 1, 1 },
        { "random", OP_RANDOM, 0, 0 }, { "rand", OP_RANDOM, 0, 0 },
        { "gen_random_uuid", OP_UUID, 0, 0 }, { "uuid", OP_UUID, 0, 0 }, { "uuid_generate_v4", OP_UUID, 0, 0 },
        { "md5", OP_MD5, 1, 1 }, { "sha256", OP_SHA256, 1, 1 },
        { "sha1", OP_SHA1, 1, 1 }, { "sha", OP_SHA1, 1, 1 }, { "crc32", OP_CRC32, 1, 1 },
        { "jsonb_typeof", OP_JSONB_TYPEOF, 1, 1 }, { "jsonb_array_length", OP_JSONB_ARRAY_LENGTH, 1, 1 },
        { "jsonb_extract_path", OP_JSONB_EXTRACT_PATH, 2, 64 },
        { "jsonb_extract_path_text", OP_JSONB_EXTRACT_PATH_TEXT, 2, 64 },
        { "jsonb_set", OP_JSONB_SET, 3, 4 }, { "jsonb_insert", OP_JSONB_INSERT, 3, 4 },
        { "jsonb_strip_nulls", OP_JSONB_STRIP_NULLS, 1, 1 }, { "jsonb_pretty", OP_JSONB_PRETTY, 1, 1 },
        { "jsonb_build_object", OP_JSONB_BUILD_OBJECT, 0, 64 }, { "jsonb_build_array", OP_JSONB_BUILD_ARRAY, 0, 64 },
        { "to_jsonb", OP_TO_JSONB, 1, 1 }, { "jsonb_exists", OP_JSONB_EXISTS, 2, 2 },
        { "jsonb_exists_any", OP_JSONB_EXISTS_ANY, 2, 2 }, { "jsonb_exists_all", OP_JSONB_EXISTS_ALL, 2, 2 },
        { "jsonb_contains", OP_JSONB_CONTAINS, 2, 2 }, { "jsonb_contained", OP_JSONB_CONTAINED, 2, 2 },
        { "jsonb_concat", OP_JSONB_CONCAT, 2, 2 },
        { "l2_distance", OP_L2_DISTANCE, 2, 2 }, { "cosine_distance", OP_COSINE_DISTANCE, 2, 2 },
        { "inner_product", OP_INNER_PRODUCT, 2, 2 }, { "negative_inner_product", OP_NEG_INNER_PRODUCT, 2, 2 },
        { "l1_distance", OP_L1_DISTANCE, 2, 2 }, { "vector_dims", OP_VECTOR_DIMS, 1, 1 },
        { "vector_norm", OP_VECTOR_NORM, 1, 1 }, { "l2_normalize", OP_L2_NORMALIZE, 1, 1 },
        { "to_tsvector", OP_TO_TSVECTOR, 1, 2 }, { "to_tsquery", OP_TO_TSQUERY, 1, 2 },
        { "plainto_tsquery", OP_PLAINTO_TSQUERY, 1, 2 }, { "phraseto_tsquery", OP_PHRASETO_TSQUERY, 1, 2 },
        { "websearch_to_tsquery", OP_WEBSEARCH_TO_TSQUERY, 1, 2 }, { "ts_rank", OP_TS_RANK, 2, 4 },
        { "ts_rank_cd", OP_TS_RANK, 2, 4 }, { "setweight", OP_SETWEIGHT, 2, 2 }, { "strip", OP_STRIP, 1, 1 },
        { "ts_rank_bm25", OP_TS_RANK_BM25, 2, 4 }, { "rrf", OP_RRF, 2, DB_NONE },
        { "ts_headline", OP_TS_HEADLINE, 2, 4 },
        { "set_config", OP_SET_CONFIG, 3, 3 },
        { "current_setting", OP_CURRENT_SETTING, 1, 2 },
        { "st_geomfromtext", OP_ST_GEOMFROMTEXT, 1, 2 }, { "st_geometryfromtext", OP_ST_GEOMFROMTEXT, 1, 2 },
        { "st_geomfromewkt", OP_ST_GEOMFROMTEXT, 1, 1 }, { "st_wkttosql", OP_ST_GEOMFROMTEXT, 1, 1 },
        { "st_pointfromtext", OP_ST_POINTFROMTEXT, 1, 2 }, { "st_linefromtext", OP_ST_LINEFROMTEXT, 1, 2 },
        { "st_linestringfromtext", OP_ST_LINEFROMTEXT, 1, 2 }, { "st_polyfromtext", OP_ST_POLYFROMTEXT, 1, 2 },
        { "st_polygonfromtext", OP_ST_POLYFROMTEXT, 1, 2 }, { "st_mpointfromtext", OP_ST_MPOINTFROMTEXT, 1, 2 },
        { "st_multipointfromtext", OP_ST_MPOINTFROMTEXT, 1, 2 }, { "st_mlinefromtext", OP_ST_MLINEFROMTEXT, 1, 2 },
        { "st_multilinestringfromtext", OP_ST_MLINEFROMTEXT, 1, 2 },
        { "st_mpolyfromtext", OP_ST_MPOLYFROMTEXT, 1, 2 }, { "st_multipolygonfromtext", OP_ST_MPOLYFROMTEXT, 1, 2 },
        { "st_geomcollfromtext", OP_ST_GEOMCOLLFROMTEXT, 1, 2 },
        { "st_geometrycollectionfromtext", OP_ST_GEOMCOLLFROMTEXT, 1, 2 },
        { "st_point", OP_ST_POINT, 2, 3 }, { "st_makepoint", OP_ST_POINT, 2, 2 }, { "point", OP_ST_POINT, 2, 2 },
        { "st_makeenvelope", OP_ST_MAKEENVELOPE, 4, 5 }, { "st_makeline", OP_ST_MAKELINE, 2, 2 },
        { "st_setsrid", OP_ST_SETSRID, 2, 2 }, { "st_srid", OP_ST_SRID, 1, 2 },
        { "st_astext", OP_ST_ASTEXT, 1, 1 }, { "st_aswkt", OP_ST_ASTEXT, 1, 1 }, { "st_asewkt", OP_ST_ASEWKT, 1, 1 },
        { "st_x", OP_ST_X, 1, 1 }, { "st_y", OP_ST_Y, 1, 1 }, { "st_xmin", OP_ST_XMIN, 1, 1 },
        { "st_xmax", OP_ST_XMAX, 1, 1 }, { "st_ymin", OP_ST_YMIN, 1, 1 }, { "st_ymax", OP_ST_YMAX, 1, 1 },
        { "st_geometrytype", OP_ST_GEOMETRYTYPE, 1, 1 }, { "geometrytype", OP_GEOMETRYTYPE, 1, 1 },
        { "st_numpoints", OP_ST_NUMPOINTS, 1, 1 }, { "st_npoints", OP_ST_NPOINTS, 1, 1 },
        { "st_pointn", OP_ST_POINTN, 2, 2 }, { "st_startpoint", OP_ST_STARTPOINT, 1, 1 },
        { "st_endpoint", OP_ST_ENDPOINT, 1, 1 }, { "st_numgeometries", OP_ST_NUMGEOMETRIES, 1, 1 },
        { "st_geometryn", OP_ST_GEOMETRYN, 2, 2 }, { "st_exteriorring", OP_ST_EXTERIORRING, 1, 1 },
        { "st_numinteriorrings", OP_ST_NUMINTERIORRINGS, 1, 1 }, { "st_numinteriorring", OP_ST_NUMINTERIORRINGS, 1, 1 },
        { "st_interiorringn", OP_ST_INTERIORRINGN, 2, 2 }, { "st_isempty", OP_ST_ISEMPTY, 1, 1 },
        { "st_isclosed", OP_ST_ISCLOSED, 1, 1 }, { "st_dimension", OP_ST_DIMENSION, 1, 1 },
        { "st_envelope", OP_ST_ENVELOPE, 1, 1 }, { "st_area", OP_ST_AREA, 1, 1 }, { "st_length", OP_ST_LENGTH, 1, 1 },
        { "st_perimeter", OP_ST_PERIMETER, 1, 1 }, { "st_centroid", OP_ST_CENTROID, 1, 1 },
        { "st_distance", OP_ST_DISTANCE, 2, 2 }, { "st_distancesphere", OP_ST_DISTANCESPHERE, 2, 2 },
        { "st_distance_sphere", OP_ST_DISTANCE_SPHERE, 2, 3 },
        { "st_intersects", OP_ST_INTERSECTS, 2, 2 }, { "st_disjoint", OP_ST_DISJOINT, 2, 2 },
        { "st_contains", OP_ST_CONTAINS, 2, 2 }, { "st_within", OP_ST_WITHIN, 2, 2 },
        { "st_covers", OP_ST_COVERS, 2, 2 }, { "st_coveredby", OP_ST_COVEREDBY, 2, 2 },
        { "st_equals", OP_ST_EQUALS, 2, 2 }, { "st_touches", OP_ST_TOUCHES, 2, 2 },
        { "st_dwithin", OP_ST_DWITHIN, 3, 3 }, { "mbrcontains", OP_MBR_CONTAINS, 2, 2 },
        { "mbrwithin", OP_MBR_WITHIN, 2, 2 }, { "mbrintersects", OP_MBR_INTERSECTS, 2, 2 },
        { "mbrdisjoint", OP_MBR_DISJOINT, 2, 2 }, { "mbrequals", OP_MBR_EQUALS, 2, 2 },
        { "to_char", OP_TO_CHAR, 2, 2 }, { "to_date", OP_TO_DATE, 2, 2 },
        { "to_timestamp", OP_TO_TIMESTAMP, 2, 2 }, { "to_number", OP_TO_NUMBER, 2, 2 },
        { "to_hex", OP_TO_HEX, 1, 1 }, { "add_months", OP_ADD_MONTHS, 2, 2 },
        { "months_between", OP_MONTHS_BETWEEN, 2, 2 }, { "dayofmonth", OP_DAY, 1, 1 },
        { "weekofyear", OP_WEEK, 1, 1 },
        { "string_to_array", OP_STRING_TO_ARRAY, 2, 3 }, { "array_to_string", OP_ARRAY_TO_STRING, 2, 3 },
        { "array_position", OP_ARRAY_POSITION, 2, 3 }, { "array_remove", OP_ARRAY_REMOVE, 2, 2 },
        { "array_replace", OP_ARRAY_REPLACE, 3, 3 },
        { "round", OP_ROUND, 1, 2 }, { "trunc", OP_TRUNC, 1, 2 },
        { "truncate", OP_TRUNC, 1, 2 }, { "floor", OP_FLOOR, 1, 1 },
        { "ceil", OP_CEIL, 1, 1 }, { "ceiling", OP_CEIL, 1, 1 },
        { "abs", OP_ABS, 1, 1 }, { "sign", OP_SIGN, 1, 1 }, { "mod", OP_MOD, 2, 2 },
        { "char_length", OP_CHARS, 1, 1 }, { "character_length", OP_CHARS, 1, 1 },
        { "octet_length", OP_OCTETS, 1, 1 }, { "bit_length", OP_BITS, 1, 1 },
        { "json_type", OP_JSON_TYPE, 2, 2 }, { "json_set", OP_JSON_SET, 3, 3 },
        { "json_remove", OP_JSON_REMOVE, 2, 2 },
        { "left", OP_LEFT, 2, 2 }, { "right", OP_RIGHT, 2, 2 },
        { "starts_with", OP_STARTS_WITH, 2, 2 }, { "ends_with", OP_ENDS_WITH, 2, 2 },
        { "ltrim", OP_LTRIM, 1, 2 }, { "rtrim", OP_RTRIM, 1, 2 }, { "btrim", OP_TRIM, 1, 2 },
        { "sqrt", OP_SQRT, 1, 1 }, { "cbrt", OP_CBRT, 1, 1 }, { "exp", OP_EXP, 1, 1 },
        { "ln", OP_LN, 1, 1 }, { "log10", OP_LOG10, 1, 1 }, { "log", OP_LOG, 1, 2 },
        { "sin", OP_SIN, 1, 1 }, { "cos", OP_COS, 1, 1 }, { "tan", OP_TAN, 1, 1 },
        { "cot", OP_COT, 1, 1 }, { "asin", OP_ASIN, 1, 1 }, { "acos", OP_ACOS, 1, 1 },
        { "atan", OP_ATAN, 1, 1 }, { "atan2", OP_ATAN2, 2, 2 },
        { "sinh", OP_SINH, 1, 1 }, { "cosh", OP_COSH, 1, 1 }, { "tanh", OP_TANH, 1, 1 },
        { "degrees", OP_DEGREES, 1, 1 }, { "radians", OP_RADIANS, 1, 1 },
        { "cardinality", OP_CARDINALITY, 1, 1 }, { "trim_array", OP_TRIM_ARRAY, 2, 2 },
        { "array_max_cardinality", OP_MAX_CARDINALITY, 1, 1 }, { "max_cardinality", OP_MAX_CARDINALITY, 1, 1 },
        { "set", OP_MULTISET_SET, 1, 1 }, { "element", OP_MULTISET_ELEMENT, 1, 1 },
        { "nullif", OP_NULLIF, 2, 2 }, { "coalesce", OP_COALESCE, 2, DB_NONE },
        { "greatest", OP_GREATEST, 2, DB_NONE }, { "least", OP_LEAST, 2, DB_NONE }
    };
    db_expr_t *tail;
    size_t i;
    if (!strcmp(expr->name, "json_array") || !strcmp(expr->name, "json_object")) {
        sql_json_construct(p, expr, !strcmp(expr->name, "json_object"));
        return 1;
    }
    if (!strcmp(expr->name, "json_serialize")) {
        sql_json_serialize(p, expr);
        return 1;
    }
    if (!strcmp(expr->name, "json_value") || !strcmp(expr->name, "json_exists") ||
        !strcmp(expr->name, "json_query")) {
        sql_json_call(p, expr);
        return 1;
    }
    if (compat_call(p, expr)) return 1;
    if (foreign_call(p, expr)) return 1;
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
    if (!strcmp(expr->name, "occurrences_regex") || !strcmp(expr->name, "position_regex") ||
        !strcmp(expr->name, "substring_regex") || !strcmp(expr->name, "translate_regex")) {
        regex_call(p, expr);
        return 1;
    }
    if (!strncmp(expr->name, "regexp_", 7) && regexp_alias(p, expr)) return 1;
    if (!strcmp(expr->name, "pi")) {
        expr->op = OP_PI;
        advance(p);
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "now")) {
        /* PostgreSQL's and MySQL's NOW(): CURRENT_TIMESTAMP, a TIMESTAMP here. */
        expr->op = OP_CLOCK;
        expr->value.type = DB_TIMESTAMP;
        p->stmt->uses_clock = 1;
        advance(p);
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "strpos") || !strcmp(expr->name, "instr")) {
        /* STRPOS(string, substring) and INSTR(string, substring):
         * POSITION(substring IN string). */
        db_expr_t *string, *needle;
        advance(p);
        string = expression(p, 0);
        expect(p, TK_COMMA);
        needle = expression(p, 0);
        expr->op = OP_POSITION;
        tail = NULL;
        add_arg(expr, &tail, needle);
        add_arg(expr, &tail, string);
        expr->value.u.basic.integer = 0;
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "date_part")) {
        /* DATE_PART('field', source): EXTRACT(field FROM source). */
        static const struct { const char *name; db_op_t op; } parts[] = {
            {"year",OP_YEAR}, {"month",OP_MONTH}, {"day",OP_DAY}, {"quarter",OP_QUARTER},
            {"doy",OP_DOY}, {"isodow",OP_ISODOW}, {"week",OP_WEEK}, {"isoyear",OP_ISOYEAR},
            {"dow",OP_DOW}, {"decade",OP_DECADE}, {"century",OP_CENTURY}, {"millennium",OP_MILLENNIUM},
            {"hour",OP_HOUR}, {"minute",OP_MINUTE}, {"second",OP_SECOND},
            {"millisecond",OP_MILLISECOND}, {"milliseconds",OP_MILLISECOND}, {"epoch",OP_EPOCH},
            {"microsecond",OP_MICROSECOND}, {"microseconds",OP_MICROSECOND},
            {"timezone_hour",OP_TZ_HOUR}, {"timezone_minute",OP_TZ_MINUTE}
        };
        char *field;
        advance(p);
        if (p->token != TK_STRING || p->binary) { parse_fail(p, DB_SYNTAX, "DATE_PART takes a field name string"); return 1; }
        field = token_text(p, NULL);
        if (!field) return 1;
        for (i = 0; field[i]; i++) field[i] = (char)lower_ascii((unsigned char)field[i]);
        for (i = 0; i < sizeof(parts) / sizeof(parts[0]) && strcmp(parts[i].name, field); i++) {}
        if (i == sizeof(parts) / sizeof(parts[0])) { parse_fail(p, DB_SYNTAX, "unknown EXTRACT field"); return 1; }
        advance(p);
        expect(p, TK_COMMA);
        expr->op = parts[i].op;
        expr->index = 1;
        expr->left = expression(p, 0);
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "extract")) {
        static const struct { const char *name; db_op_t op; } fields[] = {
            {"year",OP_YEAR}, {"month",OP_MONTH}, {"day",OP_DAY}, {"quarter",OP_QUARTER},
            {"doy",OP_DOY}, {"isodow",OP_ISODOW}, {"week",OP_WEEK}, {"isoyear",OP_ISOYEAR},
            {"dow",OP_DOW}, {"decade",OP_DECADE}, {"century",OP_CENTURY}, {"millennium",OP_MILLENNIUM},
            {"hour",OP_HOUR}, {"minute",OP_MINUTE}, {"second",OP_SECOND},
            {"millisecond",OP_MILLISECOND}, {"milliseconds",OP_MILLISECOND}, {"epoch",OP_EPOCH},
            {"microsecond",OP_MICROSECOND}, {"microseconds",OP_MICROSECOND},
            {"timezone_hour",OP_TZ_HOUR}, {"timezone_minute",OP_TZ_MINUTE}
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
    if (!strcmp(expr->name, "period")) {
        /* PERIOD (start, end): a period value, in a period predicate. */
        advance(p);
        expr->op = OP_PERIOD;
        tail = NULL;
        add_arg(expr, &tail, expression(p, 0));
        expect(p, TK_COMMA);
        add_arg(expr, &tail, expression(p, 0));
        expect(p, TK_RPAREN);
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
        expr->value.u.basic.integer = length_units(p);
        expect(p,TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "char_length") || !strcmp(expr->name, "character_length")) {
        /* CHAR_LENGTH (text [USING CHARACTERS | OCTETS]) (6.28). */
        advance(p);
        expr->left = expression(p, 0);
        expr->index = 1;
        expr->op = length_units(p) ? OP_OCTETS : OP_CHARS;
        expect(p, TK_RPAREN);
        return 1;
    }
    if (!strcmp(expr->name, "normalize")) {
        /* NORMALIZE(text [, NFC | NFD | NFKC | NFKD]) (SQL:2023 T061). */
        advance(p);
        expr->op = OP_NORMALIZE;
        expr->index = 1;
        expr->left = expression(p, 0);
        expr->value.u.basic.integer = 0;
        if (p->status == DB_OK && p->token == TK_COMMA) {
            advance(p);
            expr->value.u.basic.integer = normal_form(p);
            if (expr->value.u.basic.integer < 0) parse_fail(p, DB_SYNTAX, "expected NFC, NFD, NFKC or NFKD");
        }
        expect(p, TK_RPAREN);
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
    if (!strcmp(expr->name, "match") && against_follows(p)) {
        match_against(p, expr);
        return 1;
    }
    if (!strcmp(expr->name, "cast") || !strcmp(expr->name,"try_cast")) {
        expr->op = !strcmp(expr->name,"cast") ? OP_CAST : OP_TRY_CAST;
        expr->index = 1;
        advance(p);
        expr->left = expression(p,0);
        expect_keyword(p,"as");
        cast_target(p, expr, 1);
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
            expr->value.u.basic.integer = length_units(p);
        } else {
            /* Stop before SIMILAR: SUBSTRING (text SIMILAR pattern ESCAPE e). */
            add_arg(expr, &tail, expression(p, 41));
            if (take_keyword(p, "similar")) {
                expr->op = OP_SUBSTRING_SIMILAR;
                add_arg(expr, &tail, expression(p, 41));
                expect_keyword(p, "escape");
                add_arg(expr, &tail, expression(p, 41));
                expect(p, TK_RPAREN);
                return 1;
            }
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
                expr->value.u.basic.integer = length_units(p);
            }
        }
        expect(p, TK_RPAREN);
        return 1;
    }
    for (i = 0; i < sizeof(funcs)/sizeof(funcs[0]); i++) {
        if (strcmp(expr->name, funcs[i].name)) continue;
        expr->op = funcs[i].op;
        tail = NULL;
        if (!funcs[i].hi) {
            /* No arguments: name (). */
            advance(p);
            expect(p, TK_RPAREN);
            return 1;
        }
        if (!funcs[i].lo) {
            /* Any arguments, none too: name (). */
            parser_t look;
            look = *p;
            advance(&look);
            if (look.token == TK_RPAREN) {
                advance(p);
                advance(p);
                return 1;
            }
        }
        arg_list(p, expr, &tail);
        if (expr->index < funcs[i].lo || expr->index > funcs[i].hi)
            parse_fail(p, DB_SYNTAX, "wrong scalar function argument count");
        /* The function forms of the trims take a set of characters. */
        if (expr->op == OP_TRIM || expr->op == OP_LTRIM || expr->op == OP_RTRIM) expr->value.u.basic.integer = 1;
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

static db_window_key_t *window_keys(parser_t *p, int allow_nulls);
static int take_filter_clause(parser_t *p);

/* RANK, DENSE_RANK, PERCENT_RANK or CUME_DIST (args) WITHIN GROUP (ORDER BY
 * keys): where a row of the arguments would rank among the group's rows
 * (T612). The operands are a placeholder value, an unused extra and the
 * arguments; the keys hang off the node's value. */
static void hypothetical_aggregate(parser_t *p, db_expr_t *expr, db_window_fn_t fn)
{
    db_expr_t *value, *extra, *args, *tail, *arg;
    db_window_key_t *keys, *key;
    size_t n, k;
    expect(p, TK_LPAREN);
    args = tail = NULL;
    n = 0;
    while (p->status == DB_OK) {
        arg = expression(p, 0);
        if (!arg) return;
        if (tail) tail->next = arg;
        else args = arg;
        tail = arg;
        n++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    if (p->status == DB_OK && !keyword(p, "within")) {
        parse_fail(p, DB_SYNTAX, "a hypothetical set function needs WITHIN GROUP (ORDER BY ...)"); return;
    }
    advance(p);
    expect_keyword(p, "group");
    expect(p, TK_LPAREN);
    expect_keyword(p, "order");
    expect_keyword(p, "by");
    if (p->status != DB_OK) return;
    keys = window_keys(p, 1);
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    for (k = 0, key = keys; key; key = key->next) k++;
    if (k != n) {
        parse_fail(p, DB_SYNTAX, "hypothetical arguments and sort keys differ in number"); return;
    }
    value = node(p, OP_LITERAL, expr->offset);
    extra = node(p, OP_LITERAL, expr->offset);
    if (!value || !extra) return;
    value->value.type = DB_INTEGER;
    extra->value.type = DB_NULL;
    value->next = extra;
    extra->next = args;
    expr->op = OP_AGG;
    expr->aggregate = fn == WIN_RANK ? AGG_HYPOTHETICAL_RANK :
                      fn == WIN_DENSE_RANK ? AGG_HYPOTHETICAL_DENSE_RANK :
                      fn == WIN_PERCENT_RANK ? AGG_HYPOTHETICAL_PERCENT_RANK : AGG_HYPOTHETICAL_CUME_DIST;
    expr->left = value;
    expr->value.u.order = keys;
    if (take_filter_clause(p)) {
        expect_keyword(p, "where");
        expr->right = expression(p, 0);
        expect(p, TK_RPAREN);
    }
    if (p->status == DB_OK && keyword(p, "over"))
        parse_fail(p, DB_SYNTAX, "hypothetical set functions cannot be window functions");
}

static int window_call(parser_t *p, db_expr_t *expr)
{
    db_window_fn_t fn;
    size_t lo, hi;
    db_expr_t *tail;
    if (!db_window_function(expr->name, &fn, &lo, &hi)) return 0;
    if (fn == WIN_LOCF || fn == WIN_INTERPOLATE) {
        /* Gap filling's names are window functions only before OVER; a
         * function of the name is called otherwise. */
        parser_t look;
        int depth;
        look = *p;
        depth = 0;
        while (look.status == DB_OK && look.token != TK_END) {
            if (look.token == TK_LPAREN) depth++;
            else if (look.token == TK_RPAREN && !--depth) break;
            advance(&look);
        }
        if (look.status != DB_OK || look.token != TK_RPAREN) return 0;
        advance(&look);
        if (look.status != DB_OK || !keyword(&look, "over")) return 0;
    }
    if (fn == WIN_RANK || fn == WIN_DENSE_RANK || fn == WIN_PERCENT_RANK || fn == WIN_CUME_DIST) {
        parser_t look;
        look = *p;
        advance(&look);
        if (look.status == DB_OK && look.token != TK_RPAREN) {
            hypothetical_aggregate(p, expr, fn);
            return 1;
        }
    }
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
            expr->from_last = 1;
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

static db_expr_t *expression_with(parser_t *p, db_expr_t *first, int minimum);

/* A WHEN operand of a simple CASE that is a predicate lacking its first
 * operand, the CASE operand (F262): < 5, BETWEEN 1 AND 3, IS NULL, ... */
static int partial_predicate(const parser_t *p)
{
    parser_t look;
    if (p->token >= TK_EQ && p->token <= TK_GE) return 1;
    if (keyword(p, "between") || keyword(p, "in") || keyword(p, "like") || keyword(p, "ilike") ||
        keyword(p, "similar") || keyword(p, "is") || keyword(p, "like_regex")) return 1;
    if (!keyword(p, "not")) return 0;
    look = *p;
    advance(&look);
    return keyword(&look, "between") || keyword(&look, "in") || keyword(&look, "like") ||
           keyword(&look, "ilike") || keyword(&look, "similar") || keyword(&look, "like_regex");
}

/* operand = value for a plain WHEN operand of an extended CASE. */
static db_expr_t *case_equals(parser_t *p, db_expr_t *value)
{
    db_expr_t *test, *operand;
    if (!value) return NULL;
    test = node(p, OP_EQ, value->offset);
    operand = node(p, OP_CASE_VALUE, value->offset);
    if (!test || !operand) return NULL;
    test->left = operand;
    test->right = value;
    return test;
}

/* One WHEN operand as a predicate on the CASE operand. */
static db_expr_t *when_operand(parser_t *p)
{
    db_expr_t *operand;
    if (!partial_predicate(p)) return case_equals(p, expression(p, 0));
    operand = node(p, OP_CASE_VALUE, p->start);
    return operand ? expression_with(p, operand, 40) : NULL;
}

/* The WHEN values parsed so far become equality predicates. */
static void extend_case(parser_t *p, db_expr_t *expr)
{
    db_expr_t *previous, *value, *test;
    size_t i;
    expr->op = OP_EXTENDED_CASE;
    previous = expr->left;
    for (i = 1; previous && previous->next; i++) {
        value = previous->next;
        if (i % 2) {
            test = case_equals(p, value);
            if (!test) return;
            test->next = value->next;
            value->next = NULL;
            previous->next = test;
            value = test;
        }
        previous = value;
    }
}

static void case_expr(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail, *value, *either;
    tail = NULL;
    expr->op = OP_CASE;
    if (!keyword(p, "when")) {
        expr->op = OP_SIMPLE_CASE;
        add_arg(expr, &tail, expression(p, 0));
    }
    expect_keyword(p, "when");
    do {
        if (expr->op == OP_SIMPLE_CASE && partial_predicate(p)) extend_case(p, expr);
        if (expr->op == OP_EXTENDED_CASE) value = when_operand(p);
        else value = expression(p, 0);
        if (expr->op == OP_SIMPLE_CASE && p->status == DB_OK && p->token == TK_COMMA) {
            /* WHEN a, b, ...: any of them (F263). */
            extend_case(p, expr);
            value = case_equals(p, value);
        }
        while (expr->op == OP_EXTENDED_CASE && p->status == DB_OK && p->token == TK_COMMA) {
            advance(p);
            either = node(p, OP_OR, p->start);
            if (!either) return;
            either->left = value;
            either->right = when_operand(p);
            value = either;
        }
        add_arg(expr, &tail, value);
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

static int starts_query(const parser_t *p);
static int has_set_operator(const parser_t *p);
static db_expr_t *subquery(parser_t *p, db_source_kind_t kind, db_expr_t *arg,
                           db_op_t comparison, size_t offset);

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
    if (take_keyword(p, "overlaps")) {
        /* (start, end) OVERLAPS (start, end), either end may be an interval (8.14). */
        if (width != 2) { parse_fail(p, DB_SYNTAX, "OVERLAPS compares two-element rows"); return NULL; }
        expr->op = OP_OVERLAPS;
        tuple_operand(p, expr, &tail, 2);
        return p->status == DB_OK ? expr : NULL;
    }
    if (match_predicate_follows(p)) return match_predicate(p, expr->left, width, offset);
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
            parser_t look;
            expect_keyword(p, "in");
            look = *p;
            if (look.token == TK_LPAREN) advance(&look);
            if (p->token == TK_LPAREN && (starts_query(&look) ||
                (keyword(&look, "values") && has_set_operator(&look)))) {
                /* (a, b) IN (query): a row-valued quantified comparison. */
                *p = look;
                p->pending_row_width = width;
                expr = subquery(p, SOURCE_ANY, expr->left, OP_EQ, offset);
                p->pending_row_width = 0;
            } else {
                expect(p, TK_LPAREN);
                take_keyword(p, "values");
                tuple_list(p, expr, &tail, width, OP_EQ, OP_ROW_ANY);
            }
        }
        if (p->status != DB_OK) return NULL;
        if (!negative) return expr;
        negation = node(p, OP_NOT, offset);
        if (negation) negation->left = expr;
        return negation;
    }
    if (take_keyword(p,"is")) {
        int negated;
        negated = take_keyword(p,"not");
        if (take_keyword(p, "null")) {
            /* (a, b) IS NULL when every field is; IS NOT NULL when none is (8.8). */
            db_expr_t *field, *next, *test, *all;
            all = NULL;
            for (field = expr->left; field; field = next) {
                next = field->next;
                field->next = NULL;
                test = node(p, negated ? OP_IS_NOT_NULL : OP_IS_NULL, offset);
                if (!test) return NULL;
                test->left = field;
                if (all) {
                    db_expr_t *both;
                    both = node(p, OP_AND, offset);
                    if (!both) return NULL;
                    both->left = all;
                    both->right = test;
                    test = both;
                }
                all = test;
            }
            return all;
        }
        cmp=negated ? OP_NOT_DISTINCT : OP_DISTINCT;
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
        parser_t look;
        quantifier = keyword(p, "all") ? OP_ROW_ALL : OP_ROW_ANY;
        advance(p);
        look = *p;
        if (look.token == TK_LPAREN) advance(&look);
        if (p->token == TK_LPAREN && starts_query(&look)) {
            /* = ANY is IN; <> ALL is NOT IN. */
            db_expr_t *membership, *negation;
            if (!(quantifier == OP_ROW_ANY && cmp == OP_EQ) && !(quantifier == OP_ROW_ALL && cmp == OP_NE)) {
                parse_fail(p, DB_SYNTAX, "a row compares with a subquery by = ANY or <> ALL"); return NULL;
            }
            *p = look;
            p->pending_row_width = width;
            membership = subquery(p, SOURCE_ANY, expr->left, OP_EQ, offset);
            p->pending_row_width = 0;
            if (!membership || quantifier == OP_ROW_ANY) return membership;
            negation = node(p, OP_NOT, offset);
            if (negation) negation->left = membership;
            return negation;
        }
        expect(p, TK_LPAREN);
        expect_keyword(p, "values");
        tuple_list(p, expr, &tail, width, cmp, quantifier);
        return expr;
    }
    {
        parser_t look;
        look = *p;
        if (look.token == TK_LPAREN) advance(&look);
        if (p->token == TK_LPAREN && starts_query(&look)) {
            /* A row subquery: at most one row, compared as a row (7.19). */
            db_expr_t *single;
            *p = look;
            p->pending_row_width = width;
            single = subquery(p, SOURCE_SCALAR, expr->left, cmp, offset);
            p->pending_row_width = 0;
            return single;
        }
    }
    expr->value.u.basic.integer=cmp;
    tuple_operand(p, expr, &tail, width);
    return expr;
}

/* row MATCH [UNIQUE] [SIMPLE | PARTIAL | FULL] (query) (SQL:2023 F741),
 * after the row: a row-valued quantified comparison with the match rules. */
static int match_predicate_follows(const parser_t *p)
{
    parser_t look;
    if (!keyword(p, "match")) return 0;
    look = *p;
    advance(&look);
    return look.token == TK_LPAREN || keyword(&look, "unique") || keyword(&look, "simple") ||
           keyword(&look, "partial") || keyword(&look, "full");
}

static db_expr_t *match_predicate(parser_t *p, db_expr_t *row, size_t width, size_t offset)
{
    db_expr_t *expr;
    parser_t look;
    int unique, type;
    expect_keyword(p, "match");
    unique = take_keyword(p, "unique");
    type = take_keyword(p, "partial") ? 2 : take_keyword(p, "full") ? 3 : 1;
    if (type == 1) take_keyword(p, "simple");
    look = *p;
    if (look.token == TK_LPAREN) advance(&look);
    if (p->status != DB_OK) return NULL;
    if (p->token != TK_LPAREN || !(starts_query(&look) || keyword(&look, "values"))) {
        parse_fail(p, DB_SYNTAX, "MATCH needs a table subquery"); return NULL;
    }
    *p = look;
    p->pending_row_width = width;
    expr = subquery(p, SOURCE_ANY, row, OP_EQ, offset);
    if (!expr) return NULL;
    expr->value.u.query->match_type = type;
    expr->value.u.query->match_unique = unique;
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

static int same_tree(const db_expr_t *a, const db_expr_t *b, size_t depth);

static db_window_key_t *sort_key(parser_t *p, db_expr_t *expr)
{
    db_window_key_t *key;
    key = (db_window_key_t *)db_arena_alloc(p->stmt, sizeof(*key));
    if (!key) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    key->expr = expr;
    key->nulls_first = 1;
    return key;
}

/* LISTAGG([DISTINCT] v [, sep] [ON OVERFLOW ...]) [WITHIN GROUP (ORDER BY ...)],
 * STRING_AGG(v, sep [ORDER BY ...]), PERCENTILE_CONT/DISC(f) and MODE()
 * WITHIN GROUP (ORDER BY v), MEDIAN(v). The aggregated value comes first in
 * the operand list, then the separator or fraction; the sort keys hang off
 * the node's value. Called after the opening parenthesis. */
static void ordered_aggregate(parser_t *p, db_expr_t *expr)
{
    db_expr_t *value, *extra;
    db_window_key_t *keys;
    int listagg, median;
    value = extra = NULL;
    keys = NULL;
    listagg = expr->aggregate == AGG_LISTAGG;
    median = !strcmp(expr->name, "median");
    if (expr->aggregate >= AGG_ARRAY_AGG && expr->aggregate <= AGG_INTERSECTION) {
        /* ARRAY_AGG (value [ORDER BY keys]), COLLECT (value), FUSION and
         * INTERSECTION (multiset): the order is the keys', else the rows'. */
        value = expression(p, 0);
        if (expr->aggregate == AGG_ARRAY_AGG && take_keyword(p, "order")) {
            expect_keyword(p, "by");
            keys = window_keys(p, 1);
        }
        expect(p, TK_RPAREN);
        extra = node(p, OP_LITERAL, expr->offset);
        if (p->status != DB_OK || !value || !extra) return;
        extra->value.type = DB_NULL;
        if (expr->aggregate == AGG_ARRAY_AGG) {
            extra->value.type = DB_INTEGER;
            extra->value.u.basic.integer = 1;
        }
        value->next = extra;
        expr->left = value;
        expr->value.u.order = keys;
        if (take_filter_clause(p)) {
            expect_keyword(p, "where");
            expr->right = expression(p, 0);
            expect(p, TK_RPAREN);
        }
        if (p->status == DB_OK && keyword(p, "over"))
            parse_fail(p, DB_SYNTAX, "collection aggregates cannot be window functions");
        return;
    }
    if (listagg) {
        expr->distinct = take_keyword(p, "distinct");
        if (!expr->distinct) take_keyword(p, "all");
        value = expression(p, 0);
        if (p->token == TK_COMMA) {
            advance(p);
            extra = expression(p, 0);
        } else if (!strcmp(expr->name, "string_agg")) {
            parse_fail(p, DB_SYNTAX, "STRING_AGG requires a separator"); return;
        }
        if (take_keyword(p, "on")) {
            /* TEXT has no declared maximum, so a result never overflows. */
            expect_keyword(p, "overflow");
            if (!take_keyword(p, "error")) {
                expect_keyword(p, "truncate");
                if (p->token == TK_STRING) advance(p);
                if (!take_keyword(p, "with")) expect_keyword(p, "without");
                expect_keyword(p, "count");
            }
        }
        if (!strcmp(expr->name, "string_agg") && take_keyword(p, "order")) {
            expect_keyword(p, "by");
            keys = window_keys(p, 1);
        }
    } else if (median) value = expression(p, 0);
    else if (expr->aggregate != AGG_MODE) extra = expression(p, 0);
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    if (!median && take_keyword(p, "within")) {
        if (keys) { parse_fail(p, DB_SYNTAX, "ORDER BY given twice"); return; }
        expect_keyword(p, "group");
        expect(p, TK_LPAREN);
        expect_keyword(p, "order");
        expect_keyword(p, "by");
        keys = window_keys(p, 1);
        expect(p, TK_RPAREN);
    } else if (!listagg && !median) {
        parse_fail(p, DB_SYNTAX, "ordered-set aggregate requires WITHIN GROUP (ORDER BY ...)"); return;
    }
    if (p->status != DB_OK) return;
    if (median) {
        keys = sort_key(p, value);
        extra = node(p, OP_LITERAL, expr->offset);
        if (extra) { extra->value.type = DB_DOUBLE; extra->value.u.real = 0.5; }
    } else if (!listagg) {
        if (keys->next) { parse_fail(p, DB_SYNTAX, "ordered-set aggregates take one sort key"); return; }
        value = keys->expr;
    } else if (expr->distinct) {
        /* Duplicates are found next to each other in value order. */
        if (keys && (keys->next || !same_tree(keys->expr, value, 0))) {
            parse_fail(p, DB_SYNTAX, "with DISTINCT, LISTAGG must be ordered by its argument"); return;
        }
        if (!keys) keys = sort_key(p, value);
    }
    if (p->status != DB_OK || !value) return;
    if (!extra) {
        /* LISTAGG without a separator joins the values directly. */
        extra = node(p, OP_LITERAL, expr->offset);
        if (!extra) return;
        extra->value.type = expr->aggregate == AGG_LISTAGG ? DB_TEXT : DB_NULL;
        extra->value.u.basic.text.data = "";
    }
    value->next = extra;
    expr->left = value;
    expr->value.u.order = keys;
    if (take_filter_clause(p)) {
        expect_keyword(p, "where");
        expr->right = expression(p, 0);
        expect(p, TK_RPAREN);
    }
    if (p->status == DB_OK && keyword(p, "over"))
        parse_fail(p, DB_SYNTAX, "ordered aggregates cannot be window functions");
}

/* NEXT VALUE FOR (T176). Consumes the three keywords when they match. */
static int next_value_for(parser_t *p)
{
    parser_t look;
    if (!keyword(p, "next")) return 0;
    look = *p;
    advance(&look);
    if (!take_keyword(&look, "value") || !take_keyword(&look, "for")) return 0;
    *p = look;
    return 1;
}

/* A sequence named by a string, as PostgreSQL's regclass reads one:
 * name, schema.name or catalog.schema.name, each part folded to lower
 * case unless double-quoted, then an optional ::regclass. The sequence's
 * catalog key, or NULL. */
static char *sequence_string(parser_t *p)
{
    char *text, *parts[3], *schema;
    size_t size, i, w, n, offset;
    offset = p->start;
    text = string_literal(p, &size);
    if (!text) return NULL;
    n = i = w = 0;
    for (;;) {
        if (n == 3) goto invalid;
        parts[n++] = text + w;
        if (i < size && text[i] == '"') {
            for (i++;; i++) {
                if (i >= size) goto invalid;
                if (text[i] == '"') {
                    if (i + 1 < size && text[i + 1] == '"') { text[w++] = '"'; i++; continue; }
                    i++;
                    break;
                }
                text[w++] = text[i];
            }
        } else
            for (; i < size && text[i] != '.'; i++) text[w++] = (char)lower_ascii((unsigned char)text[i]);
        if (text + w == parts[n - 1] || (size_t)(text + w - parts[n - 1]) > 63) goto invalid;
        if (i == size) break;
        if (text[i] != '.') goto invalid;
        text[w++] = '\0';
        i++;
    }
    text[w] = '\0';
    if (p->token == TK_COLON && p->end < p->size && p->sql[p->end] == ':') {
        advance(p);
        advance(p);
        expect_keyword(p, "regclass");
        if (p->status != DB_OK) return NULL;
    }
    if (n == 1) return resolve_name(p, parts[0]);
    if (n == 3 && strcmp(parts[0], "dsadb")) {
        p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, "unknown catalog");
        return NULL;
    }
    schema = parts[n - 2];
    if (!strcmp(schema, "public") || !strcmp(schema, "module")) return parts[n - 1];
    if (!db_schema_exists(p->stmt->db, schema, strlen(schema))) {
        p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, "unknown schema");
        return NULL;
    }
    p->stmt->db->resolved_names++;
    return schema_key(p, schema, strlen(schema), parts[n - 1]);
invalid:
    p->status = db_fail(p->stmt->db, DB_SYNTAX, offset, "invalid sequence name");
    return NULL;
}

/* NEXTVAL('s'), CURRVAL('s') and SETVAL('s', n [, called]) name their
 * sequence with a string, as in PostgreSQL. Called at the parenthesis. */
static int sequence_call(parser_t *p, db_expr_t *expr)
{
    db_expr_t *tail;
    if (!strcmp(expr->name, "nextval")) expr->op = OP_NEXTVAL;
    else if (!strcmp(expr->name, "currval")) expr->op = OP_CURRVAL;
    else if (!strcmp(expr->name, "setval")) expr->op = OP_SETVAL;
    else return 0;
    advance(p);
    if (p->token != TK_STRING) { parse_fail(p, DB_SYNTAX, "expected a sequence name string"); return 1; }
    expr->name = sequence_string(p);
    if (!expr->name) return 1;
    tail = NULL;
    if (expr->op == OP_SETVAL) {
        expect(p, TK_COMMA);
        add_arg(expr, &tail, expression(p, 0));
        if (p->token == TK_COMMA) {
            advance(p);
            add_arg(expr, &tail, expression(p, 0));
        }
    }
    expect(p, TK_RPAREN);
    return 1;
}

static int binary_set_function(db_expr_t *expr)
{
    static const struct { const char *name; db_aggregate_kind_t kind; } names[] = {
        { "covar_pop", AGG_COVAR_POP }, { "covar_samp", AGG_COVAR_SAMP }, { "corr", AGG_CORR },
        { "regr_slope", AGG_REGR_SLOPE }, { "regr_intercept", AGG_REGR_INTERCEPT },
        { "regr_count", AGG_REGR_COUNT }, { "regr_r2", AGG_REGR_R2 }, { "regr_avgx", AGG_REGR_AVGX },
        { "regr_avgy", AGG_REGR_AVGY }, { "regr_sxx", AGG_REGR_SXX }, { "regr_syy", AGG_REGR_SYY },
        { "regr_sxy", AGG_REGR_SXY }
    };
    size_t i;
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (!strcmp(expr->name, names[i].name)) { expr->aggregate = names[i].kind; return 1; }
    }
    return 0;
}

/* The hierarchical query's PRIOR, CONNECT_BY_ROOT or SYS_CONNECT_BY_PATH
 * at the current token, or NULL. */
static const hier_item_t *hier_at(const parser_t *p)
{
    size_t i;
    if (!p->hier || p->token != TK_NAME || p->quoted) return NULL;
    for (i = 0; i < p->hier->count; i++)
        if (p->hier->items[i].start == p->start) return &p->hier->items[i];
    return NULL;
}

static size_t parameter_slot(parser_t *p, int wanted);

static db_expr_t *prefix(parser_t *p)
{
    db_expr_t *expr;
    db_expr_t *child;
    db_op_t op;
    size_t offset;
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
            } else {
                const char *text;
                size_t size;
                text = literal_text(p, &size);
                p->status = wide_literal(p, text, size, 1, offset, &expr->value);
            }
            advance(p);
            return expr;
        }
        if (op == OP_NEG && (p->token == TK_NUMBER || p->token == TK_DECIMAL)) {
            /* -5, -1.25: a negative literal, which a key lookup can use. */
            parser_t look;
            look = *p;
            advance(&look);
            if (look.token != TK_COLON && look.token != TK_LBRACKET && !keyword(&look, "collate") &&
                !keyword(&look, "at")) {
                expr = node(p, OP_LITERAL, offset);
                if (!expr) return NULL;
                if (p->token == TK_NUMBER) {
                    expr->value.type = DB_INTEGER;
                    expr->value.u.basic.integer = -(long)p->number;
                } else {
                    const char *text;
                    size_t size;
                    text = literal_text(p, &size);
                    p->status = db_parse_number(p->stmt->db, text, size, 1, DB_DECIMAL, offset, &expr->value);
                }
                advance(p);
                return expr;
            }
        }
        child = expression(p, op == OP_NOT ? 30 : 70);
        expr = node(p, op, offset);
        if (expr != NULL) expr->left = child;
        return expr;
    }
    if (keyword(p, "exists") || keyword(p, "unique")) {
        parser_t next;
        int unique;
        unique = keyword(p, "unique");
        next = *p;
        advance(&next);
        if (next.token == TK_LPAREN) {
            *p = next;
            advance(p);
            /* UNIQUE (query): no two rows without NULLs are equal (8.11). */
            return subquery(p, unique ? SOURCE_UNIQUE : SOURCE_EXISTS, NULL, OP_EQ, offset);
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
        const char *text;
        size_t size;
        text = literal_text(p, &size);
        p->status = p->token == TK_WIDE ? wide_literal(p, text, size, 0, offset, &expr->value) :
                    db_parse_number(p->stmt->db, text, size, 0, DB_DECIMAL, offset, &expr->value);
        advance(p);
    } else if (p->token == TK_FLOAT) {
        const char *text;
        size_t size;
        text = literal_text(p, &size);
        p->status = db_parse_double(p->stmt->db, text, size, offset, &expr->value);
        advance(p);
    } else if (p->token == TK_STRING && p->binary) {
        if (!binary_literal(p, &expr->value)) return NULL;
    } else if (p->token == TK_STRING) {
        expr->value.type = DB_TEXT;
        expr->untyped = 1;
        expr->value.u.basic.text.data = string_literal(p, &expr->value.u.basic.text.size);
    } else if (temporal_literal(p,&expr->value)) {
        return expr;
    } else if (session_value(p)) {
        /* CURRENT_USER and its kin: the session's user (SET SESSION
         * AUTHORIZATION) and role (SET ROLE), one catalog and schema. */
        const char *user;
        user = p->stmt->db->session_user ? p->stmt->db->session_user : "dsadb";
        /* The value is the session's when the statement is prepared: SET
         * SCHEMA, SESSION AUTHORIZATION or ROLE prepares it again. */
        p->stmt->db->resolved_names++;
        expr->value.type = DB_TEXT;
        expr->value.u.basic.text.data = keyword(p, "current_catalog") ? "dsadb" :
                                        keyword(p, "current_schema") ?
                                        (p->stmt->db->session_schema ? p->stmt->db->session_schema : "public") :
                                        keyword(p, "system_user") ? "dsadb" :
                                        keyword(p, "current_role") && p->stmt->db->session_role ?
                                        p->stmt->db->session_role : user;
        expr->value.u.basic.text.data = db_arena_copy(p->stmt, expr->value.u.basic.text.data,
                                                      strlen(expr->value.u.basic.text.data));
        if (!expr->value.u.basic.text.data) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        expr->value.u.basic.text.size = strlen(expr->value.u.basic.text.data);
        if (keyword(p, "current_role") && !p->stmt->db->session_role) expr->value.type = DB_NULL;
        advance(p);
    } else if (clock_keyword(p) != DB_NULL) {
        expr->op = OP_CLOCK;
        expr->value.type = clock_keyword(p);
        p->stmt->uses_clock = 1;
        advance(p);
        if (p->token == TK_LPAREN && expr->value.type != DB_DATE) {
            /* CURRENT_TIMESTAMP (p): p fractional second digits, the rest cut off. */
            advance(p);
            if (p->status == DB_OK && (p->token != TK_NUMBER || p->number > 6)) {
                parse_fail(p, DB_SYNTAX, "time precision must be 0 to 6"); return NULL;
            }
            expr->index = (size_t)p->number + 1;
            advance(p);
            expect(p, TK_RPAREN);
        }
    } else if (next_value_for(p)) {
        expr->op = OP_NEXTVAL;
        expr->name = relation_name(p, NULL);
        if (p->in_function) parse_fail(p, DB_TYPE, "a function cannot modify SQL data");
    } else if (take_keyword(p, "case")) {
        case_expr(p, expr);
    } else if (take_keyword(p, "null")) {
        expr->value.type = DB_NULL;
    } else if (keyword(p, "true") || keyword(p, "false")) {
        expr->value.type = DB_BOOLEAN;
        expr->value.u.basic.integer = keyword(p, "true");
        advance(p);
    } else if (keyword(p, "unknown")) {
        /* The third truth value: a BOOLEAN null (SQL:2023 5.3). */
        db_expr_t *null;
        null = node(p, OP_LITERAL, p->start);
        if (!null) return NULL;
        null->value.type = DB_NULL;
        expr->op = OP_CAST;
        expr->index = 1;
        expr->value.type = DB_BOOLEAN;
        expr->left = null;
        advance(p);
    } else if (p->token == TK_PARAMETER) {
        expr->op = OP_PARAM;
        expr->index = parameter_slot(p, DB_NULL);
        if (expr->index == DB_NONE) return NULL;
        advance(p);
    } else if (p->token == TK_NAME) {
        const hier_item_t *item;
        item = hier_at(p);
        if (item) {
            /* A column the hierarchy adds for it (hierarchy_from). */
            char name[32];
            sprintf(name, "dsadb item %u", (unsigned)(item - p->hier->items));
            expr->op = OP_COLUMN;
            expr->name = db_arena_copy(p->stmt, name, strlen(name));
            if (!expr->name) { p->status = db_alloc_error(p->stmt->db); return NULL; }
            while (p->status == DB_OK && p->token != TK_END && p->start < item->end) advance(p);
            return expr;
        }
        if (p->pattern && (keyword(p, "running") || keyword(p, "final"))) {
            parser_t next;
            next = *p;
            advance(&next);
            if (next.token == TK_NAME) {
                int final;
                final = keyword(p, "final");
                advance(p);
                child = prefix(p);
                if (!child) return NULL;
                if (child->op != OP_MR_NAV && child->op != OP_AGG) {
                    parse_fail(p, DB_SYNTAX, "RUNNING and FINAL apply to navigation and aggregate functions");
                    return NULL;
                }
                child->final = final;
                return child;
            }
        }
        quoted = p->quoted;
        expr->op = OP_COLUMN;
        expr->base = p->base_columns;
        expr->name = identifier(p);
        if (p->status != DB_OK) return NULL;
        if (!quoted && p->token == TK_DOT && !strcmp(expr->name, "pg_catalog")) {
            /* PostgreSQL's pg_catalog.f(...) calls the built-in f. */
            parser_t look;
            char *name;
            look = *p;
            advance(&look);
            if (look.token == TK_NAME && !look.quoted) {
                name = identifier(&look);
                if (look.status == DB_OK && look.token == TK_LPAREN) {
                    *p = look;
                    expr->name = name;
                }
            }
        }
        if (!quoted && (!strcmp(expr->name, "array") || !strcmp(expr->name, "multiset")) &&
            (p->token == TK_LBRACKET || p->token == TK_LPAREN)) {
            /* ARRAY [e, ...] | ARRAY (query), MULTISET [...] | MULTISET (query). */
            int multiset;
            multiset = !strcmp(expr->name, "multiset");
            if (p->token == TK_LPAREN) {
                parser_t look;
                look = *p;
                advance(&look);
                if (starts_query(&look) || keyword(&look, "values")) {
                    *p = look;
                    return subquery(p, multiset ? SOURCE_MULTISET : SOURCE_ARRAY, NULL, OP_EQ, offset);
                }
                parse_fail(p, DB_SYNTAX, multiset ? "MULTISET ( takes a query" : "ARRAY ( takes a query");
                return NULL;
            }
            advance(p);
            expr->op = multiset ? OP_MULTISET : OP_ARRAY;
            expr->name = NULL;
            expr->index = 0;
            if (p->token != TK_RBRACKET) {
                db_expr_t *tail;
                tail = NULL;
                while (p->status == DB_OK) {
                    add_arg(expr, &tail, expression(p, 0));
                    if (p->token != TK_COMMA) break;
                    advance(p);
                }
            }
            expect(p, TK_RBRACKET);
            return p->status == DB_OK ? expr : NULL;
        }
        if (p->token == TK_DOT) {
            advance(p);
            expr->qualifier = expr->name;
            if (p->token == TK_STAR) {
                expr->op = OP_STAR;
                expr->name = NULL;
                advance(p);
            } else {
                expr->name = identifier(p);
                if (p->status == DB_OK && (p->token == TK_DOT || p->token == TK_LPAREN)) {
                    if (!schema_reference(p, expr)) {
                        if (p->status == DB_OK) parse_fail(p, DB_SYNTAX, "unknown SQL function");
                        return NULL;
                    }
                    return p->status == DB_OK ? expr : NULL;
                }
            }
        } else if (p->token == TK_LPAREN && quoted) {
            /* A quoted name can only call an SQL-invoked function. */
            if (function_call(p, expr)) return p->status == DB_OK ? expr : NULL;
            parse_fail(p, DB_SYNTAX, "unknown SQL function"); return NULL;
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
            if (p->duplicate_key && !strcmp(expr->name, "values")) {
                /* MySQL's VALUES(column): the value the INSERT proposed. */
                advance(p);
                expr->name = identifier(p);
                expr->qualifier = "excluded";
                expect(p, TK_RPAREN);
                return p->status == DB_OK ? expr : NULL;
            }
            if (p->pattern && pattern_call(p, expr)) return p->status == DB_OK ? expr : NULL;
            if (sequence_call(p, expr)) {
                if (p->in_function && expr->op != OP_CURRVAL)
                    parse_fail(p, DB_TYPE, "a function cannot modify SQL data");
                return p->status == DB_OK ? expr : NULL;
            }
            if (pg_catalog_call(p, expr)) return p->status == DB_OK ? expr : NULL;
            if (advisory_call(p, expr)) return p->status == DB_OK ? expr : NULL;
            if (cql_call(p, expr)) return p->status == DB_OK ? expr : NULL;
            if (scalar_call(p, expr)) return expr;
            if (window_call(p, expr)) return p->status == DB_OK ? expr : NULL;
            expr->op = OP_AGG;
            if (strcmp(expr->name, "count") == 0) expr->aggregate = AGG_COUNT;
            else if (!strcmp(expr->name,"count_if")) expr->aggregate = AGG_COUNT_IF;
            else if (!strcmp(expr->name, "approx_count_distinct")) expr->aggregate = AGG_APPROX_COUNT_DISTINCT;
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
            else if (!strcmp(expr->name, "listagg") || !strcmp(expr->name, "string_agg"))
                expr->aggregate = AGG_LISTAGG;
            else if (!strcmp(expr->name, "percentile_cont") || !strcmp(expr->name, "median"))
                expr->aggregate = AGG_PERCENTILE_CONT;
            else if (!strcmp(expr->name, "percentile_disc")) expr->aggregate = AGG_PERCENTILE_DISC;
            else if (!strcmp(expr->name, "mode")) expr->aggregate = AGG_MODE;
            else if (!strcmp(expr->name, "array_agg")) expr->aggregate = AGG_ARRAY_AGG;
            else if (!strcmp(expr->name, "collect")) expr->aggregate = AGG_COLLECT;
            else if (!strcmp(expr->name, "fusion")) expr->aggregate = AGG_FUSION;
            else if (!strcmp(expr->name, "intersection")) expr->aggregate = AGG_INTERSECTION;
            else if (!binary_set_function(expr)) {
                if (function_call(p, expr)) return p->status == DB_OK ? expr : NULL;
                parse_fail(p, DB_SYNTAX, "unknown SQL function"); return NULL;
            }
            advance(p);
            if (DB_ORDERED_AGGREGATE(expr->aggregate)) {
                ordered_aggregate(p, expr);
                return p->status == DB_OK ? expr : NULL;
            }
            if (expr->aggregate == AGG_COUNT && p->token == TK_STAR) advance(p);
            else if (expr->aggregate >= AGG_COVAR_POP) {
                /* Y, X: both must be non-NULL for a row to count. */
                db_expr_t *pair;
                if (keyword(p, "distinct") || keyword(p, "all")) {
                    parse_fail(p, DB_SYNTAX, "binary set functions take no set quantifier"); return NULL;
                }
                pair = node(p, OP_PAIR, p->start);
                if (!pair) return NULL;
                pair->name = "pair";
                pair->left = expression(p, 0);
                expect(p, TK_COMMA);
                if (pair->left) pair->left->next = expression(p, 0);
                pair->index = 2;
                expr->left = pair;
            } else {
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
            if (p->status == DB_OK && keyword(p, "over")) {
                if (expr->aggregate == AGG_APPROX_COUNT_DISTINCT) {
                    parse_fail(p, DB_SYNTAX, "approx_count_distinct is not a window function");
                    return NULL;
                }
                over_clause(p, expr);
            }
        }
    } else parse_fail(p, DB_SYNTAX, "expected expression");
    return expr;
}

/* NFC, NFD, NFKC or NFKD: 0 to 3, or -1. */
static int normal_form(parser_t *p)
{
    static const char *const forms[] = { "nfc", "nfd", "nfkc", "nfkd" };
    int i;
    for (i = 0; i < 4; i++) if (take_keyword(p, forms[i])) return i;
    return -1;
}

/* A string literal operand of a vector operator that reads as a vector
 * ('[1, 2, 3]'): that vector, read once as the statement is prepared. */
static void vector_literal(parser_t *p, db_expr_t *e)
{
    db_value_t parsed;
    const char *at;
    char *copy;
    size_t i;
    if (!e || p->status != DB_OK || e->op != OP_LITERAL || e->value.type != DB_TEXT) return;
    at = e->value.u.basic.text.data;
    for (i = 0; i < e->value.u.basic.text.size && (at[i] == ' ' || at[i] == '\t' || at[i] == '\n'); i++) {}
    if (i == e->value.u.basic.text.size || (at[i] != '[' && at[i] != '{')) return;
    db_value_clear(&parsed);
    if (db_vector_text(p->stmt->db, &e->value, DB_ARRAY + DB_DOUBLE, &parsed) != DB_OK) {
        /* Left to the operator, which raises the error as it runs. */
        db_clear_error(p->stmt->db);
        return;
    }
    copy = db_arena_copy(p->stmt, parsed.u.basic.text.data, parsed.u.basic.text.size);
    db_free(p->stmt->db, (void *)parsed.u.basic.text.data);
    if (!copy) { p->status = db_alloc_error(p->stmt->db); return; }
    e->value.type = (db_type_t)(DB_ARRAY + DB_DOUBLE);
    e->value.u.basic.text.data = copy;
    e->value.u.basic.text.size = parsed.u.basic.text.size;
}

static int infix(parser_t *p, db_op_t *op)
{
    switch (p->token) {
    case TK_PIPE: *op = OP_PIPE; return 45;
    case TK_L2: *op = OP_L2_DISTANCE; return 45;
    case TK_SPACESHIP: *op = OP_SPACESHIP; return 45;
    case TK_NEG_IP: *op = OP_NEG_INNER_PRODUCT; return 45;
    case TK_L1: *op = OP_L1_DISTANCE; return 45;
    case TK_ATAT: *op = OP_TS_MATCH; return 45;
    case TK_ARROW: *op = OP_JSONB_GET; return 45;
    case TK_ARROW_TEXT: *op = OP_JSONB_GET_TEXT; return 45;
    case TK_HASH_ARROW: *op = OP_JSONB_PATH; return 45;
    case TK_HASH_ARROW_TEXT: *op = OP_JSONB_PATH_TEXT; return 45;
    case TK_HASH_MINUS: *op = OP_JSONB_DELETE_PATH; return 45;
    case TK_CONTAINS: *op = OP_JSONB_CONTAINS; return 45;
    case TK_CONTAINED: *op = OP_JSONB_CONTAINED; return 45;
    case TK_EXISTS_ANY: *op = OP_JSONB_EXISTS_ANY; return 45;
    case TK_EXISTS_ALL: *op = OP_JSONB_EXISTS_ALL; return 45;
    case TK_PARAMETER:
        /* ? after an operand: JSONB's key exists. */
        if (p->end - p->start != 1) break;
        *op = OP_JSONB_EXISTS;
        return 45;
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
    if (keyword(p, "like_regex")) { *op = OP_LIKE_REGEX; return 40; }
    if (keyword(p, "similar")) { *op = OP_SIMILAR; return 40; }
    if (keyword(p, "and")) { *op = OP_AND; return 20; }
    if (keyword(p, "or")) { *op = OP_OR; return 10; }
    if (keyword(p, "is")) { *op = OP_IS_NULL; return 40; }
    return -1;
}

/* A period predicate (SQL:2011): a period name or PERIOD (start, end) on
 * the left, then OVERLAPS, EQUALS, CONTAINS, [IMMEDIATELY] PRECEDES or
 * [IMMEDIATELY] SUCCEEDS. */
static int period_predicate_follows(const parser_t *p, const db_expr_t *left)
{
    return left && (left->op == OP_PERIOD || left->op == OP_COLUMN) &&
           (keyword(p, "overlaps") || keyword(p, "equals") || keyword(p, "contains") || keyword(p, "precedes") ||
            keyword(p, "succeeds") || keyword(p, "immediately"));
}

/* A side's start and end: PERIOD (a, b)'s operands, or a period name as
 * two column references bound to the period's columns. */
static int period_operand(parser_t *p, db_expr_t *predicate, db_expr_t **tail, db_expr_t *side)
{
    db_expr_t *part;
    int k;
    if (side->op == OP_PERIOD) {
        part = side->left->next;
        add_arg(predicate, tail, side->left);
        add_arg(predicate, tail, part);
        return 1;
    }
    for (k = 1; k <= 2; k++) {
        part = node(p, OP_COLUMN, side->offset);
        if (!part) return 0;
        part->name = side->name;
        part->qualifier = side->qualifier;
        part->period_part = k;
        add_arg(predicate, tail, part);
    }
    return 0;
}

static db_expr_t *period_predicate(parser_t *p, db_expr_t *left)
{
    db_expr_t *expr, *right, *tail;
    int relation, flags;
    expr = node(p, OP_PERIOD_PREDICATE, p->start);
    if (!expr) return NULL;
    relation = take_keyword(p, "overlaps") ? PERIOD_OVERLAPS : take_keyword(p, "equals") ? PERIOD_EQUALS :
               take_keyword(p, "contains") ? PERIOD_CONTAINS : take_keyword(p, "precedes") ? PERIOD_PRECEDES :
               take_keyword(p, "succeeds") ? PERIOD_SUCCEEDS : -1;
    if (relation < 0) {
        expect_keyword(p, "immediately");
        relation = take_keyword(p, "precedes") ? PERIOD_IMMEDIATELY_PRECEDES : PERIOD_IMMEDIATELY_SUCCEEDS;
        if (relation == PERIOD_IMMEDIATELY_SUCCEEDS) expect_keyword(p, "succeeds");
    }
    right = expression(p, 41);
    if (p->status != DB_OK) return NULL;
    tail = NULL;
    flags = relation;
    if (period_operand(p, expr, &tail, left)) flags |= PERIOD_LEFT_VALUE;
    if (right->op == OP_PERIOD || right->op == OP_COLUMN) {
        if (period_operand(p, expr, &tail, right)) flags |= PERIOD_RIGHT_VALUE;
        else if (relation == PERIOD_CONTAINS) flags |= PERIOD_MAYBE_POINT;
    } else if (relation == PERIOD_CONTAINS) {
        add_arg(expr, &tail, right);
        flags |= PERIOD_POINT;
    } else {
        parse_fail(p, DB_SYNTAX, "expected a period");
        return NULL;
    }
    expr->value.u.basic.integer = flags;
    return p->status == DB_OK ? expr : NULL;
}

static db_expr_t *expression_with(parser_t *p, db_expr_t *first, int minimum);

static db_expr_t *expression(parser_t *p, int minimum)
{
    return expression_with(p, NULL, minimum);
}

/* An expression whose first operand, when given, is already parsed. */
static db_expr_t *expression_with(parser_t *p, db_expr_t *first, int minimum)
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
    op = OP_LITERAL;
    left = first ? first : prefix(p);
    while (p->status == DB_OK) {
        negative = 0;
        if (keyword(p, "not")) {
            look = *p;
            advance(&look);
            if (!keyword(&look, "in") && !keyword(&look, "between") && !keyword(&look, "like") &&
                !keyword(&look,"ilike") && !keyword(&look, "similar") && !keyword(&look, "like_regex") &&
                !keyword(&look, "member") && !keyword(&look, "submultiset"))
                break;
            if (minimum > 40) break;
            negative = 1;
            *p = look;
        }
        if (minimum <= 40 && !negative && match_predicate_follows(p)) {
            left = match_predicate(p, left, 1, p->start);
            continue;
        }
        if (minimum <= 40 && !negative && period_predicate_follows(p, left)) {
            left = period_predicate(p, left);
            continue;
        }
        if (!negative && p->token == TK_LBRACKET) {
            /* array [position] (6.24): an element; UNNEST reads c[[n]], any
             * collection's n-th element or NULL. */
            int unnest;
            offset = p->start;
            advance(p);
            unnest = p->unnesting && p->token == TK_LBRACKET;
            if (unnest) advance(p);
            parent = node(p, unnest ? OP_ELEMENT_OR_NULL : OP_ELEMENT_AT, offset);
            if (!parent) break;
            tail = NULL;
            add_arg(parent, &tail, left);
            add_arg(parent, &tail, expression(p, 0));
            expect(p, TK_RBRACKET);
            if (unnest) expect(p, TK_RBRACKET);
            left = parent;
            continue;
        }
        if (minimum <= 40 && (keyword(p, "member") || keyword(p, "submultiset"))) {
            /* value [NOT] MEMBER [OF] multiset (8.16), multiset [NOT]
             * SUBMULTISET [OF] multiset (8.17). */
            offset = p->start;
            op = keyword(p, "member") ? OP_MEMBER_OF : OP_SUBMULTISET;
            advance(p);
            take_keyword(p, "of");
            parent = node(p, op, offset);
            if (!parent) break;
            tail = NULL;
            add_arg(parent, &tail, left);
            add_arg(parent, &tail, expression(p, 41));
            left = parent;
            if (negative) {
                parent = node(p, OP_NOT, offset);
                if (!parent) break;
                parent->left = left;
                left = parent;
            }
            continue;
        }
        if (!negative && keyword(p, "multiset")) {
            /* multiset MULTISET {UNION | EXCEPT} [ALL | DISTINCT] multiset,
             * MULTISET INTERSECT binding tighter (6.40). */
            int level;
            look = *p;
            advance(&look);
            op = keyword(&look, "union") ? OP_MULTISET_UNION : keyword(&look, "intersect") ? OP_MULTISET_INTERSECT :
                 keyword(&look, "except") ? OP_MULTISET_EXCEPT : OP_LITERAL;
            level = op == OP_MULTISET_INTERSECT ? 47 : 46;
            if (op != OP_LITERAL && minimum <= level) {
                offset = p->start;
                *p = look;
                advance(p);
                parent = node(p, op, offset);
                if (!parent) break;
                parent->value.u.basic.integer = take_keyword(p, "all");
                if (!parent->value.u.basic.integer) take_keyword(p, "distinct");
                tail = NULL;
                add_arg(parent, &tail, left);
                add_arg(parent, &tail, expression(p, level + 1));
                left = parent;
                continue;
            }
        }
        if (!negative && keyword(p, "collate")) {
            /* value COLLATE name (6.31): an explicit collation, binding
             * tighter than any operator. */
            int collation;
            offset = p->start;
            advance(p);
            collation = collation_clause(p);
            if (collation < 0) break;
            parent = node(p, OP_COLLATE, offset);
            if (!parent) break;
            tail = NULL;
            add_arg(parent, &tail, left);
            parent->value.u.basic.integer = collation | DB_COLLATE_EXPLICIT;
            left = parent;
            continue;
        }
        if (!negative && p->token == TK_COLON && p->end < p->size && p->sql[p->end] == ':') {
            /* PostgreSQL's x::type, CAST (x AS type), binding tighter than
             * any operator. */
            offset = p->start;
            advance(p);
            advance(p);
            parent = node(p, OP_CAST, offset);
            if (!parent) break;
            parent->index = 1;
            parent->left = left;
            cast_target(p, parent, 0);
            left = parent;
            continue;
        }
        if (!negative && minimum <= 40 && (p->token == TK_TILDE || p->token == TK_TILDE_STAR ||
                                           p->token == TK_NOT_TILDE || p->token == TK_NOT_TILDE_STAR)) {
            /* PostgreSQL's text ~ pattern, ~* (any case), !~ and !~*: a
             * regular expression match, as LIKE_REGEX's. */
            int token;
            db_expr_t *flag;
            token = p->token;
            offset = p->start;
            advance(p);
            parent = node(p, OP_LIKE_REGEX, offset);
            if (!parent) break;
            tail = NULL;
            add_arg(parent, &tail, left);
            add_arg(parent, &tail, expression(p, 41));
            flag = default_operand(p, 1, 0);
            if (flag && (token == TK_TILDE_STAR || token == TK_NOT_TILDE_STAR)) {
                flag->value.u.basic.text.data = "i";
                flag->value.u.basic.text.size = 1;
            }
            add_arg(parent, &tail, flag);
            left = parent;
            if (token == TK_NOT_TILDE || token == TK_NOT_TILDE_STAR) {
                parent = node(p, OP_NOT, offset);
                if (!parent) break;
                parent->left = left;
                left = parent;
            }
            continue;
        }
        if (!negative && minimum <= 80 && keyword(p, "at")) {
            /* datetime AT TIME ZONE zone | AT LOCAL (6.33), binding tighter
             * than arithmetic: the zone is a primary. */
            look = *p;
            advance(&look);
            if (keyword(&look, "local") || keyword(&look, "time")) {
                offset = p->start;
                *p = look;
                parent = node(p, OP_AT_ZONE, offset);
                if (!parent) break;
                /* at_time_zone: SQL's or PostgreSQL's meaning, as when
                 * prepared (a change of it prepares the statement again). */
                db_value_clear(&parent->value);
                parent->value.u.basic.integer = p->stmt->db->settings[DB_SETTING_AT_TIME_ZONE] != 0;
                p->stmt->db->resolved_names++;
                tail = NULL;
                add_arg(parent, &tail, left);
                parent->index = 1;
                if (!take_keyword(p, "local")) {
                    /* Left to right: x AT TIME ZONE a AT TIME ZONE b. */
                    expect_keyword(p, "time");
                    expect_keyword(p, "zone");
                    add_arg(parent, &tail, expression(p, 81));
                    parent->index = 2;
                }
                left = parent;
                continue;
            }
        }
        if (!negative && minimum <= 60 && (keyword(p, "div") || keyword(p, "mod"))) {
            /* MySQL's a DIV b, TRUNC (a / b), and a MOD b, MOD (a, b): only
             * where an operand follows, so DIV and MOD stay names. */
            int division;
            look = *p;
            advance(&look);
            if (look.token == TK_NUMBER || look.token == TK_DECIMAL || look.token == TK_FLOAT ||
                look.token == TK_PARAMETER || look.token == TK_LPAREN || look.token == TK_MINUS ||
                look.token == TK_PLUS || look.token == TK_STRING ||
                (look.token == TK_NAME && !keyword(&look, "from") && !keyword(&look, "where") &&
                 !keyword(&look, "as") && !keyword(&look, "order") && !keyword(&look, "group"))) {
                division = keyword(p, "div");
                offset = p->start;
                *p = look;
                right = expression(p, 61);
                parent = node(p, division ? OP_DIV : OP_MOD, offset);
                if (!parent || !right) break;
                tail = NULL;
                add_arg(parent, &tail, left);
                add_arg(parent, &tail, right);
                left = parent;
                if (division) {
                    parent = node(p, OP_TRUNC, offset);
                    if (!parent) break;
                    tail = NULL;
                    add_arg(parent, &tail, left);
                    left = parent;
                }
                continue;
            }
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
                if (!keyword(&look, "values")) {
                    /* x op ANY (array), as PostgreSQL writes IN lists. */
                    *p = look;
                    parent = node(p, all ? OP_ALL_ARRAY : OP_ANY_ARRAY, offset);
                    if (!parent) break;
                    parent->value.u.basic.integer = op;
                    tail = NULL;
                    add_arg(parent, &tail, left);
                    add_arg(parent, &tail, expression(p, 0));
                    expect(p, TK_RPAREN);
                    left = parent;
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
        if (op == OP_SIMILAR) expect_keyword(p, "to");
        if (op == OP_IN || op == OP_BETWEEN || op == OP_LIKE || op == OP_ILIKE || op == OP_SIMILAR ||
            op == OP_LIKE_REGEX) {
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
                } else if (op == OP_LIKE_REGEX) {
                    add_arg(parent, &tail, take_keyword(p, "flag") ? expression(p, precedence + 1) :
                                                                   default_operand(p, 1, 0));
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
        if (op == OP_PIPE || op == OP_L2_DISTANCE || op == OP_SPACESHIP || op == OP_NEG_INNER_PRODUCT ||
            op == OP_L1_DISTANCE || op == OP_TS_MATCH || DB_JSONB_OP(op)) {
            parent = node(p,op,offset);
            if (!parent) break;
            tail = NULL;
            add_arg(parent,&tail,left);
            add_arg(parent,&tail,expression(p,precedence+1));
            if (op == OP_TS_MATCH) parent->index = 2;
            else if (op != OP_PIPE && !DB_JSONB_OP(op)) {
                vector_literal(p, parent->left);
                if (parent->left) vector_literal(p, parent->left->next);
            }
            left = parent;
            continue;
        }
        if (op == OP_IS_NULL) {
            int negated;
            negated = take_keyword(p, "not");
            if (keyword(p, "a") || keyword(p, "empty")) {
                /* multiset IS [NOT] A SET (8.19), IS [NOT] EMPTY (8.20). */
                parent = node(p, keyword(p, "a") ? OP_IS_A_SET : OP_IS_EMPTY, offset);
                if (parent == NULL) break;
                if (take_keyword(p, "a")) expect_keyword(p, "set");
                else advance(p);
                parent->index = 1;
                parent->left = left;
                left = parent;
                if (negated) {
                    parent = node(p, OP_NOT, offset);
                    if (parent == NULL) break;
                    parent->left = left;
                    left = parent;
                }
                continue;
            }
            if (take_keyword(p, "json")) {
                parent = node(p, OP_IS_JSON, offset);
                if (parent == NULL) break;
                if (take_keyword(p, "scalar")) parent->value.zone = DB_JSON_TEST_SCALAR;
                else if (take_keyword(p, "array")) parent->value.zone = DB_JSON_TEST_ARRAY;
                else if (take_keyword(p, "object")) parent->value.zone = DB_JSON_TEST_OBJECT;
                else take_keyword(p, "value");
                if (keyword(p, "with") || keyword(p, "without")) {
                    if (take_keyword(p, "with")) parent->value.zone |= DB_JSON_TEST_UNIQUE;
                    else advance(p);
                    expect_keyword(p, "unique");
                    take_keyword(p, "keys");
                }
                parent->index = 1;
                parent->left = left;
                left = parent;
                if (negated) {
                    parent = node(p, OP_NOT, offset);
                    if (parent == NULL) break;
                    parent->left = left;
                    left = parent;
                }
                continue;
            }
            if (take_keyword(p, "distinct")) {
                expect_keyword(p, "from");
                op = negated ? OP_NOT_DISTINCT : OP_DISTINCT;
                right = expression(p, precedence + 1);
            } else if (keyword(p, "normalized") || keyword(p, "nfc") || keyword(p, "nfd") || keyword(p, "nfkc") ||
                       keyword(p, "nfkd")) {
                /* text IS [NOT] [form] NORMALIZED (SQL:2023 T061). */
                parent = node(p, OP_IS_NORMALIZED, offset);
                if (parent == NULL) break;
                parent->value.u.basic.integer = keyword(p, "normalized") ? 0 : normal_form(p);
                expect_keyword(p, "normalized");
                parent->index = 1;
                parent->left = left;
                left = parent;
                if (negated) {
                    parent = node(p, OP_NOT, offset);
                    if (parent == NULL) break;
                    parent->left = left;
                    left = parent;
                }
                continue;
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

/* GEN_RANDOM_UUID(), UUID() or UUID_GENERATE_V4() next. */
static int uuid_default(const parser_t *p)
{
    parser_t look;
    if (!keyword(p, "gen_random_uuid") && !keyword(p, "uuid") && !keyword(p, "uuid_generate_v4")) return 0;
    look = *p;
    advance(&look);
    if (look.token != TK_LPAREN) return 0;
    advance(&look);
    return look.token == TK_RPAREN;
}

static int followed_by(const parser_t *p, enum token_kind token, const char *word);

/* No column, parameter, variable, aggregate, window, subquery, sequence,
 * clock, random number, UUID or SQL-invoked function: the expression's
 * value is the same whenever it is computed. */
static int fixed_tree(const db_expr_t *e, size_t depth)
{
    const db_expr_t *arg;
    if (!e || depth > 64) return 0;
    if (e->op == OP_LITERAL) return 1;
    if (e->op < OP_NEG || e->op == OP_SUBQUERY || e->op == OP_NEXTVAL || e->op == OP_CURRVAL ||
        e->op == OP_SETVAL || e->op == OP_RANDOM || e->op == OP_UUID || e->op == OP_CALL || e->op == OP_SAMPLE ||
        e->op == OP_ADVISORY)
        return 0;
    for (arg = e->left; arg; arg = arg->next)
        if (!fixed_tree(arg, depth + 1)) return 0;
    return !e->right || fixed_tree(e->right, depth + 1);
}

typedef struct folded {
    parser_t *p;
    db_value_t *out;
} folded_t;

static db_status_t folded_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    folded_t *f;
    db_value_t v;
    db_status_t status;
    f = (folded_t *)user;
    status = db_vector_cell(db, &b->columns[0], r, &v);
    if (status != DB_OK) return status;
    if (db_is_string(v.type)) {
        char *copy;
        copy = db_arena_copy(f->p->stmt, v.u.basic.text.data, v.u.basic.text.size);
        if (!copy) return db_alloc_error(db);
        v.u.basic.text.data = copy;
    }
    *f->out = v;
    return DB_OK;
}

/* DEFAULT with an expression of literals, operators, casts and functions
 * whose value is fixed, as PostgreSQL writes defaults ('x'::character
 * varying, (0)::numeric, '{}'::text[]): its value, computed here once. */
static void folded_default(parser_t *p, db_column_t *column)
{
    db_t *db;
    db_expr_t *e;
    db_sql_text_t b;
    folded_t f;
    size_t start, end;
    db_status_t status;
    db = p->stmt->db;
    start = p->start;
    e = expression(p, 0);
    if (!e || p->status != DB_OK) return;
    if (!fixed_tree(e, 0)) {
        p->status = db_fail(db, DB_SYNTAX, start, "a column default must be a constant, CURRENT_TIMESTAMP or "
                            "another datetime value function, a UUID function or a sequence's next value");
        return;
    }
    end = p->token == TK_END ? p->size : p->start;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT ");
    db_sql_add(&b, p->sql + start, end - start);
    f.p = p;
    f.out = &column->default_value;
    db_value_clear(f.out);
    status = db_sql_run_text(db, &b, 0, folded_row, &f);
    db_free(db, b.data);
    if (status != DB_OK) {
        db->error.offset = start;
        p->status = status;
    }
}

/* DEFAULT NEXT VALUE FOR s, PostgreSQL's nextval('s'[::regclass]) or
 * MariaDB's NEXTVAL(s): each row a number from the sequence. 0 when the
 * default is something else. */
static int sequence_default(parser_t *p, db_column_t *column, int domain)
{
    db_table_t **found;
    const char *key;
    char *name;
    size_t offset;
    offset = p->start;
    if (next_value_for(p)) name = relation_name(p, NULL);
    else if (keyword(p, "nextval") && followed_by(p, TK_LPAREN, NULL)) {
        advance(p);
        advance(p);
        name = p->token == TK_STRING ? sequence_string(p) : relation_name(p, NULL);
        expect(p, TK_RPAREN);
    } else return 0;
    if (p->status != DB_OK) return 1;
    if (domain) {
        p->status = db_fail(p->stmt->db, DB_SYNTAX, offset, "a domain's default cannot be a sequence's next value");
        return 1;
    }
    key = name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || !(*found)->sequence) {
        p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, found ? "not a sequence" : "unknown sequence");
        return 1;
    }
    /* ALTER COLUMN SET DEFAULT checks the column's type as it runs. */
    if (column->type != DB_NULL && !db_is_numeric(column->type)) {
        p->status = db_fail(p->stmt->db, DB_TYPE, offset, "a sequence default needs a numeric column");
        return 1;
    }
    column->clock_default = 2;
    column->sequence = name;
    return 1;
}

/* The token after a default's literal carries on an expression. */
static int continues_expression(const parser_t *p)
{
    if (p->token == TK_COLON) return p->end < p->size && p->sql[p->end] == ':';
    return p->token == TK_PLUS || p->token == TK_MINUS || p->token == TK_STAR || p->token == TK_SLASH ||
           p->token == TK_PERCENT || p->token == TK_PIPE || keyword(p, "collate");
}

/* NOW() or TRANSACTION_TIMESTAMP() next: PostgreSQL's and MySQL's
 * CURRENT_TIMESTAMP. */
static int now_call(const parser_t *p)
{
    parser_t look;
    if (!keyword(p, "now") && !keyword(p, "transaction_timestamp")) return 0;
    look = *p;
    advance(&look);
    if (look.token != TK_LPAREN) return 0;
    advance(&look);
    return look.token == TK_RPAREN;
}

/* The literal forms of a default; 0 when the default is none of them. */
static int literal_default(parser_t *p, db_column_t *column)
{
    db_expr_t *literal;
    db_value_t *value;
    int negative, signed_literal;
    value = &column->default_value;
    negative = p->token == TK_MINUS;
    signed_literal = negative || p->token == TK_PLUS;
    if (signed_literal) {
        parser_t look;
        look = *p;
        advance(&look);
        if (look.token != TK_WIDE && look.token != TK_DECIMAL && look.token != TK_NUMBER && look.token != TK_FLOAT)
            return 0;
        advance(p);
    }
    if (p->token == TK_WIDE || p->token == TK_DECIMAL || p->token == TK_NUMBER || p->token == TK_FLOAT) {
        if (p->token == TK_NUMBER) {
            value->type = DB_INTEGER;
            value->u.basic.integer = negative ? -(long)p->number : (long)p->number;
        } else if (p->token == TK_FLOAT) {
            const char *text;
            size_t size;
            text = literal_text(p, &size);
            p->status = db_parse_double(p->stmt->db, text, size, p->start, value);
            if (p->status == DB_OK && negative && value->u.real != 0.0) value->u.real = -value->u.real;
        } else {
            const char *text;
            size_t size;
            text = literal_text(p, &size);
            p->status = p->token == TK_WIDE ? wide_literal(p, text, size, negative, p->start, value) :
                        db_parse_number(p->stmt->db, text, size, negative, DB_DECIMAL, p->start, value);
        }
        advance(p);
    } else if (uuid_default(p)) {
        /* DEFAULT GEN_RANDOM_UUID() (or UUID(), UUID_GENERATE_V4()): a new
         * UUID for each row, in a character column of 36 or more. */
        if (column->type != DB_TEXT || (column->char_limit > 0 && column->char_limit < 36)) {
            parse_fail(p, DB_TYPE, "a UUID default needs a character column of 36 or more"); return 1;
        }
        column->clock_default = 1;
        advance(p);
        expect(p, TK_LPAREN);
        expect(p, TK_RPAREN);
    } else if (now_call(p)) {
        if (column->type != DB_TIMESTAMP && db_zoneless(column->type) != DB_TIMESTAMP) {
            parse_fail(p,DB_TYPE,"current time default must match column type"); return 1;
        }
        column->clock_default = 1;
        advance(p);
        advance(p);
        advance(p);
    } else if (clock_keyword(p) != DB_NULL) {
        if (column->type != clock_keyword(p) && db_zoneless(column->type) != clock_keyword(p)) {
            parse_fail(p,DB_TYPE,"current time default must match column type"); return 1;
        }
        column->clock_default = 1;
        advance(p);
        if (p->token == TK_LPAREN && column->type != DB_DATE) {
            /* The column's own fractional precision applies on assignment. */
            advance(p);
            if (p->status == DB_OK && p->token == TK_RPAREN) {
                /* CURRENT_TIMESTAMP(), as MySQL writes it. */
                advance(p);
                return 1;
            }
            if (p->status == DB_OK && (p->token != TK_NUMBER || p->number > 6)) {
                parse_fail(p, DB_SYNTAX, "time precision must be 0 to 6"); return 1;
            }
            advance(p);
            expect(p, TK_RPAREN);
        }
    } else if (temporal_literal(p,value)) {
        return 1;
    } else if (keyword(p, "unknown")) {
        if (column->type != DB_BOOLEAN) {
            parse_fail(p, DB_TYPE, "DEFAULT UNKNOWN needs a BOOLEAN column"); return 1;
        }
        db_value_clear(value);
        advance(p);
    } else if (p->token == TK_STRING || keyword(p,"true") || keyword(p,"false") || keyword(p,"null")) {
        size_t offset;
        offset = p->start;
        literal = prefix(p);
        if (literal) *value = literal->value;
        if (p->status == DB_OK && value->type == DB_TEXT && !column->domain && !continues_expression(p) &&
            db_is_collection(column->type)) {
            /* '{a,b}', PostgreSQL's array literal; kept in the arena. */
            db_value_t typed;
            char *copy;
            p->status = db_collection_literal(p->stmt, column, value->u.basic.text.data, value->u.basic.text.size,
                                              &typed);
            if (p->status != DB_OK) {
                p->stmt->db->error.offset = offset;
                return 1;
            }
            copy = db_arena_copy(p->stmt, typed.u.basic.text.data, typed.u.basic.text.size);
            if (!copy) { p->status = db_alloc_error(p->stmt->db); return 1; }
            typed.u.basic.text.data = copy;
            *value = typed;
        }
        /* A quoted default of a number, BOOLEAN, datetime or interval
         * column, DEFAULT '5' or DEFAULT '2024-01-01' as PostgreSQL and
         * MySQL write them: the string cast to the column's type. */
        if (p->status == DB_OK && value->type == DB_TEXT && !column->domain && !continues_expression(p) &&
            (db_is_numeric(column->type) || column->type == DB_BOOLEAN || db_is_temporal(column->type) ||
             db_is_interval(column->type) || column->type == DB_JSONB)) {
            db_value_t typed, stored;
            db_value_clear(&stored);
            p->status = db_untyped_value(p->stmt->db, value, column->type, &typed, offset);
            if (p->status == DB_OK && typed.type == DB_JSONB) {
                /* DEFAULT '{}': the document, in the statement's arena. */
                char *kept;
                kept = db_arena_copy(p->stmt, typed.u.basic.text.data, typed.u.basic.text.size);
                db_free(p->stmt->db, (void *)typed.u.basic.text.data);
                typed.u.basic.text.data = kept;
                if (!kept) p->status = db_alloc_error(p->stmt->db);
            }
            if (p->status == DB_OK) p->status = db_copy_cell(p->stmt->db, column, &typed, &stored);
            if (p->status != DB_OK) {
                p->stmt->db->error.offset = offset;
                return 1;
            }
            *value = stored;
        }
    } else return 0;
    return 1;
}

/* DEFAULT ...: a literal, a datetime value function, a UUID function, a
 * sequence's next value, or an expression whose value is fixed. A
 * domain's default (domain 1) is no sequence's. */
static void default_clause(parser_t *p, db_column_t *column, int domain)
{
    parser_t start;
    if (column->has_default) { parse_fail(p, DB_SYNTAX, "duplicate DEFAULT clause"); return; }
    column->has_default = 1;
    start = *p;
    if (sequence_default(p, column, domain)) return;
    if (!literal_default(p, column)) {
        if (p->status == DB_OK) folded_default(p, column);
        return;
    }
    if (p->status == DB_OK && continues_expression(p)) {
        /* 'x'::character varying, -1 * 2, CURRENT_DATE + 1: read again whole. */
        *p = start;
        column->clock_default = 0;
        db_value_clear(&column->default_value);
        folded_default(p, column);
    }
}

static void column_default(parser_t *p, db_column_t *column)
{
    default_clause(p, column, 0);
}

static void session_assignments(parser_t *p);

/* MySQL's ON UPDATE CURRENT_TIMESTAMP [(n)] (or NOW(), LOCALTIMESTAMP)
 * of a datetime column: noted for the trigger that keeps it. */
static void on_update_clock(parser_t *p, db_column_t *column)
{
    db_stmt_t *s;
    size_t i;
    s = p->stmt;
    if (keyword(p, "now") && followed_by(p, TK_LPAREN, NULL)) {
        advance(p);
        advance(p);
        expect(p, TK_RPAREN);
    } else if (keyword(p, "current_timestamp") || keyword(p, "localtimestamp")) {
        advance(p);
        if (p->token == TK_LPAREN) {
            advance(p);
            if (p->token == TK_NUMBER) advance(p);
            expect(p, TK_RPAREN);
        }
    } else {
        parse_fail(p, DB_SYNTAX, "expected CURRENT_TIMESTAMP after ON UPDATE");
        return;
    }
    if (p->status != DB_OK) return;
    if (db_zoneless(column->type) != DB_TIMESTAMP) {
        parse_fail(p, DB_TYPE, "ON UPDATE CURRENT_TIMESTAMP needs a TIMESTAMP or DATETIME column");
        return;
    }
    if (!column->name) return;
    for (i = 0; i < s->on_update_count; i++)
        if (!strcmp(s->on_update[i], column->name)) return;
    if (!s->on_update) {
        s->on_update = (char **)db_arena_alloc(s, DB_MAX_COLUMNS * sizeof(char *));
        s->on_update_zoned = (unsigned char *)db_arena_alloc(s, DB_MAX_COLUMNS);
        if (!s->on_update || !s->on_update_zoned) { p->status = db_alloc_error(s->db); return; }
    }
    if (s->on_update_count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many ON UPDATE columns"); return; }
    s->on_update_zoned[s->on_update_count] = (unsigned char)(column->type != DB_TIMESTAMP);
    s->on_update[s->on_update_count++] = column->name;
}

static void read_query(parser_t *p);
static void query_head(parser_t *p);
static void nested_query(parser_t *p, db_stmt_t **out, int arm);

/* RETURNS TABLE (name type, ...): the columns of a table function's rows. */
static void table_columns(parser_t *p, function_def_t *def)
{
    db_column_t *column;
    size_t i;
    advance(p);
    def->table = 1;
    def->table_names = (char **)db_arena_alloc(p->stmt, DB_MAX_COLUMNS * sizeof(char *));
    def->table_types = (db_column_t *)db_arena_alloc(p->stmt, DB_MAX_COLUMNS * sizeof(db_column_t));
    if (!def->table_names || !def->table_types) { p->status = db_alloc_error(p->stmt->db); return; }
    expect(p, TK_LPAREN);
    while (p->status == DB_OK) {
        if (def->table_count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many table function columns"); return; }
        def->table_names[def->table_count] = identifier(p);
        if (p->status != DB_OK) return;
        for (i = 0; i < def->table_count; i++)
            if (!strcmp(def->table_names[i], def->table_names[def->table_count])) {
                parse_fail(p, DB_CONSTRAINT, "duplicate table function column name"); return;
            }
        column = &def->table_types[def->table_count];
        column_type(p, column);
        column->name = def->table_names[def->table_count];
        def->table_count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    def->returns.type = DB_NULL;
}

/* (params) RETURNS type [characteristics] RETURN, up to the body. */
static void function_signature(parser_t *p, function_def_t *def)
{
    size_t i;
    expect(p, TK_LPAREN);
    while (p->status == DB_OK && p->token != TK_RPAREN) {
        if (def->count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many function parameters"); return; }
        take_keyword(p, "in");
        def->names[def->count] = identifier(p);
        if (p->status != DB_OK) return;
        for (i = 0; i < def->count; i++)
            if (!strcmp(def->names[i], def->names[def->count])) {
                parse_fail(p, DB_CONSTRAINT, "duplicate function parameter name"); return;
            }
        column_type(p, &def->types[def->count]);
        def->types[def->count].name = def->names[def->count];
        def->count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    expect_keyword(p, "returns");
    def->returns_start = p->start;
    if (keyword(p, "table")) table_columns(p, def);
    else column_type(p, &def->returns);
    def->returns_end = p->start;
    while (p->status == DB_OK) {
        if (take_keyword(p, "language")) expect_keyword(p, "sql");
        else if (take_keyword(p, "deterministic")) def->deterministic = 1;
        else if (take_keyword(p, "not")) { expect_keyword(p, "deterministic"); def->deterministic = 0; }
        else if (take_keyword(p, "contains")) { expect_keyword(p, "sql"); def->access = "CONTAINS SQL"; }
        else if (take_keyword(p, "no")) { expect_keyword(p, "sql"); def->access = "NO SQL"; }
        else if (take_keyword(p, "reads")) {
            expect_keyword(p, "sql"); expect_keyword(p, "data");
            def->access = "READS SQL DATA";
        }
        else if (keyword(p, "modifies")) { parse_fail(p, DB_SYNTAX, "a function cannot modify SQL data"); return; }
        else if (take_keyword(p, "returns") || take_keyword(p, "called")) {
            def->null_input = keyword(p, "null");
            if (def->null_input) advance(p);
            expect_keyword(p, "on"); expect_keyword(p, "null"); expect_keyword(p, "input");
        } else if (take_keyword(p, "specific")) identifier(p);
        else if (take_keyword(p, "parameter")) { expect_keyword(p, "style"); expect_keyword(p, "sql"); }
        else break;
    }
    /* RETURN value, inlined where it is called; or an SQL/PSM statement
     * with RETURN statements, which the routine interpreter runs. */
    if (p->status == DB_OK && !take_keyword(p, "return")) {
        if (p->token == TK_END) { parse_fail(p, DB_SYNTAX, "expected a function body"); return; }
        def->compound = 1;
    }
    def->body_start = p->start;
}

/* The body as SELECT CAST((body) AS type), a nested statement of the
 * caller whose parameters each call binds. */
static db_derived_t *function_body(parser_t *p, function_def_t *def, const char *sql, size_t end)
{
    parser_t q;
    db_scope_t scope;
    db_derived_t *d, **tail;
    char *text;
    size_t body, type;
    body = end - def->body_start;
    type = def->returns_end - def->returns_start;
    text = (char *)db_arena_alloc(p->stmt, body + type + 24);
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    if (!text || !d) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    strcpy(text, "SELECT CAST((");
    memcpy(text + 13, sql + def->body_start, body);
    strcpy(text + 13 + body, ") AS ");
    memcpy(text + 18 + body, sql + def->returns_start, type);
    strcpy(text + 18 + body + type, ")");
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.replacing = p->replacing;
    q.in_function = p->in_function;
    q.pending_function = def;
    q.in_function = 1;
    db_scope_enter(p->stmt->db, &scope, def->name);
    advance(&q);
    nested_query(&q, &d->query, 0);
    if (q.status == DB_OK && q.token != TK_END) q.status = db_fail(p->stmt->db, DB_SYNTAX, 0, "invalid function body");
    db_scope_leave(p->stmt->db, &scope);
    p->queries = q.queries;
    if (q.status != DB_OK) {
        /* Report the error where it is in the body's own text. */
        db_error_t *e;
        e = &p->stmt->db->error;
        if (e->offset >= 13 && e->offset < 13 + body) e->offset = def->body_start + e->offset - 13;
        else e->offset = def->body_start;
        p->status = q.status;
        return NULL;
    }
    d->parameters = 0;             /* Each call binds them, not the caller. */
    d->kind = SOURCE_SCALAR;
    d->query->batch_capacity = 1;
    if (ds_vec_size(&d->query->aggregates) || ds_vec_size(&d->query->windows)) {
        parse_fail(p, DB_TYPE, "a function body cannot contain an aggregate or window function");
        return NULL;
    }
    {
        /* RETURN assigns the body's value to the result: CAST converts, but
         * only between types an assignment accepts. */
        db_program_t *program;
        db_instruction_t *root;
        program = ((db_projection_t *)ds_vec_at(&d->query->projections, 0))->program;
        root = (db_instruction_t *)ds_vec_at(&program->code, ds_vec_size(&program->code) - 2);
        if (root->result_type != DB_UNKNOWN && root->result_type != DB_NULL &&
            !db_can_assign_type(root->result_type, def->returns.type)) {
            parse_fail(p, DB_TYPE, "function body type differs from its return type");
            return NULL;
        }
    }
    p->status = db_derived_schema(d, (char *)def->name, NULL, 0);
    return p->status == DB_OK ? d : NULL;
}

/* A table function's body (T326): the query after RETURN [TABLE], in sql
 * up to size, a nested statement whose parameters are the function's and
 * which each call binds. Its columns are as many as RETURNS TABLE names,
 * each assignable to its column's type. */
static db_derived_t *table_body(parser_t *p, function_def_t *def, const char *sql, size_t size,
                                char *alias, char **names, size_t given)
{
    parser_t q;
    db_scope_t scope;
    db_derived_t *d, **tail;
    db_column_t columns[DB_MAX_COLUMNS];
    size_t i, width;
    int type, paren;
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    d->call = (db_call_t *)db_arena_alloc(p->stmt, sizeof(*d->call));
    if (!d || !d->call) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = sql;
    q.size = size;
    q.position = def->body_start;
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.replacing = p->replacing;
    q.pending_function = def;
    q.in_function = 1;
    db_scope_enter(p->stmt->db, &scope, def->name);
    advance(&q);
    paren = 0;
    if (keyword(&q, "table") || q.token == TK_LPAREN) {
        /* RETURN TABLE (query) or RETURN (query): the query within, when
         * the parentheses hold all of it; TABLE name alone is an explicit
         * table. */
        parser_t look;
        size_t depth;
        look = q;
        if (keyword(&look, "table")) advance(&look);
        if (look.token == TK_LPAREN) {
            parser_t inner;
            inner = look;
            for (depth = 0; look.status == DB_OK && look.token != TK_END; advance(&look)) {
                if (look.token == TK_LPAREN) depth++;
                else if (look.token == TK_RPAREN && !--depth) break;
            }
            if (look.status == DB_OK && look.token == TK_RPAREN) {
                advance(&look);
                if (look.status == DB_OK && look.token == TK_END) {
                    q = inner;
                    advance(&q);
                    paren = 1;
                }
            }
            if (look.status != DB_OK) db_clear_error(p->stmt->db);
        }
    }
    nested_query(&q, &d->query, 0);
    if (paren) expect(&q, TK_RPAREN);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "invalid function body");
    db_scope_leave(p->stmt->db, &scope);
    p->queries = q.queries;
    if (q.status != DB_OK) { p->status = q.status; return NULL; }
    d->parameters = 0;             /* Each call binds them, not the caller. */
    d->kind = SOURCE_TABLE;
    width = db_column_count(d->query);
    if (width != def->table_count) {
        parse_fail(p, DB_TYPE, "a table function's query has a different number of columns than RETURNS TABLE");
        return NULL;
    }
    for (i = 0; i < width; i++) {
        type = (int)db_column_type(d->query, i);
        if (type != DB_NULL && type != DB_UNKNOWN && type != DB_PAIR &&
            !db_can_assign_type(type, def->table_types[i].type)) {
            parse_fail(p, DB_TYPE, "function body type differs from its return type");
            return NULL;
        }
    }
    /* The rows are of the declared columns, renamed as the call says. */
    for (i = 0; i < width; i++) {
        columns[i] = def->table_types[i];
        columns[i].name = given ? names[i] : def->table_names[i];
        columns[i].domain = NULL;
        columns[i].not_null = columns[i].has_default = columns[i].clock_default = 0;
    }
    p->status = db_make_table(p->stmt->db, alias, columns, width, &d->table);
    d->call->name = def->name;
    return p->status == DB_OK ? d : NULL;
}

/* The statement compiled this view or function: replacing or dropping it
 * detaches the entry, which the statement notices before it runs again. */
static void depend(parser_t *p, db_table_t *t)
{
    if (p->status != DB_OK) return;
    if (ds_vec_push(&p->stmt->definitions, &t) != DS_OK) { p->status = db_alloc_error(p->stmt->db); return; }
    t->plan_refs++;
}

/* Functions and procedures are SQL-invoked routines: catalog entries
 * that are not tables. */
int db_is_function(const db_table_t *t)
{
    return t->view_text && (!strncmp(t->view_text, "FUNCTION ", 9) || !strncmp(t->view_text, "PROCEDURE ", 10));
}

int db_is_procedure(const db_table_t *t)
{
    return t->view_text && !strncmp(t->view_text, "PROCEDURE ", 10);
}

db_status_t db_function_signature(db_t *db, const char *text, db_signature_t *out)
{
    parser_t q;
    function_def_t *def;
    db_stmt_t *stmt;
    size_t i;
    db_status_t status;
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    def = (function_def_t *)db_arena_alloc(stmt, sizeof(*def));
    if (!def) { db_finalize(stmt); return db_alloc_error(db); }
    memset(&q, 0, sizeof(q));
    memset(def, 0, sizeof(*def));
    q.stmt = stmt;
    def->procedure = !strncmp(text, "PROCEDURE ", 10);
    q.sql = text + (def->procedure ? 10 : 9);
    q.size = strlen(q.sql);
    advance(&q);
    if (def->procedure) procedure_signature(&q, def);
    else function_signature(&q, def);
    status = q.status;
    if (status == DB_OK) {
        memset(out, 0, sizeof(*out));
        out->count = def->count;
        out->procedure = def->procedure;
        for (i = 0; i < def->count; i++) {
            out->modes[i] = def->procedure ? def->modes[i] : 1;
            strcpy(out->names[i], def->names[i]);
            out->types[i] = def->types[i];
            out->types[i].name = out->names[i];
            out->types[i].domain = NULL;
        }
        out->returns = def->returns;
        out->returns.name = NULL;
        out->returns.domain = NULL;
        out->result_sets = def->result_sets;
        out->table = def->table;
        out->table_count = def->table_count;
        for (i = 0; i < def->table_count; i++) {
            strcpy(out->table_names[i], def->table_names[i]);
            out->table_types[i] = def->table_types[i];
            out->table_types[i].name = out->table_names[i];
            out->table_types[i].domain = NULL;
        }
        out->body = q.sql + def->body_start;
        out->null_input = def->null_input;
        out->deterministic = def->deterministic;
        /* A procedure that states none may do anything. */
        out->access = def->access ? def->access : def->procedure ? "MODIFIES SQL DATA" : "CONTAINS SQL";
    }
    db_finalize(stmt);
    return status;
}

/* DROP DOMAIN: a function whose parameters or result have the domain. */
db_status_t db_domain_function(db_t *db, const char *domain, const char **function)
{
    parser_t q;
    db_scope_t scope;
    function_def_t *def;
    db_stmt_t *stmt;
    db_table_t *t;
    size_t cursor, i;
    const void *key;
    void *entry;
    db_status_t status;
    int used;
    *function = NULL;
    cursor = 0;
    while (!*function && ds_rh_map_next(&db->catalog, &cursor, &key, &entry)) {
        t = *(db_table_t **)entry;
        if (!db_is_function(t)) continue;
        status = db_statement_new(db, &stmt);
        if (status != DB_OK) return status;
        def = (function_def_t *)db_arena_alloc(stmt, sizeof(*def));
        if (!def) { db_finalize(stmt); return db_alloc_error(db); }
        memset(&q, 0, sizeof(q));
        memset(def, 0, sizeof(*def));
        q.stmt = stmt;
        def->procedure = db_is_procedure(t);
        q.sql = t->view_text + (def->procedure ? 10 : 9);
        q.size = strlen(q.sql);
        db_scope_enter(db, &scope, t->name);
        advance(&q);
        if (def->procedure) procedure_signature(&q, def);
        else function_signature(&q, def);
        db_scope_leave(db, &scope);
        used = q.status == DB_OK && def->returns.domain && !strcmp(def->returns.domain, domain);
        for (i = 0; q.status == DB_OK && i < def->count; i++)
            if (def->types[i].domain && !strcmp(def->types[i].domain, domain)) used = 1;
        status = q.status;
        db_finalize(stmt);
        if (status == DB_NOMEM) return status;
        if (used) *function = t->name;
    }
    db_clear_error(db);
    return DB_OK;
}

/* A call of an SQL-invoked function: its stored definition is read again
 * so each call site has its own body statement. */
/* One routine of a call: its definition read again, so each call site has
 * its own body. NULL with *misfit 1 for a table function, 2 for another
 * number of arguments. */
static db_call_t *routine_call(parser_t *p, db_expr_t *expr, db_table_t *entry, int *misfit)
{
    const char *key;
    function_def_t *def;
    db_call_t *call;
    parser_t q;
    db_scope_t scope;
    size_t end;
    *misfit = 0;
    def = (function_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    call = (db_call_t *)db_arena_alloc(p->stmt, sizeof(*call));
    if (!def || !call) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    def->name = entry->name;
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = entry->view_text + 9;
    q.size = strlen(q.sql);
    db_scope_enter(p->stmt->db, &scope, def->name);
    advance(&q);
    function_signature(&q, def);
    db_scope_leave(p->stmt->db, &scope);
    if (q.status != DB_OK) {
        /* A parameter's domain needs memory to read; anything else is damage. */
        p->status = q.status == DB_NOMEM ? q.status : db_fail(p->stmt->db, DB_CORRUPT, 0, "invalid stored function");
        return NULL;
    }
    if (def->table) { *misfit = 1; return NULL; }
    if (expr->index != def->count) { *misfit = 2; return NULL; }
    depend(p, entry);
    {
        /* EXECUTE is the routine's, for all its overloads (T341). */
        char *routine;
        routine = db_arena_copy(p->stmt, entry->name, db_routine_name_length(entry->name));
        if (!routine) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        db_require(p->stmt, routine, NULL, PRIV_EXECUTE);
    }
    if (p->status != DB_OK) return NULL;
    for (end = q.size; end > def->body_start && space((unsigned char)q.sql[end - 1]); end--) {}
    call->psm = def->compound;
    call->result = def->returns;
    call->result.domain = NULL;
    call->result.name = "result";
    if (call->psm) {
        /* Run by routine.c at each call, compiled once per execution of
         * the statement; the statement frees it as it resets. */
        call->next_psm = p->stmt->psm_calls;
        p->stmt->psm_calls = call;
    }
    if (!call->psm) call->body = function_body(p, def, q.sql, end);
    if (!call->psm && !call->body) {
        /* The stored body no longer compiles: name the function at the call. */
        db_function_error(p->stmt->db, entry->name, expr->offset);
        return NULL;
    }
    call->name = db_arena_copy(p->stmt, entry->name, strlen(entry->name));
    call->types = (db_column_t *)db_arena_alloc(p->stmt, (def->count + 1) * sizeof(db_column_t));
    if (!call->name || !call->types) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memcpy(call->types, def->types, def->count * sizeof(db_column_t));
    for (end = 0; end < def->count; end++) {
        /* An argument for a domain parameter must satisfy the domain. */
        db_table_t **domain;
        db_stmt_t *rules;
        if (!def->types[end].domain) continue;
        if (!call->domains) {
            call->domains = (db_stmt_t **)db_arena_alloc(p->stmt, def->count * sizeof(db_stmt_t *));
            if (!call->domains) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        }
        key = def->types[end].domain;
        domain = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
        if (!domain || !db_is_domain(*domain)) { parse_fail(p, DB_NOT_FOUND, "unknown domain"); return NULL; }
        p->status = db_domain_rules(p->stmt->db, *domain, &rules);
        if (p->status != DB_OK) return NULL;
        if (ds_vec_push(&p->stmt->domain_rules, &rules) != DS_OK) {
            db_finalize(rules);
            p->status = db_alloc_error(p->stmt->db);
            return NULL;
        }
        call->domains[end] = rules;
    }
    call->count = def->count;
    call->null_input = def->null_input;
    call->returns = def->returns.type;
    /* The body reads the caller's clock. */
    if (call->body && call->body->query->uses_clock) p->stmt->uses_clock = 1;
    return call;
}

/* A call of an SQL-invoked function. With overloads (T341), every one
 * that takes as many arguments is compiled; typing the call picks the one
 * the arguments' types fit best (db_overload). */
static int function_call(parser_t *p, db_expr_t *expr)
{
    db_table_t **found, *entries[DB_MAX_OVERLOADS];
    db_call_t *call, *first, *last;
    db_expr_t *tail;
    const char *key;
    char overload[64];
    size_t count, i;
    unsigned n;
    int misfit, tables;
    if (p->probing) return 0;
    if (!p->qualified_call && !strchr(expr->name, '.')) expr->name = resolve_name(p, expr->name);
    p->qualified_call = 0;
    if (p->status != DB_OK) return 1;
    key = expr->name;
    count = 0;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (found && db_is_function(*found) && !db_is_procedure(*found)) entries[count++] = *found;
    for (n = 2; p->stmt->db->overloads && n <= DB_MAX_OVERLOADS; n++) {
        if (!db_overload_key(expr->name, n, overload)) break;
        key = overload;
        found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
        if (found && db_is_function(*found) && !db_is_procedure(*found)) entries[count++] = *found;
    }
    if (!count) return 0;
    if (p->replacing && !strcmp(p->replacing, expr->name)) {
        parse_fail(p, DB_CONSTRAINT, "a function cannot call itself"); return 1;
    }
    tail = NULL;
    expr->index = 0;
    if (p->token == TK_LPAREN) {
        parser_t look;
        look = *p;
        advance(&look);
        if (look.token == TK_RPAREN) { *p = look; advance(p); }
        else arg_list(p, expr, &tail);
    }
    if (p->status != DB_OK) return 1;
    first = last = NULL;
    tables = 0;
    for (i = 0; i < count; i++) {
        call = routine_call(p, expr, entries[i], &misfit);
        if (p->status != DB_OK) return 1;
        if (!call) {
            tables += misfit == 1;
            continue;
        }
        call->first_overload = first ? first : call;
        if (last) last->overload = call;
        else first = call;
        last = call;
    }
    if (!first) {
        if (tables == (int)count)
            p->status = db_fail(p->stmt->db, DB_TYPE, expr->offset, "a table function is read in FROM, as TABLE (f (...))");
        else parse_fail(p, DB_SYNTAX, "wrong number of function arguments");
        return 1;
    }
    expr->op = OP_CALL;
    expr->value.u.call = first;
    return 1;
}

static void add_column(parser_t *p, db_column_t *column);

/* ---- triggers ---------------------------------------------------------- */

int db_is_trigger(const db_table_t *t)
{
    return t->view_text && !strncmp(t->view_text, "TRIGGER ", 8);
}

static void copy_identifier(parser_t *p, char *out)
{
    char *name;
    name = identifier(p);
    if (name) strcpy(out, name);
}

/* Skip an expression or statement: stop before a ',' (when commas), a
 * ';' or a block's END at depth zero, or at the end of the text. CASE
 * expressions have END of their own. */
static size_t scan_span(parser_t *p, int commas, int block)
{
    size_t parens, cases;
    parens = cases = 0;
    while (p->status == DB_OK && p->token != TK_END) {
        if (p->token == TK_LPAREN) parens++;
        else if (p->token == TK_RPAREN) {
            if (!parens) break;
            parens--;
        } else if (!parens && (p->token == TK_SEMI || (commas && p->token == TK_COMMA))) break;
        else if (keyword(p, "case")) cases++;
        else if (keyword(p, "end")) {
            if (cases) cases--;
            else if (block && !parens) break;
        }
        advance(p);
    }
    return p->start;
}

static db_trigger_step_t *trigger_step_new(parser_t *p, db_trigger_def_t *def, int kind)
{
    db_trigger_step_t *step;
    if (def->step_count == DB_MAX_TRIGGER_STEPS) {
        parse_fail(p, DB_LIMIT, "too many statements in a trigger"); return NULL;
    }
    step = &def->steps[def->step_count++];
    memset(step, 0, sizeof(*step));
    step->kind = kind;
    return step;
}

/* SET alias.column = expression [, ...]; SIGNAL SQLSTATE [VALUE] 'xxxxx'
 * [SET MESSAGE_TEXT = 'text']; or a data change statement. */
static void trigger_step(parser_t *p, db_trigger_def_t *def, int block)
{
    db_trigger_step_t *step;
    char first[64];
    if (take_keyword(p, "set")) {
        do {
            step = trigger_step_new(p, def, STEP_SET);
            if (!step) return;
            copy_identifier(p, first);
            if (p->status == DB_OK && p->token == TK_DOT) {
                advance(p);
                if (strcmp(first, def->new_row)) {
                    parse_fail(p, DB_SYNTAX, "SET assigns to the NEW row's columns"); return;
                }
                copy_identifier(p, step->target);
            } else strcpy(step->target, first);
            expect(p, TK_EQ);
            step->start = p->start;
            step->end = scan_span(p, 1, block);
            if (p->status == DB_OK && step->end == step->start) {
                parse_fail(p, DB_SYNTAX, "expected an expression"); return;
            }
            if (p->token != TK_COMMA) break;
            advance(p);
        } while (p->status == DB_OK);
    } else if (take_keyword(p, "signal")) {
        char *text;
        size_t size;
        step = trigger_step_new(p, def, STEP_SIGNAL);
        if (!step) return;
        expect_keyword(p, "sqlstate");
        take_keyword(p, "value");
        if (p->status == DB_OK && p->token != TK_STRING) { parse_fail(p, DB_SYNTAX, "expected an SQLSTATE string"); return; }
        text = string_literal(p, &size);
        if (!text) return;
        if (size != 5) { parse_fail(p, DB_SYNTAX, "an SQLSTATE has five characters"); return; }
        memcpy(step->sqlstate, text, 6);
        strcpy(step->message, "unhandled user-defined exception");
        if (take_keyword(p, "set")) {
            expect_keyword(p, "message_text");
            expect(p, TK_EQ);
            if (p->status == DB_OK && p->token != TK_STRING) { parse_fail(p, DB_SYNTAX, "expected a message string"); return; }
            text = string_literal(p, &size);
            if (!text) return;
            if (size > sizeof(step->message) - 1) size = sizeof(step->message) - 1;
            memcpy(step->message, text, size);
            step->message[size] = '\0';
        }
    } else {
        step = trigger_step_new(p, def, STEP_SQL);
        if (!step) return;
        if (!keyword(p, "insert") && !keyword(p, "update") && !keyword(p, "delete") && !keyword(p, "merge") &&
            !keyword(p, "call")) {
            parse_fail(p, DB_SYNTAX, "a trigger runs INSERT, UPDATE, DELETE, MERGE, CALL, SET or SIGNAL"); return;
        }
        step->start = p->start;
        step->end = scan_span(p, 0, block);
    }
}

/* {BEFORE | AFTER} event [OR event ...] ON table [REFERENCING ...]
 * [FOR EACH {ROW | STATEMENT}] [WHEN (condition)] action */
static void trigger_definition(parser_t *p, db_trigger_def_t *def)
{
    int event;
    memset(def, 0, sizeof(*def));
    if (take_keyword(p, "before")) def->before = 1;
    else if (take_keyword(p, "instead")) {
        expect_keyword(p, "of");
        def->instead = 1;
    } else expect_keyword(p, "after");
    do {
        if (take_keyword(p, "insert")) event = DB_EVENT_INSERT;
        else if (take_keyword(p, "delete")) event = DB_EVENT_DELETE;
        else if (take_keyword(p, "update")) {
            event = DB_EVENT_UPDATE;
            if (take_keyword(p, "of")) {
                do {
                    if (def->column_count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many columns"); return; }
                    copy_identifier(p, def->columns[def->column_count++]);
                    if (p->token != TK_COMMA) break;
                    advance(p);
                } while (p->status == DB_OK);
            }
        } else { parse_fail(p, DB_SYNTAX, "expected INSERT, UPDATE or DELETE"); return; }
        if (def->events & event) { parse_fail(p, DB_SYNTAX, "an event is named twice"); return; }
        def->events |= event;
    } while (p->status == DB_OK && take_keyword(p, "or"));
    expect_keyword(p, "on");
    {
        /* ON [schema.]table: the table's key (at most 63 bytes). */
        char *name;
        name = relation_name(p, NULL);
        if (p->status == DB_OK && name) strcpy(def->table, name);
    }
    if (take_keyword(p, "referencing")) {
        int any;
        any = 0;
        while (p->status == DB_OK && (keyword(p, "old") || keyword(p, "new"))) {
            int old, table;
            char *out;
            old = keyword(p, "old");
            advance(p);
            table = take_keyword(p, "table");
            if (!table) take_keyword(p, "row");
            take_keyword(p, "as");
            out = old ? (table ? def->old_table : def->old_row) : (table ? def->new_table : def->new_row);
            if (*out) { parse_fail(p, DB_SYNTAX, "a transition name is given twice"); return; }
            copy_identifier(p, out);
            any = 1;
        }
        if (p->status == DB_OK && !any) { parse_fail(p, DB_SYNTAX, "expected OLD or NEW"); return; }
    }
    if (take_keyword(p, "for")) {
        expect_keyword(p, "each");
        if (take_keyword(p, "row")) def->row = 1;
        else expect_keyword(p, "statement");
    } else if (def->instead) def->row = 1;
    else if (!*def->old_table && !*def->new_table && p->status == DB_OK) {
        /* No FOR EACH clause, as SQLite writes its triggers: a body that
         * reads NEW.column or OLD.column needs the row, so it is a row
         * trigger; otherwise a statement trigger, as SQL has it. */
        parser_t look;
        look = *p;
        while (look.status == DB_OK && look.token != TK_END) {
            if (look.token == TK_NAME && !look.quoted && (keyword(&look, "new") || keyword(&look, "old")) &&
                followed_by(&look, TK_DOT, NULL)) {
                def->row = 1;
                break;
            }
            advance(&look);
        }
        if (look.status != DB_OK) db_clear_error(p->stmt->db);
    }
    if (p->status != DB_OK) return;
    if (def->instead && !def->row) {
        parse_fail(p, DB_SYNTAX, "INSTEAD OF triggers are row triggers"); return;
    }
    if (def->instead && (*def->old_table || *def->new_table)) {
        parse_fail(p, DB_SYNTAX, "INSTEAD OF triggers have no transition tables"); return;
    }
    if (def->instead && def->column_count) {
        /* The trigger replaces the whole change, whatever it sets. */
        parse_fail(p, DB_SYNTAX, "INSTEAD OF UPDATE triggers have no column list"); return;
    }
    if (!def->row && (*def->old_row || *def->new_row)) {
        parse_fail(p, DB_SYNTAX, "OLD and NEW rows belong to FOR EACH ROW triggers"); return;
    }
    if (def->before && (*def->old_table || *def->new_table)) {
        parse_fail(p, DB_SYNTAX, "BEFORE triggers have no transition tables"); return;
    }
    if (((*def->old_row || *def->old_table) && def->events == DB_EVENT_INSERT) ||
        ((*def->new_row || *def->new_table) && def->events == DB_EVENT_DELETE)) {
        parse_fail(p, DB_SYNTAX, "the event has no such transition rows"); return;
    }
    /* Without REFERENCING, rows are NEW and OLD as in most systems. */
    if (def->row && !*def->new_row && !*def->old_row) {
        if (def->events != DB_EVENT_DELETE) strcpy(def->new_row, "new");
        if (def->events != DB_EVENT_INSERT) strcpy(def->old_row, "old");
    }
    if (take_keyword(p, "when")) {
        /* WHEN (condition), or SQLite's WHEN condition. */
        parser_t look;
        look = *p;
        if (look.token == TK_LPAREN) {
            advance(&look);
            def->when_start = look.start;
            def->when_end = scan_span(&look, 0, 0);
            expect(&look, TK_RPAREN);
        }
        if (p->token == TK_LPAREN && look.status == DB_OK && def->when_end > def->when_start &&
            look.token == TK_NAME && !look.quoted) {
            *p = look;
        } else {
            if (look.status != DB_OK) db_clear_error(p->stmt->db);
            def->when_start = p->start;
            if (!expression(p, 0)) return;
            def->when_end = p->start;
            while (def->when_end > def->when_start && space((unsigned char)p->sql[def->when_end - 1]))
                def->when_end--;
        }
    }
    if (p->status != DB_OK) return;
    def->action_start = p->start;
    if (keyword(p, "begin")) {
        /* BEGIN ATOMIC ... END; SQLite and MySQL write BEGIN ... END. */
        advance(p);
        take_keyword(p, "atomic");
        while (p->status == DB_OK && !keyword(p, "end")) {
            if (p->token == TK_END) { parse_fail(p, DB_SYNTAX, "expected END"); return; }
            trigger_step(p, def, 1);
            if (p->status == DB_OK && p->token == TK_SEMI) advance(p);
            else if (p->status == DB_OK && !keyword(p, "end")) { parse_fail(p, DB_SYNTAX, "expected ;"); return; }
        }
        expect_keyword(p, "end");
        if (p->status == DB_OK && !def->step_count) parse_fail(p, DB_SYNTAX, "a trigger needs a statement");
    } else trigger_step(p, def, 0);
}

db_status_t db_trigger_parse(db_t *db, const char *text, db_trigger_def_t *def)
{
    parser_t q;
    db_stmt_t *stmt;
    db_status_t status;
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    memset(&q, 0, sizeof(q));
    q.stmt = stmt;
    q.sql = text;
    q.size = strlen(text);
    q.position = 8;
    advance(&q);
    trigger_definition(&q, def);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "invalid stored trigger");
    status = q.status;
    db_finalize(stmt);
    return status == DB_SYNTAX ? db_fail(db, DB_CORRUPT, 0, "invalid stored trigger") : status;
}

/* SQL for a column's type, for CAST(? AS type). */
static void type_sql(const db_column_t *c, char *out)
{
    static const char *const fields[] = {"", "YEAR", "MONTH", "DAY", "HOUR", "MINUTE", "SECOND"};
    switch (c->type) {
    case DB_INTEGER: strcpy(out, c->smallint ? "SMALLINT" : "INTEGER"); break;
    case DB_BIGINT: strcpy(out, "BIGINT"); break;
    case DB_BOOLEAN: strcpy(out, "BOOLEAN"); break;
    case DB_DOUBLE: strcpy(out, "DOUBLE PRECISION"); break;
    case DB_DECIMAL:
        if (c->precision) sprintf(out, "DECIMAL(%u,%u)", (unsigned)c->precision, (unsigned)c->scale);
        else strcpy(out, "DECIMAL");
        break;
    case DB_DATE: strcpy(out, "DATE"); break;
    case DB_TIME: sprintf(out, "TIME(%u)", (unsigned)c->precision); break;
    case DB_TIMESTAMP: sprintf(out, "TIMESTAMP(%u)", (unsigned)c->precision); break;
    case DB_TIME_TZ: sprintf(out, "TIME(%u) WITH TIME ZONE", (unsigned)c->precision); break;
    case DB_TIMESTAMP_TZ: sprintf(out, "TIMESTAMP(%u) WITH TIME ZONE", (unsigned)c->precision); break;
    case DB_INTERVAL_YM: case DB_INTERVAL_DT:
        if (c->precision / 16 == c->precision % 16) sprintf(out, "INTERVAL %s", fields[c->precision / 16 % 7]);
        else sprintf(out, "INTERVAL %s TO %s", fields[c->precision / 16 % 7], fields[c->precision % 16 % 7]);
        if (c->precision % 16 == 6) sprintf(out + strlen(out), "(%u)", (unsigned)c->scale);
        break;
    case DB_BINARY:
        if (c->fixed_char && c->char_limit > 0) sprintf(out, "BINARY(%ld)", c->char_limit);
        else if (c->char_limit > 0) sprintf(out, "VARBINARY(%ld)", c->char_limit);
        else strcpy(out, "BLOB");
        break;
    case DB_JSONB: strcpy(out, "JSONB"); break;
    default:
        if (c->fixed_char && c->char_limit > 0) sprintf(out, "CHAR(%ld)", c->char_limit);
        else if (c->char_limit > 0) sprintf(out, "VARCHAR(%ld)", c->char_limit);
        else strcpy(out, "TEXT");
        break;
    }
}

/* The transition row a name refers to: 0 NEW, 1 OLD, -1 neither. A
 * quoted name matches exactly, "n" as well as n. */
static int transition_side(const parser_t *q, const db_trigger_def_t *def)
{
    parser_t look;
    char *name;
    if (q->token != TK_NAME) return -1;
    if (!q->quoted) {
        if (*def->new_row && keyword(q, def->new_row)) return 0;
        if (*def->old_row && keyword(q, def->old_row)) return 1;
        return -1;
    }
    look = *q;
    name = identifier(&look);
    if (look.status != DB_OK || !name) return -1;
    if (*def->new_row && !strcmp(name, def->new_row)) return 0;
    if (*def->old_row && !strcmp(name, def->old_row)) return 1;
    return -1;
}

db_status_t db_trigger_rewrite(db_t *db, const db_trigger_def_t *def, const db_table_t *t, const char *text,
                               size_t start, size_t end, const char *prefix, const char *suffix,
                               char **out, unsigned short **map, size_t *count)
{
    parser_t q;
    db_stmt_t *stmt;
    char *sql, type[80];
    size_t used, capacity, copied, i, width, mark;
    unsigned short *params;
    db_status_t status;
    *out = NULL; *map = NULL; *count = 0;
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    width = ds_vec_size(&t->columns);
    capacity = strlen(prefix) + strlen(suffix) + (end - start) + 1;
    sql = NULL;
    params = NULL;
    memset(&q, 0, sizeof(q));
    q.stmt = stmt;
    q.sql = text;
    q.size = end;
    q.position = start;
    advance(&q);
    /* Count references first to size the output. */
    while (q.status == DB_OK && q.token != TK_END) {
        if (transition_side(&q, def) >= 0) {
            advance(&q);
            if (q.token == TK_DOT) { (*count)++; capacity += sizeof(type) + 12; }
            continue;
        }
        advance(&q);
    }
    status = q.status;
    if (status == DB_OK) {
        sql = (char *)db_alloc(db, capacity);
        params = (unsigned short *)db_alloc(db, (*count + 1) * sizeof(*params));
        if (!sql || !params) status = db_alloc_error(db);
    }
    if (status == DB_OK && sql && params) {
        strcpy(sql, prefix);
        used = strlen(prefix);
        copied = start;
        *count = 0;
        q.position = start;
        q.status = DB_OK;
        advance(&q);
        while (q.status == DB_OK && q.token != TK_END) {
            int side;
            side = transition_side(&q, def);
            if (side < 0) { advance(&q); continue; }
            mark = q.start;
            advance(&q);
            if (q.token != TK_DOT) continue;
            advance(&q);
            {
                char column[64];
                copy_identifier(&q, column);
                if (q.status != DB_OK) break;
                for (i = 0; i < width; i++)
                    if (!strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i))->name, column)) break;
                if (i == width) { q.status = db_fail(db, DB_NOT_FOUND, 0, "unknown column of a transition row"); break; }
            }
            memcpy(sql + used, text + copied, mark - copied);
            used += mark - copied;
            {
                char piece[sizeof(type) + 12];
                type_sql((db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, i), type);
                sprintf(piece, "CAST(? AS %s)", type);
                memcpy(sql + used, piece, strlen(piece));
                used += strlen(piece);
            }
            params[(*count)++] = (unsigned short)(side * DB_MAX_COLUMNS + i);
            copied = q.start;              /* The next token, or the end. */
        }
        status = q.status;
        if (status == DB_OK) {
            memcpy(sql + used, text + copied, end - copied);
            used += end - copied;
            strcpy(sql + used, suffix);
        }
    }
    db_finalize(stmt);
    if (status != DB_OK) {
        db_free(db, sql);
        db_free(db, params);
        *count = 0;
        return status;
    }
    *out = sql;
    *map = params;
    return DB_OK;
}

/* CREATE TRIGGER name ... : the definition is kept as text, checked by
 * compiling its statements when it is created. */
static void create_trigger(parser_t *p)
{
    db_trigger_def_t *def;
    db_column_t column;
    size_t begin, end;
    char *text;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->db->defining = 1;
    p->stmt->table_name = object_name(p, 1);
    if (p->status != DB_OK) return;
    def = (db_trigger_def_t *)db_alloc(p->stmt->db, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return; }
    begin = p->start;
    trigger_definition(p, def);
    end = p->start;
    /* Its owner needs TRIGGER on the table. */
    if (p->status == DB_OK) db_require(p->stmt, def->table, NULL, PRIV_TRIGGER);
    if (p->status == DB_OK) {
        memset(&column, 0, sizeof(column));
        column.name = db_arena_copy(p->stmt, def->table, strlen(def->table));
        column.type = DB_INTEGER;
        if (!column.name) p->status = db_alloc_error(p->stmt->db);
        else add_column(p, &column);
    }
    db_free(p->stmt->db, def);
    if (p->status != DB_OK) return;
    while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
    /* Triggers of one event fire in the order they were created (T218):
     * the order, one past the latest, is a comment after TRIGGER, which
     * the stored definition's parse skips. */
    {
        char order[32];
        size_t n;
        sprintf(order, "/*%lu*/ ", db_trigger_next_order(p->stmt->db));
        n = strlen(order);
        text = (char *)db_arena_alloc(p->stmt, end - begin + 9 + n);
        if (!text) { p->status = db_alloc_error(p->stmt->db); return; }
        memcpy(text, "TRIGGER ", 8);
        memcpy(text + 8, order, n);
        memcpy(text + 8 + n, p->sql + begin, end - begin);
        text[8 + n + end - begin] = '\0';
    }
    p->stmt->view_text = text;
}

/* A name the expression parser already knows (a built-in function, an
 * aggregate or a keyword form) would hide the function at every call. */
static int builtin_function(parser_t *p, const char *name)
{
    parser_t q;
    db_stmt_t *probe;
    char text[72];
    size_t i;
    int known;
    for (i = 0; name[i]; i++)
        if (!(name[i] == '_' || (name[i] >= 'a' && name[i] <= 'z') || (i && name[i] >= '0' && name[i] <= '9')))
            return 0;
    if (i > 63) return 0;
    sprintf(text, "%s()", name);
    p->status = db_statement_new(p->stmt->db, &probe);
    if (p->status != DB_OK) return 1;
    memset(&q, 0, sizeof(q));
    q.stmt = probe;
    q.sql = text;
    q.size = strlen(text);
    q.probing = 1;
    advance(&q);
    expression(&q, 0);
    known = q.status == DB_OK || q.status == DB_NOMEM || strcmp(p->stmt->db->error.message, "unknown SQL function");
    if (q.status == DB_NOMEM) p->status = q.status;
    else db_clear_error(p->stmt->db);
    db_finalize(probe);
    return known;
}

/* A routine's stored text: prefix, then, when a module defines it, a
 * comment naming the module (P001), then the definition from begin to
 * end. *mark: the comment's length. */
static char *routine_text(parser_t *p, const char *prefix, size_t begin, size_t end, size_t *mark)
{
    const char *module;
    char *text;
    size_t n;
    module = p->stmt->db->defining_module;
    n = strlen(prefix);
    *mark = module ? strlen(module) + 12 : 0;
    text = (char *)db_arena_alloc(p->stmt, n + *mark + end - begin + 1);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memcpy(text, prefix, n);
    if (module) {
        memcpy(text + n, "/*MODULE ", 9);
        memcpy(text + n + 9, module, strlen(module));
        memcpy(text + n + 9 + strlen(module), "*/ ", 3);
    }
    memcpy(text + n + *mark, p->sql + begin, end - begin);
    text[n + *mark + end - begin] = '\0';
    return text;
}

/* The module a stored routine belongs to (its name into out), or 0. */
int db_routine_module(const db_table_t *t, char *out)
{
    const char *at, *close;
    if (!db_is_function(t)) return 0;
    at = t->view_text + (db_is_procedure(t) ? 10 : 9);
    if (strncmp(at, "/*MODULE ", 9)) return 0;
    close = strstr(at + 9, "*/");
    if (!close || close - (at + 9) >= 64) return 0;
    memcpy(out, at + 9, (size_t)(close - (at + 9)));
    out[close - (at + 9)] = '\0';
    return 1;
}

static int followed_by(const parser_t *p, enum token_kind token, const char *word);

/* PostgreSQL's CREATE FUNCTION ... AS 'body' | $$body$$ [LANGUAGE SQL]
 * [IMMUTABLE | STABLE | VOLATILE] [STRICT] ..., or its characteristics
 * with a standard RETURN body: the statement written as SQL:2023's (the
 * name onwards), IMMUTABLE as DETERMINISTIC, STRICT as RETURNS NULL ON
 * NULL INPUT, a query body as RETURN (query), the rest of PostgreSQL's
 * characteristics dropped. NULL when the statement needs no rewriting. */
static char *postgres_function(parser_t *p)
{
    parser_t look;
    text_buffer_t b, traits;
    size_t depth, head_end, body_start, body_end;
    char *body, *out;
    int foreign, returns_seen, in_head;
    look = *p;
    depth = 0;
    foreign = 0;
    returns_seen = 0;
    in_head = 1;
    head_end = DB_NONE;
    body = NULL;
    body_start = body_end = DB_NONE;
    memset(&b, 0, sizeof(b));
    memset(&traits, 0, sizeof(traits));
    b.db = traits.db = p->stmt->db;
    while (look.status == DB_OK && look.token != TK_END && look.token != TK_SEMI) {
        int word;
        word = !depth && look.token == TK_NAME && !look.quoted;
        if (look.token == TK_LPAREN) { depth++; advance(&look); continue; }
        if (look.token == TK_RPAREN) { if (depth) depth--; advance(&look); continue; }
        if (!word) {
            advance(&look);
            continue;
        }
        if (!returns_seen) {
            if (keyword(&look, "returns")) returns_seen = 1;
            advance(&look);
            continue;
        }
        if (in_head) {
            /* The result type ends where a characteristic or the body starts. */
            if (keyword(&look, "language") || keyword(&look, "immutable") || keyword(&look, "stable") ||
                keyword(&look, "volatile") || keyword(&look, "strict") || keyword(&look, "leakproof") ||
                keyword(&look, "parallel") || keyword(&look, "cost") || keyword(&look, "rows") ||
                keyword(&look, "security") || keyword(&look, "external") || keyword(&look, "as") ||
                keyword(&look, "deterministic") || keyword(&look, "not") || keyword(&look, "contains") ||
                keyword(&look, "reads") || keyword(&look, "modifies") || keyword(&look, "no") ||
                keyword(&look, "called") || keyword(&look, "specific") || keyword(&look, "parameter") ||
                keyword(&look, "return") || keyword(&look, "begin") ||
                (keyword(&look, "returns") && followed_by(&look, TK_END, "null"))) {
                in_head = 0;
                head_end = look.start;
            } else {
                advance(&look);
                continue;
            }
        }
        if (keyword(&look, "return") || keyword(&look, "begin")) {
            if (!foreign) goto none;
            body_start = look.start;
            body_end = DB_NONE;
            break;
        }
        if (take_keyword(&look, "as")) {
            if (look.token != TK_STRING) goto none;
            body = token_text(&look, NULL);
            if (!body) { p->status = look.status; goto none; }
            foreign = 1;
            advance(&look);
            continue;
        }
        if (take_keyword(&look, "language")) {
            if (!keyword(&look, "sql")) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, look.start,
                                          "a function's language is SQL (SQL/PSM bodies run as SQL)");
                goto none;
            }
            advance(&look);
            continue;
        }
        if (take_keyword(&look, "immutable")) { text_put(&traits, " DETERMINISTIC"); foreign = 1; continue; }
        if (keyword(&look, "stable") || keyword(&look, "volatile")) {
            advance(&look);
            text_put(&traits, " NOT DETERMINISTIC");
            foreign = 1;
            continue;
        }
        if (take_keyword(&look, "strict")) { text_put(&traits, " RETURNS NULL ON NULL INPUT"); foreign = 1; continue; }
        if (take_keyword(&look, "leakproof") || take_keyword(&look, "external")) { foreign = 1; continue; }
        if (keyword(&look, "not") && followed_by(&look, TK_END, "leakproof")) {
            advance(&look);
            advance(&look);
            foreign = 1;
            continue;
        }
        if (take_keyword(&look, "parallel") || take_keyword(&look, "cost") || take_keyword(&look, "rows")) {
            advance(&look);
            foreign = 1;
            continue;
        }
        if (take_keyword(&look, "security")) { advance(&look); foreign = 1; continue; }
        /* A standard characteristic, kept as written. */
        {
            size_t from;
            from = look.start;
            if (take_keyword(&look, "not")) advance(&look);
            else if (take_keyword(&look, "contains") || take_keyword(&look, "no")) advance(&look);
            else if (take_keyword(&look, "reads") || take_keyword(&look, "modifies")) { advance(&look); advance(&look); }
            else if (take_keyword(&look, "returns") || take_keyword(&look, "called")) {
                while (look.status == DB_OK && look.token == TK_NAME && !keyword(&look, "input")) advance(&look);
                advance(&look);
            } else if (take_keyword(&look, "specific")) advance(&look);
            else if (take_keyword(&look, "parameter")) { advance(&look); advance(&look); }
            else advance(&look);
            text_put(&traits, " ");
            text_add(&traits, p->sql + from, look.start - from);
        }
    }
    if (look.status != DB_OK) { p->status = look.status; goto none; }
    if (!foreign || head_end == DB_NONE) goto none;
    text_add(&b, p->sql + p->start, head_end - p->start);
    text_add(&b, traits.data ? traits.data : "", traits.size);
    db_free(p->stmt->db, traits.data);
    text_put(&b, " ");
    if (body) {
        const char *at;
        size_t n;
        parser_t q;
        int query, several;
        at = body;
        while (*at && space((unsigned char)*at)) at++;
        n = strlen(at);
        while (n && (space((unsigned char)at[n - 1]) || at[n - 1] == ';')) n--;
        /* One statement: no ; outside its strings and parentheses. */
        memset(&q, 0, sizeof(q));
        q.stmt = p->stmt;
        q.sql = at;
        q.size = n;
        advance(&q);
        query = keyword(&q, "select") || keyword(&q, "with") || keyword(&q, "values");
        several = 0;
        while (q.status == DB_OK && q.token != TK_END) {
            if (q.token == TK_SEMI) several = 1;
            advance(&q);
        }
        if (several) {
            db_free(p->stmt->db, b.data);
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start,
                                      "a function body of several statements is written as BEGIN ATOMIC ... END");
            return NULL;
        }
        if (query) {
            text_put(&b, "RETURN (");
            text_add(&b, at, n);
            text_put(&b, ")");
        } else text_add(&b, at, n);
        /* What follows the statement stays. */
        text_add(&b, p->sql + look.start, p->size - look.start);
    } else text_add(&b, p->sql + body_start, p->size - body_start);
    (void)body_end;
    if (b.failed) { db_free(p->stmt->db, b.data); p->status = db_alloc_error(p->stmt->db); return NULL; }
    out = db_arena_copy(p->stmt, b.data, b.size);
    db_free(p->stmt->db, b.data);
    if (!out) p->status = db_alloc_error(p->stmt->db);
    return out;
none:
    db_free(p->stmt->db, traits.data);
    return NULL;
}

/* CREATE [OR REPLACE] FUNCTION name ([IN] p type, ...) RETURNS type
 * [characteristics] RETURN expression (SQL:2023 11.60). The definition is
 * kept as text, like a view's query, and checked by compiling its body. */
static void create_function(parser_t *p)
{
    function_def_t *def;
    db_column_t column;
    db_derived_t *body;
    size_t begin, end, depth;
    char *text;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    text = postgres_function(p);
    if (p->status != DB_OK) return;
    if (text) {
        /* Read on in the rewritten text. */
        p->sql = text;
        p->size = strlen(text);
        p->position = 0;
        advance(p);
    }
    p->stmt->table_name = object_name(p, 1);
    if (p->status != DB_OK) return;
    if (builtin_function(p, db_bare_name(p->stmt->table_name))) {
        if (p->status == DB_OK) parse_fail(p, DB_CONSTRAINT, "a built-in function has this name");
        return;
    }
    if (p->stmt->or_replace) p->replacing = p->stmt->table_name;
    def = (function_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return; }
    def->name = p->stmt->table_name;
    begin = p->start;
    function_signature(p, def);
    if (p->status == DB_OK && def->table && def->compound) {
        parse_fail(p, DB_SYNTAX, "a table function's body is RETURN TABLE (query)"); return;
    }
    if (p->status == DB_OK && def->compound) {
        /* An SQL/PSM body: its syntax now, its statements when it is created. */
        db_routine_t *r;
        db_status_t status;
        size_t mark;
        p->replacing = NULL;
        end = p->size;
        while (end > begin && (space((unsigned char)p->sql[end - 1]) || p->sql[end - 1] == ';')) end--;
        text = routine_text(p, "FUNCTION ", begin, end, &mark);
        if (!text) return;
        r = (db_routine_t *)db_alloc(p->stmt->db, sizeof(*r));
        if (!r) { p->status = db_alloc_error(p->stmt->db); return; }
        status = db_routine_parse(p->stmt->db, text, 1, r);
        if (status == DB_OK) db_routine_free(p->stmt->db, r);
        db_free(p->stmt->db, r);
        if (status != DB_OK) {
            p->status = status;
            if (p->stmt->db->error.offset >= 9 + mark) p->stmt->db->error.offset += begin - 9 - mark;
            return;
        }
        while (p->status == DB_OK && p->token != TK_END) advance(p);
        memset(&column, 0, sizeof(column));
        column = def->returns;
        column.name = "result";
        column.domain = NULL;
        add_column(p, &column);
        p->stmt->view_text = text;
        return;
    }
    for (depth = 0; p->status == DB_OK && p->token != TK_END && !(p->token == TK_SEMI && !depth); advance(p)) {
        if (p->token == TK_LPAREN) depth++;
        else if (p->token == TK_RPAREN && depth) depth--;
        else if (p->token == TK_PARAMETER) { parse_fail(p, DB_TYPE, "a function cannot contain parameters"); return; }
    }
    if (p->status != DB_OK) return;
    end = p->token == TK_END ? p->size : p->start;
    while (end > def->body_start && space((unsigned char)p->sql[end - 1])) end--;
    if (end == def->body_start) { parse_fail(p, DB_SYNTAX, "expected a function body"); return; }
    if (def->table) {
        /* The rows' columns are the entry's. */
        size_t i;
        body = table_body(p, def, p->sql, end, (char *)db_bare_name(def->name), NULL, 0);
        p->replacing = NULL;
        if (!body) return;
        for (i = 0; i < def->table_count && p->status == DB_OK; i++) {
            column = def->table_types[i];
            column.domain = NULL;
            add_column(p, &column);
        }
    } else {
        body = function_body(p, def, p->sql, end);
        p->replacing = NULL;
        if (!body) return;
        memset(&column, 0, sizeof(column));
        column = def->returns;
        column.name = "result";
        column.domain = NULL;
        add_column(p, &column);
    }
    {
        size_t mark;
        text = routine_text(p, "FUNCTION ", begin, end, &mark);
        if (!text) return;
    }
    p->stmt->view_text = text;
}
static void search_projections(parser_t *p);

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
    /* A routine's variables reach its nested queries, not the bodies of
     * functions and views they use. */
    if (!p->pending_function && !p->closed) (*out)->routine_scope = outer->routine_scope;
    if (p->pending_function) {
        /* A function body: its parameters are this statement's, by name. */
        function_def_t *def;
        db_parameter_t slot;
        size_t i;
        def = p->pending_function;
        p->pending_function = NULL;
        memset(&slot, 0, sizeof(slot));
        for (i = 0; i < def->count && p->status == DB_OK; i++)
            if (ds_vec_push(&(*out)->parameters, &slot) != DS_OK) p->status = db_alloc_error(outer->db);
        (*out)->function_names = (char **)db_arena_alloc(*out, (def->count + 1) * sizeof(char *));
        (*out)->function_types = (db_column_t *)db_arena_alloc(*out, (def->count + 1) * sizeof(db_column_t));
        if (!(*out)->function_names || !(*out)->function_types) p->status = db_alloc_error(outer->db);
        for (i = 0; i < def->count && p->status == DB_OK; i++) {
            (*out)->function_names[i] = db_arena_copy(*out, def->names[i], strlen(def->names[i]));
            (*out)->function_types[i] = def->types[i];
            (*out)->function_types[i].name = (*out)->function_names[i];
            if (!(*out)->function_names[i]) p->status = db_alloc_error(outer->db);
        }
        (*out)->function_count = def->count;
        (*out)->function_name = db_arena_copy(*out, def->name, strlen(def->name));
        if (!(*out)->function_name) p->status = db_alloc_error(outer->db);
        if (p->status != DB_OK) return;
    }
    (*out)->correlated_scope = p->correlate;
    p->correlate = 0;
    p->query_depth++;
    p->stmt = *out;
    if (arm && (p->recursion.sc || p->recursion.cte) && p->query_depth == p->recursion.depth + 1) {
        p->recursion.alias = NULL;
        p->recursion.arm_references = 0;
        query_head(p);
        if (p->status == DB_OK && p->recursion.sc) search_projections(p);
        (*out)->recursive_refs = p->recursion.arm_references;
    } else if (arm) query_head(p);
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
    if (column->name && column->name[0] == '.' && !p->stmt->db->internal_auth) {
        parse_fail(p, DB_SYNTAX, "a column's name cannot begin with '.'"); return;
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

/* ON COMMIT { DELETE | PRESERVE } ROWS of a temporary table. */
static void on_commit(parser_t *p)
{
    if (!take_keyword(p, "on")) return;
    if (!p->stmt->temporary) { parse_fail(p, DB_SYNTAX, "ON COMMIT applies to temporary tables"); return; }
    expect_keyword(p, "commit");
    if (take_keyword(p, "delete")) p->stmt->on_commit_delete = 1;
    else {
        expect_keyword(p, "preserve");
        p->stmt->on_commit_delete = 0;
    }
    expect_keyword(p, "rows");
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
    on_commit(p);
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
    if (p->status == DB_OK) on_commit(p);
    if (names && ds_vec_size(&p->stmt->columns) != p->stmt->insert_width)
        parse_fail(p, DB_TYPE, "CREATE TABLE AS column count differs from query");
    if (!names) for (i = 0; i < p->stmt->insert_width && p->status == DB_OK; i++) {
        projection = (db_projection_t *)ds_vec_at(&p->stmt->insert_source->projections, i);
        column.name = projection->name;
        add_column(p, &column);
    }
}

/* Whether an expression contains a subquery. */
static int has_subquery(const db_expr_t *e, size_t depth)
{
    for (; e && depth < 4096; e = e->next) {
        if (e->op == OP_SUBQUERY) return 1;
        if (has_subquery(e->left, depth + 1) || has_subquery(e->right, depth + 1)) return 1;
    }
    return 0;
}

/* Keep the source of the parenthesized expression. Writes reparse it
 * against their own row layout; plan.c validates it at CREATE. A
 * condition with a subquery (F671) is marked as such: statements check it
 * over the whole table as they end. */
static void check_constraint(parser_t *p, char *name, const char *column)
{
    db_check_def_t def;
    size_t begin, end, prefix, extra;
    int enforced;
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
    def.subquery = has_subquery(def.expr, 0);
    if (def.subquery) {
        /* Checked later by a query of its own: no parameter may hide in it. */
        parser_t scan;
        memset(&scan, 0, sizeof(scan));
        scan.stmt = p->stmt;
        scan.sql = p->sql;
        scan.size = end;
        scan.position = begin;
        for (advance(&scan); scan.status == DB_OK && scan.token != TK_END; advance(&scan))
            if (scan.token == TK_PARAMETER) {
                p->status = db_fail(p->stmt->db, DB_TYPE, scan.start, "CHECK cannot contain a parameter");
                return;
            }
    }
    enforced = constraint_enforcement(p);
    if (p->status != DB_OK) return;
    /* NOT ENFORCED and a subquery: the condition, after comments that say so. */
    prefix = enforced ? 0 : DB_NOT_ENFORCED_SIZE;
    extra = def.subquery ? DB_SUBQUERY_CHECK_SIZE : 0;
    def.text = (char *)db_arena_alloc(p->stmt, prefix + extra + end - begin + 1);
    if (def.text) {
        if (prefix) memcpy(def.text, DB_NOT_ENFORCED, DB_NOT_ENFORCED_SIZE);
        if (extra) memcpy(def.text + prefix, DB_SUBQUERY_CHECK, DB_SUBQUERY_CHECK_SIZE);
        memcpy(def.text + prefix + extra, p->sql + begin, end - begin);
        def.text[prefix + extra + end - begin] = '\0';
    }
    if (!def.text || ds_vec_push(&p->stmt->check_defs, &def) != DS_OK)
        p->status = db_alloc_error(p->stmt->db);
}

/* [NOT] ENFORCED after a constraint (F492): 1 when enforced. NOT is taken
 * only before ENFORCED, so a column's NOT NULL can follow. */
static int constraint_enforcement(parser_t *p)
{
    parser_t look;
    if (take_keyword(p, "enforced")) return 1;
    if (!keyword(p, "not")) return 1;
    look = *p;
    advance(&look);
    if (!keyword(&look, "enforced")) return 1;
    advance(&look);
    *p = look;
    return 0;
}

/* CREATE VIEW name [(columns)] AS query: compiled now to fix the column
 * names and types; only the query text is stored. */
/* An updatable view as a data change sees it: each column's base-table
 * expression (base-marked), the base table, the conjunction of every
 * level's condition, each level's condition by view (innermost first) and
 * the ones WITH CHECK OPTION requires; kind is this level's option (0
 * none, 1 LOCAL, 2 CASCADED). */
typedef struct view_shape {
    db_view_column_t *columns;
    char *base;
    db_expr_t *where;
    db_view_check_t *conds, *checks;
    size_t cond_count, check_count;
    int kind;
} view_shape_t;
static int view_shape(parser_t *p, const char *name, const char *text, const ds_vec_t *columns,
                      view_shape_t *out, size_t depth);

/* Append name as a delimited identifier. */
static size_t quote_name(char *out, const char *name)
{
    size_t n;
    n = 0;
    out[n++] = '"';
    for (; *name; name++) {
        if (*name == '"') out[n++] = '"';
        out[n++] = *name;
    }
    out[n++] = '"';
    return n;
}

/* CREATE RECURSIVE VIEW v (c, ...) AS q is the view WITH RECURSIVE v (c,
 * ...) AS (q) SELECT c, ... FROM v (11.32): that text is parsed and kept. */
static char *recursive_view(parser_t *p, size_t begin)
{
    parser_t q;
    db_column_t *column;
    char *text;
    size_t end, size, n, i, prefix, count;
    count = ds_vec_size(&p->stmt->columns);
    if (!count) { parse_fail(p, DB_SYNTAX, "a recursive view needs a column list"); return NULL; }
    end = scan_span(p, 0, 0);
    if (p->status != DB_OK) return NULL;
    while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
    size = 2 * strlen(p->stmt->table_name) + end - begin + 64;
    for (i = 0; i < count; i++) {
        column = (db_column_t *)ds_vec_at(&p->stmt->columns, i);
        size += 4 * strlen(column->name) + 12;
    }
    text = (char *)db_arena_alloc(p->stmt, 2 * size);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    strcpy(text, "WITH RECURSIVE ");
    n = 15;
    n += quote_name(text + n, p->stmt->table_name);
    text[n++] = ' ';
    text[n++] = '(';
    for (i = 0; i < count; i++) {
        if (i) { text[n++] = ','; text[n++] = ' '; }
        n += quote_name(text + n, ((db_column_t *)ds_vec_at(&p->stmt->columns, i))->name);
    }
    memcpy(text + n, ") AS (", 6);
    n += 6;
    prefix = n;
    memcpy(text + n, p->sql + begin, end - begin);
    n += end - begin;
    memcpy(text + n, ") SELECT ", 9);
    n += 9;
    for (i = 0; i < count; i++) {
        if (i) { text[n++] = ','; text[n++] = ' '; }
        n += quote_name(text + n, ((db_column_t *)ds_vec_at(&p->stmt->columns, i))->name);
    }
    memcpy(text + n, " FROM ", 6);
    n += 6;
    n += quote_name(text + n, p->stmt->table_name);
    text[n] = '\0';
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = n;
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    advance(&q);
    query_source(&q);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "unexpected text after the view's query");
    p->queries = q.queries;
    if (q.status != DB_OK) {
        /* Report the error where it is in the statement's own text. */
        db_error_t *e;
        e = &p->stmt->db->error;
        e->offset = e->offset >= prefix && e->offset - prefix <= end - begin ? begin + e->offset - prefix : begin;
        p->status = q.status;
        return NULL;
    }
    return text;
}

static void create_view(parser_t *p, int recursive)
{
    db_column_t column;
    db_projection_t *projection;
    const char *check;
    char *rewritten;
    size_t begin, end, i;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->db->defining = 1;
    check = NULL;
    if (!p->stmt->or_replace && keyword(p, "if")) {
        advance(p);
        expect_keyword(p, "not");
        expect_keyword(p, "exists");
        p->stmt->if_not_exists = 1;
    }
    p->stmt->table_name = object_name(p, 1);
    if (p->stmt->or_replace) p->replacing = p->stmt->table_name;
    memset(&column, 0, sizeof(column));
    if (p->token == TK_LPAREN) {
        advance(p);
        while (p->status == DB_OK) {
            column.name = identifier(p);
            add_column(p, &column);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    }
    expect_keyword(p, "as");
    begin = p->start;
    rewritten = NULL;
    if (recursive) {
        if (p->status == DB_OK) rewritten = recursive_view(p, begin);
    } else query_source(p);
    end = p->start;
    p->replacing = NULL;
    if (p->status != DB_OK) return;
    if (!rewritten && take_keyword(p, "with")) {
        /* WITH [CASCADED | LOCAL] CHECK OPTION: kept after the query text.
         * With one base table, the two kinds check the same condition. */
        check = take_keyword(p, "local") ? "LOCAL" : (take_keyword(p, "cascaded"), "CASCADED");
        expect_keyword(p, "check");
        expect_keyword(p, "option");
        if (p->status != DB_OK) return;
    }
    if (db_parameter_count(p->stmt->insert_source)) {
        parse_fail(p, DB_TYPE, "a view cannot contain parameters"); return;
    }
    if (ds_vec_size(&p->stmt->columns) && ds_vec_size(&p->stmt->columns) != p->stmt->insert_width) {
        parse_fail(p, DB_TYPE, "view column count differs from query"); return;
    }
    if (!ds_vec_size(&p->stmt->columns)) {
        for (i = 0; i < p->stmt->insert_width && p->status == DB_OK; i++) {
            projection = (db_projection_t *)ds_vec_at(&p->stmt->insert_source->projections, i);
            column.name = projection->name;
            add_column(p, &column);
        }
    }
    if (rewritten) {
        p->stmt->view_text = rewritten;
        return;
    }
    while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
    p->stmt->view_text = (char *)db_arena_alloc(p->stmt, end - begin + 40);
    if (!p->stmt->view_text) { p->status = db_alloc_error(p->stmt->db); return; }
    memcpy(p->stmt->view_text, p->sql + begin, end - begin);
    p->stmt->view_text[end - begin] = '\0';
    if (check) {
        view_shape_t shape;
        strcat(p->stmt->view_text, " WITH ");
        strcat(p->stmt->view_text, check);
        strcat(p->stmt->view_text, " CHECK OPTION");
        if (!view_shape(p, p->stmt->table_name, p->stmt->view_text, &p->stmt->columns, &shape, 0) &&
            p->status == DB_OK)
            parse_fail(p, DB_CONSTRAINT, "WITH CHECK OPTION needs an updatable view");
    }
}

/* ---- domains (SQL:2023 F251) ------------------------------------------ */

int db_is_domain(const db_table_t *t)
{
    return t->view_text && !strncmp(t->view_text, "DOMAIN ", 7);
}

static const char *const builtin_types[] = {
    "integer", "int", "smallint", "bigint", "decimal", "numeric", "real", "float", "float4", "float8",
    "double", "text", "varchar", "char", "character", "boolean", "bool", "date", "time", "timestamp", "uuid",
    "interval", "int2", "int4", "int8", "tinyint", "mediumint", "timestamptz", "timetz", "tsvector", "tsquery",
    "regconfig"
};

/* Source text from begin to end, without trailing blanks. */
static char *span_text(parser_t *p, size_t begin, size_t end)
{
    char *text;
    if (p->status != DB_OK) return NULL;
    while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
    text = db_arena_copy(p->stmt, p->sql + begin, end - begin);
    if (!text) p->status = db_alloc_error(p->stmt->db);
    return text;
}

/* A type that names a domain: its data type, and the domain by name. The
 * statement depends on the domain, so a change prepares it again. */
static db_table_t *domain_type(parser_t *p, db_column_t *column)
{
    parser_t look;
    db_table_t **found;
    db_domain_def_t *def;
    const char *key;
    char *name;
    int qualified;
    if (p->status != DB_OK || p->token != TK_NAME || p->no_domain) return NULL;
    look = *p;
    name = qualified_name(&look, NULL, &qualified);
    if (look.status != DB_OK) {
        /* schema.name is no built-in type: its error stands. */
        if (look.status == DB_NOMEM || qualified) *p = look;
        return NULL;
    }
    if (!qualified) name = resolve_name(&look, name);
    if (look.status != DB_OK) { *p = look; return NULL; }
    key = name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || !db_is_domain(*found)) {
        if (qualified) { *p = look; parse_fail(p, DB_NOT_FOUND, "unknown domain"); }
        return NULL;
    }
    *p = look;
    def = (db_domain_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    p->status = db_domain_parse(p->stmt, (*found)->name, (*found)->view_text, def);
    if (p->status != DB_OK) return NULL;
    column->type = def->type.type;
    column->char_limit = def->type.char_limit;
    column->fixed_char = def->type.fixed_char;
    column->smallint = def->type.smallint;
    column->precision = def->type.precision;
    column->scale = def->type.scale;
    column->cardinality = def->type.cardinality;
    column->collation = def->type.collation;
    column->domain = name;
    depend(p, *found);
    db_require(p->stmt, (*found)->name, NULL, PRIV_USAGE);
    return p->status == DB_OK ? *found : NULL;
}

/* ADD COLUMN of a domain without a DEFAULT of its own: the domain's fills
 * the existing rows. (CREATE TABLE borrows it when it runs.) */
static void inherit_default(parser_t *p, db_column_t *column)
{
    db_domain_def_t *def;
    db_table_t **found;
    const char *key;
    if (p->status != DB_OK || !column->domain || column->has_default) return;
    key = column->domain;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || !db_is_domain(*found)) { parse_fail(p, DB_NOT_FOUND, "unknown domain"); return; }
    def = (db_domain_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return; }
    p->status = db_domain_parse(p->stmt, (*found)->name, (*found)->view_text, def);
    if (p->status != DB_OK || !def->type.has_default) return;
    column->has_default = column->domain_default = 1;
    column->clock_default = def->type.clock_default;
    column->default_value = def->type.default_value;
}

/* A name for an unnamed CHECK of a domain: d_check, then d_check1, ... */
static char *domain_check_name(parser_t *p, const db_domain_def_t *def, const char *domain)
{
    char name[64];
    size_t i, prefix;
    unsigned n;
    prefix = strlen(domain);
    if (prefix > 54) {
        prefix = 54;
        while (prefix && ((unsigned char)domain[prefix] & 0xC0) == 0x80) prefix--;
    }
    memcpy(name, domain, prefix);
    for (n = 0; ; n++) {
        if (n) sprintf(name + prefix, "_check%u", n);
        else strcpy(name + prefix, "_check");
        for (i = 0; i < def->check_count; i++) if (!strcmp(def->check_names[i], name)) break;
        if (i == def->check_count) break;
    }
    return db_arena_copy(p->stmt, name, strlen(name));
}

/* CHECK (condition) of a domain, named or not; stored text names all. */
static void domain_check(parser_t *p, db_domain_def_t *def, char *name, const char *domain)
{
    size_t begin, end, i;
    if (def->check_count == DB_MAX_DOMAIN_CHECKS) { parse_fail(p, DB_LIMIT, "too many domain constraints"); return; }
    expect(p, TK_LPAREN);
    begin = p->start;
    expression(p, 0);
    end = p->start;
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    if (!name && !domain) { parse_fail(p, DB_CORRUPT, "invalid stored domain"); return; }
    if (!name) name = domain_check_name(p, def, domain);
    if (p->status != DB_OK) return;
    if (!name) { p->status = db_alloc_error(p->stmt->db); return; }
    for (i = 0; i < def->check_count; i++)
        if (!strcmp(def->check_names[i], name)) { parse_fail(p, DB_CONSTRAINT, "duplicate constraint name"); return; }
    def->check_names[def->check_count] = name;
    def->check_texts[def->check_count] = span_text(p, begin, end);
    if (p->status == DB_OK) def->check_count++;
}

/* ENUM ('label', ...) of an enumerated type: the labels, and the CHECK
 * (VALUE IN (...)) they imply, kept out of the stored text. */
static void enum_clause(parser_t *p, db_domain_def_t *def)
{
    char *labels, *text;
    size_t begin, end, size, used, n, i, count;
    const char *at;
    if (def->check_count == DB_MAX_DOMAIN_CHECKS) { parse_fail(p, DB_LIMIT, "too many domain constraints"); return; }
    begin = p->start;
    expect(p, TK_LPAREN);
    size = 0;
    labels = NULL;
    used = count = 0;
    while (p->status == DB_OK) {
        if (p->token != TK_STRING || p->binary) { parse_fail(p, DB_SYNTAX, "an enum label is a character string literal"); return; }
        text = string_literal(p, &n);
        if (p->status != DB_OK) return;
        if (!n || n > 63) { parse_fail(p, DB_RANGE, "an enum label has 1 to 63 bytes"); return; }
        if (memchr(text, 0, n)) { parse_fail(p, DB_RANGE, "an enum label has no NUL"); return; }
        for (at = labels, i = 0; at && i < count; at += strlen(at) + 1, i++)
            if (strlen(at) == n && !memcmp(at, text, n)) { parse_fail(p, DB_CONSTRAINT, "duplicate enum label"); return; }
        if (count == DB_ENUM_LABELS) { parse_fail(p, DB_LIMIT, "too many enum labels"); return; }
        if (used + n + 2 > size) {
            char *grown;
            size = (used + n + 2) * 2;
            grown = (char *)db_arena_alloc(p->stmt, size);
            if (!grown) { p->status = db_alloc_error(p->stmt->db); return; }
            if (used) memcpy(grown, labels, used);
            labels = grown;
        }
        memcpy(labels + used, text, n);
        used += n;
        labels[used++] = '\0';
        labels[used] = '\0';
        count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    end = p->end;
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    def->labels = labels;
    def->enum_text = span_text(p, begin, end);
    text = (char *)db_arena_alloc(p->stmt, end - begin + 10);
    if (!def->enum_text || !text) { p->status = db_alloc_error(p->stmt->db); return; }
    strcpy(text, "VALUE IN ");
    strcat(text, def->enum_text);
    def->check_names[def->check_count] = (char *)"enum_label";
    def->check_texts[def->check_count++] = text;
    def->enum_check = def->check_count;
}

/* [AS] type {DEFAULT literal | [CONSTRAINT name] {NOT NULL | NULL | CHECK (condition)}} */
static void domain_body(parser_t *p, db_domain_def_t *def, const char *domain)
{
    size_t begin;
    char *name;
    int nullable;
    memset(def, 0, sizeof(*def));
    nullable = 0;
    take_keyword(p, "as");
    begin = p->start;
    p->no_domain++;
    column_type(p, &def->type);
    p->no_domain--;
    def->type_text = span_text(p, begin, p->start);
    if (p->status == DB_OK && def->type.type == DB_TEXT && take_keyword(p, "enum")) enum_clause(p, def);
    while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) {
        name = NULL;
        if (take_keyword(p, "constraint")) {
            name = identifier(p);
            if (p->status != DB_OK) return;
            if (!keyword(p, "check") && !keyword(p, "not") && !keyword(p, "null")) {
                parse_fail(p, DB_SYNTAX, "expected CHECK, NOT NULL or NULL"); return;
            }
        }
        if (!name && take_keyword(p, "default")) {
            begin = p->start;
            default_clause(p, &def->type, 1);
            def->default_text = span_text(p, begin, p->start);
        } else if (take_keyword(p, "not")) {
            expect_keyword(p, "null");
            if (nullable) parse_fail(p, DB_SYNTAX, "conflicting NULL and NOT NULL");
            def->not_null = 1;
        } else if (take_keyword(p, "null")) {
            if (def->not_null) parse_fail(p, DB_SYNTAX, "conflicting NULL and NOT NULL");
            nullable = 1;
        } else if (take_keyword(p, "check")) domain_check(p, def, name, domain);
        else if (keyword(p, "collate")) {
            size_t at;
            at = p->start;
            advance(p);
            column_collation(p, &def->type, at);
        }
        else parse_fail(p, DB_SYNTAX, "expected DEFAULT, NOT NULL, NULL or CHECK");
    }
}

/* A stored domain's definition, read in the domain's schema (owner is its
 * key). */
db_status_t db_domain_parse(db_stmt_t *stmt, const char *owner, const char *text, db_domain_def_t *def)
{
    parser_t q;
    db_scope_t scope;
    db_scope_enter(stmt->db, &scope, owner);
    memset(&q, 0, sizeof(q));
    q.stmt = stmt;
    q.sql = text + 7;
    q.size = strlen(q.sql);
    advance(&q);
    domain_body(&q, def, NULL);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_CORRUPT, "invalid stored domain");
    db_scope_leave(stmt->db, &scope);
    return q.status;
}

/* DOMAIN type [DEFAULT literal] [NOT NULL] { CONSTRAINT "name" CHECK (condition) } */
char *db_domain_text(db_stmt_t *stmt, const db_domain_def_t *def)
{
    size_t i, size;
    const char *c;
    char *text, *at;
    size = 8 + strlen(def->type_text);
    if (def->enum_text) size += 6 + strlen(def->enum_text);
    if (def->type.collation) size += 12 + strlen(db_collation_name(def->type.collation));
    if (def->default_text) size += 9 + strlen(def->default_text);
    if (def->not_null) size += 9;
    for (i = 0; i < def->check_count; i++)
        size += 23 + 2 * strlen(def->check_names[i]) + strlen(def->check_texts[i]);
    text = (char *)db_arena_alloc(stmt, size);
    if (!text) return NULL;
    strcpy(text, "DOMAIN ");
    strcat(text, def->type_text);
    if (def->enum_text) {
        strcat(text, " ENUM ");
        strcat(text, def->enum_text);
    }
    if (def->type.collation) {
        strcat(text, " COLLATE \"");
        strcat(text, db_collation_name(def->type.collation));
        strcat(text, "\"");
    }
    if (def->default_text) { strcat(text, " DEFAULT "); strcat(text, def->default_text); }
    if (def->not_null) strcat(text, " NOT NULL");
    for (i = 0; i < def->check_count; i++) {
        /* The labels' own CHECK comes back with ENUM. */
        if (def->enum_check == i + 1) continue;
        strcat(text, " CONSTRAINT \"");
        at = text + strlen(text);
        for (c = def->check_names[i]; *c; c++) {
            *at++ = *c;
            if (*c == '"') *at++ = '"';
        }
        strcpy(at, "\" CHECK (");
        strcat(at, def->check_texts[i]);
        strcat(at, ")");
    }
    return text;
}

/* The definition must work: the default fits the type and the CHECK
 * conditions compile over a value of it. The entry has one column, value. */
static void domain_finish(parser_t *p, db_domain_def_t *def)
{
    db_column_t column;
    db_table_t *probe;
    db_stmt_t *rules = NULL;
    char *text;
    if (p->status != DB_OK) return;
    text = db_domain_text(p->stmt, def);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return; }
    if (strlen(text) > 1048576) { parse_fail(p, DB_LIMIT, "domain definition too long"); return; }
    memset(&column, 0, sizeof(column));
    column.name = "value";
    column.has_default = def->type.has_default;
    column.clock_default = def->type.clock_default;
    column.default_value = def->type.default_value;
    column.type = def->type.type;
    column.char_limit = def->type.char_limit;
    column.fixed_char = def->type.fixed_char;
    column.smallint = def->type.smallint;
    column.precision = def->type.precision;
    column.scale = def->type.scale;
    p->status = db_make_table(p->stmt->db, p->stmt->table_name, &column, 1, &probe);
    if (p->status != DB_OK) return;
    probe->view_text = db_copy(p->stmt->db, text, strlen(text));
    if (!probe->view_text) p->status = db_alloc_error(p->stmt->db);
    else p->status = db_domain_rules(p->stmt->db, probe, &rules);
    if (p->status == DB_OK) db_finalize(rules);
    db_table_destroy(p->stmt->db, probe);
    if (p->status != DB_OK) return;
    add_column(p, &column);
    p->stmt->view_text = text;
}

static int builtin_type_name(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof(builtin_types) / sizeof(builtin_types[0]); i++)
        if (!strcmp(name, builtin_types[i])) return 1;
    return 0;
}

/* CREATE ASSERTION name CHECK (condition) [[NOT] DEFERRABLE] [INITIALLY
 * {DEFERRED | IMMEDIATE}]. Executing it evaluates the condition, which
 * must be a BOOLEAN that is not false. */
static void create_assertion(parser_t *p)
{
    static const char *const modes[] = {
        "NOT DEFERRABLE CHECK (", "DEFERRABLE INITIALLY IMMEDIATE CHECK (", "DEFERRABLE INITIALLY DEFERRED CHECK ("
    };
    db_column_t column;
    char *text;
    size_t begin, end, depth;
    int deferrable, initially, type;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->db->defining = 1;
    p->stmt->table_name = object_name(p, 1);
    expect_keyword(p, "check");
    expect(p, TK_LPAREN);
    begin = p->start;
    for (depth = 0; p->status == DB_OK && p->token != TK_END; advance(p)) {
        if (p->token == TK_PARAMETER) { parse_fail(p, DB_TYPE, "an assertion cannot contain parameters"); return; }
        if (p->token == TK_LPAREN) depth++;
        else if (p->token == TK_RPAREN && !depth) break;
        else if (p->token == TK_RPAREN) depth--;
    }
    end = p->start;
    expect(p, TK_RPAREN);
    deferrable = initially = -1;
    while (p->status == DB_OK) {
        if (take_keyword(p, "not")) { expect_keyword(p, "deferrable"); deferrable = 0; }
        else if (take_keyword(p, "deferrable")) deferrable = 1;
        else if (take_keyword(p, "initially")) {
            initially = take_keyword(p, "deferred");
            if (!initially) expect_keyword(p, "immediate");
        } else break;
    }
    if (p->status != DB_OK) return;
    if (initially == 1 && !deferrable) { parse_fail(p, DB_SYNTAX, "INITIALLY DEFERRED needs DEFERRABLE"); return; }
    type = initially == 1 ? 2 : deferrable == 1 ? 1 : 0;
    while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
    text = (char *)db_arena_alloc(p->stmt, 10 + strlen(modes[type]) + end - begin + 2);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return; }
    strcpy(text, "ASSERTION ");
    strcat(text, modes[type]);
    memcpy(text + strlen(text), p->sql + begin, end - begin);
    strcat(text, ")");
    memset(&column, 0, sizeof(column));
    column.name = "holds";
    column.type = DB_BOOLEAN;
    add_column(p, &column);
    p->stmt->view_text = text;
}

/* CREATE DOMAIN name [AS] type ...: a catalog entry like a view's. */
/* CREATE TYPE name AS ENUM ('label', ...): a domain over VARCHAR(63)
 * whose values are the labels, ordered as listed. */
static void create_type(parser_t *p)
{
    db_domain_def_t *def;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->table_name = object_name(p, 1);
    if (p->status != DB_OK) return;
    if (builtin_type_name(db_bare_name(p->stmt->table_name))) {
        parse_fail(p, DB_CONSTRAINT, "a built-in type has this name"); return;
    }
    expect_keyword(p, "as");
    if (p->status == DB_OK && !take_keyword(p, "enum")) {
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start, "CREATE TYPE takes AS ENUM (labels)");
        return;
    }
    def = (db_domain_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return; }
    memset(def, 0, sizeof(*def));
    def->type.type = DB_TEXT;
    def->type.char_limit = 63;
    def->type_text = db_arena_copy(p->stmt, "VARCHAR(63)", 11);
    if (!def->type_text) { p->status = db_alloc_error(p->stmt->db); return; }
    enum_clause(p, def);
    domain_finish(p, def);
}

static void create_domain(parser_t *p)
{
    db_domain_def_t *def;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->table_name = object_name(p, 1);
    if (p->status != DB_OK) return;
    if (builtin_type_name(db_bare_name(p->stmt->table_name))) {
        parse_fail(p, DB_CONSTRAINT, "a built-in type has this name"); return;
    }
    def = (db_domain_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return; }
    domain_body(p, def, db_bare_name(p->stmt->table_name));
    domain_finish(p, def);
}

/* ALTER DOMAIN name {SET DEFAULT x | DROP DEFAULT | SET NOT NULL | DROP NOT NULL
 * | ADD [CONSTRAINT n] CHECK (c) | DROP CONSTRAINT [IF EXISTS] n [RESTRICT|CASCADE]
 * | RENAME CONSTRAINT n TO m}: the domain is replaced by its new definition. */
static void owner_to(parser_t *p, char *key);
static int owner_to_follows(const parser_t *p);

static void alter_domain(parser_t *p)
{
    db_domain_def_t *def;
    db_table_t **found;
    const char *key;
    char *name, *other;
    size_t i, begin;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->or_replace = 1;
    p->stmt->table_name = relation_name(p, NULL);
    if (p->status != DB_OK) return;
    key = p->stmt->table_name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || !db_is_domain(*found)) { parse_fail(p, DB_NOT_FOUND, "unknown domain"); return; }
    if (owner_to_follows(p)) {
        owner_to(p, p->stmt->table_name);
        return;
    }
    depend(p, *found);
    def = (db_domain_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return; }
    if (p->status == DB_OK) p->status = db_domain_parse(p->stmt, (*found)->name, (*found)->view_text, def);
    if (p->status != DB_OK) return;
    if (take_keyword(p, "set")) {
        if (take_keyword(p, "default")) {
            def->type.has_default = def->type.clock_default = 0;
            db_value_clear(&def->type.default_value);
            begin = p->start;
            default_clause(p, &def->type, 1);
            def->default_text = span_text(p, begin, p->start);
        } else {
            expect_keyword(p, "not");
            expect_keyword(p, "null");
            p->stmt->domain_validate = !def->not_null;
            def->not_null = 1;
        }
    } else if (take_keyword(p, "drop")) {
        if (take_keyword(p, "default")) {
            def->type.has_default = def->type.clock_default = 0;
            db_value_clear(&def->type.default_value);
            def->default_text = NULL;
        } else if (take_keyword(p, "not")) {
            expect_keyword(p, "null");
            def->not_null = 0;
        } else {
            expect_keyword(p, "constraint");
            if (take_keyword(p, "if")) {
                expect_keyword(p, "exists");
                p->stmt->if_exists = 1;
            }
            name = identifier(p);
            if (!take_keyword(p, "restrict")) take_keyword(p, "cascade");
            if (p->status != DB_OK) return;
            for (i = 0; i < def->check_count; i++) if (!strcmp(def->check_names[i], name)) break;
            if (def->enum_check && i + 1 == def->enum_check) {
                parse_fail(p, DB_CONSTRAINT, "an enumerated type keeps its labels' constraint"); return;
            }
            if (i == def->check_count && !p->stmt->if_exists) {
                parse_fail(p, DB_NOT_FOUND, "unknown domain constraint"); return;
            }
            for (; i + 1 < def->check_count; i++) {
                def->check_names[i] = def->check_names[i + 1];
                def->check_texts[i] = def->check_texts[i + 1];
            }
            if (i < def->check_count) def->check_count--;
        }
    } else if (take_keyword(p, "add")) {
        name = NULL;
        if (take_keyword(p, "constraint")) name = identifier(p);
        expect_keyword(p, "check");
        if (p->status == DB_OK) domain_check(p, def, name, p->stmt->table_name);
        if (p->status == DB_OK && keyword(p, "not")) parse_fail(p, DB_SYNTAX, "NOT VALID is not supported");
        p->stmt->domain_validate = 1;
    } else if (take_keyword(p, "rename")) {
        if (keyword(p, "to")) { parse_fail(p, DB_SYNTAX, "a domain cannot be renamed"); return; }
        expect_keyword(p, "constraint");
        name = identifier(p);
        expect_keyword(p, "to");
        other = identifier(p);
        if (p->status != DB_OK) return;
        /* A name already taken fails when the new definition is read back. */
        for (i = 0; i < def->check_count; i++) if (!strcmp(def->check_names[i], name)) break;
        if (i == def->check_count) { parse_fail(p, DB_NOT_FOUND, "unknown domain constraint"); return; }
        def->check_names[i] = other;
    } else parse_fail(p, DB_SYNTAX, "expected SET, DROP, ADD or RENAME");
    domain_finish(p, def);
}

/* ALTER TYPE name ADD VALUE [IF NOT EXISTS] 'label' [{BEFORE | AFTER}
 * 'label']: the enumerated type with one more label. */
static void alter_type(parser_t *p)
{
    db_domain_def_t *def;
    db_table_t **found;
    const char *key, *at;
    char *label, *other, *labels, *text, *out;
    size_t n, other_size, size, position, i, count, used;
    int after, exists;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->or_replace = 1;
    p->stmt->table_name = relation_name(p, NULL);
    if (p->status != DB_OK) return;
    key = p->stmt->table_name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || !db_is_domain(*found)) { parse_fail(p, DB_NOT_FOUND, "unknown type"); return; }
    if (owner_to_follows(p)) {
        owner_to(p, p->stmt->table_name);
        return;
    }
    depend(p, *found);
    def = (db_domain_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return; }
    p->status = db_domain_parse(p->stmt, (*found)->name, (*found)->view_text, def);
    if (p->status != DB_OK) return;
    if (!def->labels) { parse_fail(p, DB_TYPE, "the type is not an enumerated type"); return; }
    expect_keyword(p, "add");
    expect_keyword(p, "value");
    exists = 0;
    if (take_keyword(p, "if")) {
        expect_keyword(p, "not");
        expect_keyword(p, "exists");
        exists = 1;
    }
    if (p->status != DB_OK) return;
    if (p->token != TK_STRING) { parse_fail(p, DB_SYNTAX, "an enum label is a character string literal"); return; }
    label = string_literal(p, &n);
    if (p->status != DB_OK) return;
    if (!n || n > 63 || memchr(label, 0, n)) { parse_fail(p, DB_RANGE, "an enum label has 1 to 63 bytes"); return; }
    for (at = def->labels, count = 0; *at; at += strlen(at) + 1, count++)
        if (strlen(at) == n && !memcmp(at, label, n)) {
            if (exists) { domain_finish(p, def); return; }
            p->status = db_fail_state(p->stmt->db, "42710", DB_CONSTRAINT, p->start, "the enum label exists");
            return;
        }
    position = count;
    after = 0;
    if (keyword(p, "before") || keyword(p, "after")) {
        after = keyword(p, "after");
        advance(p);
        if (p->token != TK_STRING) { parse_fail(p, DB_SYNTAX, "an enum label is a character string literal"); return; }
        other = string_literal(p, &other_size);
        if (p->status != DB_OK) return;
        for (at = def->labels, i = 0; *at; at += strlen(at) + 1, i++)
            if (strlen(at) == other_size && !memcmp(at, other, other_size)) break;
        if (!*at) { parse_fail(p, DB_NOT_FOUND, "unknown enum label"); return; }
        position = i + (after ? 1 : 0);
    }
    if (count == DB_ENUM_LABELS) { parse_fail(p, DB_LIMIT, "too many enum labels"); return; }
    /* The labels again, the new one in place, and their ( ... ) list. */
    for (at = def->labels; *at; at += strlen(at) + 1) {}
    size = (size_t)(at - def->labels) + n + 2;
    labels = (char *)db_arena_alloc(p->stmt, size);
    text = (char *)db_arena_alloc(p->stmt, 2 * size + 4 * (count + 1) + 8);
    if (!labels || !text) { p->status = db_alloc_error(p->stmt->db); return; }
    used = 0;
    out = text;
    *out++ = '(';
    for (at = def->labels, i = 0; i <= count; i++) {
        const char *word;
        size_t length;
        if (i == position) { word = label; length = n; }
        else { word = at; length = strlen(at); at += length + 1; }
        memcpy(labels + used, word, length);
        used += length;
        labels[used++] = '\0';
        if (i) { *out++ = ','; *out++ = ' '; }
        *out++ = '\'';
        {
            size_t k;
            for (k = 0; k < length; k++) {
                *out++ = word[k];
                if (word[k] == '\'') *out++ = '\'';
            }
        }
        *out++ = '\'';
    }
    labels[used] = '\0';
    *out++ = ')';
    *out = '\0';
    def->labels = labels;
    def->enum_text = text;
    if (def->enum_check) {
        char *check;
        check = (char *)db_arena_alloc(p->stmt, strlen(text) + 10);
        if (!check) { p->status = db_alloc_error(p->stmt->db); return; }
        strcpy(check, "VALUE IN ");
        strcat(check, text);
        def->check_texts[def->enum_check - 1] = check;
    }
    domain_finish(p, def);
}

/* CHARACTER SET name after a character type: strings are UTF-8, so only
 * the Unicode character sets are accepted. */
static void character_set(parser_t *p)
{
    char *name;
    if (!keyword(p, "character") && !keyword(p, "charset")) return;
    if (take_keyword(p, "character")) expect_keyword(p, "set");
    else advance(p);
    name = identifier(p);
    if (p->status != DB_OK) return;
    /* ASCII and the other sets MySQL names are kept as UTF-8, which holds
     * their characters. */
    if (strcmp(name, "utf8") && strcmp(name, "utf-8") && strcmp(name, "utf8mb4") && strcmp(name, "sql_text") &&
        strcmp(name, "sql_character") && strcmp(name, "unicode") && strcmp(name, "iso10646") &&
        strcmp(name, "utf8mb3") && strcmp(name, "ascii") && strcmp(name, "latin1") && strcmp(name, "binary") &&
        strcmp(name, "ucs2") && strcmp(name, "utf16") && strcmp(name, "utf32"))
        parse_fail(p, DB_TYPE, "unsupported character set: strings are UTF-8");
}

/* A large object length, ( n [K | M | G | T | P] [CHARACTERS | OCTETS] ): read by
 * hand, since 10M is one word here and a numeric literal elsewhere. The
 * objects are unbounded strings, so the length is checked, not kept. */
static void lob_length(parser_t *p)
{
    size_t at, digits;
    if (p->token != TK_LPAREN) return;
    at = p->position;
    while (at < p->size && space((unsigned char)p->sql[at])) at++;
    for (digits = 0; at < p->size && digit(p->sql[at]); at++) digits += p->sql[at] != '0' || digits;
    if (!digits) {
        parse_fail(p, DB_RANGE, "a large object length is a positive integer");
        return;
    }
    p->position = at;
    while (at < p->size && space((unsigned char)p->sql[at])) at++;
    if (at < p->size && strchr("kKmMgGtTpP", p->sql[at]) &&
        (at + 1 >= p->size || (!name_start((unsigned char)p->sql[at + 1]) && !digit(p->sql[at + 1]))))
        p->position = at + 1;
    advance(p);
    if (take_keyword(p, "characters") || take_keyword(p, "octets")) {}
    expect(p, TK_RPAREN);
}

/* type ARRAY [ '[' n ']' ] or type MULTISET (6.1), and type '[' [n] ']':
 * a collection of the type just read, with its maximum cardinality. */
static void collection_suffix(parser_t *p, db_column_t *column)
{
    int multiset;
    if (p->status != DB_OK || (!keyword(p, "array") && !keyword(p, "multiset") && p->token != TK_LBRACKET))
        return;
    if (db_is_collection(column->type)) {
        parse_fail(p, DB_TYPE, "a collection's elements cannot be collections"); return;
    }
    if (column->type == DB_JSONB) {
        parse_fail(p, DB_TYPE, "a collection's elements cannot be JSONB documents"); return;
    }
    multiset = keyword(p, "multiset");
    if (p->token != TK_LBRACKET) advance(p);
    column->cardinality = 0;
    if (!multiset && p->token == TK_LBRACKET) {
        advance(p);
        if (p->token != TK_RBRACKET) {
            if (p->status == DB_OK && (p->token != TK_NUMBER || !p->number ||
                                       p->number > (unsigned long)DB_MAX_CARDINALITY)) {
                parse_fail(p, DB_RANGE, "an array's maximum cardinality is 1 to 1048576"); return;
            }
            column->cardinality = (long)p->number;
            advance(p);
        }
        expect(p, TK_RBRACKET);
    }
    column->type = (db_type_t)((multiset ? DB_MULTISET : DB_ARRAY) + column->type);
}

static void base_column_type(parser_t *p, db_column_t *column);

static void column_type(parser_t *p, db_column_t *column)
{
    base_column_type(p, column);
    /* MySQL's UNSIGNED, SIGNED and ZEROFILL: an unsigned integer column
     * takes the next wider type, to hold its range. */
    while (p->status == DB_OK && (keyword(p, "unsigned") || keyword(p, "signed") || keyword(p, "zerofill"))) {
        if (keyword(p, "unsigned") && column->type == DB_INTEGER) {
            if (column->smallint) column->smallint = 0;
            else column->type = DB_BIGINT;
        }
        advance(p);
    }
    collection_suffix(p, column);
}

static void base_column_type(parser_t *p, db_column_t *column)
{
    if (scalar_target_type(p, column)) {
        /* A bare INTERVAL column is INTERVAL DAY TO SECOND. */
        if (db_is_interval(column->type) && !column->precision)
            column->precision = DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND);
    }
    else if (take_keyword(p, "text") || take_keyword(p, "tsvector") || take_keyword(p, "tsquery") ||
             take_keyword(p, "regconfig") || take_keyword(p, "tinytext") || take_keyword(p, "mediumtext") ||
             take_keyword(p, "longtext") || take_keyword(p, "json")) {
        /* MySQL's TINYTEXT ... LONGTEXT; JSON documents kept as text (and
         * JSONB's in binary form, above). */
        column->type = DB_TEXT;
        if (p->token == TK_LPAREN) display_width(p, 0);
    }
    else if (spatial_type(p)) {
        /* Geometries are their well-known text (spatial.c): PostGIS's
         * geometry(Point, 4326) and MySQL's POINT SRID 4326 alike. */
        column->type = DB_TEXT;
        if (p->token == TK_LPAREN) {
            size_t depth;
            depth = 0;
            do {
                if (p->token == TK_LPAREN) depth++;
                else if (p->token == TK_RPAREN) depth--;
                advance(p);
            } while (p->status == DB_OK && depth && p->token != TK_END);
        }
        if (keyword(p, "srid") && followed_by(p, TK_NUMBER, NULL)) {
            advance(p);
            advance(p);
        }
    }
    else if (take_keyword(p, "year")) {
        /* MySQL's YEAR: a SMALLINT. */
        column->type = DB_INTEGER;
        column->smallint = 1;
        if (p->token == TK_LPAREN) display_width(p, 0);
    }
    else if (keyword(p, "bit") && !followed_by(p, TK_END, "varying")) {
        /* MySQL's BIT(n): its bits as a BIGINT, b'101' being 5. */
        advance(p);
        column->type = DB_BIGINT;
        if (p->token == TK_LPAREN) {
            advance(p);
            if (p->token != TK_NUMBER || !p->number || p->number > 64) {
                parse_fail(p, DB_RANGE, "BIT length must be between 1 and 64");
                return;
            }
            advance(p);
            expect(p, TK_RPAREN);
        }
    }
    else if (keyword(p, "set") && followed_by(p, TK_LPAREN, NULL)) {
        /* MySQL's SET('a', 'b'): its members as text, a, b. */
        advance(p);
        advance(p);
        while (p->status == DB_OK && p->token == TK_STRING) {
            advance(p);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
        column->type = DB_TEXT;
    }
    else if (take_keyword(p, "uuid")) {
        /* PostgreSQL's UUID: its 36 characters, as VARCHAR(36). */
        column->type = DB_TEXT;
        column->char_limit = 36;
    }
    else if (keyword(p, "clob") || keyword(p, "nclob")) {
        /* CLOB, NCLOB: character large objects are unbounded strings. */
        advance(p);
        column->type = DB_TEXT;
        column->char_limit = -1;
        lob_length(p);
        character_set(p);
    }
    else if (keyword(p, "varchar") || keyword(p, "nvarchar") || keyword(p, "character") || keyword(p, "char") ||
             keyword(p, "nchar") || keyword(p, "national")) {
        /* NATIONAL CHARACTER, NCHAR and NVARCHAR are the same UTF-8 strings. */
        if (take_keyword(p, "national")) {
            if (!take_keyword(p, "character")) expect_keyword(p, "char");
            column->fixed_char = 1;
        } else if (!take_keyword(p, "varchar") && !take_keyword(p, "nvarchar")) {
            advance(p);
            if (take_keyword(p, "large")) {
                expect_keyword(p, "object");
                column->type = DB_TEXT;
                column->char_limit = -1;
                lob_length(p);
                character_set(p);
                return;
            }
            column->fixed_char = !take_keyword(p, "varying");
        } else column->fixed_char = 0;
        if (column->fixed_char && (keyword(p, "varying") || keyword(p, "large"))) {
            if (take_keyword(p, "large")) {
                expect_keyword(p, "object");
                column->type = DB_TEXT;
                column->char_limit = -1;
                column->fixed_char = 0;
                lob_length(p);
                character_set(p);
                return;
            }
            advance(p);
            column->fixed_char = 0;
        }
        column->type = DB_TEXT;
        column->char_limit = column->fixed_char ? 1 : -1;
        if (p->token == TK_LPAREN) {
            advance(p);
            if (p->token != TK_NUMBER || !p->number || p->number > (unsigned long)DB_INTEGER_MAX) {
                parse_fail(p, DB_RANGE, "character width must be between 1 and 2147483647");
                return;
            }
            column->char_limit = (long)p->number;
            advance(p);
            if (take_keyword(p, "characters")) {}
            else if (keyword(p, "octets")) {
                parse_fail(p, DB_TYPE, "character widths count characters");
                return;
            }
            expect(p, TK_RPAREN);
        }
        character_set(p);
    }
    else if (take_keyword(p, "boolean")) column->type = DB_BOOLEAN;
    else if (!domain_type(p, column) && p->status == DB_OK) parse_fail(p, DB_SYNTAX, "unknown column type");
}

/* ALTER TABLE t ADD [COLUMN] [IF NOT EXISTS] name type [DEFAULT x] [[NOT] NULL]
 * | DROP [COLUMN] [IF EXISTS] name
 * | ALTER [COLUMN] name {SET DEFAULT x | DROP DEFAULT | SET NOT NULL | DROP NOT NULL} */
/* A signed integer literal for a sequence option, as BIGINT. */
static void sequence_number(parser_t *p, db_value_t *out)
{
    const char *text;
    size_t size;
    int negative;
    negative = p->token == TK_MINUS;
    if (negative || p->token == TK_PLUS) advance(p);
    if (p->status != DB_OK) return;
    if (p->token != TK_NUMBER && p->token != TK_WIDE) {
        parse_fail(p, DB_SYNTAX, "expected an integer"); return;
    }
    text = literal_text(p, &size);
    p->status = db_parse_number(p->stmt->db, text, size, negative, DB_BIGINT, p->start, out);
    advance(p);
}

/* [AS type] [START [WITH] n] [INCREMENT [BY] n] [[NO] MINVALUE [n]]
 * [[NO] MAXVALUE [n]] [[NO] CYCLE] [CACHE n] and, for ALTER, RESTART [[WITH] n]. */
static void sequence_options(parser_t *p, db_sequence_def_t *def, int alter, int identity)
{
    db_value_t ignored;
    while (p->status == DB_OK) {
        if (!alter && !identity && take_keyword(p, "as")) {
            if (def->has_type) { parse_fail(p, DB_SYNTAX, "conflicting sequence options"); return; }
            def->has_type = 1;
            if (take_keyword(p, "bigint")) def->type = DB_BIGINT;
            else if (take_keyword(p, "smallint")) { def->type = DB_INTEGER; def->smallint = 1; }
            else if (take_keyword(p, "integer") || take_keyword(p, "int")) def->type = DB_INTEGER;
            else { parse_fail(p, DB_TYPE, "a sequence is SMALLINT, INTEGER or BIGINT"); return; }
        } else if (take_keyword(p, "start")) {
            take_keyword(p, "with");
            def->has_start = 1;
            sequence_number(p, &def->start);
        } else if (take_keyword(p, "increment")) {
            take_keyword(p, "by");
            def->has_increment = 1;
            sequence_number(p, &def->increment);
        } else if (take_keyword(p, "minvalue")) {
            def->has_min = 1;
            sequence_number(p, &def->minimum);
        } else if (take_keyword(p, "maxvalue")) {
            def->has_max = 1;
            sequence_number(p, &def->maximum);
        } else if (take_keyword(p, "cycle")) {
            def->has_cycle = def->cycle = 1;
        } else if (take_keyword(p, "cache")) {
            sequence_number(p, &ignored);
        } else if (identity && keyword(p, "sequence") && followed_by(p, TK_END, "name")) {
            /* PostgreSQL's name for the identity's sequence: SETVAL and
             * NEXTVAL reach the identity through it. */
            advance(p);
            advance(p);
            def->sequence_name = relation_name(p, NULL);
        } else if (keyword(p, "no")) {
            advance(p);
            if (take_keyword(p, "minvalue")) def->no_min = 1;
            else if (take_keyword(p, "maxvalue")) def->no_max = 1;
            else if (take_keyword(p, "cycle")) { def->has_cycle = 1; def->cycle = 0; }
            else { parse_fail(p, DB_SYNTAX, "expected MINVALUE, MAXVALUE or CYCLE"); return; }
        } else if (alter && take_keyword(p, "restart")) {
            def->restart = 1;
            if (take_keyword(p, "with") || p->token == TK_NUMBER || p->token == TK_WIDE || p->token == TK_MINUS) {
                def->has_restart_value = 1;
                sequence_number(p, &def->restart_value);
            }
        } else break;
    }
    if (p->status == DB_OK && ((def->has_min && def->no_min) || (def->has_max && def->no_max)))
        parse_fail(p, DB_SYNTAX, "conflicting sequence options");
}

static db_sequence_def_t *new_sequence_def(parser_t *p)
{
    db_sequence_def_t *def;
    def = (db_sequence_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) p->status = db_alloc_error(p->stmt->db);
    return def;
}

static void create_sequence(parser_t *p)
{
    p->stmt->kind = ST_CREATE;
    if (take_keyword(p, "if")) {
        expect_keyword(p, "not");
        expect_keyword(p, "exists");
        p->stmt->if_not_exists = 1;
    }
    p->stmt->table_name = object_name(p, 0);
    p->stmt->sequence_def = new_sequence_def(p);
    if (p->stmt->sequence_def) sequence_options(p, p->stmt->sequence_def, 0, 0);
}

/* After ALTER COLUMN c: SET GENERATED or SET of a sequence option. */
static int identity_alteration(parser_t *p)
{
    parser_t look;
    static const char *const words[] = { "generated", "start", "increment", "minvalue", "maxvalue",
                                         "cycle", "no", "cache" };
    size_t i;
    look = *p;
    advance(&look);
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (!keyword(&look, words[i])) continue;
        if (strcmp(words[i], "no")) return 1;
        advance(&look);
        return !keyword(&look, "null") ? keyword(&look, "minvalue") || keyword(&look, "maxvalue") ||
                                         keyword(&look, "cycle") : 0;
    }
    return 0;
}

static void unique_constraint(parser_t *p, char *name, char *column);
static void primary_key(parser_t *p, char *name, char **columns, size_t count, size_t offset, char *overlaps);

/* (name [, name ...]) into at most DB_MAX_COLUMNS names. With overlaps,
 * a last `period WITHOUT OVERLAPS` names the period there instead. */
static size_t name_list(parser_t *p, char **names, const char *what, char **overlaps)
{
    size_t count;
    char message[64], *name;
    expect(p, TK_LPAREN);
    for (count = 0; p->status == DB_OK; ) {
        if (count == DB_MAX_COLUMNS) {
            sprintf(message, "too many %s columns", what);
            parse_fail(p, DB_LIMIT, message);
            return 0;
        }
        name = identifier(p);
        if (overlaps && take_keyword(p, "without")) {
            expect_keyword(p, "overlaps");
            *overlaps = name;
            if (p->token != TK_RPAREN) parse_fail(p, DB_SYNTAX, "WITHOUT OVERLAPS ends the key");
            break;
        }
        names[count++] = name;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    return count;
}
static void foreign_key(parser_t *p, char *name, char *column);

/* CREATE [UNIQUE] INDEX [[IF NOT EXISTS] name] ON table [USING HASH]
 * (column [ASC|DESC], ...): the columns go to unique_defs[0]. */
/* `name (n)` in an index's columns: MySQL's prefix length. */
static int prefix_length(const parser_t *p)
{
    parser_t look;
    look = *p;
    advance(&look);
    if (look.token != TK_LPAREN) return 0;
    advance(&look);
    if (look.token != TK_NUMBER) return 0;
    advance(&look);
    return look.token == TK_RPAREN;
}

/* An index's method after USING: each builds the same index here
 * (PostgreSQL's, pgvector's HNSW and IVFFlat, MySQL's BTREE and HASH): a
 * search for the nearest vectors reads every row, and finds them exactly. */
static int index_method(parser_t *p)
{
    int method;
    for (method = 0; method < DB_METHODS; method++)
        if (take_keyword(p, db_index_method_name(method))) return method;
    parse_fail(p, DB_SYNTAX, "expected HASH, BTREE, HNSW, IVFFLAT, GIST, GIN, BRIN or SPGIST");
    return DB_METHOD_BTREE;
}

/* WITH (parameter = value, ...) after an index's parts: map and order
 * choose its structures (internal.h has their specs); PostgreSQL's own
 * storage parameters (fillfactor, fastupdate, lists, m, ...) are read
 * and mean nothing here. */
static void index_with(parser_t *p)
{
    expect(p, TK_LPAREN);
    while (p->status == DB_OK && p->token != TK_RPAREN) {
        char *name, *text;
        size_t size, offset;
        int which;
        long spec;
        offset = p->start;
        name = identifier(p);
        if (p->status != DB_OK) return;
        which = !strcmp(name, "map") ? 1 : !strcmp(name, "order") ? 2 : 0;
        text = NULL;
        size = 0;
        if (p->token == TK_EQ) {
            advance(p);
            if (p->token == TK_STRING && !p->binary) text = string_literal(p, &size);
            else if (p->token == TK_NAME && which && followed_by(p, TK_LPAREN, NULL)) {
                /* A spec with its parameters, unquoted: map = cuckoo(ways = 3). */
                size_t begin;
                int depth;
                begin = p->start;
                advance(p);
                for (depth = 0; p->status == DB_OK && p->token != TK_END; advance(p)) {
                    if (p->token == TK_LPAREN) depth++;
                    else if (p->token == TK_RPAREN && !--depth) break;
                }
                if (p->token != TK_RPAREN) {
                    parse_fail(p, DB_SYNTAX, "expected ) after the structure's parameters");
                    return;
                }
                text = span_text(p, begin, p->end);
                size = text ? strlen(text) : 0;
                advance(p);
            } else if (p->token == TK_NAME || p->token == TK_NUMBER || p->token == TK_DECIMAL) {
                text = token_text(p, &size);
                advance(p);
            } else {
                parse_fail(p, DB_SYNTAX, "expected a value for the storage parameter");
                return;
            }
            if (p->status != DB_OK) return;
        }
        if (which) {
            char message[200];
            if (!text || !(which == 1 ? db_map_spec_parse(text, size, &spec) : db_order_spec_parse(text, size, &spec))) {
                sprintf(message, "invalid value for parameter \"%s\": %s", name,
                        which == 1 ? "a map is swiss, robin_hood or open, with its parameters (see dsadb_structures)" :
                        "an order is auto, array, ab, weight_balanced, randomized, treap, avl, chromatic or none, with its "
                        "parameters (see dsadb_structures)");
                p->status = db_fail_state(p->stmt->db, "22023", DB_RANGE, offset, message);
                return;
            }
            if (which == 1 && !db_map_spec_reserves(spec)) {
                p->status = db_fail_state(p->stmt->db, "22023", DB_RANGE, offset,
                                          "an index's map must promise the room it reserves: swiss, robin_hood or "
                                          "open (cuckoo, coalesced, linear and extendible serve joins, GROUP BY and "
                                          "DISTINCT)");
                return;
            }
            if (p->stmt->index_unique) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, offset,
                                          "a UNIQUE index keeps its keys as unique_map says; map and order are "
                                          "for other indexes");
                return;
            }
            if (which == 1) p->stmt->index_options.map = spec;
            else p->stmt->index_options.order = spec;
            p->stmt->index_given |= which;
        }
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

/* (part [opclass] [ASC | DESC] [NULLS {FIRST | LAST}], ...): a part is a
 * column (with MySQL's prefix length) or an expression, which is
 * accepted and not indexed: a query that names it reads the table. */
static void index_parts(parser_t *p, db_unique_def_t *def, size_t *expressions)
{
    def->offset = p->start;
    expect(p, TK_LPAREN);
    *expressions = 0;
    while (p->status == DB_OK) {
        if (def->count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many index columns"); return; }
        if (p->token == TK_NAME && !(followed_by(p, TK_LPAREN, NULL) && !prefix_length(p)) &&
            !followed_by(p, TK_DOT, NULL)) {
            def->columns[def->count++] = identifier(p);
            if (p->token == TK_LPAREN) {
                /* MySQL's prefix length: the whole value is indexed. */
                advance(p);
                advance(p);
                expect(p, TK_RPAREN);
            }
        } else {
            size_t begin;
            begin = p->start;
            if (!expression(p, 0)) return;
            if (!*expressions) {
                /* The first expression and its place: CREATE INDEX builds it. */
                p->stmt->index_expr_begin = begin;
                p->stmt->index_expr_end = p->start;
                p->stmt->index_expression_at = def->count;
            }
            (*expressions)++;
        }
        p->stmt->index_parts_count++;
        /* An operator class (vector_l2_ops, text_pattern_ops, ...): a
         * vector index's names the distance it ranks by. */
        if (p->status == DB_OK && p->token == TK_NAME && !keyword(p, "asc") && !keyword(p, "desc") &&
            !keyword(p, "nulls") && !keyword(p, "collate")) {
            char name[32];
            size_t size;
            size = p->end - p->start;
            if (def->count == 1 && size < sizeof(name)) {
                size_t i;
                for (i = 0; i < size; i++) name[i] = (char)tolower((unsigned char)p->sql[p->start + i]);
                name[size] = '\0';
                p->stmt->index_options.metric = db_vector_metric_find(name);
            }
            advance(p);
        }
        if (!take_keyword(p, "asc")) take_keyword(p, "desc");
        if (take_keyword(p, "nulls")) {
            if (!take_keyword(p, "first")) expect_keyword(p, "last");
        }
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

/* MySQL's index options after the parts. */
static void index_options(parser_t *p)
{
    while (p->status == DB_OK) {
        if (take_keyword(p, "using")) p->stmt->index_options.method = index_method(p);
        else if (take_keyword(p, "key_block_size")) {
            if (p->token == TK_EQ) advance(p);
            if (p->token == TK_NUMBER) advance(p);
            else parse_fail(p, DB_SYNTAX, "KEY_BLOCK_SIZE takes a number");
        } else if (take_keyword(p, "comment")) {
            if (p->token == TK_STRING) advance(p);
            else parse_fail(p, DB_SYNTAX, "COMMENT takes a string");
        } else if (take_keyword(p, "visible") || take_keyword(p, "invisible")) {}
        else if (keyword(p, "with") && followed_by(p, TK_END, "parser")) {
            advance(p);
            advance(p);
            identifier(p);
        } else break;
    }
}

/* MySQL's [FULLTEXT | SPATIAL] {INDEX | KEY} [name] [USING method]
 * (parts) [options] at p: whether one starts here (rather than a column
 * named key or index). */
static int mysql_index_follows(const parser_t *p)
{
    parser_t look;
    if (p->token != TK_NAME || p->quoted) return 0;
    look = *p;
    if (keyword(&look, "fulltext") || keyword(&look, "spatial")) {
        advance(&look);
        return look.token == TK_LPAREN || look.token == TK_NAME;
    }
    if (!keyword(&look, "index") && !keyword(&look, "key")) return 0;
    advance(&look);
    if (look.token == TK_LPAREN) return 1;
    if (look.token != TK_NAME) return 0;
    if (keyword(&look, "using")) return 1;
    advance(&look);
    if (keyword(&look, "using")) return 1;
    if (look.token != TK_LPAREN) return 0;
    advance(&look);
    return look.token == TK_NAME || look.token == TK_LPAREN;
}

/* The definition from [FULLTEXT | SPATIAL] {INDEX | KEY} on: its name
 * (or NULL) and parts into def. */
static void mysql_index(parser_t *p, db_unique_def_t *def)
{
    size_t expressions;
    memset(def, 0, sizeof(*def));
    if (take_keyword(p, "fulltext") || take_keyword(p, "spatial")) {
        if (!take_keyword(p, "index")) take_keyword(p, "key");
    } else if (!take_keyword(p, "index")) expect_keyword(p, "key");
    if (p->status == DB_OK && p->token == TK_NAME && !keyword(p, "using")) def->name = identifier(p);
    if (p->status == DB_OK && take_keyword(p, "using")) def->method = index_method(p);
    if (p->status != DB_OK) return;
    index_parts(p, def, &expressions);
    p->stmt->index_options.method = def->method;
    index_options(p);
    def->method = p->stmt->index_options.method;
}

static void create_index(parser_t *p)
{
    db_unique_def_t def;
    size_t expressions, parts_begin, parts_end;
    p->stmt->kind = ST_CREATE_INDEX;
    p->stmt->index_unique = take_keyword(p, "unique");
    /* MySQL's FULLTEXT and SPATIAL indexes: ordinary ones here. */
    if (!p->stmt->index_unique && !take_keyword(p, "fulltext")) take_keyword(p, "spatial");
    expect_keyword(p, "index");
    take_keyword(p, "concurrently");
    memset(&def, 0, sizeof(def));
    if (take_keyword(p, "if")) {
        expect_keyword(p, "not");
        expect_keyword(p, "exists");
        p->stmt->if_not_exists = 1;
    }
    if (!keyword(p, "on")) def.name = identifier(p);
    else if (p->stmt->if_not_exists) parse_fail(p, DB_SYNTAX, "IF NOT EXISTS needs an index name");
    expect_keyword(p, "on");
    p->stmt->table_name = relation_name(p, NULL);
    if (take_keyword(p, "using")) p->stmt->index_options.method = index_method(p);
    if (p->status != DB_OK) return;
    parts_begin = p->start;
    p->stmt->index_parts_count = 0;
    index_parts(p, &def, &expressions);
    if (p->status != DB_OK) return;
    parts_end = p->start;
    index_options(p);
    if (take_keyword(p, "include")) {
        /* INCLUDE (columns): a covering index's payload. Every column of a
         * row is at hand already, so the columns are only checked. */
        const char *key;
        db_table_t **found;
        db_column_t *col;
        char *name;
        size_t i, offset;
        key = p->stmt->table_name;
        found = key ? (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key) : NULL;
        expect(p, TK_LPAREN);
        while (p->status == DB_OK) {
            offset = p->start;
            name = identifier(p);
            if (p->status != DB_OK) return;
            for (i = 0; found && i < ds_vec_size(&(*found)->columns); i++) {
                col = (db_column_t *)ds_vec_at(&(*found)->columns, i);
                if (!strcmp(col->name, name)) break;
            }
            if (found && i == ds_vec_size(&(*found)->columns)) {
                p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, "unknown column");
                return;
            }
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    }
    if (take_keyword(p, "with")) index_with(p);
    if (p->status == DB_OK && take_keyword(p, "tablespace")) identifier(p);
    if (p->status == DB_OK && keyword(p, "where")) {
        /* A partial index: an ordinary one indexes the whole table, which
         * finds the same rows; a UNIQUE one constrains the rows the
         * condition keeps (exprindex.c). */
        size_t begin, end;
        advance(p);
        begin = p->start;
        if (!expression(p, 0)) return;
        end = p->token == TK_END ? p->size : p->start;
        while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
        if (p->stmt->index_unique) {
            p->stmt->index_where = span_text(p, begin, end);
            if (!p->stmt->index_where) return;
        }
    }
    if (p->status == DB_OK && expressions > 1 && p->stmt->index_unique) {
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, def.offset,
                                  "a UNIQUE index on more than one expression is not supported");
        return;
    }
    if (p->status == DB_OK && (expressions == 1 || p->stmt->index_where)) {
        /* One expression, or a UNIQUE ... WHERE: a hidden generated column
         * holds the key the index needs. */
        size_t end;
        if (expressions == 1) {
            end = p->stmt->index_expr_end;
            while (end > p->stmt->index_expr_begin && space((unsigned char)p->sql[end - 1])) end--;
            p->stmt->index_expression = span_text(p, p->stmt->index_expr_begin, end);
            if (!p->stmt->index_expression) return;
        }
        p->stmt->index_parts_text = span_text(p, parts_begin, parts_end);
        if (!p->stmt->index_parts_text) return;
        p->stmt->kind = ST_EXPR_INDEX;
    }
    if (p->status == DB_OK && ds_vec_push(&p->stmt->unique_defs, &def) != DS_OK)
        p->status = db_alloc_error(p->stmt->db);
}

/* ALTER INDEX [IF EXISTS] name {SET (parameter = value, ...) | RESET
 * (parameter, ...) | RENAME TO new | SET TABLESPACE t | ALTER [COLUMN] n
 * SET STATISTICS k}: map and order choose the structures again (the
 * index is rebuilt), the others are read and mean nothing here. */
static void alter_index(parser_t *p)
{
    int qualified;
    p->stmt->kind = ST_ALTER_INDEX;
    if (take_keyword(p, "if")) {
        expect_keyword(p, "exists");
        p->stmt->if_exists = 1;
    }
    p->stmt->constraint_name = qualified_name(p, NULL, &qualified);
    if (p->stmt->constraint_name) p->stmt->constraint_name = (char *)db_bare_name(p->stmt->constraint_name);
    if (p->status != DB_OK) return;
    if (take_keyword(p, "rename")) {
        expect_keyword(p, "to");
        p->stmt->new_name = identifier(p);
    } else if (take_keyword(p, "set")) {
        if (take_keyword(p, "tablespace")) identifier(p);
        else index_with(p);
    } else if (take_keyword(p, "reset")) {
        expect(p, TK_LPAREN);
        while (p->status == DB_OK && p->token != TK_RPAREN) {
            char *name;
            name = identifier(p);
            if (p->status != DB_OK) return;
            if (!strcmp(name, "map")) p->stmt->index_reset |= 1;
            else if (!strcmp(name, "order")) p->stmt->index_reset |= 2;
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    } else if (take_keyword(p, "alter")) {
        take_keyword(p, "column");
        if (p->token == TK_NUMBER) advance(p);
        else identifier(p);
        expect_keyword(p, "set");
        expect_keyword(p, "statistics");
        if (p->token == TK_MINUS) advance(p);
        if (p->token == TK_NUMBER) advance(p);
        else parse_fail(p, DB_SYNTAX, "SET STATISTICS takes a number");
    } else parse_fail(p, DB_SYNTAX, "expected RENAME, SET, RESET or ALTER");
}

/* ADD [CONSTRAINT name] CHECK (...) | UNIQUE ... | FOREIGN KEY ... */
static void add_constraint(parser_t *p)
{
    char *name;
    name = NULL;
    p->stmt->kind = ST_ADD_CONSTRAINT;
    if (take_keyword(p, "constraint")) name = identifier(p);
    if (take_keyword(p, "check")) check_constraint(p, name, NULL);
    else if (take_keyword(p, "unique")) unique_constraint(p, name, NULL);
    else if (take_keyword(p, "foreign")) foreign_key(p, name, NULL);
    else if (keyword(p, "primary")) {
        char *columns[DB_MAX_COLUMNS], *overlaps;
        size_t count, offset;
        offset = p->start;
        overlaps = NULL;
        advance(p);
        expect_keyword(p, "key");
        count = name_list(p, columns, "PRIMARY KEY", &overlaps);
        primary_key(p, name, columns, count, offset, overlaps);
    } else parse_fail(p, DB_SYNTAX, "expected CHECK, UNIQUE, PRIMARY KEY or FOREIGN KEY");
}

static void alter_columns(parser_t *p)
{
    db_column_t column;
    memset(&column, 0, sizeof(column));
    if ((keyword(p, "disable") || keyword(p, "enable")) && followed_by(p, TK_END, "keys")) {
        /* MySQL's DISABLE KEYS and ENABLE KEYS around a dump's rows: the
         * indexes here are kept as rows arrive. */
        advance(p);
        advance(p);
        p->stmt->kind = ST_MAINTENANCE;
        p->stmt->cursor_flags = 3;
        return;
    }
    if (take_keyword(p, "add")) {
        if (mysql_index_follows(p)) {
            /* MySQL's ADD {INDEX | KEY | FULLTEXT | SPATIAL}: CREATE INDEX. */
            db_unique_def_t def;
            mysql_index(p, &def);
            if (p->status != DB_OK) return;
            p->stmt->kind = ST_CREATE_INDEX;
            p->stmt->index_unique = 0;
            if (ds_vec_push(&p->stmt->unique_defs, &def) != DS_OK) p->status = db_alloc_error(p->stmt->db);
            return;
        }
        if (keyword(p, "unique") && (followed_by(p, TK_END, "index") || followed_by(p, TK_END, "key"))) {
            /* MySQL's ADD UNIQUE {INDEX | KEY} [name] (columns): CREATE
             * UNIQUE INDEX. */
            db_unique_def_t def;
            size_t expressions;
            advance(p);
            advance(p);
            memset(&def, 0, sizeof(def));
            if (p->token == TK_NAME && !keyword(p, "using")) def.name = identifier(p);
            if (take_keyword(p, "using")) index_method(p);
            if (p->status != DB_OK) return;
            index_parts(p, &def, &expressions);
            index_options(p);
            if (p->status == DB_OK && expressions)
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, def.offset,
                                          "a UNIQUE index on expressions is not supported");
            if (p->status != DB_OK) return;
            p->stmt->kind = ST_CREATE_INDEX;
            p->stmt->index_unique = 1;
            if (ds_vec_push(&p->stmt->unique_defs, &def) != DS_OK) p->status = db_alloc_error(p->stmt->db);
            return;
        }
        if (keyword(p, "constraint") || keyword(p, "check") || keyword(p, "unique") ||
            keyword(p, "foreign") || keyword(p, "primary")) {
            add_constraint(p);
            return;
        }
        p->stmt->kind = ST_ADD_COLUMN;
        take_keyword(p, "column");
        if (take_keyword(p, "if")) {
            expect_keyword(p, "not");
            expect_keyword(p, "exists");
            p->stmt->if_column = 1;
        }
        column.name = identifier(p);
        column_type(p, &column);
        while (p->status == DB_OK) {
            if (take_keyword(p, "default")) column_default(p, &column);
            else if (keyword(p, "on") && followed_by(p, TK_END, "update")) {
                advance(p);
                advance(p);
                on_update_clock(p, &column);
            } else if (keyword(p, "collate")) {
                size_t at;
                at = p->start;
                advance(p);
                column_collation(p, &column, at);
            } else if (take_keyword(p, "null")) {
                if (column.not_null) parse_fail(p, DB_SYNTAX, "conflicting NULL and NOT NULL");
            } else if (take_keyword(p, "not")) {
                expect_keyword(p, "null");
                column.not_null = 1;
            } else if (keyword(p, "generated") || (keyword(p, "as") && followed_by(p, TK_LPAREN, NULL))) {
                /* GENERATED ALWAYS AS (expr) [STORED], or MySQL's AS (expr)
                 * [STORED | VIRTUAL]: computed for the rows there now, then
                 * by every write. */
                db_generated_def_t def;
                size_t begin, end;
                if (ds_vec_size(&p->stmt->generated_defs)) { parse_fail(p, DB_SYNTAX, "duplicate generation clause"); return; }
                if (column.domain) { parse_fail(p, DB_TYPE, "a generated or identity column cannot have a domain type"); return; }
                if (take_keyword(p, "generated")) {
                    expect_keyword(p, "always");
                    expect_keyword(p, "as");
                    if (p->status == DB_OK && keyword(p, "identity")) {
                        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start,
                                                  "ADD COLUMN ... AS IDENTITY: add the column, then ALTER COLUMN ... "
                                                  "ADD GENERATED ... AS IDENTITY");
                        return;
                    }
                } else advance(p);
                memset(&def, 0, sizeof(def));
                def.offset = p->start;
                expect(p, TK_LPAREN);
                begin = p->start;
                def.expr = expression(p, 0);
                end = p->start;
                expect(p, TK_RPAREN);
                if (!take_keyword(p, "stored")) take_keyword(p, "virtual");
                if (p->status != DB_OK) return;
                while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
                def.text = db_arena_copy(p->stmt, p->sql + begin, end - begin);
                if (!def.text || ds_vec_push(&p->stmt->generated_defs, &def) != DS_OK) {
                    p->status = db_alloc_error(p->stmt->db);
                    return;
                }
            } else if (keyword(p, "primary") || keyword(p, "check") || keyword(p, "constraint") ||
                       keyword(p, "unique") || keyword(p, "references")) {
                parse_fail(p, DB_SYNTAX, "ADD COLUMN supports DEFAULT, NOT NULL and generation clauses");
            } else break;
        }
        if (p->status == DB_OK && ds_vec_size(&p->stmt->generated_defs) && column.has_default) {
            parse_fail(p, DB_SYNTAX, "a generated column takes no DEFAULT");
            return;
        }
        inherit_default(p, &column);
        if (column.clock_default) p->stmt->uses_clock = 1;
        add_column(p, &column);
        return;
    }
    if (take_keyword(p, "drop")) {
        if ((keyword(p, "index") || keyword(p, "key")) && followed_by(p, TK_NAME, NULL)) {
            /* MySQL's DROP {INDEX | KEY} name: DROP INDEX. */
            advance(p);
            p->stmt->kind = ST_DROP_INDEX;
            p->stmt->constraint_name = identifier(p);
            return;
        }
        if (take_keyword(p, "constraint")) {
            p->stmt->kind = ST_DROP_CONSTRAINT;
            if (take_keyword(p, "if")) {
                expect_keyword(p, "exists");
                p->stmt->if_exists = 1;
            }
            p->stmt->constraint_name = identifier(p);
            if (take_keyword(p, "cascade"))
                parse_fail(p, DB_SYNTAX, "DROP CONSTRAINT ... CASCADE is not supported");
            else take_keyword(p, "restrict");
            return;
        }
        p->stmt->kind = ST_DROP_COLUMN;
        take_keyword(p, "column");
        if (take_keyword(p, "if")) {
            expect_keyword(p, "exists");
            p->stmt->if_column = 1;
        }
        p->stmt->old_column = identifier(p);
        /* RESTRICT, the default, refuses a column something else uses;
         * CASCADE drops those constraints, indexes, views and triggers. */
        if (take_keyword(p, "cascade")) p->stmt->drop_behavior = DROP_CASCADE;
        else if (take_keyword(p, "restrict")) p->stmt->drop_behavior = DROP_RESTRICT;
        return;
    }
    expect_keyword(p, "alter");
    p->stmt->kind = ST_ALTER_COLUMN;
    take_keyword(p, "column");
    p->stmt->old_column = identifier(p);
    column.name = p->stmt->old_column;
    if (keyword(p, "add") && followed_by(p, TK_END, "generated")) {
        /* ADD GENERATED {ALWAYS | BY DEFAULT} AS IDENTITY [(options)]:
         * the column becomes the identity, as pg_dump writes identities. */
        int always;
        advance(p);
        advance(p);
        always = take_keyword(p, "always");
        if (!always) {
            expect_keyword(p, "by");
            expect_keyword(p, "default");
        }
        expect_keyword(p, "as");
        expect_keyword(p, "identity");
        p->stmt->sequence_def = new_sequence_def(p);
        if (!p->stmt->sequence_def) return;
        if (p->token == TK_LPAREN) {
            advance(p);
            sequence_options(p, p->stmt->sequence_def, 0, 1);
            expect(p, TK_RPAREN);
        }
        p->stmt->kind = ST_ADD_CONSTRAINT;
        p->stmt->identity_add = 1;
        p->stmt->identity_target = p->stmt->old_column;
        p->stmt->identity_always = always;
        return;
    }
    /* Identity changes: RESTART [WITH n], SET GENERATED ..., SET <option>. */
    if (keyword(p, "restart") || (keyword(p, "set") && identity_alteration(p))) {
        p->stmt->kind = ST_ALTER_SEQUENCE;
        p->stmt->identity_target = p->stmt->old_column;
        p->stmt->identity_always = -1;
        p->stmt->sequence_def = new_sequence_def(p);
        if (!p->stmt->sequence_def) return;
        while (p->status == DB_OK) {
            if (keyword(p, "restart")) sequence_options(p, p->stmt->sequence_def, 1, 1);
            else if (!take_keyword(p, "set")) break;
            else if (take_keyword(p, "generated")) {
                if (take_keyword(p, "always")) p->stmt->identity_always = 1;
                else {
                    expect_keyword(p, "by");
                    expect_keyword(p, "default");
                    p->stmt->identity_always = 0;
                }
            } else sequence_options(p, p->stmt->sequence_def, 1, 1);
        }
        return;
    }
    if (take_keyword(p, "type")) {
        /* TYPE t: SET DATA TYPE t, as PostgreSQL spells it. */
        column_type(p, &column);
        if (keyword(p, "collate")) {
            size_t at;
            at = p->start;
            advance(p);
            column_collation(p, &column, at);
        }
        p->stmt->alter_action = 5;
    } else if (take_keyword(p, "set")) {
        if (take_keyword(p, "default")) {
            p->stmt->alter_action = 1;
            if (clock_keyword(p) != DB_NULL) column.type = clock_keyword(p);
            else if (now_call(p)) column.type = DB_TIMESTAMP;
            /* The column's type is checked as the change runs. */
            if (uuid_default(p)) { column.type = DB_TEXT; column.char_limit = -1; }
            column_default(p, &column);
        } else if (take_keyword(p, "data")) {
            /* SET DATA TYPE t (11.17): stored values converted. */
            expect_keyword(p, "type");
            column_type(p, &column);
            if (keyword(p, "collate")) {
                size_t at;
                at = p->start;
                advance(p);
                column_collation(p, &column, at);
            }
            p->stmt->alter_action = 5;
        } else {
            expect_keyword(p, "not");
            expect_keyword(p, "null");
            p->stmt->alter_action = 3;
        }
    } else {
        expect_keyword(p, "drop");
        if (take_keyword(p, "default")) p->stmt->alter_action = 2;
        else if (take_keyword(p, "expression")) {
            /* DROP EXPRESSION (11.22): a generated column becomes ordinary. */
            p->stmt->alter_action = 6;
            if (take_keyword(p, "if")) {
                expect_keyword(p, "exists");
                p->stmt->if_exists = 1;
            }
        } else {
            expect_keyword(p, "not");
            expect_keyword(p, "null");
            p->stmt->alter_action = 4;
        }
    }
    if (p->status == DB_OK && p->stmt->alter_action == 5 && column.domain) {
        parse_fail(p, DB_TYPE, "SET DATA TYPE takes a data type, not a domain");
        return;
    }
    add_column(p, &column);
}

static int reference_action(parser_t *p)
{
    if (take_keyword(p, "cascade")) return REF_CASCADE;
    if (take_keyword(p, "restrict")) return REF_RESTRICT;
    if (take_keyword(p, "no")) { expect_keyword(p, "action"); return REF_NO_ACTION; }
    expect_keyword(p, "set");
    if (take_keyword(p, "null")) return REF_SET_NULL;
    expect_keyword(p, "default");
    return REF_SET_DEFAULT;
}

/* A key list's last item may be PERIOD name (a temporal foreign key):
 * takes it and returns 1. A column named period is just a column. */
static int period_item(parser_t *p, char **period)
{
    parser_t look;
    if (!keyword(p, "period")) return 0;
    look = *p;
    advance(&look);
    if (look.token == TK_COMMA || look.token == TK_RPAREN) return 0;
    advance(p);
    *period = identifier(p);
    return 1;
}

/* [FOREIGN KEY (columns [, PERIOD p])] REFERENCES parent [(columns [, PERIOD
 * q])] [MATCH FULL|SIMPLE] [ON DELETE action] [ON UPDATE action], after
 * FOREIGN or REFERENCES. */
static void foreign_key(parser_t *p, char *name, char *column)
{
    db_foreign_key_def_t def;
    int seen_delete, seen_update;
    memset(&def, 0, sizeof(def));
    def.name = name;
    def.offset = p->start;
    if (column) def.columns[def.count++] = column;
    else {
        expect_keyword(p, "key");
        expect(p, TK_LPAREN);
        while (p->status == DB_OK) {
            if (def.count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many FOREIGN KEY columns"); return; }
            if (period_item(p, &def.period)) break;
            def.columns[def.count++] = identifier(p);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
        expect_keyword(p, "references");
    }
    def.parent = relation_name(p, NULL);
    if (p->status == DB_OK && p->token == TK_LPAREN) {
        advance(p);
        while (p->status == DB_OK) {
            if (def.parent_count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many referenced columns"); return; }
            if (period_item(p, &def.parent_period)) break;
            def.parent_columns[def.parent_count++] = identifier(p);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
        /* Both lists name a PERIOD, or neither does. */
        if (p->status == DB_OK && !def.period != !def.parent_period) {
            parse_fail(p, DB_SYNTAX, "a PERIOD foreign key names a PERIOD in both column lists");
            return;
        }
    }
    if (p->status == DB_OK && def.period && !def.count) {
        parse_fail(p, DB_SYNTAX, "a PERIOD foreign key needs another key column");
        return;
    }
    if (p->status == DB_OK) {
        /* Referencing needs REFERENCES on the columns (or the key) named. */
        size_t i;
        if (!def.parent_count) db_require(p->stmt, def.parent, NULL, PRIV_REFERENCES);
        for (i = 0; i < def.parent_count; i++)
            db_require(p->stmt, def.parent, def.parent_columns[i], PRIV_REFERENCES);
    }
    if (take_keyword(p, "match")) {
        def.match_full = take_keyword(p, "full");
        if (!def.match_full) expect_keyword(p, "simple");
    }
    seen_delete = seen_update = 0;
    while (p->status == DB_OK && keyword(p, "on")) {
        parser_t look;
        look = *p;
        advance(&look);
        if (keyword(&look, "delete") && !seen_delete) {
            *p = look;
            advance(p);
            def.on_delete = reference_action(p);
            seen_delete = 1;
        } else if (keyword(&look, "update") && !seen_update) {
            *p = look;
            advance(p);
            def.on_update = reference_action(p);
            seen_update = 1;
        } else break;
    }
    /* [NOT] DEFERRABLE [INITIALLY DEFERRED | IMMEDIATE], in either order. */
    while (p->status == DB_OK) {
        if (take_keyword(p, "deferrable")) def.deferrable = 1;
        else if (keyword(p, "not")) {
            parser_t look;
            look = *p;
            advance(&look);
            if (!keyword(&look, "deferrable")) break;
            advance(&look);
            *p = look;
            def.deferrable = 0;
        } else if (take_keyword(p, "initially")) {
            def.initially_deferred = take_keyword(p, "deferred");
            if (!def.initially_deferred) expect_keyword(p, "immediate");
            if (def.initially_deferred) def.deferrable = 1;
        } else break;
    }
    if (p->status == DB_OK && !constraint_enforcement(p) && p->status == DB_OK) {
        parse_fail(p, DB_SYNTAX, "only a CHECK constraint can be NOT ENFORCED"); return;
    }
    if (p->status != DB_OK) return;
    if (def.initially_deferred && !def.deferrable) {
        parse_fail(p, DB_SYNTAX, "INITIALLY DEFERRED needs DEFERRABLE"); return;
    }
    /* A temporal key's other actions would change only part of a period:
     * like PostgreSQL, NO ACTION alone. */
    if (def.period && (def.on_delete != REF_NO_ACTION || def.on_update != REF_NO_ACTION)) {
        parse_fail(p, DB_UNSUPPORTED, "a PERIOD foreign key supports only NO ACTION"); return;
    }
    if (p->stmt->db->foreign_checks_off && p->stmt->kind == ST_CREATE && p->stmt->table_name) {
        /* FOREIGN_KEY_CHECKS = 0 (MySQL's dumps): the key waits, as ALTER
         * TABLE ... ADD, for the table it references and the rows. */
        db_sql_text_t b;
        db_stmt_t *s;
        char **grown;
        size_t end;
        s = p->stmt;
        end = p->token == TK_END ? p->size : p->start;
        while (end > def.offset && space((unsigned char)p->sql[end - 1])) end--;
        memset(&b, 0, sizeof(b));
        b.db = s->db;
        db_sql_put(&b, "ALTER TABLE ");
        db_sql_qualified(&b, s->table_name);
        db_sql_put(&b, " ADD ");
        if (name) {
            db_sql_put(&b, "CONSTRAINT ");
            db_sql_quoted(&b, name, '"');
            db_sql_put(&b, " ");
        }
        if (column) {
            db_sql_put(&b, "FOREIGN KEY (");
            db_sql_quoted(&b, column, '"');
            db_sql_put(&b, ") REFERENCES ");
        } else db_sql_put(&b, "FOREIGN ");
        db_sql_add(&b, p->sql + def.offset, end - def.offset);
        if (b.failed) { db_free(s->db, b.data); p->status = db_alloc_error(s->db); return; }
        if (s->deferred_key_count % 8 == 0) {
            grown = (char **)db_arena_alloc(s, (s->deferred_key_count + 8) * sizeof(char *));
            if (!grown) { db_free(s->db, b.data); p->status = db_alloc_error(s->db); return; }
            if (s->deferred_key_count) memcpy(grown, s->deferred_keys, s->deferred_key_count * sizeof(char *));
            s->deferred_keys = grown;
        }
        s->deferred_keys[s->deferred_key_count] = db_arena_copy(s, b.data, b.size);
        db_free(s->db, b.data);
        if (!s->deferred_keys[s->deferred_key_count]) { p->status = db_alloc_error(s->db); return; }
        s->deferred_key_count++;
        return;
    }
    if (ds_vec_size(&p->stmt->foreign_key_defs) == DB_MAX_FOREIGN_KEYS) {
        parse_fail(p, DB_LIMIT, "too many FOREIGN KEY constraints"); return;
    }
    if (ds_vec_push(&p->stmt->foreign_key_defs, &def) != DS_OK) p->status = db_alloc_error(p->stmt->db);
}

/* The period's columns: two different columns, both DATE or both
 * TIMESTAMP of one precision, made NOT NULL; no column has its name. */
static void period_definition(parser_t *p)
{
    db_column_t *columns[2], *column;
    size_t i, k, found[2];
    for (k = 0; k < 2; k++) {
        columns[k] = NULL;
        for (i = 0; i < ds_vec_size(&p->stmt->columns); i++) {
            column = (db_column_t *)ds_vec_at(&p->stmt->columns, i);
            if (!strcmp(column->name, p->stmt->period_name)) {
                parse_fail(p, DB_CONSTRAINT, "a period and a column have the same name"); return;
            }
            if (!strcmp(column->name, p->stmt->period_columns[k])) { columns[k] = column; found[k] = i; }
        }
        if (!columns[k]) { parse_fail(p, DB_NOT_FOUND, "unknown period column"); return; }
    }
    if (found[0] == found[1]) { parse_fail(p, DB_CONSTRAINT, "a period needs two different columns"); return; }
    if ((columns[0]->type != DB_DATE && columns[0]->type != DB_TIMESTAMP) || columns[0]->type != columns[1]->type ||
        columns[0]->precision != columns[1]->precision) {
        parse_fail(p, DB_TYPE, "period columns must be both DATE or both TIMESTAMP of one precision"); return;
    }
    columns[0]->not_null = columns[1]->not_null = 1;
    p->stmt->period_start = found[0];
    p->stmt->period_end = found[1];
}

/* A PRIMARY KEY other than one INTEGER column: a UNIQUE so flagged. */
static void primary_key(parser_t *p, char *name, char **columns, size_t count, size_t offset, char *overlaps)
{
    db_unique_def_t def;
    memset(&def, 0, sizeof(def));
    def.name = name;
    def.offset = offset;
    def.primary = 1;
    def.overlaps = overlaps;
    def.count = count;
    memcpy(def.columns, columns, count * sizeof(*columns));
    if (ds_vec_size(&p->stmt->unique_defs) == DB_MAX_UNIQUES) {
        parse_fail(p, DB_LIMIT, "too many UNIQUE constraints"); return;
    }
    if (ds_vec_push(&p->stmt->unique_defs, &def) != DS_OK) p->status = db_alloc_error(p->stmt->db);
}

/* UNIQUE [NULLS [NOT] DISTINCT] [(columns)]; a column constraint names its
 * own column. */
static void unique_constraint(parser_t *p, char *name, char *column)
{
    db_unique_def_t def;
    memset(&def, 0, sizeof(def));
    def.name = name;
    def.offset = p->start;
    if (take_keyword(p, "nulls")) {
        def.nulls_not_distinct = take_keyword(p, "not");
        expect_keyword(p, "distinct");
    }
    if (column) def.columns[def.count++] = column;
    else def.count = name_list(p, def.columns, "UNIQUE", &def.overlaps);
    if (p->status != DB_OK) return;
    if (ds_vec_size(&p->stmt->unique_defs) == DB_MAX_UNIQUES) {
        parse_fail(p, DB_LIMIT, "too many UNIQUE constraints"); return;
    }
    if (ds_vec_push(&p->stmt->unique_defs, &def) != DS_OK) p->status = db_alloc_error(p->stmt->db);
}

/* The identity column's generator, its options in parentheses next. */
static void identity_generator(parser_t *p, db_column_t *column, int always)
{
    db_sequence_def_t *def;
    if (p->status != DB_OK) return;
    if (p->stmt->sequence_def) { parse_fail(p, DB_CONSTRAINT, "a table has at most one identity column"); return; }
    if (column->type != DB_INTEGER && column->type != DB_BIGINT) {
        parse_fail(p, DB_TYPE, "an identity column is SMALLINT, INTEGER or BIGINT"); return;
    }
    def = new_sequence_def(p);
    if (!def) return;
    def->has_type = 1;
    def->type = column->type;
    def->smallint = column->smallint;
    if (p->token == TK_LPAREN) {
        advance(p);
        sequence_options(p, def, 0, 1);
        expect(p, TK_RPAREN);
    }
    column->not_null = 1;
    p->stmt->sequence_def = def;
    p->stmt->identity_always = always;
    p->stmt->identity_column = ds_vec_size(&p->stmt->columns);
}

/* GENERATED {ALWAYS | BY DEFAULT} AS IDENTITY [(options)], after GENERATED. */
static void identity_column(parser_t *p, db_column_t *column)
{
    int always;
    always = take_keyword(p, "always");
    if (!always) {
        expect_keyword(p, "by");
        expect_keyword(p, "default");
    }
    expect_keyword(p, "as");
    if (p->status == DB_OK && keyword(p, "row")) {
        /* GENERATED ALWAYS AS ROW START | ROW END: a system-versioned row's period. */
        db_generated_def_t def;
        int end;
        if (!always) { parse_fail(p, DB_SYNTAX, "a row start or row end column is GENERATED ALWAYS"); return; }
        memset(&def, 0, sizeof(def));
        def.column = ds_vec_size(&p->stmt->columns);
        def.offset = p->start;
        advance(p);
        end = !take_keyword(p, "start");
        if (end) expect_keyword(p, "end");
        if (p->status != DB_OK) return;
        if (column->type != DB_TIMESTAMP) { parse_fail(p, DB_TYPE, "a row start or row end column is a TIMESTAMP"); return; }
        column->not_null = 1;
        def.text = db_arena_copy(p->stmt, end ? "ROW END" : "ROW START", end ? 7 : 9);
        def.expr = def.text ? db_row_version_node(p->stmt, end, column->precision, def.offset) : NULL;
        if (!def.expr || ds_vec_push(&p->stmt->generated_defs, &def) != DS_OK)
            p->status = db_alloc_error(p->stmt->db);
        return;
    }
    if (p->status == DB_OK && p->token == TK_LPAREN) {
        db_generated_def_t def;
        size_t begin, end;
        if (!always) { parse_fail(p, DB_SYNTAX, "a generated column is GENERATED ALWAYS"); return; }
        memset(&def, 0, sizeof(def));
        def.column = ds_vec_size(&p->stmt->columns);
        def.offset = p->start;
        advance(p);
        begin = p->start;
        def.expr = expression(p, 0);
        end = p->start;
        expect(p, TK_RPAREN);
        take_keyword(p, "stored");
        if (p->status != DB_OK) return;
        while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
        def.text = db_arena_copy(p->stmt, p->sql + begin, end - begin);
        if (!def.text || ds_vec_push(&p->stmt->generated_defs, &def) != DS_OK)
            p->status = db_alloc_error(p->stmt->db);
        return;
    }
    expect_keyword(p, "identity");
    identity_generator(p, column, always);
}

/* LIKE source [{INCLUDING | EXCLUDING} {DEFAULTS | CONSTRAINTS | GENERATED
 * | ALL}] ... (T171, T173): the source's columns with their types, domains
 * and NOT NULL, and optionally its own defaults, CHECK constraints and
 * generation expressions. Read now, as the statement is prepared. */
static void like_clause(parser_t *p)
{
    db_table_t **found;
    db_column_t column, *from;
    db_check_def_t check;
    db_generated_def_t gen;
    const char *key;
    char *name;
    size_t i, first;
    int defaults, constraints, generated, including;
    name = relation_name(p, NULL);
    if (p->status != DB_OK) return;
    key = name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || (*found)->sequence || db_is_function(*found) || db_is_trigger(*found) ||
        db_is_domain(*found) || db_is_assertion(*found)) {
        parse_fail(p, DB_NOT_FOUND, "LIKE needs a table or view"); return;
    }
    defaults = constraints = generated = 0;
    while (keyword(p, "including") || keyword(p, "excluding")) {
        including = keyword(p, "including");
        advance(p);
        if (take_keyword(p, "defaults")) defaults = including;
        else if (take_keyword(p, "constraints")) constraints = including;
        else if (take_keyword(p, "generated")) generated = including;
        else if (take_keyword(p, "all")) defaults = constraints = generated = including;
        else { parse_fail(p, DB_SYNTAX, "expected DEFAULTS, CONSTRAINTS, GENERATED or ALL"); return; }
    }
    first = ds_vec_size(&p->stmt->columns);
    for (i = 0; p->status == DB_OK && i < ds_vec_size(&(*found)->columns); i++) {
        from = (db_column_t *)ds_vec_at(&(*found)->columns, i);
        if (db_hidden_column(from)) continue;
        column = *from;
        column.primary = 0;
        column.name = db_arena_copy(p->stmt, from->name, strlen(from->name));
        column.domain = from->domain ? db_arena_copy(p->stmt, from->domain, strlen(from->domain)) : NULL;
        if (!column.name || (from->domain && !column.domain)) { p->status = db_alloc_error(p->stmt->db); return; }
        if (!defaults || from->domain_default) {
            column.has_default = column.clock_default = column.domain_default = 0;
            db_value_clear(&column.default_value);
        } else if (column.has_default && db_is_string(column.default_value.type)) {
            column.default_value.u.basic.text.data =
                db_arena_copy(p->stmt, from->default_value.u.basic.text.data, from->default_value.u.basic.text.size);
            if (!column.default_value.u.basic.text.data) { p->status = db_alloc_error(p->stmt->db); return; }
        }
        add_column(p, &column);
    }
    for (i = 0; constraints && p->status == DB_OK && i < ds_vec_size(&(*found)->checks); i++) {
        db_check_t *source;
        source = (db_check_t *)ds_vec_at(&(*found)->checks, i);
        memset(&check, 0, sizeof(check));
        check.offset = p->start;
        check.name = db_arena_copy(p->stmt, source->name, strlen(source->name));
        check.text = db_arena_copy(p->stmt, source->text, strlen(source->text));
        if (!check.name || !check.text) { p->status = db_alloc_error(p->stmt->db); return; }
        if (ds_vec_size(&p->stmt->check_defs) == DB_MAX_CHECKS) { parse_fail(p, DB_LIMIT, "too many CHECK constraints"); return; }
        p->status = db_parse_expression(p->stmt, (*found)->name, check.text, &check.expr);
        check.subquery = db_check_subquery(check.text);
        if (p->status == DB_OK && ds_vec_push(&p->stmt->check_defs, &check) != DS_OK)
            p->status = db_alloc_error(p->stmt->db);
    }
    for (i = 0; generated && p->status == DB_OK && i < ds_vec_size(&(*found)->generated); i++) {
        db_generated_t *source;
        source = (db_generated_t *)ds_vec_at(&(*found)->generated, i);
        /* System versioning is not copied: the columns become plain. */
        if (!strcmp(source->text, "ROW START") || !strcmp(source->text, "ROW END")) continue;
        memset(&gen, 0, sizeof(gen));
        gen.column = first + source->column;
        gen.offset = p->start;
        gen.text = db_arena_copy(p->stmt, source->text, strlen(source->text));
        if (!gen.text) { p->status = db_alloc_error(p->stmt->db); return; }
        p->status = db_parse_expression(p->stmt, (*found)->name, gen.text, &gen.expr);
        if (p->status == DB_OK && ds_vec_push(&p->stmt->generated_defs, &gen) != DS_OK)
            p->status = db_alloc_error(p->stmt->db);
    }
}

/* WITH SYSTEM VERSIONING needs PERIOD FOR SYSTEM_TIME over a ROW START
 * and a ROW END column of one type, and those need it. */
static void system_versioning(parser_t *p)
{
    db_generated_def_t *def;
    db_column_t *col[2];
    size_t i, k, found[2];
    const char *name;
    found[0] = found[1] = DB_NONE;
    for (i = 0; i < ds_vec_size(&p->stmt->generated_defs); i++) {
        def = (db_generated_def_t *)ds_vec_at(&p->stmt->generated_defs, i);
        if (!strcmp(def->text, "ROW START")) k = 0;
        else if (!strcmp(def->text, "ROW END")) k = 1;
        else continue;
        if (found[k] != DB_NONE) {
            parse_fail(p, DB_CONSTRAINT, k ? "a table has one ROW END column" : "a table has one ROW START column");
            return;
        }
        found[k] = def->column;
    }
    if (!p->stmt->system_versioning && found[0] == DB_NONE && found[1] == DB_NONE && !p->stmt->system_columns[0])
        return;
    if (!p->stmt->system_versioning || found[0] == DB_NONE || found[1] == DB_NONE || !p->stmt->system_columns[0]) {
        parse_fail(p, DB_CONSTRAINT, "system versioning needs ROW START and ROW END columns, "
                   "PERIOD FOR SYSTEM_TIME and WITH SYSTEM VERSIONING");
        return;
    }
    for (k = 0; k < 2; k++) {
        col[k] = (db_column_t *)ds_vec_at(&p->stmt->columns, found[k]);
        if (strcmp(col[k]->name, p->stmt->system_columns[k])) {
            parse_fail(p, DB_CONSTRAINT, "PERIOD FOR SYSTEM_TIME names the ROW START and ROW END columns");
            return;
        }
    }
    if (col[0]->precision != col[1]->precision) {
        parse_fail(p, DB_TYPE, "the ROW START and ROW END columns have one type");
        return;
    }
    name = p->stmt->table_name;
    if (strlen(name) > DB_MAX_VERSIONED_NAME)
        parse_fail(p, DB_LIMIT, "a system-versioned table's name has at most 55 bytes");
}

static int ascii_differ(const char *a, const char *b);

/* A storage policy's name (storage_policy.c): DB_STORAGE_* + 1. */
static int storage_choice(parser_t *p)
{
    static const char *const names[] = {"auto", "default", "row", "heap", "column", "columnar"};
    size_t i, size;
    const char *text;
    text = NULL;
    size = 0;
    if (p->token == TK_STRING && !p->binary) {
        text = string_literal(p, &size);
        if (!text) return 0;
    }
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (text ? size == strlen(names[i]) && !ascii_differ(text, names[i]) : keyword(p, names[i])) {
            if (!text) advance(p);
            return (int)(i / 2) + 1;
        }
    }
    parse_fail(p, DB_SYNTAX, "expected a storage policy: auto, row or column");
    return 0;
}

/* ledger = on | off (true, false, yes, no, 1, 0, or the word quoted):
 * 1 on, 2 off. */
static int ledger_choice(parser_t *p, const char *parameter)
{
    static const char *const names[] = {"on", "true", "yes", "1", "off", "false", "no", "0"};
    size_t i, size;
    const char *text;
    char digit[2];
    int number;
    text = NULL;
    size = 0;
    number = 0;
    if (p->token == TK_STRING && !p->binary) {
        text = string_literal(p, &size);
        if (!text) return 0;
    } else if (p->token == TK_NUMBER && p->end - p->start == 1) {
        digit[0] = p->sql[p->start];
        digit[1] = '\0';
        text = digit;
        size = 1;
        number = 1;
    }
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (text ? size == strlen(names[i]) && !ascii_differ(text, names[i]) : keyword(p, names[i])) {
            if (!text || number) advance(p);
            return i < 4 ? 1 : 2;
        }
    }
    {
        char message[64];
        sprintf(message, "expected %s = on or off", parameter);
        parse_fail(p, DB_SYNTAX, message);
    }
    return 0;
}

/* WITH (parameter [= value], ...) of a table: storage sets its policy,
 * ledger makes it a ledger table (ledger.c), write_times and
 * default_time_to_live keep CQL's write times and TTLs (write_times.c),
 * the others (PostgreSQL's fillfactor, autovacuum_*, ...) change nothing. */
static void table_parameters(parser_t *p, int reset)
{
    expect(p, TK_LPAREN);
    while (p->status == DB_OK && p->token != TK_RPAREN && p->token != TK_END) {
        if (keyword(p, "ledger") && (reset || followed_by(p, TK_EQ, NULL))) {
            advance(p);
            if (reset) p->stmt->ledger = 2;
            else {
                advance(p);
                p->stmt->ledger = ledger_choice(p, "ledger");
            }
        } else if (keyword(p, "ledger_id") && !reset && followed_by(p, TK_EQ, NULL)) {
            /* The number a dump gives the ledger table back (ledger.c). */
            unsigned long n;
            size_t i;
            advance(p);
            advance(p);
            n = 0;
            if (p->token == TK_NUMBER && p->end - p->start <= 9)
                for (i = p->start; i < p->end; i++) n = n * 10 + (unsigned long)(p->sql[i] - '0');
            if (!n || p->stmt->kind != ST_CREATE) {
                parse_fail(p, DB_SYNTAX, "ledger_id takes a positive number, in CREATE TABLE");
                return;
            }
            p->stmt->ledger_id = n;
            advance(p);
        } else if (keyword(p, "write_times") && (reset || followed_by(p, TK_EQ, NULL))) {
            advance(p);
            if (reset) p->stmt->write_times = 2;
            else {
                advance(p);
                p->stmt->write_times = ledger_choice(p, "write_times");
            }
        } else if (keyword(p, "default_time_to_live") && (reset || followed_by(p, TK_EQ, NULL))) {
            /* Seconds, as CQL's table option; kept + 1, 0 being none. */
            unsigned long n;
            size_t i;
            advance(p);
            n = 0;
            if (!reset) {
                advance(p);
                if (p->token != TK_NUMBER || p->end - p->start > 9) {
                    parse_fail(p, DB_SYNTAX, "default_time_to_live takes a number of seconds");
                    return;
                }
                for (i = p->start; i < p->end; i++) n = n * 10 + (unsigned long)(p->sql[i] - '0');
                if (n > 630720000UL) {
                    parse_fail(p, DB_RANGE, "default_time_to_live must be at most 630720000 seconds (20 years)");
                    return;
                }
                advance(p);
            }
            p->stmt->default_ttl = (int)n + 1;
        } else if (keyword(p, "storage") && (reset || followed_by(p, TK_EQ, NULL))) {
            advance(p);
            if (reset) p->stmt->storage_policy = DB_STORAGE_AUTO + 1;
            else {
                advance(p);
                p->stmt->storage_policy = storage_choice(p);
            }
        } else if (keyword(p, "partition_key") || keyword(p, "clustering_order")) {
            /* The key layout (key_layout.c), read once the table exists. */
            int partition;
            char *text;
            size_t size;
            partition = keyword(p, "partition_key");
            if (p->stmt->kind != ST_CREATE) {
                parse_fail(p, DB_SYNTAX, "a table's partition key and clustering order are set when it is created");
                return;
            }
            advance(p);
            expect(p, TK_EQ);
            if (p->status == DB_OK && (p->token != TK_STRING || p->binary)) {
                parse_fail(p, DB_SYNTAX, "expected the key layout as a string");
                return;
            }
            text = p->status == DB_OK ? string_literal(p, &size) : NULL;
            if (!text) return;
            if (memchr(text, '\0', size)) { parse_fail(p, DB_SYNTAX, "a key layout cannot contain NUL"); return; }
            if (partition) p->stmt->partition_key_text = text;
            else p->stmt->clustering_order_text = text;
        } else {
            size_t depth;
            depth = 0;
            while (p->status == DB_OK && p->token != TK_END &&
                   (depth || (p->token != TK_COMMA && p->token != TK_RPAREN))) {
                if (p->token == TK_LPAREN) depth++;
                else if (p->token == TK_RPAREN) depth--;
                advance(p);
            }
        }
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

/* After CREATE TABLE's elements: WITH SYSTEM VERSIONING, ON COMMIT,
 * WITH (storage = ...) and USING heap | columnar (storage_policy.c), and
 * other engines' storage options, which change nothing here:
 * PostgreSQL's WITH (parameter = value, ...), WITHOUT OIDS and TABLESPACE
 * name; MySQL's ENGINE, [DEFAULT] CHARSET or CHARACTER SET, COLLATE,
 * ROW_FORMAT, AUTO_INCREMENT and COMMENT, each [=] value; SQLite's
 * WITHOUT ROWID and STRICT. 1 when one was read. */
static int table_option(parser_t *p)
{
    if (keyword(p, "on")) {
        on_commit(p);
        return p->status == DB_OK;
    }
    if (take_keyword(p, "using")) {
        p->stmt->storage_policy = storage_choice(p);
        return p->status == DB_OK;
    }
    if (take_keyword(p, "with")) {
        if (p->token == TK_LPAREN) {
            table_parameters(p, 0);
            return p->status == DB_OK;
        }
        expect_keyword(p, "system");
        expect_keyword(p, "versioning");
        p->stmt->system_versioning = 1;
        return p->status == DB_OK;
    }
    if (take_keyword(p, "without")) {
        if (!take_keyword(p, "oids")) expect_keyword(p, "rowid");
        return p->status == DB_OK;
    }
    if (take_keyword(p, "strict")) return 1;
    if (take_keyword(p, "tablespace")) {
        identifier(p);
        return p->status == DB_OK;
    }
    if (take_keyword(p, "default")) {
        if (!keyword(p, "charset") && !keyword(p, "character") && !keyword(p, "collate")) {
            parse_fail(p, DB_SYNTAX, "expected CHARSET or COLLATE");
            return 0;
        }
    }
    if (keyword(p, "engine") || keyword(p, "charset") || keyword(p, "character") || keyword(p, "collate") ||
        keyword(p, "row_format") || keyword(p, "auto_increment") || keyword(p, "comment")) {
        if (take_keyword(p, "character")) expect_keyword(p, "set");
        else advance(p);
        if (p->token == TK_EQ) advance(p);
        if (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) advance(p);
        return p->status == DB_OK;
    }
    return 0;
}

void db_column_type_sql(const db_column_t *c, char *out)
{
    type_sql(c, out);
}

/* A growing array of the arena: room for one more of size bytes. */
static void *arena_grow(parser_t *p, void *items, size_t count, size_t size)
{
    void *grown;
    if (count % 8) return items;
    grown = db_arena_alloc(p->stmt, (count + 8) * size);
    if (!grown) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    if (count) memcpy(grown, items, count * size);
    return grown;
}

/* One bound value's SQL text: MINVALUE, MAXVALUE and NULL as those words. */
static void partition_value(parser_t *p, int ranges)
{
    db_stmt_t *s;
    char *text;
    size_t start;
    s = p->stmt;
    s->partition_values = (char **)arena_grow(p, s->partition_values, s->partition_value_count, sizeof(char *));
    if (!s->partition_values) return;
    if (ranges && (keyword(p, "minvalue") || keyword(p, "maxvalue"))) {
        text = keyword(p, "minvalue") ? "MINVALUE" : "MAXVALUE";
        advance(p);
    } else if (keyword(p, "null") && (followed_by(p, TK_COMMA, NULL) || followed_by(p, TK_RPAREN, NULL))) {
        text = "NULL";
        advance(p);
    } else {
        start = p->start;
        if (!expression(p, 0)) return;
        text = db_arena_copy(s, p->sql + start, p->start - start);
        if (!text) { p->status = db_alloc_error(s->db); return; }
        while (*text && space((unsigned char)text[strlen(text) - 1])) text[strlen(text) - 1] = '\0';
    }
    s->partition_values[s->partition_value_count++] = text;
}

static void partition_values(parser_t *p, int ranges)
{
    expect(p, TK_LPAREN);
    while (p->status == DB_OK) {
        partition_value(p, ranges);
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

/* FOR VALUES FROM (...) TO (...) | IN (...) | WITH (MODULUS m, REMAINDER
 * r), or DEFAULT. */
static void partition_bound(parser_t *p)
{
    db_stmt_t *s;
    size_t start, end;
    s = p->stmt;
    start = p->start;
    if (take_keyword(p, "default")) s->partition_default = 1;
    else {
        expect_keyword(p, "for");
        expect_keyword(p, "values");
        if (take_keyword(p, "from")) {
            s->partition_kind = 1;
            partition_values(p, 1);
            expect_keyword(p, "to");
            partition_values(p, 1);
        } else if (take_keyword(p, "in")) {
            s->partition_kind = 2;
            partition_values(p, 0);
        } else if (take_keyword(p, "with")) {
            s->partition_kind = 3;
            expect(p, TK_LPAREN);
            expect_keyword(p, "modulus");
            partition_value(p, 0);
            expect(p, TK_COMMA);
            expect_keyword(p, "remainder");
            partition_value(p, 0);
            expect(p, TK_RPAREN);
        } else parse_fail(p, DB_SYNTAX, "expected FROM, IN or WITH after FOR VALUES");
    }
    end = p->token == TK_END ? p->size : p->start;
    while (end > start && space((unsigned char)p->sql[end - 1])) end--;
    if (p->status == DB_OK) {
        s->partition_bound = db_arena_copy(s, p->sql + start, end - start);
        if (!s->partition_bound) p->status = db_alloc_error(s->db);
    }
}

/* CREATE TABLE name PARTITION OF parent {FOR VALUES ... | DEFAULT}. */
static void partition_of_clause(parser_t *p)
{
    db_stmt_t *s;
    s = p->stmt;
    advance(p);
    advance(p);
    s->kind = ST_PARTITION;
    s->partition_action = DB_PARTITION_OF;
    s->partition_parent = relation_name(p, NULL);
    if (p->status == DB_OK && p->token == TK_LPAREN) {
        p->status = db_fail_state(s->db, "0A000", DB_SYNTAX, p->start, "a partition's own column options are not supported");
        return;
    }
    if (p->status == DB_OK) partition_bound(p);
    if (p->status == DB_OK && keyword(p, "partition"))
        p->status = db_fail_state(s->db, "0A000", DB_SYNTAX, p->start, "partitions of partitions are not supported");
}

/* PARTITION BY {RANGE | LIST | HASH | KEY} [COLUMNS] (keys) [PARTITIONS n]
 * [(PARTITION name VALUES {LESS THAN (...) | LESS THAN MAXVALUE | IN
 * (...)}, ...)]: PostgreSQL's, and MySQL's with its partitions inline. */
static void partition_by(parser_t *p)
{
    db_stmt_t *s;
    text_buffer_t keys;
    size_t start, count, i, previous, bound_start;
    int strategy, mysql;
    s = p->stmt;
    bound_start = 0;
    advance(p);
    advance(p);
    take_keyword(p, "linear");
    strategy = take_keyword(p, "range") ? 1 : take_keyword(p, "list") ? 2 :
               take_keyword(p, "hash") ? 3 : take_keyword(p, "key") ? 4 : 0;
    if (!strategy) { parse_fail(p, DB_SYNTAX, "expected RANGE, LIST, HASH or KEY"); return; }
    mysql = take_keyword(p, "columns") || strategy == 4;
    if (strategy == 4 && take_keyword(p, "algorithm")) {
        expect(p, TK_EQ);
        if (p->token == TK_NUMBER) advance(p);
    }
    memset(&keys, 0, sizeof(keys));
    keys.db = s->db;
    count = 0;
    expect(p, TK_LPAREN);
    while (p->status == DB_OK && p->token != TK_RPAREN) {
        if (keys.size) text_put(&keys, ", ");
        if (p->token == TK_NAME && (followed_by(p, TK_COMMA, NULL) || followed_by(p, TK_RPAREN, NULL))) {
            char *name;
            name = identifier(p);
            if (name) text_quoted(&keys, name, '"');
        } else {
            start = p->start;
            if (!expression(p, 0)) break;
            text_add(&keys, p->sql + start, p->start - start);
            while (keys.size && space((unsigned char)keys.data[keys.size - 1])) keys.data[--keys.size] = '\0';
        }
        count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    if (p->status == DB_OK && keys.failed) p->status = db_alloc_error(s->db);
    if (p->status == DB_OK && !count && strategy != 4) parse_fail(p, DB_SYNTAX, "a partitioned table needs a key");
    if (p->status == DB_OK && take_keyword(p, "partitions")) {
        mysql = 1;
        if (p->token == TK_NUMBER) advance(p);
        else parse_fail(p, DB_SYNTAX, "expected a number of partitions");
    }
    if (p->status == DB_OK && keyword(p, "subpartition")) {
        p->status = db_fail_state(s->db, "0A000", DB_SYNTAX, p->start, "subpartitions are not supported");
    }
    if (p->status == DB_OK && strategy >= 3 && (mysql || p->token == TK_LPAREN)) {
        /* MySQL's HASH and KEY partitions (PARTITIONS n, or a list of
         * names) hold any row: nothing to keep. PostgreSQL's HASH takes
         * its partitions by PARTITION OF. */
        if (p->token == TK_LPAREN) {
            size_t depth;
            depth = 0;
            do {
                if (p->token == TK_LPAREN) depth++;
                else if (p->token == TK_RPAREN) depth--;
                advance(p);
            } while (p->status == DB_OK && depth && p->token != TK_END);
        }
        db_free(keys.db, keys.data);
        return;
    }
    if (p->status == DB_OK) {
        s->partition_strategy = strategy == 1 ? "RANGE" : strategy == 2 ? "LIST" : "HASH";
        s->partition_keys = db_arena_copy(s, keys.data, keys.size);
        if (!s->partition_keys) p->status = db_alloc_error(s->db);
    }
    db_free(keys.db, keys.data);
    if (p->status != DB_OK || p->token != TK_LPAREN) return;
    /* MySQL's partitions: RANGE's LESS THAN bounds become FROM the last
     * partition's bound TO this one's. */
    advance(p);
    previous = DB_NONE;
    while (p->status == DB_OK) {
        size_t first;
        expect_keyword(p, "partition");
        s->mysql_partition_names = (char **)arena_grow(p, s->mysql_partition_names, s->mysql_partition_count,
                                                      sizeof(char *));
        s->mysql_partition_first = (size_t *)arena_grow(p, s->mysql_partition_first, s->mysql_partition_count,
                                                       sizeof(size_t));
        s->mysql_partition_default = (unsigned char *)arena_grow(p, s->mysql_partition_default,
                                                                s->mysql_partition_count, 1);
        s->mysql_partition_bounds = (char **)arena_grow(p, s->mysql_partition_bounds, s->mysql_partition_count,
                                                       sizeof(char *));
        if (p->status != DB_OK) return;
        s->mysql_partition_names[s->mysql_partition_count] = identifier(p);
        s->mysql_partition_default[s->mysql_partition_count] = 0;
        first = s->partition_value_count;
        s->mysql_partition_first[s->mysql_partition_count] = first;
        bound_start = p->start;
        expect_keyword(p, "values");
        if (strategy == 1) {
            size_t from;
            expect_keyword(p, "less");
            expect_keyword(p, "than");
            from = s->partition_value_count;
            for (i = 0; i < count && p->status == DB_OK; i++) {
                s->partition_values = (char **)arena_grow(p, s->partition_values, s->partition_value_count,
                                                          sizeof(char *));
                if (!s->partition_values) return;
                s->partition_values[s->partition_value_count++] =
                    previous == DB_NONE ? "MINVALUE" : s->partition_values[previous + i];
            }
            if (take_keyword(p, "maxvalue")) {
                for (i = 0; i < count && p->status == DB_OK; i++) {
                    s->partition_values = (char **)arena_grow(p, s->partition_values, s->partition_value_count,
                                                              sizeof(char *));
                    if (!s->partition_values) return;
                    s->partition_values[s->partition_value_count++] = "MAXVALUE";
                }
            } else partition_values(p, 1);
            previous = from + count;
            if (p->status == DB_OK && s->partition_value_count != from + 2 * count)
                parse_fail(p, DB_SYNTAX, "a range bound has a value for each key column");
        } else if (strategy == 2) {
            expect_keyword(p, "in");
            partition_values(p, 0);
        } else {
            parse_fail(p, DB_SYNTAX, "HASH partitions take no VALUES"); return;
        }
        if (p->status == DB_OK) {
            /* VALUES ... as written, for SHOW CREATE TABLE. */
            size_t end;
            end = p->start;
            while (end > bound_start && space((unsigned char)p->sql[end - 1])) end--;
            s->mysql_partition_bounds[s->mysql_partition_count] = db_arena_copy(s, p->sql + bound_start,
                                                                                end - bound_start);
            if (!s->mysql_partition_bounds[s->mysql_partition_count]) p->status = db_alloc_error(s->db);
        }
        /* ENGINE, COMMENT and the other partition options. */
        while (p->status == DB_OK && p->token == TK_NAME && !keyword(p, "partition")) {
            advance(p);
            if (p->token == TK_EQ) advance(p);
            if (p->token == TK_NAME || p->token == TK_STRING || p->token == TK_NUMBER) advance(p);
        }
        s->mysql_partition_count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

static void foreign_table_tail(parser_t *p);
static void foreign_refuse(parser_t *p, const char *verb);

static void create_table(parser_t *p)
{
    db_column_t column;
    db_column_t *previous;
    size_t i, j, primary_count, primary_offset, auto_offset;
    int primary;
    char *primary_columns[DB_MAX_COLUMNS], *primary_constraint, *primary_overlaps, *constraint, *auto_column;
    parser_t look;
    primary_count = primary_offset = auto_offset = 0;
    primary_constraint = primary_overlaps = auto_column = NULL;
    p->stmt->kind = ST_CREATE;
    p->stmt->identity_column = DB_NONE;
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
    {
        /* A session's temporary table, its name unqualified: in its own
         * namespace (a qualified one, such as a cursor's MODULE.name,
         * keeps its key). */
        parser_t look;
        int qualified;
        look = *p;
        (void)qualified_name(&look, NULL, &qualified);
        p->stmt->table_name = object_name(p, 0);
        if (p->status == DB_OK && p->stmt->temporary && p->stmt->db->temp_id && p->stmt->table_name && !qualified)
            p->stmt->table_name = temp_key(p, db_bare_name(p->stmt->table_name));
    }
    if (p->stmt->foreign_table && (keyword(p, "as") || keyword(p, "partition"))) {
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start,
                                  "a foreign table has columns and a server, not a query or a parent");
        return;
    }
    if (keyword(p, "as")) { create_as(p, 0); return; }
    if (keyword(p, "partition") && followed_by(p, TK_END, "of")) { partition_of_clause(p); return; }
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
        if (mysql_index_follows(p)) {
            /* MySQL's INDEX, KEY, FULLTEXT and SPATIAL: secondary indexes. */
            db_unique_def_t def;
            size_t k, secondary;
            mysql_index(p, &def);
            if (p->status != DB_OK) return;
            def.index_kind = 1;
            for (k = secondary = 0; k < ds_vec_size(&p->stmt->unique_defs); k++)
                if (((db_unique_def_t *)ds_vec_at(&p->stmt->unique_defs, k))->index_kind == 1) secondary++;
            if (secondary == DB_MAX_INDEXES) { parse_fail(p, DB_LIMIT, "too many indexes on the table"); return; }
            if (ds_vec_push(&p->stmt->unique_defs, &def) != DS_OK) { p->status = db_alloc_error(p->stmt->db); return; }
            if (p->token != TK_COMMA) break;
            advance(p);
            continue;
        }
        if (take_keyword(p, "constraint")) constraint = identifier(p);
        if (take_keyword(p, "check")) {
            check_constraint(p, constraint, NULL);
            if (p->token != TK_COMMA) break;
            advance(p);
            continue;
        }
        if (take_keyword(p, "unique")) {
            /* MySQL's UNIQUE {INDEX | KEY} [name] [USING method]. */
            int mysql;
            mysql = take_keyword(p, "index") || take_keyword(p, "key");
            if (p->token == TK_NAME && !keyword(p, "nulls") && !keyword(p, "using") &&
                (followed_by(p, TK_LPAREN, NULL) || followed_by(p, TK_END, "using"))) {
                constraint = identifier(p);
                mysql = 1;
            }
            if (take_keyword(p, "using")) index_method(p);
            if (mysql && p->status == DB_OK) {
                db_unique_def_t def;
                size_t expressions;
                memset(&def, 0, sizeof(def));
                def.name = constraint;
                index_parts(p, &def, &expressions);
                index_options(p);
                if (p->status != DB_OK) return;
                if (expressions) {
                    p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, def.offset,
                                              "a UNIQUE index on expressions is not supported");
                    return;
                }
                def.index_kind = 2;
                if (ds_vec_push(&p->stmt->unique_defs, &def) != DS_OK) { p->status = db_alloc_error(p->stmt->db); return; }
            } else unique_constraint(p, constraint, NULL);
            if (p->token != TK_COMMA) break;
            advance(p);
            continue;
        }
        if (take_keyword(p, "foreign")) {
            foreign_key(p, constraint, NULL);
            if (p->token != TK_COMMA) break;
            advance(p);
            continue;
        }
        if (keyword(p, "primary")) {
            look = *p;
            advance(&look);
            if (take_keyword(&look, "key")) {
                primary_offset = p->start;
                *p = look;
                if (primary) { parse_fail(p, DB_CONSTRAINT, "multiple primary keys"); return; }
                primary = 1;
                primary_constraint = constraint;
                primary_count = name_list(p, primary_columns, "PRIMARY KEY", &primary_overlaps);
                if (p->token != TK_COMMA) break;
                advance(p);
                continue;
            }
        }
        if (keyword(p, "period")) {
            look = *p;
            advance(&look);
            if (take_keyword(&look, "for")) {
                /* PERIOD FOR name (start, end): the application-time period,
                 * or SYSTEM_TIME: the row start and row end columns. */
                if (constraint) { parse_fail(p, DB_SYNTAX, "a period has no constraint name"); return; }
                if (keyword(&look, "system_time")) {
                    if (p->stmt->system_columns[0]) {
                        parse_fail(p, DB_CONSTRAINT, "a table has one SYSTEM_TIME period"); return;
                    }
                    *p = look;
                    advance(p);
                    expect(p, TK_LPAREN);
                    p->stmt->system_columns[0] = identifier(p);
                    expect(p, TK_COMMA);
                    p->stmt->system_columns[1] = identifier(p);
                    expect(p, TK_RPAREN);
                    if (p->status != DB_OK || p->token != TK_COMMA) break;
                    advance(p);
                    continue;
                }
                if (p->stmt->period_name) {
                    parse_fail(p, DB_CONSTRAINT, "a table has at most one application-time period"); return;
                }
                *p = look;
                p->stmt->period_name = identifier(p);
                expect(p, TK_LPAREN);
                p->stmt->period_columns[0] = identifier(p);
                expect(p, TK_COMMA);
                p->stmt->period_columns[1] = identifier(p);
                expect(p, TK_RPAREN);
                if (p->status != DB_OK || p->token != TK_COMMA) break;
                advance(p);
                continue;
            }
        }
        if (constraint) { parse_fail(p, DB_SYNTAX, "expected CHECK, UNIQUE, PRIMARY KEY or FOREIGN KEY"); return; }
        if (keyword(p, "like")) {
            look = *p;
            advance(&look);
            if (look.token == TK_NAME && !keyword(&look, "integer") && look.status == DB_OK) {
                advance(p);
                like_clause(p);
                if (p->status != DB_OK || p->token != TK_COMMA) break;
                advance(p);
                continue;
            }
        }
        memset(&column, 0, sizeof(column));
        column.name = identifier(p);
        if (keyword(p, "serial") || keyword(p, "bigserial") || keyword(p, "smallserial")) {
            /* PostgreSQL's SERIAL: an integer identity column BY DEFAULT. */
            column.type = keyword(p, "bigserial") ? DB_BIGINT : DB_INTEGER;
            column.smallint = keyword(p, "smallserial");
            advance(p);
            identity_generator(p, &column, 0);
        } else if (keyword(p, "enum")) {
            /* MySQL's ENUM ('label', ...): a VARCHAR(63) whose values are
             * the labels, checked by CHECK (column IN (...)). */
            db_domain_def_t labels;
            parser_t q;
            char *text, *at;
            const char *c;
            advance(p);
            memset(&labels, 0, sizeof(labels));
            enum_clause(p, &labels);
            column.type = DB_TEXT;
            column.char_limit = 63;
            memset(&q, 0, sizeof(q));
            q.stmt = p->stmt;
            text = p->status == DB_OK && column.name ?
                   (char *)db_arena_alloc(p->stmt, 2 * strlen(column.name) + strlen(labels.enum_text) + 16) : NULL;
            if (p->status == DB_OK && !text) p->status = db_alloc_error(p->stmt->db);
            if (p->status == DB_OK) {
                at = text;
                *at++ = '(';
                *at++ = '"';
                for (c = column.name; *c; c++) {
                    *at++ = *c;
                    if (*c == '"') *at++ = '"';
                }
                strcpy(at, "\" IN ");
                strcat(at, labels.enum_text);
                strcat(at, ")");
                q.sql = text;
                q.size = strlen(q.sql);
                q.query_depth = p->query_depth;
                q.queries = p->queries;
                advance(&q);
                check_constraint(&q, NULL, column.name);
                p->status = q.status;
            }
        } else column_type(p, &column);
        while (p->status == DB_OK) {
            constraint = NULL;
            if (keyword(p, "srid") && followed_by(p, TK_NUMBER, NULL)) {
                /* MySQL's SRID attribute of a spatial column. */
                advance(p);
                advance(p);
                continue;
            }
            if (take_keyword(p, "constraint")) constraint = identifier(p);
            if (keyword(p, "auto_increment") || keyword(p, "autoincrement")) {
                /* MySQL's and SQLite's word: an INTEGER PRIMARY KEY numbers
                 * the rows an INSERT leaves it out of already. */
                if (constraint || auto_column) {
                    parse_fail(p, DB_SYNTAX, auto_column ? "a table has one AUTO_INCREMENT column" :
                               "expected a column constraint");
                    break;
                }
                auto_column = column.name;
                auto_offset = p->start;
                advance(p);
                continue;
            }
            if (take_keyword(p, "default")) column_default(p, &column);
            else if (keyword(p, "on") && followed_by(p, TK_END, "update") && !constraint) {
                advance(p);
                advance(p);
                on_update_clock(p, &column);
            } else if (keyword(p, "collate")) {
                size_t at;
                at = p->start;
                advance(p);
                column_collation(p, &column, at);
            } else if (keyword(p, "generated") && column.domain) {
                parse_fail(p, DB_TYPE, "a generated or identity column cannot have a domain type");
            } else if (take_keyword(p, "generated")) identity_column(p, &column);
            else if (take_keyword(p, "check")) check_constraint(p, constraint, column.name);
            else if (take_keyword(p, "unique")) unique_constraint(p, constraint, column.name);
            else if (take_keyword(p, "references")) foreign_key(p, constraint, column.name);
            else if (take_keyword(p, "null")) {
                if (column.not_null) parse_fail(p, DB_SYNTAX, "conflicting NULL and NOT NULL");
            } else if (take_keyword(p, "not")) {
                expect_keyword(p, "null"); column.not_null = 1;
            } else if (keyword(p, "primary")) {
                size_t offset;
                offset = p->start;
                advance(p);
                expect_keyword(p, "key");
                if (primary) parse_fail(p, DB_CONSTRAINT, "multiple primary keys");
                primary = column.not_null = 1;
                if (column.type == DB_INTEGER || column.type == DB_BIGINT) {
                    column.primary = 1;
                    p->stmt->primary_name = constraint;
                } else primary_key(p, constraint, &column.name, 1, offset, NULL);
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
    /* PRIMARY KEY (columns): one INTEGER column is the table's integer key,
     * any other key a UNIQUE map flagged as the primary key. Its columns
     * are NOT NULL. */
    previous = NULL;
    for (j = 0; p->status == DB_OK && j < primary_count; j++) {
        for (i = 0; i < ds_vec_size(&p->stmt->columns); i++) {
            previous = (db_column_t *)ds_vec_at(&p->stmt->columns, i);
            if (!strcmp(primary_columns[j], previous->name)) break;
        }
        if (i == ds_vec_size(&p->stmt->columns)) { parse_fail(p, DB_NOT_FOUND, "unknown primary key column"); return; }
        previous->not_null = 1;
        if (primary_count == 1 && !primary_overlaps && (previous->type == DB_INTEGER || previous->type == DB_BIGINT)) {
            previous->primary = 1;
            p->stmt->primary_name = primary_constraint;
        } else if (j == primary_count - 1)
            primary_key(p, primary_constraint, primary_columns, primary_count, primary_offset, primary_overlaps);
    }
    if (p->status == DB_OK && primary && !primary_count && primary_overlaps)
        primary_key(p, primary_constraint, primary_columns, 0, primary_offset, primary_overlaps);
    if (p->status == DB_OK && auto_column) {
        for (i = 0; i < ds_vec_size(&p->stmt->columns); i++) {
            previous = (db_column_t *)ds_vec_at(&p->stmt->columns, i);
            if (!strcmp(previous->name, auto_column)) break;
        }
        if (i == ds_vec_size(&p->stmt->columns) || !previous->primary || previous->smallint) {
            p->status = db_fail(p->stmt->db, DB_SYNTAX, auto_offset,
                                "AUTO_INCREMENT needs an INTEGER or BIGINT PRIMARY KEY column");
            return;
        }
    }
    if (p->status == DB_OK && p->stmt->period_name) period_definition(p);
    expect(p, TK_RPAREN);
    if (p->status == DB_OK && p->stmt->foreign_table) {
        /* CREATE FOREIGN TABLE t (columns) SERVER s [OPTIONS (...)]. */
        if (p->stmt->temporary) parse_fail(p, DB_SYNTAX, "a foreign table cannot be temporary");
        else foreign_table_tail(p);
        return;
    }
    if (p->status == DB_OK && keyword(p, "partition") && followed_by(p, TK_END, "by")) partition_by(p);
    while (p->status == DB_OK && table_option(p)) {}
    if (p->status == DB_OK && !p->stmt->partition_keys && !p->stmt->mysql_partition_count &&
        keyword(p, "partition") && followed_by(p, TK_END, "by"))
        partition_by(p);
    if (p->status == DB_OK && p->stmt->partition_keys && p->stmt->temporary)
        parse_fail(p, DB_SYNTAX, "a temporary table cannot be partitioned");
    if (p->status == DB_OK && p->stmt->temporary && p->stmt->system_versioning)
        parse_fail(p, DB_TYPE, "a temporary table cannot be system-versioned");
    if (p->status == DB_OK && (p->stmt->write_times == 1 || p->stmt->default_ttl > 1)) {
        /* Write times (write_times.c): the system columns, last. */
        static char times[] = ".cql", expiries[] = ".ttl";
        db_column_t column;
        if (p->stmt->temporary || p->stmt->partition_keys || p->stmt->mysql_partition_count) {
            parse_fail(p, DB_SYNTAX, "write times are kept by ordinary tables, not temporary or partitioned ones");
            return;
        }
        if (p->stmt->write_times == 2) { parse_fail(p, DB_SYNTAX, "a default TTL needs write times"); return; }
        memset(&column, 0, sizeof(column));
        column.type = DB_BINARY;
        column.char_limit = -1;
        column.name = times;
        if (ds_vec_push(&p->stmt->columns, &column) != DS_OK) p->status = db_alloc_error(p->stmt->db);
        column.name = expiries;
        if (p->status == DB_OK && ds_vec_push(&p->stmt->columns, &column) != DS_OK)
            p->status = db_alloc_error(p->stmt->db);
    }
    if (p->status == DB_OK) system_versioning(p);
}

static db_expr_t *write_expression(parser_t *p)
{
    size_t offset;
    offset = p->start;
    if (take_keyword(p, "default")) return node(p, OP_DEFAULT, offset);
    return expression(p, 0);
}

static void row_security_write(parser_t *p, int command, int reads);
static void partition_write(parser_t *p);

static void insert_rows(parser_t *p)
{
    db_expr_t *expr;
    size_t count;
    p->stmt->kind = ST_INSERT;
    expect_keyword(p, "into");
    p->stmt->table_name = relation_name(p, NULL);
    foreign_refuse(p, "insert into");
    through_view(p);
    row_security_write(p, DB_RLS_INSERT, 0);
    partition_write(p);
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
    if (take_keyword(p, "overriding")) {
        p->stmt->overriding = take_keyword(p, "system") ? 1 : 2;
        if (p->stmt->overriding == 2) expect_keyword(p, "user");
        expect_keyword(p, "value");
    }
    if (p->status != DB_OK) return;
    if (starts_query(p) || (keyword(p, "values") && has_set_operator(p))) {
        view_targets(p);
        query_source(p);
        return;
    }
    if (!ds_vec_size(&p->stmt->targets) && take_keyword(p, "default")) {
        expect_keyword(p, "values");
        p->stmt->default_values = 1;
        return;
    }
    view_targets(p);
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

static void conflict_update(parser_t *p);
static void merge_statement(parser_t *p);

static void conflict_clause(parser_t *p)
{
    if (p->status == DB_OK && p->stmt->view_table && keyword(p, "on"))
        parse_fail(p, DB_SYNTAX, "ON CONFLICT is not supported through a view");
    if (p->status == DB_OK && take_keyword(p, "on")) {
        if (take_keyword(p, "duplicate")) {
            /* MySQL's ON DUPLICATE KEY UPDATE a = x, ...: DO UPDATE SET on
             * the primary key. */
            expect_keyword(p, "key");
            p->duplicate_key = 1;
            conflict_update(p);
            p->duplicate_key = 0;
            return;
        }
        expect_keyword(p, "conflict");
        if (p->token == TK_LPAREN) {
            p->stmt->conflict_columns = (char **)db_arena_alloc(p->stmt, DB_MAX_COLUMNS * sizeof(char *));
            if (!p->stmt->conflict_columns) { p->status = db_alloc_error(p->stmt->db); return; }
            p->stmt->conflict_count = name_list(p, p->stmt->conflict_columns, "conflict target", NULL);
        }
        expect_keyword(p, "do");
        if (take_keyword(p, "nothing")) p->stmt->skip_conflict = 1;
        else conflict_update(p);
    }
}

static int bare_alias(const parser_t *p);

/* FOR PORTION OF period FROM point TO point, after UPDATE's or DELETE's
 * table: the bounds are read when the statement executes. */
static void portion_clause(parser_t *p)
{
    advance(p);
    expect_keyword(p, "portion");
    expect_keyword(p, "of");
    if (p->status != DB_OK) return;
    p->stmt->portion_offset = p->start;
    p->stmt->portion_name = identifier(p);
    expect_keyword(p, "from");
    if (p->status == DB_OK) p->stmt->portion_bounds[0] = expression(p, 0);
    expect_keyword(p, "to");
    if (p->status == DB_OK) p->stmt->portion_bounds[1] = expression(p, 0);
}

/* One assignment of SET: target = value, or (targets) = row, where the
 * row is a row value constructor or a row subquery (T641). */
typedef struct assignment {
    int multiple, query;
    parser_t mark;                 /* The row subquery's opening parenthesis. */
    db_derived_t *first;           /* Its first copy, whose parameters bind. */
    db_expr_t *subscript;          /* SET a[i] = v: the position. */
} assignment_t;

/* A SET target's column. MySQL's and SQL Server's t.c, or alias.c, name
 * the target table's column c. */
static char *assignment_column(parser_t *p)
{
    char *name;
    const char *table, *bare;
    const db_stmt_t *s;
    name = identifier(p);
    if (!name || p->status != DB_OK || p->token != TK_DOT) return name;
    s = p->merge_target ? p->merge_target : p->stmt;
    table = s->table_name;
    bare = table ? strrchr(table, '.') : NULL;
    bare = bare ? bare + 1 : table;
    if (!(s->target_alias && !strcmp(name, s->target_alias)) &&
        !(s->alias && !strcmp(name, s->alias)) &&
        !(table && !s->target_alias && (!strcmp(name, table) || !strcmp(name, bare)))) {
        p->status = db_fail_state(p->stmt->db, "42703", DB_NOT_FOUND, p->start,
                                  "a SET target is a column of the changed table");
        return NULL;
    }
    advance(p);
    return identifier(p);
}

static size_t assignment_targets(parser_t *p, assignment_t *row, char **names, size_t *offsets)
{
    size_t n;
    int ctor;
    memset(row, 0, sizeof(*row));
    if (p->token != TK_LPAREN) {
        offsets[0] = p->start;
        names[0] = assignment_column(p);
        if (p->status == DB_OK && p->token == TK_LBRACKET) {
            advance(p);
            row->subscript = expression(p, 0);
            expect(p, TK_RBRACKET);
        }
        expect(p, TK_EQ);
        return p->status == DB_OK;
    }
    advance(p);
    n = 0;
    while (p->status == DB_OK) {
        if (n == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many assignments"); return 0; }
        offsets[n] = p->start;
        names[n++] = assignment_column(p);
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    expect(p, TK_EQ);
    ctor = take_keyword(p, "row");
    row->mark = *p;
    expect(p, TK_LPAREN);
    if (p->status != DB_OK) return 0;
    row->multiple = 1;
    row->query = !ctor && (starts_query(p) || keyword(p, "values"));
    return n;
}

/* SET a[i] = v (14.15): the array a with element i replaced by v. */
static db_expr_t *element_assignment(parser_t *p, assignment_t *row, char *name, db_expr_t *value, size_t offset)
{
    db_expr_t *assign, *column, *tail;
    if (!row->subscript || !value || p->status != DB_OK) return value;
    assign = node(p, OP_ARRAY_ASSIGN, offset);
    column = node(p, OP_COLUMN, offset);
    if (!assign || !column) return NULL;
    column->name = name;
    tail = NULL;
    add_arg(assign, &tail, column);
    add_arg(assign, &tail, row->subscript);
    add_arg(assign, &tail, value);
    return assign;
}

/* Before the i-th element of a row value constructor. */
static int assigned_value(parser_t *p, assignment_t *row, size_t i)
{
    if (i && p->status == DB_OK && p->token != TK_COMMA)
        parse_fail(p, DB_SYNTAX, "the row and the assigned columns differ in number");
    if (i && p->status == DB_OK) advance(p);
    (void)row;
    return p->status == DB_OK;
}

static void assignment_end(parser_t *p, assignment_t *row)
{
    if (!row->multiple || row->query || p->status != DB_OK) return;
    if (p->token == TK_COMMA) parse_fail(p, DB_SYNTAX, "the row and the assigned columns differ in number");
    expect(p, TK_RPAREN);
}

/* Field i of n of the row subquery: its text is read once per field, each
 * copy binding the first copy's parameters. */
static db_expr_t *row_field(parser_t *p, assignment_t *row, size_t i, size_t n)
{
    db_expr_t *expr;
    const parser_t *mark;
    mark = &row->mark;
    p->position = mark->position; p->start = mark->start; p->end = mark->end;
    p->token = mark->token; p->number = mark->number; p->quoted = mark->quoted;
    p->unicode = mark->unicode; p->name_escape = mark->name_escape; p->name_end = mark->name_end;
    p->binary = mark->binary;
    expect(p, TK_LPAREN);
    p->pending_fields = n;
    p->pending_field = i;
    expr = subquery(p, SOURCE_SCALAR, NULL, OP_EQ, mark->start);
    if (!expr) return NULL;
    if (i) {
        expr->value.u.query->clone_of = row->first;
        expr->value.u.query->parameters = 0;
    } else row->first = expr->value.u.query;
    return expr;
}

/* Text spans of UPDATE ... FROM and DELETE ... USING. */
typedef struct joined_spans {
    size_t target_start, target_end, set_start, set_end;
    size_t from_start, from_end, where_start, where_end, resume;
    /* MySQL's UPDATE t JOIN u ON c SET ... and UPDATE t, u SET ...: the
     * target ends at first_end, the joined items follow it to target_end. */
    int multi;
    size_t first_end;
} joined_spans_t;

static int join_word(const parser_t *p)
{
    return keyword(p, "join") || keyword(p, "inner") || keyword(p, "cross") || keyword(p, "left") ||
           keyword(p, "right") || keyword(p, "full") || keyword(p, "natural") || keyword(p, "straight_join");
}

/* The statement from the target on (after UPDATE, or at DELETE's FROM):
 * 1 with the spans when UPDATE has a FROM list after SET (or MySQL's
 * joined targets) or DELETE a USING list, 0 when it has not, -1 on an
 * error. */
static int joined_scan(parser_t *p, db_kind_t kind, joined_spans_t *s)
{
    parser_t look;
    size_t depth;
    int phase, after_distinct, mark;
    memset(s, 0, sizeof(*s));
    look = *p;
    if (kind == ST_DELETE) {
        if (!keyword(&look, "from")) return 0;
        advance(&look);
    }
    s->target_start = look.start;
    depth = 0;
    phase = 0;
    after_distinct = 0;
    mark = 0;
    while (look.status == DB_OK && look.token != TK_END && look.token != TK_SEMI) {
        int word;
        if (mark) {
            /* The first token of the next part. */
            if (phase == 1) s->set_start = look.start;
            else if (phase == 2) s->from_start = look.start;
            else s->where_start = look.start;
            mark = 0;
        }
        word = !depth && look.token == TK_NAME && !look.quoted;
        if (look.token == TK_LPAREN || look.token == TK_LBRACKET) depth++;
        else if (look.token == TK_RPAREN || look.token == TK_RBRACKET) {
            if (!depth) break;
            depth--;
        } else if (word && keyword(&look, "returning")) break;
        else if (phase == 0 && kind == ST_UPDATE && !depth && !s->multi &&
                 (look.token == TK_COMMA || (word && join_word(&look)))) {
            if (keyword(&look, "left") || keyword(&look, "right") || keyword(&look, "full") ||
                keyword(&look, "natural")) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, look.start,
                                          "an UPDATE of joined tables takes inner joins");
                return -1;
            }
            s->multi = 1;
            s->first_end = look.start;
        } else if (phase == 0 && s->multi && look.token == TK_PARAMETER) {
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, look.start,
                                      "the joins of an UPDATE take no parameters");
            return -1;
        } else if (word && phase == 0 && kind == ST_UPDATE && keyword(&look, "set")) {
            s->target_end = look.start;
            phase = 1;
            mark = 1;
        } else if (word && phase == 0 && kind == ST_DELETE && keyword(&look, "using")) {
            s->target_end = look.start;
            phase = 2;
            mark = 1;
        } else if (word && phase == 0 && kind == ST_DELETE && keyword(&look, "where")) return 0;
        else if (word && phase == 1 && !s->multi && keyword(&look, "from") && !after_distinct) {
            s->set_end = look.start;
            phase = 2;
            mark = 1;
        } else if (word && phase == 1 && keyword(&look, "where")) {
            if (!s->multi) return 0;
            s->set_end = look.start;
            phase = 3;
            mark = 1;
        } else if (word && phase == 2 && keyword(&look, "where")) {
            s->from_end = look.start;
            phase = 3;
            mark = 1;
        } else if (word && phase == 3 && keyword(&look, "current")) {
            parser_t next;
            next = look;
            advance(&next);
            if (keyword(&next, "of")) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, look.start,
                                          "WHERE CURRENT OF with a FROM or USING list");
                return -1;
            }
        }
        after_distinct = word && keyword(&look, "distinct");
        advance(&look);
    }
    if (look.status != DB_OK) { p->status = look.status; return -1; }
    s->resume = look.start;
    if (s->multi) {
        if (phase == 0) return 0;
        if (phase == 1) s->set_end = s->resume;
        else s->where_end = s->resume;
        return 1;
    }
    if (phase < 2) return 0;
    if (phase == 2) s->from_end = s->resume;
    else s->where_end = s->resume;
    if (mark || s->from_start >= s->from_end) {
        parse_fail(p, DB_SYNTAX, kind == ST_UPDATE ? "UPDATE ... FROM needs a table" : "DELETE ... USING needs a table");
        return -1;
    }
    return 1;
}

/* MySQL's joined targets after the first: the FROM list's text, and the
 * first join's ON condition, which joins the target, as a condition. */
static void joined_items(parser_t *p, const joined_spans_t *s, text_buffer_t *from, text_buffer_t *on)
{
    parser_t q;
    size_t depth, item, item_end, on_start, on_end;
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = p->sql;
    q.size = s->target_end;
    q.position = s->first_end;
    advance(&q);
    if (q.token == TK_COMMA) {
        advance(&q);
        text_add(from, p->sql + q.start, s->target_end - q.start);
        return;
    }
    take_keyword(&q, "inner");
    take_keyword(&q, "cross");
    if (!take_keyword(&q, "join") && !take_keyword(&q, "straight_join")) {
        parse_fail(p, DB_SYNTAX, "expected JOIN");
        return;
    }
    item = q.start;
    item_end = on_start = on_end = DB_NONE;
    depth = 0;
    while (q.status == DB_OK && q.token != TK_END) {
        if (q.token == TK_LPAREN) depth++;
        else if (q.token == TK_RPAREN && depth) depth--;
        else if (!depth && item_end == DB_NONE && keyword(&q, "on")) {
            item_end = q.start;
            advance(&q);
            on_start = q.start;
            continue;
        } else if (!depth && (q.token == TK_COMMA || (q.token == TK_NAME && !q.quoted && join_word(&q)))) {
            if (item_end == DB_NONE) item_end = q.start;
            else if (on_end == DB_NONE) on_end = q.start;
            break;
        }
        advance(&q);
    }
    if (item_end == DB_NONE) item_end = s->target_end;
    if (on_start != DB_NONE && on_end == DB_NONE) on_end = s->target_end;
    text_add(from, p->sql + item, item_end - item);
    if (on_end != DB_NONE && on_end < s->target_end) {
        /* The later joins keep their own conditions. */
        if (p->sql[on_end] != ',') text_put(from, " ");
        text_add(from, p->sql + on_end, s->target_end - on_end);
    } else if (on_start == DB_NONE && item_end < s->target_end) {
        if (p->sql[item_end] != ',') text_put(from, " ");
        text_add(from, p->sql + item_end, s->target_end - item_end);
    }
    if (on_start != DB_NONE) text_add(on, p->sql + on_start, on_end - on_start);
}

/* SET c = e, (c, d) = (e, f), ...: each column's text and value's text. */
static int joined_assignments(parser_t *p, const joined_spans_t *s, text_buffer_t *columns, text_buffer_t *values)
{
    parser_t q;
    size_t depth, item, equals, n;
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = p->sql;
    q.size = s->set_end;
    q.position = s->set_start;
    advance(&q);
    n = 0;
    while (q.status == DB_OK && q.token != TK_END) {
        size_t column_end, value_start, value_end;
        item = q.start;
        equals = DB_NONE;
        depth = 0;
        while (q.status == DB_OK && q.token != TK_END && (depth || q.token != TK_COMMA)) {
            if (q.token == TK_LPAREN || q.token == TK_LBRACKET) depth++;
            else if (q.token == TK_RPAREN || q.token == TK_RBRACKET) depth--;
            else if (!depth && q.token == TK_EQ && equals == DB_NONE) equals = q.start;
            if (!depth && equals != DB_NONE && q.start > equals && keyword(&q, "default")) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, q.start,
                                          "DEFAULT in UPDATE with a FROM list");
                return 0;
            }
            advance(&q);
        }
        value_end = q.token == TK_END ? s->set_end : q.start;
        if (equals == DB_NONE) { parse_fail(p, DB_SYNTAX, "expected = in SET"); return 0; }
        column_end = equals;
        value_start = equals + 1;
        if (p->sql[item] == '(') {
            /* (c, d) = (e, f): each value its column's. */
            parser_t v;
            v = q;
            v.size = value_end;
            v.position = value_start;
            advance(&v);
            if (v.token != TK_LPAREN) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, value_start,
                                          "a row of columns with a FROM list takes a row of values");
                return 0;
            }
            advance(&v);
            if (keyword(&v, "select") || keyword(&v, "with") || keyword(&v, "values")) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, value_start,
                                          "a row of columns with a FROM list takes a row of values");
                return 0;
            }
            /* Columns and values without their parentheses. */
            while (item < column_end && p->sql[item] != '(') item++;
            item++;
            while (column_end > item && p->sql[column_end - 1] != ')') column_end--;
            column_end--;
            while (value_start < value_end && p->sql[value_start] != '(') value_start++;
            value_start++;
            while (value_end > value_start && p->sql[value_end - 1] != ')') value_end--;
            value_end--;
        }
        if (n) {
            text_put(columns, ", ");
            text_put(values, ", ");
        }
        text_add(columns, p->sql + item, column_end - item);
        text_add(values, p->sql + value_start, value_end - value_start);
        n++;
        if (q.token == TK_COMMA) advance(&q);
    }
    if (q.status != DB_OK) p->status = q.status;
    return p->status == DB_OK ? (int)(n ? n : 1) : 0;
}

static void modify_rows(parser_t *p, db_kind_t kind);

/* The joined rows' query: FROM items [WHERE (on) AND (w)]. */
static void joined_query(parser_t *p, const joined_spans_t *s, const text_buffer_t *from, const text_buffer_t *on,
                         text_buffer_t *b)
{
    int where;
    text_put(b, " FROM ");
    text_add(b, from->data ? from->data : "", from->size);
    where = s->where_end > s->where_start;
    if (on->size) {
        text_put(b, " WHERE (");
        text_add(b, on->data, on->size);
        text_put(b, ")");
    }
    if (where) {
        text_put(b, on->size ? " AND (" : " WHERE (");
        text_add(b, p->sql + s->where_start, s->where_end - s->where_start);
        text_put(b, ")");
    }
}

/* UPDATE t SET c = e, ... FROM items [WHERE w] and DELETE FROM t USING
 * items [WHERE w] (PostgreSQL's joined forms; MySQL's UPDATE t JOIN u ON
 * c SET ... and UPDATE t, u SET ... alike) read as UPDATE t SET (c, ...)
 * = (SELECT e, ... FROM items WHERE w FETCH FIRST 1 ROW ONLY) WHERE
 * EXISTS (SELECT e, ... FROM items WHERE w) and DELETE FROM t WHERE
 * EXISTS (SELECT 1 FROM items WHERE w): a row of t changes when some row
 * of the items joins it, an UPDATE taking the first such row's values.
 * The EXISTS query binds the first query's parameters (clone_of), so the
 * parameters keep their places. 1 when the statement had the form. */
static int joined_rows(parser_t *p, db_kind_t kind)
{
    joined_spans_t s;
    text_buffer_t b, columns, values, from, on;
    parser_t q;
    db_derived_t *before, *d, *first;
    int found, n;
    found = joined_scan(p, kind, &s);
    if (found <= 0) return found < 0;
    memset(&b, 0, sizeof(b));
    memset(&columns, 0, sizeof(columns));
    memset(&values, 0, sizeof(values));
    memset(&from, 0, sizeof(from));
    memset(&on, 0, sizeof(on));
    b.db = columns.db = values.db = from.db = on.db = p->stmt->db;
    if (s.multi) joined_items(p, &s, &from, &on);
    else text_add(&from, p->sql + s.from_start, s.from_end - s.from_start);
    n = 0;
    if (p->status == DB_OK && kind == ST_UPDATE) n = joined_assignments(p, &s, &columns, &values);
    if (p->status == DB_OK && kind == ST_DELETE) {
        text_put(&b, "FROM ");
        text_add(&b, p->sql + s.target_start, s.target_end - s.target_start);
        text_put(&b, " WHERE EXISTS (SELECT 1");
        joined_query(p, &s, &from, &on, &b);
        text_put(&b, ")");
    } else if (p->status == DB_OK) {
        text_add(&b, p->sql + s.target_start, (s.multi ? s.first_end : s.target_end) - s.target_start);
        text_put(&b, " SET (");
        text_add(&b, columns.data ? columns.data : "", columns.size);
        text_put(&b, ") = (SELECT ");
        text_add(&b, values.data ? values.data : "", values.size);
        joined_query(p, &s, &from, &on, &b);
        text_put(&b, " FETCH FIRST 1 ROW ONLY) WHERE EXISTS (SELECT ");
        text_add(&b, values.data ? values.data : "", values.size);
        joined_query(p, &s, &from, &on, &b);
        text_put(&b, ")");
    }
    db_free(p->stmt->db, columns.data);
    db_free(p->stmt->db, values.data);
    db_free(p->stmt->db, from.data);
    db_free(p->stmt->db, on.data);
    if (p->status == DB_OK && (b.failed || columns.failed || values.failed || from.failed || on.failed))
        p->status = db_alloc_error(p->stmt->db);
    if (p->status != DB_OK) { db_free(p->stmt->db, b.data); return 1; }
    for (before = p->stmt->sources; before && before->next; before = before->next) {}
    q = *p;
    q.sql = (const char *)db_arena_copy(p->stmt, b.data, b.size);
    db_free(p->stmt->db, b.data);
    if (!q.sql) { p->status = db_alloc_error(p->stmt->db); return 1; }
    q.size = b.size;
    q.position = 0;
    advance(&q);
    modify_rows(&q, kind);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "invalid joined UPDATE or DELETE");
    p->status = q.status;
    p->queries = q.queries;
    if (p->status != DB_OK) return 1;
    if (kind == ST_UPDATE) {
        /* The EXISTS query: the first new source after the SET query and
         * its clones. */
        d = before ? before->next : p->stmt->sources;
        first = NULL;
        for (; d; d = d->next) {
            if (d->clone_of) continue;
            if (!first) first = d;
            else {
                d->clone_of = first;
                d->parameters = 0;
                break;
            }
        }
        if (!d) { parse_fail(p, DB_ERROR, "joined UPDATE lost its EXISTS query"); return 1; }
        (void)n;
    }
    while (p->status == DB_OK && p->token != TK_END && p->start < s.resume) advance(p);
    return 1;
}

static char *table_alias(parser_t *p);

/* In FROM items from `start` to `end`: the base table that `target` names
 * (as its alias, or its name when it has none). 1 with the text span of
 * the table's name; 0 when none does; -1 on an error. */
static int target_item(parser_t *p, size_t start, size_t end, const char *target, size_t *name_start,
                       size_t *name_end)
{
    parser_t look;
    size_t depth;
    int expect_item, found;
    look = *p;
    look.position = start;
    advance(&look);
    depth = 0;
    expect_item = 1;
    found = 0;
    while (look.status == DB_OK && look.token != TK_END && look.start < end) {
        if (!depth && expect_item) {
            expect_item = 0;
            if (look.token == TK_LPAREN) {
                depth++;
                advance(&look);
                continue;
            }
            if (look.token == TK_NAME) {
                size_t from, to;
                char *key, *alias;
                from = look.start;
                key = relation_name(&look, NULL);
                to = look.start;
                if (look.status != DB_OK) break;
                alias = table_alias(&look);
                if (look.status != DB_OK) break;
                if (!strcmp(alias ? alias : db_bare_name(key), target)) {
                    if (found) {
                        parse_fail(p, DB_SYNTAX, "the DELETE target names two FROM items");
                        return -1;
                    }
                    found = 1;
                    *name_start = from;
                    *name_end = to;
                }
                continue;
            }
        }
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN && depth) depth--;
        else if (!depth && (look.token == TK_COMMA || keyword(&look, "join") || keyword(&look, "straight_join")))
            expect_item = 1;
        advance(&look);
    }
    if (look.status != DB_OK) { p->status = look.status; return -1; }
    return found;
}

/* MySQL's DELETE t FROM items [WHERE c] and DELETE FROM t USING items
 * [WHERE c], whose items include t (with any joins, outer ones too):
 * DELETE FROM table WHERE ROW_ID() IN (SELECT ROW_ID(t) FROM items
 * [WHERE c]), the rows that some joined row holds. One target table. 1
 * when the statement had the form. */
static int mysql_delete(parser_t *p)
{
    parser_t look, q;
    text_buffer_t b;
    char *target;
    size_t items_start = 0, items_end = 0, where_start = 0, where_end = 0, name_start = 0, name_end = 0, depth;
    int using, found;
    look = *p;
    using = take_keyword(&look, "from");
    if (look.token != TK_NAME) return 0;
    target = identifier(&look);
    if (look.status != DB_OK) return 0;
    if (look.token == TK_DOT) {
        advance(&look);
        if (look.token != TK_STAR) return 0;
        advance(&look);
    }
    if (look.token == TK_COMMA) {
        if (using && !followed_by(&look, TK_NAME, NULL)) return 0;
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, look.start,
                                  "a DELETE from more than one table is not supported");
        return 1;
    }
    if (using ? !keyword(&look, "using") : !keyword(&look, "from")) return 0;
    advance(&look);
    items_start = look.start;
    depth = 0;
    where_start = where_end = 0;
    while (look.status == DB_OK && look.token != TK_END && !(look.token == TK_SEMI && !depth)) {
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN && depth) depth--;
        else if (!depth && keyword(&look, "where") && !where_start) {
            items_end = look.start;
            advance(&look);
            where_start = look.start;
            continue;
        } else if (!depth && (keyword(&look, "returning") || keyword(&look, "order") || keyword(&look, "limit")))
            break;
        advance(&look);
    }
    if (look.status != DB_OK) { p->status = look.status; return 1; }
    if (where_start) where_end = look.start;
    else items_end = look.start;
    found = target_item(p, items_start, items_end, target, &name_start, &name_end);
    if (found < 0) return 1;
    if (!found) {
        /* DELETE FROM t USING u: PostgreSQL's, whose items leave t out. */
        if (using) return 0;
        parse_fail(p, DB_NOT_FOUND, "the DELETE target is not a table of its FROM list");
        return 1;
    }
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    text_put(&b, "DELETE FROM ");
    text_add(&b, p->sql + name_start, name_end - name_start);
    text_put(&b, " WHERE ROW_ID() IN (SELECT ROW_ID(");
    text_quoted(&b, target, '"');
    text_put(&b, ") FROM ");
    text_add(&b, p->sql + items_start, items_end - items_start);
    if (where_start) {
        text_put(&b, " WHERE ");
        text_add(&b, p->sql + where_start, where_end - where_start);
    }
    text_put(&b, ")");
    if (b.failed) { db_free(b.db, b.data); p->status = db_alloc_error(b.db); return 1; }
    q = *p;
    q.sql = db_arena_copy(p->stmt, b.data, b.size);
    db_free(b.db, b.data);
    if (!q.sql) { p->status = db_alloc_error(p->stmt->db); return 1; }
    q.size = strlen(q.sql);
    q.position = 0;
    advance(&q);
    expect_keyword(&q, "delete");
    modify_rows(&q, ST_DELETE);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "unexpected DELETE text");
    p->status = q.status;
    p->queries = q.queries;
    if (p->status == DB_OK) *p = look;
    return 1;
}

/* A policy expression's columns are its table's: through a view they
 * are not the view's names. */
static void base_columns(db_expr_t *e, int depth)
{
    db_expr_t *a;
    if (!e || depth > 256) return;
    if (e->op == OP_COLUMN) e->base = 1;
    for (a = e->left; a; a = a->next) base_columns(a, depth + 1);
    if (e->right) base_columns(e->right, depth + 1);
}

/* A row security condition (src/policy.c) as an expression of this
 * statement. */
static db_expr_t *policy_expression(parser_t *p, const char *text)
{
    parser_t q;
    db_expr_t *e;
    char *copy;
    if (p->status != DB_OK || !text) return NULL;
    copy = db_arena_copy(p->stmt, text, strlen(text));
    if (!copy) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = copy;
    q.size = strlen(copy);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.in_function = p->in_function;
    q.closed = 1;
    q.rls_skip = p->stmt->table_name;
    advance(&q);
    e = expression(&q, 0);
    if (q.status == DB_OK && q.token != TK_END)
        q.status = db_fail(p->stmt->db, DB_SYNTAX, 0, "invalid row security policy");
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) return NULL;
    if (p->stmt->view_table) base_columns(e, 0);
    return e;
}

static void and_where(parser_t *p, db_expr_t *e)
{
    db_expr_t *both;
    if (!e || p->status != DB_OK) return;
    if (!p->stmt->where) { p->stmt->where = e; return; }
    both = node(p, OP_AND, p->start);
    if (!both) return;
    both->left = p->stmt->where;
    both->right = e;
    p->stmt->where = both;
}

/* INSERT, UPDATE and DELETE on a table row security limits for the
 * session: only rows it may change change (with SELECT's policies too when
 * the statement reads the table), and new rows pass WITH CHECK (42501). */
static void row_security_write(parser_t *p, int command, int reads)
{
    db_t *db;
    char *visible, *accepted, *selecting, *unused;
    db_view_check_t *checks;
    db_expr_t *e;
    db = p->stmt->db;
    if (p->status != DB_OK || !db_rls_present(db) || !p->stmt->table_name || p->stmt->instead) return;
    db->resolved_names++;
    p->status = db_rls_conditions(db, p->stmt->table_name, command, &visible, &accepted);
    if (p->status != DB_OK || !visible) {
        db_free(db, visible);
        db_free(db, accepted);
        return;
    }
    if (command != DB_RLS_INSERT) {
        and_where(p, policy_expression(p, visible));
        if (reads && p->status == DB_OK) {
            p->status = db_rls_conditions(db, p->stmt->table_name, DB_RLS_SELECT, &selecting, &unused);
            db_free(db, unused);
            if (p->status == DB_OK && selecting) and_where(p, policy_expression(p, selecting));
            db_free(db, selecting);
        }
    }
    if (command != DB_RLS_DELETE && p->status == DB_OK) {
        e = policy_expression(p, accepted);
        checks = e ? (db_view_check_t *)db_arena_alloc(p->stmt, (p->stmt->view_check_count + 1) * sizeof(*checks)) :
                 NULL;
        if (e && !checks) p->status = db_alloc_error(db);
        if (checks) {
            if (p->stmt->view_check_count)
                memcpy(checks, p->stmt->view_checks, p->stmt->view_check_count * sizeof(*checks));
            checks[p->stmt->view_check_count].view = db_bare_name(p->stmt->table_name);
            checks[p->stmt->view_check_count].cond = e;
            checks[p->stmt->view_check_count].policy = 1;
            p->stmt->view_checks = checks;
            p->stmt->view_check_count++;
        }
    }
    db_free(db, visible);
    db_free(db, accepted);
}

/* A row written to a partitioned table must fall in some partition
 * (23514), unless a DEFAULT partition takes the rest. */
static void partition_write(parser_t *p)
{
    db_t *db;
    db_view_check_t *checks;
    db_expr_t *e;
    char *cond;
    db = p->stmt->db;
    if (p->status != DB_OK || !db_partitions_present(db) || !p->stmt->table_name || p->stmt->instead) return;
    db->resolved_names++;
    p->status = db_partition_membership(db, p->stmt->table_name, &cond);
    if (p->status != DB_OK || !cond) return;
    e = policy_expression(p, cond);
    db_free(db, cond);
    checks = e ? (db_view_check_t *)db_arena_alloc(p->stmt, (p->stmt->view_check_count + 1) * sizeof(*checks)) : NULL;
    if (e && !checks) p->status = db_alloc_error(db);
    if (!checks) return;
    if (p->stmt->view_check_count) memcpy(checks, p->stmt->view_checks, p->stmt->view_check_count * sizeof(*checks));
    checks[p->stmt->view_check_count].view = db_bare_name(p->stmt->table_name);
    checks[p->stmt->view_check_count].cond = e;
    checks[p->stmt->view_check_count].policy = 2;
    p->stmt->view_checks = checks;
    p->stmt->view_check_count++;
}

static void modify_rows(parser_t *p, db_kind_t kind)
{
    db_target_t target;
    db_expr_t *expr;
    if (joined_rows(p, kind)) return;
    p->stmt->kind = kind;
    if (kind == ST_DELETE) expect_keyword(p, "from");
    p->stmt->table_name = relation_name(p, NULL);
    foreign_refuse(p, kind == ST_DELETE ? "delete from" : "update");
    if (p->status == DB_OK && keyword(p, "for")) portion_clause(p);
    /* A correlation name: UPDATE t [AS] x SET, DELETE FROM t [AS] x. */
    if (p->status == DB_OK &&
        (take_keyword(p, "as") || (bare_alias(p) && !keyword(p, "set"))))
        p->stmt->target_alias = identifier(p);
    through_view(p);
    if (p->status == DB_OK && p->stmt->portion_name && p->stmt->view_table) {
        p->status = db_fail(p->stmt->db, DB_CONSTRAINT, p->stmt->portion_offset,
                            "FOR PORTION OF needs a table, not a view");
        return;
    }
    /* Through a view, names qualified by it are rewritten to its table's. */
    if (p->status == DB_OK && p->stmt->target_alias) p->stmt->alias = p->stmt->target_alias;
    if (kind == ST_UPDATE) {
        expect_keyword(p, "set");
        while (p->status == DB_OK) {
            char *names[DB_MAX_COLUMNS];
            size_t offsets[DB_MAX_COLUMNS], n, i;
            assignment_t row;
            n = assignment_targets(p, &row, names, offsets);
            for (i = 0; i < n && p->status == DB_OK; i++) {
                target.offset = offsets[i]; target.column = DB_NONE;
                target.name = names[i];
                expr = row.query ? row_field(p, &row, i, n) :
                       assigned_value(p, &row, i) ? write_expression(p) : NULL;
                expr = element_assignment(p, &row, names[i], expr, offsets[i]);
                if (p->status != DB_OK) break;
                if (ds_vec_size(&p->stmt->targets) == DB_MAX_COLUMNS) {
                    parse_fail(p, DB_LIMIT, "too many assignments"); break;
                }
                if (ds_vec_push(&p->stmt->targets, &target) != DS_OK ||
                    ds_vec_push(&p->stmt->write_exprs, &expr) != DS_OK) {
                    p->status = db_alloc_error(p->stmt->db); break;
                }
            }
            assignment_end(p, &row);
            if (p->status != DB_OK || p->token != TK_COMMA) break;
            advance(p);
        }
    }
    if (take_keyword(p, "where")) {
        parser_t look;
        look = *p;
        advance(&look);
        if (keyword(p, "current") && keyword(&look, "of")) {
            /* WHERE CURRENT OF cursor (14.6, 14.11): the base row under the
             * cursor, as ROW_ID() = a parameter bound when executed. */
            *p = look;
            advance(p);
            p->stmt->cursor_name = identifier(p);
            if (p->status == DB_OK)
                p->status = db_parse_expression(p->stmt, NULL, "ROW_ID() = ?", &p->stmt->where);
            p->stmt->current_of = ds_vec_size(&p->stmt->parameters);
        } else p->stmt->where = expression(p, 0);
    }
    {
        int reads;
        reads = p->stmt->where != NULL;
        if (p->status == DB_OK && p->stmt->view_where) {
            /* Only rows the view shows are changed. */
            if (p->stmt->where) {
                db_expr_t *both;
                both = node(p, OP_AND, p->start);
                if (!both) return;
                both->left = p->stmt->where;
                both->right = p->stmt->view_where;
                p->stmt->where = both;
            } else p->stmt->where = p->stmt->view_where;
        }
        row_security_write(p, kind == ST_UPDATE ? DB_RLS_UPDATE : DB_RLS_DELETE, reads);
        if (kind == ST_UPDATE) partition_write(p);
    }
}

static char *table_alias(parser_t *p);

#define DB_MAX_VIEW_NESTING 32

/* Columns at one level of an updatable view read its FROM relation: check
 * their qualifiers and drop them, and when the relation is itself a view
 * replace each by the expression that view shows. 0: not updatable. */
static int rebase(db_expr_t *e, const char *alias, const view_shape_t *inner,
                  const ds_vec_t *inner_columns, size_t depth)
{
    db_expr_t *arg, *next;
    size_t i;
    if (!e) return 1;
    if (depth > 4096) return 0;
    if (e->op == OP_SUBQUERY || e->op == OP_AGG || e->op == OP_WINDOW || e->op == OP_STAR ||
        e->op == OP_PARAM || e->op == OP_DEFAULT || e->op == OP_OUTER || e->op == OP_VARIABLE) return 0;
    if (e->op == OP_COLUMN || e->op == OP_ROW_ID) {
        if (e->qualifier && strcmp(e->qualifier, alias)) return 0;
        e->qualifier = NULL;
        if (!inner) return 1;
        if (e->op == OP_ROW_ID) return 0;
        for (i = 0; i < ds_vec_size(inner_columns); i++)
            if (!strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)inner_columns, i))->name, e->name)) break;
        if (i == ds_vec_size(inner_columns)) return 0;
        next = e->next;
        *e = *inner->columns[i].expr;
        e->next = next;
        return 1;
    }
    for (arg = e->left; arg; arg = arg->next)
        if (!rebase(arg, alias, inner, inner_columns, depth + 1)) return 0;
    return rebase(e->right, alias, inner, inner_columns, depth + 1);
}

static db_expr_t *both_hold(parser_t *p, db_expr_t *a, db_expr_t *b)
{
    db_expr_t *both;
    if (!a) return b;
    if (!b) return a;
    both = node(p, OP_AND, 0);
    if (!both) return NULL;
    both->left = a;
    both->right = b;
    return both;
}

/* Parse a stored view as a simply updatable view (SQL:2023): SELECT
 * [ALL] of columns or expressions FROM one table or updatable view
 * [[AS] alias] [WHERE condition] [WITH [CASCADED | LOCAL] CHECK OPTION].
 * columns are the view's own; out receives each column's base-table
 * expression, every level's condition, and what WITH CHECK OPTION asks of
 * new rows: CASCADED all conditions below, LOCAL this one and the checks
 * below. Nested views are recorded as dependencies of the statement. */
static int view_shape(parser_t *p, const char *name, const char *text, const ds_vec_t *columns,
                      view_shape_t *out, size_t depth)
{
    parser_t q, look;
    db_table_t **found, *from;
    const char *key, *alias;
    char *star_qualifier;
    db_info_kind_t info;
    db_scope_t scope;
    view_shape_t inner;
    db_expr_t *where, *e;
    size_t i, width;
    int ok, star, kind;
    memset(out, 0, sizeof(*out));
    memset(&inner, 0, sizeof(inner));
    if (depth > DB_MAX_VIEW_NESTING) return 0;
    width = ds_vec_size(columns);
    out->columns = (db_view_column_t *)db_arena_alloc(p->stmt, (width + 1) * sizeof(*out->columns));
    if (!out->columns) { p->status = db_alloc_error(p->stmt->db); return 0; }
    for (i = 0; i < width; i++) out->columns[i].name = ((db_column_t *)ds_vec_at((ds_vec_t *)columns, i))->name;
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.base_columns = 1;
    db_scope_enter(p->stmt->db, &scope, name);
    advance(&q);
    from = NULL;
    alias = NULL;
    where = NULL;
    kind = 0;
    ok = take_keyword(&q, "select") && !keyword(&q, "distinct");
    if (ok) take_keyword(&q, "all");
    star = ok && q.token == TK_STAR;
    star_qualifier = NULL;
    if (star) advance(&q);
    else if (ok && q.token == TK_NAME) {
        /* table.* names the one FROM item. */
        look = q;
        advance(&look);
        if (look.token == TK_DOT) {
            advance(&look);
            if (look.token == TK_STAR) {
                star = 1;
                star_qualifier = identifier(&q);
                expect(&q, TK_DOT);
                expect(&q, TK_STAR);
            }
        }
    }
    for (i = 0; ok && !star && i < width && q.status == DB_OK; i++) {
        if (i) {
            if (q.token != TK_COMMA) { ok = 0; break; }
            advance(&q);
        }
        out->columns[i].expr = expression(&q, 0);
        if (q.status != DB_OK) break;
        if (take_keyword(&q, "as") || bare_alias(&q)) identifier(&q);
    }
    if (ok && q.status == DB_OK) ok = take_keyword(&q, "from");
    if (ok && q.status == DB_OK) {
        info = INFO_NONE;
        key = relation_name(&q, &info);
        found = q.status == DB_OK && !info && key ? (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key) : NULL;
        from = found ? *found : NULL;
        ok = from && !from->sequence && !db_is_function(from) && !db_is_trigger(from) && !db_is_domain(from) &&
             !db_is_assertion(from) && !db_is_schema(from) && !db_is_module(from) &&
             !db_transition_table(p->stmt->db, key);
        if (ok) alias = table_alias(&q);
        if (ok && !alias) alias = db_bare_name(key);
        if (ok && star_qualifier && strcmp(star_qualifier, alias)) ok = 0;
        if (ok && !from->view_text) out->base = (char *)key;
    }
    if (ok && q.status == DB_OK && take_keyword(&q, "where")) where = expression(&q, 0);
    if (ok && q.status == DB_OK && take_keyword(&q, "with")) {
        kind = take_keyword(&q, "local") ? 1 : (take_keyword(&q, "cascaded"), 2);
        expect_keyword(&q, "check");
        expect_keyword(&q, "option");
    }
    if (q.status == DB_OK && q.token != TK_END) ok = 0;
    db_scope_leave(p->stmt->db, &scope);
    p->queries = q.queries;
    if (q.status != DB_OK) {
        /* A shape this reading does not follow is not updatable. */
        if (q.status == DB_NOMEM || q.status == DB_LIMIT) p->status = q.status;
        else db_clear_error(p->stmt->db);
        return 0;
    }
    if (!ok) return 0;
    if (from->view_text) {
        depend(p, from);
        if (p->status != DB_OK || !view_shape(p, from->name, from->view_text, &from->columns, &inner, depth + 1))
            return 0;
        out->base = inner.base;
    }
    if (star) {
        /* The columns statements see, in order. */
        size_t k, visible;
        for (k = visible = 0; k < ds_vec_size(&from->columns); k++)
            visible += !db_hidden_column((db_column_t *)ds_vec_at(&from->columns, k));
        if (visible != width) return 0;
        for (i = k = 0; i < width; i++, k++) {
            while (db_hidden_column((db_column_t *)ds_vec_at(&from->columns, k))) k++;
            e = node(&q, OP_COLUMN, 0);
            if (!e) { p->status = q.status; return 0; }
            e->name = ((db_column_t *)ds_vec_at(&from->columns, k))->name;
            out->columns[i].expr = e;
        }
    }
    for (i = 0; i < width; i++)
        if (!rebase(out->columns[i].expr, alias, from->view_text ? &inner : NULL, &from->columns, 0)) return 0;
    if (!rebase(where, alias, from->view_text ? &inner : NULL, &from->columns, 0)) return 0;
    out->where = both_hold(&q, where, inner.where);
    out->kind = kind;
    if (q.status != DB_OK) { p->status = q.status; return 0; }
    /* CASCADED checks every condition below too; LOCAL its own and the
     * checks below; no option only the checks below. */
    out->conds = (db_view_check_t *)db_arena_alloc(p->stmt, (inner.cond_count + 1) * sizeof(*out->conds));
    out->checks = (db_view_check_t *)db_arena_alloc(p->stmt, (inner.cond_count + 1) * sizeof(*out->checks));
    if (!out->conds || !out->checks) { p->status = db_alloc_error(p->stmt->db); return 0; }
    if (inner.cond_count) memcpy(out->conds, inner.conds, inner.cond_count * sizeof(*out->conds));
    out->cond_count = inner.cond_count;
    if (kind == 2) {
        memcpy(out->checks, out->conds, out->cond_count * sizeof(*out->checks));
        out->check_count = out->cond_count;
    } else if (inner.check_count) {
        memcpy(out->checks, inner.checks, inner.check_count * sizeof(*out->checks));
        out->check_count = inner.check_count;
    }
    if (where) {
        out->conds[out->cond_count].view = name;
        out->conds[out->cond_count++].cond = where;
        if (kind) {
            out->checks[out->check_count].view = name;
            out->checks[out->check_count++].cond = where;
        }
    }
    return 1;
}

/* INSERT, UPDATE or DELETE names a view: change its base table instead. */
static void through_view(parser_t *p)
{
    db_table_t **found, *view;
    const char *key;
    view_shape_t shape;
    char message[96];
    db_status_t status;
    int event;
    status = DB_OK;
    key = p->stmt->table_name;
    found = key ? (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key) : NULL;
    if (!found || !(*found)->view_text || db_is_function(*found) || db_is_trigger(*found) ||
        db_is_domain(*found) || db_is_assertion(*found) || db_transition_table(p->stmt->db, key)) return;
    view = *found;
    p->stmt->view_table = view;
    p->stmt->view_name = p->stmt->table_name;
    event = p->stmt->kind == ST_INSERT ? DB_EVENT_INSERT : p->stmt->kind == ST_UPDATE ? DB_EVENT_UPDATE :
            DB_EVENT_DELETE;
    if (p->stmt->db->has_triggers && db_view_instead(p->stmt->db, key, event, &status)) {
        /* The view's triggers do the change, row by row of the view. */
        p->stmt->instead = event;
        if (p->stmt->kind == ST_INSERT) depend(p, view);
        else p->stmt->left_derived = view_source(p, view, (char *)key);
        return;
    }
    if (p->stmt->db->has_triggers && status != DB_OK) { p->status = status; return; }
    depend(p, view);
    if (p->status != DB_OK) return;
    if (!view_shape(p, view->name, view->view_text, &view->columns, &shape, 0)) {
        if (p->status == DB_OK) {
            sprintf(message, "view %.64s is not updatable", key);
            parse_fail(p, DB_CONSTRAINT, message);
        }
        return;
    }
    p->stmt->table_name = shape.base;
    p->stmt->view_columns = shape.columns;
    p->stmt->view_count = ds_vec_size(&view->columns);
    p->stmt->view_where = shape.where;
    p->stmt->view_checks = shape.checks;
    p->stmt->view_check_count = shape.check_count;
}

/* Without a column list, INSERT through a view fills the view's columns. */
static void view_targets(parser_t *p)
{
    db_target_t target;
    size_t i;
    if (!p->stmt->view_columns || ds_vec_size(&p->stmt->targets)) return;
    for (i = 0; i < p->stmt->view_count && p->status == DB_OK; i++) {
        target.offset = p->start;
        target.name = (char *)p->stmt->view_columns[i].name;
        target.column = DB_NONE;
        if (ds_vec_push(&p->stmt->targets, &target) != DS_OK) p->status = db_alloc_error(p->stmt->db);
    }
}

db_status_t db_view_updatable(db_t *db, const db_table_t *view, int *updatable)
{
    parser_t p;
    db_stmt_t *stmt;
    view_shape_t shape;
    db_status_t status;
    status = db_statement_new(db, &stmt);
    if (status != DB_OK) return status;
    memset(&p, 0, sizeof(p));
    p.stmt = stmt;
    *updatable = view_shape(&p, view->name, view->view_text, &view->columns, &shape, 0);
    status = p.status;
    db_finalize(stmt);
    return status;
}

static int pivot_keyword(const parser_t *p);

static int bare_alias(const parser_t *p)
{
    static const char *const reserved[] = {
        "from", "where", "group", "having", "order", "limit", "offset",
        "join", "inner", "semi", "anti", "left", "cross", "on", "right", "full", "outer",
        "natural", "using", "union", "intersect", "except", "window", "fetch", "qualify",
        "returning", "tablesample", "match_recognize", "for"
    };
    size_t i;
    if (p->token != TK_NAME) return 0;
    if (pivot_keyword(p)) return 0;
    if (keyword(p, "lock")) {
        /* MySQL's LOCK IN SHARE MODE ends the query. */
        parser_t next;
        next = *p;
        advance(&next);
        if (keyword(&next, "in")) return 0;
    }
    if (keyword(p, "with")) {
        parser_t next;
        next = *p;
        advance(&next);
        if (keyword(&next, "data") || keyword(&next, "no") || keyword(&next, "check") ||
            keyword(&next, "cascaded") || keyword(&next, "local")) return 0;
    }
    /* START WITH and CONNECT BY of a hierarchical query. */
    if (keyword(p, "start") || keyword(p, "connect")) {
        parser_t next;
        next = *p;
        advance(&next);
        if (keyword(&next, keyword(p, "start") ? "with" : "by")) return 0;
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
    while (arg && arg->next) arg = arg->next;
    tail = arg ? &arg->next : &head;
    for (i = 0; i < ds_vec_size(&d->query->outer_refs); i++) {
        ref = (db_outer_ref_t *)ds_vec_at(&d->query->outer_refs, i);
        column = node(p, OP_COLUMN, ref->offset);
        if (!column) return NULL;
        column->name = db_arena_copy(p->stmt, ref->name, strlen(ref->name));
        column->period_part = ref->period_part;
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

/* A predicate's subquery is read by position: its columns are named 1, 2,
 * ..., so equal names in its select list do not matter. */
static char **positional_names(parser_t *p, size_t count)
{
    char **names, number[24];
    size_t i;
    names = (char **)db_arena_alloc(p->stmt, (count + 1) * sizeof(char *));
    for (i = 0; names && i < count; i++) {
        sprintf(number, "%lu", (unsigned long)i + 1);
        names[i] = db_arena_copy(p->stmt, number, strlen(number));
        if (!names[i]) names = NULL;
    }
    if (!names) p->status = db_alloc_error(p->stmt->db);
    return names;
}

static db_expr_t *subquery(parser_t *p, db_source_kind_t kind, db_expr_t *arg,
                           db_op_t comparison, size_t offset)
{
    db_derived_t *d;
    db_expr_t *expr;
    char *label, **names;
    size_t width, fields, columns;
    if (p->in_conflict) {
        parse_fail(p, DB_SYNTAX, "subqueries in ON CONFLICT actions are unsupported");
        return NULL;
    }
    width = p->pending_row_width;
    p->pending_row_width = 0;
    fields = p->pending_fields;
    p->pending_fields = 0;
    p->correlate = 1;
    d = child_source(p, 0);
    p->correlate = 0;
    if (!d) return NULL;
    d->kind = kind;
    d->comparison = comparison;
    d->row_width = width;
    d->field = fields ? p->pending_field : 0;
    if (kind == SOURCE_EXISTS) {
        d->query->existence_only = 1;
        d->query->batch_capacity = 1;
        p->status = db_make_table(p->stmt->db, "EXISTS", NULL, 0, &d->table);
    } else if (kind == SOURCE_UNIQUE) {
        names = positional_names(p, db_column_count(d->query));
        if (names) p->status = db_derived_schema(d, "UNIQUE", names, db_column_count(d->query));
    } else {
        columns = fields ? fields : width ? width : 1;
        if (db_column_count(d->query) != columns) {
            parse_fail(p, DB_TYPE, fields ? "the subquery and the assigned columns differ in number" :
                       width ? "subquery and row widths differ" : "subquery must return one column");
            return NULL;
        }
        label = kind == SOURCE_SCALAR ? "SCALAR" : kind == SOURCE_ALL ? "ALL" : kind == SOURCE_ARRAY ? "ARRAY" :
                kind == SOURCE_MULTISET ? "MULTISET" : "ANY";
        if (kind == SOURCE_SCALAR) d->query->batch_capacity = 1;
        names = positional_names(p, columns);
        if (names) p->status = db_derived_schema(d, label, names, columns);
    }
    if (p->status != DB_OK) return NULL;
    expr = node(p, OP_SUBQUERY, offset);
    if (!expr) return NULL;
    expr->value.u.query = d;
    expr->left = outer_operands(p, d, arg);
    if (p->status != DB_OK) return NULL;
    expr->index = (arg ? (width ? width : 1) : 0) + d->correlated;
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

static void name_sequence(parser_t *p, char **names, size_t *count)
{
    *count = 0;
    do {
        if (*count && p->token == TK_COMMA) advance(p);
        if (*count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many columns"); return; }
        names[(*count)++] = identifier(p);
    } while (p->status == DB_OK && p->token == TK_COMMA);
}

static void mark_value(parser_t *p, db_value_t *value)
{
    db_expr_t *x;
    x = prefix(p);
    if (!x) return;
    if (x->op != OP_LITERAL || (x->value.type != DB_TEXT && x->value.type != DB_BOOLEAN &&
                                x->value.type != DB_INTEGER)) {
        parse_fail(p, DB_SYNTAX, "a cycle mark value must be a text, boolean or integer literal");
        return;
    }
    *value = x->value;
}

/* SEARCH {DEPTH | BREADTH} FIRST BY cols SET seq and
 * CYCLE cols SET mark [TO value DEFAULT value] USING path. */
static void search_cycle(parser_t *p, search_cycle_parse_t *sc)
{
    memset(sc, 0, sizeof(*sc));
    if (take_keyword(p, "search")) {
        if (take_keyword(p, "depth")) sc->search = 1;
        else { expect_keyword(p, "breadth"); sc->search = 2; }
        expect_keyword(p, "first");
        expect_keyword(p, "by");
        /* Each column may take ASC or DESC and NULLS FIRST or LAST (an
         * extension: ascending with NULLs first otherwise). */
        do {
            int descending, last;
            if (sc->by_count && p->token == TK_COMMA) advance(p);
            if (sc->by_count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many columns"); return; }
            sc->by[sc->by_count] = identifier(p);
            descending = take_keyword(p, "desc");
            if (!descending) take_keyword(p, "asc");
            last = 0;
            if (take_keyword(p, "nulls")) {
                if (take_keyword(p, "last")) last = 1;
                else expect_keyword(p, "first");
            }
            sc->by_flags[sc->by_count++] = (unsigned char)((descending ? DB_SEARCH_DESC : 0) |
                                                           (last ? DB_SEARCH_NULLS_LAST : 0));
        } while (p->status == DB_OK && p->token == TK_COMMA);
        expect_keyword(p, "set");
        sc->seq = identifier(p);
    }
    if (p->status == DB_OK && take_keyword(p, "cycle")) {
        sc->cycle = 1;
        name_sequence(p, sc->cols, &sc->count);
        expect_keyword(p, "set");
        sc->mark = identifier(p);
        if (p->status == DB_OK && take_keyword(p, "to")) {
            mark_value(p, &sc->to);
            expect_keyword(p, "default");
            mark_value(p, &sc->otherwise);
            if (p->status == DB_OK && (sc->to.type != sc->otherwise.type ||
                                       !db_compare_values(&sc->to, &sc->otherwise)))
                parse_fail(p, DB_SYNTAX, "cycle mark values must differ and have one type");
        } else {
            /* SQL:2023 T133: a BOOLEAN mark by default. */
            sc->to.type = sc->otherwise.type = DB_BOOLEAN;
            sc->to.u.basic.integer = 1;
        }
        expect_keyword(p, "using");
        sc->path = identifier(p);
    }
}

static db_expr_t *search_column(parser_t *p, const char *name, int type)
{
    db_expr_t *x, *null;
    if (!p->recursion.alias) {
        /* A first arm, or one that does not read the working table: a root. */
        x = node(p, OP_CAST, p->start);
        null = node(p, OP_LITERAL, p->start);
        if (!x || !null) return NULL;
        null->value.type = DB_NULL;
        x->left = null;
        x->index = 1;
        x->value.type = (db_type_t)type;
        return x;
    }
    x = node(p, OP_COLUMN, p->start);
    if (!x) return NULL;
    x->qualifier = p->recursion.alias;
    x->name = db_arena_copy(p->stmt, name, strlen(name));
    if (!x->name) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    return x;
}

/* Each arm of a body with SEARCH or CYCLE returns its parent's sequence,
 * mark and path after its own columns. */
static void search_projections(parser_t *p)
{
    search_cycle_parse_t *sc;
    db_projection_t projection;
    const char *names[3];
    int types[3];
    size_t i, n;
    sc = p->recursion.sc;
    if (p->stmt->values_query || !ds_vec_size(&p->stmt->projections)) {
        parse_fail(p, DB_SYNTAX, "SEARCH and CYCLE need SELECT arms"); return;
    }
    if (p->recursion.arm_references > 1 || (p->recursion.arm_references && !p->recursion.alias)) {
        parse_fail(p, DB_SYNTAX, "SEARCH and CYCLE need one recursive reference in each arm's FROM"); return;
    }
    n = 0;
    if (sc->search) { names[n] = sc->seq; types[n++] = DB_TEXT; }
    if (sc->cycle) {
        names[n] = sc->mark; types[n++] = sc->to.type;
        names[n] = sc->path; types[n++] = DB_TEXT;
    }
    for (i = 0; i < n && p->status == DB_OK; i++) {
        memset(&projection, 0, sizeof(projection));
        projection.expr = search_column(p, names[i], types[i]);
        projection.name = (char *)names[i];
        projection.named = 1;
        if (projection.expr && ds_vec_push(&p->stmt->projections, &projection) != DS_OK)
            p->status = db_alloc_error(p->stmt->db);
    }
}

/* Positions of the SEARCH BY and CYCLE columns in the query's columns. */
static void bind_search_cycle(parser_t *p, db_derived_t *d, search_cycle_parse_t *sc)
{
    db_search_cycle_t *x;
    size_t width, extra, i, j;
    char **names;
    size_t *out, count;
    x = (db_search_cycle_t *)db_arena_alloc(p->stmt, sizeof(*x));
    if (!x) { p->status = db_alloc_error(p->stmt->db); return; }
    width = ds_vec_size(&d->table->columns);
    extra = (sc->search ? 1 : 0) + (sc->cycle ? 2 : 0);
    x->search = sc->search;
    x->seq = sc->search ? width - extra : DB_NONE;
    x->mark = sc->cycle ? width - 2 : DB_NONE;
    x->path = sc->cycle ? width - 1 : DB_NONE;
    x->cycle_value = sc->to;
    x->default_value = sc->otherwise;
    for (j = 0; j < 2; j++) {
        names = j ? sc->cols : sc->by;
        count = j ? sc->count : sc->by_count;
        out = j ? x->cycle : x->by;
        for (i = 0; i < count; i++) {
            for (out[i] = 0; out[i] < width - extra; out[i]++)
                if (!strcmp(((db_column_t *)ds_vec_at(&d->table->columns, out[i]))->name, names[i])) break;
            if (out[i] == width - extra) {
                parse_fail(p, DB_NOT_FOUND, "unknown SEARCH or CYCLE column"); return;
            }
        }
        if (j) x->cycle_count = count;
        else {
            x->by_count = count;
            memcpy(x->by_flags, sc->by_flags, sizeof(x->by_flags));
        }
    }
    d->search = x;
}

/* WITH names precede the query. A FROM subquery takes its alias after it. */
static db_derived_t *derived_source(parser_t *p, char **alias, int named, int recursive)
{
    db_derived_t *d;
    char *names[DB_MAX_COLUMNS];
    size_t n;
    recursion_t saved;
    search_cycle_parse_t *sc;
    n = 0;
    if (named) {
        n = derived_names(p, names);
        expect_keyword(p, "as");
        /* PostgreSQL's [NOT] MATERIALIZED: a WITH query is read once either way. */
        if (keyword(p, "not") && followed_by(p, TK_END, "materialized")) advance(p);
        take_keyword(p, "materialized");
    }
    if (p->status != DB_OK) return NULL;
    expect(p, TK_LPAREN);
    saved = p->recursion;
    sc = NULL;
    if (recursive) {
        parser_t look;
        size_t depth;
        /* SEARCH and CYCLE follow the body but change how its arms read. */
        look = *p;
        for (depth = 0; look.status == DB_OK && look.token != TK_END; advance(&look)) {
            if (look.token == TK_LPAREN) depth++;
            else if (look.token == TK_RPAREN && !depth--) break;
        }
        if (look.status == DB_OK && look.token == TK_RPAREN) {
            advance(&look);
            if (keyword(&look, "search") || keyword(&look, "cycle")) {
                sc = (search_cycle_parse_t *)db_arena_alloc(p->stmt, sizeof(*sc));
                if (!sc) { p->status = db_alloc_error(p->stmt->db); return NULL; }
                search_cycle(&look, sc);
                if (look.status != DB_OK) { p->status = look.status; return NULL; }
            }
        }
        memset(&p->recursion, 0, sizeof(p->recursion));
        p->recursion.pending = 1;
        p->recursion.name = *alias;
        p->recursion.names = names;
        p->recursion.count = n;
        p->recursion.sc = sc;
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
    if (sc && d && p->status == DB_OK) {
        search_cycle_parse_t skipped;
        if (!d->recursive) parse_fail(p, DB_SYNTAX, "SEARCH and CYCLE need a recursive query");
        else bind_search_cycle(p, d, sc);
        if (p->status == DB_OK) search_cycle(p, &skipped);
    }
    p->recursion = saved;
    if (!d) return NULL;
    if (!named) {
        *alias = table_alias(p);
        /* The input of PIVOT or UNPIVOT needs no name. */
        if (!*alias && p->status == DB_OK && pivot_keyword(p)) *alias = db_arena_copy(p->stmt, "subquery", 8);
        if (!*alias && p->status == DB_OK && pivot_keyword(p)) { p->status = db_alloc_error(p->stmt->db); return NULL; }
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

/* {OLD | NEW | FINAL} TABLE (data change): a data change delta table. */
static int delta_follows(const parser_t *p)
{
    parser_t look;
    if (!keyword(p, "old") && !keyword(p, "new") && !keyword(p, "final")) return 0;
    look = *p;
    advance(&look);
    return take_keyword(&look, "table");
}

/* The data change (INSERT, UPDATE, DELETE or MERGE) is a statement of its
 * own that returns every column of the rows it changes: as they were
 * before it for OLD TABLE, as it left them for NEW and FINAL TABLE. It runs
 * when the enclosing query does, and its rows form a derived table. */
static db_derived_t *delta_source(parser_t *p, char **alias)
{
    db_derived_t *d, **tail;
    db_stmt_t *outer;
    db_projection_t projection;
    char *names[DB_MAX_COLUMNS];
    size_t n;
    int which, kind;
    which = keyword(p, "old") ? DELTA_OLD : keyword(p, "new") ? DELTA_NEW : DELTA_FINAL;
    advance(p);
    expect_keyword(p, "table");
    expect(p, TK_LPAREN);
    if (p->status != DB_OK) return NULL;
    if (p->in_function) { parse_fail(p, DB_TYPE, "a function cannot modify SQL data"); return NULL; }
    if (p->query_depth) {
        parse_fail(p, DB_SYNTAX, "a delta table must be in the FROM clause of the outermost query");
        return NULL;
    }
    if (++p->queries > 64) { parse_fail(p, DB_LIMIT, "too many nested queries"); return NULL; }
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    if (!d) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    outer = p->stmt;
    p->status = db_statement_new(outer->db, &d->query);
    if (p->status != DB_OK) return NULL;
    p->query_depth++;
    p->stmt = d->query;
    if (take_keyword(p, "insert")) {
        insert_rows(p);
        conflict_clause(p);
    } else if (take_keyword(p, "update")) modify_rows(p, ST_UPDATE);
    else if (take_keyword(p, "delete")) modify_rows(p, ST_DELETE);
    else if (take_keyword(p, "merge")) merge_statement(p);
    else parse_fail(p, DB_SYNTAX, "expected INSERT, UPDATE, DELETE or MERGE");
    kind = p->stmt->kind;
    if (p->status == DB_OK && (which == DELTA_OLD ? kind == ST_INSERT : kind == ST_DELETE))
        parse_fail(p, DB_SYNTAX, which == DELTA_OLD ? "OLD TABLE needs UPDATE or DELETE" :
                   "NEW and FINAL TABLE need INSERT or UPDATE");
    if (p->status == DB_OK && p->stmt->instead)
        parse_fail(p, DB_TYPE, "a delta table cannot change a view through INSTEAD OF triggers");
    if (p->status == DB_OK) {
        memset(&projection, 0, sizeof(projection));
        projection.expr = node(p, OP_STAR, p->start);
        projection.name = "*";
        p->stmt->star = 1;
        p->stmt->returning = 1;
        p->stmt->delta = which;
        if (projection.expr && ds_vec_push(&p->stmt->projections, &projection) != DS_OK)
            p->status = db_alloc_error(p->stmt->db);
    }
    if (p->status == DB_OK) p->status = db_compile(p->stmt);
    p->stmt = outer;
    p->query_depth--;
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return NULL;
    d->parameters = db_parameter_count(d->query);
    if (d->query->uses_clock) p->stmt->uses_clock = 1;
    p->stmt->has_delta = 1;
    /* Without a correlation name the rows are named by the changed table. */
    *alias = table_alias(p);
    if (!*alias) *alias = d->query->table_name ? d->query->table_name : "delta";
    n = derived_names(p, names);
    if (p->status == DB_OK) p->status = db_derived_schema(d, *alias, names, n);
    return p->status == DB_OK ? d : NULL;
}

/* A view reads like a derived table: its stored query is parsed as a
 * child of this statement, in the catalog's scope rather than the reader's
 * WITH scope, and its columns keep the names and types it was created with. */
static db_derived_t *view_source(parser_t *p, db_table_t *view, char *name)
{
    parser_t q;
    db_derived_t *d, **tail;
    db_column_t *column;
    db_scope_t scope;
    char *names[DB_MAX_COLUMNS];
    size_t i, n;
    depend(p, view);
    if (p->status != DB_OK) return NULL;
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    if (!d) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = view->view_text;
    q.size = strlen(view->view_text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.replacing = p->replacing;
    q.in_function = p->in_function;
    q.closed = 1;
    db_scope_enter(p->stmt->db, &scope, view->name);
    advance(&q);
    nested_query(&q, &d->query, 0);
    if (q.status == DB_OK && take_keyword(&q, "with")) {
        if (!take_keyword(&q, "cascaded")) take_keyword(&q, "local");
        expect_keyword(&q, "check");
        expect_keyword(&q, "option");
    }
    if (q.status == DB_OK && q.token != TK_END)
        q.status = db_fail(p->stmt->db, DB_CORRUPT, 0, "invalid stored view query");
    db_scope_leave(p->stmt->db, &scope);
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) return NULL;
    d->parameters = 0;
    n = ds_vec_size(&view->columns);
    if (db_column_count(d->query) != n) {
        parse_fail(p, DB_TYPE, "view query no longer matches its columns"); return NULL;
    }
    for (i = 0; i < n; i++) names[i] = ((db_column_t *)ds_vec_at(&view->columns, i))->name;
    p->status = db_derived_schema(d, name, names, n);
    for (i = 0; p->status == DB_OK && i < n; i++) {
        column = (db_column_t *)ds_vec_at(&d->table->columns, i);
        if (column->type != ((db_column_t *)ds_vec_at(&view->columns, i))->type &&
            column->type != DB_NULL)
            p->status = db_fail(p->stmt->db, DB_TYPE, 0, "view query no longer matches its column types");
    }
    if (d->query->uses_clock) p->stmt->uses_clock = 1;
    d->view_key = db_arena_copy(p->stmt, view->name, strlen(view->name));
    if (!d->view_key) p->status = db_alloc_error(p->stmt->db);
    return p->status == DB_OK ? d : NULL;
}

/* PostgreSQL's sequence read as a relation: its one row, last_value,
 * log_cnt and is_called, from pg_sequences as the statement runs. */
static db_derived_t *sequence_source(parser_t *p, char *name)
{
    parser_t q;
    db_derived_t *d, **tail;
    text_buffer_t b;
    size_t schema;
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    if (!d) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    schema = db_schema_length(name);
    text_put(&b, "SELECT CASE WHEN last_value IS NULL THEN start_value ELSE last_value END AS last_value, "
             "CAST(0 AS BIGINT) AS log_cnt, last_value IS NOT NULL AS is_called FROM pg_catalog.pg_sequences "
             "WHERE schemaname = '");
    if (schema) {
        size_t i;
        for (i = 0; i < schema; i++) text_add(&b, name[i] == '\'' ? "''" : name + i, name[i] == '\'' ? 2 : 1);
    } else text_put(&b, "public");
    text_put(&b, "' AND sequencename = '");
    {
        const char *bare;
        bare = db_bare_name(name);
        for (; *bare; bare++) text_add(&b, *bare == '\'' ? "''" : bare, *bare == '\'' ? 2 : 1);
    }
    text_put(&b, "'");
    if (b.failed) { db_free(p->stmt->db, b.data); p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(d, 0, sizeof(*d));
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = db_arena_copy(p->stmt, b.data, b.size);
    db_free(p->stmt->db, b.data);
    if (!q.sql) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    q.size = strlen(q.sql);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.in_function = p->in_function;
    q.closed = 1;
    advance(&q);
    nested_query(&q, &d->query, 0);
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) return NULL;
    d->parameters = 0;
    p->status = db_derived_schema(d, name, NULL, 0);
    return p->status == DB_OK ? d : NULL;
}

/* Oracle's and MySQL's DUAL, when no table has the name: one row, its
 * column DUMMY 'X'. */
static db_derived_t *dual_source(parser_t *p, char *name)
{
    static const char text[] = "SELECT CAST('X' AS VARCHAR(1)) AS dummy";
    parser_t q;
    db_derived_t *d, **tail;
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    if (!d) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = sizeof(text) - 1;
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.in_function = p->in_function;
    q.closed = 1;
    advance(&q);
    nested_query(&q, &d->query, 0);
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) return NULL;
    d->parameters = 0;
    p->status = db_derived_schema(d, name, NULL, 0);
    return p->status == DB_OK ? d : NULL;
}

/* A table limited by row security: read a derived filtered scan. The
 * compiler can supply an exact projection for generated graph scans;
 * other reads still use SELECT *. Policy predicates and their grants
 * are compiled as before. Return NULL if the table is not limited. */
static db_derived_t *policy_source(parser_t *p, char *name, const graph_scan_t *scan)
{
    parser_t q;
    db_derived_t *d, **tail;
    db_sql_text_t b;
    db_t *db;
    char *visible, *accepted, *text;
    size_t i;
    db = p->stmt->db;
    p->status = db_rls_conditions(db, name, DB_RLS_SELECT, &visible, &accepted);
    db_free(db, accepted);
    if (p->status != DB_OK || !visible) return NULL;
    if (db->rls_depth >= 8) {
        db_free(db, visible);
        p->status = db_fail_state(db, "42P17", DB_STATE, p->start, "infinite recursion in row security policies");
        return NULL;
    }
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT ");
    if (scan) {
        for (i = 0; i < scan->count; i++) {
            if (i) db_sql_put(&b, ", ");
            db_sql_quoted(&b, scan->columns[i], '"');
        }
        db_sql_put(&b, " FROM \"public\".");
        db_sql_quoted(&b, name, '"');
    } else {
        db_sql_put(&b, "* FROM ");
        db_sql_qualified(&b, name);
    }
    db_sql_put(&b, " WHERE ");
    db_sql_put(&b, visible);
    db_free(db, visible);
    text = b.failed ? NULL : db_arena_copy(p->stmt, b.data, b.size);
    db_free(db, b.data);
    d = text ? (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d)) : NULL;
    if (!d) { p->status = db_alloc_error(db); return NULL; }
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.in_function = p->in_function;
    q.closed = 1;
    q.rls_skip = name;
    db->rls_depth++;
    advance(&q);
    nested_query(&q, &d->query, 0);
    db->rls_depth--;
    if (q.status == DB_OK && q.token != TK_END)
        q.status = db_fail(db, DB_SYNTAX, 0, "invalid row security policy");
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) return NULL;
    d->parameters = 0;
    p->status = db_derived_schema(d, name, NULL, 0);
    return p->status == DB_OK ? d : NULL;
}

static db_derived_t *foreign_source(parser_t *p, char *name);

static char *read_relation(parser_t *p, db_info_kind_t *info, db_derived_t **source)
{
    char *name;
    db_derived_t *d;
    db_table_t **found;
    const char *key;
    const graph_scan_t *scan;
    size_t i, start;
    int qualified;
    start = p->start;
    name = qualified_name(p, info, &qualified);
    if (p->status != DB_OK || (info && *info)) return name;
    for (d = p->scope; d && !qualified; d = d->outer) {
        if (!strcmp(name, d->table->name)) {
            *source = d;
            if (d == p->recursion.cte) {
                p->recursion.references++;
                p->recursion.arm_references++;
            }
            return name;
        }
    }
    if (!qualified && db_transition_table(p->stmt->db, name)) return name;
    if (!qualified) name = resolve_name(p, name);
    if (p->status != DB_OK) return name;
    key = name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (found && (*found)->view_text && p->replacing && !strcmp(name, p->replacing)) {
        parse_fail(p, DB_CONSTRAINT, "a view definition cannot refer to the view it replaces");
        return name;
    }
    if (found && (db_is_function(*found) || db_is_trigger(*found) || db_is_domain(*found) ||
                  db_is_assertion(*found) || db_is_schema(*found) || db_is_module(*found))) {
        parse_fail(p, DB_TYPE, db_is_trigger(*found) ? "a trigger is not a table" :
                   db_is_domain(*found) ? "a domain is not a table" :
                   db_is_schema(*found) ? "a schema is not a table" :
                   db_is_module(*found) ? "a module is not a table" :
                   db_is_assertion(*found) ? "an assertion is not a table" : "a function is not a table");
        return name;
    }
    if (found && (*found)->view_text) *source = view_source(p, *found, name);
    else if (((found && (*found)->sequence) || (!found && db_identity_sequence(p->stmt->db, name))) &&
             p->stmt->kind == ST_SELECT)
        *source = sequence_source(p, name);
    else if (!found && !qualified && !strcmp(name, "dual")) *source = dual_source(p, name);
    else if (found && !(*found)->info && db_foreign_present(p->stmt->db) &&
             (!p->rls_skip || strcmp(p->rls_skip, name)) && db_is_foreign_table(p->stmt->db, name)) {
        /* A foreign table reads its file, as the statement runs. */
        p->stmt->db->resolved_names++;
        *source = foreign_source(p, name);
    } else if (found && !(*found)->info && db_rls_present(p->stmt->db)) {
        /* Row security: prepared again when the session or the policies
         * change; read as (SELECT * FROM t WHERE visible) when it limits. */
        p->stmt->db->resolved_names++;
        if (!p->rls_skip || strcmp(p->rls_skip, name)) {
            scan = NULL;
            if (p->graph_scans) for (i = 0; i < p->graph_scan_count; i++)
                if (p->graph_scans[i].start == start) scan = &p->graph_scans[i];
            *source = policy_source(p, name, scan);
        }
    }
    return name;
}

static db_expr_t *outer_operands(parser_t *p, db_derived_t *d, db_expr_t *arg);

/* FROM name [AS] alias (columns) for a table, view or WITH query: read it
 * as the derived table (SELECT * FROM name), so the column names belong to
 * this reference alone. */
static db_derived_t *renamed_relation(parser_t *p, const char *name, db_info_kind_t info, char *alias,
                                      db_derived_t *source)
{
    parser_t q;
    db_derived_t *d, **tail;
    char *names[DB_MAX_COLUMNS], *text, *at;
    const char *c;
    size_t n;
    if (source && source == p->recursion.cte) {
        parse_fail(p, DB_SYNTAX, "a recursive reference takes no column names"); return NULL;
    }
    n = derived_names(p, names);
    if (p->status != DB_OK) return NULL;
    text = (char *)db_arena_alloc(p->stmt, 2 * strlen(name) + 48);
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    if (!text || !d) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    strcpy(text, info ? "SELECT * FROM information_schema.\"" : "SELECT * FROM \"");
    at = text + strlen(text);
    for (c = name; *c; c++) {
        *at++ = *c;
        if (*c == '"') *at++ = '"';
    }
    *at++ = '"';
    *at = '\0';
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.scope = p->scope;
    q.replacing = p->replacing;
    q.in_function = p->in_function;
    advance(&q);
    nested_query(&q, &d->query, 0);
    if (q.status == DB_OK && q.token != TK_END) q.status = db_fail(p->stmt->db, DB_SYNTAX, 0, "invalid relation");
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) return NULL;
    d->parameters = 0;
    if (d->query->uses_clock) p->stmt->uses_clock = 1;
    p->status = db_derived_schema(d, alias, names, n);
    return p->status == DB_OK ? d : NULL;
}

/* UNNEST ( collection, ... ) next. */
static int unnest_follows(const parser_t *p)
{
    parser_t look;
    if (!keyword(p, "unnest")) return 0;
    look = *p;
    advance(&look);
    return look.token == TK_LPAREN;
}

/* Append text, its double quotes doubled when quote is set. */
static char *append_text(char *at, const char *text, size_t size, int quote)
{
    size_t i;
    if (quote) *at++ = '"';
    for (i = 0; i < size; i++) {
        if (quote && text[i] == '"') *at++ = '"';
        *at++ = text[i];
    }
    if (quote) *at++ = '"';
    *at = '\0';
    return at;
}

static char *append_word(char *at, const char *text)
{
    return append_text(at, text, strlen(text), 0);
}

/* Where UNNEST's operands are in the query it is read as, and in the
 * statement's own text. */
typedef struct unnest_map {
    size_t count, start;
    size_t at[DB_MAX_COLUMNS], begin[DB_MAX_COLUMNS], size[DB_MAX_COLUMNS];
} unnest_map_t;

static size_t unnest_offset(const unnest_map_t *m, size_t offset)
{
    size_t i;
    for (i = 0; i < m->count; i++)
        if (offset >= m->at[i] && offset < m->at[i] + m->size[i]) return m->begin[i] + offset - m->at[i];
    return m->start;
}

/* Errors in the rewritten query, and its references to other FROM items or
 * outer queries, point into the operands as the statement wrote them. */
static void unnest_offsets(db_stmt_t *s, const unnest_map_t *m)
{
    db_derived_t *d;
    db_outer_ref_t *ref;
    db_program_t *program;
    db_instruction_t *ins;
    size_t i, j;
    for (i = 0; i < ds_vec_size(&s->outer_refs); i++) {
        ref = (db_outer_ref_t *)ds_vec_at(&s->outer_refs, i);
        ref->offset = unnest_offset(m, ref->offset);
    }
    for (i = 0; i < ds_vec_size(&s->programs); i++) {
        program = *(db_program_t **)ds_vec_at(&s->programs, i);
        for (j = 0; j < ds_vec_size(&program->code); j++) {
            ins = (db_instruction_t *)ds_vec_at(&program->code, j);
            ins->offset = unnest_offset(m, ins->offset);
        }
    }
    for (d = s->sources; d; d = d->next) if (d->query) unnest_offsets(d->query, m);
}

/* UNNEST (c1, ...) [WITH ORDINALITY] [[AS] alias [(names)]] (7.6): the
 * collections' elements side by side, the shorter ones padded with NULLs,
 * then their position. It is read as the derived table
 *   (SELECT (c1)[[n]], ..., n FROM generate_series(1, GREATEST(
 *    COALESCE(CARDINALITY(c1), 0), ..., 0)) AS "unnest positions"(n))
 * which, like LATERAL, may read the FROM items before it. */
/* PostgreSQL's pg_options_to_table(options) as the first FROM item: a
 * row of option_name and option_value for each 'name=value'. */
static db_derived_t *options_source(parser_t *p, char **alias_out)
{
    parser_t q, look;
    text_buffer_t b;
    size_t depth, call_start, call_end, open, n;
    db_derived_t *d;
    char *alias, *names[DB_MAX_COLUMNS];
    look = *p;
    call_start = look.start;
    advance(&look);
    depth = 0;
    do {
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN) depth--;
        advance(&look);
    } while (look.status == DB_OK && depth && look.token != TK_END);
    if (look.status != DB_OK) { p->status = look.status; return NULL; }
    call_end = look.start;
    for (open = call_start; open < call_end && p->sql[open] != '('; open++) {}
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    text_put(&b, "(SELECT CASE WHEN POSITION('=' IN \"dsadb o\".o) > 0 THEN SUBSTRING(\"dsadb o\".o "
             "FROM 1 FOR POSITION('=' IN \"dsadb o\".o) - 1) ELSE \"dsadb o\".o END AS option_name, "
             "CASE WHEN POSITION('=' IN \"dsadb o\".o) > 0 THEN SUBSTRING(\"dsadb o\".o FROM "
             "POSITION('=' IN \"dsadb o\".o) + 1) END AS option_value FROM UNNEST");
    text_add(&b, p->sql + open, call_end - open);
    text_put(&b, " AS \"dsadb o\"(o))");
    while (p->status == DB_OK && p->start < call_end) advance(p);
    if (b.failed) { db_free(p->stmt->db, b.data); p->status = db_alloc_error(p->stmt->db); return NULL; }
    q = *p;
    q.sql = db_arena_copy(p->stmt, b.data, b.size);
    db_free(p->stmt->db, b.data);
    if (!q.sql) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    q.size = strlen(q.sql);
    q.position = 0;
    advance(&q);
    q.correlate = 1;
    expect(&q, TK_LPAREN);
    d = q.status == DB_OK ? child_source(&q, 0) : NULL;
    p->status = q.status;
    p->queries = q.queries;
    if (!d) return NULL;
    alias = table_alias(p);
    n = derived_names(p, names);
    if (p->status != DB_OK) return NULL;
    if (!alias) alias = "pg_options_to_table";
    p->status = db_derived_schema(d, alias, names, n);
    *alias_out = alias;
    return p->status == DB_OK ? d : NULL;
}

static db_derived_t *unnest_source(parser_t *p, char **alias)
{
    size_t begin[DB_MAX_COLUMNS], end[DB_MAX_COLUMNS], n, depth, start, size, i, width;
    char *names[DB_MAX_COLUMNS], *text, *at, label[80];
    unnest_map_t map;
    parser_t q;
    db_derived_t *d;
    int ordinality;
    start = p->start;
    advance(p);
    expect(p, TK_LPAREN);
    n = depth = 0;
    begin[0] = p->start;
    while (p->status == DB_OK && p->token != TK_END) {
        if (p->token == TK_LPAREN || p->token == TK_LBRACKET) depth++;
        else if (depth && (p->token == TK_RPAREN || p->token == TK_RBRACKET)) depth--;
        else if (!depth && (p->token == TK_COMMA || p->token == TK_RPAREN)) {
            if (n == DB_MAX_COLUMNS - 1) { parse_fail(p, DB_LIMIT, "too many UNNEST operands"); return NULL; }
            end[n] = p->start;
            if (end[n] == begin[n]) { parse_fail(p, DB_SYNTAX, "expected an UNNEST operand"); return NULL; }
            n++;
            if (p->token == TK_RPAREN) break;
            advance(p);
            begin[n] = p->start;
            continue;
        }
        advance(p);
    }
    expect(p, TK_RPAREN);
    ordinality = 0;
    if (keyword(p, "with")) {
        parser_t look;
        look = *p;
        advance(&look);
        if (keyword(&look, "ordinality")) { *p = look; advance(p); ordinality = 1; }
    }
    if (p->status != DB_OK) return NULL;
    *alias = table_alias(p);
    width = n + (size_t)ordinality;
    if (p->status == DB_OK && p->token == TK_LPAREN) {
        if (derived_names(p, names) != width) {
            if (p->status == DB_OK) parse_fail(p, DB_SYNTAX, "UNNEST names differ in number from its columns");
            return NULL;
        }
    } else {
        for (i = 0; i < width; i++) {
            if (i == n) strcpy(label, "ordinality");
            else if (n == 1) strcpy(label, "unnest");
            else sprintf(label, "unnest%lu", (unsigned long)(i + 1));
            names[i] = db_arena_copy(p->stmt, label, strlen(label));
            if (!names[i]) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        }
    }
    if (!*alias) *alias = db_arena_copy(p->stmt, "unnest", 6);
    if (p->status != DB_OK || !*alias) {
        if (p->status == DB_OK) p->status = db_alloc_error(p->stmt->db);
        return NULL;
    }
    /* Each operand is evaluated once, in a one-row derived table that the
     * positions read laterally. */
    size = 400 + 2 * strlen(*alias);
    for (i = 0; i < n; i++) size += (end[i] - begin[i]) + 120;
    for (i = 0; i < width; i++) size += 2 * strlen(names[i]) + 4;
    text = (char *)db_arena_alloc(p->stmt, size);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    at = append_word(text, "(SELECT ");
    for (i = 0; i < n; i++) {
        sprintf(label, "%s(\"unnest value %lu\")", i ? ", " : "", (unsigned long)(i + 1));
        at = append_word(at, label);
        at = append_word(at, "[[\"unnest position\"]]");
    }
    if (ordinality) at = append_word(at, ", \"unnest position\"");
    at = append_word(at, " FROM (SELECT ");
    map.count = n;
    map.start = start;
    for (i = 0; i < n; i++) {
        at = append_word(at, i ? ", (" : "(");
        map.at[i] = (size_t)(at - text);
        map.begin[i] = begin[i];
        map.size[i] = end[i] - begin[i];
        at = append_text(at, p->sql + begin[i], end[i] - begin[i], 0);
        sprintf(label, ") AS \"unnest value %lu\"", (unsigned long)(i + 1));
        at = append_word(at, label);
    }
    at = append_word(at, ") AS \"unnest values\", LATERAL (SELECT \"unnest position\" FROM "
                         "generate_series(1, GREATEST(");
    for (i = 0; i < n; i++) {
        sprintf(label, "COALESCE(CARDINALITY(\"unnest value %lu\"), 0), ", (unsigned long)(i + 1));
        at = append_word(at, label);
    }
    at = append_word(at, "0)) AS \"unnest series\"(\"unnest position\")) AS \"unnest positions\") AS ");
    at = append_text(at, *alias, strlen(*alias), 1);
    at = append_word(at, " (");
    for (i = 0; i < width; i++) {
        if (i) at = append_word(at, ", ");
        at = append_text(at, names[i], strlen(names[i]), 1);
    }
    append_word(at, ")");
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.scope = p->scope;
    q.replacing = p->replacing;
    q.in_function = p->in_function;
    q.correlate = p->correlate;
    q.unnesting = 1;
    advance(&q);
    d = derived_source(&q, alias, 0, 0);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "invalid UNNEST");
    p->queries = q.queries;
    if (q.status != DB_OK) {
        p->stmt->db->error.offset = unnest_offset(&map, p->stmt->db->error.offset);
        p->status = q.status;
        return NULL;
    }
    unnest_offsets(d->query, &map);
    return d;
}

static char *graph_public_name(parser_t *p, int relation);

static int graph_table_follows(const parser_t *p)
{
    return keyword(p, "graph_table") && followed_by(p, TK_LPAREN, NULL);
}

/* dsadb_graph_reach(lo, hi, unbounded, (starts), (edges), (vertices)): MATCH ANY's
 * native search, only in the SQL GRAPH_TABLE generates. */
static int reach_follows(const parser_t *p)
{
    return p->graph_scans && keyword(p, "dsadb_graph_reach") && followed_by(p, TK_LPAREN, NULL);
}

static db_derived_t *reach_source(parser_t *p, char **alias)
{
    static char gs[] = "gs", gt[] = "gt";
    db_derived_t *starts, *edges, *vertices;
    db_reach_t *r;
    char *names[2];
    size_t i;
    r = (db_reach_t *)db_arena_alloc(p->stmt, sizeof(*r));
    if (!r) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(r, 0, sizeof(*r));
    advance(p);
    expect(p, TK_LPAREN);
    for (i = 0; i < 3 && p->status == DB_OK; i++) {
        if (p->token != TK_NUMBER) { parse_fail(p, DB_SYNTAX, "expected a number"); return NULL; }
        if (i == 0) r->lo = (size_t)p->number;
        else if (i == 1) r->hi = (size_t)p->number;
        else r->unbounded = p->number != 0;
        advance(p);
        expect(p, TK_COMMA);
    }
    expect(p, TK_LPAREN);
    starts = child_source(p, 0);
    expect(p, TK_COMMA);
    expect(p, TK_LPAREN);
    edges = child_source(p, 0);
    expect(p, TK_COMMA);
    expect(p, TK_LPAREN);
    vertices = child_source(p, 0);
    expect(p, TK_RPAREN);
    if (p->status != DB_OK || !starts || !edges || !vertices) return NULL;
    *alias = table_alias(p);
    if (p->status != DB_OK) return NULL;
    if (!*alias) *alias = "gp";
    names[0] = gs;
    names[1] = gt;
    p->status = db_derived_schema(edges, "graph_edges", names, 2);
    if (p->status == DB_OK) p->status = db_derived_schema(vertices, "graph_vertices", names, 2);
    if (p->status == DB_OK) p->status = db_derived_schema(starts, *alias, names, 2);
    if (p->status != DB_OK) return NULL;
    r->edges = edges;
    r->vertices = vertices;
    starts->reach = r;
    return starts;
}

static void graph_pattern_item(parser_t *p, enum token_kind open, enum token_kind close,
                               char **variable, const char **label)
{
    expect(p, open);
    *variable = identifier(p);
    expect_keyword(p, "is");
    *label = identifier(p);
    expect(p, close);
}

static void graph_match_key(db_sql_text_t *b, const char *alias, const char *field)
{
    db_sql_put(b, alias);
    db_sql_put(b, ".");
    db_sql_quoted(b, field, '"');
}

static void graph_scan_add(parser_t *p, graph_scan_t *scan, const char *column)
{
    size_t i;
    for (i = 0; i < scan->count; i++) if (!strcmp(scan->columns[i], column)) return;
    if (scan->count < sizeof(scan->columns) / sizeof(*scan->columns)) scan->columns[scan->count++] = column;
    else parse_fail(p, DB_LIMIT, "too many graph scan columns");
}

static void graph_match_from(db_sql_text_t *b, graph_scan_t *scan, const char *table, const char *alias)
{
    scan->start = b->size;
    db_sql_put(b, "\"public\".");
    db_sql_quoted(b, table, '"');
    db_sql_put(b, " AS ");
    db_sql_put(b, alias);
}

/* Whether an earlier projected edge column names the same column. */
static int graph_column_before(const unsigned char *slots, const char *const *columns, size_t i)
{
    size_t j;
    for (j = 0; j < i; j++) if (slots[j] == 1 && !strcmp(columns[j], columns[i])) return 1;
    return 0;
}

/* An edge table in a generated pattern. Read both ways for an edge
 * pattern without direction between vertices of one table: a derived
 * table of the rows forward and then backward, with the source and
 * destination columns swapped, under the same column names, so every
 * join reads it as a directed table. A loop is the same edge both ways,
 * so only its forward row counts. Each read of the table is a scan of
 * its own, restricted like the others to the graph's columns. */
static void graph_edge_from(db_sql_text_t *b, parser_t *p, graph_scan_t *scans, size_t *k,
                            const db_named_graph_edge_t *edge, const char *alias, int both,
                            size_t n, const unsigned char *slots, const char *const *columns)
{
    graph_scan_t *scan;
    size_t i, arm;
    for (arm = 0; arm < (both ? 2u : 1u); arm++) {
        scan = &scans[(*k)++];
        graph_scan_add(p, scan, edge->edge_id);
        graph_scan_add(p, scan, edge->edge_src);
        graph_scan_add(p, scan, edge->edge_dst);
        for (i = 0; i < n; i++) if (slots[i] == 1) graph_scan_add(p, scan, columns[i]);
        if (!both) {
            graph_match_from(b, scan, edge->edge_table, alias);
            return;
        }
        db_sql_put(b, arm ? " UNION ALL SELECT " : "(SELECT ");
        graph_match_key(b, "graph_edge", edge->edge_id);
        db_sql_put(b, ", ");
        graph_match_key(b, "graph_edge", arm ? edge->edge_dst : edge->edge_src);
        db_sql_put(b, " AS ");
        db_sql_quoted(b, edge->edge_src, '"');
        db_sql_put(b, ", ");
        graph_match_key(b, "graph_edge", arm ? edge->edge_src : edge->edge_dst);
        db_sql_put(b, " AS ");
        db_sql_quoted(b, edge->edge_dst, '"');
        for (i = 0; i < n; i++)
            if (slots[i] == 1 && strcmp(columns[i], edge->edge_id) && strcmp(columns[i], edge->edge_src) &&
                strcmp(columns[i], edge->edge_dst) && !graph_column_before(slots, columns, i)) {
                db_sql_put(b, ", ");
                graph_match_key(b, "graph_edge", columns[i]);
            }
        db_sql_put(b, " FROM ");
        graph_match_from(b, scan, edge->edge_table, "graph_edge");
        if (arm) {
            db_sql_put(b, " WHERE ");
            graph_match_key(b, "graph_edge", edge->edge_src);
            db_sql_put(b, " <> ");
            graph_match_key(b, "graph_edge", edge->edge_dst);
        }
    }
    db_sql_put(b, ") AS ");
    db_sql_put(b, alias);
}

/* (v IS label WHERE v.field = value): a vertex filter on the vertex key
 * or a declared property, value a literal or a parameter, kept as its
 * source text so a ? keeps its place among the statement's parameters. */
typedef struct graph_filter {
    char *field;
    char *value;
    const char *column; /* the bound column */
} graph_filter_t;

static void graph_vertex_item(parser_t *p, char **variable, const char **label, graph_filter_t *filter)
{
    char *name;
    size_t begin, end;
    filter->field = filter->value = NULL;
    filter->column = NULL;
    expect(p, TK_LPAREN);
    *variable = identifier(p);
    expect_keyword(p, "is");
    *label = identifier(p);
    if (p->status == DB_OK && keyword(p, "where")) {
        advance(p);
        name = identifier(p);
        if (p->status == DB_OK && strcmp(name, *variable)) {
            p->status = db_fail_state(p->stmt->db, "42703", DB_NOT_FOUND, p->start,
                                      "a vertex filter may name only its own vertex");
            return;
        }
        expect(p, TK_DOT);
        filter->field = identifier(p);
        expect(p, TK_EQ);
        if (p->status != DB_OK) return;
        begin = p->start;
        if (p->token == TK_MINUS) advance(p);
        if (p->status == DB_OK && p->token != TK_NUMBER && p->token != TK_WIDE && p->token != TK_DECIMAL &&
            p->token != TK_FLOAT && p->token != TK_STRING && p->token != TK_PARAMETER) {
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start,
                                      "a vertex filter compares its key with a literal or a parameter");
            return;
        }
        end = p->position;
        filter->value = (char *)db_arena_alloc(p->stmt, end - begin + 1);
        if (!filter->value) { p->status = db_alloc_error(p->stmt->db); return; }
        memcpy(filter->value, p->sql + begin, end - begin);
        filter->value[end - begin] = '\0';
        advance(p);
    }
    expect(p, TK_RPAREN);
}

/* Most edges a quantified pattern's path may have: {m,n} needs n <= this.
 * MATCH ANY counts pairs, not paths, and allows far longer bounds. */
#define GRAPH_HOP_LIMIT 8
#define GRAPH_REACH_LIMIT 65535

static db_status_t graph_reach_sql(db_sql_text_t *b, parser_t *p, graph_scan_t *scans, size_t *k,
                                   const db_named_graph_edge_t *edge, size_t lo, size_t hi, int unbounded,
                                   size_t n, const unsigned char *slots, const char *const *columns,
                                   char *const *names, const char *const *keys, const graph_filter_t *filters,
                                   int both);

/* Whether table.column holds integers (INTEGER or BIGINT). */
static int graph_integer_column(parser_t *p, const char *table, const char *column)
{
    db_table_t **found;
    const db_column_t *c;
    const char *key;
    size_t i;
    key = table;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || !*found) return 0;
    for (i = 0; i < ds_vec_size(&(*found)->columns); i++) {
        c = (const db_column_t *)ds_vec_at(&(*found)->columns, i);
        if (!strcmp(c->name, column)) return c->type == DB_INTEGER || c->type == DB_BIGINT;
    }
    return 0;
}

/* MATCH ANY over integer keys, natively (graph_reach.c): the starts and
 * every edge to a readable vertex are read once through the caller's
 * privileges and policies, then searched over a compressed sparse row. */
static void graph_reach_native(db_sql_text_t *b, parser_t *p, graph_scan_t *scans, size_t *k,
                               const db_named_graph_edge_t *edge, size_t lo, size_t hi, int unbounded,
                               const char *const *keys, const graph_filter_t *filters, int both,
                               const unsigned char *slots, const char *const *columns)
{
    char number[96];
    graph_scan_t *scan;
    sprintf(number, "dsadb_graph_reach(%lu, %lu, %d, (SELECT ", (unsigned long)lo, (unsigned long)hi, unbounded);
    db_sql_put(b, number);
    graph_match_key(b, "gv0", edge->src_id);
    db_sql_put(b, " AS gs, ");
    graph_match_key(b, "gv0", edge->src_id);
    db_sql_put(b, " AS gt FROM ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, keys[0]);
    if (filters[0].field) graph_scan_add(p, scan, filters[0].column);
    graph_match_from(b, scan, edge->src_table, "gv0");
    if (filters[0].field) {
        db_sql_put(b, " WHERE ");
        graph_match_key(b, "gv0", filters[0].column);
        db_sql_put(b, " = ");
        db_sql_put(b, filters[0].value);
    }
    db_sql_put(b, "), (SELECT ");
    graph_match_key(b, "ge1", edge->edge_src);
    db_sql_put(b, " AS gs, ");
    graph_match_key(b, "ge1", edge->edge_dst);
    db_sql_put(b, " AS gt FROM ");
    graph_edge_from(b, p, scans, k, edge, "ge1", both, 0, slots, columns);
    db_sql_put(b, "), (SELECT ");
    graph_match_key(b, "gm1", edge->dst_id);
    db_sql_put(b, " AS gs, ");
    graph_match_key(b, "gm1", edge->dst_id);
    db_sql_put(b, " AS gt FROM ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, keys[2]);
    graph_match_from(b, scan, edge->dst_table, "gm1");
    db_sql_put(b, ")) AS gp");
}

/* MATCH ANY: a breadth-first search as a recursive query over keys.
 * Each state is (start, vertex, length); UNION keeps one of each, so the
 * search ends on cycles. Lengths are capped at hi, or for {m,} at m, the
 * only length the answer still distinguishes. Every vertex and edge is
 * read through the caller's privileges and policies, as in a chain. */
static db_status_t graph_reach_sql(db_sql_text_t *b, parser_t *p, graph_scan_t *scans, size_t *k,
                                   const db_named_graph_edge_t *edge, size_t lo, size_t hi, int unbounded,
                                   size_t n, const unsigned char *slots, const char *const *columns,
                                   char *const *names, const char *const *keys, const graph_filter_t *filters,
                                   int both)
{
    char number[32];
    size_t i, cap;
    graph_scan_t *scan;
    int native;
    cap = unbounded ? lo : hi;
    native = DSADB_HAS_NATIVE_GRAPH && p->stmt->db->settings[DB_SETTING_NATIVE_GRAPH_SEARCH] &&
             graph_integer_column(p, edge->src_table, edge->src_id) &&
             graph_integer_column(p, edge->dst_table, edge->dst_id) &&
             graph_integer_column(p, edge->edge_table, edge->edge_src) &&
             graph_integer_column(p, edge->edge_table, edge->edge_dst);
    if (native) {
        db_sql_put(b, "(SELECT ");
        for (i = 0; i < n; i++) {
            if (i) db_sql_put(b, ", ");
            graph_match_key(b, slots[i] ? "gv1" : "gv0", columns[i]);
            db_sql_put(b, " AS ");
            db_sql_quoted(b, names[i], '"');
        }
        db_sql_put(b, " FROM ");
        graph_reach_native(b, p, scans, k, edge, lo, hi, unbounded, keys, filters, both, slots, columns);
        goto ends;
    }
    db_sql_put(b, "(WITH RECURSIVE graph_reach(gs, gt, gd) AS (SELECT ");
    graph_match_key(b, "gv0", edge->src_id);
    db_sql_put(b, ", ");
    graph_match_key(b, "gv1", edge->dst_id);
    db_sql_put(b, ", 1 FROM ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, keys[0]);
    if (filters[0].field) graph_scan_add(p, scan, filters[0].column);
    graph_match_from(b, scan, edge->src_table, "gv0");
    db_sql_put(b, " JOIN ");
    graph_edge_from(b, p, scans, k, edge, "ge1", both, 0, slots, columns);
    db_sql_put(b, " ON ");
    graph_match_key(b, "gv0", edge->src_id);
    db_sql_put(b, " = ");
    graph_match_key(b, "ge1", edge->edge_src);
    db_sql_put(b, " JOIN ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, keys[2]);
    graph_match_from(b, scan, edge->dst_table, "gv1");
    db_sql_put(b, " ON ");
    graph_match_key(b, "ge1", edge->edge_dst);
    db_sql_put(b, " = ");
    graph_match_key(b, "gv1", edge->dst_id);
    if (filters[0].field) {
        /* A search from given starts: the other states never exist. */
        db_sql_put(b, " WHERE ");
        graph_match_key(b, "gv0", filters[0].column);
        db_sql_put(b, " = ");
        db_sql_put(b, filters[0].value);
    }
    if (unbounded || hi > 1) {
        sprintf(number, "%lu", (unsigned long)cap);
        db_sql_put(b, " UNION SELECT graph_reach.gs, ");
        graph_match_key(b, "gm1", edge->dst_id);
        db_sql_put(b, ", CASE WHEN graph_reach.gd < ");
        db_sql_put(b, number);
        db_sql_put(b, " THEN graph_reach.gd + 1 ELSE ");
        db_sql_put(b, number);
        db_sql_put(b, " END FROM graph_reach JOIN ");
        graph_edge_from(b, p, scans, k, edge, "ge1", both, 0, slots, columns);
        db_sql_put(b, " ON graph_reach.gt = ");
        graph_match_key(b, "ge1", edge->edge_src);
        db_sql_put(b, " JOIN ");
        scan = &scans[(*k)++];
        graph_scan_add(p, scan, keys[2]);
        graph_match_from(b, scan, edge->dst_table, "gm1");
        db_sql_put(b, " ON ");
        graph_match_key(b, "ge1", edge->edge_dst);
        db_sql_put(b, " = ");
        graph_match_key(b, "gm1", edge->dst_id);
        if (!unbounded) {
            db_sql_put(b, " WHERE graph_reach.gd < ");
            db_sql_put(b, number);
        }
    }
    sprintf(number, "%lu", (unsigned long)lo);
    db_sql_put(b, ") SELECT ");
    for (i = 0; i < n; i++) {
        if (i) db_sql_put(b, ", ");
        graph_match_key(b, slots[i] ? "gv1" : "gv0", columns[i]);
        db_sql_put(b, " AS ");
        db_sql_quoted(b, names[i], '"');
    }
    db_sql_put(b, " FROM (SELECT DISTINCT gs, gt FROM graph_reach WHERE gd >= ");
    db_sql_put(b, number);
    db_sql_put(b, ") AS gp");
ends:
    db_sql_put(b, " JOIN ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, keys[0]);
    for (i = 0; i < n; i++) if (slots[i] == 0) graph_scan_add(p, scan, columns[i]);
    graph_match_from(b, scan, edge->src_table, "gv0");
    db_sql_put(b, " ON gp.gs = ");
    graph_match_key(b, "gv0", edge->src_id);
    db_sql_put(b, " JOIN ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, keys[2]);
    for (i = 0; i < n; i++) if (slots[i] == 2) graph_scan_add(p, scan, columns[i]);
    if (filters[2].field) graph_scan_add(p, scan, filters[2].column);
    graph_match_from(b, scan, edge->dst_table, "gv1");
    db_sql_put(b, " ON gp.gt = ");
    graph_match_key(b, "gv1", edge->dst_id);
    if (filters[2].field) {
        db_sql_put(b, " WHERE ");
        graph_match_key(b, "gv1", filters[2].column);
        db_sql_put(b, " = ");
        db_sql_put(b, filters[2].value);
    }
    db_sql_put(b, ")");
    return p->status;
}

/* A pattern: vertices joined by edge patterns, each with its direction
 * and quantifier. */
#define GRAPH_SEGMENT_LIMIT 8
#define GRAPH_ARM_LIMIT 64

typedef struct graph_segment {
    char *var;
    const char *label;
    int dir;          /* 0 ->, 1 <-, 2 either way */
    int quantified, unbounded;
    size_t lo, hi;
} graph_segment_t;

typedef struct graph_pattern {
    size_t count;     /* edge patterns */
    char *vars[GRAPH_SEGMENT_LIMIT + 1];
    const char *labels[GRAPH_SEGMENT_LIMIT + 1];
    graph_filter_t filters[GRAPH_SEGMENT_LIMIT + 1];
    graph_segment_t seg[GRAPH_SEGMENT_LIMIT];
} graph_pattern_t;

static db_status_t graph_pattern(parser_t *p, graph_pattern_t *pat, int reach, size_t offset)
{
    graph_segment_t *s;
    memset(pat, 0, sizeof(*pat));
    graph_vertex_item(p, &pat->vars[0], &pat->labels[0], &pat->filters[0]);
    while (p->status == DB_OK && (p->token == TK_MINUS || p->token == TK_LT)) {
        if (pat->count == GRAPH_SEGMENT_LIMIT) {
            p->status = db_fail_state(p->stmt->db, "54000", DB_LIMIT, offset,
                                      "a GRAPH_TABLE pattern takes at most 8 edge patterns");
            return p->status;
        }
        s = &pat->seg[pat->count];
        /* (a)<-[e]-(b) is (b)-[e]->(a); -[e]- goes either way. */
        if (p->token == TK_LT) { s->dir = 1; advance(p); }
        expect(p, TK_MINUS);
        graph_pattern_item(p, TK_LBRACKET, TK_RBRACKET, &s->var, &s->label);
        if (p->status == DB_OK && s->dir != 1 && p->token == TK_ARROW) advance(p);    /* ]-> as one token */
        else {
            expect(p, TK_MINUS);
            if (p->status != DB_OK) return p->status;
            if (s->dir != 1 && p->token == TK_GT) advance(p);
            else if (s->dir != 1) s->dir = 2;
        }
        if (p->status != DB_OK) return p->status;
        /* {n} or {m,n}: every path of m to n such edges. */
        s->lo = s->hi = 1;
        s->quantified = p->status == DB_OK && p->token == TK_LBRACE;
        if (s->quantified) {
            advance(p);
            if (p->status == DB_OK && p->token != TK_NUMBER) parse_fail(p, DB_SYNTAX, "expected a path length");
            if (p->status != DB_OK) return p->status;
            s->lo = s->hi = (size_t)p->number;
            advance(p);
            if (p->status == DB_OK && p->token == TK_COMMA) {
                advance(p);
                if (p->status == DB_OK && p->token == TK_RBRACE && reach) s->unbounded = 1;
                else if (p->status == DB_OK && p->token != TK_NUMBER)
                    parse_fail(p, DB_SYNTAX, "a quantified edge needs an upper bound, or MATCH ANY");
                if (p->status != DB_OK) return p->status;
                if (!s->unbounded) {
                    s->hi = (size_t)p->number;
                    advance(p);
                }
            }
            expect(p, TK_RBRACE);
            if (p->status != DB_OK) return p->status;
            if (s->lo < 1 || (!s->unbounded && s->hi < s->lo) || (!reach && s->hi > GRAPH_HOP_LIMIT) ||
                (reach && (s->lo > GRAPH_REACH_LIMIT || s->hi > GRAPH_REACH_LIMIT))) {
                p->status = db_fail_state(p->stmt->db, "22023", DB_LIMIT, offset,
                                          reach ? "MATCH ANY takes {m,n} or {m,} with 1 <= m <= n <= 65535"
                                                : "a quantified edge takes {m,n} with 1 <= m <= n <= 8");
                return p->status;
            }
        }
        pat->count++;
        graph_vertex_item(p, &pat->vars[pat->count], &pat->labels[pat->count], &pat->filters[pat->count]);
    }
    return p->status;
}

/* Text of the derived table a pattern compiles to, parsed in place with
 * its scans. */
static db_derived_t *graph_derive(parser_t *p, char **alias, char **names, db_sql_text_t *b,
                                  const graph_scan_t *scans, size_t k)
{
    db_derived_t *d;
    parser_t q;
    char *text;
    size_t aliases;
    if (p->status != DB_OK) {
        db_free(p->stmt->db, b->data);
        return NULL;
    }
    text = b->failed ? NULL : db_arena_copy(p->stmt, b->data, b->size);
    db_free(p->stmt->db, b->data);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.graph_scans = scans;
    q.graph_scan_count = k;
    advance(&q);
    expect(&q, TK_LPAREN);
    d = child_source(&q, 0);
    p->queries = q.queries;
    p->status = q.status;
    if (!d) return NULL;
    aliases = derived_names(p, names);
    if (p->status != DB_OK) return NULL;
    if (!*alias) *alias = "graph_table";
    p->status = db_derived_schema(d, *alias, names, aliases);
    if (p->status != DB_OK) return NULL;
    return d;
}

static void graph_vertex_alias(char *out, size_t v) { sprintf(out, "gv%lu", (unsigned long)v); }

/* MATCH ANY over several edge patterns: the breadth-first search of one
 * pattern, with the edge pattern in the state. A state (start, vertex,
 * pattern, length) moves along an edge of its own pattern while its
 * length is under the cap, or along an edge of the next pattern once its
 * length reaches the minimum, through the vertex where the two meet and
 * that vertex's filter. UNION keeps one of each state, so cycles end. */
static void graph_reach_step(db_sql_text_t *b, parser_t *p, graph_scan_t *scans, size_t *k,
                             const db_named_graph_edge_t *walk, int both, const char *from, const char *from_key)
{
    graph_scan_t *scan;
    db_sql_put(b, " JOIN ");
    graph_edge_from(b, p, scans, k, walk, "ge1", both, 0, NULL, NULL);
    db_sql_put(b, " ON ");
    if (from) graph_match_key(b, from, from_key);
    else db_sql_put(b, "graph_reach.gt");
    db_sql_put(b, " = ");
    graph_match_key(b, "ge1", walk->edge_src);
    db_sql_put(b, " JOIN ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, walk->dst_id);
    graph_match_from(b, scan, walk->dst_table, "gm1");
    db_sql_put(b, " ON ");
    graph_match_key(b, "ge1", walk->edge_dst);
    db_sql_put(b, " = ");
    graph_match_key(b, "gm1", walk->dst_id);
}

static void graph_reach_path_sql(db_sql_text_t *b, parser_t *p, graph_scan_t *scans, size_t *k,
                                 const graph_pattern_t *pat, const db_named_graph_edge_t *walk, const int *both,
                                 size_t n, const size_t *where, const char *const *columns, char *const *names)
{
    char number[32], cap[32];
    size_t s, i, K;
    graph_scan_t *scan;
    K = pat->count;
    db_sql_put(b, "(WITH RECURSIVE graph_reach(gs, gt, gg, gd) AS (SELECT ");
    graph_match_key(b, "gv0", walk[0].src_id);
    db_sql_put(b, ", ");
    graph_match_key(b, "gm1", walk[0].dst_id);
    db_sql_put(b, ", 0, 1 FROM ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, walk[0].src_id);
    if (pat->filters[0].field) graph_scan_add(p, scan, pat->filters[0].column);
    graph_match_from(b, scan, walk[0].src_table, "gv0");
    graph_reach_step(b, p, scans, k, &walk[0], both[0], "gv0", walk[0].src_id);
    if (pat->filters[0].field) {
        db_sql_put(b, " WHERE ");
        graph_match_key(b, "gv0", pat->filters[0].column);
        db_sql_put(b, " = ");
        db_sql_put(b, pat->filters[0].value);
    }
    for (s = 0; s < K && p->status == DB_OK; s++) {
        const graph_segment_t *g = &pat->seg[s];
        sprintf(number, "%lu", (unsigned long)s);
        sprintf(cap, "%lu", (unsigned long)(g->unbounded ? g->lo : g->hi));
        if (g->unbounded || g->hi > 1) {
            db_sql_put(b, " UNION SELECT graph_reach.gs, ");
            graph_match_key(b, "gm1", walk[s].dst_id);
            db_sql_put(b, ", graph_reach.gg, CASE WHEN graph_reach.gd < ");
            db_sql_put(b, cap);
            db_sql_put(b, " THEN graph_reach.gd + 1 ELSE ");
            db_sql_put(b, cap);
            db_sql_put(b, " END FROM graph_reach");
            graph_reach_step(b, p, scans, k, &walk[s], both[s], NULL, NULL);
            db_sql_put(b, " WHERE graph_reach.gg = ");
            db_sql_put(b, number);
            if (!g->unbounded) {
                db_sql_put(b, " AND graph_reach.gd < ");
                db_sql_put(b, cap);
            }
        }
        if (s + 1 < K) {
            /* Into edge pattern s + 1 through vertex s + 1. */
            db_sql_put(b, " UNION SELECT graph_reach.gs, ");
            graph_match_key(b, "gm1", walk[s + 1].dst_id);
            sprintf(number, "%lu", (unsigned long)(s + 1));
            db_sql_put(b, ", ");
            db_sql_put(b, number);
            db_sql_put(b, ", 1 FROM graph_reach JOIN ");
            scan = &scans[(*k)++];
            graph_scan_add(p, scan, walk[s + 1].src_id);
            if (pat->filters[s + 1].field) graph_scan_add(p, scan, pat->filters[s + 1].column);
            graph_match_from(b, scan, walk[s + 1].src_table, "gw1");
            db_sql_put(b, " ON graph_reach.gt = ");
            graph_match_key(b, "gw1", walk[s + 1].src_id);
            graph_reach_step(b, p, scans, k, &walk[s + 1], both[s + 1], "gw1", walk[s + 1].src_id);
            sprintf(number, "%lu", (unsigned long)s);
            db_sql_put(b, " WHERE graph_reach.gg = ");
            db_sql_put(b, number);
            sprintf(number, "%lu", (unsigned long)g->lo);
            db_sql_put(b, " AND graph_reach.gd >= ");
            db_sql_put(b, number);
            if (pat->filters[s + 1].field) {
                db_sql_put(b, " AND ");
                graph_match_key(b, "gw1", pat->filters[s + 1].column);
                db_sql_put(b, " = ");
                db_sql_put(b, pat->filters[s + 1].value);
            }
        }
    }
    db_sql_put(b, ") SELECT ");
    for (i = 0; i < n; i++) {
        if (i) db_sql_put(b, ", ");
        graph_match_key(b, where[i] ? "gv1" : "gv0", columns[i]);
        db_sql_put(b, " AS ");
        db_sql_quoted(b, names[i], '"');
    }
    sprintf(number, "%lu", (unsigned long)(K - 1));
    db_sql_put(b, " FROM (SELECT DISTINCT gs, gt FROM graph_reach WHERE gg = ");
    db_sql_put(b, number);
    sprintf(number, "%lu", (unsigned long)pat->seg[K - 1].lo);
    db_sql_put(b, " AND gd >= ");
    db_sql_put(b, number);
    db_sql_put(b, ") AS gp JOIN ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, walk[0].src_id);
    for (i = 0; i < n; i++) if (!where[i]) graph_scan_add(p, scan, columns[i]);
    graph_match_from(b, scan, walk[0].src_table, "gv0");
    db_sql_put(b, " ON gp.gs = ");
    graph_match_key(b, "gv0", walk[0].src_id);
    db_sql_put(b, " JOIN ");
    scan = &scans[(*k)++];
    graph_scan_add(p, scan, walk[K - 1].dst_id);
    for (i = 0; i < n; i++) if (where[i]) graph_scan_add(p, scan, columns[i]);
    if (pat->filters[K].field) graph_scan_add(p, scan, pat->filters[K].column);
    graph_match_from(b, scan, walk[K - 1].dst_table, "gv1");
    db_sql_put(b, " ON gp.gt = ");
    graph_match_key(b, "gv1", walk[K - 1].dst_id);
    if (pat->filters[K].field) {
        db_sql_put(b, " WHERE ");
        graph_match_key(b, "gv1", pat->filters[K].column);
        db_sql_put(b, " = ");
        db_sql_put(b, pat->filters[K].value);
    }
    db_sql_put(b, ")");
}

/* Patterns of two or more edge patterns, each with its own label,
 * direction and quantifier: one chain of inner joins per combination of
 * lengths, combined with UNION ALL, one row per path. Consecutive edge
 * patterns meet at a vertex of one table. Each edge pattern keeps its own
 * catalog binding, revalidated like a single one. Filters are copied once:
 * into the chain when there is only one, otherwise around the union. */
static db_derived_t *graph_path_source(parser_t *p, char **alias, db_graph_match_t *m0, graph_pattern_t *pat,
                                        int reach)
{
    db_graph_match_t *ms[GRAPH_SEGMENT_LIMIT];
    db_named_graph_edge_t walk[GRAPH_SEGMENT_LIMIT];
    int back[GRAPH_SEGMENT_LIMIT], both[GRAPH_SEGMENT_LIMIT];
    char *names[DB_MAX_COLUMNS], *fields[DB_MAX_COLUMNS], *vars_out[DB_MAX_COLUMNS];
    const char *columns[DB_MAX_COLUMNS], *labels[3], *edge_cols[DB_MAX_COLUMNS];
    unsigned char kinds[DB_MAX_COLUMNS], ones[DB_MAX_COLUMNS], keyed[DB_MAX_COLUMNS];
    size_t where[DB_MAX_COLUMNS], lens[GRAPH_SEGMENT_LIMIT], n, i, j, s, v, K, arms, arm, hop, count, k, ne, filters;
    graph_scan_t *scans, *scan;
    db_sql_text_t b;
    db_derived_t *d;
    db_status_t fwd, rev;
    char prev[32], here[32], next[32], number[32];
    const char *prev_key;
    K = pat->count;
    prev_key = NULL;
    prev[0] = '\0';
    /* COLUMNS (var.field AS name, ...) */
    expect_keyword(p, "columns");
    expect(p, TK_LPAREN);
    n = 0;
    do {
        if (n == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many GRAPH_TABLE columns"); return NULL; }
        vars_out[n] = identifier(p);
        expect(p, TK_DOT);
        fields[n] = identifier(p);
        expect_keyword(p, "as");
        names[n++] = identifier(p);
        if (p->status != DB_OK) return NULL;
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    expect(p, TK_RPAREN);
    expect(p, TK_RPAREN);
    *alias = table_alias(p);
    if (p->status != DB_OK) return NULL;
    /* Variables are distinct across vertices and edges. */
    for (i = 0; i <= K; i++) {
        for (j = 0; j < i; j++) if (!strcmp(pat->vars[i], pat->vars[j])) break;
        for (s = 0; s < K && j == i; s++) if (!strcmp(pat->vars[i], pat->seg[s].var)) j = 0;
        if (j < i) {
            p->status = db_fail_state(p->stmt->db, "42712", DB_SYNTAX, m0->offset,
                                      "GRAPH_TABLE needs distinct pattern variables");
            return NULL;
        }
    }
    for (s = 0; s < K; s++)
        for (j = 0; j < s; j++)
            if (!strcmp(pat->seg[s].var, pat->seg[j].var)) {
                p->status = db_fail_state(p->stmt->db, "42712", DB_SYNTAX, m0->offset,
                                          "GRAPH_TABLE needs distinct pattern variables");
                return NULL;
            }
    /* Resolve each edge pattern in the catalog's direction, then turn a
     * copy so that it walks from vertex s to vertex s + 1. */
    for (s = 0; s < K; s++) {
        graph_segment_t *g = &pat->seg[s];
        if (s == 0) ms[s] = m0;
        else {
            ms[s] = (db_graph_match_t *)db_arena_alloc(p->stmt, sizeof(*ms[s]));
            if (!ms[s]) { p->status = db_alloc_error(p->stmt->db); return NULL; }
            memset(ms[s], 0, sizeof(*ms[s]));
            ms[s]->graph = m0->graph;
            ms[s]->offset = m0->offset;
        }
        ms[s]->edge_label = g->label;
        fwd = rev = DB_NOT_FOUND;
        if (g->dir != 1)
            fwd = db_graph_edge_get(p->stmt->db, m0->graph, pat->labels[s], g->label, pat->labels[s + 1], &ms[s]->edge);
        if (g->dir != 0 && fwd != DB_OK) {
            if (fwd != DB_NOT_FOUND || g->dir == 2) db_clear_error(p->stmt->db);
            rev = db_graph_edge_get(p->stmt->db, m0->graph, pat->labels[s + 1], g->label, pat->labels[s], &ms[s]->edge);
        } else if (g->dir == 2) {
            db_named_graph_edge_t turned;
            rev = db_graph_edge_get(p->stmt->db, m0->graph, pat->labels[s + 1], g->label, pat->labels[s], &turned);
            if (rev != DB_OK) db_clear_error(p->stmt->db);
        }
        if (fwd != DB_OK && rev != DB_OK) {
            p->status = fwd != DB_NOT_FOUND && g->dir != 1 ? fwd : rev;
            return NULL;
        }
        back[s] = fwd != DB_OK;
        both[s] = fwd == DB_OK && rev == DB_OK && g->dir == 2 &&
                  !strcmp(ms[s]->edge.src_table, ms[s]->edge.dst_table) && !strcmp(ms[s]->edge.src_id, ms[s]->edge.dst_id);
        ms[s]->src_label = back[s] ? pat->labels[s + 1] : pat->labels[s];
        ms[s]->dst_label = back[s] ? pat->labels[s] : pat->labels[s + 1];
        walk[s] = ms[s]->edge;
        if (back[s]) {
            memcpy(walk[s].src_table, ms[s]->edge.dst_table, sizeof(walk[s].src_table));
            memcpy(walk[s].dst_table, ms[s]->edge.src_table, sizeof(walk[s].dst_table));
            memcpy(walk[s].src_id, ms[s]->edge.dst_id, sizeof(walk[s].src_id));
            memcpy(walk[s].dst_id, ms[s]->edge.src_id, sizeof(walk[s].dst_id));
            memcpy(walk[s].edge_src, ms[s]->edge.edge_dst, sizeof(walk[s].edge_src));
            memcpy(walk[s].edge_dst, ms[s]->edge.edge_src, sizeof(walk[s].edge_dst));
        }
        if ((g->hi > 1 || g->unbounded) &&
            (strcmp(walk[s].src_table, walk[s].dst_table) || strcmp(walk[s].src_id, walk[s].dst_id))) {
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, m0->offset,
                                      "a path of several edges needs the edge's source and destination in one vertex table");
            return NULL;
        }
        if (s && (strcmp(walk[s - 1].dst_table, walk[s].src_table) || strcmp(walk[s - 1].dst_id, walk[s].src_id))) {
            p->status = db_fail_state(p->stmt->db, "42804", DB_SYNTAX, m0->offset,
                                      "consecutive edge patterns must meet at a vertex of one table");
            return NULL;
        }
    }
    /* Each output and filter is a vertex (kind 0, where = v) or an edge
     * (kind 1, where = s), bound through an edge pattern's catalog slots. */
    for (i = 0; i < n; i++) {
        for (v = 0; v <= K && strcmp(vars_out[i], pat->vars[v]); v++) {}
        for (s = 0; v > K && s < K && strcmp(vars_out[i], pat->seg[s].var); s++) {}
        if (v > K && s == K) {
            p->status = db_fail_state(p->stmt->db, "42703", DB_NOT_FOUND, m0->offset, "unknown GRAPH_TABLE pattern variable");
            return NULL;
        }
        for (j = 0; j < i; j++) if (!strcmp(names[i], names[j])) {
            p->status = db_fail_state(p->stmt->db, "42701", DB_SYNTAX, m0->offset, "duplicate GRAPH_TABLE column alias");
            return NULL;
        }
        if (reach && (v > K || (v && v < K))) {
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, m0->offset,
                                      "MATCH ANY finds one row per pair of end vertices, and only they can be projected");
            return NULL;
        }
        if (v <= K) { kinds[i] = 0; where[i] = v; }
        else {
            if (pat->seg[s].quantified) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, m0->offset,
                                          "an edge variable under a quantifier names a group of edges and cannot be projected");
                return NULL;
            }
            kinds[i] = 1; where[i] = s;
        }
    }
    /* Keys need no binding: they are part of the edge pattern's mapping. */
    for (i = 0; i < n; i++) {
        const char *key = kinds[i] ? walk[where[i]].edge_id : where[i] < K ? walk[where[i]].src_id : walk[K - 1].dst_id;
        keyed[i] = !strcmp(fields[i], key);
        if (keyed[i]) columns[i] = key;
    }
    for (v = 0; v <= K; v++)
        if (pat->filters[v].field && !strcmp(pat->filters[v].field, v < K ? walk[v].src_id : walk[K - 1].dst_id))
            pat->filters[v].column = v < K ? walk[v].src_id : walk[K - 1].dst_id;
    /* Bind every other field per edge pattern. */
    for (s = 0; s < K; s++) {
        size_t c, slot;
        db_graph_field_t *f;
        c = 0;
        for (i = 0; i < n; i++)
            if (!keyed[i] && ((kinds[i] == 1 && where[i] == s) ||
                              (kinds[i] == 0 && (where[i] == s || (s == K - 1 && where[i] == K))))) c++;
        for (v = 0; v <= K; v++)
            if (pat->filters[v].field && !pat->filters[v].column && (v == s || (s == K - 1 && v == K))) c++;
        if (!c) continue;
        f = (db_graph_field_t *)db_arena_alloc(p->stmt, c * sizeof(*f));
        if (!f) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        memset(f, 0, c * sizeof(*f));
        c = 0;
        for (i = 0; i < n; i++) {
            if (keyed[i]) continue;
            if (kinds[i] == 1 && where[i] == s) slot = 1;
            else if (kinds[i] == 0 && where[i] == s) slot = back[s] ? 2 : 0;
            else if (kinds[i] == 0 && s == K - 1 && where[i] == K) slot = back[s] ? 0 : 2;
            else continue;
            f[c].slot = (unsigned char)slot;
            f[c++].name = fields[i];
        }
        for (v = 0; v <= K; v++)
            if (pat->filters[v].field && !pat->filters[v].column && (v == s || (s == K - 1 && v == K))) {
                f[c].slot = (unsigned char)(v == s ? (back[s] ? 2 : 0) : (back[s] ? 0 : 2));
                f[c++].name = pat->filters[v].field;
            }
        labels[0] = ms[s]->src_label; labels[1] = ms[s]->edge_label; labels[2] = ms[s]->dst_label;
        ms[s]->fields = f;
        ms[s]->field_count = c;
        p->status = db_graph_bind_fields(p->stmt->db, m0->graph, labels, &ms[s]->edge, f, c, 0);
        if (p->status != DB_OK) return NULL;
        c = 0;
        for (i = 0; i < n; i++)
            if (!keyed[i] && ((kinds[i] == 1 && where[i] == s) ||
                              (kinds[i] == 0 && (where[i] == s || (s == K - 1 && where[i] == K)))))
                columns[i] = f[c++].column;
        for (v = 0; v <= K; v++)
            if (pat->filters[v].field && !pat->filters[v].column && (v == s || (s == K - 1 && v == K)))
                pat->filters[v].column = f[c++].column;
    }
    if (reach) {
        /* A seed, then per edge pattern a step within it and one into the
         * next, each of a vertex, one or two edges and a vertex; and the
         * two ends. */
        count = 6 + 7 * K;
        scans = (graph_scan_t *)db_arena_alloc(p->stmt, count * sizeof(*scans));
        if (!scans) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        memset(scans, 0, count * sizeof(*scans));
        memset(&b, 0, sizeof(b));
        b.db = p->stmt->db;
        k = 0;
        for (i = 0; i < n; i++) where[i] = where[i] ? 1 : 0;
        graph_reach_path_sql(&b, p, scans, &k, pat, walk, both, n, where, columns, names);
        d = graph_derive(p, alias, names, &b, scans, k);
        if (!d) return NULL;
        for (s = 0; s < K; s++) {
            ms[s]->auth_serial = p->stmt->db->auth_serial;
            ms[s]->resolution_serial = p->stmt->db->resolution_serial;
            ms[s]->next = p->stmt->graph_matches;
            p->stmt->graph_matches = ms[s];
        }
        return d;
    }
    /* Lengths: every combination, within a limit. */
    for (arms = 1, s = 0; s < K; s++) {
        arms *= pat->seg[s].hi - pat->seg[s].lo + 1;
        if (arms > GRAPH_ARM_LIMIT) {
            p->status = db_fail_state(p->stmt->db, "54000", DB_LIMIT, m0->offset,
                                      "a GRAPH_TABLE pattern allows at most 64 combinations of path lengths");
            return NULL;
        }
    }
    for (filters = 0, v = 0; v <= K; v++) if (pat->filters[v].field) filters++;
    for (count = 1, s = 0; s < K; s++) count += pat->seg[s].hi * (both[s] ? 3 : 2);
    count *= arms;
    scans = (graph_scan_t *)db_arena_alloc(p->stmt, count * sizeof(*scans));
    if (!scans) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(scans, 0, count * sizeof(*scans));
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    k = 0;
    db_sql_put(&b, filters && arms > 1 ? "(SELECT " : "(");
    if (filters && arms > 1) {
        for (i = 0; i < n; i++) {
            if (i) db_sql_put(&b, ", ");
            db_sql_put(&b, "graph_paths.");
            db_sql_quoted(&b, names[i], '"');
        }
        db_sql_put(&b, " FROM (");
    }
    for (s = 0; s < K; s++) lens[s] = pat->seg[s].lo;
    for (arm = 0; arm < arms && p->status == DB_OK; arm++) {
        if (arm) db_sql_put(&b, " UNION ALL ");
        db_sql_put(&b, "SELECT ");
        for (i = 0; i < n; i++) {
            if (i) db_sql_put(&b, ", ");
            if (kinds[i] == 0) graph_vertex_alias(here, where[i]);
            else sprintf(here, "ge%lu_1", (unsigned long)where[i]);
            graph_match_key(&b, here, columns[i]);
            db_sql_put(&b, " AS ");
            db_sql_quoted(&b, names[i], '"');
        }
        if (arms > 1)
            for (v = 0; v <= K; v++)
                if (pat->filters[v].field) {
                    graph_vertex_alias(here, v);
                    db_sql_put(&b, ", ");
                    graph_match_key(&b, here, pat->filters[v].column);
                    sprintf(number, " AS graph_filter_%lu", (unsigned long)v);
                    db_sql_put(&b, number);
                }
        db_sql_put(&b, " FROM ");
        for (v = 0; v <= K; v++) {
            /* vertex v: projected fields and filter on its scan */
            const char *key = v < K ? walk[v].src_id : walk[K - 1].dst_id;
            const char *table = v < K ? walk[v].src_table : walk[K - 1].dst_table;
            if (v) {
                s = v - 1;
                for (hop = 1; hop <= lens[s]; hop++) {
                    sprintf(here, "ge%lu_%lu", (unsigned long)s, (unsigned long)hop);
                    for (ne = 0, i = 0; i < n; i++)
                        if (kinds[i] == 1 && where[i] == s) { edge_cols[ne] = columns[i]; ones[ne++] = 1; }
                    db_sql_put(&b, " JOIN ");
                    graph_edge_from(&b, p, scans, &k, &walk[s], here, both[s], ne, ones, edge_cols);
                    db_sql_put(&b, " ON ");
                    graph_match_key(&b, prev, prev_key);
                    db_sql_put(&b, " = ");
                    graph_match_key(&b, here, walk[s].edge_src);
                    if (hop < lens[s]) sprintf(next, "gm%lu_%lu", (unsigned long)s, (unsigned long)hop);
                    else graph_vertex_alias(next, v);
                    scan = &scans[k++];
                    graph_scan_add(p, scan, walk[s].dst_id);
                    if (hop == lens[s]) {
                        for (i = 0; i < n; i++) if (kinds[i] == 0 && where[i] == v) graph_scan_add(p, scan, columns[i]);
                        if (pat->filters[v].field) graph_scan_add(p, scan, pat->filters[v].column);
                    }
                    db_sql_put(&b, " JOIN ");
                    graph_match_from(&b, scan, walk[s].dst_table, next);
                    db_sql_put(&b, " ON ");
                    graph_match_key(&b, here, walk[s].edge_dst);
                    db_sql_put(&b, " = ");
                    graph_match_key(&b, next, walk[s].dst_id);
                    strcpy(prev, next);
                    prev_key = walk[s].src_id;
                }
                prev_key = key;
            } else {
                scan = &scans[k++];
                graph_scan_add(p, scan, key);
                for (i = 0; i < n; i++) if (kinds[i] == 0 && where[i] == 0) graph_scan_add(p, scan, columns[i]);
                if (pat->filters[0].field) graph_scan_add(p, scan, pat->filters[0].column);
                graph_vertex_alias(prev, 0);
                graph_match_from(&b, scan, table, prev);
                prev_key = key;
            }
        }
        if (arms == 1)
            for (j = 0, v = 0; v <= K; v++)
                if (pat->filters[v].field) {
                    graph_vertex_alias(here, v);
                    db_sql_put(&b, j++ ? " AND " : " WHERE ");
                    graph_match_key(&b, here, pat->filters[v].column);
                    db_sql_put(&b, " = ");
                    db_sql_put(&b, pat->filters[v].value);
                }
        /* next combination of lengths */
        for (s = K; s-- > 0;) {
            if (lens[s] < pat->seg[s].hi) { lens[s]++; break; }
            lens[s] = pat->seg[s].lo;
        }
    }
    if (filters && arms > 1) {
        db_sql_put(&b, ") AS graph_paths");
        for (j = 0, v = 0; v <= K; v++)
            if (pat->filters[v].field) {
                sprintf(number, "graph_paths.graph_filter_%lu = ", (unsigned long)v);
                db_sql_put(&b, j++ ? " AND " : " WHERE ");
                db_sql_put(&b, number);
                db_sql_put(&b, pat->filters[v].value);
            }
    }
    db_sql_put(&b, ")");
    d = graph_derive(p, alias, names, &b, scans, k);
    if (!d) return NULL;
    for (s = 0; s < K; s++) {
        ms[s]->auth_serial = p->stmt->db->auth_serial;
        ms[s]->resolution_serial = p->stmt->db->resolution_serial;
        ms[s]->next = p->stmt->graph_matches;
        p->stmt->graph_matches = ms[s];
    }
    return d;
}

/* Restricted graph table: one directed, labeled edge, optionally
 * quantified {m,n} for paths of m to n such edges, and a projection of
 * bound keys and explicitly declared simple properties. All data reads
 * are ordinary SQL: each path length is a chain of inner joins that
 * rechecks every visible vertex and edge, and the lengths are combined
 * with UNION ALL, one row per path (walk), as SQL/PGQ counts them. */
/* (v IS label) alone: the rows of the label's vertex table. Its
 * properties are bound through an edge mapping that touches the label,
 * which the statement revalidates like an edge pattern's. */
static db_derived_t *graph_vertex_source(parser_t *p, char **alias, db_graph_match_t *m, graph_pattern_t *pat)
{
    db_graph_spec_t *spec;
    const db_graph_vertex_def_t *vertex;
    const db_graph_edge_def_t *edge;
    db_sql_text_t b;
    graph_scan_t *scan;
    char *names[DB_MAX_COLUMNS], *fields[DB_MAX_COLUMNS], *vars_out[DB_MAX_COLUMNS];
    const char *columns[DB_MAX_COLUMNS], *labels[3], *key, *other;
    graph_filter_t filter;
    size_t n, i, j, count, at;
    unsigned char slot;
    expect_keyword(p, "columns");
    expect(p, TK_LPAREN);
    n = 0;
    do {
        if (n == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many GRAPH_TABLE columns"); return NULL; }
        vars_out[n] = identifier(p);
        expect(p, TK_DOT);
        fields[n] = identifier(p);
        expect_keyword(p, "as");
        names[n++] = identifier(p);
        if (p->status != DB_OK) return NULL;
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    expect(p, TK_RPAREN);
    expect(p, TK_RPAREN);
    *alias = table_alias(p);
    if (p->status != DB_OK) return NULL;
    for (i = 0; i < n; i++) {
        if (strcmp(vars_out[i], pat->vars[0])) {
            p->status = db_fail_state(p->stmt->db, "42703", DB_NOT_FOUND, m->offset, "unknown GRAPH_TABLE pattern variable");
            return NULL;
        }
        for (j = 0; j < i; j++)
            if (!strcmp(names[i], names[j])) {
                p->status = db_fail_state(p->stmt->db, "42701", DB_SYNTAX, m->offset, "duplicate GRAPH_TABLE column alias");
                return NULL;
            }
    }
    p->status = db_graph_spec_get(p->stmt->db, m->graph, &spec);
    if (p->status != DB_OK) return NULL;
    vertex = NULL;
    for (i = 0; i < spec->vertices && !vertex; i++)
        if (!strcmp(spec->vertex[i].label, pat->labels[0])) vertex = &spec->vertex[i];
    edge = NULL;
    slot = 0;
    other = NULL;
    for (i = 0; vertex && i < spec->edges && !edge; i++) {
        if (!strcmp(spec->edge[i].src_table, vertex->table) && !strcmp(spec->edge[i].src_id, vertex->id)) slot = 0;
        else if (!strcmp(spec->edge[i].dst_table, vertex->table) && !strcmp(spec->edge[i].dst_id, vertex->id)) slot = 2;
        else continue;
        edge = &spec->edge[i];
        for (j = 0; j < spec->vertices; j++)
            if (!strcmp(spec->vertex[j].table, slot ? edge->src_table : edge->dst_table) &&
                !strcmp(spec->vertex[j].id, slot ? edge->src_id : edge->dst_id)) {
                other = spec->vertex[j].label;
                break;
            }
    }
    if (!vertex) {
        db_free(p->stmt->db, spec);
        p->status = db_fail_state(p->stmt->db, "42704", DB_NOT_FOUND, m->offset, "unknown vertex label");
        return NULL;
    }
    if (!edge || !other) {
        /* No edge touches the label: the vertex's own definition, its
         * properties bound by name (edge_label NULL marks the match). */
        memset(&m->edge, 0, sizeof(m->edge));
        strcpy(m->edge.src_table, vertex->table);
        strcpy(m->edge.src_id, vertex->id);
        m->src_label = db_arena_copy(p->stmt, vertex->label, strlen(vertex->label));
        db_free(p->stmt->db, spec);
        if (!m->src_label) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        m->edge_label = m->dst_label = NULL;
        slot = 0;
        key = m->edge.src_id;
        filter = pat->filters[0];
        count = 0;
        for (i = 0; i < n; i++) {
            columns[i] = !strcmp(fields[i], key) ? key : NULL;
            if (!columns[i]) count++;
        }
        if (filter.field && !strcmp(filter.field, key)) filter.column = key;
        else if (filter.field) count++;
        if (count) {
            m->fields = (db_graph_field_t *)db_arena_alloc(p->stmt, count * sizeof(*m->fields));
            if (!m->fields) { p->status = db_alloc_error(p->stmt->db); return NULL; }
            memset(m->fields, 0, count * sizeof(*m->fields));
            m->field_count = count;
            for (i = at = 0; i < n; i++)
                if (!columns[i]) m->fields[at++].name = fields[i];
            if (filter.field && !filter.column) m->fields[at++].name = filter.field;
            for (i = 0; i < count; i++) {
                p->status = db_graph_property_column(p->stmt->db, m->graph, 0, m->src_label, m->fields[i].name,
                                                     key, m->fields[i].column);
                if (p->status != DB_OK) return NULL;
            }
            for (i = at = 0; i < n; i++) if (!columns[i]) columns[i] = m->fields[at++].column;
            if (filter.field && !filter.column) filter.column = m->fields[at].column;
        }
    } else {
        m->src_label = db_arena_copy(p->stmt, slot ? other : vertex->label, strlen(slot ? other : vertex->label));
        m->edge_label = db_arena_copy(p->stmt, edge->label, strlen(edge->label));
        m->dst_label = db_arena_copy(p->stmt, slot ? vertex->label : other, strlen(slot ? vertex->label : other));
        db_free(p->stmt->db, spec);
        if (!m->src_label || !m->edge_label || !m->dst_label) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        p->status = db_graph_edge_get(p->stmt->db, m->graph, m->src_label, m->edge_label, m->dst_label, &m->edge);
        if (p->status != DB_OK) return NULL;
        key = slot ? m->edge.dst_id : m->edge.src_id;
        filter = pat->filters[0];
        count = 0;
        for (i = 0; i < n; i++) {
            columns[i] = !strcmp(fields[i], key) ? key : NULL;
            if (!columns[i]) count++;
        }
        if (filter.field && !strcmp(filter.field, key)) filter.column = key;
        else if (filter.field) count++;
        if (count) {
            m->fields = (db_graph_field_t *)db_arena_alloc(p->stmt, count * sizeof(*m->fields));
            if (!m->fields) { p->status = db_alloc_error(p->stmt->db); return NULL; }
            memset(m->fields, 0, count * sizeof(*m->fields));
            m->field_count = count;
            for (i = at = 0; i < n; i++)
                if (!columns[i]) { m->fields[at].slot = slot; m->fields[at++].name = fields[i]; }
            if (filter.field && !filter.column) { m->fields[at].slot = slot; m->fields[at++].name = filter.field; }
            labels[0] = m->src_label; labels[1] = m->edge_label; labels[2] = m->dst_label;
            p->status = db_graph_bind_fields(p->stmt->db, m->graph, labels, &m->edge, m->fields, count, 0);
            if (p->status != DB_OK) return NULL;
            for (i = at = 0; i < n; i++) if (!columns[i]) columns[i] = m->fields[at++].column;
            if (filter.field && !filter.column) filter.column = m->fields[at].column;
        }
    }
    scan = (graph_scan_t *)db_arena_alloc(p->stmt, sizeof(*scan));
    if (!scan) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(scan, 0, sizeof(*scan));
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    db_sql_put(&b, "(SELECT ");
    for (i = 0; i < n; i++) {
        if (i) db_sql_put(&b, ", ");
        graph_match_key(&b, "gv0", columns[i]);
        db_sql_put(&b, " AS ");
        db_sql_quoted(&b, names[i], '"');
    }
    db_sql_put(&b, " FROM ");
    graph_scan_add(p, scan, key);
    for (i = 0; i < n; i++) graph_scan_add(p, scan, columns[i]);
    if (filter.field) graph_scan_add(p, scan, filter.column);
    graph_match_from(&b, scan, slot ? m->edge.dst_table : m->edge.src_table, "gv0");
    if (filter.field) {
        db_sql_put(&b, " WHERE ");
        graph_match_key(&b, "gv0", filter.column);
        db_sql_put(&b, " = ");
        db_sql_put(&b, filter.value);
    }
    db_sql_put(&b, ")");
    {
        db_derived_t *d;
        d = graph_derive(p, alias, names, &b, scan, 1);
        if (!d) return NULL;
        m->auth_serial = p->stmt->db->auth_serial;
        m->resolution_serial = p->stmt->db->resolution_serial;
        m->next = p->stmt->graph_matches;
        p->stmt->graph_matches = m;
        return d;
    }
}

static db_derived_t *graph_table_source(parser_t *p, char **alias)
{
    static const char *const sql_alias[] = {"gv0", "ge1", "gv1"};
    db_graph_match_t *m;
    db_named_graph_edge_t *edge;
    db_derived_t *d;
    db_sql_text_t b;
    parser_t q;
    graph_scan_t *scans, *scan;
    char *vars[3], *names[DB_MAX_COLUMNS], *fields[DB_MAX_COLUMNS], *vars_out[DB_MAX_COLUMNS], *text;
    char prev[32], here[32];
    const char *keys[3], *labels[3], *columns[DB_MAX_COLUMNS], *prev_key;
    size_t n, aliases, i, j, nf, field_idx[DB_MAX_COLUMNS], lo, hi, hop, count, k;
    int quantified, reach, unbounded, reversed, both;
    graph_filter_t filters[3];
    graph_pattern_t pat;
    unsigned char slots[DB_MAX_COLUMNS];
    if (p->stmt->db->defining || p->stmt->db->scope_set || p->in_function) {
        parse_fail(p, DB_SYNTAX, "GRAPH_TABLE is unsupported in stored definitions");
        return NULL;
    }
    m = (db_graph_match_t *)db_arena_alloc(p->stmt, sizeof(*m));
    if (!m) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(m, 0, sizeof(*m));
    m->offset = p->start;
    advance(p);
    expect(p, TK_LPAREN);
    m->graph = graph_public_name(p, 0);
    expect_keyword(p, "match");
    /* ANY or ANY SHORTEST: one row per pair of end vertices joined by a
     * path of the allowed lengths, found breadth first. */
    reach = p->status == DB_OK && keyword(p, "any");
    if (reach) {
        advance(p);
        if (p->status == DB_OK && keyword(p, "shortest")) advance(p);
    }
    unbounded = 0;
    filters[1].field = filters[1].value = NULL;
    filters[1].column = NULL;
    if (graph_pattern(p, &pat, reach, m->offset) != DB_OK) return NULL;
    if (!pat.count) {
        if (reach) {
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, m->offset, "MATCH ANY needs an edge pattern");
            return NULL;
        }
        return graph_vertex_source(p, alias, m, &pat);
    }
    if (pat.count > 1) return graph_path_source(p, alias, m, &pat, reach);
    /* One edge pattern of several lengths with filters: filtering around
     * the union keeps each filter once. */
    if (!reach && pat.seg[0].lo != pat.seg[0].hi && (pat.filters[0].field || pat.filters[1].field))
        return graph_path_source(p, alias, m, &pat, 0);
    vars[0] = pat.vars[0]; m->src_label = pat.labels[0]; filters[0] = pat.filters[0];
    vars[1] = pat.seg[0].var; m->edge_label = pat.seg[0].label;
    vars[2] = pat.vars[1]; m->dst_label = pat.labels[1]; filters[2] = pat.filters[1];
    reversed = pat.seg[0].dir == 1;
    both = pat.seg[0].dir == 2;
    quantified = pat.seg[0].quantified;
    unbounded = pat.seg[0].unbounded;
    lo = pat.seg[0].lo;
    hi = pat.seg[0].hi;
    if (reversed && p->status == DB_OK) {
        graph_filter_t f;
        const char *label;
        char *var;
        var = vars[0]; vars[0] = vars[2]; vars[2] = var;
        label = m->src_label; m->src_label = m->dst_label; m->dst_label = label;
        f = filters[0]; filters[0] = filters[2]; filters[2] = f;
    }
    expect_keyword(p, "columns");
    expect(p, TK_LPAREN);
    if (p->status != DB_OK) return NULL;
    if (!strcmp(vars[0], vars[1]) || !strcmp(vars[0], vars[2]) || !strcmp(vars[1], vars[2])) {
        p->status = db_fail_state(p->stmt->db, "42712", DB_SYNTAX, m->offset,
                                  "one-hop GRAPH_TABLE needs distinct pattern variables");
        return NULL;
    }
    n = 0;
    do {
        if (n == DB_MAX_COLUMNS) {
            parse_fail(p, DB_LIMIT, "too many GRAPH_TABLE columns"); return NULL;
        }
        vars_out[n] = identifier(p);
        expect(p, TK_DOT);
        fields[n] = identifier(p);
        expect_keyword(p, "as");
        names[n++] = identifier(p);
        if (p->status != DB_OK) return NULL;
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    expect(p, TK_RPAREN);
    expect(p, TK_RPAREN);
    *alias = table_alias(p);
    if (p->status != DB_OK) return NULL;
    edge = &m->edge;
    p->status = db_graph_edge_get(p->stmt->db, m->graph, m->src_label, m->edge_label, m->dst_label, edge);
    if (both) {
        /* Without direction: the edge as declared, or turned round when
         * only that matches the labels; read both ways when both do. */
        db_named_graph_edge_t turned;
        db_status_t back;
        back = db_graph_edge_get(p->stmt->db, m->graph, m->dst_label, m->edge_label, m->src_label, &turned);
        if (p->status != DB_OK && back == DB_OK) {
            graph_filter_t f;
            const char *label;
            char *var;
            db_clear_error(p->stmt->db);
            var = vars[0]; vars[0] = vars[2]; vars[2] = var;
            label = m->src_label; m->src_label = m->dst_label; m->dst_label = label;
            f = filters[0]; filters[0] = filters[2]; filters[2] = f;
            *edge = turned;
            p->status = DB_OK;
            both = 0;
        } else if (p->status == DB_OK && back != DB_OK) {
            db_clear_error(p->stmt->db);
            both = 0;
        } else if (p->status == DB_OK) {
            both = !strcmp(edge->src_table, edge->dst_table) && !strcmp(edge->src_id, edge->dst_id);
        }
    }
    if (p->status != DB_OK) return NULL;
    keys[0] = edge->src_id;
    keys[1] = edge->edge_id;
    keys[2] = edge->dst_id;
    /* A path of several edges passes through vertices that must be both
     * an edge's destination and the next edge's source. */
    if ((hi > 1 || unbounded) && (strcmp(edge->src_table, edge->dst_table) || strcmp(edge->src_id, edge->dst_id))) {
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, m->offset,
                                  "a path of several edges needs the edge's source and destination in one vertex table");
        return NULL;
    }
    nf = 0;
    for (i = 0; i < n; i++) {
        for (j = 0; j < 3 && strcmp(vars_out[i], vars[j]); j++) {}
        if (j == 3) {
            p->status = db_fail_state(p->stmt->db, "42703", DB_NOT_FOUND, m->offset,
                                      "unknown GRAPH_TABLE pattern variable");
            return NULL;
        }
        if ((quantified || reach) && j == 1) {
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, m->offset,
                                      "an edge variable under a quantifier names a group of edges and cannot be projected");
            return NULL;
        }
        slots[i] = (unsigned char)j;
        columns[i] = !strcmp(fields[i], keys[j]) ? keys[j] : NULL;
        if (!columns[i]) field_idx[nf++] = i;
        for (j = 0; j < i; j++) if (!strcmp(names[i], names[j])) {
            p->status = db_fail_state(p->stmt->db, "42701", DB_SYNTAX, m->offset,
                                      "duplicate GRAPH_TABLE column alias");
            return NULL;
        }
    }

    /* Filters on keys need no binding; on properties they are bound and
     * revalidated with the projected ones, after them. */
    count = nf;
    for (j = 0; j < 3; j += 2)
        if (filters[j].field) {
            if (!strcmp(filters[j].field, keys[j])) filters[j].column = keys[j];
            else count++;
        }
    if (count) {
        m->fields = (db_graph_field_t *)db_arena_alloc(p->stmt, count * sizeof(*m->fields));
        if (!m->fields) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        m->field_count = count;
        memset(m->fields, 0, count * sizeof(*m->fields));
        labels[0] = m->src_label; labels[1] = m->edge_label; labels[2] = m->dst_label;
        for (j = 0; j < nf; j++) {
            i = field_idx[j];
            m->fields[j].slot = slots[i];
            m->fields[j].name = fields[i];
        }
        for (k = nf, j = 0; j < 3; j += 2)
            if (filters[j].field && !filters[j].column) {
                m->fields[k].slot = (unsigned char)j;
                m->fields[k++].name = filters[j].field;
            }
        p->status = db_graph_bind_fields(p->stmt->db, m->graph, labels, edge, m->fields, count, 0);
        if (p->status != DB_OK) return NULL;
        for (j = 0; j < nf; j++) columns[field_idx[j]] = m->fields[j].column;
        for (k = nf, j = 0; j < 3; j += 2)
            if (filters[j].field && !filters[j].column) filters[j].column = m->fields[k++].column;
    }
    /* One scan per relation of every chain: 2h + 1 for a path of h edges;
     * a search has three for its first edge, two for each later one and
     * two to project the ends. */
    if (reach) count = both ? 9 : 7;
    else for (count = 0, hop = lo; hop <= hi; hop++) count += 2 * hop + 1 + (both ? hop : 0);
    scans = (graph_scan_t *)db_arena_alloc(p->stmt, count * sizeof(*scans));
    if (!scans) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memset(scans, 0, count * sizeof(*scans));
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    k = 0;
    if (reach) p->status = graph_reach_sql(&b, p, scans, &k, edge, lo, hi, unbounded, n, slots, columns, names, keys,
                                           filters, both);
    else db_sql_put(&b, "(");
    for (hop = lo; !reach && hop <= hi && p->status == DB_OK; hop++) {
        if (hop > lo) db_sql_put(&b, " UNION ALL ");
        db_sql_put(&b, "SELECT ");
        for (i = 0; i < n; i++) {
            if (i) db_sql_put(&b, ", ");
            graph_match_key(&b, sql_alias[slots[i]], columns[i]);
            db_sql_put(&b, " AS ");
            db_sql_quoted(&b, names[i], '"');
        }
        db_sql_put(&b, " FROM ");
        scan = &scans[k++];
        graph_scan_add(p, scan, keys[0]);
        for (i = 0; i < n; i++) if (slots[i] == 0) graph_scan_add(p, scan, columns[i]);
        if (filters[0].field) graph_scan_add(p, scan, filters[0].column);
        graph_match_from(&b, scan, edge->src_table, sql_alias[0]);
        strcpy(prev, sql_alias[0]);
        prev_key = edge->src_id;
        for (j = 1; j <= hop; j++) {
            sprintf(here, "ge%lu", (unsigned long)j);
            db_sql_put(&b, " JOIN ");
            graph_edge_from(&b, p, scans, &k, edge, here, both, n, slots, columns);
            db_sql_put(&b, " ON ");
            graph_match_key(&b, prev, prev_key);
            db_sql_put(&b, " = ");
            graph_match_key(&b, here, edge->edge_src);
            scan = &scans[k++];
            graph_scan_add(p, scan, keys[2]);
            if (j == hop) {
                for (i = 0; i < n; i++) if (slots[i] == 2) graph_scan_add(p, scan, columns[i]);
                if (filters[2].field) graph_scan_add(p, scan, filters[2].column);
                strcpy(prev, sql_alias[2]);
            } else sprintf(prev, "gm%lu", (unsigned long)j);
            db_sql_put(&b, " JOIN ");
            graph_match_from(&b, scan, edge->dst_table, prev);
            db_sql_put(&b, " ON ");
            graph_match_key(&b, here, edge->edge_dst);
            db_sql_put(&b, " = ");
            graph_match_key(&b, prev, edge->dst_id);
            /* The next edge leaves from the same vertex table and key. */
            prev_key = edge->src_id;
        }
        for (j = 0; j < 3; j += 2)
            if (filters[j].field) {
                db_sql_put(&b, j == 0 || !filters[0].field ? " WHERE " : " AND ");
                graph_match_key(&b, sql_alias[j], filters[j].column);
                db_sql_put(&b, " = ");
                db_sql_put(&b, filters[j].value);
            }
    }
    if (!reach) db_sql_put(&b, ")");
    if (p->status != DB_OK) {
        db_free(p->stmt->db, b.data);
        return NULL;
    }
    text = b.failed ? NULL : db_arena_copy(p->stmt, b.data, b.size);
    db_free(p->stmt->db, b.data);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return NULL; }

    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.graph_scans = scans;
    q.graph_scan_count = k;
    advance(&q);
    expect(&q, TK_LPAREN);
    d = child_source(&q, 0);
    p->queries = q.queries;
    p->status = q.status;
    if (!d) return NULL;
    aliases = derived_names(p, names);
    if (p->status != DB_OK) return NULL;
    if (!*alias) *alias = "graph_table";
    p->status = db_derived_schema(d, *alias, names, aliases);
    if (p->status != DB_OK) return NULL;
    m->auth_serial = p->stmt->db->auth_serial;
    m->resolution_serial = p->stmt->db->resolution_serial;
    m->next = p->stmt->graph_matches;
    p->stmt->graph_matches = m;
    return d;
}

/* Whether a stored function returns a table: FUNCTION name (...) RETURNS
 * TABLE (...). */
static int returns_table(parser_t *p, const char *text)
{
    parser_t q;
    size_t depth;
    if (strncmp(text, "FUNCTION ", 9)) return 0;
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text + 9;
    q.size = strlen(q.sql);
    advance(&q);
    while (q.status == DB_OK && q.token != TK_LPAREN && q.token != TK_END) advance(&q);
    for (depth = 0; q.status == DB_OK && q.token != TK_END; advance(&q)) {
        if (q.token == TK_LPAREN) depth++;
        else if (q.token == TK_RPAREN && !--depth) break;
    }
    advance(&q);
    if (!take_keyword(&q, "returns") || !keyword(&q, "table")) return 0;
    advance(&q);
    return q.status == DB_OK && q.token == TK_LPAREN;
}

/* The catalog entry of the table function a FROM item calls, name (...)
 * or TABLE (name (...)); NULL if it calls none. */
static db_table_t *table_function_follows(parser_t *p)
{
    parser_t look;
    db_info_kind_t info;
    db_table_t **found;
    const char *key;
    char *name;
    int qualified;
    if (p->token != TK_NAME) return NULL;
    look = *p;
    if (keyword(&look, "table")) {
        advance(&look);
        if (look.token != TK_LPAREN) return NULL;
        advance(&look);
        if (look.token != TK_NAME) return NULL;
    }
    {
        /* name [. name ...] ( before anything is read. */
        parser_t scan;
        scan = look;
        advance(&scan);
        while (scan.status == DB_OK && scan.token == TK_DOT) {
            advance(&scan);
            if (scan.token != TK_NAME) return NULL;
            advance(&scan);
        }
        if (scan.status != DB_OK || scan.token != TK_LPAREN) return NULL;
    }
    info = INFO_NONE;
    name = qualified_name(&look, &info, &qualified);
    if (look.status == DB_OK && !qualified) name = resolve_name(&look, name);
    if (look.status != DB_OK) {
        /* Memory runs out for the statement; any other error is the
         * relation's, which reading it reports. */
        if (look.status == DB_NOMEM) p->status = look.status;
        else db_clear_error(p->stmt->db);
        return NULL;
    }
    if (info || !name) return NULL;
    key = name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || !db_is_function(*found) || db_is_procedure(*found) || !returns_table(p, (*found)->view_text))
        return NULL;
    return *found;
}

/* A table function's call in FROM (T326): name (args) or TABLE (name
 * (args)) [[AS] alias [(names)]]. The body's query is the derived table;
 * its parameters are bound from the arguments each time it is
 * materialized. The arguments are a one-row query of their own, read
 * as UNNEST reads its operands: like LATERAL, they may read the FROM
 * items before this one. refs: the arguments' outer references. */
static db_derived_t *function_source(parser_t *p, db_table_t *entry, char **alias, db_expr_t **refs)
{
    size_t begin[DB_MAX_COLUMNS], end[DB_MAX_COLUMNS], n, depth, start, size, i, given;
    char *names[DB_MAX_COLUMNS], *text, *at;
    function_def_t *def;
    db_derived_t *d, *a;
    db_call_t *call;
    db_scope_t scope;
    unnest_map_t map;
    parser_t q;
    int table_form;
    *refs = NULL;
    start = p->start;
    table_form = keyword(p, "table");
    if (table_form) { advance(p); expect(p, TK_LPAREN); }
    while (p->status == DB_OK && p->token != TK_LPAREN) advance(p);
    expect(p, TK_LPAREN);
    n = depth = 0;
    begin[0] = p->start;
    while (p->status == DB_OK && p->token != TK_END && !(p->token == TK_RPAREN && !depth && !n && begin[0] == p->start)) {
        if (p->token == TK_LPAREN || p->token == TK_LBRACKET) depth++;
        else if (depth && (p->token == TK_RPAREN || p->token == TK_RBRACKET)) depth--;
        else if (!depth && (p->token == TK_COMMA || p->token == TK_RPAREN)) {
            if (n == DB_MAX_COLUMNS - 1) { parse_fail(p, DB_LIMIT, "too many function arguments"); return NULL; }
            end[n] = p->start;
            if (end[n] == begin[n]) { parse_fail(p, DB_SYNTAX, "expected a function argument"); return NULL; }
            n++;
            if (p->token == TK_RPAREN) break;
            advance(p);
            begin[n] = p->start;
            continue;
        }
        advance(p);
    }
    expect(p, TK_RPAREN);
    if (table_form) expect(p, TK_RPAREN);
    if (p->status != DB_OK) return NULL;
    *alias = table_alias(p);
    given = 0;
    if (p->status == DB_OK && *alias && p->token == TK_LPAREN) given = derived_names(p, names);
    if (p->status == DB_OK && !*alias) {
        *alias = db_arena_copy(p->stmt, db_bare_name(entry->name), strlen(db_bare_name(entry->name)));
        if (!*alias) p->status = db_alloc_error(p->stmt->db);
    }
    if (p->status != DB_OK) return NULL;
    if (p->replacing && !strcmp(p->replacing, entry->name)) {
        parse_fail(p, DB_CONSTRAINT, "a function cannot call itself"); return NULL;
    }
    /* The definition, read again so each call has its own body. */
    def = (function_def_t *)db_arena_alloc(p->stmt, sizeof(*def));
    if (!def) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    def->name = entry->name;
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = entry->view_text + 9;
    q.size = strlen(q.sql);
    db_scope_enter(p->stmt->db, &scope, def->name);
    advance(&q);
    function_signature(&q, def);
    db_scope_leave(p->stmt->db, &scope);
    if (q.status != DB_OK) {
        p->status = q.status == DB_NOMEM ? q.status : db_fail(p->stmt->db, DB_CORRUPT, 0, "invalid stored function");
        return NULL;
    }
    if (n != def->count) {
        p->status = db_fail(p->stmt->db, DB_SYNTAX, start, "wrong number of function arguments"); return NULL;
    }
    if (given && given != def->table_count) {
        p->status = db_fail(p->stmt->db, DB_SYNTAX, start, "column names differ in number from the function's columns");
        return NULL;
    }
    depend(p, entry);
    db_require(p->stmt, entry->name, NULL, PRIV_EXECUTE);
    if (p->status != DB_OK) return NULL;
    d = table_body(p, def, q.sql, q.size, *alias, names, given);
    if (!d) {
        if (p->status != DB_NOMEM) db_function_error(p->stmt->db, entry->name, start);
        return NULL;
    }
    /* Each argument is assigned to its parameter, as for a scalar call. */
    call = d->call;
    call->name = db_arena_copy(p->stmt, entry->name, strlen(entry->name));
    call->types = (db_column_t *)db_arena_alloc(p->stmt, (def->count + 1) * sizeof(db_column_t));
    if (!call->name || !call->types) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memcpy(call->types, def->types, def->count * sizeof(db_column_t));
    for (i = 0; i < def->count; i++) {
        db_table_t **domain;
        db_stmt_t *rules;
        const char *key;
        if (!def->types[i].domain) continue;
        if (!call->domains) {
            call->domains = (db_stmt_t **)db_arena_alloc(p->stmt, def->count * sizeof(db_stmt_t *));
            if (!call->domains) { p->status = db_alloc_error(p->stmt->db); return NULL; }
        }
        key = def->types[i].domain;
        domain = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
        if (!domain || !db_is_domain(*domain)) { parse_fail(p, DB_NOT_FOUND, "unknown domain"); return NULL; }
        p->status = db_domain_rules(p->stmt->db, *domain, &rules);
        if (p->status != DB_OK) return NULL;
        if (ds_vec_push(&p->stmt->domain_rules, &rules) != DS_OK) {
            db_finalize(rules);
            p->status = db_alloc_error(p->stmt->db);
            return NULL;
        }
        call->domains[i] = rules;
    }
    call->count = def->count;
    call->null_input = def->null_input;
    if (d->query->uses_clock) p->stmt->uses_clock = 1;
    if (!n) return d;
    /* The arguments: (SELECT (a1), (a2), ...), positions mapped back. */
    size = 32;
    for (i = 0; i < n; i++) size += end[i] - begin[i] + 6;
    text = (char *)db_arena_alloc(p->stmt, size);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    at = append_word(text, "(SELECT ");
    map.count = n;
    map.start = start;
    for (i = 0; i < n; i++) {
        at = append_word(at, i ? ", (" : "(");
        map.at[i] = (size_t)(at - text);
        map.begin[i] = begin[i];
        map.size[i] = end[i] - begin[i];
        at = append_text(at, p->sql + begin[i], end[i] - begin[i], 0);
        at = append_word(at, ")");
    }
    append_word(at, ")");
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.scope = p->scope;
    q.replacing = p->replacing;
    q.in_function = p->in_function;
    q.correlate = p->correlate;
    advance(&q);
    expect(&q, TK_LPAREN);
    a = child_source(&q, 0);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "invalid function arguments");
    p->queries = q.queries;
    if (q.status != DB_OK) {
        p->stmt->db->error.offset = unnest_offset(&map, p->stmt->db->error.offset);
        p->status = q.status;
        return NULL;
    }
    unnest_offsets(a->query, &map);
    *refs = outer_operands(p, a, NULL);
    a->call_arguments = 1;
    d->call_args = a;
    d->correlated = a->correlated;
    return d;
}

/* A relation name, possibly qualified, then FOR (SYSTEM_TIME). */
/* FOR SYSTEM_TIME next, not a locking clause's FOR UPDATE or FOR SHARE. */
static int system_time_next(const parser_t *p)
{
    parser_t look;
    if (!keyword(p, "for")) return 0;
    look = *p;
    advance(&look);
    return keyword(&look, "system_time");
}

static int look_system_time(parser_t *p)
{
    parser_t look;
    look = *p;
    if (look.token != TK_NAME) return 0;
    advance(&look);
    if (look.token == TK_DOT) {
        advance(&look);
        advance(&look);
    }
    return system_time_next(&look);
}

/* name FOR SYSTEM_TIME {AS OF x | FROM x TO y | BETWEEN [ASYMMETRIC |
 * SYMMETRIC] x AND y | ALL} [[AS] alias] (SQL:2011 T180): every version of
 * a system-versioned table, the table's and its history's, read as a
 * derived table whose rows the bounds select when it is materialized. */
static db_derived_t *system_time_source(parser_t *p, const char *name, char **alias)
{
    parser_t q;
    db_derived_t *d, **tail;
    db_table_t **found;
    const char *key, *c;
    char *text, *at;
    size_t start, end, round;
    advance(p);
    expect_keyword(p, "system_time");
    if (p->status != DB_OK) return NULL;
    key = name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || !db_versioned(*found, &start, &end)) {
        parse_fail(p, DB_TYPE, "FOR SYSTEM_TIME needs a system-versioned table"); return NULL;
    }
    d = (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d));
    text = (char *)db_arena_alloc(p->stmt, 4 * strlen(name) + 64);
    if (!d || !text) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    if (take_keyword(p, "as")) {
        expect_keyword(p, "of");
        d->system_time = SYSTEM_TIME_AS_OF;
        if (p->status == DB_OK) d->system_bounds[0] = expression(p, 0);
    } else if (take_keyword(p, "from")) {
        d->system_time = SYSTEM_TIME_FROM;
        d->system_bounds[0] = expression(p, 0);
        expect_keyword(p, "to");
        if (p->status == DB_OK) d->system_bounds[1] = expression(p, 0);
    } else if (take_keyword(p, "between")) {
        d->system_time = SYSTEM_TIME_BETWEEN;
        d->symmetric = take_keyword(p, "symmetric");
        if (!d->symmetric) take_keyword(p, "asymmetric");
        /* Above AND, as in the BETWEEN predicate. */
        d->system_bounds[0] = expression(p, 41);
        expect_keyword(p, "and");
        if (p->status == DB_OK) d->system_bounds[1] = expression(p, 41);
    } else {
        expect_keyword(p, "all");
        d->system_time = SYSTEM_TIME_ALL;
    }
    if (p->status != DB_OK) return NULL;
    *alias = table_alias(p);
    if (p->status != DB_OK) return NULL;
    if (!*alias) *alias = (char *)name;
    /* SELECT * FROM "name" UNION ALL SELECT * FROM "name$history" */
    at = text;
    for (round = 0; round < 2; round++) {
        strcpy(at, round ? "\" UNION ALL SELECT * FROM \"" : "SELECT * FROM \"");
        at += strlen(at);
        for (c = name; *c; c++) {
            *at++ = *c;
            if (*c == '"') *at++ = '"';
        }
    }
    strcpy(at, "$history\"");
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->system_start = start;
    d->system_end = end;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.replacing = p->replacing;
    q.in_function = p->in_function;
    advance(&q);
    nested_query(&q, &d->query, 0);
    if (q.status == DB_OK && q.token != TK_END) q.status = db_fail(p->stmt->db, DB_SYNTAX, 0, "invalid relation");
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) return NULL;
    d->parameters = 0;
    if (d->query->uses_clock) p->stmt->uses_clock = 1;
    p->status = db_derived_schema(d, *alias, NULL, 0);
    return p->status == DB_OK ? d : NULL;
}

/* TABLESAMPLE {BERNOULLI | SYSTEM} (percent) [REPEATABLE (seed)] after a
 * base table: a predicate on the row's ROW_ID (SQL:2023 7.6, T613). */
static db_expr_t *sample_clause(parser_t *p, const char *alias, int base)
{
    db_expr_t *x, *row, *tail, *seed;
    int system;
    if (!base) { parse_fail(p, DB_SYNTAX, "TABLESAMPLE needs a base table"); return NULL; }
    if (take_keyword(p, "system")) system = 1;
    else { expect_keyword(p, "bernoulli"); system = 0; }
    x = node(p, OP_SAMPLE, p->start);
    row = node(p, OP_ROW_ID, p->start);
    if (!x || !row) return NULL;
    row->qualifier = (char *)alias;
    x->value.u.basic.integer = system;
    tail = NULL;
    add_arg(x, &tail, row);
    expect(p, TK_LPAREN);
    add_arg(x, &tail, expression(p, 0));
    expect(p, TK_RPAREN);
    if (take_keyword(p, "repeatable")) {
        expect(p, TK_LPAREN);
        seed = expression(p, 0);
        expect(p, TK_RPAREN);
    } else {
        seed = node(p, OP_LITERAL, p->start);
        if (seed) seed->value.type = DB_NULL;
    }
    add_arg(x, &tail, seed);
    p->stmt->uses_sample = 1;
    return p->status == DB_OK ? x : NULL;
}

static db_expr_t *conjoin(parser_t *p, db_expr_t *a, db_expr_t *b)
{
    db_expr_t *x;
    if (!a) return b;
    x = node(p, OP_AND, b ? b->offset : 0);
    if (!x) return NULL;
    x->left = a;
    x->right = b;
    return x;
}

/* ---- MATCH_RECOGNIZE ---- */

/* FIRST, LAST, PREV and NEXT (kind 1 to 4 in index), CLASSIFIER and
 * MATCH_NUMBER, inside MEASURES and DEFINE. The opening parenthesis is
 * the current token. */
static int pattern_call(parser_t *p, db_expr_t *expr)
{
    static const char *const navigation[] = {"first", "last", "prev", "next"};
    size_t kind;
    if (!strcmp(expr->name, "classifier") || !strcmp(expr->name, "match_number")) {
        expr->op = expr->name[0] == 'c' ? OP_MR_CLASSIFIER : OP_MR_MATCH_NUMBER;
        advance(p);
        expect(p, TK_RPAREN);
        return 1;
    }
    for (kind = 0; kind < 4 && strcmp(expr->name, navigation[kind]); kind++) {}
    if (kind == 4) return 0;
    advance(p);
    expr->op = OP_MR_NAV;
    expr->index = kind + 1;
    expr->left = expression(p, 0);
    if (p->status == DB_OK && p->token == TK_COMMA) {
        advance(p);
        expr->right = expression(p, 0);
    }
    expect(p, TK_RPAREN);
    return 1;
}

static int pattern_mask(const db_match_t *m, const char *name, unsigned long *mask)
{
    size_t i;
    for (i = 0; i < m->var_count; i++)
        if (!strcmp(m->var_names[i], name)) { *mask = 1UL << i; return 1; }
    for (i = 0; i < m->subset_count; i++)
        if (!strcmp(m->subset_names[i], name)) { *mask = m->subset_masks[i]; return 1; }
    return 0;
}

/* Compiling checks types on the statement's stack: keep it large enough. */
static int pattern_stack(parser_t *p, db_match_t *m)
{
    db_value_t *grown;
    if (m->stack_size >= m->ctx->nodes + 1) return 1;
    grown = (db_value_t *)db_calloc(m->ctx->db, m->ctx->nodes + 1, sizeof(db_value_t));
    if (!grown) { p->status = db_alloc_error(m->ctx->db); return 0; }
    db_free(m->ctx->db, m->ctx->stack);
    m->ctx->stack = grown;
    m->stack_size = m->ctx->nodes + 1;
    return 1;
}

static unsigned long universal_mask(const db_match_t *m)
{
    return (1UL << m->var_count) - 1;
}

static int input_column(const db_match_t *m, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&m->input_table->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at(&m->input_table->columns, i))->name, name)) return (int)i;
    return -1;
}

/* The one pattern variable a navigation or aggregate argument names, if
 * any; 0 when it names two. */
static int argument_variable(const db_expr_t *e, const char **found, size_t depth)
{
    const db_expr_t *arg;
    if (!e || depth > 4096) return 1;
    if ((e->op == OP_COLUMN || e->op == OP_STAR) && e->qualifier) {
        if (*found && strcmp(*found, e->qualifier)) return 0;
        *found = e->qualifier;
    }
    for (arg = e->left; arg; arg = arg->next)
        if (!argument_variable(arg, found, depth + 1)) return 0;
    return argument_variable(e->right, found, depth + 1);
}

static db_pattern_ref_t *new_ref(parser_t *p, const db_pattern_ref_t *from)
{
    db_pattern_ref_t *ref;
    ref = (db_pattern_ref_t *)db_arena_alloc(p->stmt, sizeof(*ref));
    if (!ref) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    *ref = *from;
    return ref;
}

/* A column of the row the locator names. */
static db_expr_t *located_column(parser_t *p, db_match_t *m, db_expr_t *e, const db_pattern_ref_t *locator)
{
    db_pattern_ref_t *ref;
    int column;
    column = input_column(m, e->name);
    if (column < 0) { p->status = db_fail(p->stmt->db, DB_NOT_FOUND, e->offset, "unknown column"); return NULL; }
    ref = new_ref(p, locator);
    if (!ref) return NULL;
    ref->column = (size_t)column;
    ref->type = ((db_column_t *)ds_vec_at(&m->input_table->columns, (size_t)column))->type;
    e->op = OP_MR_COLUMN;
    e->qualifier = NULL;
    e->index = 0;
    e->left = e->right = NULL;
    db_value_clear(&e->value);
    e->value.u.pattern = ref;
    return e;
}

static int disallowed(parser_t *p, const db_expr_t *e)
{
    const char *what;
    what = e->op == OP_SUBQUERY ? "subqueries are not supported in MATCH_RECOGNIZE" :
           e->op == OP_WINDOW ? "window functions are not supported in MATCH_RECOGNIZE" :
           e->op == OP_PARAM ? "parameters are not supported in MATCH_RECOGNIZE" :
           e->op == OP_ROW_ID ? "ROW_ID is not available in MATCH_RECOGNIZE" :
           e->op == OP_STAR ? "wildcard requires a select-list item" : NULL;
    if (!what) return 0;
    p->status = db_fail(p->stmt->db, e->op == OP_STAR ? DB_SYNTAX : DB_TYPE, e->offset, what);
    return 1;
}

/* Inside a navigation: every column and CLASSIFIER reads the located row. */
static db_expr_t *pattern_locate(parser_t *p, db_match_t *m, db_expr_t *e, const db_pattern_ref_t *locator,
                                 size_t depth)
{
    db_expr_t **link, *next;
    if (!e || p->status != DB_OK) return e;
    if (depth > 4096 || disallowed(p, e)) return NULL;
    if (e->op == OP_MR_NAV || e->op == OP_AGG || e->op == OP_MR_AGG) {
        p->status = db_fail(p->stmt->db, DB_SYNTAX, e->offset, "pattern navigations cannot be nested here");
        return NULL;
    }
    if (e->op == OP_COLUMN && e->name) return located_column(p, m, e, locator);
    if (e->op == OP_MR_CLASSIFIER) {
        e->value.u.pattern = new_ref(p, locator);
        return e->value.u.pattern ? e : NULL;
    }
    for (link = &e->left; *link && p->status == DB_OK; link = &(*link)->next) {
        next = (*link)->next;
        *link = pattern_locate(p, m, *link, locator, depth + 1);
        if (!*link) return NULL;
        (*link)->next = next;
    }
    if (e->right && p->status == DB_OK) e->right = pattern_locate(p, m, e->right, locator, depth + 1);
    return p->status == DB_OK ? e : NULL;
}

static int literal_offset(parser_t *p, const db_expr_t *e, size_t *out)
{
    if (!e) return 1;
    if (e->op != OP_LITERAL || e->value.type != DB_INTEGER || e->value.u.basic.integer < 0) {
        p->status = db_fail(p->stmt->db, DB_TYPE, e->offset, "a navigation offset must be a non-negative integer");
        return 0;
    }
    *out = (size_t)e->value.u.basic.integer;
    return 1;
}

/* FIRST, LAST, PREV and NEXT locate one row; an expression of its columns
 * is NULL when there is no such row. */
static db_expr_t *pattern_navigation(parser_t *p, db_match_t *m, db_expr_t *e, int measures)
{
    db_pattern_ref_t locator;
    db_expr_t *arg, *guard, *exists, *none;
    const char *name;
    size_t kind, offset;
    memset(&locator, 0, sizeof(locator));
    kind = e->index;
    arg = e->left;
    offset = kind <= 2 ? 0 : 1;
    if (!literal_offset(p, e->right, &offset)) return NULL;
    locator.final = e->final;
    locator.last = 1;
    if (kind >= 3 && arg && arg->op == OP_MR_NAV && arg->index <= 2) {
        /* PREV or NEXT of FIRST or LAST: a physical step from a logical row. */
        locator.last = arg->index == 2;
        if (!literal_offset(p, arg->right, &locator.offset)) return NULL;
        locator.final = locator.final || arg->final;
        arg = arg->left;
    } else if (kind <= 2) {
        locator.last = kind == 2;
        locator.offset = offset;
    }
    if (kind >= 3) locator.physical = kind == 3 ? -(long)offset : (long)offset;
    if (locator.final && !measures) {
        p->status = db_fail(p->stmt->db, DB_SYNTAX, e->offset, "FINAL is only allowed in MEASURES");
        return NULL;
    }
    name = NULL;
    if (!argument_variable(arg, &name, 0)) {
        p->status = db_fail(p->stmt->db, DB_TYPE, e->offset, "a navigation must read one pattern variable");
        return NULL;
    }
    locator.mask = universal_mask(m);
    if (name && !pattern_mask(m, name, &locator.mask)) {
        p->status = db_fail(p->stmt->db, DB_NOT_FOUND, e->offset, "unknown pattern variable");
        return NULL;
    }
    arg = pattern_locate(p, m, arg, &locator, 0);
    if (!arg) return NULL;
    if (arg->op == OP_MR_COLUMN || arg->op == OP_MR_CLASSIFIER || arg->op == OP_LITERAL) return arg;
    /* CASE WHEN the row exists THEN the expression END. */
    guard = node(p, OP_CASE, e->offset);
    exists = node(p, OP_MR_EXISTS, e->offset);
    none = node(p, OP_LITERAL, e->offset);
    if (!guard || !exists || !none) return NULL;
    exists->value.u.pattern = new_ref(p, &locator);
    if (!exists->value.u.pattern) return NULL;
    none->value.type = DB_NULL;
    guard->left = exists;
    exists->next = arg;
    arg->next = none;
    guard->index = 3;
    return guard;
}

static void strip_qualifiers(db_expr_t *e, size_t depth)
{
    db_expr_t *arg;
    if (!e || depth > 4096) return;
    if (e->op == OP_COLUMN) e->qualifier = NULL;
    for (arg = e->left; arg; arg = arg->next) strip_qualifiers(arg, depth + 1);
    strip_qualifiers(e->right, depth + 1);
}

static int pattern_free_of_navigation(parser_t *p, const db_expr_t *e, size_t depth)
{
    const db_expr_t *arg;
    if (!e) return 1;
    if (depth > 4096 || disallowed(p, e)) return 0;
    if (e->op == OP_MR_NAV || e->op == OP_AGG || e->op == OP_MR_CLASSIFIER || e->op == OP_MR_MATCH_NUMBER) {
        p->status = db_fail(p->stmt->db, DB_SYNTAX, e->offset, "an aggregate argument reads the rows' own columns");
        return 0;
    }
    for (arg = e->left; arg; arg = arg->next)
        if (!pattern_free_of_navigation(p, arg, depth + 1)) return 0;
    return pattern_free_of_navigation(p, e->right, depth + 1);
}

/* COUNT, SUM, AVG, MIN and MAX over the rows mapped to one variable. */
static db_expr_t *pattern_aggregate(parser_t *p, db_match_t *m, db_expr_t *e, int measures)
{
    db_pattern_ref_t ref;
    db_expr_t *arg;
    const char *name;
    int type;
    memset(&ref, 0, sizeof(ref));
    if (e->aggregate != AGG_COUNT && e->aggregate != AGG_SUM && e->aggregate != AGG_AVG &&
        e->aggregate != AGG_MIN && e->aggregate != AGG_MAX) {
        p->status = db_fail(p->stmt->db, DB_TYPE, e->offset,
                            "MATCH_RECOGNIZE aggregates are COUNT, SUM, AVG, MIN and MAX");
        return NULL;
    }
    if (e->distinct || e->right || e->value.u.order) {
        p->status = db_fail(p->stmt->db, DB_TYPE, e->offset,
                            "DISTINCT, FILTER and ordered aggregates are not supported in MATCH_RECOGNIZE");
        return NULL;
    }
    if (e->final && !measures) {
        p->status = db_fail(p->stmt->db, DB_SYNTAX, e->offset, "FINAL is only allowed in MEASURES");
        return NULL;
    }
    arg = e->left;
    name = NULL;
    if (!argument_variable(arg, &name, 0)) {
        p->status = db_fail(p->stmt->db, DB_TYPE, e->offset, "an aggregate must read one pattern variable");
        return NULL;
    }
    ref.mask = universal_mask(m);
    if (name && !pattern_mask(m, name, &ref.mask)) {
        p->status = db_fail(p->stmt->db, DB_NOT_FOUND, e->offset, "unknown pattern variable");
        return NULL;
    }
    ref.kind = e->aggregate;
    ref.final = e->final;
    if (arg && arg->op == OP_STAR) {
        if (e->aggregate != AGG_COUNT) {
            p->status = db_fail(p->stmt->db, DB_SYNTAX, e->offset, "wildcard requires COUNT");
            return NULL;
        }
        arg = NULL;
    }
    if (arg) {
        strip_qualifiers(arg, 0);
        if (!pattern_free_of_navigation(p, arg, 0) || !pattern_stack(p, m)) return NULL;
        p->status = db_program_new(p->stmt, arg, &ref.argument, 0, 0);
        if (p->status != DB_OK) return NULL;
    }
    p->status = db_aggregate_type(p->stmt->db, ref.kind, ref.argument ? ref.argument->type : DB_INTEGER,
                                  e->offset, &type);
    if (p->status != DB_OK) return NULL;
    ref.type = type;
    e->op = OP_MR_AGG;
    e->left = e->right = NULL;
    e->index = 0;
    db_value_clear(&e->value);
    e->value.u.pattern = new_ref(p, &ref);
    return e->value.u.pattern ? e : NULL;
}

static db_expr_t *pattern_rewrite(parser_t *p, db_match_t *m, db_expr_t *e, int measures, size_t depth)
{
    db_pattern_ref_t locator;
    db_expr_t **link, *next;
    if (!e || p->status != DB_OK) return e;
    if (depth > 4096 || disallowed(p, e)) return NULL;
    memset(&locator, 0, sizeof(locator));
    locator.last = 1;
    locator.mask = universal_mask(m);
    if (e->op == OP_COLUMN && e->name) {
        /* A.c is the last row mapped to A; c alone the last row so far. */
        if (e->qualifier && !pattern_mask(m, e->qualifier, &locator.mask)) {
            p->status = db_fail(p->stmt->db, DB_NOT_FOUND, e->offset, "unknown pattern variable");
            return NULL;
        }
        return located_column(p, m, e, &locator);
    }
    if (e->op == OP_MR_CLASSIFIER) {
        e->value.u.pattern = new_ref(p, &locator);
        return e->value.u.pattern ? e : NULL;
    }
    if (e->op == OP_MR_MATCH_NUMBER) {
        if (measures) return e;
        p->status = db_fail(p->stmt->db, DB_SYNTAX, e->offset, "MATCH_NUMBER is only allowed in MEASURES");
        return NULL;
    }
    if (e->op == OP_MR_NAV) return pattern_navigation(p, m, e, measures);
    if (e->op == OP_AGG) return pattern_aggregate(p, m, e, measures);
    for (link = &e->left; *link && p->status == DB_OK; link = &(*link)->next) {
        next = (*link)->next;
        *link = pattern_rewrite(p, m, *link, measures, depth + 1);
        if (!*link) return NULL;
        (*link)->next = next;
    }
    if (e->right && p->status == DB_OK) e->right = pattern_rewrite(p, m, e->right, measures, depth + 1);
    return p->status == DB_OK ? e : NULL;
}

/* An expression of MEASURES or DEFINE, compiled over the input's columns. */
static db_program_t *pattern_program(parser_t *p, db_match_t *m, int measures)
{
    db_stmt_t *outer;
    db_expr_t *e;
    db_program_t *program;
    outer = p->stmt;
    p->stmt = m->ctx;
    p->pattern = m;
    e = expression(p, 0);
    p->pattern = NULL;
    if (p->status == DB_OK && m->ctx->sources)
        p->status = db_fail(outer->db, DB_TYPE, 0, "subqueries are not supported in MATCH_RECOGNIZE");
    if (p->status == DB_OK) e = pattern_rewrite(p, m, e, measures, 0);
    program = NULL;
    if (p->status == DB_OK && pattern_stack(p, m)) p->status = db_program_new(m->ctx, e, &program, 0, 0);
    p->stmt = outer;
    return p->status == DB_OK ? program : NULL;
}

/* The next clause of MATCH_RECOGNIZE starts here: a measure may be
 * named ONE or AFTER, but not followed by what those clauses need. */
static int clause_start(const parser_t *p)
{
    static const char *const heads[][2] = {
        {"one", "row"}, {"all", "rows"}, {"after", "match"}, {"pattern", "("}, {"subset", ""}, {"define", ""}
    };
    parser_t next;
    size_t i;
    for (i = 0; i < sizeof(heads) / sizeof(heads[0]); i++) {
        if (!keyword(p, heads[i][0])) continue;
        if (!*heads[i][1]) return 1;
        next = *p;
        advance(&next);
        return heads[i][1][0] == '(' ? next.token == TK_LPAREN : keyword(&next, heads[i][1]);
    }
    return 0;
}

/* Skip one clause: up to the next clause or the closing parenthesis. */
static void skip_clause(parser_t *p)
{
    size_t depth;
    depth = 0;
    while (p->status == DB_OK && p->token != TK_END) {
        if (p->token == TK_LPAREN) depth++;
        else if (p->token == TK_RPAREN) { if (!depth) return; depth--; }
        else if (!depth && p->token == TK_NAME && clause_start(p)) return;
        advance(p);
    }
}

static void pattern_clause(parser_t *p, db_match_t *m)
{
    size_t open, close, depth, error_at;
    int quote;
    db_status_t status;
    if (p->token != TK_LPAREN) { parse_fail(p, DB_SYNTAX, "expected ( after PATTERN"); return; }
    open = p->start;
    depth = 0;
    quote = 0;
    for (close = open; close < p->size; close++) {
        int ch;
        ch = (unsigned char)p->sql[close];
        if (quote) { if (ch == quote) quote = 0; continue; }
        if (ch == '"' || ch == '\'') quote = ch;
        else if (ch == '(') depth++;
        else if (ch == ')' && !--depth) break;
    }
    if (close == p->size) { parse_fail(p, DB_SYNTAX, "expected ) after the row pattern"); return; }
    status = db_pattern_parse(p->stmt->db, p->sql + open + 1, close - open - 1, m, &error_at);
    if (status != DB_OK) {
        p->status = status;
        p->stmt->db->error.offset = open + 1 + error_at;
        return;
    }
    p->position = close + 1;
    advance(p);
}

static void match_clause(parser_t *p, db_derived_t *d)
{
    db_match_t *m;
    db_stmt_t *s;
    parser_t measures;
    char *name, *skip_name;
    size_t i, width;
    int have_measures, column_index;
    unsigned long mask;
    s = p->stmt;
    m = (db_match_t *)db_arena_alloc(s, sizeof(*m));
    if (!m) { p->status = db_alloc_error(s->db); return; }
    memset(m, 0, sizeof(*m));
    d->match = m;
    p->status = db_query_schema(d->query, "match_recognize", NULL, 0, &m->input_table);
    if (p->status == DB_OK) p->status = db_statement_new(s->db, &m->ctx);
    if (p->status != DB_OK) return;
    m->ctx->kind = ST_SELECT;
    m->ctx->table = m->input_table;
    m->ctx->alias = m->input_table->name;
    width = ds_vec_size(&m->input_table->columns);
    m->ctx->left_width = width;
    expect(p, TK_LPAREN);
    if (take_keyword(p, "partition")) {
        expect_keyword(p, "by");
        while (p->status == DB_OK) {
            name = identifier(p);
            if (p->status != DB_OK) return;
            column_index = input_column(m, name);
            if (column_index < 0) { parse_fail(p, DB_NOT_FOUND, "unknown PARTITION BY column"); return; }
            m->partition[m->partition_count++] = (size_t)column_index;
            if (p->token != TK_COMMA || m->partition_count == DB_MAX_COLUMNS) break;
            advance(p);
        }
    }
    if (take_keyword(p, "order")) {
        expect_keyword(p, "by");
        while (p->status == DB_OK) {
            db_match_key_t *key;
            name = identifier(p);
            if (p->status != DB_OK) return;
            column_index = input_column(m, name);
            if (column_index < 0) { parse_fail(p, DB_NOT_FOUND, "unknown ORDER BY column"); return; }
            key = &m->order[m->order_count++];
            key->column = (size_t)column_index;
            key->descending = take_keyword(p, "desc");
            if (!key->descending) take_keyword(p, "asc");
            key->nulls_first = !key->descending;
            if (take_keyword(p, "nulls")) {
                key->nulls_first = take_keyword(p, "first");
                if (!key->nulls_first) expect_keyword(p, "last");
            }
            if (p->token != TK_COMMA || m->order_count == DB_MAX_COLUMNS) break;
            advance(p);
        }
    }
    have_measures = 0;
    if (take_keyword(p, "measures")) {
        /* Measures name variables the pattern declares: read them last. */
        measures = *p;
        have_measures = 1;
        skip_clause(p);
    }
    m->rows = MATCH_ONE_ROW;
    if (take_keyword(p, "one")) {
        expect_keyword(p, "row");
        expect_keyword(p, "per");
        expect_keyword(p, "match");
    } else if (take_keyword(p, "all")) {
        expect_keyword(p, "rows");
        expect_keyword(p, "per");
        expect_keyword(p, "match");
        m->rows = MATCH_ALL_ROWS;
        if (take_keyword(p, "show")) {
            expect_keyword(p, "empty");
            expect_keyword(p, "matches");
        } else if (take_keyword(p, "omit")) {
            expect_keyword(p, "empty");
            expect_keyword(p, "matches");
            m->rows = MATCH_ALL_OMIT_EMPTY;
        } else if (take_keyword(p, "with")) {
            expect_keyword(p, "unmatched");
            expect_keyword(p, "rows");
            m->rows = MATCH_ALL_UNMATCHED;
        }
    }
    m->skip = SKIP_PAST_LAST;
    skip_name = NULL;
    if (take_keyword(p, "after")) {
        expect_keyword(p, "match");
        expect_keyword(p, "skip");
        if (take_keyword(p, "past")) {
            expect_keyword(p, "last");
            expect_keyword(p, "row");
        } else {
            expect_keyword(p, "to");
            if (take_keyword(p, "next")) {
                expect_keyword(p, "row");
                m->skip = SKIP_NEXT_ROW;
            } else {
                m->skip = take_keyword(p, "first") ? SKIP_TO_FIRST : (take_keyword(p, "last"), SKIP_TO_LAST);
                skip_name = identifier(p);
            }
        }
    }
    expect_keyword(p, "pattern");
    if (p->status != DB_OK) return;
    pattern_clause(p, m);
    if (p->status == DB_OK && take_keyword(p, "subset")) {
        while (p->status == DB_OK) {
            name = identifier(p);
            if (p->status != DB_OK) return;
            if (pattern_mask(m, name, &mask)) { parse_fail(p, DB_CONSTRAINT, "duplicate pattern variable"); return; }
            if (m->subset_count == DB_MAX_PATTERN_VARS || strlen(name) > 63) {
                parse_fail(p, DB_LIMIT, "too many pattern variables"); return;
            }
            expect(p, TK_EQ);
            expect(p, TK_LPAREN);
            m->subset_masks[m->subset_count] = 0;
            while (p->status == DB_OK) {
                char *member;
                member = identifier(p);
                if (p->status != DB_OK) return;
                for (i = 0; i < m->var_count && strcmp(m->var_names[i], member); i++) {}
                if (i == m->var_count) { parse_fail(p, DB_NOT_FOUND, "a subset lists pattern variables"); return; }
                m->subset_masks[m->subset_count] |= 1UL << i;
                if (p->token != TK_COMMA) break;
                advance(p);
            }
            expect(p, TK_RPAREN);
            strcpy(m->subset_names[m->subset_count++], name);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
    }
    expect_keyword(p, "define");
    while (p->status == DB_OK) {
        name = identifier(p);
        if (p->status != DB_OK) return;
        for (i = 0; i < m->var_count && strcmp(m->var_names[i], name); i++) {}
        if (i == m->var_count) { parse_fail(p, DB_NOT_FOUND, "DEFINE names a variable the pattern does not use"); return; }
        if (m->define[i]) { parse_fail(p, DB_CONSTRAINT, "a pattern variable is defined twice"); return; }
        expect_keyword(p, "as");
        if (p->status != DB_OK) return;
        m->define[i] = pattern_program(p, m, 0);
        if (p->status != DB_OK) return;
        if (m->define[i]->type != DB_BOOLEAN && m->define[i]->type != DB_NULL) {
            parse_fail(p, DB_TYPE, "DEFINE requires a BOOLEAN condition"); return;
        }
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    if (skip_name) {
        size_t at;
        at = p->start;
        if (!pattern_mask(m, skip_name, &m->skip_mask)) {
            p->status = db_fail(s->db, DB_NOT_FOUND, at, "AFTER MATCH SKIP names an unknown pattern variable");
            return;
        }
    }
    db_match_locality(m);
    if (m->rows == MATCH_ALL_UNMATCHED && (m->skip != SKIP_PAST_LAST || db_pattern_excludes(m->pattern))) {
        parse_fail(p, DB_SYNTAX, "WITH UNMATCHED ROWS needs AFTER MATCH SKIP PAST LAST ROW and no exclusions");
        return;
    }
    if (have_measures) {
        while (measures.status == DB_OK) {
            db_program_t *program;
            if (m->measure_count == DB_MAX_COLUMNS) { parse_fail(&measures, DB_LIMIT, "too many measures"); break; }
            program = pattern_program(&measures, m, 1);
            if (measures.status != DB_OK) break;
            if (!take_keyword(&measures, "as")) {
                parse_fail(&measures, DB_SYNTAX, "a measure needs a name");
                break;
            }
            name = identifier(&measures);
            m->measures[m->measure_count] = program;
            m->measure_names[m->measure_count++] = name;
            if (measures.token != TK_COMMA) break;
            advance(&measures);
        }
        if (measures.status != DB_OK) { p->status = measures.status; return; }
    }
    /* Output: PARTITION BY columns, then for ALL ROWS the ORDER BY columns,
     * the measures and the other input columns. */
    {
        unsigned char used[DB_MAX_COLUMNS];
        memset(used, 0, sizeof(used));
        m->output_count = 0;
        for (i = 0; i < m->partition_count; i++) {
            if (used[m->partition[i]]) continue;
            used[m->partition[i]] = 1;
            m->output[m->output_count++] = m->partition[i];
        }
        for (i = 0; m->rows != MATCH_ONE_ROW && i < m->order_count; i++) {
            if (used[m->order[i].column]) continue;
            used[m->order[i].column] = 1;
            m->output[m->output_count++] = m->order[i].column;
        }
        for (i = 0; i < m->measure_count; i++) m->output[m->output_count++] = DB_NONE - i;
        for (i = 0; m->rows != MATCH_ONE_ROW && i < width; i++)
            if (!used[i]) m->output[m->output_count++] = i;
        pattern_stack(p, m);
    }
}

/* MATCH_RECOGNIZE follows the FROM item that starts here. */
static int match_follows(const parser_t *p)
{
    static const char *const stops[] = {
        "where", "group", "having", "window", "qualify", "order", "union", "intersect", "except", "limit",
        "offset", "fetch", "returning", "join", "inner", "left", "right", "full", "cross", "natural", "semi",
        "anti", "on", "using"
    };
    parser_t q;
    size_t depth, i, k;
    const char *word;
    word = "match_recognize";
    for (i = p->start; i + 15 <= p->size; i++) {
        for (k = 0; k < 15 && lower_ascii((unsigned char)p->sql[i + k]) == word[k]; k++) {}
        if (k == 15) break;
    }
    if (i + 15 > p->size) return 0;
    q = *p;
    depth = 0;
    while (q.status == DB_OK && q.token != TK_END && q.token != TK_SEMI) {
        if (q.token == TK_LPAREN) depth++;
        else if (q.token == TK_RPAREN) { if (!depth) return 0; depth--; }
        else if (!depth && q.token == TK_COMMA) return 0;
        else if (!depth && q.token == TK_NAME && !q.quoted) {
            if (keyword(&q, "match_recognize")) return 1;
            if (pivot_keyword(&q)) return 0;
            for (i = 0; i < sizeof(stops) / sizeof(stops[0]); i++) if (keyword(&q, stops[i])) return 0;
        }
        advance(&q);
    }
    return 0;
}

/* The FROM item becomes SELECT * FROM item, read by MATCH_RECOGNIZE. */
static void match_source(parser_t *p)
{
    db_stmt_t *s, *input;
    db_derived_t *d, **tail;
    db_projection_t projection;
    db_column_t columns[2 * DB_MAX_COLUMNS];
    db_match_t *m;
    char *alias;
    size_t i, j, k;
    s = p->stmt;
    d = (db_derived_t *)db_arena_alloc(s, sizeof(*d));
    if (!d) { p->status = db_alloc_error(s->db); return; }
    tail = &s->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&s->parameters);
    if (p->query_depth >= 32 || ++p->queries > 64) { parse_fail(p, DB_LIMIT, "too many nested queries"); return; }
    p->status = db_statement_new(s->db, &d->query);
    if (p->status != DB_OK) return;
    input = d->query;
    p->query_depth++;
    p->stmt = input;
    input->kind = ST_SELECT;
    input->star = 1;
    memset(&projection, 0, sizeof(projection));
    projection.name = "*";
    projection.expr = node(p, OP_STAR, p->start);
    if (projection.expr && ds_vec_push(&input->projections, &projection) != DS_OK)
        p->status = db_alloc_error(s->db);
    p->match_input = 1;
    if (p->status == DB_OK) from_clause(p);
    p->match_input = 0;
    if (p->status == DB_OK && input->sample_filter) input->where = conjoin(p, input->where, input->sample_filter);
    if (p->status == DB_OK) p->status = db_compile(input);
    p->stmt = s;
    p->query_depth--;
    if (p->status != DB_OK) return;
    d->parameters = db_parameter_count(input);
    if (input->uses_clock) s->uses_clock = 1;
    expect_keyword(p, "match_recognize");
    if (p->status == DB_OK) match_clause(p, d);
    if (p->status != DB_OK) return;
    alias = table_alias(p);
    if (p->status != DB_OK) return;
    if (!alias) alias = db_arena_copy(s, "match_recognize", 15);
    if (!alias) { p->status = db_alloc_error(s->db); return; }
    m = d->match;
    if (!m->output_count) {
        p->status = db_fail(s->db, DB_SYNTAX, 0, "ONE ROW PER MATCH needs PARTITION BY or MEASURES");
        return;
    }
    for (i = 0; i < m->output_count; i++) {
        k = m->output[i];
        if (k < DB_NONE - DB_MAX_COLUMNS) columns[i] = *(db_column_t *)ds_vec_at(&m->input_table->columns, k);
        else db_match_column(m, DB_NONE - k, &columns[i]);
        for (j = 0; j < i; j++)
            if (!strcmp(columns[j].name, columns[i].name)) {
                p->status = db_fail(s->db, DB_CONSTRAINT, 0, "duplicate column name in MATCH_RECOGNIZE output");
                return;
            }
    }
    p->status = db_make_table(s->db, alias, columns, m->output_count, &d->table);
    if (p->status != DB_OK) return;
    s->left_derived = d;
    s->table_name = alias;
    s->alias = alias;
}

/* ---- PIVOT and UNPIVOT ------------------------------------------------- */

/* Generated SQL text, grown on the heap. */
/* PIVOT ( or UNPIVOT [INCLUDE | EXCLUDE] NULLS ( comes next. */
static int pivot_keyword(const parser_t *p)
{
    parser_t look;
    if (!keyword(p, "pivot") && !keyword(p, "unpivot")) return 0;
    look = *p;
    advance(&look);
    if (look.token == TK_LPAREN) return 1;
    return keyword(p, "unpivot") && (keyword(&look, "include") || keyword(&look, "exclude"));
}

/* The FROM items before a PIVOT or UNPIVOT are its input. They come first
 * in the FROM clause, joined by JOIN but not by commas. */
static int pivot_follows(const parser_t *p)
{
    static const char *const stops[] = {
        "where", "group", "having", "window", "qualify", "order", "union", "intersect", "except", "limit",
        "offset", "fetch", "returning", "match_recognize"
    };
    parser_t q;
    size_t depth, i, k;
    for (i = p->start; i + 5 <= p->size; i++) {
        for (k = 0; k < 5 && lower_ascii((unsigned char)p->sql[i + k]) == "pivot"[k]; k++) {}
        if (k == 5) break;
    }
    if (i + 5 > p->size) return 0;
    q = *p;
    depth = 0;
    while (q.status == DB_OK && q.token != TK_END && q.token != TK_SEMI) {
        if (q.token == TK_LPAREN) depth++;
        else if (q.token == TK_RPAREN) { if (!depth) return 0; depth--; }
        else if (!depth && q.token == TK_COMMA) return 0;
        else if (!depth && q.token == TK_NAME && !q.quoted) {
            if (pivot_keyword(&q)) return 1;
            for (i = 0; i < sizeof(stops) / sizeof(stops[0]); i++) if (keyword(&q, stops[i])) return 0;
        }
        advance(&q);
    }
    return 0;
}

/* The input column a name token names, or DB_NONE. */
static size_t pivot_column(parser_t *p, const db_table_t *input)
{
    char *name;
    size_t i;
    if (p->token != TK_NAME) return DB_NONE;
    name = token_text(p, NULL);
    if (!name) return DB_NONE;
    for (i = 0; i < ds_vec_size(&input->columns); i++)
        if (!strcmp(((db_column_t *)ds_vec_at((ds_vec_t *)&input->columns, i))->name, name)) return i;
    return DB_NONE;
}

/* Skip one balanced token run to a top-level comma, right parenthesis or
 * one of the words; mark the input columns its names read. */
static void pivot_span(parser_t *p, const db_table_t *input, unsigned char *used, const char *const *words,
                       size_t count, size_t *begin, size_t *end)
{
    size_t depth, pending, i;
    *begin = *end = p->start;
    depth = 0;
    pending = DB_NONE;
    while (p->status == DB_OK && p->token != TK_END) {
        if (!depth && (p->token == TK_COMMA || p->token == TK_RPAREN)) break;
        if (!depth && p->token == TK_NAME && !p->quoted) {
            for (i = 0; i < count && !keyword(p, words[i]); i++) {}
            if (i < count) break;
        }
        if (p->token == TK_PARAMETER || p->token == TK_COLON) {
            parse_fail(p, DB_SYNTAX, "PIVOT and UNPIVOT cannot contain parameters"); return;
        }
        /* A name is a column unless a call or a qualifier follows it. */
        if (pending != DB_NONE && p->token != TK_LPAREN && p->token != TK_DOT) used[pending] = 1;
        pending = DB_NONE;
        if (p->token == TK_NAME && used) pending = pivot_column(p, input);
        if (p->token == TK_LPAREN || p->token == TK_LBRACKET) depth++;
        else if (p->token == TK_RPAREN || p->token == TK_RBRACKET) depth--;
        *end = p->end;
        advance(p);
    }
    if (pending != DB_NONE && p->token != TK_LPAREN && p->token != TK_DOT) used[pending] = 1;
    if (p->status == DB_OK && *end <= *begin) parse_fail(p, DB_SYNTAX, "expected an expression");
}

/* The source text from begin to end. */
static char *pivot_text(parser_t *p, size_t begin, size_t end)
{
    char *text;
    text = db_arena_copy(p->stmt, p->sql + begin, end - begin);
    if (!text) p->status = db_alloc_error(p->stmt->db);
    return text;
}

/* An output column's name for an IN value written begin..end: a string's
 * characters, a row's names joined by '_', otherwise the text itself. */
static char *pivot_value_name(parser_t *p, size_t begin, size_t end)
{
    parser_t q;
    text_buffer_t b;
    char *name;
    size_t depth, from, last;
    int row;
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = p->sql;
    q.size = end;
    q.position = begin;
    advance(&q);
    if (q.token == TK_STRING && q.end == end) return token_text(&q, NULL);
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    row = q.token == TK_LPAREN;
    if (row) advance(&q);
    from = q.start;
    last = from;
    depth = 0;
    while (q.status == DB_OK && q.token != TK_END) {
        if (row && !depth && (q.token == TK_COMMA || q.token == TK_RPAREN)) {
            name = pivot_value_name(p, from, last);
            if (!name) break;
            if (b.size) text_put(&b, "_");
            text_put(&b, name);
            if (q.token == TK_RPAREN) break;
            advance(&q);
            from = last = q.start;
            continue;
        }
        if (q.token == TK_LPAREN) depth++;
        else if (q.token == TK_RPAREN) depth--;
        last = q.end;
        advance(&q);
    }
    if (!row) {
        db_free(b.db, b.data);
        return pivot_text(p, begin, end);
    }
    if (b.failed || !b.data) {
        db_free(b.db, b.data);
        p->status = db_alloc_error(p->stmt->db);
        return NULL;
    }
    name = db_arena_copy(p->stmt, b.data, b.size);
    db_free(b.db, b.data);
    if (!name) p->status = db_alloc_error(p->stmt->db);
    return name;
}

typedef struct pivot_parse {
    size_t aggregates, values, fors;
    size_t call[DB_MAX_COLUMNS][2];         /* The aggregate call, FILTER apart. */
    size_t filter[DB_MAX_COLUMNS][2];       /* Its FILTER condition, or 0, 0. */
    char *aggregate_name[DB_MAX_COLUMNS];
    char *value[DB_MAX_COLUMNS];            /* An IN value as SQL text. */
    char *value_name[DB_MAX_COLUMNS];
    char *fors_names[DB_MAX_COLUMNS];
} pivot_parse_t;

/* PIVOT ( aggregate [AS name] [, ...] FOR column | (column, ...)
 *         IN ( value [AS name] [, ...] ) ): each aggregate once per IN
 * value, its rows those whose FOR columns equal the value, grouped by the
 * input columns the clause does not name. */
static void pivot_clause(parser_t *p, const db_table_t *input, unsigned char *used, pivot_parse_t *v)
{
    static const char *const call_end[] = { "as", "for", "filter" };
    static const char *const value_end[] = { "as" };
    size_t begin, end, i;
    parser_t look;
    expect(p, TK_LPAREN);
    while (p->status == DB_OK) {
        if (v->aggregates == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many PIVOT aggregates"); return; }
        look = *p;
        if (p->token != TK_NAME || (advance(&look), look.token != TK_LPAREN)) {
            parse_fail(p, DB_SYNTAX, "PIVOT expects an aggregate function call"); return;
        }
        v->aggregate_name[v->aggregates] = token_text(p, NULL);
        pivot_span(p, input, used, call_end, 3, &begin, &end);
        if (p->status != DB_OK) return;
        v->call[v->aggregates][0] = begin;
        v->call[v->aggregates][1] = end;
        v->filter[v->aggregates][0] = v->filter[v->aggregates][1] = 0;
        if (take_keyword(p, "filter")) {
            expect(p, TK_LPAREN);
            expect_keyword(p, "where");
            if (p->status != DB_OK) return;
            pivot_span(p, input, used, NULL, 0, &begin, &end);
            v->filter[v->aggregates][0] = begin;
            v->filter[v->aggregates][1] = end;
            expect(p, TK_RPAREN);
        }
        if (take_keyword(p, "as") || (p->token == TK_NAME && !keyword(p, "for")))
            v->aggregate_name[v->aggregates] = identifier(p);
        if (p->status != DB_OK) return;
        v->aggregates++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect_keyword(p, "for");
    if (p->status != DB_OK) return;
    if (p->token == TK_LPAREN) {
        advance(p);
        while (p->status == DB_OK) {
            if (v->fors == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many PIVOT columns"); return; }
            i = pivot_column(p, input);
            v->fors_names[v->fors++] = identifier(p);
            if (p->status != DB_OK) return;
            if (i == DB_NONE) { parse_fail(p, DB_NOT_FOUND, "unknown PIVOT column"); return; }
            used[i] = 1;
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    } else {
        i = pivot_column(p, input);
        v->fors_names[v->fors++] = identifier(p);
        if (p->status != DB_OK) return;
        if (i == DB_NONE) { parse_fail(p, DB_NOT_FOUND, "unknown PIVOT column"); return; }
        used[i] = 1;
    }
    expect_keyword(p, "in");
    expect(p, TK_LPAREN);
    while (p->status == DB_OK) {
        if (v->values == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many PIVOT values"); return; }
        look = *p;
        advance(&look);
        if (p->token == TK_LBRACKET) {
            /* [name]: the name is the value, as SQL Server writes it. */
            begin = p->end;
            while (p->status == DB_OK && p->token != TK_END && p->token != TK_RBRACKET) advance(p);
            end = p->start;
            expect(p, TK_RBRACKET);
            if (p->status != DB_OK) return;
            v->value_name[v->values] = pivot_text(p, begin, end);
            v->value[v->values] = NULL;
        } else if (p->token == TK_NAME && !keyword(p, "true") && !keyword(p, "false") && !keyword(p, "null") &&
                   !keyword(p, "unknown") && (look.token == TK_COMMA || look.token == TK_RPAREN || keyword(&look, "as"))) {
            /* A bare name is the value too, its case kept. */
            v->value_name[v->values] = p->quoted ? token_text(p, NULL) : pivot_text(p, p->start, p->end);
            v->value[v->values] = NULL;
            advance(p);
        } else {
            pivot_span(p, input, NULL, value_end, 1, &begin, &end);
            if (p->status != DB_OK) return;
            v->value[v->values] = pivot_text(p, begin, end);
            v->value_name[v->values] = pivot_value_name(p, begin, end);
        }
        if (take_keyword(p, "as")) v->value_name[v->values] = identifier(p);
        if (p->status != DB_OK) return;
        if (!v->value_name[v->values]) { p->status = db_alloc_error(p->stmt->db); return; }
        v->values++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    expect(p, TK_RPAREN);
}

/* The SELECT that pivots the input named input_name. */
static void pivot_query(parser_t *p, text_buffer_t *b, const db_table_t *input, const unsigned char *used,
                        const pivot_parse_t *v, const char *from)
{
    size_t i, j, k, width, groups;
    char *name;
    const char *separator;
    width = ds_vec_size(&input->columns);
    text_put(b, "SELECT ");
    separator = "";
    groups = 0;
    for (i = 0; i < width; i++) {
        if (used[i]) continue;
        text_put(b, separator);
        text_quoted(b, ((db_column_t *)ds_vec_at((ds_vec_t *)&input->columns, i))->name, '"');
        separator = ", ";
        groups++;
    }
    if (groups + v->values * v->aggregates > DB_MAX_COLUMNS) {
        parse_fail(p, DB_LIMIT, "too many PIVOT columns"); return;
    }
    for (j = 0; j < v->values; j++) {
        for (k = 0; k < v->aggregates; k++) {
            text_put(b, separator);
            separator = ", ";
            text_add(b, p->sql + v->call[k][0], v->call[k][1] - v->call[k][0]);
            text_put(b, " FILTER (WHERE ");
            if (v->filter[k][1]) {
                text_put(b, "(");
                text_add(b, p->sql + v->filter[k][0], v->filter[k][1] - v->filter[k][0]);
                text_put(b, ") AND ");
            }
            if (v->fors > 1) text_put(b, "(");
            for (i = 0; i < v->fors; i++) {
                if (i) text_put(b, ", ");
                text_quoted(b, v->fors_names[i], '"');
            }
            text_put(b, v->fors > 1 ? ") = " : " = ");
            if (v->value[j] && v->fors > 1) text_put(b, v->value[j]);
            else if (v->value[j]) {
                text_put(b, "(");
                text_put(b, v->value[j]);
                text_put(b, ")");
            } else text_quoted(b, v->value_name[j], '\'');
            text_put(b, ") AS ");
            if (v->aggregates == 1) text_quoted(b, v->value_name[j], '"');
            else {
                size_t n;
                n = strlen(v->value_name[j]) + strlen(v->aggregate_name[k]) + 2;
                name = (char *)db_arena_alloc(p->stmt, n);
                if (!name) { p->status = db_alloc_error(p->stmt->db); return; }
                sprintf(name, "%s_%s", v->value_name[j], v->aggregate_name[k]);
                text_quoted(b, name, '"');
            }
        }
    }
    text_put(b, " FROM ");
    text_put(b, from);
    if (groups) {
        text_put(b, " GROUP BY ");
        separator = "";
        for (i = 0; i < width; i++) {
            if (used[i]) continue;
            text_put(b, separator);
            text_quoted(b, ((db_column_t *)ds_vec_at((ds_vec_t *)&input->columns, i))->name, '"');
            separator = ", ";
        }
    }
}

/* UNPIVOT [INCLUDE | EXCLUDE NULLS] ( value | (value, ...) FOR name
 *     IN ( column | (column, ...) [AS literal] [, ...] ) ): one row per
 * input row and IN item, the item's columns as the values and its literal
 * (by default its column names) as name; rows of only nulls are left out
 * unless INCLUDE NULLS. */
static void unpivot_query(parser_t *p, text_buffer_t *b, const db_table_t *input, const char *from,
                          const char *qualifier)
{
    static const char *const literal_end[] = { "as" };
    char *values[DB_MAX_COLUMNS], *name_column, *columns[DB_MAX_COLUMNS];
    unsigned char used[DB_MAX_COLUMNS];
    size_t value_count, items, width, i, k, begin, end, first;
    int include, row;
    const char *separator, *lateral;
    text_buffer_t rows;
    lateral = "unpivot values";
    width = ds_vec_size(&input->columns);
    memset(used, 0, sizeof(used));
    include = 0;
    if (take_keyword(p, "include")) { expect_keyword(p, "nulls"); include = 1; }
    else if (take_keyword(p, "exclude")) expect_keyword(p, "nulls");
    expect(p, TK_LPAREN);
    value_count = 0;
    if (p->token == TK_LPAREN) {
        advance(p);
        while (p->status == DB_OK) {
            if (value_count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many UNPIVOT columns"); return; }
            values[value_count++] = identifier(p);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    } else values[value_count++] = identifier(p);
    expect_keyword(p, "for");
    name_column = identifier(p);
    expect_keyword(p, "in");
    expect(p, TK_LPAREN);
    if (p->status != DB_OK) return;
    memset(&rows, 0, sizeof(rows));
    rows.db = p->stmt->db;
    items = 0;
    while (p->status == DB_OK) {
        size_t count;
        row = p->token == TK_LPAREN;
        if (row) advance(p);
        count = 0;
        while (p->status == DB_OK) {
            if (count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many UNPIVOT columns"); break; }
            k = pivot_column(p, input);
            columns[count] = identifier(p);
            if (p->status != DB_OK) break;
            if (k == DB_NONE) { parse_fail(p, DB_NOT_FOUND, "unknown UNPIVOT column"); break; }
            if (used[k]) { parse_fail(p, DB_CONSTRAINT, "an UNPIVOT column is named twice"); break; }
            used[k] = 1;
            columns[count] = ((db_column_t *)ds_vec_at((ds_vec_t *)&input->columns, k))->name;
            count++;
            if (!row || p->token != TK_COMMA) break;
            advance(p);
        }
        if (row) expect(p, TK_RPAREN);
        if (p->status == DB_OK && count != value_count)
            parse_fail(p, DB_SYNTAX, "an UNPIVOT item has as many columns as values");
        if (p->status != DB_OK) break;
        text_put(&rows, items ? ", (" : "(");
        if (take_keyword(p, "as")) {
            pivot_span(p, input, NULL, literal_end, 0, &begin, &end);
            if (p->status != DB_OK) break;
            text_add(&rows, p->sql + begin, end - begin);
        } else {
            text_buffer_t label;
            memset(&label, 0, sizeof(label));
            label.db = p->stmt->db;
            for (i = 0; i < count; i++) {
                if (i) text_put(&label, "_");
                text_put(&label, columns[i]);
            }
            if (label.failed) { rows.failed = 1; db_free(label.db, label.data); break; }
            text_quoted(&rows, label.data, '\'');
            db_free(label.db, label.data);
        }
        for (i = 0; i < count; i++) {
            text_put(&rows, ", ");
            text_quoted(&rows, qualifier, '"');
            text_put(&rows, ".");
            text_quoted(&rows, columns[i], '"');
        }
        text_put(&rows, ")");
        items++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    expect(p, TK_RPAREN);
    if (p->status != DB_OK || rows.failed) {
        db_free(rows.db, rows.data);
        if (p->status == DB_OK) p->status = db_alloc_error(p->stmt->db);
        return;
    }
    text_put(b, "SELECT ");
    separator = "";
    first = 0;
    for (i = 0; i < width; i++) {
        if (used[i]) continue;
        text_put(b, separator);
        text_quoted(b, qualifier, '"');
        text_put(b, ".");
        text_quoted(b, ((db_column_t *)ds_vec_at((ds_vec_t *)&input->columns, i))->name, '"');
        separator = ", ";
        first++;
    }
    if (first + 1 + value_count > DB_MAX_COLUMNS) {
        db_free(rows.db, rows.data);
        parse_fail(p, DB_LIMIT, "too many UNPIVOT columns");
        return;
    }
    for (i = 0; i <= value_count; i++) {
        text_put(b, separator);
        separator = ", ";
        text_quoted(b, lateral, '"');
        text_put(b, ".");
        text_quoted(b, i ? values[i - 1] : name_column, '"');
    }
    text_put(b, " FROM ");
    text_put(b, from);
    text_put(b, " CROSS JOIN LATERAL (VALUES ");
    text_add(b, rows.data, rows.size);
    db_free(rows.db, rows.data);
    text_put(b, ") AS ");
    text_quoted(b, lateral, '"');
    text_put(b, " (");
    for (i = 0; i <= value_count; i++) {
        if (i) text_put(b, ", ");
        text_quoted(b, i ? values[i - 1] : name_column, '"');
    }
    text_put(b, ")");
    if (!include) {
        text_put(b, " WHERE ");
        for (i = 0; i < value_count; i++) {
            if (i) text_put(b, " OR ");
            text_quoted(b, lateral, '"');
            text_put(b, ".");
            text_quoted(b, values[i], '"');
            text_put(b, " IS NOT NULL");
        }
    }
}

/* Whether SQL text holds a comment, which would hide text after it. */
static int text_has_comment(const char *text, size_t size)
{
    size_t i;
    for (i = 0; i + 1 < size; i++)
        if ((text[i] == '-' && text[i + 1] == '-') || (text[i] == '/' && text[i + 1] == '*')) return 1;
    return 0;
}

/* The FROM items before PIVOT or UNPIVOT become a named query, read by
 * the SELECT the clause stands for: a derived table in their place. A
 * single table is read as written instead, the query compiled only for
 * its columns. */
static void pivot_source(parser_t *p)
{
    db_stmt_t *s, *input;
    db_derived_t *d, *out, **tail;
    db_projection_t projection;
    pivot_parse_t *v;
    unsigned char used[DB_MAX_COLUMNS];
    text_buffer_t b;
    parser_t q;
    char *alias, *text, *from;
    const char *qualifier, *input_name;
    size_t start, item, end;
    int unpivot, direct;
    s = p->stmt;
    input_name = "pivot input";
    item = p->start;
    d = (db_derived_t *)db_arena_alloc(s, sizeof(*d));
    if (!d) { p->status = db_alloc_error(s->db); return; }
    tail = &s->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&s->parameters);
    if (p->query_depth >= 32 || ++p->queries > 64) { parse_fail(p, DB_LIMIT, "too many nested queries"); return; }
    p->status = db_statement_new(s->db, &d->query);
    if (p->status != DB_OK) return;
    input = d->query;
    p->query_depth++;
    p->stmt = input;
    input->kind = ST_SELECT;
    input->star = 1;
    memset(&projection, 0, sizeof(projection));
    projection.name = "*";
    projection.expr = node(p, OP_STAR, p->start);
    if (projection.expr && ds_vec_push(&input->projections, &projection) != DS_OK)
        p->status = db_alloc_error(s->db);
    p->pivot_input = 1;
    if (p->status == DB_OK) from_clause(p);
    p->pivot_input = 0;
    if (p->status == DB_OK && input->sample_filter) input->where = conjoin(p, input->where, input->sample_filter);
    if (p->status == DB_OK) p->status = db_compile(input);
    p->stmt = s;
    p->query_depth--;
    if (p->status != DB_OK) return;
    d->parameters = db_parameter_count(input);
    if (input->uses_clock) s->uses_clock = 1;
    p->status = db_derived_schema(d, (char *)input_name, NULL, 0);
    if (p->status != DB_OK) return;
    /* A name the clause qualifies with the FROM item's name reads the input. */
    qualifier = input_name;
    if (!ds_vec_size(&input->joins) && (input->alias || input->table_name)) {
        /* A copy: the input query may go before the clause is read. */
        qualifier = input->alias ? input->alias : db_bare_name(input->table_name);
        qualifier = db_arena_copy(s, qualifier, strlen(qualifier));
        if (!qualifier) { p->status = db_alloc_error(s->db); return; }
    }
    end = p->start;
    while (end > item && space((unsigned char)p->sql[end - 1])) end--;
    direct = !d->parameters && !ds_vec_size(&input->joins) && !input->left_derived && !input->info &&
             !input->series && !input->sample_filter && !text_has_comment(p->sql + item, end - item);
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    if (direct) {
        from = pivot_text(p, item, end);
        /* The input query goes; its table names the columns until the end. */
        for (tail = &s->sources; *tail != d; tail = &(*tail)->next) {}
        *tail = d->next;
        db_finalize(d->query);
        d->query = NULL;
    } else {
        text_quoted(&b, input_name, '"');
        text_put(&b, " AS ");
        text_quoted(&b, qualifier, '"');
        from = b.failed ? NULL : db_arena_copy(s, b.data, b.size);
        b.size = 0;
        if (!from) p->status = db_alloc_error(s->db);
    }
    start = p->start;
    unpivot = keyword(p, "unpivot");
    if (p->status == DB_OK) advance(p);
    if (p->status == DB_OK && unpivot) unpivot_query(p, &b, d->table, from, qualifier);
    else if (p->status == DB_OK) {
        v = (pivot_parse_t *)db_arena_alloc(s, sizeof(*v));
        if (!v) p->status = db_alloc_error(s->db);
        else {
            memset(v, 0, sizeof(*v));
            memset(used, 0, sizeof(used));
            pivot_clause(p, d->table, used, v);
            if (p->status == DB_OK) pivot_query(p, &b, d->table, used, v, from);
        }
    }
    if (direct) {
        db_table_destroy(s->db, d->table);
        d->table = NULL;
    }
    if (p->status == DB_OK && (b.failed || !b.data)) p->status = db_alloc_error(s->db);
    text = p->status == DB_OK ? db_arena_copy(s, b.data, b.size) : NULL;
    db_free(b.db, b.data);
    if (p->status == DB_OK && !text) p->status = db_alloc_error(s->db);
    if (p->status != DB_OK) return;
    alias = table_alias(p);
    if (p->status != DB_OK) return;
    /* Unnamed, the result keeps the name of its one FROM item. */
    if (!alias && qualifier != input_name) alias = db_arena_copy(s, qualifier, strlen(qualifier));
    else if (!alias) alias = db_arena_copy(s, unpivot ? "unpivot" : "pivot", unpivot ? 7 : 5);
    if (!alias) { p->status = db_alloc_error(s->db); return; }
    /* The generated query, compiled like a derived table in the clause's place. */
    out = (db_derived_t *)db_arena_alloc(s, sizeof(*out));
    if (!out) { p->status = db_alloc_error(s->db); return; }
    tail = &s->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = out;
    out->preceding = ds_vec_size(&s->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = s;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.scope = p->scope;
    if (!direct) {
        d->outer = p->scope;
        q.scope = d;
    }
    q.replacing = p->replacing;
    q.in_function = p->in_function;
    advance(&q);
    nested_query(&q, &out->query, 0);
    if (q.status == DB_OK && q.token != TK_END) q.status = db_fail(s->db, DB_SYNTAX, 0, "invalid PIVOT");
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) {
        /* Its errors point at the clause, not at the generated text. */
        if (p->status != DB_NOMEM) s->db->error.offset = start;
        return;
    }
    out->parameters = 0;
    if (out->query->uses_clock) s->uses_clock = 1;
    p->status = db_derived_schema(out, alias, NULL, 0);
    if (p->status != DB_OK) return;
    s->left_derived = out;
    s->table_name = alias;
    s->alias = alias;
}

/* pg_ls_waldir() in FROM: the log's files, a catalog relation's rows. */
static int waldir_follows(parser_t *p)
{
    return keyword(p, "pg_ls_waldir") && !p->quoted && followed_by(p, TK_LPAREN, NULL);
}

static db_derived_t *waldir_source(parser_t *p, char **alias)
{
    static const char text[] = "(SELECT name, size, modification FROM pg_catalog.dsadb_wal_files)";
    parser_t q;
    db_derived_t *d;
    char *names[DB_MAX_COLUMNS];
    size_t n;
    advance(p);
    expect(p, TK_LPAREN);
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return NULL;
    q = *p;
    q.sql = text;
    q.size = sizeof(text) - 1;
    q.position = 0;
    advance(&q);
    expect(&q, TK_LPAREN);
    d = q.status == DB_OK ? child_source(&q, 0) : NULL;
    p->status = q.status;
    p->queries = q.queries;
    if (!d) return NULL;
    *alias = table_alias(p);
    n = derived_names(p, names);
    if (p->status != DB_OK) return NULL;
    if (!*alias) *alias = "pg_ls_waldir";
    p->status = db_derived_schema(d, *alias, names, n);
    return p->status == DB_OK ? d : NULL;
}

static void from_clause(parser_t *p)
{
    db_stmt_t *s;
    db_join_t join;
    db_expr_t *sample;
    int input, pivoted;
    s = p->stmt;
    sample = NULL;
    input = p->match_input;
    p->match_input = 0;
    pivoted = p->pivot_input;
    p->pivot_input = 0;
    if (!pivoted && pivot_follows(p)) {
        pivot_source(p);
        if (p->status != DB_OK) return;
    } else if (!input && match_follows(p)) {
        match_source(p);
        if (p->status != DB_OK) return;
    } else if (reach_follows(p)) {
        s->left_derived = reach_source(p, &s->alias);
        if (p->status != DB_OK) return;
        s->table_name = s->alias;
   } else if (graph_table_follows(p)) {
        s->left_derived = graph_table_source(p, &s->alias);
        if (p->status != DB_OK) return;
        s->table_name = s->alias;
    } else {
        db_table_t *function;
        function = table_function_follows(p);
        if (p->status != DB_OK) return;
        if (function) {
            /* Its arguments read no other FROM item here, but may read
             * the queries around this one. */
            p->correlate = 1;
            s->left_derived = function_source(p, function, &s->alias, &s->left_refs);
            p->correlate = 0;
            if (p->status != DB_OK) return;
            s->table_name = s->alias;
            if (!s->left_derived->correlated) s->left_refs = NULL;
        } else if (waldir_follows(p)) {
            s->left_derived = waldir_source(p, &s->alias);
            if (p->status != DB_OK) return;
            s->table_name = s->alias;
            s->left_refs = NULL;
        } else if (unnest_follows(p) || p->token == TK_LPAREN) {
            /* A derived table reads no other FROM item here, but may read
             * the queries around this one. */
            p->correlate = 1;
            s->left_derived = p->token == TK_LPAREN ? derived_source(p, &s->alias, 0, 0) : unnest_source(p, &s->alias);
            p->correlate = 0;
            if (p->status != DB_OK) return;
            s->table_name = s->alias;
            s->left_refs = outer_operands(p, s->left_derived, NULL);
            if (p->status != DB_OK) return;
            if (!s->left_derived->correlated) s->left_refs = NULL;
        } else if (delta_follows(p)) {
            s->left_derived = delta_source(p, &s->alias);
            if (p->status != DB_OK) return;
            s->table_name = s->alias;
        } else if (keyword(p, "pg_options_to_table") && followed_by(p, TK_LPAREN, NULL)) {
            s->left_derived = options_source(p, &s->alias);
            if (p->status != DB_OK) return;
            s->table_name = s->alias;
            s->left_refs = outer_operands(p, s->left_derived, NULL);
            if (p->status != DB_OK) return;
            if (!s->left_derived->correlated) s->left_refs = NULL;
        } else {
            db_type_t type;
            type=keyword(p,"generate_series") ? DB_INTEGER : keyword(p,"generate_dates") ? DB_DATE : DB_NULL;
            s->table_name=read_relation(p, &s->info, &s->left_derived);
            if (type!=DB_NULL && p->token==TK_LPAREN) {
                s->left_derived = NULL;
                series_source(p,type);
            } else if (p->status == DB_OK && system_time_next(p)) {
                if (s->left_derived || s->info) {
                    parse_fail(p, DB_TYPE, "FOR SYSTEM_TIME needs a system-versioned table"); return;
                }
                s->left_derived = system_time_source(p, s->table_name, &s->alias);
                if (p->status != DB_OK) return;
                s->table_name = s->alias;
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
        if (!s->alias) {
            s->alias = table_alias(p);
            if (s->alias && !s->series && p->token == TK_LPAREN) {
                s->left_derived = renamed_relation(p, s->table_name, s->info, s->alias, s->left_derived);
                s->info = INFO_NONE;
                s->table_name = s->alias;
                if (p->status != DB_OK) return;
            }
        }
        if (s->left_derived && s->left_derived == p->recursion.cte && p->query_depth == p->recursion.depth + 1)
            p->recursion.alias = s->alias ? s->alias : s->table_name;
        if (take_keyword(p, "tablesample")) {
            s->sample_filter = sample_clause(p, s->alias ? s->alias : s->table_name,
                                             !s->left_derived && !s->info && !s->series);
            if (p->status != DB_OK) return;
        }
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
    }
    while (p->status == DB_OK) {
        int comma, lateral;
        db_table_t *function;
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
        lateral = take_keyword(p, "lateral");
        function = p->status == DB_OK ? table_function_follows(p) : NULL;
        if (p->status != DB_OK) return;
        if (function) {
            /* Its arguments read the FROM items before it, as LATERAL
             * does, but after RIGHT, FULL or NATURAL JOIN only the
             * queries around. */
            int closed;
            closed = join.kind == JOIN_RIGHT || join.kind == JOIN_FULL || join.natural;
            if (closed && lateral) {
                parse_fail(p, DB_SYNTAX, "LATERAL cannot follow RIGHT, FULL or NATURAL JOIN"); return;
            }
            p->correlate = 1;
            join.derived = function_source(p, function, &join.alias, &join.lateral_refs);
            p->correlate = 0;
            if (p->status != DB_OK) return;
            join.name = join.alias;
            if (join.derived->correlated) {
                join.lateral_stale = 1;
                join.enclosing = closed;
            } else join.lateral_refs = NULL;
        } else if (unnest_follows(p)) {
            /* UNNEST reads the FROM items before it, as LATERAL does, but
             * after RIGHT, FULL or NATURAL JOIN only the queries around. */
            int closed;
            closed = join.kind == JOIN_RIGHT || join.kind == JOIN_FULL || join.natural;
            if (closed && lateral) {
                parse_fail(p, DB_SYNTAX, "LATERAL cannot follow RIGHT, FULL or NATURAL JOIN"); return;
            }
            p->correlate = 1;
            join.derived = unnest_source(p, &join.alias);
            p->correlate = 0;
            if (p->status != DB_OK) return;
            join.name = join.alias;
            join.lateral_refs = outer_operands(p, join.derived, NULL);
            if (p->status != DB_OK) return;
            if (join.derived->correlated) {
                join.lateral_stale = 1;
                join.enclosing = closed;
            } else join.lateral_refs = NULL;
        } else if (waldir_follows(p)) {
            join.derived = waldir_source(p, &join.alias);
            if (p->status != DB_OK) return;
            join.name = join.alias;
        } else if ((keyword(p, "generate_series") || keyword(p, "generate_dates") ||
                    keyword(p, "pg_options_to_table") ||
                    (p->token == TK_NAME && !p->quoted && !strncmp(p->sql + p->start, "pg_", 3) &&
                     p->end - p->start < 64 && pg_function_named(p))) && !p->quoted &&
                   followed_by(p, TK_LPAREN, NULL)) {
            /* GENERATE_SERIES after other FROM items reads them, as in
             * PostgreSQL: LATERAL (SELECT value FROM GENERATE_SERIES (...))
             * under the item's alias. */
            parser_t q, look;
            text_buffer_t b;
            size_t depth, call_start, call_end;
            int closed;
            closed = join.kind == JOIN_RIGHT || join.kind == JOIN_FULL || join.natural;
            if (closed && lateral) {
                parse_fail(p, DB_SYNTAX, "LATERAL cannot follow RIGHT, FULL or NATURAL JOIN"); return;
            }
            look = *p;
            call_start = look.start;
            advance(&look);
            depth = 0;
            do {
                if (look.token == TK_LPAREN) depth++;
                else if (look.token == TK_RPAREN) depth--;
                advance(&look);
            } while (look.status == DB_OK && depth && look.token != TK_END);
            if (look.status != DB_OK) { p->status = look.status; return; }
            call_end = look.start;
            memset(&b, 0, sizeof(b));
            b.db = p->stmt->db;
            if (keyword(p, "pg_options_to_table")) {
                /* PostgreSQL's options, 'name=value' each: a row each. */
                size_t open;
                for (open = call_start; open < call_end && p->sql[open] != '('; open++) {}
                text_put(&b, "(SELECT CASE WHEN POSITION('=' IN \"dsadb o\".o) > 0 THEN SUBSTRING(\"dsadb o\".o "
                         "FROM 1 FOR POSITION('=' IN \"dsadb o\".o) - 1) ELSE \"dsadb o\".o END AS option_name, "
                         "CASE WHEN POSITION('=' IN \"dsadb o\".o) > 0 THEN SUBSTRING(\"dsadb o\".o FROM "
                         "POSITION('=' IN \"dsadb o\".o) + 1) END AS option_value FROM UNNEST");
                text_add(&b, p->sql + open, call_end - open);
                text_put(&b, " AS \"dsadb o\"(o))");
                while (p->status == DB_OK && p->start < call_end) advance(p);
            } else if (!keyword(p, "generate_series") && !keyword(p, "generate_dates")) {
                /* PostgreSQL's function in FROM: its one value, a row,
                 * [WITH ORDINALITY] numbered. */
                text_put(&b, "(SELECT ");
                text_add(&b, p->sql + call_start, call_end - call_start);
                text_put(&b, " AS value");
                while (p->status == DB_OK && p->start < call_end) advance(p);
                if (keyword(p, "with") && followed_by(p, TK_END, "ordinality")) {
                    advance(p);
                    advance(p);
                    text_put(&b, ", CAST(1 AS BIGINT) AS ordinality");
                }
                text_put(&b, ")");
            } else {
                text_put(&b, "(SELECT \"dsadb g\".value FROM ");
                text_add(&b, p->sql + call_start, call_end - call_start);
                text_put(&b, " AS \"dsadb g\")");
            }
            while (p->status == DB_OK && p->start < call_end) advance(p);
            if (!keyword(p, "as") && !bare_alias(p)) text_put(&b, " AS generate_series");
            if (b.failed) { db_free(p->stmt->db, b.data); p->status = db_alloc_error(p->stmt->db); return; }
            q = *p;
            q.sql = db_arena_copy(p->stmt, b.data, b.size);
            db_free(p->stmt->db, b.data);
            if (!q.sql) { p->status = db_alloc_error(p->stmt->db); return; }
            q.size = strlen(q.sql);
            q.position = 0;
            advance(&q);
            /* The derived table's text, then the alias from the statement. */
            q.correlate = 1;
            {
                db_derived_t *d;
                char *alias;
                size_t n;
                char *names[DB_MAX_COLUMNS];
                expect(&q, TK_LPAREN);
                d = q.status == DB_OK ? child_source(&q, 0) : NULL;
                p->status = q.status;
                p->queries = q.queries;
                if (!d) return;
                alias = NULL;
                if (q.token != TK_END) alias = table_alias(&q);
                else alias = table_alias(p);
                n = q.token != TK_END ? derived_names(&q, names) : derived_names(p, names);
                if (p->status == DB_OK && q.status != DB_OK) p->status = q.status;
                if (p->status != DB_OK) return;
                if (!alias) alias = "generate_series";
                p->status = db_derived_schema(d, alias, names, n);
                if (p->status != DB_OK) return;
                join.derived = d;
                join.alias = alias;
            }
            join.name = join.alias;
            join.lateral_refs = outer_operands(p, join.derived, NULL);
            if (p->status != DB_OK) return;
            if (join.derived->correlated) {
                join.lateral_stale = 1;
                join.enclosing = closed;
            } else join.lateral_refs = NULL;
        } else if (lateral) {
            if (p->token != TK_LPAREN) { parse_fail(p, DB_SYNTAX, "LATERAL requires a derived table"); return; }
            if (join.kind == JOIN_RIGHT || join.kind == JOIN_FULL || join.natural) {
                parse_fail(p, DB_SYNTAX, "LATERAL cannot follow RIGHT, FULL or NATURAL JOIN"); return;
            }
            /* Names the query cannot bind become references to earlier FROM items. */
            p->correlate = 1;
            join.derived = derived_source(p, &join.alias, 0, 0);
            p->correlate = 0;
            if (p->status != DB_OK) return;
            join.name = join.alias;
            join.lateral_refs = outer_operands(p, join.derived, NULL);
            if (p->status != DB_OK) return;
            join.lateral_stale = 1;
        } else if (p->token == TK_LPAREN) {
            /* Not LATERAL: the derived table reads the queries around this
             * one, never the FROM items beside it. */
            p->correlate = 1;
            join.derived = derived_source(p, &join.alias, 0, 0);
            p->correlate = 0;
            if (p->status != DB_OK) return;
            join.name = join.alias;
            join.lateral_refs = outer_operands(p, join.derived, NULL);
            if (p->status != DB_OK) return;
            if (join.derived->correlated) join.lateral_stale = join.enclosing = 1;
            else join.lateral_refs = NULL;
        } else if (graph_table_follows(p)) {
            join.derived = graph_table_source(p, &join.alias);
            if (p->status != DB_OK) return;
            join.name = join.alias;
        } else if (delta_follows(p)) {
            join.derived = delta_source(p, &join.alias);
            if (p->status != DB_OK) return;
            join.name = join.alias;
        } else if (look_system_time(p)) {
            if (p->status != DB_OK) return;
            join.name = read_relation(p, &join.info, &join.derived);
            if (p->status == DB_OK && (join.derived || join.info))
                parse_fail(p, DB_TYPE, "FOR SYSTEM_TIME needs a system-versioned table");
            if (p->status == DB_OK) join.derived = system_time_source(p, join.name, &join.alias);
            if (p->status != DB_OK) return;
            join.name = join.alias;
        } else {
            join.name = read_relation(p, &join.info, &join.derived);
            join.alias = table_alias(p);
            if (join.alias && p->token == TK_LPAREN) {
                join.derived = renamed_relation(p, join.name, join.info, join.alias, join.derived);
                if (p->status != DB_OK) return;
                join.info = INFO_NONE;
                join.name = join.alias;
            }
            if (!join.alias) join.alias = (char *)db_bare_name(join.name);
            if (join.derived && join.derived == p->recursion.cte && p->query_depth == p->recursion.depth + 1)
                p->recursion.alias = join.alias;
            if (take_keyword(p, "tablesample")) {
                sample = sample_clause(p, join.alias, !join.derived && !join.info);
                if (p->status != DB_OK) return;
                if (join.kind == JOIN_RIGHT || join.kind == JOIN_FULL || join.kind == JOIN_SEMI ||
                    join.kind == JOIN_ANTI) {
                    parse_fail(p, DB_SYNTAX, "TABLESAMPLE cannot sample this side of the join"); return;
                }
            }
        }
        if (join.natural) s->has_named_joins = 1;
        else if (join.kind != JOIN_CROSS && take_keyword(p, "using")) {
            s->has_named_joins = 1;
            using_columns(p, &join);
            if (take_keyword(p, "as")) join.using_alias = identifier(p);
        } else if (join.kind != JOIN_CROSS) {
            expect_keyword(p, "on");
            join.on = expression(p, 0);
        }
        if (p->status != DB_OK) return;
        if (sample) {
            /* Sampling the inner side of a LEFT JOIN filters before null extension. */
            if (join.kind == JOIN_LEFT) {
                if (!join.on) { parse_fail(p, DB_SYNTAX, "TABLESAMPLE in a LEFT JOIN needs ON"); return; }
                join.on = conjoin(p, join.on, sample);
            } else s->sample_filter = conjoin(p, s->sample_filter, sample);
            sample = NULL;
            if (p->status != DB_OK) return;
        }
        if ((join.kind == JOIN_RIGHT || join.kind == JOIN_FULL) && s->sample_filter) {
            parse_fail(p, DB_SYNTAX, "TABLESAMPLE cannot sample this side of the join"); return;
        }
        if (ds_vec_size(&s->joins) == DB_MAX_COLUMNS - 1) {
            parse_fail(p, DB_LIMIT, "too many tables in FROM"); return;
        }
        if (ds_vec_push(&s->joins, &join) != DS_OK) {
            p->status = db_alloc_error(s->db); return;
        }
    }
}

typedef struct set_list {
    size_t count;
    unsigned long sets[DB_MAX_GROUPING_SETS];
} set_list_t;

typedef struct grouping_parse {
    db_expr_t *elements[DB_MAX_GROUPING_ELEMENTS];
    size_t count;
} grouping_parse_t;

static int same_tree(const db_expr_t *a, const db_expr_t *b, size_t depth)
{
    const db_expr_t *x, *y;
    if (!a || !b) return a == b;
    if (depth > 64 || a->op != b->op || a->index != b->index || a->aggregate != b->aggregate ||
        a->distinct != b->distinct || a->value.type != b->value.type) return 0;
    if ((a->name == NULL) != (b->name == NULL) || (a->name && strcmp(a->name, b->name))) return 0;
    if ((a->qualifier == NULL) != (b->qualifier == NULL) ||
        (a->qualifier && strcmp(a->qualifier, b->qualifier))) return 0;
    if (a->op == OP_SUBQUERY) return 0;
    if (a->op == OP_LITERAL && a->value.type != DB_NULL && db_compare_values(&a->value, &b->value))
        return 0;
    for (x = a->left, y = b->left; x && y; x = x->next, y = y->next)
        if (!same_tree(x, y, depth + 1)) return 0;
    if (x || y) return 0;
    return same_tree(a->right, b->right, depth + 1);
}

static size_t grouping_member(parser_t *p, grouping_parse_t *g, db_expr_t *expr)
{
    size_t i;
    for (i = 0; i < g->count; i++)
        if (same_tree(g->elements[i], expr, 0)) return i;
    if (g->count == DB_MAX_GROUPING_ELEMENTS) {
        parse_fail(p, DB_LIMIT, "too many grouping expressions"); return DB_NONE;
    }
    g->elements[g->count] = expr;
    return g->count++;
}

/* `()` or a list with a top-level comma groups expressions together. */
static int composite_list(const parser_t *p)
{
    parser_t look;
    int depth;
    look = *p;
    advance(&look);
    if (look.token == TK_RPAREN) return 1;
    depth = 1;
    while (look.status == DB_OK && look.token != TK_END) {
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN && --depth == 0) return 0;
        else if (look.token == TK_COMMA && depth == 1) return 1;
        advance(&look);
    }
    return 0;
}

static unsigned long grouping_composite(parser_t *p, grouping_parse_t *g)
{
    unsigned long mask;
    size_t i;
    db_expr_t *expr;
    mask = 0;
    if (p->token == TK_LPAREN && composite_list(p)) {
        advance(p);
        while (p->status == DB_OK && p->token != TK_RPAREN) {
            expr = expression(p, 0);
            if (!expr) return 0;
            i = grouping_member(p, g, expr);
            if (i == DB_NONE) return 0;
            mask |= 1UL << i;
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
        return mask;
    }
    expr = expression(p, 0);
    if (!expr) return 0;
    i = grouping_member(p, g, expr);
    return i == DB_NONE ? 0 : 1UL << i;
}

static void sets_add(parser_t *p, set_list_t *list, unsigned long set)
{
    if (list->count == DB_MAX_GROUPING_SETS) {
        parse_fail(p, DB_LIMIT, "too many grouping sets"); return;
    }
    list->sets[list->count++] = set;
}

static int followed_by(const parser_t *p, enum token_kind token, const char *word)
{
    parser_t look;
    look = *p;
    advance(&look);
    return word ? keyword(&look, word) : look.token == token;
}

/* ROLLUP(a, b) is (a, b), (a), (); CUBE lists every subset, largest first. */
static void grouping_element(parser_t *p, grouping_parse_t *g, set_list_t *out)
{
    unsigned long parts[DB_MAX_GROUPING_ELEMENTS], mask;
    set_list_t inner;
    size_t n, i, k;
    int rollup;
    out->count = 0;
    if ((keyword(p, "rollup") || keyword(p, "cube")) && followed_by(p, TK_LPAREN, NULL)) {
        rollup = keyword(p, "rollup");
        advance(p);
        expect(p, TK_LPAREN);
        n = 0;
        while (p->status == DB_OK) {
            if (n == DB_MAX_GROUPING_ELEMENTS) { parse_fail(p, DB_LIMIT, "too many grouping expressions"); return; }
            parts[n++] = grouping_composite(p, g);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
        if (p->status != DB_OK) return;
        if (rollup) {
            for (k = n + 1; k-- > 0;) {
                for (mask = 0, i = 0; i < k; i++) mask |= parts[i];
                sets_add(p, out, mask);
            }
        } else if (n > 6) parse_fail(p, DB_LIMIT, "too many grouping sets");
        else for (k = (size_t)1 << n; k-- > 0;) {
            for (mask = 0, i = 0; i < n; i++) if ((k >> (n - 1 - i)) & 1) mask |= parts[i];
            sets_add(p, out, mask);
        }
        return;
    }
    if (keyword(p, "grouping") && followed_by(p, TK_END, "sets")) {
        advance(p); advance(p);
        expect(p, TK_LPAREN);
        while (p->status == DB_OK) {
            grouping_element(p, g, &inner);
            for (i = 0; i < inner.count; i++) sets_add(p, out, inner.sets[i]);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
        return;
    }
    sets_add(p, out, grouping_composite(p, g));
}

/* An arm groups by every grouping expression; those outside its own set
 * are nulled. Arm zero records how many arms the clause produces. */
static void grouping_spec(parser_t *p)
{
    grouping_parse_t g;
    set_list_t total, element, next;
    db_group_key_t key;
    unsigned long set;
    size_t i, j;
    int distinct;
    distinct = take_keyword(p, "distinct");
    if (!distinct) take_keyword(p, "all");
    g.count = 0;
    total.count = 1;
    total.sets[0] = 0;
    while (p->status == DB_OK) {
        grouping_element(p, &g, &element);
        next.count = 0;
        for (i = 0; i < total.count && p->status == DB_OK; i++)
            for (j = 0; j < element.count && p->status == DB_OK; j++)
                sets_add(p, &next, total.sets[i] | element.sets[j]);
        total = next;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    if (p->status != DB_OK) return;
    if (distinct) {
        for (i = j = 0; i < total.count; i++) {
            size_t k;
            for (k = 0; k < j && total.sets[k] != total.sets[i]; k++) {}
            if (k == j) total.sets[j++] = total.sets[i];
        }
        total.count = j;
    }
    if (p->grouping.arm == 0) p->grouping.count = total.count;
    else if (total.count != p->grouping.count) {
        parse_fail(p, DB_ERROR, "grouping sets changed between arms"); return;
    }
    set = total.sets[p->grouping.arm];
    if (!g.count) { p->stmt->empty_group = 1; return; }
    for (i = 0; i < g.count; i++) {
        key.expr = g.elements[i];
        key.program = NULL;
        key.nulled = !((set >> i) & 1);
        if (key.nulled) p->stmt->nulled_keys++;
        if (ds_vec_push(&p->stmt->groups, &key) != DS_OK) {
            p->status = db_alloc_error(p->stmt->db); return;
        }
    }
}

static void group_clause(parser_t *p)
{
    db_group_key_t key;
    expect_keyword(p, "by");
    if (p->grouping.active && p->query_depth == p->grouping.depth) {
        grouping_spec(p);
        return;
    }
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
    if (keyword(p, "distinct") || ((keyword(p, "rollup") || keyword(p, "cube")) &&
        followed_by(p, TK_LPAREN, NULL)) || (keyword(p, "grouping") && followed_by(p, TK_END, "sets"))) {
        parse_fail(p, DB_SYNTAX, "parenthesize a set operation operand that uses grouping sets");
        return;
    }
    while (p->status == DB_OK) {
        key.expr = expression(p, 0);
        key.program = NULL;
        key.nulled = 0;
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
            key.text_start = p->start;
            key.expr = expression(p, 0);
            key.text_end = p->start;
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

/* The statement's parameter for the token at p, ? or $name: a new slot
 * for ?, the slot already named for a $name used before in this query.
 * Its index, or DB_NONE on failure. */
static size_t parameter_slot(parser_t *p, int wanted)
{
    db_parameter_t slot, *x;
    size_t i, size;
    const char *name;
    memset(&slot, 0, sizeof(slot));
    slot.wanted = wanted;
    if (p->sql[p->start] == '$') {
        name = p->sql + p->start + 1;
        size = p->end - p->start - 1;
        for (i = 0; i < ds_vec_size(&p->stmt->parameters); i++) {
            x = (db_parameter_t *)ds_vec_at(&p->stmt->parameters, i);
            if (x->name && strlen(x->name) == size && !memcmp(x->name, name, size)) return i;
        }
        slot.name = db_arena_copy(p->stmt, name, size);
        if (!slot.name) {
            p->status = db_alloc_error(p->stmt->db);
            return DB_NONE;
        }
    }
    if (ds_vec_push(&p->stmt->parameters, &slot) != DS_OK) {
        p->status = db_alloc_error(p->stmt->db);
        return DB_NONE;
    }
    return ds_vec_size(&p->stmt->parameters) - 1;
}

static size_t window_count(parser_t *p, size_t *parameter)
{
    size_t count, slot;
    if (p->token == TK_PARAMETER) {
        slot = parameter_slot(p, DB_INTEGER);
        *parameter = slot == DB_NONE ? 0 : slot + 1;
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

/* DISTINCT ON (expressions), ON next: the list's text, for query_tail.
 * The text is read again there, so it takes no parameters (which would
 * then be counted twice) and no subqueries. */
static distinct_on_t *distinct_on_list(parser_t *p)
{
    distinct_on_t *on;
    size_t depth;
    advance(p);
    expect(p, TK_LPAREN);
    if (p->status != DB_OK) return NULL;
    on = (distinct_on_t *)db_arena_alloc(p->stmt, sizeof(*on));
    if (!on) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    on->stmt = p->stmt;
    on->start = p->start;
    depth = 0;
    while (p->status == DB_OK) {
        if (p->token == TK_END) { parse_fail(p, DB_SYNTAX, "DISTINCT ON list is not closed"); return NULL; }
        if (p->token == TK_PARAMETER || keyword(p, "select") || keyword(p, "values") || keyword(p, "with")) {
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start,
                                      "DISTINCT ON takes no parameters or subqueries");
            return NULL;
        }
        if (p->token == TK_LPAREN) depth++;
        else if (p->token == TK_RPAREN) {
            if (!depth) break;
            depth--;
        }
        advance(p);
    }
    on->end = p->start;
    if (on->end == on->start) parse_fail(p, DB_SYNTAX, "DISTINCT ON needs an expression");
    expect(p, TK_RPAREN);
    return p->status == DB_OK ? on : NULL;
}

/* An item of a DISTINCT ON list or ORDER BY, as the window reads it: a
 * position or an output name is that select-list expression's text. */
static void distinct_item(parser_t *p, db_stmt_t *s, size_t start, size_t end, text_buffer_t *b)
{
    parser_t q;
    db_projection_t *projection;
    size_t i, n;
    memset(&q, 0, sizeof(q));
    q.stmt = s;
    q.sql = p->sql;
    q.size = end;
    q.position = start;
    advance(&q);
    projection = NULL;
    n = ds_vec_size(&s->projections);
    if (q.token == TK_NUMBER) {
        unsigned long number;
        number = q.number;
        advance(&q);
        if (q.token == TK_END) {
            if (number < 1 || number > n) {
                p->status = db_fail_state(p->stmt->db, "42P10", DB_SYNTAX, start,
                                          "DISTINCT ON or ORDER BY position is not in the select list");
                return;
            }
            projection = (db_projection_t *)ds_vec_at(&s->projections, number - 1);
        }
    } else if (q.token == TK_NAME) {
        char *name;
        name = identifier(&q);
        if (q.token != TK_END) name = NULL;
        for (i = 0; name && i < n; i++) {
            db_projection_t *candidate;
            candidate = (db_projection_t *)ds_vec_at(&s->projections, i);
            if (candidate->named && candidate->name && !strcmp(candidate->name, name)) {
                projection = candidate;
                break;
            }
        }
    }
    if (projection && projection->expr && projection->expr->op == OP_STAR) {
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, start, "DISTINCT ON or ORDER BY position names *");
        return;
    }
    text_add(b, "(", 1);
    if (projection) text_add(b, p->sql + projection->text_start, projection->text_end - projection->text_start);
    else text_add(b, p->sql + start, end - start);
    text_add(b, ")", 1);
}

/* SELECT DISTINCT ON (e, ...) ... ORDER BY o, ...: the first row of each
 * group of equal e by the ORDER BY, as QUALIFY ROW_NUMBER() OVER
 * (PARTITION BY e, ... ORDER BY o, ...) = 1 (PostgreSQL's DISTINCT ON;
 * the ORDER BY need not begin with e). Without ORDER BY any row. */
static void distinct_on_qualify(parser_t *p, distinct_on_t *on)
{
    text_buffer_t b;
    parser_t q;
    db_expr_t *condition;
    db_stmt_t *s;
    size_t depth, from, i;
    s = on->stmt;
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    text_put(&b, "ROW_NUMBER() OVER (PARTITION BY ");
    /* The list's items, split at its top-level commas. */
    memset(&q, 0, sizeof(q));
    q.stmt = s;
    q.sql = p->sql;
    q.size = on->end;
    q.position = on->start;
    advance(&q);
    from = q.start;
    depth = 0;
    while (q.status == DB_OK && p->status == DB_OK) {
        if (q.token == TK_END || (!depth && q.token == TK_COMMA)) {
            size_t last;
            last = q.token == TK_END ? on->end : q.start;
            if (from > on->start) text_put(&b, ", ");
            distinct_item(p, s, from, last, &b);
            if (q.token == TK_END) break;
            advance(&q);
            from = q.start;
            continue;
        }
        if (q.token == TK_LPAREN) depth++;
        else if (q.token == TK_RPAREN && depth) depth--;
        advance(&q);
    }
    if (s == p->stmt && ds_vec_size(&s->order) && !s->order_all) {
        text_put(&b, " ORDER BY ");
        for (i = 0; i < ds_vec_size(&s->order) && p->status == DB_OK; i++) {
            db_order_t *key;
            size_t k;
            key = (db_order_t *)ds_vec_at(&s->order, i);
            for (k = key->text_start; k < key->text_end; k++)
                if (p->sql[k] == '?' || (k + 1 < key->text_end && p->sql[k] == '$' &&
                                         p->sql[k + 1] >= '0' && p->sql[k + 1] <= '9')) break;
            if (k < key->text_end) {
                p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, key->text_start,
                                          "ORDER BY of DISTINCT ON takes no parameters");
                break;
            }
            if (i) text_put(&b, ", ");
            distinct_item(p, s, key->text_start, key->text_end, &b);
            text_put(&b, key->descending ? " DESC" : " ASC");
            text_put(&b, key->nulls_first ? " NULLS FIRST" : " NULLS LAST");
        }
    }
    text_put(&b, ") = 1");
    if (b.failed && p->status == DB_OK) p->status = db_alloc_error(p->stmt->db);
    if (p->status != DB_OK) { db_free(p->stmt->db, b.data); return; }
    /* Read as a condition of the query's own statement. */
    q = *p;
    q.stmt = s;
    q.sql = (const char *)db_arena_copy(s, b.data, b.size);
    db_free(p->stmt->db, b.data);
    if (!q.sql) { p->status = db_alloc_error(p->stmt->db); return; }
    q.size = b.size;
    q.position = 0;
    q.distinct_on = NULL;
    advance(&q);
    condition = expression(&q, 0);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "invalid DISTINCT ON");
    if (q.status != DB_OK) { p->status = q.status; return; }
    s->qualify = s->qualify ? conjoin(p, s->qualify, condition) : condition;
}

static void query_tail(parser_t *p)
{
    hierarchy_t *hier;
    distinct_on_t *on;
    int limited, top;
    hier = p->hier_tail;
    p->hier_tail = NULL;
    on = p->distinct_on;
    p->distinct_on = NULL;
    if (hier && hier->siblings_at && p->start == hier->siblings_at) {
        /* ORDER SIBLINGS BY: the hierarchy's own order (hierarchy_from). */
        while (p->status == DB_OK && p->token != TK_END && p->start < hier->siblings_end) advance(p);
    } else if (take_keyword(p, "order")) {
        hierarchy_t *saved;
        saved = p->hier;
        p->hier = hier;
        order_clause(p);
        p->hier = saved;
    }
    /* An ORDER BY of a set operation leaves an operand's DISTINCT ON
     * without an order: any row (distinct_on_qualify). */
    if (on && p->status == DB_OK) distinct_on_qualify(p, on);
    top = p->top;
    p->top = 0;
    if (top == 2 && !ds_vec_size(&p->stmt->order)) {
        parse_fail(p, DB_SYNTAX, "TOP with PERCENT or WITH TIES requires ORDER BY"); return;
    }
    if (top && (keyword(p, "limit") || keyword(p, "fetch") || keyword(p, "offset"))) {
        parse_fail(p, DB_SYNTAX, "TOP cannot be combined with LIMIT, OFFSET or FETCH"); return;
    }
    limited = take_keyword(p, "limit");
    if (limited && !take_keyword(p, "all"))
        p->stmt->limit = window_count(p, &p->stmt->limit_parameter);
    if (take_keyword(p, "offset")) {
        p->stmt->offset = window_count(p, &p->stmt->offset_parameter);
        if (!take_keyword(p, "row")) take_keyword(p, "rows");
    }
    if (!limited && take_keyword(p, "fetch")) {
        parser_t look;
        if (!take_keyword(p, "first")) expect_keyword(p, "next");
        look = *p;
        advance(&look);
        if (keyword(&look, "percent")) {
            /* F866: the share of the ordered result, rounded up. */
            if (p->token != TK_NUMBER && p->token != TK_DECIMAL && p->token != TK_FLOAT &&
                p->token != TK_PARAMETER) {
                parse_fail(p, DB_SYNTAX, "FETCH PERCENT takes a number or a parameter"); return;
            }
            p->stmt->percent = prefix(p);
            expect_keyword(p, "percent");
            if (!ds_vec_size(&p->stmt->order)) {
                parse_fail(p, DB_SYNTAX, "FETCH PERCENT requires ORDER BY"); return;
            }
        } else
            p->stmt->limit = keyword(p, "row") || keyword(p, "rows") ? 1 : window_count(p, &p->stmt->limit_parameter);
        if (!take_keyword(p, "row")) expect_keyword(p, "rows");
        if (take_keyword(p, "with")) {
            expect_keyword(p, "ties");
            if (!ds_vec_size(&p->stmt->order)) parse_fail(p, DB_SYNTAX, "WITH TIES requires ORDER BY");
            p->stmt->with_ties = 1;
        } else expect_keyword(p, "only");
    }
    /* FOR UPDATE | NO KEY UPDATE | SHARE | KEY SHARE [OF table, ...]
     * [NOWAIT | SKIP LOCKED], and MySQL's LOCK IN SHARE MODE: the rows the
     * query returns stay locked until the transaction ends (concurrency.c).
     * Several clauses lock their tables in the strongest mode named. */
    while (p->status == DB_OK && keyword(p, "for")) {
        parser_t look;
        int mode;
        look = *p;
        advance(&look);
        if (!keyword(&look, "update") && !keyword(&look, "share") && !keyword(&look, "no") && !keyword(&look, "key"))
            break;
        *p = look;
        if (take_keyword(p, "no")) {
            expect_keyword(p, "key");
            expect_keyword(p, "update");
            mode = DB_ROW_NO_KEY_UPDATE;
        } else if (take_keyword(p, "key")) {
            expect_keyword(p, "share");
            mode = DB_ROW_KEY_SHARE;
        } else if (take_keyword(p, "update")) mode = DB_ROW_UPDATE;
        else {
            expect_keyword(p, "share");
            mode = DB_ROW_SHARE;
        }
        if (mode > p->stmt->lock_mode) p->stmt->lock_mode = mode;
        if (take_keyword(p, "of")) {
            do {
                char *name;
                name = identifier(p);
                while (p->status == DB_OK && p->token == TK_DOT) {
                    advance(p);
                    name = identifier(p);
                }
                if (p->status != DB_OK) break;
                if (!p->stmt->lock_of) {
                    p->stmt->lock_of = (char **)db_arena_alloc(p->stmt, 32 * sizeof(char *));
                    if (!p->stmt->lock_of) { p->status = db_alloc_error(p->stmt->db); break; }
                }
                if (p->stmt->lock_of_count == 32) { parse_fail(p, DB_LIMIT, "too many tables in a locking clause"); break; }
                p->stmt->lock_of[p->stmt->lock_of_count++] = name;
            } while (p->status == DB_OK && p->token == TK_COMMA && (advance(p), 1));
        } else p->stmt->lock_all = 1;
        if (take_keyword(p, "nowait")) p->stmt->lock_wait = 1;
        else if (take_keyword(p, "skip")) {
            expect_keyword(p, "locked");
            p->stmt->lock_wait = 2;
        }
    }
    if (p->status == DB_OK && keyword(p, "lock")) {
        parser_t look;
        look = *p;
        advance(&look);
        if (keyword(&look, "in")) {
            *p = look;
            advance(p);
            expect_keyword(p, "share");
            expect_keyword(p, "mode");
            if (!p->stmt->lock_mode) p->stmt->lock_mode = DB_ROW_SHARE;
            p->stmt->lock_all = 1;
        }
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

/* A set-returning function in the select list (PostgreSQL's UNNEST,
 * GENERATE_SERIES and STRING_TO_TABLE), as the whole of an item: its call
 * becomes a LATERAL FROM item ("dsadb srf", one column v) that the item
 * reads, so each row of the other items repeats for each of its rows. */
typedef struct srf_item {
    size_t start, end;             /* The call's text. */
    int kind;                      /* 1 UNNEST, 2 GENERATE_SERIES, 3 STRING_TO_TABLE. */
    int parameters;                /* The call has parameters. */
} srf_item_t;

static int srf_name(const parser_t *p)
{
    if (p->token != TK_NAME || p->quoted) return 0;
    return keyword(p, "unnest") ? 1 : keyword(p, "generate_series") ? 2 : keyword(p, "string_to_table") ? 3 : 0;
}

/* The item at p, when it is a set-returning call alone: 1 with its
 * projection reading the lateral item, 0 when it is not, -1 on an error. */
static int srf_projection(parser_t *p, srf_item_t *srf, db_projection_t *projection)
{
    parser_t look;
    size_t depth, start;
    int kind, parameters;
    kind = srf_name(p);
    if (!kind || !followed_by(p, TK_LPAREN, NULL)) return 0;
    look = *p;
    start = look.start;
    advance(&look);
    depth = 0;
    parameters = 0;
    do {
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN) depth--;
        else if (look.token == TK_PARAMETER) parameters = 1;
        else if (look.token == TK_END) return 0;
        advance(&look);
    } while (look.status == DB_OK && depth);
    if (look.status != DB_OK) return 0;
    /* Alone: an alias, the next item or the end of the list follows. */
    if (!(look.token == TK_COMMA || look.token == TK_END || look.token == TK_SEMI || look.token == TK_RPAREN ||
          keyword(&look, "as") || keyword(&look, "from") || keyword(&look, "where") || keyword(&look, "order") ||
          keyword(&look, "limit") || keyword(&look, "union") || keyword(&look, "intersect") ||
          keyword(&look, "except") || keyword(&look, "fetch") || keyword(&look, "offset") ||
          (look.token == TK_NAME && bare_alias(&look)))) {
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, start,
                                  "a set-returning function is a whole item of the select list");
        return -1;
    }
    if (srf->kind) {
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, start,
                                  "one set-returning function per select list");
        return -1;
    }
    srf->start = start;
    srf->end = look.start;
    srf->kind = kind;
    srf->parameters = parameters;
    *p = look;
    projection->expr = node(p, OP_COLUMN, start);
    if (!projection->expr) return -1;
    projection->expr->qualifier = "dsadb srf";
    projection->expr->name = "v";
    if (take_keyword(p, "as") || bare_alias(p)) {
        projection->name = identifier(p);
        projection->named = 1;
    } else projection->name = kind == 1 ? "unnest" : kind == 2 ? "generate_series" : "string_to_table";
    return p->status == DB_OK ? 1 : -1;
}

static int has_op(const db_expr_t *e, db_op_t op, size_t depth)
{
    for (; e && depth < 256; e = e->next) {
        if (e->op == op) return 1;
        if (has_op(e->left, op, depth + 1) || has_op(e->right, op, depth + 1)) return 1;
    }
    return 0;
}

/* FROM's items (or none) and the set-returning call as a LATERAL item. */
static void srf_from(parser_t *p, const srf_item_t *srf, int from)
{
    text_buffer_t b;
    parser_t q, look;
    size_t depth, start, end;
    int parameters;
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    start = end = p->start;
    parameters = 0;
    if (from) {
        /* The FROM clause ends at the next clause of this query. */
        look = *p;
        depth = 0;
        while (look.status == DB_OK && look.token != TK_END && look.token != TK_SEMI) {
            if (look.token == TK_LPAREN) depth++;
            else if (look.token == TK_RPAREN) {
                if (!depth) break;
                depth--;
            } else if (look.token == TK_PARAMETER) parameters = 1;
            else if (!depth && look.token == TK_NAME && !look.quoted &&
                     (keyword(&look, "where") || keyword(&look, "group") || keyword(&look, "having") ||
                      keyword(&look, "window") || keyword(&look, "qualify") || keyword(&look, "order") ||
                      keyword(&look, "limit") || keyword(&look, "offset") || keyword(&look, "fetch") ||
                      keyword(&look, "union") || keyword(&look, "intersect") || keyword(&look, "except") ||
                      keyword(&look, "for"))) break;
            advance(&look);
        }
        if (look.status != DB_OK) { p->status = look.status; return; }
        end = look.start;
        if (parameters && srf->parameters) {
            /* Read after FROM's, the call's parameters would change places. */
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, srf->start,
                                      "a set-returning function in the select list takes no parameters here");
            return;
        }
        text_add(&b, p->sql + start, end - start);
        text_put(&b, ", LATERAL ");
    }
    if (srf->kind == 2) {
        text_put(&b, "(SELECT \"dsadb g\".v FROM ");
        text_add(&b, p->sql + srf->start, srf->end - srf->start);
        text_put(&b, " AS \"dsadb g\"(v))");
    } else if (srf->kind == 3) {
        /* STRING_TO_TABLE(text, delimiter): UNNEST(STRING_TO_ARRAY(...)). */
        size_t open;
        for (open = srf->start; p->sql[open] != '('; open++) {}
        text_put(&b, "UNNEST(STRING_TO_ARRAY");
        text_add(&b, p->sql + open, srf->end - open);
        text_put(&b, ")");
    } else text_add(&b, p->sql + srf->start, srf->end - srf->start);
    text_put(&b, " AS \"dsadb srf\"(v)");
    if (b.failed) { db_free(p->stmt->db, b.data); p->status = db_alloc_error(p->stmt->db); return; }
    q = *p;
    q.sql = db_arena_copy(p->stmt, b.data, b.size);
    db_free(p->stmt->db, b.data);
    if (!q.sql) { p->status = db_alloc_error(p->stmt->db); return; }
    q.size = strlen(q.sql);
    q.position = 0;
    advance(&q);
    from_clause(&q);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "invalid set-returning function");
    p->status = q.status;
    p->queries = q.queries;
    while (p->status == DB_OK && p->token != TK_END && p->start < end) advance(p);
}

static void projection_list(parser_t *p)
{
    db_projection_t projection;
    while (p->status == DB_OK) {
        int srf;
        memset(&projection, 0, sizeof(projection));
        projection.text_start = p->start;
        srf = p->srf ? srf_projection(p, p->srf, &projection) : 0;
        if (srf < 0) break;
        if (!srf) projection.expr = expression(p, 0);
        projection.text_end = p->start;
        if (p->status != DB_OK) break;
        if (srf) {}
        else if (projection.expr->op == OP_STAR) {
            p->stmt->star = 1;
            projection.name = "*";
            star_modifiers(p, &projection);
        } else if (take_keyword(p, "as") || bare_alias(p)) {
            projection.name = identifier(p);
            projection.named = 1;
        } else if (projection.expr->op == OP_COLUMN || projection.expr->op == OP_AGG) {
            projection.name = projection.expr->name;
            projection.named = projection.expr->op == OP_COLUMN;
        } else if (projection.expr->op == OP_CALL) {
            /* An overload is named as its routine (T341). */
            const char *bare;
            bare = db_bare_name(projection.expr->value.u.call->name);
            projection.name = db_arena_copy(p->stmt, bare, db_routine_name_length(bare));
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

/* SQL Server's TOP n [PERCENT] [WITH TIES], or TOP (n): FETCH FIRST. */
static void top_clause(parser_t *p)
{
    parser_t look;
    int parenthesized;
    parenthesized = p->token == TK_LPAREN;
    if (parenthesized) advance(p);
    look = *p;
    advance(&look);
    if (parenthesized && look.token == TK_RPAREN) advance(&look);
    p->top = 1;
    if (keyword(&look, "percent")) {
        if (p->token != TK_NUMBER && p->token != TK_DECIMAL && p->token != TK_FLOAT &&
            p->token != TK_PARAMETER) {
            parse_fail(p, DB_SYNTAX, "TOP PERCENT takes a number or a parameter"); return;
        }
        p->stmt->percent = prefix(p);
        p->top = 2;
    } else p->stmt->limit = window_count(p, &p->stmt->limit_parameter);
    if (parenthesized) expect(p, TK_RPAREN);
    if (p->top == 2) expect_keyword(p, "percent");
    if (take_keyword(p, "with")) {
        expect_keyword(p, "ties");
        p->stmt->with_ties = 1;
        p->top = 2;
    }
}

/* ---- CONNECT BY -------------------------------------------------------- */

/* Oracle's hierarchical queries: SELECT ... FROM item [WHERE c] [START WITH
 * c] CONNECT BY [NOCYCLE] c [ORDER SIBLINGS BY ...]. The FROM item becomes
 * a derived table whose query is a recursive WITH query: its anchor the
 * rows START WITH selects (all rows without it), its recursive arm the
 * rows CONNECT BY joins to a row already found, PRIOR naming that row's
 * columns. SEARCH DEPTH FIRST gives Oracle's order (siblings by ORDER
 * SIBLINGS BY, else by the PRIOR columns) and CYCLE on the PRIOR columns
 * stops a loop (an error without NOCYCLE). Its columns are the item's,
 * then LEVEL, CONNECT_BY_ISLEAF and CONNECT_BY_ISCYCLE, then one for each
 * PRIOR c, CONNECT_BY_ROOT c and SYS_CONNECT_BY_PATH (x, s) the query
 * reads (hier_at); * lists only the item's. WHERE then filters the rows. */

static int hier_next_is(const parser_t *q, const char *word)
{
    parser_t look;
    look = *q;
    advance(&look);
    return look.status == DB_OK && look.token == TK_NAME && !look.quoted && keyword(&look, word);
}

/* PRIOR c, CONNECT_BY_ROOT c or SYS_CONNECT_BY_PATH (x, 's') at q; q ends
 * on its last token. Another shape is left for the parser to reject. */
static void hier_item(parser_t *q, hierarchy_t *h)
{
    hier_item_t item;
    parser_t look;
    size_t depth;
    memset(&item, 0, sizeof(item));
    item.start = q->start;
    item.kind = keyword(q, "prior") ? HIER_PRIOR : keyword(q, "connect_by_root") ? HIER_ROOT : HIER_PATH;
    look = *q;
    advance(&look);
    if (item.kind != HIER_PATH) {
        parser_t dot;
        if (look.token != TK_NAME) return;
        item.operand = look.start;
        item.end = item.operand_end = look.end;
        dot = look;
        advance(&dot);
        if (dot.token == TK_DOT) {
            advance(&dot);
            if (dot.token != TK_NAME) return;
            item.end = item.operand_end = dot.end;
            look = dot;
        }
    } else {
        if (look.token != TK_LPAREN) return;
        advance(&look);
        item.operand = look.start;
        depth = 0;
        while (look.status == DB_OK && look.token != TK_END && (depth || look.token != TK_COMMA)) {
            if (look.token == TK_LPAREN) depth++;
            else if (look.token == TK_RPAREN) {
                if (!depth) return;
                depth--;
            }
            advance(&look);
        }
        if (look.token != TK_COMMA) return;
        item.operand_end = look.start;
        advance(&look);
        if (look.token != TK_STRING) return;
        item.separator = look.start;
        item.separator_end = look.end;
        advance(&look);
        if (look.token != TK_RPAREN) return;
        item.end = look.end;
    }
    if (look.status != DB_OK || h->count == HIER_ITEMS) return;
    h->items[h->count++] = item;
    *q = look;
}

/* The query specification's hierarchical clauses, read ahead from the
 * select list to its end; NULL without CONNECT BY. */
static hierarchy_t *hierarchy_scan(parser_t *p)
{
    hierarchy_t h, *out;
    parser_t q;
    size_t depth, i, k, *close;
    int clause, next;
    /* Most queries have no CONNECT BY: look for the word first. */
    for (i = p->start; i + 7 <= p->size; i++) {
        for (k = 0; k < 7 && lower_ascii((unsigned char)p->sql[i + k]) == "connect"[k]; k++) {}
        if (k == 7) break;
    }
    if (i + 7 > p->size) return NULL;
    memset(&h, 0, sizeof(h));
    q = *p;
    depth = 0;
    /* 0 the select list, 1 FROM, 2 WHERE, 3 START WITH, 4 CONNECT BY, 5 a
     * later clause, 6 ORDER SIBLINGS BY's list. */
    clause = 0;
    close = NULL;
    while (q.status == DB_OK && q.token != TK_END && q.token != TK_SEMI) {
        if (q.token == TK_LPAREN) depth++;
        else if (q.token == TK_RPAREN) {
            if (!depth) break;
            depth--;
        } else if (q.token == TK_NAME && !q.quoted) {
            size_t at;
            at = q.start;
            next = -1;
            if (!depth) {
                if (keyword(&q, "union") || keyword(&q, "intersect") || keyword(&q, "except")) break;
                if (!clause && keyword(&q, "from")) next = 1;
                else if (clause == 1 && keyword(&q, "where")) next = 2;
                else if (clause && clause < 5 && keyword(&q, "start") && hier_next_is(&q, "with")) {
                    advance(&q);
                    next = 3;
                } else if (clause && clause < 5 && keyword(&q, "connect") && hier_next_is(&q, "by")) {
                    advance(&q);
                    if (hier_next_is(&q, "nocycle")) {
                        advance(&q);
                        h.nocycle = 1;
                    }
                    next = 4;
                } else if (clause && keyword(&q, "order") && hier_next_is(&q, "siblings")) {
                    advance(&q);
                    if (!hier_next_is(&q, "by")) break;
                    advance(&q);
                    h.siblings_at = at;
                    next = 6;
                } else if (clause && (keyword(&q, "group") || keyword(&q, "having") || keyword(&q, "window") ||
                                      keyword(&q, "qualify") || keyword(&q, "order") || keyword(&q, "limit") ||
                                      keyword(&q, "offset") || keyword(&q, "fetch"))) next = 5;
            }
            if (next >= 0) {
                if (close) *close = at;
                close = NULL;
                if ((clause == 3 || clause == 4) && next != 3 && next != 4) h.clauses_end = at;
                if ((next == 3 || next == 4) && !h.clauses) h.clauses = at;
                if ((next == 3 && h.start_with) || (next == 4 && h.connect)) return NULL;
                if (next == 1) { h.from = q.end; close = &h.from_end; }
                else if (next == 2) { h.where = q.end; close = &h.where_end; }
                else if (next == 3) { h.start_with = q.end; close = &h.start_with_end; }
                else if (next == 4) { h.connect = q.end; close = &h.connect_end; }
                else if (next == 6) { h.siblings = q.end; close = &h.siblings_end; }
                clause = next;
            } else if (clause != 3 && clause != 4 &&
                       (keyword(&q, "prior") || keyword(&q, "connect_by_root") || keyword(&q, "sys_connect_by_path")))
                hier_item(&q, &h);
            else if (keyword(&q, "connect_by_isleaf")) h.isleaf = 1;
            else if (keyword(&q, "connect_by_iscycle")) h.iscycle = 1;
        }
        advance(&q);
    }
    if (close) *close = q.start;
    if (clause == 3 || clause == 4) h.clauses_end = q.start;
    if (!h.connect || !h.from) return NULL;
    out = (hierarchy_t *)db_arena_alloc(p->stmt, sizeof(*out));
    if (!out) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    *out = h;
    return out;
}

/* The text from start to end, its parameters counted. */
static size_t hier_parameters(const parser_t *p, size_t start, size_t end)
{
    parser_t q;
    size_t n;
    if (start >= end) return 0;
    q = *p;
    q.position = start;
    q.hier = NULL;
    advance(&q);
    for (n = 0; q.status == DB_OK && q.token != TK_END && q.start < end; advance(&q)) n += q.token == TK_PARAMETER;
    return n;
}

/* Copy the text from start to end into b, writing each PRIOR c as the
 * found row's column and LEVEL as the new row's level (prior set) or 1.
 * The columns PRIOR names are flagged in used. */
static void hier_condition(parser_t *p, text_buffer_t *b, size_t start, size_t end, char **names, size_t n,
                           int prior, unsigned char *used)
{
    parser_t q;
    size_t copied, i;
    char number[24];
    char *name;
    q = *p;
    q.position = start;
    q.hier = NULL;
    advance(&q);
    copied = start;
    text_add(b, "(", 1);
    while (q.status == DB_OK && q.token != TK_END && q.start < end) {
        if (q.token == TK_NAME && !q.quoted && keyword(&q, "prior")) {
            size_t at;
            at = q.start;
            if (!prior) {
                p->status = db_fail_state(p->stmt->db, "42601", DB_SYNTAX, at, "PRIOR belongs in CONNECT BY");
                return;
            }
            advance(&q);
            if (q.token != TK_NAME) break;
            name = token_text(&q, NULL);
            {
                parser_t dot;
                dot = q;
                advance(&dot);
                if (dot.token == TK_DOT) {
                    advance(&dot);
                    if (dot.token != TK_NAME) break;
                    q = dot;
                    name = token_text(&q, NULL);
                }
            }
            if (!name) { p->status = q.status; return; }
            for (i = 0; i < n && strcmp(names[i], name); i++) {}
            if (i == n) {
                p->status = db_fail_state(p->stmt->db, "42703", DB_NOT_FOUND, at, "PRIOR takes a column of the FROM item");
                return;
            }
            used[i] = 1;
            text_add(b, p->sql + copied, at - copied);
            sprintf(number, "%u", (unsigned)i);
            text_put(b, "\"dsadb parent\".\"dsadb ");
            text_put(b, number);
            text_put(b, "\"");
            copied = q.end;
        } else if (q.token == TK_NAME && !q.quoted && keyword(&q, "level")) {
            parser_t next;
            next = q;
            advance(&next);
            if (next.token != TK_LPAREN && next.token != TK_DOT) {
                text_add(b, p->sql + copied, q.start - copied);
                text_put(b, prior ? "(\"dsadb parent\".\"dsadb level\" + 1)" : "1");
                copied = q.end;
            }
        } else if (q.token == TK_NAME && !q.quoted &&
                   (keyword(&q, "connect_by_root") || keyword(&q, "sys_connect_by_path") ||
                    keyword(&q, "connect_by_isleaf") || keyword(&q, "connect_by_iscycle"))) {
            p->status = db_fail_state(p->stmt->db, "42601", DB_SYNTAX, q.start,
                                      "START WITH and CONNECT BY take PRIOR and LEVEL only");
            return;
        }
        advance(&q);
    }
    if (q.status != DB_OK) { p->status = q.status; return; }
    text_add(b, p->sql + copied, end > copied ? end - copied : 0);
    text_add(b, ")", 1);
}

/* The FROM item's column named by a PRIOR or CONNECT_BY_ROOT operand. */
static size_t hier_column(parser_t *p, const hier_item_t *item, char **names, size_t n)
{
    parser_t q;
    char *name;
    size_t i;
    q = *p;
    q.position = item->operand;
    q.hier = NULL;
    advance(&q);
    name = token_text(&q, NULL);
    if (name && q.end < item->operand_end) {
        advance(&q);
        advance(&q);
        name = token_text(&q, NULL);
    }
    if (!name) { p->status = q.status != DB_OK ? q.status : db_alloc_error(p->stmt->db); return DB_NONE; }
    for (i = 0; i < n && strcmp(names[i], name); i++) {}
    if (i == n) p->status = db_fail_state(p->stmt->db, "42703", DB_NOT_FOUND, item->operand,
                                          "the operand is not a column of the FROM item");
    return i;
}

/* ORDER SIBLINGS BY's keys, each ", (key)", their SEARCH order in
 * orders (" ASC NULLS LAST" and so on, Oracle's defaults); their number. */
static size_t hier_siblings(parser_t *p, const hierarchy_t *h, text_buffer_t *keys, const char **orders)
{
    parser_t look, word;
    size_t count, item_start, item_end, depth, inner;
    int descending, last, nulls;
    if (!h->siblings) return 0;
    look = *p;
    look.hier = NULL;
    look.position = h->siblings;
    advance(&look);
    item_start = h->siblings;
    depth = count = 0;
    while (p->status == DB_OK) {
        if (look.status != DB_OK) { p->status = look.status; break; }
        last = look.token == TK_END || look.start >= h->siblings_end;
        if (!last && look.token == TK_LPAREN) depth++;
        else if (!last && look.token == TK_RPAREN && depth) depth--;
        else if (last || (!depth && look.token == TK_COMMA)) {
            item_end = last ? h->siblings_end : look.start;
            descending = 0;
            nulls = 0;
            word = *p;
            word.hier = NULL;
            word.position = item_start;
            advance(&word);
            inner = 0;
            /* A trailing ASC or DESC, then NULLS FIRST or LAST. */
            while (word.status == DB_OK && word.token != TK_END && word.start < item_end) {
                if (word.token == TK_LPAREN) inner++;
                else if (word.token == TK_RPAREN && inner) inner--;
                else if (!inner && word.token == TK_NAME && !word.quoted &&
                         (keyword(&word, "asc") || keyword(&word, "desc") || keyword(&word, "nulls"))) {
                    size_t at;
                    at = word.start;
                    if (!keyword(&word, "nulls")) {
                        descending = keyword(&word, "desc");
                        advance(&word);
                    }
                    if (word.start < item_end && word.token == TK_NAME && keyword(&word, "nulls")) {
                        advance(&word);
                        nulls = keyword(&word, "last") ? 2 : 1;
                    }
                    item_end = at;
                    break;
                }
                advance(&word);
            }
            if (count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many ORDER SIBLINGS BY keys"); return count; }
            /* Oracle's NULLs: last ascending, first descending. */
            if (!nulls) nulls = descending ? 1 : 2;
            orders[count] = descending ? (nulls == 2 ? " DESC NULLS LAST" : " DESC NULLS FIRST") :
                                         (nulls == 2 ? " ASC NULLS LAST" : " ASC NULLS FIRST");
            text_put(keys, ", (");
            text_add(keys, p->sql + item_start, item_end - item_start);
            text_put(keys, ")");
            count++;
            if (last) break;
            item_start = look.end;
        }
        advance(&look);
    }
    return count;
}

/* A list of "dsadb <prefix><i>" names, i from 0 to n, each where it is
 * flagged (all without flags), each preceded by ", " after the first
 * unless lead is set. */
static size_t hier_names(text_buffer_t *b, const char *prefix, size_t n, const unsigned char *flags, int lead)
{
    char number[24];
    size_t i, written;
    for (i = written = 0; i < n; i++) {
        if (flags && !flags[i]) continue;
        sprintf(number, "%u", (unsigned)i);
        text_put(b, written || lead ? ", \"dsadb " : "\"dsadb ");
        text_put(b, prefix);
        text_put(b, number);
        text_put(b, "\"");
        written++;
    }
    return written;
}

/* FROM's one item in a hierarchical query: the derived table above. */
static void hierarchy_from(parser_t *p)
{
    static const char *const pseudo[] = { "level", "connect_by_isleaf", "connect_by_iscycle" };
    hierarchy_t *h;
    db_stmt_t *s, *input;
    db_derived_t probe, *out, **tail;
    db_projection_t projection;
    text_buffer_t b, keys;
    parser_t q;
    char *names[DB_MAX_COLUMNS], *alias, *text, number[24];
    const char *orders[DB_MAX_COLUMNS];
    unsigned char used[DB_MAX_COLUMNS];
    size_t n, i, j, siblings, offset, start_params, connect_params;
    int loop;
    h = p->hier;
    s = p->stmt;
    offset = p->start;
    /* The item's columns and name, from SELECT * FROM item. */
    if (p->query_depth >= 32 || ++p->queries > 64) { parse_fail(p, DB_LIMIT, "too many nested queries"); return; }
    p->status = db_statement_new(s->db, &input);
    if (p->status != DB_OK) return;
    p->query_depth++;
    p->stmt = input;
    input->kind = ST_SELECT;
    input->star = 1;
    memset(&projection, 0, sizeof(projection));
    projection.name = "*";
    projection.expr = node(p, OP_STAR, p->start);
    if (projection.expr && ds_vec_push(&input->projections, &projection) != DS_OK)
        p->status = db_alloc_error(s->db);
    if (p->status == DB_OK) from_clause(p);
    if (p->status == DB_OK && (ds_vec_size(&input->joins) || p->start < h->from_end))
        p->status = db_fail_state(s->db, "0A000", DB_TYPE, offset,
                                  "CONNECT BY reads one table, view or derived table");
    if (p->status == DB_OK && db_parameter_count(input))
        p->status = db_fail_state(s->db, "0A000", DB_TYPE, offset, "a hierarchical query's FROM item takes no parameters");
    if (p->status == DB_OK) p->status = db_compile(input);
    p->stmt = s;
    p->query_depth--;
    alias = NULL;
    n = 0;
    memset(&probe, 0, sizeof(probe));
    probe.query = input;
    if (p->status == DB_OK) p->status = db_derived_schema(&probe, (char *)"dsadb input", NULL, 0);
    if (p->status == DB_OK) {
        const char *name;
        name = input->alias ? input->alias : input->table_name ? db_bare_name(input->table_name) : "dsadb input";
        alias = db_arena_copy(s, name, strlen(name));
        if (!alias) p->status = db_alloc_error(s->db);
        n = ds_vec_size(&probe.table->columns);
        for (i = 0; p->status == DB_OK && i < n; i++) {
            name = ((db_column_t *)ds_vec_at(&probe.table->columns, i))->name;
            names[i] = db_arena_copy(s, name, strlen(name));
            if (!names[i]) p->status = db_alloc_error(s->db);
            for (j = 0; p->status == DB_OK && j < sizeof(pseudo) / sizeof(pseudo[0]); j++)
                if (!strcmp(names[i], pseudo[j]))
                    p->status = db_fail_state(s->db, "42701", DB_CONSTRAINT, offset,
                                              "a hierarchical query's FROM item has a column named as a pseudocolumn");
        }
    }
    if (probe.table) db_table_destroy(s->db, probe.table);
    db_finalize(input);
    if (p->status != DB_OK) return;
    if (n + 4 + h->count + 1 > DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many columns in a hierarchical query"); return; }
    /* Parameters keep their places only where the text is read once and
     * in order. */
    start_params = hier_parameters(p, h->start_with, h->start_with_end);
    connect_params = hier_parameters(p, h->connect, h->connect_end);
    for (i = 0; i < h->count; i++)
        if (h->items[i].kind == HIER_PATH && hier_parameters(p, h->items[i].operand, h->items[i].separator_end)) break;
    if (i < h->count || hier_parameters(p, h->siblings, h->siblings_end) ||
        ((start_params || connect_params) && hier_parameters(p, h->where, h->where_end)) ||
        (start_params && connect_params && h->connect < h->start_with)) {
        p->status = db_fail_state(s->db, "0A000", DB_TYPE, offset,
                                  "a hierarchical query takes parameters in START WITH and CONNECT BY, or in WHERE");
        return;
    }
    memset(&keys, 0, sizeof(keys));
    keys.db = s->db;
    siblings = hier_siblings(p, h, &keys, orders);
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    memset(used, 0, sizeof(used));
    /* WITH RECURSIVE "dsadb hierarchy" (the item's columns, the level,
     * the items, the sibling keys) AS (anchor UNION ALL recursive arm). */
    text_put(&b, "WITH RECURSIVE \"dsadb hierarchy\" (");
    hier_names(&b, "", n, NULL, 0);
    text_put(&b, ", \"dsadb level\"");
    hier_names(&b, "item ", h->count, NULL, 1);
    hier_names(&b, "sibling ", siblings, NULL, 1);
    text_put(&b, ") AS (SELECT ");
    text_quoted(&b, alias, '"');
    text_put(&b, ".*, 1");
    for (i = 0; i < h->count && p->status == DB_OK; i++) {
        const hier_item_t *item;
        item = &h->items[i];
        text_put(&b, ", ");
        if (item->kind == HIER_PATH) {
            text_add(&b, p->sql + item->separator, item->separator_end - item->separator);
            text_put(&b, " || COALESCE(CAST((");
            text_add(&b, p->sql + item->operand, item->operand_end - item->operand);
            text_put(&b, ") AS TEXT), '')");
            continue;
        }
        j = hier_column(p, item, names, n);
        if (p->status != DB_OK) break;
        /* PRIOR c of a root is NULL, of c's type. */
        if (item->kind == HIER_PRIOR) text_put(&b, "CASE WHEN 1 = 0 THEN ");
        text_quoted(&b, alias, '"');
        text_put(&b, ".");
        text_quoted(&b, names[j], '"');
        if (item->kind == HIER_PRIOR) text_put(&b, " END");
    }
    text_add(&b, keys.data ? keys.data : "", keys.size);
    text_put(&b, " FROM ");
    text_add(&b, p->sql + h->from, h->from_end - h->from);
    if (h->start_with && p->status == DB_OK) {
        text_put(&b, " WHERE ");
        hier_condition(p, &b, h->start_with, h->start_with_end, names, n, 0, used);
    }
    text_put(&b, " UNION ALL SELECT ");
    text_quoted(&b, alias, '"');
    text_put(&b, ".*, \"dsadb parent\".\"dsadb level\" + 1");
    for (i = 0; i < h->count && p->status == DB_OK; i++) {
        const hier_item_t *item;
        item = &h->items[i];
        text_put(&b, ", \"dsadb parent\".\"dsadb ");
        if (item->kind == HIER_PRIOR) {
            j = hier_column(p, item, names, n);
            sprintf(number, "%u", (unsigned)j);
            text_put(&b, number);
            text_put(&b, "\"");
            continue;
        }
        sprintf(number, "%u", (unsigned)i);
        text_put(&b, "item ");
        text_put(&b, number);
        text_put(&b, "\"");
        if (item->kind == HIER_PATH) {
            text_put(&b, " || ");
            text_add(&b, p->sql + item->separator, item->separator_end - item->separator);
            text_put(&b, " || COALESCE(CAST((");
            text_add(&b, p->sql + item->operand, item->operand_end - item->operand);
            text_put(&b, ") AS TEXT), '')");
        }
    }
    text_add(&b, keys.data ? keys.data : "", keys.size);
    db_free(s->db, keys.data);
    text_put(&b, " FROM \"dsadb hierarchy\" AS \"dsadb parent\", ");
    text_add(&b, p->sql + h->from, h->from_end - h->from);
    text_put(&b, " WHERE ");
    if (p->status == DB_OK) hier_condition(p, &b, h->connect, h->connect_end, names, n, 1, used);
    if (p->status != DB_OK || keys.failed) {
        if (p->status == DB_OK) p->status = db_alloc_error(s->db);
        db_free(s->db, b.data);
        return;
    }
    /* Depth first, siblings by their keys, else by the PRIOR columns. */
    text_put(&b, ") SEARCH DEPTH FIRST BY ");
    for (i = 0; i < siblings; i++) {
        sprintf(number, "%u", (unsigned)i);
        text_put(&b, i ? ", \"dsadb sibling " : "\"dsadb sibling ");
        text_put(&b, number);
        text_put(&b, "\"");
        text_put(&b, orders[i]);
    }
    if (!siblings && !hier_names(&b, "", n, used, 0)) text_put(&b, "\"dsadb 0\"");
    text_put(&b, " SET \"dsadb order\"");
    /* A row whose PRIOR columns repeat an ancestor's closes a loop. */
    loop = 0;
    for (i = 0; i < n; i++) loop |= used[i];
    if (loop) {
        text_put(&b, " CYCLE ");
        hier_names(&b, "", n, used, 0);
        text_put(&b, " SET \"dsadb cycle\" USING \"dsadb path\"");
    }
    text_put(&b, " SELECT ");
    for (i = 0; i < n; i++) {
        sprintf(number, "%u", (unsigned)i);
        text_put(&b, "\"dsadb ");
        text_put(&b, number);
        text_put(&b, "\" AS ");
        text_quoted(&b, names[i], '"');
        text_put(&b, ", ");
    }
    text_put(&b, "\"dsadb level\" AS \"level\"");
    /* In depth-first order a row's children follow it, one level down. */
    if (h->isleaf)
        text_put(&b, ", CASE WHEN LEAD(\"dsadb level\") OVER (ORDER BY \"dsadb order\") > \"dsadb level\" "
                     "THEN 0 ELSE 1 END AS \"connect_by_isleaf\"");
    else text_put(&b, ", 0 AS \"connect_by_isleaf\"");
    if (loop && h->iscycle)
        text_put(&b, ", CASE WHEN EXISTS (SELECT 1 FROM \"dsadb hierarchy\" AS \"dsadb child\" WHERE "
                     "\"dsadb child\".\"dsadb cycle\" AND \"dsadb child\".\"dsadb level\" = \"dsadb h\".\"dsadb level\" + 1 "
                     "AND STARTS_WITH(\"dsadb child\".\"dsadb order\", \"dsadb h\".\"dsadb order\")) "
                     "THEN 1 ELSE 0 END AS \"connect_by_iscycle\"");
    else text_put(&b, ", 0 AS \"connect_by_iscycle\"");
    hier_names(&b, "item ", h->count, NULL, 1);
    if (loop && !h->nocycle) text_put(&b, ", \"dsadb cycle\" AS \"dsadb loop\"");
    text_put(&b, " FROM \"dsadb hierarchy\" AS \"dsadb h\"");
    if (loop && h->nocycle) text_put(&b, " WHERE NOT \"dsadb h\".\"dsadb cycle\"");
    text_put(&b, " ORDER BY \"dsadb h\".\"dsadb order\"");
    text = b.failed || !b.data ? NULL : db_arena_copy(s, b.data, b.size);
    db_free(s->db, b.data);
    if (!text) { p->status = db_alloc_error(s->db); return; }
    /* Compiled like a derived table in the item's place. */
    out = (db_derived_t *)db_arena_alloc(s, sizeof(*out));
    if (!out) { p->status = db_alloc_error(s->db); return; }
    tail = &s->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = out;
    out->preceding = ds_vec_size(&s->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = s;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.scope = p->scope;
    q.replacing = p->replacing;
    q.in_function = p->in_function;
    advance(&q);
    nested_query(&q, &out->query, 0);
    if (q.status == DB_OK && q.token != TK_END) q.status = db_fail(s->db, DB_SYNTAX, 0, "invalid CONNECT BY");
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) {
        /* Its errors point at the clauses, not at the generated text. */
        if (p->status != DB_NOMEM) s->db->error.offset = h->clauses;
        return;
    }
    out->parameters = db_parameter_count(out->query);
    if (out->query->uses_clock) s->uses_clock = 1;
    p->status = db_derived_schema(out, alias, NULL, 0);
    if (p->status != DB_OK) return;
    out->table->star_columns = n;
    if (loop && !h->nocycle) out->loop_column = n + 3 + h->count + 1;
    s->left_derived = out;
    s->table_name = alias;
    s->alias = alias;
}

/* A recursive arm `FROM t JOIN r ON ...` (or `FROM t, r`), r the working
 * table and t a table: read as `FROM r JOIN t ON ...`, so the arm reads
 * the working table as it grows and probes t, which it hashes once
 * (db.c, stream_recursive). Only an inner join of two plain items whose
 * select list has no star, so the order changes nothing but speed. */
static void recursive_first(parser_t *p)
{
    db_stmt_t *s;
    db_join_t *j;
    db_projection_t *item;
    char *name, *alias;
    size_t i;
    s = p->stmt;
    if (!p->recursion.cte || p->recursion.sc || p->query_depth != p->recursion.depth + 1 ||
        ds_vec_size(&s->joins) != 1 || s->left_derived || s->info != INFO_NONE || s->series ||
        s->left_refs || s->sample_filter || !s->table_name) return;
    j = (db_join_t *)ds_vec_at(&s->joins, 0);
    if (j->derived != p->recursion.cte || (j->kind != JOIN_INNER && j->kind != JOIN_CROSS) || j->natural ||
        j->using_columns || j->lateral_refs || j->lateral_stale || j->info != INFO_NONE) return;
    for (i = 0; i < ds_vec_size(&s->projections); i++) {
        item = (db_projection_t *)ds_vec_at(&s->projections, i);
        if (!item->expr || item->expr->op == OP_STAR || item->star_edits) return;
    }
    name = s->table_name;
    alias = s->alias ? s->alias : (char *)db_bare_name(s->table_name);
    s->table_name = j->name;
    s->alias = j->alias;
    s->left_derived = j->derived;
    j->name = name;
    j->alias = alias;
    j->derived = NULL;
}

static void select_rows(parser_t *p)
{
    hierarchy_t *saved;
    distinct_on_t *on;
    srf_item_t srf, *outer_srf;
    on = NULL;
    memset(&srf, 0, sizeof(srf));
    saved = p->hier;
    p->hier = hierarchy_scan(p);
    if (p->status != DB_OK) { p->hier = saved; return; }
    p->stmt->kind = ST_SELECT;
    p->stmt->distinct = take_keyword(p, "distinct");
    if (!p->stmt->distinct) take_keyword(p, "all");
    else if (keyword(p, "on") && followed_by(p, TK_LPAREN, NULL)) {
        on = distinct_on_list(p);
        p->stmt->distinct = 0;
    }
    if (keyword(p, "top")) {
        parser_t look;
        look = *p;
        advance(&look);
        if (look.token == TK_NUMBER || look.token == TK_LPAREN || look.token == TK_PARAMETER) {
            *p = look;
            top_clause(p);
        }
    }
    outer_srf = p->srf;
    p->srf = &srf;
    projection_list(p);
    p->srf = outer_srf;
    if (srf.kind && p->hier && p->status == DB_OK)
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, srf.start,
                                  "a set-returning function in a hierarchical query's select list");
    if (take_keyword(p, "from")) {
        if (p->hier) hierarchy_from(p);
        else if (srf.kind) srf_from(p, &srf, 1);
        else {
            from_clause(p);
            if (p->status == DB_OK) recursive_first(p);
        }
    } else if (srf.kind && p->status == DB_OK) srf_from(p, &srf, 0);
    if (take_keyword(p, "where")) p->stmt->where = expression(p, 0);
    /* START WITH and CONNECT BY went into the FROM item's query. */
    if (p->hier && p->status == DB_OK && p->start == p->hier->clauses)
        while (p->status == DB_OK && p->token != TK_END && p->start < p->hier->clauses_end) advance(p);
    if (p->stmt->sample_filter && p->status == DB_OK)
        p->stmt->where = conjoin(p, p->stmt->where, p->stmt->sample_filter);
    if (take_keyword(p, "group")) {
        group_clause(p);
        if (srf.kind && p->status == DB_OK) srf.kind = -1;
    }
    if (take_keyword(p, "having")) p->stmt->having = expression(p, 0);
    if (take_keyword(p, "window")) window_clause(p);
    if (take_keyword(p, "qualify")) p->stmt->qualify = expression(p, 0);
    if (srf.kind && p->status == DB_OK) {
        /* PostgreSQL expands the rows after grouping and windows; here
         * the call joins the rows before them. */
        size_t i;
        int grouped;
        grouped = srf.kind < 0 || p->stmt->having != NULL;
        for (i = 0; i < ds_vec_size(&p->stmt->projections) && !grouped; i++) {
            const db_expr_t *e;
            e = ((db_projection_t *)ds_vec_at(&p->stmt->projections, i))->expr;
            grouped = has_op(e, OP_AGG, 0) || has_op(e, OP_WINDOW, 0);
        }
        if (grouped)
            p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, srf.start,
                                      "a set-returning function in the select list of a grouped or windowed query");
    }
    p->hier_tail = p->hier;
    p->hier = saved;
    /* Its ORDER BY, when one follows, decides which row of each group is
     * kept (query_tail); before a set operator, or without one, any row. */
    if (on && p->status == DB_OK) {
        if (keyword(p, "order") && p->tail_stmt == p->stmt) p->distinct_on = on;
        else distinct_on_qualify(p, on);
    }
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

static db_set_t *set_node(parser_t *p, size_t width);

/* The name of a set operation's output column: its left operand's. */
static const char *set_column_name(const db_set_t *node, size_t i)
{
    while (node->op != SET_INPUT) {
        if (node->left_map) i = node->left_map[i];
        node = node->left;
    }
    return ((db_projection_t *)ds_vec_at(&node->input->projections, i))->name;
}

static size_t set_widest(const db_set_t *node)
{
    size_t a, b;
    if (node->op == SET_INPUT) return node->width;
    a = set_widest(node->left);
    b = set_widest(node->right);
    a = a > b ? a : b;
    return a > node->width ? a : node->width;
}

/* CORRESPONDING [BY (names)]: the named columns, or those both operands
 * have, in the left operand's order (SQL:2023 F301). */
static db_set_t *corresponding(parser_t *p, db_set_t *left, db_set_t *right, char **by, size_t by_count)
{
    db_set_t *parent;
    size_t i, j, k, count, maps[2][DB_MAX_COLUMNS];
    const char *names[DB_MAX_COLUMNS], *name;
    count = 0;
    for (i = 0; i < (by_count ? by_count : left->width); i++) {
        name = by_count ? by[i] : set_column_name(left, i);
        for (k = 0; k < count; k++)
            if (!strcmp(names[k], name)) { parse_fail(p, DB_CONSTRAINT, "duplicate CORRESPONDING column"); return NULL; }
        for (j = 0; j < 2; j++) {
            const db_set_t *side;
            side = j ? right : left;
            for (maps[j][count] = 0; maps[j][count] < side->width; maps[j][count]++)
                if (!strcmp(set_column_name(side, maps[j][count]), name)) break;
            if (maps[j][count] == side->width) break;
            for (k = maps[j][count] + 1; k < side->width; k++)
                if (!strcmp(set_column_name(side, k), name)) {
                    parse_fail(p, DB_CONSTRAINT, "ambiguous CORRESPONDING column"); return NULL;
                }
        }
        if (j < 2) {
            if (by_count) { parse_fail(p, DB_NOT_FOUND, "CORRESPONDING BY column not in both operands"); return NULL; }
            continue;
        }
        names[count++] = name;
    }
    if (!count) { parse_fail(p, DB_TYPE, "CORRESPONDING operands share no column names"); return NULL; }
    parent = set_node(p, count);
    if (!parent) return NULL;
    parent->left_map = (size_t *)db_arena_alloc(p->stmt, count * sizeof(size_t));
    parent->right_map = (size_t *)db_arena_alloc(p->stmt, count * sizeof(size_t));
    if (!parent->left_map || !parent->right_map) { p->status = db_alloc_error(p->stmt->db); return NULL; }
    memcpy(parent->left_map, maps[0], count * sizeof(size_t));
    memcpy(parent->right_map, maps[1], count * sizeof(size_t));
    return parent;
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
    size_t i, by_count;
    char *by[DB_MAX_COLUMNS];
    int precedence, all, matched;
    /* An input may read what the compound may: the queries around it, the
     * function's parameters, the routine's variables. */
    p->correlate = 1;
    if (p->token == TK_LPAREN) {
        advance(p);
        d = child_source(p, 0);
    } else d = child_source(p, 1);
    p->correlate = 0;
    if (!d) return NULL;
    d->arm_label = label;
    d->arm_refs = outer_operands(p, d, NULL);
    if (p->status != DB_OK) return NULL;
    if (!d->correlated) d->arm_refs = NULL;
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
        by_count = 0;
        matched = take_keyword(p, "corresponding");
        if (matched && take_keyword(p, "by")) {
            expect(p, TK_LPAREN);
            name_sequence(p, by, &by_count);
            expect(p, TK_RPAREN);
            if (p->status != DB_OK) return NULL;
        }
        if (op == SET_UNION) label = all ? "UNION ALL" : "UNION";
        else if (op == SET_INTERSECT) label = all ? "INTERSECT ALL" : "INTERSECT";
        else label = all ? "EXCEPT ALL" : "EXCEPT";
        right = set_expression(p, precedence + 1, label);
        if (!right) return NULL;
        if (matched) parent = corresponding(p, left, right, by, by_count);
        else if (left->width != right->width) {
            parse_fail(p, DB_TYPE, "set operation column counts differ"); return NULL;
        } else parent = set_node(p, left->width);
        if (!parent) return NULL;
        parent->op = op;
        parent->all = all;
        parent->left = left;
        parent->right = right;
        left = parent;
    }
    return left;
}

static void compound_outputs(parser_t *p);

static void compound_query(parser_t *p)
{
    p->stmt->kind = ST_SELECT;
    p->stmt->compound = set_expression(p, 1, "INPUT");
    if (p->status == DB_OK) compound_outputs(p);
}

/* GROUP BY [DISTINCT] with ROLLUP, CUBE or GROUPING SETS in this block. */
static int has_grouping_sets(const parser_t *p)
{
    parser_t look;
    int depth, grouping, element;
    look = *p;
    depth = grouping = element = 0;
    while (look.status == DB_OK && look.token != TK_END && look.token != TK_SEMI) {
        /* `()` or `(a, b)` starting a grouping element, not a call's list. */
        if (element && !depth && look.token == TK_LPAREN && composite_list(&look)) return 1;
        element = grouping && !depth && look.token == TK_COMMA;
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN) {
            if (!depth) break;
            depth--;
        } else if (!depth && !grouping && keyword(&look, "group") && followed_by(&look, TK_END, "by")) {
            advance(&look);
            grouping = element = 1;
            if (followed_by(&look, TK_END, "distinct")) return 1;
        } else if (grouping && !depth &&
                   (keyword(&look, "having") || keyword(&look, "window") || keyword(&look, "qualify") ||
                    keyword(&look, "order") || keyword(&look, "limit") || keyword(&look, "offset") ||
                    keyword(&look, "fetch") || keyword(&look, "union") || keyword(&look, "intersect") ||
                    keyword(&look, "except"))) return 0;
        else if (grouping && (((keyword(&look, "rollup") || keyword(&look, "cube")) &&
                               followed_by(&look, TK_LPAREN, NULL)) ||
                              (keyword(&look, "grouping") && followed_by(&look, TK_END, "sets")))) return 1;
        advance(&look);
    }
    return 0;
}

/* Parse the block once per grouping set and combine the arms with UNION
 * ALL. Later arms take their parameter values from the first arm. */
static void grouping_query(parser_t *p)
{
    db_stmt_t *s;
    db_set_t *left, *right, *parent;
    db_derived_t *d, *first;
    grouping_t saved;
    parser_t start;
    size_t i, end;
    s = p->stmt;
    s->kind = ST_SELECT;
    saved = p->grouping;
    start = *p;
    p->grouping.active = 1;
    p->grouping.arm = 0;
    p->grouping.count = 1;
    p->grouping.depth = p->query_depth + 1;
    left = NULL;
    p->correlate = 1;
    first = d = child_source(p, 1);
    p->correlate = 0;
    if (d && (d->query->windowed || d->query->distinct))
        parse_fail(p, DB_SYNTAX, "window functions and DISTINCT are unsupported with grouping sets");
    if (d && p->status == DB_OK) {
        d->arm_refs = outer_operands(p, d, NULL);
        if (!d->correlated) d->arm_refs = NULL;
    }
    if (d && p->status == DB_OK) {
        d->arm_label = "GROUPING SET";
        left = set_node(p, db_column_count(d->query));
        if (left) left->input = d->query;
    }
    end = p->position;
    for (i = 1; left && i < p->grouping.count && p->status == DB_OK; i++) {
        p->position = start.position; p->start = start.start; p->end = start.end;
        p->token = start.token; p->number = start.number; p->quoted = start.quoted;
        p->grouping.arm = i;
        p->correlate = 1;
        d = child_source(p, 1);
        p->correlate = 0;
        if (!d) break;
        if (p->position != end) { parse_fail(p, DB_ERROR, "grouping set arms differ"); break; }
        d->arm_refs = outer_operands(p, d, NULL);
        if (p->status != DB_OK) break;
        if (!d->correlated) d->arm_refs = NULL;
        d->arm_label = "GROUPING SET";
        d->clone_of = first;
        d->parameters = 0;
        right = set_node(p, left->width);
        parent = set_node(p, left->width);
        if (!right || !parent) break;
        right->input = d->query;
        parent->op = SET_UNION;
        parent->all = 1;
        parent->left = left;
        parent->right = right;
        left = parent;
    }
    p->grouping = saved;
    if (p->status != DB_OK || !left) return;
    s->compound = left;
    compound_outputs(p);
}

static void compound_outputs(parser_t *p)
{
    db_stmt_t *s;
    db_set_t *first;
    db_projection_t projection;
    size_t i;
    s = p->stmt;
    first = s->compound;
    p->status = db_set_types(s, s->compound);
    if (p->status != DB_OK) return;
    s->set_row = (db_value_t *)db_arena_alloc(s, set_widest(first) * sizeof(db_value_t));
    if (!s->set_row) { p->status = db_alloc_error(s->db); return; }
    for (i = 0; i < first->width; i++) {
        memset(&projection, 0, sizeof(projection));
        projection.expr = node(p, OP_SET_FIELD, p->start);
        if (!projection.expr) return;
        projection.expr->index = i;
        projection.name = (char *)set_column_name(first, i);
        projection.named = 1;
        if (ds_vec_push(&s->projections, &projection) != DS_OK) {
            p->status = db_alloc_error(s->db); return;
        }
    }
}

static void insert_statement(parser_t *p);

static void read_query(parser_t *p)
{
    db_derived_t *saved, *d;
    db_stmt_t *tail;
    char *name;
    int recursive, modify;
    saved = p->scope;
    tail = p->tail_stmt;
    modify = p->with_modify;
    p->with_modify = 0;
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
        /* WITH ... INSERT, UPDATE, DELETE or MERGE: the statement reads
         * the WITH queries as tables, as PostgreSQL's does. */
        if (modify && p->status == DB_OK &&
            (keyword(p, "insert") || keyword(p, "update") || keyword(p, "delete") || keyword(p, "merge"))) {
            if (take_keyword(p, "update")) modify_rows(p, ST_UPDATE);
            else if (take_keyword(p, "delete")) modify_rows(p, ST_DELETE);
            else if (take_keyword(p, "merge")) merge_statement(p);
            else insert_statement(p);
            p->tail_stmt = tail;
            p->scope = saved;
            return;
        }
    }
    if (p->status == DB_OK) {
        p->tail_stmt = p->stmt;
        if (p->token == TK_LPAREN || has_set_operator(p)) compound_query(p);
        else if (has_grouping_sets(p)) grouping_query(p);
        else query_head(p);
        if (p->status == DB_OK) query_tail(p);
    }
    p->tail_stmt = tail;
    p->scope = saved;
}

/* Transaction modes: ISOLATION LEVEL ..., READ ONLY | READ WRITE and
 * [NOT] DEFERRABLE, comma separated. Beside other sessions' transactions,
 * READ COMMITTED parks while they run, REPEATABLE READ reads a snapshot
 * (concurrency.c) and SERIALIZABLE a snapshot whose read-write
 * dependencies are watched (ssi.c), or keeps the database
 * (serializable_isolation = exclusive). */
static void transaction_modes(parser_t *p)
{
    while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) {
        if (take_keyword(p, "isolation")) {
            expect_keyword(p, "level");
            if (take_keyword(p, "serializable")) p->stmt->isolation = 3;
            else if (take_keyword(p, "repeatable")) {
                expect_keyword(p, "read");
                p->stmt->isolation = 2;
            } else if (take_keyword(p, "read")) {
                if (!take_keyword(p, "committed")) expect_keyword(p, "uncommitted");
                p->stmt->isolation = 1;
            } else { parse_fail(p, DB_SYNTAX, "expected an isolation level"); return; }
        } else if (take_keyword(p, "read")) {
            if (take_keyword(p, "only")) p->stmt->access_mode = 1;
            else { expect_keyword(p, "write"); p->stmt->access_mode = 2; }
        } else if (take_keyword(p, "not")) expect_keyword(p, "deferrable");
        else if (!take_keyword(p, "deferrable")) { parse_fail(p, DB_SYNTAX, "expected a transaction mode"); return; }
        /* Commas between modes, or PostgreSQL's spaces. */
        if (p->token == TK_COMMA) advance(p);
        else if (!keyword(p, "isolation") && !keyword(p, "read") && !keyword(p, "not") && !keyword(p, "deferrable"))
            break;
    }
}

/* PREPARE TRANSACTION 'gid', COMMIT PREPARED 'gid', ROLLBACK PREPARED
 * 'gid': the word after this one is TRANSACTION or PREPARED, and a string
 * follows it. */
static int prepared_follows(const parser_t *p)
{
    parser_t look;
    look = *p;
    advance(&look);
    if (!keyword(&look, keyword(p, "prepare") ? "transaction" : "prepared")) return 0;
    advance(&look);
    return look.status == DB_OK && look.token == TK_STRING && !look.binary;
}

/* CREATE, ALTER or DROP PUBLICATION or SUBSCRIPTION: the statement's text,
 * read by logical.c when it runs. */
static void logical_statement(parser_t *p)
{
    size_t start, end;
    start = p->start;
    for (end = p->size; end > start && (space((unsigned char)p->sql[end - 1]) || p->sql[end - 1] == ';'); end--) {}
    p->stmt->kind = ST_LOGICAL;
    p->stmt->gid = db_arena_copy(p->stmt, p->sql + start, end - start);
    if (!p->stmt->gid) { p->status = db_alloc_error(p->stmt->db); return; }
    p->position = p->size;
    advance(p);
}

/* The transaction identifier: a string without NUL. */
static void gid_literal(parser_t *p)
{
    char *text;
    size_t size;
    size = 0;
    text = string_literal(p, &size);
    if (p->status != DB_OK || !text) return;
    if (memchr(text, '\0', size)) {
        parse_fail(p, DB_SYNTAX, "a transaction identifier cannot contain NUL");
        return;
    }
    p->stmt->gid = text;
}

/* BEGIN [NOT] ATOMIC ... END as a statement of its own: SQL/PSM's
 * compound statement, run once as a procedure without a name or
 * parameters would be (routine.c), its names resolved as the session's. */
static void block_statement(parser_t *p)
{
    db_stmt_t *s;
    db_routine_t *r;
    db_status_t status;
    char *text;
    size_t begin, end, mark;
    s = p->stmt;
    begin = p->start;
    end = p->size;
    while (end > begin && (space((unsigned char)p->sql[end - 1]) || p->sql[end - 1] == ';')) end--;
    text = routine_text(p, "PROCEDURE () ", begin, end, &mark);
    if (!text) return;
    r = (db_routine_t *)db_alloc(s->db, sizeof(*r));
    if (!r) { p->status = db_alloc_error(s->db); return; }
    status = db_routine_parse(s->db, text, 1, r);
    if (status == DB_OK) db_routine_free(s->db, r);
    db_free(s->db, r);
    if (status != DB_OK) {
        p->status = status;
        if (s->db->error.offset >= 13 + mark) s->db->error.offset += begin - 13 - mark;
        return;
    }
    while (p->status == DB_OK && p->token != TK_END) advance(p);
    s->kind = ST_CALL;
    s->call_name = "block";
    s->call_text = text;
    s->call_count = 0;
    {
        /* Its ? markers are the statement's parameters, written into
         * the block as literals of their values when it runs (db_call). */
        size_t n;
        db_parameter_t none;
        memset(&none, 0, sizeof(none));
        for (n = db_block_markers(text, NULL, 0); p->status == DB_OK && n; n--)
            if (ds_vec_push(&s->parameters, &none) != DS_OK) p->status = db_alloc_error(s->db);
    }
}

static void transaction_statement(parser_t *p)
{
    db_stmt_t *s;
    s = p->stmt;
    if (keyword(p, "begin")) {
        parser_t look;
        look = *p;
        advance(&look);
        if (keyword(&look, "atomic") || (keyword(&look, "not") && followed_by(&look, TK_END, "atomic"))) {
            block_statement(p);
            return;
        }
    }
    if (take_keyword(p, "start")) {
        expect_keyword(p, "transaction"); s->kind = ST_BEGIN;
        transaction_modes(p);
    } else if (take_keyword(p, "begin")) {
        if (!take_keyword(p, "work")) take_keyword(p, "transaction");
        s->kind = ST_BEGIN;
        transaction_modes(p);
    } else if (take_keyword(p, "set")) {
        if (take_keyword(p, "constraints") || take_keyword(p, "constraint")) {
            s->kind = ST_SET_CONSTRAINTS;
            if (!take_keyword(p, "all")) {
                while (p->status == DB_OK) {
                    db_check_def_t def;
                    memset(&def, 0, sizeof(def));
                    def.offset = p->start;
                    def.name = identifier(p);
                    if (p->status == DB_OK && ds_vec_push(&s->check_defs, &def) != DS_OK)
                        p->status = db_alloc_error(s->db);
                    if (p->token != TK_COMMA) break;
                    advance(p);
                }
            }
            s->constraints_deferred = take_keyword(p, "deferred");
            if (!s->constraints_deferred) expect_keyword(p, "immediate");
            return;
        }
        if (keyword(p, "session") || keyword(p, "role")) {
            /* SET SESSION AUTHORIZATION 'user' | name (19.2), SET ROLE name |
             * NONE (19.3). */
            parser_t look;
            look = *p;
            advance(&look);
            if (keyword(p, "role") || keyword(&look, "authorization")) {
                s->kind = ST_SET_AUTHORIZATION;
                s->cursor_flags = keyword(p, "role");
                *p = look;
                if (!s->cursor_flags) advance(p);
                if (s->cursor_flags && take_keyword(p, "none")) return;
                /* PostgreSQL's SET SESSION AUTHORIZATION DEFAULT: the
                 * session's own user again, the database owner here. */
                if (!s->cursor_flags && take_keyword(p, "default")) return;
                if (p->status == DB_OK && p->token == TK_STRING && !p->binary) {
                    size_t size;
                    s->cursor_name = string_literal(p, &size);
                    if (s->cursor_name && (!size || size > 63 || memchr(s->cursor_name, '\0', size)))
                        parse_fail(p, DB_RANGE, "a user or role name has 1 to 63 bytes");
                } else s->cursor_name = identifier(p);
                return;
            }
        }
        if (keyword(p, "local") || (keyword(p, "session") && !followed_by(p, TK_END, "characteristics"))) {
            s->set_local = keyword(p, "local");
            advance(p);
        }
        if (keyword(p, "search_path") || keyword(p, "timezone") || keyword(p, "time_zone")) {
            /* PostgreSQL's SET search_path TO s, ... (the first schema but
             * "$user" and pg_catalog becomes the default) and SET timezone
             * TO 'zone' (SET TIME ZONE). */
            int zone;
            zone = !keyword(p, "search_path");
            advance(p);
            if (!take_keyword(p, "to") && p->token == TK_EQ) advance(p);
            if (zone) {
                s->kind = ST_SET_ZONE;
                s->zone_minutes = 0;
                if (take_keyword(p, "local") || take_keyword(p, "default")) return;
                if (p->token == TK_AT) {
                    /* MySQL's SET time_zone = @saved: back to the session's
                     * own, UTC here. */
                    advance(p);
                    identifier(p);
                    return;
                }
                if (p->status == DB_OK && ((p->token == TK_STRING && !p->binary) || p->token == TK_NAME)) {
                    char *text;
                    size_t size;
                    /* A displacement, UTC, or a zone's name (Europe/Rome),
                     * which SET finds (zones.c). */
                    text = p->token == TK_STRING ? string_literal(p, &size) : identifier(p);
                    if (text && !db_zone_text(text, strlen(text), &s->zone_minutes)) s->zone_name = text;
                    return;
                }
                parse_fail(p, DB_SYNTAX, "SET timezone takes a displacement, UTC or a zone's name");
                return;
            }
            s->kind = ST_SET_SCHEMA;
            while (p->status == DB_OK) {
                char *name;
                if (p->token == TK_STRING && !p->binary) {
                    size_t size;
                    name = string_literal(p, &size);
                } else name = identifier(p);
                if (p->status != DB_OK) return;
                if (!s->cursor_name && strcmp(name, "$user") && strcmp(name, "pg_catalog")) s->cursor_name = name;
                if (p->token != TK_COMMA) break;
                advance(p);
            }
            if (p->status == DB_OK && !s->cursor_name) {
                s->kind = ST_MAINTENANCE;
                s->cursor_flags = 3;
            }
            return;
        }
        if (keyword(p, "names") || keyword(p, "charset") ||
            (keyword(p, "character") && followed_by(p, TK_END, "set"))) {
            /* MySQL's SET NAMES and SET CHARACTER SET: text is UTF-8 here. */
            while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) advance(p);
            s->kind = ST_MAINTENANCE;
            s->cursor_flags = 3;
            return;
        }
        if ((p->token == TK_NAME && !p->quoted && (followed_by(p, TK_EQ, NULL) || followed_by(p, TK_END, "to"))) ||
            p->token == TK_AT || p->token == TK_ATAT ||
            ((keyword(p, "global") || keyword(p, "persist")) && followed_by(p, TK_NAME, NULL))) {
            session_assignments(p);
            return;
        }
        if (take_keyword(p, "schema")) {
            /* SET SCHEMA 'name' | name (19.6): the default schema. */
            s->kind = ST_SET_SCHEMA;
            if (p->status == DB_OK && p->token == TK_STRING && !p->binary) {
                size_t size;
                s->cursor_name = string_literal(p, &size);
                if (s->cursor_name && (!size || size > 63 || memchr(s->cursor_name, '\0', size)))
                    parse_fail(p, DB_RANGE, "a schema name has 1 to 63 bytes");
            } else s->cursor_name = identifier(p);
            return;
        }
        if (keyword(p, "time")) {
            /* SET TIME ZONE LOCAL | interval | 'text' (19.4): the session's
             * displacement, LOCAL being UTC here. */
            db_value_t zone;
            advance(p);
            expect_keyword(p, "zone");
            s->kind = ST_SET_ZONE;
            s->zone_minutes = 0;
            if (take_keyword(p, "local") || take_keyword(p, "default")) return;
            if (p->status == DB_OK && p->token == TK_STRING && !p->binary) {
                char *text;
                size_t size;
                text = string_literal(p, &size);
                if (text && !db_zone_text(text, size, &s->zone_minutes)) s->zone_name = text;
                return;
            }
            if (p->status == DB_OK && !interval_literal(p, &zone)) {
                parse_fail(p, DB_SYNTAX, "SET TIME ZONE takes LOCAL, an interval or a displacement");
                return;
            }
            if (p->status == DB_OK) {
                long minutes;
                if (!db_interval_minutes(&zone, &minutes) || minutes < -DB_ZONE_LIMIT || minutes > DB_ZONE_LIMIT)
                    parse_fail(p, DB_RANGE, "time zone displacement must be between -14:00 and +14:00");
                else s->zone_minutes = (int)minutes;
            }
            return;
        }
        if (take_keyword(p, "session")) {
            /* SET SESSION CHARACTERISTICS AS TRANSACTION modes (19.1). */
            expect_keyword(p, "characteristics");
            expect_keyword(p, "as");
            s->session_modes = 1;
        }
        expect_keyword(p, "transaction");
        s->kind = ST_SET_TRANSACTION;
        transaction_modes(p);
    } else if ((keyword(p, "commit") || keyword(p, "rollback")) && prepared_follows(p)) {
        /* COMMIT PREPARED / ROLLBACK PREPARED 'gid' (twophase.c). */
        s->kind = keyword(p, "commit") ? ST_COMMIT_PREPARED : ST_ROLLBACK_PREPARED;
        advance(p);
        advance(p);
        gid_literal(p);
    } else if (take_keyword(p, "commit") || take_keyword(p, "end")) {
        if (!take_keyword(p, "work")) take_keyword(p, "transaction");
        s->kind = ST_COMMIT;
        chain_clause(p);
    } else if (take_keyword(p, "rollback")) {
        if (!take_keyword(p, "work")) take_keyword(p, "transaction");
        s->kind = ST_ROLLBACK;
        if (take_keyword(p, "to")) {
            take_keyword(p, "savepoint");
            s->kind = ST_ROLLBACK_TO; s->savepoint_name = identifier(p);
        } else chain_clause(p);
    } else if (take_keyword(p, "savepoint")) {
        s->kind = ST_SAVEPOINT; s->savepoint_name = identifier(p);
    } else if (take_keyword(p, "release")) {
        take_keyword(p, "savepoint");
        s->kind = ST_RELEASE; s->savepoint_name = identifier(p);
    } else if (take_keyword(p, "checkpoint")) s->kind = ST_CHECKPOINT;
    else if (keyword(p, "reset") && (followed_by(p, TK_END, "role") ||
                                     (followed_by(p, TK_END, "session") && !followed_by(p, TK_END, "characteristics")))) {
        /* RESET ROLE: SET ROLE NONE; RESET SESSION AUTHORIZATION: back to
         * the session's own user (its login on a server). */
        advance(p);
        s->kind = ST_SET_AUTHORIZATION;
        s->cursor_flags = take_keyword(p, "role");
        if (!s->cursor_flags) {
            expect_keyword(p, "session");
            expect_keyword(p, "authorization");
        }
    } else if (take_keyword(p, "reset")) {
        /* RESET name | ALL: an engine setting, or every one, to its
         * default (settings.c); other names, as SET does them, change
         * nothing. */
        s->kind = ST_MAINTENANCE;
        s->cursor_flags = 3;
        if (take_keyword(p, "all")) s->reset_settings = 1;
        else if (p->token == TK_NAME) {
            char *name;
            size_t size;
            int which;
            name = token_text(p, &size);
            if (!name) return;
            which = db_setting_find(name, size);
            advance(p);
            if (!strcmp(name, "timezone") || !strcmp(name, "time_zone")) {
                /* RESET timezone: UTC, the server's own. */
                s->kind = ST_SET_ZONE;
                s->zone_minutes = 0;
                return;
            }
            if (which >= 0) {
                s->set_which[0] = which;
                s->set_value[0] = db_setting_default(which);
                s->set_count = 1;
            }
        } else parse_fail(p, DB_SYNTAX, "expected a parameter name or ALL after RESET");
    } else if (take_keyword(p, "vacuum")) {
        /* VACUUM [FULL] [FREEZE] [VERBOSE] [ANALYZE] [(options)] [table [(columns)], ...]:
         * the database's own compaction; the options and tables change nothing. */
        s->kind = ST_VACUUM;
        if (p->token == TK_LPAREN) {
            size_t depth;
            depth = 0;
            do {
                if (depth == 1 && take_keyword(p, "indexed")) {
                    s->vacuum_indexed = 1;
                    if (take_keyword(p, "off") || take_keyword(p, "false")) s->vacuum_indexed = 0;
                    else if (!take_keyword(p, "on") && !take_keyword(p, "true") &&
                             p->token != TK_COMMA && p->token != TK_RPAREN)
                        parse_fail(p, DB_SYNTAX, "expected a boolean for INDEXED");
                    continue;
                }
                if (p->token == TK_LPAREN) depth++;
                else if (p->token == TK_RPAREN) depth--;
                advance(p);
            } while (p->status == DB_OK && depth && p->token != TK_END);
            if (depth && p->status == DB_OK) parse_fail(p, DB_SYNTAX, "unclosed VACUUM options");
        }
        while (take_keyword(p, "full") || take_keyword(p, "freeze") || take_keyword(p, "verbose") ||
               take_keyword(p, "analyze") || take_keyword(p, "analyse")) {}
        while (p->status == DB_OK && p->token == TK_NAME) {
            char *table;
            table = relation_name(p, NULL);
            if (p->status != DB_OK) break;
            if (!ds_rh_map_contains(&p->stmt->db->catalog, (const void *)&table)) {
                parse_fail(p, DB_NOT_FOUND, "unknown table");
                break;
            }
            if (p->token == TK_LPAREN) {
                while (p->status == DB_OK && p->token != TK_RPAREN && p->token != TK_END) advance(p);
                expect(p, TK_RPAREN);
            }
            if (p->token != TK_COMMA) break;
            advance(p);
        }
    }
    else if (take_keyword(p, "open")) {
        s->kind = ST_OPEN_CURSOR;
        s->cursor_name = identifier(p);
    } else if (take_keyword(p, "close")) {
        /* CLOSE cursor, or CLOSE ALL. */
        s->kind = ST_CLOSE_CURSOR;
        if (!take_keyword(p, "all")) s->cursor_name = identifier(p);
    } else if (take_keyword(p, "move")) {
        s->kind = ST_MOVE_CURSOR;
        fetch_orientation(p);
    } else if (keyword(p, "prepare") && prepared_follows(p)) {
        /* PREPARE TRANSACTION 'gid' (twophase.c). */
        s->kind = ST_PREPARE_TRANSACTION;
        advance(p);
        advance(p);
        gid_literal(p);
    } else if (take_keyword(p, "prepare")) {
        /* PREPARE name FROM 'text' (20.6), or AS statement as PostgreSQL
         * writes it, with an ignored list of parameter types. */
        size_t size = 0, end;
        s->kind = ST_PREPARE;
        s->prepare_name = identifier(p);
        if (take_keyword(p, "from")) {
            if (p->status == DB_OK && (p->token != TK_STRING || p->binary)) {
                parse_fail(p, DB_SYNTAX, "PREPARE ... FROM takes the statement as a string"); return;
            }
            if (p->status == DB_OK) s->prepare_text = string_literal(p, &size);
            if (p->status == DB_OK && s->prepare_text && memchr(s->prepare_text, '\0', size))
                parse_fail(p, DB_SYNTAX, "a statement cannot contain NUL");
        } else {
            if (p->token == TK_LPAREN) {
                /* The types, any of PostgreSQL's (pg_catalog.oid, int4[],
                 * numeric(10, 2)): read past, as the statement types its
                 * parameters itself. */
                size_t depth;
                depth = 0;
                advance(p);
                while (p->status == DB_OK && p->token != TK_END && (depth || p->token != TK_RPAREN)) {
                    if (p->token == TK_LPAREN) depth++;
                    else if (p->token == TK_RPAREN) depth--;
                    advance(p);
                }
                expect(p, TK_RPAREN);
            }
            expect_keyword(p, "as");
            if (p->status != DB_OK) return;
            for (end = p->size; end > p->start && (space((unsigned char)p->sql[end - 1]) || p->sql[end - 1] == ';'); end--) {}
            s->prepare_text = db_arena_copy(s, p->sql + p->start, end - p->start);
            if (!s->prepare_text) { p->status = db_alloc_error(s->db); return; }
            p->position = p->size;
            advance(p);
        }
    } else if (take_keyword(p, "deallocate")) {
        /* DEALLOCATE [PREPARE] name | ALL. */
        take_keyword(p, "prepare");
        s->kind = ST_DEALLOCATE;
        if (!take_keyword(p, "all")) s->prepare_name = identifier(p);
    }
    else parse_fail(p, DB_SYNTAX, "unknown SQL statement");
}

/* DECLARE LOCAL TEMPORARY TABLE [MODULE.]name (...) [ON COMMIT ... ROWS]
 * (14.16): a local temporary table, emptied at COMMIT unless told otherwise. */
static int declare_temporary(parser_t *p)
{
    parser_t q;
    q = *p;
    advance(&q);
    if (!take_keyword(&q, "local") || !take_keyword(&q, "temporary") || !keyword(&q, "table")) return 0;
    *p = q;
    p->stmt->temporary = 2;
    p->stmt->on_commit_delete = 1;
    p->module_name = 1;
    create_table(p);
    return 1;
}

/* DECLARE name [SENSITIVE | INSENSITIVE | ASENSITIVE] [[NO] SCROLL] CURSOR
 * [WITH[OUT] HOLD] [WITH[OUT] RETURN] FOR query [FOR READ ONLY | FOR UPDATE
 * [OF columns]] (14.1). Cursors here are insensitive: OPEN reads them whole. */
static void declare_cursor(parser_t *p)
{
    db_stmt_t *s;
    size_t begin, end, depth;
    parser_t look;
    s = p->stmt;
    s->kind = ST_DECLARE_CURSOR;
    s->cursor_name = identifier(p);
    if (!take_keyword(p, "sensitive") && !take_keyword(p, "insensitive")) take_keyword(p, "asensitive");
    if (take_keyword(p, "scroll")) s->cursor_flags |= 1;
    else if (take_keyword(p, "no")) expect_keyword(p, "scroll");
    expect_keyword(p, "cursor");
    while (p->status == DB_OK && (keyword(p, "with") || keyword(p, "without"))) {
        int with;
        with = keyword(p, "with");
        advance(p);
        if (take_keyword(p, "hold")) { if (with) s->cursor_flags |= 2; }
        else expect_keyword(p, "return");
    }
    expect_keyword(p, "for");
    if (p->status != DB_OK) return;
    begin = p->start;
    end = p->size;
    /* The query runs to a top-level FOR READ ONLY or FOR UPDATE. */
    for (depth = 0; p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI; advance(p)) {
        if (p->token == TK_LPAREN) depth++;
        else if (p->token == TK_RPAREN && depth) depth--;
        else if (!depth && keyword(p, "for")) {
            look = *p;
            advance(&look);
            if (keyword(&look, "update") || keyword(&look, "read")) { end = p->start; break; }
        }
    }
    if (p->status != DB_OK) return;
    if (p->token == TK_SEMI || p->token == TK_END) end = p->start;
    if (keyword(p, "for")) {
        advance(p);
        if (take_keyword(p, "update")) {
            s->cursor_flags |= 4;
            if (take_keyword(p, "of")) {
                do { identifier(p); } while (p->status == DB_OK && p->token == TK_COMMA && (advance(p), 1));
            }
        } else {
            expect_keyword(p, "read");
            expect_keyword(p, "only");
        }
    }
    while (end > begin && space((unsigned char)p->sql[end - 1])) end--;
    if (end == begin) { parse_fail(p, DB_SYNTAX, "expected a cursor query"); return; }
    s->cursor_query = db_arena_copy(s, p->sql + begin, end - begin);
    if (!s->cursor_query) p->status = db_alloc_error(s->db);
}

/* FETCH and MOVE orientation: NEXT, PRIOR, FIRST, LAST, ABSOLUTE n,
 * RELATIVE n, FORWARD [n | ALL], BACKWARD [n | ALL], n or ALL, then
 * [FROM | IN] cursor. */
static void fetch_orientation(parser_t *p)
{
    db_stmt_t *s;
    int sign;
    s = p->stmt;
    s->fetch_kind = FETCH_NEXT;
    s->fetch_count = 1;
    if (take_keyword(p, "next")) {}
    else if (take_keyword(p, "prior")) s->fetch_kind = FETCH_PRIOR;
    else if (take_keyword(p, "first")) s->fetch_kind = FETCH_FIRST;
    else if (take_keyword(p, "last")) s->fetch_kind = FETCH_LAST;
    else if (keyword(p, "absolute") || keyword(p, "relative") || keyword(p, "forward") || keyword(p, "backward") ||
             keyword(p, "all") || p->token == TK_NUMBER || p->token == TK_MINUS || p->token == TK_PLUS) {
        if (take_keyword(p, "absolute")) s->fetch_kind = FETCH_ABSOLUTE;
        else if (take_keyword(p, "relative")) s->fetch_kind = FETCH_RELATIVE;
        else if (take_keyword(p, "backward")) s->fetch_kind = FETCH_BACKWARD;
        else { take_keyword(p, "forward"); s->fetch_kind = FETCH_FORWARD; }
        if ((s->fetch_kind == FETCH_FORWARD || s->fetch_kind == FETCH_BACKWARD) && take_keyword(p, "all"))
            s->fetch_count = -1;
        else if (p->token == TK_NUMBER || p->token == TK_MINUS || p->token == TK_PLUS) {
            sign = p->token == TK_MINUS ? -1 : 1;
            if (p->token != TK_NUMBER) advance(p);
            if (p->status == DB_OK && p->token != TK_NUMBER) { parse_fail(p, DB_SYNTAX, "expected a row count"); return; }
            s->fetch_count = sign * (long)p->number;
            advance(p);
            if ((s->fetch_kind == FETCH_FORWARD || s->fetch_kind == FETCH_BACKWARD) && s->fetch_count < 0) {
                s->fetch_kind = s->fetch_kind == FETCH_FORWARD ? FETCH_BACKWARD : FETCH_FORWARD;
                s->fetch_count = -s->fetch_count;
            }
        } else if (s->fetch_kind != FETCH_FORWARD && s->fetch_kind != FETCH_BACKWARD) {
            parse_fail(p, DB_SYNTAX, "expected a row number"); return;
        }
    }
    if (!take_keyword(p, "from")) take_keyword(p, "in");
    s->cursor_name = identifier(p);
}

/* FETCH ... FROM cursor, prepared as the query that reads its rows: 1 for
 * a FETCH, 0 for any other statement, -1 with an error. */
int db_parse_fetch(db_stmt_t *scratch, const char *sql, size_t size)
{
    parser_t p;
    memset(&p, 0, sizeof(p));
    p.stmt = scratch; p.sql = sql; p.size = size;
    advance(&p);
    if (p.status != DB_OK || !keyword(&p, "fetch")) return 0;
    advance(&p);
    fetch_orientation(&p);
    if (p.status == DB_OK && p.token == TK_SEMI) advance(&p);
    if (p.status == DB_OK && p.token != TK_END)
        parse_fail(&p, DB_SYNTAX, "unsupported clause or extra SQL statement");
    return p.status == DB_OK ? 1 : -1;
}

/* AND [NO] CHAIN (T261): a new transaction with the same access mode. */
static void chain_clause(parser_t *p)
{
    if (!take_keyword(p, "and")) return;
    p->stmt->chain = !take_keyword(p, "no");
    expect_keyword(p, "chain");
}

static size_t merge_column(parser_t *p, db_expr_t *expr)
{
    db_projection_t projection;
    memset(&projection, 0, sizeof(projection));
    projection.expr = expr;
    projection.name = "merge";
    projection.named = 1;
    if (!expr) return DB_NONE;
    if (ds_vec_size(&p->stmt->projections) == DB_MAX_COLUMNS) {
        parse_fail(p, DB_LIMIT, "too many MERGE expressions"); return DB_NONE;
    }
    if (ds_vec_push(&p->stmt->projections, &projection) != DS_OK) {
        p->status = db_alloc_error(p->stmt->db); return DB_NONE;
    }
    return ds_vec_size(&p->stmt->projections) - 1;
}

/* A SET or VALUES value of MERGE: an expression, or DEFAULT, which reads
 * as NULL and is marked for merge_row. */
static db_expr_t *merge_value(parser_t *p, db_merge_clause_t *clause)
{
    size_t offset;
    offset = p->start;
    if (clause->count < DB_MAX_COLUMNS && take_keyword(p, "default")) {
        clause->defaults[clause->count] = 1;
        return node(p, OP_LITERAL, offset);
    }
    return expression(p, 0);
}

static void merge_action(parser_t *p, db_merge_clause_t *clause)
{
    size_t column;
    clause->first = ds_vec_size(&p->stmt->projections);
    if (take_keyword(p, "do")) {
        expect_keyword(p, "nothing");
        clause->action = MERGE_NOTHING;
    } else if (clause->matched && take_keyword(p, "delete")) clause->action = MERGE_DELETE;
    else if (clause->matched) {
        expect_keyword(p, "update");
        expect_keyword(p, "set");
        clause->action = MERGE_UPDATE;
        while (p->status == DB_OK) {
            char *names[DB_MAX_COLUMNS];
            size_t offsets[DB_MAX_COLUMNS], n, i;
            assignment_t row;
            n = assignment_targets(p, &row, names, offsets);
            if (row.subscript) { parse_fail(p, DB_SYNTAX, "MERGE cannot assign an array element"); return; }
            for (i = 0; i < n && p->status == DB_OK; i++) {
                db_expr_t *value;
                if (clause->count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many SET targets"); return; }
                clause->names[clause->named++] = names[i];
                value = row.query ? row_field(p, &row, i, n) :
                        assigned_value(p, &row, i) ? merge_value(p, clause) : NULL;
                column = merge_column(p, value);
                if (column == DB_NONE) return;
                clause->count++;
            }
            assignment_end(p, &row);
            if (p->status != DB_OK || p->token != TK_COMMA) break;
            advance(p);
        }
    } else {
        expect_keyword(p, "insert");
        clause->action = MERGE_INSERT;
        if (p->token == TK_LPAREN) {
            advance(p);
            while (p->status == DB_OK) {
                if (clause->named == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many INSERT columns"); return; }
                clause->names[clause->named++] = identifier(p);
                if (p->token != TK_COMMA) break;
                advance(p);
            }
            expect(p, TK_RPAREN);
        }
        expect_keyword(p, "values");
        expect(p, TK_LPAREN);
        while (p->status == DB_OK) {
            column = merge_column(p, merge_value(p, clause));
            if (column == DB_NONE) return;
            clause->count++;
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    }
}

/* MERGE INTO target [[AS] alias] USING source ON condition
 * WHEN [NOT] MATCHED [AND condition] THEN action ... */
static void merge_statement(parser_t *p)
{
    db_stmt_t *m, *q;
    db_join_t join;
    db_merge_clause_t clause;
    db_expr_t *rid;
    m = p->stmt;
    m->kind = ST_MERGE;
    expect_keyword(p, "into");
    m->table_name = relation_name(p, NULL);
    foreign_refuse(p, "merge into");
    m->alias = table_alias(p);
    if (!m->alias) m->alias = (char *)db_bare_name(m->table_name);
    expect_keyword(p, "using");
    if (p->status != DB_OK) return;
    p->status = db_statement_new(m->db, &m->insert_source);
    if (p->status != DB_OK) return;
    q = m->insert_source;
    q->kind = ST_SELECT;
    p->query_depth++;
    p->stmt = q;
    from_clause(p);
    memset(&join, 0, sizeof(join));
    join.probe = join.hash_column = DB_NONE;
    join.kind = JOIN_LEFT;
    join.name = db_arena_copy(q, m->table_name, strlen(m->table_name));
    join.alias = db_arena_copy(q, m->alias, strlen(m->alias));
    if (!join.name || !join.alias) p->status = db_alloc_error(m->db);
    expect_keyword(p, "on");
    join.on = expression(p, 0);
    if (p->status == DB_OK && ds_vec_push(&q->joins, &join) != DS_OK) p->status = db_alloc_error(m->db);
    rid = node(p, OP_ROW_ID, p->start);
    if (rid) {
        rid->name = "row_id";
        rid->qualifier = join.alias;
        merge_column(p, rid);
    }
    p->merge_target = m;
    while (p->status == DB_OK && take_keyword(p, "when")) {
        memset(&clause, 0, sizeof(clause));
        clause.offset = p->start;
        clause.matched = !take_keyword(p, "not");
        expect_keyword(p, "matched");
        clause.condition = DB_NONE;
        if (take_keyword(p, "and")) clause.condition = merge_column(p, expression(p, 0));
        expect_keyword(p, "then");
        merge_action(p, &clause);
        if (p->status != DB_OK) break;
        if (ds_vec_size(&m->merge_clauses) == DB_MAX_MERGE_CLAUSES) {
            parse_fail(p, DB_LIMIT, "too many WHEN clauses"); break;
        }
        if (ds_vec_push(&m->merge_clauses, &clause) != DS_OK) p->status = db_alloc_error(m->db);
    }
    p->merge_target = NULL;
    if (p->status == DB_OK && !ds_vec_size(&m->merge_clauses))
        parse_fail(p, DB_SYNTAX, "MERGE needs a WHEN clause");
    p->stmt = m;
    p->query_depth--;
    if (p->status == DB_OK) p->status = db_compile(q);
}

static void conflict_update(parser_t *p)
{
    db_upsert_set_t *assign, **next;
    p->in_conflict = 1;
    next = &p->stmt->upsert;
    expect_keyword(p, "update");
    if (!p->duplicate_key) expect_keyword(p, "set");
    while (p->status == DB_OK) {
        char *names[DB_MAX_COLUMNS];
        size_t offsets[DB_MAX_COLUMNS], n, i;
        assignment_t row;
        n = assignment_targets(p, &row, names, offsets);
        for (i = 0; i < n && p->status == DB_OK; i++) {
            assign = (db_upsert_set_t *)db_arena_alloc(p->stmt, sizeof(*assign));
            if (!assign) { p->status = db_alloc_error(p->stmt->db); return; }
            assign->target = names[i];
            assign->expr = row.query ? row_field(p, &row, i, n) :
                           assigned_value(p, &row, i) ? write_expression(p) : NULL;
            assign->expr = element_assignment(p, &row, names[i], assign->expr, offsets[i]);
            *next = assign;
            next = &assign->next;
        }
        assignment_end(p, &row);
        if (p->status != DB_OK || p->token != TK_COMMA) break;
        advance(p);
    }
    if (p->status == DB_OK && !p->duplicate_key && take_keyword(p, "where"))
        p->stmt->upsert_where = expression(p, 0);
    p->in_conflict = 0;
}

/* REPLACE INTO and INSERT OR REPLACE (MySQL, SQLite): a row whose primary
 * key is taken replaces the row there, every column from the new row
 * (defaults for those it leaves out) but generated and identity columns. */
static void replace_rows(parser_t *p);

/* INSERT ...: INSERT IGNORE and INSERT OR IGNORE skip rows whose keys are
 * taken; REPLACE INTO and INSERT OR REPLACE replace those rows. */
static void insert_statement(parser_t *p)
{
    int ignore, replace;
    replace = keyword(p, "replace");
    advance(p);
    ignore = !replace && take_keyword(p, "ignore");
    if (!replace && !ignore && take_keyword(p, "or")) {
        ignore = take_keyword(p, "ignore");
        if (!ignore) { expect_keyword(p, "replace"); replace = 1; }
    }
    insert_rows(p);
    if (replace) replace_rows(p);
    else if (ignore && p->status == DB_OK && keyword(p, "on"))
        parse_fail(p, DB_SYNTAX, "INSERT IGNORE takes no ON CONFLICT clause");
    else if (ignore) p->stmt->skip_conflict = 1;
    else conflict_clause(p);
}

static void replace_rows(parser_t *p)
{
    db_table_t **found;
    db_column_t *column;
    db_upsert_set_t *assign, **next;
    const char *key;
    size_t i;
    if (p->status != DB_OK) return;
    if (keyword(p, "on")) { parse_fail(p, DB_SYNTAX, "REPLACE takes no ON CONFLICT clause"); return; }
    if (p->stmt->view_table) { parse_fail(p, DB_SYNTAX, "REPLACE is not supported through a view"); return; }
    key = p->stmt->table_name;
    found = key ? (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key) : NULL;
    if (!found || (*found)->view_text) { parse_fail(p, DB_NOT_FOUND, "unknown table"); return; }
    next = &p->stmt->upsert;
    for (i = 0; i < ds_vec_size(&(*found)->columns); i++) {
        column = (db_column_t *)ds_vec_at(&(*found)->columns, i);
        if (db_is_generated(*found, i) || ((*found)->identity && i == (*found)->identity_column)) continue;
        assign = (db_upsert_set_t *)db_arena_alloc(p->stmt, sizeof(*assign));
        if (assign) memset(assign, 0, sizeof(*assign));
        if (assign) assign->target = db_arena_copy(p->stmt, column->name, strlen(column->name));
        if (assign && assign->target) assign->expr = node(p, OP_COLUMN, p->start);
        if (!assign || !assign->target || !assign->expr) {
            if (p->status == DB_OK) p->status = db_alloc_error(p->stmt->db);
            return;
        }
        assign->expr->name = assign->target;
        assign->expr->qualifier = "excluded";
        *next = assign;
        next = &assign->next;
    }
}

/* A stored CHECK, generation or domain condition of the object keyed owner,
 * read in its schema; NULL keeps the names' current scope. */
db_status_t db_parse_expression(db_stmt_t *stmt, const char *owner, const char *text, db_expr_t **out)
{
    parser_t p;
    db_scope_t scope;
    if (owner) {
        db_status_t status;
        db_scope_enter(stmt->db, &scope, owner);
        status = db_parse_expression(stmt, NULL, text, out);
        db_scope_leave(stmt->db, &scope);
        return status;
    }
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
/* EXECUTE IMMEDIATE 'text' (1) or EXECUTE name [USING values] (2) (20.7,
 * 20.8), or PostgreSQL's EXECUTE name (values) (3); 0 for any other
 * statement, -1 with an error. USING's values, or those in parentheses,
 * are returned as the span [begin, end) of the text. */
int db_parse_execute(db_stmt_t *scratch, const char *sql, size_t size, char **name, char **text,
                     size_t *begin, size_t *end)
{
    parser_t p;
    size_t length = 0, at;
    int kind;
    memset(&p, 0, sizeof(p));
    p.stmt = scratch; p.sql = sql; p.size = size;
    advance(&p);
    if (p.status != DB_OK || !keyword(&p, "execute")) return 0;
    advance(&p);
    *name = *text = NULL;
    *begin = *end = 0;
    if (take_keyword(&p, "immediate")) {
        kind = 1;
        if (p.status == DB_OK && (p.token != TK_STRING || p.binary))
            parse_fail(&p, DB_SYNTAX, "EXECUTE IMMEDIATE takes the statement as a string");
        if (p.status == DB_OK) *text = string_literal(&p, &length);
        if (p.status == DB_OK && *text && memchr(*text, '\0', length))
            parse_fail(&p, DB_SYNTAX, "a statement cannot contain NUL");
    } else {
        kind = 2;
        *name = identifier(&p);
        if (p.status == DB_OK && p.token == TK_LPAREN) {
            /* PostgreSQL's EXECUTE name (values): its $n, the n-th. */
            size_t depth;
            *begin = p.end;
            depth = 0;
            advance(&p);
            while (p.status == DB_OK && p.token != TK_END && (depth || p.token != TK_RPAREN)) {
                if (p.token == TK_LPAREN) depth++;
                else if (p.token == TK_RPAREN) depth--;
                advance(&p);
            }
            *end = p.start;
            expect(&p, TK_RPAREN);
            kind = 3;
        } else if (p.status == DB_OK && take_keyword(&p, "using")) {
            if (p.token == TK_END || p.token == TK_SEMI) parse_fail(&p, DB_SYNTAX, "expected USING values");
            *begin = p.start;
            for (at = size; at > p.start && (space((unsigned char)sql[at - 1]) || sql[at - 1] == ';'); at--) {}
            *end = at;
            return p.status == DB_OK ? kind : -1;
        }
    }
    if (p.status == DB_OK && p.token == TK_SEMI) advance(&p);
    if (p.status == DB_OK && p.token != TK_END)
        parse_fail(&p, DB_SYNTAX, "unsupported clause or extra SQL statement");
    return p.status == DB_OK ? kind : -1;
}

int db_text_mentions(db_stmt_t *stmt, const char *text, const char *name)
{
    parser_t p;
    char *word;
    const char *bare;
    size_t size;
    memset(&p, 0, sizeof(p));
    p.stmt = stmt; p.sql = text; p.size = strlen(text);
    /* A schema object's key "s.t" is written t or s.t. */
    bare = db_bare_name(name);
    advance(&p);
    while (p.status == DB_OK && p.token != TK_END) {
        if (p.token == TK_NAME) {
            word = token_text(&p, &size);
            if (word == NULL) return 1;
            if (size == strlen(name) && !memcmp(word, name, size)) return 1;
            if (size == strlen(bare) && !memcmp(word, bare, size)) return 1;
        }
        advance(&p);
    }
    return p.status != DB_OK;
}

static void parse_statement(parser_t *p);

/* A schema's own name: no '.', and none of the names the database keeps. */
static char *schema_name(parser_t *p)
{
    char *name;
    name = identifier(p);
    if (p->status != DB_OK) return NULL;
    if (strchr(name, '.')) { parse_fail(p, DB_SYNTAX, "a schema's name cannot contain '.'"); return NULL; }
    if (strlen(name) > 62) { parse_fail(p, DB_LIMIT, "a schema's name has at most 62 bytes"); return NULL; }
    return name;
}

/* CREATE SCHEMA [IF NOT EXISTS] {name [AUTHORIZATION user] | AUTHORIZATION
 * user} [DEFAULT CHARACTER SET set] [schema element ...] (11.1). The schema
 * is the catalog entry "name."; its elements (CREATE statements, without
 * separators) are kept as text and run in it when the schema is created,
 * in the same transaction. */
/* ---- roles and privileges (12) ---- */

#define GRANT_LIST 64

static char *grant_text(parser_t *p, const char *text)
{
    char *copy;
    copy = db_arena_copy(p->stmt, text, strlen(text));
    if (!copy) p->status = db_alloc_error(p->stmt->db);
    return copy;
}

/* An authorization identifier, or PUBLIC. */
static char *grantee_name(parser_t *p)
{
    if (p->token == TK_NAME && !p->quoted && keyword(p, "public")) {
        advance(p);
        return grant_text(p, "PUBLIC");
    }
    return identifier(p);
}

static int privilege_word(parser_t *p)
{
    static const char *const words[PRIV_COUNT] = {
        "select", "insert", "update", "delete", "references", "trigger", "usage", "execute"
    };
    int i;
    if (p->token != TK_NAME || p->quoted) return 0;
    for (i = 0; i < PRIV_COUNT; i++) if (keyword(p, words[i])) return 1 << i;
    return 0;
}

/* [TABLE] t | SEQUENCE s | DOMAIN d | [SPECIFIC] {FUNCTION | ROUTINE} f [(types)] */
static void grant_object(parser_t *p, db_grant_stmt_t *g)
{
    db_table_t **found, *t;
    const char *key;
    int ok;
    if (take_keyword(p, "sequence")) g->kind = 'S';
    else if (take_keyword(p, "domain")) g->kind = 'D';
    else if (take_keyword(p, "function") || take_keyword(p, "routine") || take_keyword(p, "procedure")) g->kind = 'F';
    else if (take_keyword(p, "specific")) {
        if (!take_keyword(p, "function") && !take_keyword(p, "procedure")) expect_keyword(p, "routine");
        g->kind = 'F';
    } else {
        take_keyword(p, "table");
        g->kind = 'T';
    }
    if (p->status != DB_OK) return;
    g->object = relation_name(p, NULL);
    if (p->status != DB_OK) return;
    if (g->kind == 'F' && p->token == TK_LPAREN) {
        /* A routine's privileges cover all its overloads (T341): its
         * parameter types are not needed. */
        size_t depth;
        for (depth = 0; p->status == DB_OK && p->token != TK_END; advance(p)) {
            if (p->token == TK_LPAREN) depth++;
            else if (p->token == TK_RPAREN && !--depth) { advance(p); break; }
        }
    }
    key = g->object;
    found = key ? (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key) : NULL;
    t = found ? *found : NULL;
    ok = t && !t->temporary && !db_is_schema(t) && !db_is_trigger(t) && !db_is_assertion(t) && !db_is_module(t);
    if (ok && g->kind == 'T') ok = !t->sequence && !db_is_function(t) && !db_is_domain(t);
    if (ok && g->kind == 'S') ok = t->sequence != NULL;
    if (ok && g->kind == 'D') ok = db_is_domain(t);
    if (ok && g->kind == 'F') ok = db_is_function(t);
    if (!ok) parse_fail(p, DB_NOT_FOUND, g->kind == 'S' ? "unknown sequence" : g->kind == 'D' ? "unknown domain" :
                        g->kind == 'F' ? "unknown function" : "unknown table");
}

/* GRANT privileges ON object TO grantees [WITH GRANT OPTION] [GRANTED BY ...]
 * GRANT roles TO grantees [WITH ADMIN OPTION] [GRANTED BY ...]
 * REVOKE [GRANT OPTION FOR | ADMIN OPTION FOR] ... FROM grantees
 *   [GRANTED BY ...] [RESTRICT | CASCADE]                       (12.2-12.7) */
static void grant_statement(parser_t *p, int revoke)
{
    db_grant_stmt_t *g;
    char *names[GRANT_LIST];
    size_t n, i;
    int words[GRANT_LIST], privileges;
    g = (db_grant_stmt_t *)db_arena_alloc(p->stmt, sizeof(*g));
    if (!g) { p->status = db_alloc_error(p->stmt->db); return; }
    memset(g, 0, sizeof(*g));
    p->stmt->kind = ST_AUTHORIZATION;
    p->stmt->grant = g;
    g->action = revoke ? AUTH_REVOKE : AUTH_GRANT;
    if (revoke && take_keyword(p, "grant")) {
        expect_keyword(p, "option");
        expect_keyword(p, "for");
        g->option = 1;
    } else if (revoke && take_keyword(p, "admin")) {
        expect_keyword(p, "option");
        expect_keyword(p, "for");
        g->option = 2;
    }
    n = 0;
    privileges = 0;
    if (take_keyword(p, "all")) {
        /* PostgreSQL and MySQL write ALL alone. */
        take_keyword(p, "privileges");
        g->all = 1;
    } else {
        while (p->status == DB_OK) {
            if (n == GRANT_LIST) { parse_fail(p, DB_LIMIT, "too many names"); return; }
            words[n] = privilege_word(p);
            names[n] = NULL;
            if (words[n]) {
                const char *text;
                size_t size;
                text = literal_text(p, &size);
                names[n] = db_arena_copy(p->stmt, text, size);
                if (!names[n]) { p->status = db_alloc_error(p->stmt->db); return; }
                for (i = 0; i < size; i++) names[n][i] = (char)lower_ascii((unsigned char)names[n][i]);
                advance(p);
                if (p->token == TK_LPAREN) {
                    /* Column privileges. */
                    char *columns[DB_MAX_COLUMNS];
                    size_t count;
                    if (g->count == PRIV_COUNT) { parse_fail(p, DB_SYNTAX, "a privilege is named twice"); return; }
                    advance(p);
                    count = 0;
                    while (p->status == DB_OK) {
                        if (count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many columns"); return; }
                        columns[count++] = identifier(p);
                        if (p->token != TK_COMMA) break;
                        advance(p);
                    }
                    expect(p, TK_RPAREN);
                    if (p->status != DB_OK) return;
                    g->columns[g->count] = (char **)db_arena_alloc(p->stmt, count * sizeof(char *));
                    if (!g->columns[g->count]) { p->status = db_alloc_error(p->stmt->db); return; }
                    memcpy(g->columns[g->count], columns, count * sizeof(char *));
                    g->column_counts[g->count] = count;
                    words[n] = -words[n];
                }
            } else names[n] = identifier(p);
            if (p->status != DB_OK) return;
            if (words[n] > 0 && (privileges & words[n])) { parse_fail(p, DB_SYNTAX, "a privilege is named twice"); return; }
            if (words[n] > 0) privileges |= words[n];
            if (words[n]) {
                if (g->count == PRIV_COUNT) { parse_fail(p, DB_SYNTAX, "a privilege is named twice"); return; }
                g->privileges[g->count++] = words[n] < 0 ? -words[n] : words[n];
            }
            n++;
            if (p->token != TK_COMMA) break;
            advance(p);
        }
    }
    if (p->status != DB_OK) return;
    if (take_keyword(p, "on")) {
        for (i = 0; i < n; i++)
            if (!words[i]) { parse_fail(p, DB_SYNTAX, "expected a privilege"); return; }
        grant_object(p, g);
        if (p->status != DB_OK) return;
        if (g->all) {
            /* Every privilege the object has. */
            static const int all_of[4][7] = {
                {PRIV_SELECT, PRIV_INSERT, PRIV_UPDATE, PRIV_DELETE, PRIV_REFERENCES, PRIV_TRIGGER, 0},
                {PRIV_USAGE, 0}, {PRIV_USAGE, 0}, {PRIV_EXECUTE, 0}
            };
            const int *list;
            list = all_of[g->kind == 'T' ? 0 : g->kind == 'S' ? 1 : g->kind == 'D' ? 2 : 3];
            for (i = 0; list[i]; i++) g->privileges[g->count++] = list[i];
        }
        if (g->option == 2) { parse_fail(p, DB_SYNTAX, "ADMIN OPTION is a role's"); return; }
    } else {
        if (g->all) { parse_fail(p, DB_SYNTAX, "expected ON"); return; }
        /* Roles: a privilege's word names a role here. */
        for (i = 0; i < n; i++)
            if (words[i] < 0) { parse_fail(p, DB_SYNTAX, "expected ON"); return; }
        g->roles = 1;
        g->count = 0;
        g->names = (char **)db_arena_alloc(p->stmt, (n + 1) * sizeof(char *));
        if (!g->names) { p->status = db_alloc_error(p->stmt->db); return; }
        memcpy(g->names, names, n * sizeof(char *));
        g->name_count = n;
        if (g->option == 1) { parse_fail(p, DB_SYNTAX, "GRANT OPTION is a privilege's"); return; }
    }
    expect_keyword(p, revoke ? "from" : "to");
    n = 0;
    while (p->status == DB_OK) {
        if (n == GRANT_LIST) { parse_fail(p, DB_LIMIT, "too many grantees"); return; }
        names[n++] = grantee_name(p);
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    if (p->status != DB_OK) return;
    g->grantees = (char **)db_arena_alloc(p->stmt, n * sizeof(char *));
    if (!g->grantees) { p->status = db_alloc_error(p->stmt->db); return; }
    memcpy(g->grantees, names, n * sizeof(char *));
    g->grantee_count = n;
    if (!revoke && take_keyword(p, "with")) {
        if (take_keyword(p, "grant")) {
            if (g->roles) { parse_fail(p, DB_SYNTAX, "GRANT OPTION is a privilege's"); return; }
            g->option = 1;
        } else {
            expect_keyword(p, "admin");
            if (p->status == DB_OK && !g->roles) { parse_fail(p, DB_SYNTAX, "ADMIN OPTION is a role's"); return; }
            g->option = 2;
        }
        expect_keyword(p, "option");
    }
    if (take_keyword(p, "granted")) {
        expect_keyword(p, "by");
        if (take_keyword(p, "current_user")) g->granted_by = 1;
        else if (take_keyword(p, "current_role")) g->granted_by = 2;
        else parse_fail(p, DB_SYNTAX, "expected CURRENT_USER or CURRENT_ROLE");
    }
    if (revoke) {
        if (take_keyword(p, "cascade")) g->cascade = 1;
        else take_keyword(p, "restrict");
    }
}

/* CREATE ROLE r [WITH ADMIN {CURRENT_USER | CURRENT_ROLE}], DROP ROLE r. */
/* A role or user name: an identifier, or MySQL's 'name'@'host' (a
 * string, the host part ignored). */
static char *user_name(parser_t *p)
{
    char *name;
    if (p->token == TK_STRING && !p->binary) {
        name = token_text(p, NULL);
        advance(p);
    } else name = identifier(p);
    if (p->status == DB_OK && p->token == TK_AT) {
        advance(p);
        if (p->token == TK_STRING || p->token == TK_NAME) advance(p);
        else parse_fail(p, DB_SYNTAX, "expected a host name");
    }
    return name;
}

/* MySQL's [ALGORITHM = {UNDEFINED | MERGE | TEMPTABLE}] [DEFINER = user]
 * [SQL SECURITY {DEFINER | INVOKER}] after CREATE [OR REPLACE], as its
 * dumps write views, triggers and routines: accepted, as a view here
 * always reads with its creator's privileges. */
static int view_options(parser_t *p)
{
    int seen;
    seen = 0;
    while (p->status == DB_OK) {
        if (keyword(p, "algorithm") && followed_by(p, TK_EQ, NULL)) {
            advance(p);
            advance(p);
            if (!take_keyword(p, "undefined") && !take_keyword(p, "merge") && !take_keyword(p, "temptable"))
                parse_fail(p, DB_SYNTAX, "expected UNDEFINED, MERGE or TEMPTABLE");
        } else if (keyword(p, "definer") && followed_by(p, TK_EQ, NULL)) {
            advance(p);
            advance(p);
            if (take_keyword(p, "current_user")) {
                if (p->token == TK_LPAREN) { advance(p); expect(p, TK_RPAREN); }
            } else user_name(p);
        } else if (keyword(p, "sql") && followed_by(p, TK_END, "security")) {
            advance(p);
            advance(p);
            if (!take_keyword(p, "definer") && !take_keyword(p, "invoker"))
                parse_fail(p, DB_SYNTAX, "expected DEFINER or INVOKER");
        } else break;
        seen = 1;
    }
    return seen;
}

/* Login attributes of PostgreSQL's CREATE and ALTER ROLE or USER and of
 * MySQL's: LOGIN, NOLOGIN, [ENCRYPTED] PASSWORD 'x' or NULL, IDENTIFIED BY
 * 'x' and VALID UNTIL 'time' are kept (authorization.c, login.c); the
 * others (SUPERUSER, CREATEDB, CONNECTION LIMIT n, IN ROLE ..., ACCOUNT
 * LOCK, SET name = value, ...) are accepted and not kept. */
static void login_options(parser_t *p, db_grant_stmt_t *g)
{
    while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) {
        if (keyword(p, "rename")) {
            parse_fail(p, DB_SYNTAX, "roles cannot be renamed"); return;
        }
        if (keyword(p, "set") || keyword(p, "reset")) {
            /* ALTER ROLE ... SET name = value: a role's settings, not kept. */
            while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) advance(p);
            return;
        }
        if (take_keyword(p, "login")) { g->login = 1; continue; }
        if (take_keyword(p, "nologin")) { g->login = 2; continue; }
        if (keyword(p, "valid") && followed_by(p, TK_END, "until")) {
            advance(p);
            advance(p);
            if (p->token != TK_STRING) { parse_fail(p, DB_SYNTAX, "expected a time after VALID UNTIL"); return; }
            g->valid_until = token_text(p, NULL);
            g->valid_given = 1;
            advance(p);
            continue;
        }
        if (keyword(p, "encrypted") && followed_by(p, TK_END, "password")) advance(p);
        if (keyword(p, "unencrypted") && followed_by(p, TK_END, "password")) {
            parse_fail(p, DB_SYNTAX, "UNENCRYPTED PASSWORD is no longer supported"); return;
        }
        if (take_keyword(p, "password")) {
            if (p->token == TK_STRING) {
                g->password = token_text(p, NULL);
                g->password_given = 1;
                advance(p);
            } else if (take_keyword(p, "null")) {
                g->password = NULL;
                g->password_given = 1;
            }
            continue;   /* MySQL's PASSWORD EXPIRE, HISTORY, REUSE ...: not kept. */
        }
        if (take_keyword(p, "identified")) {
            /* MySQL: IDENTIFIED BY 'x' | IDENTIFIED WITH plugin [BY 'x' | AS 'hash']. */
            if (take_keyword(p, "with")) {
                if (p->token != TK_END && p->token != TK_SEMI) advance(p);
                if (!take_keyword(p, "by")) continue;
            } else if (!take_keyword(p, "by")) continue;
            if (p->token == TK_STRING) {
                g->password = token_text(p, NULL);
                g->password_given = 1;
                advance(p);
            }
            continue;
        }
        advance(p);
    }
}

/* CREATE ROLE, DROP ROLE (drop 1), and CREATE USER, DROP USER (user 1),
 * which are roles here. */
static void role_statement_as(parser_t *p, int drop, int user)
{
    db_grant_stmt_t *g;
    g = (db_grant_stmt_t *)db_arena_alloc(p->stmt, sizeof(*g));
    if (!g) { p->status = db_alloc_error(p->stmt->db); return; }
    memset(g, 0, sizeof(*g));
    p->stmt->kind = ST_AUTHORIZATION;
    p->stmt->grant = g;
    g->action = drop ? AUTH_DROP_ROLE : AUTH_CREATE_ROLE;
    g->names = (char **)db_arena_alloc(p->stmt, sizeof(char *));
    if (!g->names) { p->status = db_alloc_error(p->stmt->db); return; }
    if (take_keyword(p, "if")) {
        if (!drop) expect_keyword(p, "not");
        expect_keyword(p, "exists");
        g->if_exists = 1;
    }
    g->names[0] = user ? user_name(p) : identifier(p);
    g->name_count = 1;
    g->user = user;
    if (drop) return;
    if (keyword(p, "with")) {
        parser_t look;
        look = *p;
        advance(&look);
        if (keyword(&look, "admin")) {
            *p = look;
            advance(p);
            if (take_keyword(p, "current_user")) g->granted_by = 1;
            else if (take_keyword(p, "current_role")) g->granted_by = 2;
            else parse_fail(p, DB_SYNTAX, "expected CURRENT_USER or CURRENT_ROLE");
            return;
        }
    }
    login_options(p, g);
}

static void role_statement(parser_t *p, int drop)
{
    role_statement_as(p, drop, 0);
}

/* ALTER ROLE or USER name options: the role must exist; its options are
 * login attributes, which are not kept. */
static void alter_role(parser_t *p, int user)
{
    db_grant_stmt_t *g;
    g = (db_grant_stmt_t *)db_arena_alloc(p->stmt, sizeof(*g));
    if (!g) { p->status = db_alloc_error(p->stmt->db); return; }
    memset(g, 0, sizeof(*g));
    p->stmt->kind = ST_AUTHORIZATION;
    p->stmt->grant = g;
    g->action = AUTH_CHECK_ROLE;
    g->names = (char **)db_arena_alloc(p->stmt, sizeof(char *));
    if (!g->names) { p->status = db_alloc_error(p->stmt->db); return; }
    if (take_keyword(p, "if")) {
        expect_keyword(p, "exists");
        g->if_exists = 1;
    }
    if (keyword(p, "current_user") || keyword(p, "session_user") || keyword(p, "current_role")) {
        g->current = keyword(p, "current_role") ? 2 : 1;
        advance(p);
        g->names[0] = (char *)"";
    } else g->names[0] = user ? user_name(p) : identifier(p);
    g->name_count = 1;
    login_options(p, g);
}

/* CREATE COLLATION [IF NOT EXISTS] name {FROM existing | FOR charset FROM
 * existing [NO PAD | PAD SPACE] | (LOCALE = '...', DETERMINISTIC = b,
 * PROVIDER = p, ...)} (action 1) and DROP COLLATION [IF EXISTS] name
 * [CASCADE | RESTRICT] (action 2). A created collation names one of the
 * built-in ones; PostgreSQL's ICU locales name the one that compares
 * as they do. */
static void collation_statement(parser_t *p, int action)
{
    db_stmt_t *s;
    char *name, *locale, *option;
    size_t offset;
    int base, deterministic;
    s = p->stmt;
    s->kind = ST_COLLATION;
    s->collation_action = action;
    if (take_keyword(p, "if")) {
        if (action == 1) expect_keyword(p, "not");
        expect_keyword(p, "exists");
        if (action == 1) s->if_not_exists = 1;
        else s->if_exists = 1;
    }
    name = identifier(p);
    while (p->status == DB_OK && p->token == TK_DOT) {
        advance(p);
        name = identifier(p);
    }
    s->table_name = name;
    if (p->status != DB_OK) return;
    if (action == 2) {
        if (!take_keyword(p, "cascade")) take_keyword(p, "restrict");
        return;
    }
    base = -1;
    if (take_keyword(p, "for")) {
        /* The character set: UTF-8, whatever it is called. */
        identifier(p);
        while (p->status == DB_OK && p->token == TK_DOT) {
            advance(p);
            identifier(p);
        }
        expect_keyword(p, "from");
        base = collation_clause(p);
        if (take_keyword(p, "pad")) {
            expect_keyword(p, "space");
            if (base == DB_COLLATE_DEFAULT) base = DB_COLLATE_RTRIM;
        } else if (take_keyword(p, "no")) expect_keyword(p, "pad");
    } else if (take_keyword(p, "from")) base = collation_clause(p);
    else {
        locale = NULL;
        deterministic = 1;
        offset = p->start;
        expect(p, TK_LPAREN);
        while (p->status == DB_OK) {
            option = identifier(p);
            expect(p, TK_EQ);
            if (p->status != DB_OK) return;
            if (!strcmp(option, "deterministic")) {
                if (take_keyword(p, "false") || take_keyword(p, "off")) deterministic = 0;
                else if (!take_keyword(p, "true") && !take_keyword(p, "on")) {
                    parse_fail(p, DB_SYNTAX, "DETERMINISTIC takes TRUE or FALSE"); return;
                }
            } else {
                char *value;
                value = NULL;
                if (p->token == TK_STRING && !p->binary) value = token_text(p, NULL);
                else if (p->token == TK_NAME) value = identifier(p);
                else { parse_fail(p, DB_SYNTAX, "expected an option value"); return; }
                if (p->token == TK_STRING) advance(p);
                if (!strcmp(option, "locale") || !strcmp(option, "lc_collate")) locale = value;
            }
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
        if (p->status != DB_OK) return;
        if (!locale) { parse_fail(p, DB_SYNTAX, "CREATE COLLATION needs FROM or a LOCALE"); return; }
        base = db_collation_locale(locale, deterministic);
        if (base < 0) {
            p->status = db_fail_state(s->db, "42704", DB_NOT_FOUND, offset, "no collation compares as that locale");
            return;
        }
    }
    s->collation_base = base;
}

/* ANALYZE [VERBOSE] [TABLE] [t [(columns)], ...] (PostgreSQL, MySQL and
 * SQLite), CLUSTER [VERBOSE] [t [USING index]] (PostgreSQL) and OPTIMIZE
 * TABLE t, ... (MySQL). Statistics and physical order mean nothing to
 * tables held in memory: the tables are checked and nothing else runs. */
/* ---- COPY, LOAD DATA and SELECT ... INTO OUTFILE (copy.c) ---------- */

/* COPY's options as written, applied over the format's defaults. */
typedef struct copy_parse {
    int format, header, on_error_ignore;
    char *delimiter, *null_text, *quote, *escape;
    size_t delimiter_size, null_size, quote_size, escape_size;
    char **force_quote, **force_not_null, **force_null;
    size_t force_quote_count, force_not_null_count, force_null_count;
    int force_quote_all, force_not_null_all, force_null_all;
} copy_parse_t;

/* 0 when a and b differ only in ASCII case. */
static int ascii_differ(const char *a, const char *b)
{
    int x, y;
    for (;; a++, b++) {
        x = (unsigned char)*a;
        y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y) return 1;
        if (!x) return 0;
    }
}

static char *copy_string(parser_t *p, size_t *size)
{
    if (p->status != DB_OK) return NULL;
    if (p->token != TK_STRING || p->binary) { parse_fail(p, DB_SYNTAX, "expected a character string"); return NULL; }
    return string_literal(p, size);
}

/* An option's boolean: absent (TRUE), TRUE, FALSE, ON, OFF, 1 or 0. */
static int copy_boolean(parser_t *p)
{
    if (take_keyword(p, "true") || take_keyword(p, "on")) return 1;
    if (take_keyword(p, "false") || take_keyword(p, "off")) return 0;
    if (p->token == TK_NUMBER) {
        size_t n;
        char *text;
        text = token_text(p, &n);
        advance(p);
        return !(text && n == 1 && text[0] == '0');
    }
    return 1;
}

/* * or names, in parentheses or (older syntax) without. */
static void copy_names(parser_t *p, char ***names, size_t *count, int *all, int parenthesized)
{
    char *list[DB_MAX_COLUMNS];
    size_t n;
    if (p->token == TK_STAR) {
        advance(p);
        *all = 1;
        return;
    }
    if (parenthesized) expect(p, TK_LPAREN);
    n = 0;
    while (p->status == DB_OK) {
        if (n == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many columns"); return; }
        list[n++] = identifier(p);
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    if (parenthesized) expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    *names = (char **)db_arena_alloc(p->stmt, n * sizeof(char *));
    if (!*names) { p->status = db_alloc_error(p->stmt->db); return; }
    memcpy(*names, list, n * sizeof(char *));
    *count = n;
}

static void copy_unsupported(parser_t *p, const char *what)
{
    if (p->status == DB_OK) p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start, what);
}

/* ( option [value] [, ...] ): PostgreSQL's, and DuckDB's spellings. */
static void copy_option_list(parser_t *p, copy_parse_t *o)
{
    expect(p, TK_LPAREN);
    while (p->status == DB_OK) {
        if (take_keyword(p, "format")) {
            if (take_keyword(p, "csv")) o->format = DB_COPY_CSV;
            else if (take_keyword(p, "text")) o->format = DB_COPY_TEXT;
            else if (keyword(p, "binary")) copy_unsupported(p, "COPY's binary format is not supported");
            else parse_fail(p, DB_SYNTAX, "COPY's format is text or csv");
        } else if (take_keyword(p, "delimiter") || take_keyword(p, "delim") || take_keyword(p, "sep"))
            o->delimiter = copy_string(p, &o->delimiter_size);
        else if (take_keyword(p, "null") || take_keyword(p, "nullstr"))
            o->null_text = copy_string(p, &o->null_size);
        else if (take_keyword(p, "header")) o->header = take_keyword(p, "match") ? 2 : copy_boolean(p);
        else if (take_keyword(p, "quote")) o->quote = copy_string(p, &o->quote_size);
        else if (take_keyword(p, "escape")) o->escape = copy_string(p, &o->escape_size);
        else if (take_keyword(p, "force_quote"))
            copy_names(p, &o->force_quote, &o->force_quote_count, &o->force_quote_all, 1);
        else if (take_keyword(p, "force_not_null"))
            copy_names(p, &o->force_not_null, &o->force_not_null_count, &o->force_not_null_all, 1);
        else if (take_keyword(p, "force_null"))
            copy_names(p, &o->force_null, &o->force_null_count, &o->force_null_all, 1);
        else if (take_keyword(p, "on_error")) {
            if (take_keyword(p, "ignore")) o->on_error_ignore = 1;
            else expect_keyword(p, "stop");
        } else if (take_keyword(p, "encoding")) {
            char *name;
            size_t n;
            name = copy_string(p, &n);
            if (name && ascii_differ(name, "utf8") && ascii_differ(name, "utf-8"))
                copy_unsupported(p, "COPY reads and writes UTF-8 only");
        } else if (take_keyword(p, "freeze") || take_keyword(p, "auto_detect")) copy_boolean(p);
        else if (take_keyword(p, "log_verbosity")) identifier(p);
        else if (keyword(p, "default")) copy_unsupported(p, "COPY's DEFAULT option is not supported");
        else parse_fail(p, DB_SYNTAX, "unknown COPY option");
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

/* The options before PostgreSQL 9.0, without parentheses. */
static void copy_legacy(parser_t *p, copy_parse_t *o)
{
    while (p->status == DB_OK) {
        if (keyword(p, "binary")) copy_unsupported(p, "COPY's binary format is not supported");
        else if (take_keyword(p, "csv")) o->format = DB_COPY_CSV;
        else if (take_keyword(p, "header")) o->header = 1;
        else if (take_keyword(p, "delimiter")) {
            take_keyword(p, "as");
            o->delimiter = copy_string(p, &o->delimiter_size);
        } else if (take_keyword(p, "null")) {
            take_keyword(p, "as");
            o->null_text = copy_string(p, &o->null_size);
        } else if (take_keyword(p, "quote")) {
            take_keyword(p, "as");
            o->quote = copy_string(p, &o->quote_size);
        } else if (take_keyword(p, "escape")) {
            take_keyword(p, "as");
            o->escape = copy_string(p, &o->escape_size);
        } else if (take_keyword(p, "force")) {
            if (take_keyword(p, "quote"))
                copy_names(p, &o->force_quote, &o->force_quote_count, &o->force_quote_all, 0);
            else {
                expect_keyword(p, "not");
                expect_keyword(p, "null");
                copy_names(p, &o->force_not_null, &o->force_not_null_count, &o->force_not_null_all, 0);
            }
        } else if (take_keyword(p, "encoding")) {
            size_t n;
            copy_string(p, &n);
        } else break;
    }
}

static int copy_byte(parser_t *p, const char *text, size_t size, const char *what)
{
    char message[96];
    if (size != 1) {
        sprintf(message, "COPY %s must be a single one-byte character", what);
        if (p->status == DB_OK) p->status = db_fail_state(p->stmt->db, "22023", DB_SYNTAX, p->start, message);
        return -1;
    }
    return (unsigned char)text[0];
}

/* The options checked as PostgreSQL checks them, over the defaults. */
static db_copy_t *copy_settings(parser_t *p, const copy_parse_t *o, int to)
{
    db_copy_t *c;
    db_t *db;
    db = p->stmt->db;
    if (p->status != DB_OK) return NULL;
    c = (db_copy_t *)db_arena_alloc(p->stmt, sizeof(*c));
    if (!c) { p->status = db_alloc_error(db); return NULL; }
    db_copy_defaults(c, o->format < 0 ? DB_COPY_TEXT : o->format);
    if (o->delimiter) {
        if (copy_byte(p, o->delimiter, o->delimiter_size, "delimiter") < 0) return NULL;
        c->delimiter = o->delimiter;
    }
    if (o->null_text) {
        c->null_text = o->null_text;
        c->null_size = o->null_size;
    }
    if ((o->quote || o->escape) && c->format != DB_COPY_CSV) {
        p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, "COPY QUOTE and ESCAPE need CSV");
        return NULL;
    }
    if (o->quote) {
        c->quote = copy_byte(p, o->quote, o->quote_size, "quote");
        if (c->quote < 0) return NULL;
        if (!o->escape) c->escape = c->quote;
    }
    if (o->escape) {
        c->escape = copy_byte(p, o->escape, o->escape_size, "escape");
        if (c->escape < 0) return NULL;
    }
    c->header = o->header > 0 ? o->header : 0;
    if (c->header == 2 && to) {
        p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, "HEADER MATCH is for COPY FROM");
        return NULL;
    }
    if ((o->force_quote || o->force_quote_all || o->force_not_null || o->force_not_null_all || o->force_null ||
         o->force_null_all) && c->format != DB_COPY_CSV) {
        p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, "COPY's FORCE options need CSV");
        return NULL;
    }
    if ((o->force_quote || o->force_quote_all) && !to) {
        p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, "FORCE_QUOTE is for COPY TO");
        return NULL;
    }
    if ((o->force_not_null || o->force_not_null_all || o->force_null || o->force_null_all) && to) {
        p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, "FORCE_NOT_NULL and FORCE_NULL are for COPY FROM");
        return NULL;
    }
    if (o->on_error_ignore && to) {
        p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, "ON_ERROR is for COPY FROM");
        return NULL;
    }
    c->force_quote = o->force_quote;
    c->force_quote_count = o->force_quote_count;
    c->force_quote_all = o->force_quote_all;
    c->force_not_null = o->force_not_null;
    c->force_not_null_count = o->force_not_null_count;
    c->force_not_null_all = o->force_not_null_all;
    c->force_null = o->force_null;
    c->force_null_count = o->force_null_count;
    c->force_null_all = o->force_null_all;
    c->on_error_ignore = o->on_error_ignore;
    if (c->delimiter[0] == '\n' || c->delimiter[0] == '\r' ||
        (c->format == DB_COPY_TEXT && c->delimiter[0] == '\\') ||
        (c->format == DB_COPY_CSV && (c->delimiter[0] == c->quote))) {
        p->status = db_fail_state(db, "22023", DB_SYNTAX, p->start, "that COPY delimiter cannot be used");
        return NULL;
    }
    if (memchr(c->null_text, '\n', c->null_size) || memchr(c->null_text, '\r', c->null_size) ||
        memchr(c->null_text, c->delimiter[0], c->null_size)) {
        p->status = db_fail_state(db, "22023", DB_SYNTAX, p->start, "the COPY null string cannot hold the delimiter or a line break");
        return NULL;
    }
    return c;
}

static void quoted_names(text_buffer_t *b, char **names, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) {
        if (i) text_put(b, ", ");
        text_quoted(b, names[i], '"');
    }
}

/* The table's columns that a row of the file fills: all but generated
 * ones. *always: an identity column GENERATED ALWAYS is among them. */
static size_t copy_columns(parser_t *p, const char *key, char **names, int *always)
{
    db_table_t **found;
    db_table_t *t;
    db_column_t *col;
    size_t i, n;
    *always = 0;
    found = key ? (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key) : NULL;
    if (!found) { parse_fail(p, DB_NOT_FOUND, "unknown table"); return 0; }
    t = *found;
    if (db_is_function(t) || db_is_trigger(t) || db_is_domain(t) || db_is_assertion(t) || db_is_schema(t) ||
        db_is_module(t) || t->sequence) {
        parse_fail(p, DB_TYPE, "COPY needs a table");
        return 0;
    }
    for (i = n = 0; i < ds_vec_size(&t->columns); i++) {
        col = (db_column_t *)ds_vec_at(&t->columns, i);
        if (db_is_generated(t, i)) continue;
        if (t->identity && t->identity_column == i && t->identity_always) *always = 1;
        names[n++] = col->name;
    }
    if (!n) parse_fail(p, DB_TYPE, "COPY needs a table with columns to fill");
    return n;
}

/* The INSERT that a COPY FROM or LOAD DATA is: its source declares the
 * table's columns and db_copy_read fills it from the file. replace: MySQL's
 * REPLACE; ignore: its IGNORE. */
static void copy_insert(parser_t *p, db_copy_t *c, const char *key, size_t rel_start, size_t rel_end,
                        char **names, size_t count, int always, size_t where_start, size_t where_end,
                        int replace, int ignore)
{
    text_buffer_t b;
    parser_t q;
    const char *alias;
    char *rel;
    db_stmt_t *s;
    size_t i;
    if (p->status != DB_OK) return;
    s = p->stmt;
    if (!count) {
        count = copy_columns(p, key, names, &always);
        if (p->status != DB_OK) return;
    } else {
        db_table_t **found;
        found = key ? (db_table_t **)ds_rh_map_get(&s->db->catalog, &key) : NULL;
        if (found && (*found)->identity && (*found)->identity_always) {
            db_column_t *col;
            col = (db_column_t *)ds_vec_at(&(*found)->columns, (*found)->identity_column);
            for (i = 0; i < count; i++) if (!strcmp(names[i], col->name)) always = 1;
        }
    }
    while (rel_end > rel_start && (p->sql[rel_end - 1] == ' ' || p->sql[rel_end - 1] == '\t' ||
                                   p->sql[rel_end - 1] == '\n' || p->sql[rel_end - 1] == '\r')) rel_end--;
    rel = db_arena_copy(s, p->sql + rel_start, rel_end - rel_start);
    if (!rel) { p->status = db_alloc_error(s->db); return; }
    alias = key ? db_bare_name(key) : "dsadb copy";
    memset(&b, 0, sizeof(b));
    b.db = s->db;
    text_put(&b, "INSERT INTO ");
    text_put(&b, rel);
    text_put(&b, " (");
    quoted_names(&b, names, count);
    text_put(&b, always ? ") OVERRIDING SYSTEM VALUE SELECT * FROM (SELECT " : ") SELECT * FROM (SELECT ");
    quoted_names(&b, names, count);
    text_put(&b, " FROM ");
    text_put(&b, rel);
    text_put(&b, " WHERE FALSE) AS ");
    text_quoted(&b, alias, '"');
    if (where_end > where_start) {
        text_put(&b, " WHERE ");
        text_add(&b, p->sql + where_start, where_end - where_start);
    }
    if (b.failed) { db_free(s->db, b.data); p->status = db_alloc_error(s->db); return; }
    q = *p;
    q.sql = db_arena_copy(s, b.data, b.size);
    db_free(s->db, b.data);
    if (!q.sql) { p->status = db_alloc_error(s->db); return; }
    q.size = strlen(q.sql);
    q.position = 0;
    advance(&q);
    expect_keyword(&q, "insert");
    insert_rows(&q);
    if (q.status == DB_OK && replace) replace_rows(&q);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "unexpected COPY text");
    p->status = q.status;
    p->queries = q.queries;
    if (p->status != DB_OK) return;
    if (ignore) s->skip_conflict = 1;
    if (!s->insert_source || !s->insert_source->left_derived) {
        parse_fail(p, DB_SYNTAX, "COPY could not read its table");
        return;
    }
    if (db_parameter_count(s)) {
        copy_unsupported(p, "COPY takes no parameters");
        return;
    }
    s->insert_source->left_derived->file = c;
}

/* COPY ... TO and INTO OUTFILE: the query whose rows go to the file. */
static void copy_query(parser_t *p, db_copy_t *c, const char *text)
{
    parser_t q;
    db_stmt_t *s;
    s = p->stmt;
    if (p->status != DB_OK) return;
    q = *p;
    q.sql = db_arena_copy(s, text, strlen(text));
    if (!q.sql) { p->status = db_alloc_error(s->db); return; }
    q.size = strlen(q.sql);
    q.position = 0;
    advance(&q);
    nested_query(&q, &s->copy_query, 0);
    if (q.status == DB_OK && q.token != TK_END) parse_fail(&q, DB_SYNTAX, "unexpected text after COPY's query");
    p->status = q.status;
    p->queries = q.queries;
    if (p->status != DB_OK) return;
    if (db_parameter_count(s->copy_query)) {
        copy_unsupported(p, "COPY takes no parameters");
        return;
    }
    s->kind = ST_COPY_OUT;
    s->copy = c;
}

/* SQL/MED's generic options: OPTIONS ([ADD | SET | DROP] name ['value'], ...),
 * kept as written ("name 'value', ...") and, for a file wrapper's foreign
 * table, as COPY's options. */
#define FOREIGN_OPTIONS 24

typedef struct foreign_list {
    char *names[FOREIGN_OPTIONS], *values[FOREIGN_OPTIONS];
    size_t count;
} foreign_list_t;

static void foreign_option_list(parser_t *p, foreign_list_t *list, int altering)
{
    char message[120], *name, *value;
    size_t size, i;
    int action;
    expect(p, TK_LPAREN);
    while (p->status == DB_OK) {
        action = 0;
        if (altering && (keyword(p, "set") || keyword(p, "drop") || keyword(p, "add")) &&
            followed_by(p, TK_NAME, NULL)) {
            action = keyword(p, "set") ? 1 : keyword(p, "drop") ? 2 : 0;
            advance(p);
        }
        name = identifier(p);
        if (p->status != DB_OK) return;
        value = NULL;
        if (action != 2) {
            if (p->token != TK_STRING || p->binary) {
                parse_fail(p, DB_SYNTAX, "an option's value is a character string");
                return;
            }
            value = string_literal(p, &size);
            if (!value) return;
        }
        for (i = 0; i < list->count && strcmp(list->names[i], name); i++) {}
        if (action == 0 && i < list->count) {
            sprintf(message, "option \"%.60s\" provided more than once", name);
            p->status = db_fail_state(p->stmt->db, "42710", DB_CONSTRAINT, p->start, message);
            return;
        }
        if (action != 0 && i == list->count) {
            sprintf(message, "option \"%.60s\" not found", name);
            p->status = db_fail_state(p->stmt->db, "42704", DB_NOT_FOUND, p->start, message);
            return;
        }
        if (action == 2) {
            list->count--;
            for (; i < list->count; i++) {
                list->names[i] = list->names[i + 1];
                list->values[i] = list->values[i + 1];
            }
        } else if (action == 1) list->values[i] = value;
        else if (list->count == FOREIGN_OPTIONS) {
            parse_fail(p, DB_LIMIT, "too many options");
            return;
        } else {
            list->names[list->count] = name;
            list->values[list->count++] = value;
        }
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
}

/* The options as written, for the catalog: NULL when there are none. */
static char *foreign_written(parser_t *p, const foreign_list_t *list)
{
    text_buffer_t b;
    char *out;
    size_t i;
    if (p->status != DB_OK || !list->count) return NULL;
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    for (i = 0; i < list->count; i++) {
        if (i) text_put(&b, ", ");
        text_quoted(&b, list->names[i], '"');
        text_put(&b, " ");
        text_quoted(&b, list->values[i], '\'');
    }
    out = b.failed ? NULL : db_arena_copy(p->stmt, b.data, b.size);
    db_free(b.db, b.data);
    if (!out) p->status = db_alloc_error(p->stmt->db);
    return out;
}

/* The options the catalog keeps, read back. */
static void foreign_stored(parser_t *p, const char *text, foreign_list_t *list)
{
    parser_t q;
    char *wrapped;
    size_t n;
    memset(list, 0, sizeof(*list));
    if (p->status != DB_OK || !text) return;
    n = strlen(text);
    wrapped = (char *)db_arena_alloc(p->stmt, n + 3);
    if (!wrapped) { p->status = db_alloc_error(p->stmt->db); return; }
    wrapped[0] = '(';
    memcpy(wrapped + 1, text, n);
    wrapped[n + 1] = ')';
    wrapped[n + 2] = '\0';
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = wrapped;
    q.size = n + 2;
    advance(&q);
    foreign_option_list(&q, list, 0);
    p->status = q.status;
}

static int option_boolean(const char *value, int *out)
{
    static const char *const yes[] = {"true", "on", "yes", "t", "y", "1"};
    static const char *const no[] = {"false", "off", "no", "f", "n", "0"};
    size_t i;
    for (i = 0; i < 6; i++) {
        if (!ascii_differ(value, yes[i])) { *out = 1; return 1; }
        if (!ascii_differ(value, no[i])) { *out = 0; return 1; }
    }
    return 0;
}

/* A file wrapper's table options (PostgreSQL's file_fdw) as COPY's:
 * *copy "(FORMAT csv, HEADER true, ...)", checked as COPY checks them, and
 * *file the file's name. */
static void foreign_file_options(parser_t *p, const foreign_list_t *list, char **copy, char **file)
{
    text_buffer_t b;
    char message[160];
    const char *name, *value;
    size_t i;
    int flag;
    db_t *db;
    db = p->stmt->db;
    *copy = *file = NULL;
    memset(&b, 0, sizeof(b));
    b.db = db;
    text_put(&b, "(");
    for (i = 0; i < list->count && p->status == DB_OK; i++) {
        name = list->names[i];
        value = list->values[i];
        if (!strcmp(name, "filename")) {
            *file = (char *)value;
            continue;
        }
        if (!strcmp(name, "program")) {
            p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, "file_fdw's program option is not supported");
            break;
        }
        if (!strcmp(name, "log_verbosity")) continue;
        if (b.size > 1) text_put(&b, ", ");
        if (!strcmp(name, "format")) {
            if (!strcmp(value, "binary"))
                p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, "COPY's binary format is not supported");
            else if (strcmp(value, "csv") && strcmp(value, "text")) {
                sprintf(message, "COPY format \"%.60s\" not recognized", value);
                p->status = db_fail_state(db, "22023", DB_SYNTAX, p->start, message);
            }
            text_put(&b, "FORMAT ");
            text_put(&b, value);
        } else if (!strcmp(name, "header")) {
            text_put(&b, "HEADER ");
            if (!ascii_differ(value, "match")) text_put(&b, "MATCH");
            else if (option_boolean(value, &flag)) text_put(&b, flag ? "true" : "false");
            else p->status = db_fail_state(db, "22023", DB_SYNTAX, p->start,
                                           "header requires a Boolean value or \"match\"");
        } else if (!strcmp(name, "on_error")) {
            if (strcmp(value, "stop") && strcmp(value, "ignore")) {
                sprintf(message, "COPY ON_ERROR \"%.60s\" not recognized", value);
                p->status = db_fail_state(db, "22023", DB_SYNTAX, p->start, message);
            }
            text_put(&b, "ON_ERROR ");
            text_put(&b, value);
        } else if (!strcmp(name, "delimiter") || !strcmp(name, "quote") || !strcmp(name, "escape") ||
                   !strcmp(name, "null") || !strcmp(name, "encoding")) {
            text_put(&b, name);
            text_put(&b, " ");
            text_quoted(&b, value, '\'');
        } else {
            sprintf(message, "invalid option \"%.60s\"", name);
            p->status = db_fail_state(db, "HV00D", DB_SYNTAX, p->start, message);
        }
    }
    if (b.size == 1) text_put(&b, "FORMAT text");
    text_put(&b, ")");
    if (p->status == DB_OK && b.failed) p->status = db_alloc_error(db);
    if (p->status == DB_OK && !*file)
        p->status = db_fail_state(db, "HV002", DB_SYNTAX, p->start,
                                  "either filename or program is required for file_fdw foreign tables");
    if (p->status == DB_OK) {
        /* Checked now as COPY would, not first when read. */
        parser_t q;
        copy_parse_t o;
        memset(&o, 0, sizeof(o));
        o.format = -1;
        o.header = -1;
        memset(&q, 0, sizeof(q));
        q.stmt = p->stmt;
        q.sql = db_arena_copy(p->stmt, b.data, b.size);
        if (!q.sql) p->status = db_alloc_error(db);
        else {
            q.size = b.size;
            advance(&q);
            copy_option_list(&q, &o);
            if (q.status == DB_OK) copy_settings(&q, &o, 0);
            p->status = q.status;
            *copy = (char *)q.sql;
        }
    }
    db_free(db, b.data);
}

/* A foreign table, read: the derived table (SELECT * FROM t WHERE FALSE)
 * whose rows db_copy_read takes from the file with COPY's options. */
static db_derived_t *foreign_source(parser_t *p, char *name)
{
    parser_t q;
    db_derived_t *d, **tail;
    db_sql_text_t b;
    copy_parse_t o;
    db_copy_t *c;
    db_t *db;
    char *file, *options, *text;
    db = p->stmt->db;
    p->status = db_foreign_source(db, name, &file, &options);
    if (p->status != DB_OK) return NULL;
    memset(&o, 0, sizeof(o));
    o.format = -1;
    o.header = -1;
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = db_arena_copy(p->stmt, options ? options : "(FORMAT text)", options ? strlen(options) : 13);
    c = NULL;
    if (q.sql) {
        q.size = strlen(q.sql);
        advance(&q);
        copy_option_list(&q, &o);
        c = q.status == DB_OK ? copy_settings(&q, &o, 0) : NULL;
        p->status = q.status;
        if (c) {
            c->path = db_arena_copy(p->stmt, file, strlen(file));
            c->foreign = 1;
            if (!c->path) p->status = db_alloc_error(db);
        }
    } else p->status = db_alloc_error(db);
    db_free(db, file);
    db_free(db, options);
    if (p->status != DB_OK) return NULL;
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "SELECT * FROM ");
    db_sql_qualified(&b, name);
    db_sql_put(&b, " WHERE FALSE");
    text = b.failed ? NULL : db_arena_copy(p->stmt, b.data, b.size);
    db_free(db, b.data);
    d = text ? (db_derived_t *)db_arena_alloc(p->stmt, sizeof(*d)) : NULL;
    if (!d) { p->status = db_alloc_error(db); return NULL; }
    tail = &p->stmt->sources;
    while (*tail) tail = &(*tail)->next;
    *tail = d;
    d->preceding = ds_vec_size(&p->stmt->parameters);
    memset(&q, 0, sizeof(q));
    q.stmt = p->stmt;
    q.sql = text;
    q.size = strlen(text);
    q.query_depth = p->query_depth;
    q.queries = p->queries;
    q.in_function = p->in_function;
    q.closed = 1;
    q.rls_skip = name;
    advance(&q);
    nested_query(&q, &d->query, 0);
    p->queries = q.queries;
    p->status = q.status;
    if (p->status != DB_OK) return NULL;
    d->parameters = 0;
    p->status = db_derived_schema(d, name, NULL, 0);
    if (p->status != DB_OK) return NULL;
    d->file = c;
    return d;
}

/* INSERT, UPDATE, DELETE, MERGE and TRUNCATE of a foreign table: its file
 * is read, never written (0A000, as PostgreSQL's file_fdw). */
static void foreign_refuse(parser_t *p, const char *verb)
{
    char message[160];
    db_t *db;
    db = p->stmt->db;
    if (p->status != DB_OK || !p->stmt->table_name || !db_foreign_present(db)) return;
    db->resolved_names++;
    if (!db_is_foreign_table(db, p->stmt->table_name)) return;
    sprintf(message, "cannot %s foreign table \"%.60s\"", verb, db_bare_name(p->stmt->table_name));
    p->status = db_fail_state(db, "0A000", DB_SYNTAX, p->start, message);
}

/* SERVER s [OPTIONS (...)] after CREATE FOREIGN TABLE's columns. */
static void foreign_table_tail(parser_t *p)
{
    foreign_list_t list;
    db_stmt_t *s;
    char message[120];
    int file;
    s = p->stmt;
    expect_keyword(p, "server");
    s->foreign_parent = identifier(p);
    memset(&list, 0, sizeof(list));
    if (p->status == DB_OK && take_keyword(p, "options")) foreign_option_list(p, &list, 0);
    if (p->status != DB_OK) return;
    p->status = db_foreign_server(s->db, s->foreign_parent, &file);
    if (p->status == DB_OK && file < 0) {
        sprintf(message, "server \"%.60s\" does not exist", s->foreign_parent);
        p->status = db_fail_state(s->db, "42704", DB_NOT_FOUND, p->start, message);
    }
    if (p->status == DB_OK && file) foreign_file_options(p, &list, &s->foreign_options, &s->foreign_file);
    if (p->status == DB_OK) s->foreign_written = foreign_written(p, &list);
}

/* ALTER FOREIGN TABLE t OPTIONS ([ADD | SET | DROP] ...): the file or how
 * it is read changes. */
static void foreign_table_options(parser_t *p)
{
    foreign_list_t list;
    db_stmt_t *s;
    char *server, *written;
    int file;
    s = p->stmt;
    p->status = db_foreign_table_options(s->db, s->table_name, &server, &written);
    if (p->status != DB_OK) return;
    s->foreign_parent = server ? db_arena_copy(s, server, strlen(server)) : NULL;
    foreign_stored(p, written, &list);
    db_free(s->db, server);
    db_free(s->db, written);
    if (p->status == DB_OK && server && !s->foreign_parent) p->status = db_alloc_error(s->db);
    if (p->status == DB_OK) foreign_option_list(p, &list, 1);
    if (p->status == DB_OK) p->status = db_foreign_server(s->db, s->foreign_parent ? s->foreign_parent : "", &file);
    if (p->status == DB_OK && file > 0) foreign_file_options(p, &list, &s->foreign_options, &s->foreign_file);
    if (p->status == DB_OK) s->foreign_written = foreign_written(p, &list);
    s->kind = ST_FOREIGN;
    s->foreign_action = 3;
    s->foreign_kind = "TABLE";
    s->foreign_name = s->table_name;
}

/* CREATE FOREIGN DATA WRAPPER, CREATE SERVER, CREATE USER MAPPING and their
 * DROP; ALTER SERVER and ALTER USER MAPPING ... OPTIONS. */
static void foreign_statement(parser_t *p, int action, const char *kind)
{
    foreign_list_t list;
    db_stmt_t *s;
    char *written;
    s = p->stmt;
    s->kind = ST_FOREIGN;
    s->foreign_action = action;
    s->foreign_kind = kind;
    memset(&list, 0, sizeof(list));
    if (action != 3 && take_keyword(p, "if")) {
        if (action == 1) {
            expect_keyword(p, "not");
            s->if_not_exists = 1;
        } else s->if_exists = 1;
        expect_keyword(p, "exists");
    }
    if (!strcmp(kind, "MAPPING")) {
        /* FOR user SERVER server: named user@server. */
        text_buffer_t name;
        char *user, *server;
        expect_keyword(p, "for");
        if (take_keyword(p, "current_user") || take_keyword(p, "user") || take_keyword(p, "session_user") ||
            take_keyword(p, "current_role"))
            user = (char *)db_current_user(s->db);
        else if (take_keyword(p, "public")) user = "PUBLIC";
        else user = identifier(p);
        expect_keyword(p, "server");
        server = identifier(p);
        if (p->status != DB_OK) return;
        memset(&name, 0, sizeof(name));
        name.db = s->db;
        text_put(&name, user ? user : "");
        text_put(&name, "@");
        text_put(&name, server);
        s->foreign_name = name.failed ? NULL : db_arena_copy(s, name.data, name.size);
        db_free(name.db, name.data);
        if (!s->foreign_name) { p->status = db_alloc_error(s->db); return; }
        s->foreign_parent = server;
    } else {
        s->foreign_name = identifier(p);
        if (p->status != DB_OK) return;
    }
    if (action == 2) {
        if (!take_keyword(p, "cascade")) take_keyword(p, "restrict");
        else s->drop_behavior = DROP_CASCADE;
        return;
    }
    if (action == 3) {
        /* ALTER: the options kept, changed. */
        p->status = db_foreign_options(s->db, kind, s->foreign_name, &written);
        if (p->status != DB_OK) return;
        foreign_stored(p, written, &list);
        db_free(s->db, written);
        if (p->status != DB_OK) return;
    }
    while (p->status == DB_OK && p->token == TK_NAME) {
        if (action == 1 && strcmp(kind, "MAPPING") && (take_keyword(p, "handler") || take_keyword(p, "validator"))) {
            char *function;
            function = identifier(p);
            if (function && !strcmp(kind, "WRAPPER") && !s->foreign_handler && strstr(function, "handler"))
                s->foreign_handler = function;
        } else if (action == 1 && !strcmp(kind, "WRAPPER") && take_keyword(p, "no")) {
            if (!take_keyword(p, "handler")) expect_keyword(p, "validator");
        } else if (action == 1 && (keyword(p, "type") || keyword(p, "version")) && !strcmp(kind, "SERVER")) {
            advance(p);
            if (p->token == TK_STRING) advance(p);
            else parse_fail(p, DB_SYNTAX, "expected a character string");
        } else if (action == 1 && !strcmp(kind, "SERVER") && take_keyword(p, "foreign")) {
            expect_keyword(p, "data");
            expect_keyword(p, "wrapper");
            s->foreign_parent = identifier(p);
        } else if (take_keyword(p, "options")) foreign_option_list(p, &list, action == 3);
        else break;
    }
    if (p->status == DB_OK && action == 1 && !strcmp(kind, "SERVER") && !s->foreign_parent)
        parse_fail(p, DB_SYNTAX, "a server needs FOREIGN DATA WRAPPER");
    if (p->status == DB_OK) s->foreign_written = foreign_written(p, &list);
}

/* CREATE EXTENSION [IF NOT EXISTS] name [WITH] [SCHEMA s] [VERSION v]
 * [CASCADE], and DROP EXTENSION: file_fdw is the file wrapper; the others
 * named here are built in already. */
static void extension_statement(parser_t *p, int create)
{
    static const char *const built_in[] = {
        "plpgsql", "pgcrypto", "uuid-ossp", "vector", "pgvector", "citext", "unaccent", "fuzzystrmatch",
        "btree_gin", "btree_gist", "pg_stat_statements", "tablefunc", "intarray", "pg_trgm"
    };
    db_stmt_t *s;
    char *name, message[120];
    size_t i;
    int exists;
    s = p->stmt;
    exists = 0;
    if (take_keyword(p, "if")) {
        if (create) expect_keyword(p, "not");
        expect_keyword(p, "exists");
        exists = 1;
    }
    if (p->token == TK_STRING && !p->binary) {
        size_t size;
        name = string_literal(p, &size);
    } else name = identifier(p);
    if (p->status != DB_OK) return;
    if (create) {
        take_keyword(p, "with");
        while (p->status == DB_OK && p->token == TK_NAME) {
            if (take_keyword(p, "schema")) identifier(p);
            else if (take_keyword(p, "version")) {
                if (p->token == TK_STRING || p->token == TK_NAME) advance(p);
            } else if (!take_keyword(p, "cascade")) break;
        }
    } else {
        while (p->status == DB_OK && p->token == TK_COMMA) { advance(p); identifier(p); }
        if (take_keyword(p, "cascade")) s->drop_behavior = DROP_CASCADE;
        else take_keyword(p, "restrict");
    }
    if (p->status != DB_OK) return;
    if (!strcmp(name, "file_fdw")) {
        /* Its wrapper, which a DROP takes with its servers and tables. */
        s->kind = ST_FOREIGN;
        s->foreign_action = create ? 1 : 2;
        s->foreign_kind = "WRAPPER";
        s->foreign_name = name;
        s->foreign_handler = "file_fdw_handler";
        s->if_not_exists = create && exists;
        s->if_exists = !create && exists;
        return;
    }
    for (i = 0; i < sizeof(built_in) / sizeof(built_in[0]) && strcmp(name, built_in[i]); i++) {}
    if (i == sizeof(built_in) / sizeof(built_in[0]) && create) {
        sprintf(message, "extension \"%.60s\" is not available", name);
        p->status = db_fail_state(s->db, "0A000", DB_SYNTAX, p->start, message);
        return;
    }
    s->kind = ST_MAINTENANCE;
    s->cursor_flags = 3;
}

/* COPY table [(columns)] FROM 'file' [[WITH] (options)] [WHERE condition]
 * COPY {table [(columns)] | (query)} TO 'file' [[WITH] (options)]
 * with PostgreSQL's options, also as they were before 9.0. */
static void copy_statement(parser_t *p)
{
    copy_parse_t o;
    db_copy_t *c;
    text_buffer_t b;
    char *key, *path, *names[DB_MAX_COLUMNS];
    size_t rel_start, rel_end, query_start, query_end, where_start, where_end, count, size;
    int to, has_query, always;
    memset(&o, 0, sizeof(o));
    o.format = -1;
    o.header = -1;
    key = NULL;
    count = rel_start = rel_end = query_start = query_end = where_start = where_end = 0;
    has_query = p->token == TK_LPAREN;
    if (has_query) {
        size_t depth;
        advance(p);
        query_start = p->start;
        for (depth = 1; p->status == DB_OK && p->token != TK_END; advance(p)) {
            if (p->token == TK_LPAREN) depth++;
            else if (p->token == TK_RPAREN && !--depth) break;
        }
        query_end = p->start;
        expect(p, TK_RPAREN);
    } else {
        rel_start = p->start;
        key = relation_name(p, NULL);
        rel_end = p->start;
        if (p->status == DB_OK && p->token == TK_LPAREN) {
            advance(p);
            while (p->status == DB_OK) {
                if (count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many COPY columns"); return; }
                names[count++] = identifier(p);
                if (p->token != TK_COMMA) break;
                advance(p);
            }
            expect(p, TK_RPAREN);
        }
    }
    if (p->status != DB_OK) return;
    if (take_keyword(p, "from")) to = 0;
    else {
        expect_keyword(p, "to");
        to = 1;
    }
    if (p->status != DB_OK) return;
    if (has_query && !to) { parse_fail(p, DB_SYNTAX, "COPY FROM needs a table"); return; }
    if (keyword(p, "stdin") || keyword(p, "stdout") || keyword(p, "program")) {
        copy_unsupported(p, "COPY reads and writes files: STDIN, STDOUT and PROGRAM are not supported");
        return;
    }
    path = copy_string(p, &size);
    if (p->status != DB_OK) return;
    if (!size || memchr(path, '\0', size)) { parse_fail(p, DB_SYNTAX, "COPY needs a file name"); return; }
    take_keyword(p, "with");
    if (p->token == TK_LPAREN) copy_option_list(p, &o);
    else copy_legacy(p, &o);
    if (p->status == DB_OK && !to && take_keyword(p, "where")) {
        where_start = p->start;
        while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) advance(p);
        where_end = p->start;
        if (where_end == where_start) { parse_fail(p, DB_SYNTAX, "COPY's WHERE needs a condition"); return; }
    }
    c = copy_settings(p, &o, to);
    if (!c) return;
    c->path = path;
    if (!to) {
        always = 0;
        copy_insert(p, c, key, rel_start, rel_end, names, count, always, where_start, where_end, 0, 0);
        return;
    }
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    if (has_query) text_add(&b, p->sql + query_start, query_end - query_start);
    else {
        text_put(&b, "SELECT ");
        if (count) quoted_names(&b, names, count);
        else text_put(&b, "*");
        text_put(&b, " FROM ");
        text_add(&b, p->sql + rel_start, rel_end - rel_start);
    }
    if (b.failed) { db_free(b.db, b.data); p->status = db_alloc_error(b.db); return; }
    copy_query(p, c, b.data);
    db_free(b.db, b.data);
}

/* MySQL's separators read its string escapes: \t \n \r \0 \b \Z, and \x
 * for any other x. */
static char *mysql_text(parser_t *p, size_t *size)
{
    char *text;
    size_t i, n;
    text = copy_string(p, size);
    if (!text) return NULL;
    for (i = n = 0; i < *size; i++) {
        char ch;
        ch = text[i];
        if (ch == '\\' && i + 1 < *size) {
            ch = text[++i];
            ch = ch == 't' ? '\t' : ch == 'n' ? '\n' : ch == 'r' ? '\r' : ch == '0' ? '\0' :
                 ch == 'b' ? '\b' : ch == 'Z' ? (char)26 : ch;
        }
        text[n++] = ch;
    }
    text[n] = '\0';
    *size = n;
    return text;
}

/* [{FIELDS | COLUMNS} [TERMINATED BY s] [[OPTIONALLY] ENCLOSED BY c]
 *  [ESCAPED BY c]] [LINES [STARTING BY s] [TERMINATED BY s]] */
static void mysql_separators(parser_t *p, db_copy_t *c)
{
    char *text;
    size_t size;
    if (take_keyword(p, "fields") || take_keyword(p, "columns")) {
        int any;
        any = 0;
        while (p->status == DB_OK) {
            int optionally;
            optionally = take_keyword(p, "optionally");
            if (!optionally && take_keyword(p, "terminated")) {
                expect_keyword(p, "by");
                text = mysql_text(p, &size);
                if (!text) return;
                c->delimiter = text;
                c->delimiter_size = size;
            } else if (optionally || keyword(p, "enclosed")) {
                expect_keyword(p, "enclosed");
                expect_keyword(p, "by");
                text = mysql_text(p, &size);
                if (!text) return;
                if (size > 1) { parse_fail(p, DB_SYNTAX, "ENCLOSED BY takes one character"); return; }
                c->quote = size ? (unsigned char)text[0] : -1;
                c->optionally = optionally;
            } else if (take_keyword(p, "escaped")) {
                expect_keyword(p, "by");
                text = mysql_text(p, &size);
                if (!text) return;
                if (size > 1) { parse_fail(p, DB_SYNTAX, "ESCAPED BY takes one character"); return; }
                c->escape = size ? (unsigned char)text[0] : -1;
            } else break;
            any = 1;
        }
        if (!any) parse_fail(p, DB_SYNTAX, "expected TERMINATED, ENCLOSED or ESCAPED BY");
    }
    if (p->status == DB_OK && take_keyword(p, "lines")) {
        int any;
        any = 0;
        while (p->status == DB_OK) {
            if (take_keyword(p, "starting")) {
                expect_keyword(p, "by");
                text = mysql_text(p, &size);
                if (!text) return;
                c->line_start = text;
                c->line_start_size = size;
            } else if (take_keyword(p, "terminated")) {
                expect_keyword(p, "by");
                text = mysql_text(p, &size);
                if (!text) return;
                if (!size) { parse_fail(p, DB_SYNTAX, "LINES TERMINATED BY needs text"); return; }
                c->line_end = text;
                c->line_end_size = size;
            } else break;
            any = 1;
        }
        if (!any) parse_fail(p, DB_SYNTAX, "expected STARTING or TERMINATED BY");
    }
}

/* LOAD DATA [LOW_PRIORITY | CONCURRENT] [LOCAL] INFILE 'file'
 * [REPLACE | IGNORE] INTO TABLE t [CHARACTER SET name] [separators]
 * [IGNORE n {LINES | ROWS}] [(columns)] */
static void load_data(parser_t *p)
{
    db_copy_t *c;
    char *key, *path, *names[DB_MAX_COLUMNS];
    size_t rel_start, rel_end, count, size;
    int replace, ignore;
    expect_keyword(p, "data");
    if (!take_keyword(p, "low_priority")) take_keyword(p, "concurrent");
    take_keyword(p, "local");
    expect_keyword(p, "infile");
    path = copy_string(p, &size);
    if (p->status != DB_OK) return;
    if (!size || memchr(path, '\0', size)) { parse_fail(p, DB_SYNTAX, "LOAD DATA needs a file name"); return; }
    replace = take_keyword(p, "replace");
    ignore = !replace && take_keyword(p, "ignore");
    expect_keyword(p, "into");
    expect_keyword(p, "table");
    rel_start = p->start;
    key = relation_name(p, NULL);
    rel_end = p->start;
    if (p->status != DB_OK) return;
    if (keyword(p, "partition")) { copy_unsupported(p, "LOAD DATA ... PARTITION is not supported"); return; }
    if (take_keyword(p, "character") || keyword(p, "charset")) {
        if (!take_keyword(p, "charset")) expect_keyword(p, "set");
        if (p->token == TK_STRING) advance(p);
        else identifier(p);
    }
    c = (db_copy_t *)db_arena_alloc(p->stmt, sizeof(*c));
    if (!c) { p->status = db_alloc_error(p->stmt->db); return; }
    db_copy_defaults(c, DB_COPY_MYSQL);
    c->path = path;
    mysql_separators(p, c);
    if (p->status == DB_OK && take_keyword(p, "ignore")) {
        size_t n;
        char *text;
        if (p->token != TK_NUMBER) { parse_fail(p, DB_SYNTAX, "IGNORE takes a number of lines"); return; }
        text = token_text(p, &n);
        if (!text) { p->status = db_alloc_error(p->stmt->db); return; }
        c->skip_lines = (size_t)strtoul(text, NULL, 10);
        advance(p);
        if (!take_keyword(p, "lines")) expect_keyword(p, "rows");
    }
    count = 0;
    if (p->status == DB_OK && p->token == TK_LPAREN) {
        advance(p);
        while (p->status == DB_OK) {
            if (count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many LOAD DATA columns"); return; }
            if (p->token != TK_NAME) { copy_unsupported(p, "LOAD DATA reads columns, not user variables"); return; }
            names[count++] = identifier(p);
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        expect(p, TK_RPAREN);
    }
    if (p->status == DB_OK && keyword(p, "set")) { copy_unsupported(p, "LOAD DATA ... SET is not supported"); return; }
    copy_insert(p, c, key, rel_start, rel_end, names, count, 0, 0, 0, replace, ignore);
}

/* SELECT ... INTO {OUTFILE 'file' [CHARACTER SET name] [separators] |
 * DUMPFILE 'file'}, where INTO stands at the end or before FROM: the
 * query without it, its rows to the file. 0 when the query has no such
 * clause. */
static int outfile_statement(parser_t *p)
{
    parser_t look;
    db_copy_t *c;
    text_buffer_t b;
    char *path;
    size_t depth, into, after, end, size;
    int dump;
    look = *p;
    depth = 0;
    into = 0;
    while (look.status == DB_OK && look.token != TK_END && !(look.token == TK_SEMI && !depth)) {
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN && depth) depth--;
        else if (!depth && keyword(&look, "into") &&
                 (followed_by(&look, TK_END, "outfile") || followed_by(&look, TK_END, "dumpfile"))) {
            into = look.start;
            break;
        }
        advance(&look);
    }
    if (!into) return 0;
    advance(&look);
    dump = take_keyword(&look, "dumpfile");
    if (!dump) advance(&look);
    path = copy_string(&look, &size);
    if (look.status == DB_OK && (!size || memchr(path, '\0', size)))
        parse_fail(&look, DB_SYNTAX, "INTO OUTFILE needs a file name");
    c = look.status == DB_OK ? (db_copy_t *)db_arena_alloc(p->stmt, sizeof(*c)) : NULL;
    if (look.status == DB_OK && !c) look.status = db_alloc_error(p->stmt->db);
    if (look.status != DB_OK) { p->status = look.status; return 1; }
    db_copy_defaults(c, DB_COPY_MYSQL);
    c->path = path;
    if (dump) {
        c->delimiter = (char *)"";
        c->delimiter_size = 0;
        c->line_end = (char *)"";
        c->line_end_size = 0;
        c->escape = c->quote = -1;
        c->dump = 1;
    } else {
        if (take_keyword(&look, "character") || keyword(&look, "charset")) {
            if (!take_keyword(&look, "charset")) expect_keyword(&look, "set");
            if (look.token == TK_STRING) advance(&look);
            else identifier(&look);
        }
        mysql_separators(&look, c);
    }
    if (look.status != DB_OK) { p->status = look.status; return 1; }
    after = look.start;
    while (look.status == DB_OK && look.token != TK_END && !(look.token == TK_SEMI && !depth)) {
        if (look.token == TK_LPAREN) depth++;
        else if (look.token == TK_RPAREN && depth) depth--;
        advance(&look);
    }
    end = look.start;
    if (look.status != DB_OK) { p->status = look.status; return 1; }
    memset(&b, 0, sizeof(b));
    b.db = p->stmt->db;
    text_add(&b, p->sql + p->start, into - p->start);
    text_put(&b, " ");
    text_add(&b, p->sql + after, end - after);
    if (b.failed) { db_free(b.db, b.data); p->status = db_alloc_error(b.db); return 1; }
    copy_query(p, c, b.data);
    db_free(b.db, b.data);
    if (p->status == DB_OK) *p = look;
    return 1;
}

static void maintenance_statement(parser_t *p)
{
    db_table_t **found;
    const char *key;
    char *name;
    size_t offset;
    int kind;
    kind = take_keyword(p, "cluster") ? 1 : take_keyword(p, "optimize") ? 2 : 0;
    if (!kind && !take_keyword(p, "analyze")) expect_keyword(p, "analyse");
    p->stmt->kind = ST_MAINTENANCE;
    p->stmt->cursor_flags = kind;
    p->stmt->analyze = !kind;
    take_keyword(p, "verbose");
    if (kind == 2) expect_keyword(p, "table");
    else take_keyword(p, "table");
    while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) {
        offset = p->start;
        name = relation_name(p, NULL);
        if (p->status != DB_OK) return;
        key = name;
        found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
        if (!found || (*found)->sequence || (*found)->view_text) {
            p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, "unknown table");
            return;
        }
        db_require(p->stmt, name, NULL, PRIV_SELECT);
        if (!kind) {
            if (!p->stmt->analyze_names) {
                p->stmt->analyze_names = (char **)db_arena_alloc(p->stmt, 64 * sizeof(char *));
                if (!p->stmt->analyze_names) {
                    p->status = db_alloc_error(p->stmt->db);
                    return;
                }
            }
            if (p->stmt->analyze_count == 64) {
                p->status = db_fail(p->stmt->db, DB_LIMIT, offset, "too many tables in ANALYZE");
                return;
            }
            p->stmt->analyze_names[p->stmt->analyze_count++] = name;
        }
        if (p->token == TK_LPAREN && !kind) {
            /* ANALYZE t (columns). */
            do {
                advance(p);
                identifier(p);
            } while (p->status == DB_OK && p->token == TK_COMMA);
            expect(p, TK_RPAREN);
        }
        if (kind == 1 && take_keyword(p, "using")) identifier(p);
        if (kind == 1 || p->token != TK_COMMA) break;
        advance(p);
    }
}

static void create_schema(parser_t *p)
{
    db_column_t column;
    char *name, *owner, *text, **elements;
    const char *user;
    size_t count, begin, end, depth, cases, blocks;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    if (take_keyword(p, "if")) {
        expect_keyword(p, "not");
        expect_keyword(p, "exists");
        p->stmt->if_not_exists = 1;
    }
    owner = NULL;
    if (take_keyword(p, "authorization")) owner = name = schema_name(p);
    else {
        name = schema_name(p);
        if (take_keyword(p, "authorization")) owner = identifier(p);
    }
    if (p->status != DB_OK) return;
    if (!strcmp(name, "public") || !strcmp(name, "information_schema") || !strcmp(name, "module")) {
        parse_fail(p, DB_CONSTRAINT, "schema already exists"); return;
    }
    if (keyword(p, "default")) {
        advance(p);
        character_set(p);
    }
    if (p->status != DB_OK) return;
    p->stmt->table_name = schema_key(p, name, strlen(name), "");
    if (!p->stmt->table_name) return;
    p->stmt->table_name[strlen(name) + 1] = '\0';
    /* Elements: each runs from its CREATE to the next one outside
     * parentheses, CASE ... END and BEGIN ATOMIC ... END. */
    elements = NULL;
    count = 0;
    while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) {
        if (!keyword(p, "create") && !keyword(p, "grant")) {
            parse_fail(p, DB_SYNTAX, "expected a schema element (CREATE ... or GRANT ...)");
            return;
        }
        begin = p->start;
        advance(p);
        if (keyword(p, "schema")) { parse_fail(p, DB_SYNTAX, "a schema cannot contain a schema"); return; }
        depth = cases = blocks = 0;
        while (p->status == DB_OK && p->token != TK_END) {
            if (p->token == TK_LPAREN) depth++;
            else if (p->token == TK_RPAREN && depth) depth--;
            else if (p->token == TK_NAME && !p->quoted) {
                if (keyword(p, "case")) cases++;
                else if (keyword(p, "atomic")) blocks++;
                else if (keyword(p, "end")) {
                    if (cases) cases--;
                    else if (blocks) blocks--;
                } else if (!depth && !cases && !blocks && (keyword(p, "create") || keyword(p, "grant"))) break;
            } else if (p->token == TK_SEMI && !depth && !cases && !blocks) break;
            advance(p);
        }
        end = p->token == TK_END ? p->size : p->start;
        if (p->status != DB_OK) return;
        if (count % 8 == 0) {
            char **grown;
            grown = (char **)db_arena_alloc(p->stmt, (count + 8) * sizeof(char *));
            if (!grown) { p->status = db_alloc_error(p->stmt->db); return; }
            if (count) memcpy(grown, elements, count * sizeof(char *));
            elements = grown;
        }
        elements[count] = span_text(p, begin, end);
        if (!elements[count]) return;
        count++;
    }
    p->stmt->schema_elements = elements;
    p->stmt->schema_element_count = count;
    user = owner ? owner : p->stmt->db->session_user ? p->stmt->db->session_user : "dsadb";
    text = (char *)db_arena_alloc(p->stmt, strlen(user) + 8);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return; }
    strcpy(text, "SCHEMA ");
    strcat(text, user);
    memset(&column, 0, sizeof(column));
    column.name = "schema_owner";
    column.type = DB_TEXT;
    add_column(p, &column);
    p->stmt->view_text = text;
}

/* ... OWNER TO role, which pg_dump writes after each object. An object
 * here belongs to its schema's owner (4.20), so for anything but a schema
 * the statement checks that the session may change the object (key) and
 * keeps it as it is. */
static void owner_to(parser_t *p, char *key)
{
    db_stmt_t *s;
    s = p->stmt;
    expect_keyword(p, "owner");
    expect_keyword(p, "to");
    if (p->status != DB_OK) return;
    if (keyword(p, "current_user") || keyword(p, "current_role") || keyword(p, "session_user")) advance(p);
    else identifier(p);
    s->kind = ST_MAINTENANCE;
    s->cursor_flags = 4;
    s->or_replace = 0;
    s->no_data = 0;
    s->table_name = key;
}

static int owner_to_follows(const parser_t *p)
{
    return keyword(p, "owner") && followed_by(p, TK_END, "to");
}

/* ALTER SCHEMA s OWNER TO role: role owns s, and so its objects, from
 * then on; the entry "s." is replaced with "SCHEMA role". public stays
 * the database owner's. */
static void alter_schema(parser_t *p)
{
    db_stmt_t *s;
    db_column_t column;
    char *name, *owner, *text;
    s = p->stmt;
    name = schema_name(p);
    if (p->status != DB_OK) return;
    if (!owner_to_follows(p)) {
        p->status = db_fail_state(s->db, "0A000", DB_SYNTAX, p->start, "ALTER SCHEMA supports OWNER TO only");
        return;
    }
    if (!strcmp(name, "public")) {
        owner_to(p, "public");
        return;
    }
    advance(p);
    advance(p);
    if (keyword(p, "current_user") || keyword(p, "current_role") || keyword(p, "session_user")) {
        owner = (char *)db_current_user(s->db);
        if (keyword(p, "current_role") && s->db->session_role) owner = s->db->session_role;
        advance(p);
    } else owner = identifier(p);
    if (p->status != DB_OK) return;
    if (!db_schema_exists(s->db, name, strlen(name))) { parse_fail(p, DB_NOT_FOUND, "unknown schema"); return; }
    s->kind = ST_CREATE;
    s->no_data = 1;
    s->owner_change = 1;
    s->table_name = schema_key(p, name, strlen(name), "");
    if (!s->table_name) return;
    s->table_name[strlen(name) + 1] = '\0';
    text = (char *)db_arena_alloc(s, strlen(owner) + 8);
    if (!text) { p->status = db_alloc_error(s->db); return; }
    strcpy(text, "SCHEMA ");
    strcat(text, owner);
    memset(&column, 0, sizeof(column));
    column.name = "schema_owner";
    column.type = DB_TEXT;
    add_column(p, &column);
    s->view_text = text;
}

/* ALTER [MATERIALIZED] VIEW v OWNER TO role, and ALTER {FUNCTION |
 * PROCEDURE} f [(types)] OWNER TO role: see owner_to. */
static void alter_owned_object(parser_t *p, int routine)
{
    db_table_t **found;
    const char *key;
    char *name;
    size_t offset, depth;
    if (!routine) take_keyword(p, "materialized");
    advance(p);
    offset = p->start;
    name = relation_name(p, NULL);
    if (p->status != DB_OK) return;
    if (routine && p->token == TK_LPAREN) {
        for (depth = 0; p->status == DB_OK && p->token != TK_END; advance(p)) {
            if (p->token == TK_LPAREN) depth++;
            else if (p->token == TK_RPAREN && !--depth) { advance(p); break; }
        }
    }
    if (p->status != DB_OK) return;
    key = name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || (routine ? !db_is_function(*found) : !(*found)->view_text || db_is_function(*found) ||
                   db_is_trigger(*found) || db_is_domain(*found) || db_is_schema(*found) || db_is_assertion(*found) ||
                   db_is_module(*found))) {
        p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, routine ? "unknown function" : "unknown view");
        return;
    }
    if (!owner_to_follows(p)) {
        p->status = db_fail_state(p->stmt->db, "0A000", DB_SYNTAX, p->start,
                                  routine ? "ALTER FUNCTION supports OWNER TO only" : "ALTER VIEW supports OWNER TO only");
        return;
    }
    owner_to(p, name);
}

/* ALTER SEQUENCE s OWNED BY {[schema.]table.column | NONE}. */
static void owned_by(parser_t *p)
{
    db_stmt_t *s;
    char *first, *second, *third;
    s = p->stmt;
    advance(p);
    advance(p);
    s->kind = ST_OWNED;
    s->sequence_def = NULL;
    if (take_keyword(p, "none")) return;
    first = identifier(p);
    expect(p, TK_DOT);
    second = identifier(p);
    if (p->status != DB_OK) return;
    if (p->token != TK_DOT) {
        s->new_name = resolve_name(p, first);
        s->old_column = second;
        return;
    }
    advance(p);
    third = identifier(p);
    if (p->status != DB_OK) return;
    s->old_column = third;
    if (!strcmp(first, "public")) s->new_name = second;
    else if (!db_schema_exists(s->db, first, strlen(first))) parse_fail(p, DB_NOT_FOUND, "unknown schema");
    else {
        s->db->resolved_names++;
        s->new_name = schema_key(p, first, strlen(first), second);
    }
}

/* DROP SCHEMA [IF EXISTS] name [RESTRICT | CASCADE] (11.2): RESTRICT, the
 * default here as in most systems, refuses a schema with objects. */
static void drop_schema(parser_t *p)
{
    char *name;
    p->stmt->kind = ST_DROP;
    p->stmt->drop_schema = 1;
    if (take_keyword(p, "if")) {
        expect_keyword(p, "exists");
        p->stmt->if_exists = 1;
    }
    name = schema_name(p);
    if (p->status != DB_OK) return;
    if (!strcmp(name, "public") || !strcmp(name, "information_schema") || !strcmp(name, "module")) {
        parse_fail(p, DB_CONSTRAINT, "this schema cannot be dropped"); return;
    }
    p->stmt->table_name = schema_key(p, name, strlen(name), "");
    if (!p->stmt->table_name) return;
    p->stmt->table_name[strlen(name) + 1] = '\0';
    if (take_keyword(p, "cascade")) p->stmt->drop_behavior = DROP_CASCADE;
    else if (take_keyword(p, "restrict")) p->stmt->drop_behavior = DROP_RESTRICT;
}

/* A CREATE leaves names in its object's schema only for its own text; a
 * statement of the session resolved through the default schema prepares
 * again when SET SCHEMA or a new schema object may change what it finds. */
/* ---- SQL/PSM (SQL:2023 Part 4) ------------------------------------------ */

/* ( [IN | OUT | INOUT] name type, ... ) and a procedure's characteristics
 * (11.60), which may come in any order. */
static void procedure_signature(parser_t *p, function_def_t *def)
{
    size_t i;
    int mode;
    def->procedure = 1;
    expect(p, TK_LPAREN);
    while (p->status == DB_OK && p->token != TK_RPAREN) {
        if (def->count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many procedure parameters"); return; }
        mode = 1;
        if (take_keyword(p, "inout")) mode = 3;
        else if (take_keyword(p, "out")) mode = 2;
        else take_keyword(p, "in");
        def->names[def->count] = identifier(p);
        if (p->status != DB_OK) return;
        for (i = 0; i < def->count; i++)
            if (!strcmp(def->names[i], def->names[def->count])) {
                parse_fail(p, DB_CONSTRAINT, "duplicate procedure parameter name"); return;
            }
        column_type(p, &def->types[def->count]);
        def->types[def->count].name = def->names[def->count];
        def->modes[def->count] = mode;
        def->count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    while (p->status == DB_OK) {
        if (take_keyword(p, "language")) expect_keyword(p, "sql");
        else if (take_keyword(p, "deterministic")) def->deterministic = 1;
        else if (take_keyword(p, "not")) { expect_keyword(p, "deterministic"); def->deterministic = 0; }
        else if (take_keyword(p, "contains")) { expect_keyword(p, "sql"); def->access = "CONTAINS SQL"; }
        else if (take_keyword(p, "no")) { expect_keyword(p, "sql"); def->access = "NO SQL"; }
        else if (take_keyword(p, "reads")) {
            expect_keyword(p, "sql"); expect_keyword(p, "data");
            def->access = "READS SQL DATA";
        } else if (take_keyword(p, "modifies")) {
            expect_keyword(p, "sql"); expect_keyword(p, "data");
            def->access = "MODIFIES SQL DATA";
        } else if (take_keyword(p, "specific")) identifier(p);
        else if (take_keyword(p, "parameter")) { expect_keyword(p, "style"); expect_keyword(p, "sql"); }
        else if (take_keyword(p, "dynamic")) {
            expect_keyword(p, "result"); expect_keyword(p, "sets");
            if (p->status == DB_OK && (p->token != TK_NUMBER || p->number > DB_MAX_RESULT_SETS)) {
                parse_fail(p, DB_SYNTAX, "DYNAMIC RESULT SETS takes a count up to 64"); return;
            }
            def->result_sets = (size_t)p->number;
            advance(p);
        } else if (take_keyword(p, "new") || take_keyword(p, "old")) {
            expect_keyword(p, "savepoint"); expect_keyword(p, "level");
        } else break;
    }
    def->body_start = p->start;
}

typedef struct psm_parse {
    parser_t *p;
    db_routine_t *r;
    const db_psm_var_t *scope;
    db_psm_t *labels[64];          /* Enclosing labeled statements, outermost first. */
    size_t label_count;
    db_psm_t *named[256];          /* Cursors and conditions in scope. */
    size_t named_count;
    size_t depth;
} psm_parse_t;

static db_psm_t *psm_statement(psm_parse_t *m);

static db_psm_t *psm_new(psm_parse_t *m, int kind)
{
    db_psm_t *n;
    n = (db_psm_t *)db_arena_alloc(m->r->owner, sizeof(*n));
    if (!n) { m->p->status = db_alloc_error(m->p->stmt->db); return NULL; }
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    n->scope = m->scope;
    n->start = n->end = m->p->start;
    n->chain = m->r->nodes;
    m->r->nodes = n;
    return n;
}

static void *psm_array(psm_parse_t *m, size_t count, size_t size)
{
    void *a;
    a = db_arena_alloc(m->r->owner, (count ? count : 1) * size);
    if (!a) m->p->status = db_alloc_error(m->p->stmt->db);
    return a;
}

static db_psm_var_t *psm_lookup(const db_psm_var_t *scope, const char *qualifier, const char *name)
{
    for (; scope; scope = scope->outer)
        if (!scope->loop && !strcmp(scope->name, name) && (!qualifier || !strcmp(scope->label, qualifier)))
            return (db_psm_var_t *)scope;
    return NULL;
}

/* A variable named as a target: name, or label.name. */
static db_psm_var_t *psm_target(psm_parse_t *m)
{
    parser_t *p;
    char first[64], second[64];
    db_psm_var_t *v;
    size_t at;
    p = m->p;
    at = p->start;
    copy_identifier(p, first);
    if (p->status != DB_OK) return NULL;
    second[0] = '\0';
    if (p->token == TK_DOT) {
        advance(p);
        copy_identifier(p, second);
        if (p->status != DB_OK) return NULL;
    }
    v = second[0] ? psm_lookup(m->scope, first, second) : psm_lookup(m->scope, NULL, first);
    if (!v) { p->status = db_fail(p->stmt->db, DB_NOT_FOUND, at, "unknown variable"); return NULL; }
    return v;
}

static size_t psm_targets(psm_parse_t *m, db_psm_t *n)
{
    db_psm_var_t *found[DB_MAX_COLUMNS];
    size_t count;
    count = 0;
    do {
        if (count == DB_MAX_COLUMNS) { parse_fail(m->p, DB_LIMIT, "too many targets"); return 0; }
        found[count] = psm_target(m);
        if (!found[count]) return 0;
        count++;
        if (m->p->token != TK_COMMA) break;
        advance(m->p);
    } while (m->p->status == DB_OK);
    n->targets = (db_psm_var_t **)psm_array(m, count, sizeof(*n->targets));
    if (!n->targets) return 0;
    memcpy(n->targets, found, count * sizeof(*found));
    n->target_count = count;
    return count;
}

static db_psm_t *psm_named(psm_parse_t *m, int kind, const char *name)
{
    size_t i;
    for (i = m->named_count; i-- > 0;)
        if (m->named[i]->kind == kind && !strcmp(m->named[i]->label, name)) return m->named[i];
    return NULL;
}

static void psm_name(psm_parse_t *m, db_psm_t *n)
{
    if (m->named_count == sizeof(m->named) / sizeof(*m->named)) {
        parse_fail(m->p, DB_LIMIT, "too many declarations"); return;
    }
    m->named[m->named_count++] = n;
}

/* Skip an expression up to one of the words at depth zero (CASE ... END
 * and parentheses nest); the span's end. */
static size_t psm_until(parser_t *p, const char *word, const char *other)
{
    size_t parens, cases;
    parens = cases = 0;
    while (p->status == DB_OK && p->token != TK_END) {
        if (p->token == TK_LPAREN) parens++;
        else if (p->token == TK_RPAREN) {
            if (!parens) break;
            parens--;
        } else if (!parens && p->token == TK_SEMI) break;
        else if (!parens && !cases && (keyword(p, word) || (other && keyword(p, other)))) break;
        else if (keyword(p, "case")) cases++;
        else if (keyword(p, "end") && cases) cases--;
        advance(p);
    }
    return p->start;
}

static int psm_list_end(const parser_t *p)
{
    return p->token == TK_END || keyword(p, "end") || keyword(p, "else") || keyword(p, "elseif") ||
           keyword(p, "when") || keyword(p, "until");
}

/* Statements, each ended by ';' (optional before END and its kin). */
static db_psm_t *psm_list(psm_parse_t *m)
{
    db_psm_t *head, **tail, *s;
    parser_t *p;
    p = m->p;
    head = NULL;
    tail = &head;
    while (p->status == DB_OK && !psm_list_end(p)) {
        s = psm_statement(m);
        if (!s) return NULL;
        *tail = s;
        tail = &s->next;
        if (p->status == DB_OK && p->token == TK_SEMI) advance(p);
        else if (p->status == DB_OK && !psm_list_end(p)) { parse_fail(p, DB_SYNTAX, "expected ;"); return NULL; }
    }
    if (p->status == DB_OK && p->token == TK_END) { parse_fail(p, DB_SYNTAX, "expected END"); return NULL; }
    return head;
}

/* END word [label]: the label, if any, repeats the beginning one. */
static void psm_end(psm_parse_t *m, const char *word, const db_psm_t *n)
{
    parser_t *p;
    char label[64];
    p = m->p;
    expect_keyword(p, "end");
    if (word) expect_keyword(p, word);
    if (p->status != DB_OK || p->token != TK_NAME || psm_list_end(p)) return;
    copy_identifier(p, label);
    if (p->status == DB_OK && (!n->label[0] || strcmp(label, n->label)))
        parse_fail(p, DB_SYNTAX, "the ending label differs from the beginning one");
}

static int psm_sqlstate(psm_parse_t *m, char *out)
{
    parser_t *p;
    char *text;
    size_t size, i;
    p = m->p;
    take_keyword(p, "value");
    if (p->status == DB_OK && p->token != TK_STRING) { parse_fail(p, DB_SYNTAX, "expected an SQLSTATE string"); return 0; }
    text = string_literal(p, &size);
    if (!text) return 0;
    for (i = 0; i < size; i++)
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'A' && text[i] <= 'Z'))) break;
    if (size != 5 || i != 5 || !strncmp(text, "00", 2)) {
        parse_fail(p, DB_SYNTAX, "invalid SQLSTATE value"); return 0;
    }
    memcpy(out, text, 5);
    out[5] = '\0';
    return 1;
}

/* SIGNAL / RESIGNAL [SQLSTATE 'xxxxx' | condition] [SET MESSAGE_TEXT = value] */
static void psm_signal(psm_parse_t *m, db_psm_t *n)
{
    parser_t *p;
    char name[64];
    p = m->p;
    if (take_keyword(p, "sqlstate")) psm_sqlstate(m, n->sqlstate);
    else if (p->token == TK_NAME && !keyword(p, "set")) {
        copy_identifier(p, name);
        if (p->status != DB_OK) return;
        n->target = psm_named(m, PSM_CONDITION, name);
        if (!n->target) { parse_fail(p, DB_NOT_FOUND, "unknown condition"); return; }
        strcpy(n->sqlstate, n->target->sqlstate[0] ? n->target->sqlstate : "45000");
    } else if (n->kind == PSM_SIGNAL) { parse_fail(p, DB_SYNTAX, "SIGNAL needs an SQLSTATE or a condition"); return; }
    if (p->status == DB_OK && take_keyword(p, "set")) {
        expect_keyword(p, "message_text");
        expect(p, TK_EQ);
        n->start = p->start;
        n->end = scan_span(p, 0, 1);
        if (p->status == DB_OK && n->end == n->start) parse_fail(p, DB_SYNTAX, "expected a message");
    }
}

static int psm_loop_kind(int kind)
{
    return kind == PSM_LOOP || kind == PSM_WHILE || kind == PSM_REPEAT || kind == PSM_FOR;
}

static void psm_label_push(psm_parse_t *m, db_psm_t *n)
{
    if (m->label_count == sizeof(m->labels) / sizeof(*m->labels)) {
        parse_fail(m->p, DB_LIMIT, "statements nest too deeply"); return;
    }
    m->labels[m->label_count++] = n;
}

/* Branches of IF and CASE: a condition span and statements each. */
static void psm_branch(psm_parse_t *m, db_psm_t *n, size_t *spans, db_psm_t **bodies, size_t start, size_t end)
{
    if (n->branch_count == DB_MAX_COLUMNS) { parse_fail(m->p, DB_LIMIT, "too many branches"); return; }
    spans[2 * n->branch_count] = start;
    spans[2 * n->branch_count + 1] = end;
    bodies[n->branch_count] = psm_list(m);
    n->branch_count++;
}

static void psm_branches(psm_parse_t *m, db_psm_t *n, size_t *spans, db_psm_t **bodies)
{
    n->spans = (size_t *)psm_array(m, 2 * n->branch_count, sizeof(size_t));
    n->branches = (db_psm_t **)psm_array(m, n->branch_count + 1, sizeof(db_psm_t *));
    if (!n->spans || !n->branches) return;
    memcpy(n->spans, spans, 2 * n->branch_count * sizeof(size_t));
    memcpy(n->branches, bodies, (n->branch_count + 1) * sizeof(db_psm_t *));
}

static void psm_if(psm_parse_t *m, db_psm_t *n)
{
    parser_t *p;
    size_t spans[2 * DB_MAX_COLUMNS], start, end;
    db_psm_t *bodies[DB_MAX_COLUMNS + 1];
    p = m->p;
    bodies[0] = NULL;
    do {
        start = p->start;
        end = psm_until(p, "then", NULL);
        if (p->status == DB_OK && end == start) { parse_fail(p, DB_SYNTAX, "expected a condition"); return; }
        expect_keyword(p, "then");
        if (p->status != DB_OK) return;
        psm_branch(m, n, spans, bodies, start, end);
    } while (p->status == DB_OK && take_keyword(p, "elseif"));
    bodies[n->branch_count] = NULL;
    if (p->status == DB_OK && take_keyword(p, "else")) {
        n->has_else = 1;
        bodies[n->branch_count] = psm_list(m);
    }
    psm_end(m, "if", n);
    psm_branches(m, n, spans, bodies);
}

/* CASE [operand] WHEN ... THEN ... [ELSE ...] END CASE: start/end hold
 * the operand of a simple CASE. */
static void psm_case(psm_parse_t *m, db_psm_t *n)
{
    parser_t *p;
    size_t spans[2 * DB_MAX_COLUMNS], start, end;
    db_psm_t *bodies[DB_MAX_COLUMNS + 1];
    p = m->p;
    if (!keyword(p, "when")) {
        n->flag = 1;
        n->start = p->start;
        n->end = psm_until(p, "when", NULL);
    }
    if (p->status == DB_OK && !keyword(p, "when")) { parse_fail(p, DB_SYNTAX, "expected WHEN"); return; }
    while (p->status == DB_OK && take_keyword(p, "when")) {
        start = p->start;
        end = psm_until(p, "then", NULL);
        if (p->status == DB_OK && end == start) { parse_fail(p, DB_SYNTAX, "expected a condition"); return; }
        expect_keyword(p, "then");
        if (p->status != DB_OK) return;
        psm_branch(m, n, spans, bodies, start, end);
    }
    bodies[n->branch_count] = NULL;
    if (p->status == DB_OK && take_keyword(p, "else")) {
        n->has_else = 1;
        bodies[n->branch_count] = psm_list(m);
    }
    psm_end(m, "case", n);
    psm_branches(m, n, spans, bodies);
}

/* DECLARE ... in a block: variables, conditions, cursors and handlers. */
static db_psm_t *psm_declare(psm_parse_t *m, db_psm_t *block)
{
    parser_t *p, look;
    db_psm_t *n;
    db_psm_var_t *v;
    char *names[DB_MAX_COLUMNS];
    db_column_t type;
    size_t count, i;
    const db_psm_var_t *w;
    p = m->p;
    if (keyword(p, "continue") || keyword(p, "exit") || keyword(p, "undo")) {
        char *values[64];
        n = psm_new(m, PSM_HANDLER);
        if (!n) return NULL;
        n->flag = keyword(p, "continue") ? 1 : keyword(p, "exit") ? 2 : 3;
        if (n->flag == 3 && !block->atomic) { parse_fail(p, DB_SYNTAX, "an UNDO handler needs a BEGIN ATOMIC block"); return NULL; }
        advance(p);
        expect_keyword(p, "handler");
        expect_keyword(p, "for");
        count = 0;
        do {
            char *value;
            if (count == 64) { parse_fail(p, DB_LIMIT, "too many conditions"); return NULL; }
            value = (char *)psm_array(m, 72, 1);
            if (!value) return NULL;
            if (take_keyword(p, "sqlexception")) strcpy(value, "E");
            else if (take_keyword(p, "sqlwarning")) strcpy(value, "W");
            else if (take_keyword(p, "not")) { expect_keyword(p, "found"); strcpy(value, "N"); }
            else if (take_keyword(p, "sqlstate")) psm_sqlstate(m, value);
            else {
                char name[64];
                db_psm_t *c;
                copy_identifier(p, name);
                if (p->status != DB_OK) return NULL;
                c = psm_named(m, PSM_CONDITION, name);
                if (!c) { parse_fail(p, DB_NOT_FOUND, "unknown condition"); return NULL; }
                /* A condition without an SQLSTATE is matched by its name. */
                value[0] = ':';
                strcpy(value + 1, name);
                if (c->sqlstate[0]) strcpy(value, c->sqlstate);
            }
            if (p->status != DB_OK) return NULL;
            values[count++] = value;
            if (p->token != TK_COMMA) break;
            advance(p);
        } while (p->status == DB_OK);
        n->conditions = (char **)psm_array(m, count, sizeof(char *));
        if (!n->conditions) return NULL;
        memcpy(n->conditions, values, count * sizeof(char *));
        n->condition_count = count;
        m->depth++;
        n->body = psm_statement(m);
        m->depth--;
        return n->body ? n : NULL;
    }
    look = *p;
    advance(&look);
    if (look.token == TK_NAME && keyword(&look, "condition")) {
        n = psm_new(m, PSM_CONDITION);
        if (!n) return NULL;
        copy_identifier(p, n->label);
        advance(p);
        if (take_keyword(p, "for")) {
            expect_keyword(p, "sqlstate");
            psm_sqlstate(m, n->sqlstate);
        }
        if (p->status == DB_OK && psm_named(m, PSM_CONDITION, n->label) &&
            psm_named(m, PSM_CONDITION, n->label)->flag == (int)m->depth + 1)
            parse_fail(p, DB_CONSTRAINT, "duplicate condition name");
        n->flag = (int)m->depth + 1;
        if (p->status == DB_OK) psm_name(m, n);
        return n;
    }
    if (look.token == TK_NAME && (keyword(&look, "cursor") || keyword(&look, "insensitive") ||
        keyword(&look, "sensitive") || keyword(&look, "asensitive") || keyword(&look, "scroll") ||
        keyword(&look, "no"))) {
        n = psm_new(m, PSM_CURSOR);
        if (!n) return NULL;
        copy_identifier(p, n->label);
        while (p->status == DB_OK && !keyword(p, "cursor")) {
            if (!take_keyword(p, "insensitive") && !take_keyword(p, "sensitive") && !take_keyword(p, "asensitive") &&
                !take_keyword(p, "scroll")) {
                expect_keyword(p, "no");
                expect_keyword(p, "scroll");
            }
        }
        expect_keyword(p, "cursor");
        while (p->status == DB_OK && (keyword(p, "with") || keyword(p, "without"))) {
            int with;
            with = keyword(p, "with");
            advance(p);
            if (take_keyword(p, "hold")) continue;
            expect_keyword(p, "return");
            /* WITH RETURN [TO CALLER | TO CLIENT]: a result set of the
             * procedure when it is open as the procedure ends (T471). */
            n->with_return = with;
            if (with && take_keyword(p, "to") && !take_keyword(p, "caller")) expect_keyword(p, "client");
        }
        expect_keyword(p, "for");
        if (p->status != DB_OK) return NULL;
        if (!starts_query(p) && !keyword(p, "values") && p->token != TK_LPAREN) {
            parse_fail(p, DB_SYNTAX, "a cursor needs a query"); return NULL;
        }
        n->start = p->start;
        n->end = scan_span(p, 0, 1);
        n->cursor_slot = m->r->cursors++;
        psm_name(m, n);
        return n;
    }
    /* DECLARE name [, name ...] type [DEFAULT value] */
    n = psm_new(m, PSM_VARIABLE);
    if (!n) return NULL;
    count = 0;
    do {
        if (count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many variables"); return NULL; }
        names[count] = identifier(p);
        if (p->status != DB_OK) return NULL;
        for (i = 0; i < count; i++)
            if (!strcmp(names[i], names[count])) { parse_fail(p, DB_CONSTRAINT, "duplicate variable name"); return NULL; }
        for (w = m->scope; w && w != block->scope; w = w->outer)
            if (!w->loop && !strcmp(w->name, names[count])) {
                parse_fail(p, DB_CONSTRAINT, "duplicate variable name"); return NULL;
            }
        if (strlen(names[count]) > 63) { parse_fail(p, DB_LIMIT, "identifier too long"); return NULL; }
        count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    memset(&type, 0, sizeof(type));
    column_type(p, &type);
    if (p->status != DB_OK) return NULL;
    if (take_keyword(p, "default")) {
        n->start = p->start;
        n->end = scan_span(p, 0, 1);
        if (p->status == DB_OK && n->end == n->start) { parse_fail(p, DB_SYNTAX, "expected a default value"); return NULL; }
    }
    n->targets = (db_psm_var_t **)psm_array(m, count, sizeof(*n->targets));
    if (!n->targets) return NULL;
    for (i = 0; i < count; i++) {
        v = (db_psm_var_t *)psm_array(m, 1, sizeof(*v));
        if (!v) return NULL;
        strcpy(v->name, names[i]);
        strcpy(v->label, block->label);
        v->type = type;
        v->type.name = v->name;
        v->slot = m->r->slots++;
        v->outer = m->scope;
        m->scope = v;
        n->targets[i] = v;
    }
    n->target_count = count;
    return n;
}

/* [label:] BEGIN [[NOT] ATOMIC] declarations statements END [label] */
static void psm_block(psm_parse_t *m, db_psm_t *n)
{
    parser_t *p;
    const db_psm_var_t *scope;
    size_t named;
    db_psm_t **tail, *d;
    p = m->p;
    if (take_keyword(p, "not")) expect_keyword(p, "atomic");
    else if (take_keyword(p, "atomic")) n->atomic = 1;
    scope = m->scope;
    named = m->named_count;
    tail = &n->body;
    m->depth++;
    while (p->status == DB_OK && take_keyword(p, "declare")) {
        d = psm_declare(m, n);
        if (!d) break;
        *tail = d;
        tail = &d->next;
        if (p->status == DB_OK && p->token == TK_SEMI) advance(p);
        else if (p->status == DB_OK) parse_fail(p, DB_SYNTAX, "expected ;");
    }
    if (p->status == DB_OK) *tail = psm_list(m);
    m->depth--;
    psm_end(m, NULL, n);
    m->scope = scope;
    m->named_count = named;
}

/* CALL name (arguments): its text runs as SQL in the routine's scope; an
 * argument that is a variable may also receive an OUT value. */
static void psm_call(psm_parse_t *m, db_psm_t *n)
{
    parser_t *p, look;
    db_psm_var_t *found[DB_MAX_COLUMNS];
    size_t count, start, end;
    p = m->p;
    relation_name(p, NULL);
    expect(p, TK_LPAREN);
    count = 0;
    while (p->status == DB_OK && p->token != TK_RPAREN) {
        if (count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many arguments"); return; }
        start = p->start;
        look = *p;
        found[count] = NULL;
        if (look.token == TK_NAME) {
            psm_parse_t probe;
            probe = *m;
            probe.p = &look;
            found[count] = psm_target(&probe);
            if (look.status != DB_OK || (look.token != TK_COMMA && look.token != TK_RPAREN)) found[count] = NULL;
            db_clear_error(p->stmt->db);
        }
        end = scan_span(p, 1, 0);
        if (p->status == DB_OK && end == start) { parse_fail(p, DB_SYNTAX, "expected an argument"); return; }
        count++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    n->end = p->start;
    n->targets = (db_psm_var_t **)psm_array(m, count, sizeof(*n->targets));
    if (!n->targets) return;
    memcpy(n->targets, found, count * sizeof(*found));
    n->target_count = count;
}

/* GET [CURRENT | STACKED] DIAGNOSTICS [CONDITION n] target = item, ... */
static void psm_diagnostics(psm_parse_t *m, db_psm_t *n)
{
    static const char *const items[] = {"row_count", "number", "returned_sqlstate", "message_text",
                                        "message_length", "class_origin", "subclass_origin", "condition_number"};
    parser_t *p;
    db_psm_var_t *found[DB_MAX_COLUMNS];
    int codes[DB_MAX_COLUMNS];
    size_t count, i;
    p = m->p;
    if (take_keyword(p, "stacked")) n->flag = 1;
    else take_keyword(p, "current");
    expect_keyword(p, "diagnostics");
    if (p->status == DB_OK && take_keyword(p, "condition")) {
        if (p->token != TK_NUMBER) { parse_fail(p, DB_SYNTAX, "expected a condition number"); return; }
        n->number = (size_t)p->number;
        advance(p);
        if (!n->number) n->number = DB_NONE;
    }
    count = 0;
    do {
        if (count == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many items"); return; }
        found[count] = psm_target(m);
        if (!found[count]) return;
        expect(p, TK_EQ);
        if (p->status != DB_OK) return;
        for (i = 0; i < sizeof(items) / sizeof(*items); i++) if (keyword(p, items[i])) break;
        if (i == sizeof(items) / sizeof(*items) || (n->number ? i < 2 : i >= 2)) {
            parse_fail(p, DB_SYNTAX, n->number ? "unsupported condition information item" :
                       "unsupported statement information item");
            return;
        }
        codes[count++] = (int)i;
        advance(p);
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    n->targets = (db_psm_var_t **)psm_array(m, count, sizeof(*n->targets));
    n->items = (int *)psm_array(m, count, sizeof(int));
    if (!n->targets || !n->items) return;
    memcpy(n->targets, found, count * sizeof(*found));
    memcpy(n->items, codes, count * sizeof(int));
    n->target_count = count;
}

/* SELECT ... INTO targets FROM ...: the query without INTO runs. */
static void psm_select_into(psm_parse_t *m, db_psm_t *n)
{
    parser_t *p;
    size_t parens, cases;
    p = m->p;
    n->start = p->start;
    parens = cases = 0;
    while (p->status == DB_OK && p->token != TK_END && !(p->token == TK_SEMI && !parens)) {
        if (p->token == TK_LPAREN) parens++;
        else if (p->token == TK_RPAREN && parens) parens--;
        else if (!parens && !cases && keyword(p, "into")) break;
        else if (!parens && !cases && keyword(p, "end")) break;
        else if (keyword(p, "case")) cases++;
        else if (keyword(p, "end") && cases) cases--;
        advance(p);
    }
    if (p->status != DB_OK) return;
    if (!keyword(p, "into")) { parse_fail(p, DB_SYNTAX, "a query in a routine needs INTO or a cursor"); return; }
    n->end = p->start;
    advance(p);
    if (!psm_targets(m, n)) return;
    n->start2 = p->start;
    n->end2 = scan_span(p, 0, 1);
}

static db_psm_t *psm_statement(psm_parse_t *m)
{
    parser_t *p, look;
    db_psm_t *n;
    char label[64];
    const db_psm_var_t *scope;
    p = m->p;
    label[0] = '\0';
    if (m->depth > 48) { parse_fail(p, DB_LIMIT, "statements nest too deeply"); return NULL; }
    if (p->token == TK_NAME) {
        look = *p;
        advance(&look);
        if (look.token == TK_COLON) {
            copy_identifier(p, label);
            advance(p);
            if (p->status != DB_OK) return NULL;
            if (!keyword(p, "begin") && !keyword(p, "loop") && !keyword(p, "while") && !keyword(p, "repeat") &&
                !keyword(p, "for")) {
                parse_fail(p, DB_SYNTAX, "a label names BEGIN, LOOP, WHILE, REPEAT or FOR"); return NULL;
            }
        }
    }
    n = psm_new(m, PSM_SQL);
    if (!n) return NULL;
    strcpy(n->label, label);
    if (label[0]) {
        size_t i;
        for (i = 0; i < m->label_count; i++)
            if (m->labels[i]->label[0] && !strcmp(m->labels[i]->label, label)) {
                parse_fail(p, DB_CONSTRAINT, "duplicate label"); return NULL;
            }
    }
    if (take_keyword(p, "begin")) {
        n->kind = PSM_BLOCK;
        psm_label_push(m, n);
        psm_block(m, n);
        m->label_count--;
    } else if (take_keyword(p, "if")) {
        n->kind = PSM_IF;
        m->depth++;
        psm_if(m, n);
        m->depth--;
    } else if (take_keyword(p, "case")) {
        n->kind = PSM_CASE;
        m->depth++;
        psm_case(m, n);
        m->depth--;
    } else if (take_keyword(p, "loop")) {
        n->kind = PSM_LOOP;
        psm_label_push(m, n);
        m->depth++;
        n->body = psm_list(m);
        m->depth--;
        m->label_count--;
        psm_end(m, "loop", n);
    } else if (take_keyword(p, "while")) {
        n->kind = PSM_WHILE;
        n->start = p->start;
        n->end = psm_until(p, "do", NULL);
        if (p->status == DB_OK && n->end == n->start) { parse_fail(p, DB_SYNTAX, "expected a condition"); return NULL; }
        expect_keyword(p, "do");
        psm_label_push(m, n);
        m->depth++;
        n->body = psm_list(m);
        m->depth--;
        m->label_count--;
        psm_end(m, "while", n);
    } else if (take_keyword(p, "repeat")) {
        n->kind = PSM_REPEAT;
        psm_label_push(m, n);
        m->depth++;
        n->body = psm_list(m);
        m->depth--;
        m->label_count--;
        expect_keyword(p, "until");
        n->start = p->start;
        n->end = psm_until(p, "end", NULL);
        if (p->status == DB_OK && n->end == n->start) { parse_fail(p, DB_SYNTAX, "expected a condition"); return NULL; }
        psm_end(m, "repeat", n);
    } else if (take_keyword(p, "for")) {
        db_psm_var_t *marker;
        n->kind = PSM_FOR;
        marker = (db_psm_var_t *)psm_array(m, 1, sizeof(*marker));
        if (!marker) return NULL;
        look = *p;
        advance(&look);
        if (p->token == TK_NAME && keyword(&look, "as")) {
            copy_identifier(p, marker->label);
            advance(p);
        }
        look = *p;
        advance(&look);
        if (p->token == TK_NAME && !starts_query(p) && (keyword(&look, "cursor") || keyword(&look, "insensitive") ||
            keyword(&look, "sensitive") || keyword(&look, "asensitive") || keyword(&look, "scroll") ||
            keyword(&look, "no"))) {
            advance(p);
            while (p->status == DB_OK && !keyword(p, "cursor")) advance(p);
            expect_keyword(p, "cursor");
            while (p->status == DB_OK && (keyword(p, "with") || keyword(p, "without"))) {
                advance(p);
                if (!take_keyword(p, "hold")) expect_keyword(p, "return");
            }
            expect_keyword(p, "for");
        }
        if (p->status != DB_OK) return NULL;
        if (!starts_query(p) && !keyword(p, "values") && p->token != TK_LPAREN) {
            parse_fail(p, DB_SYNTAX, "FOR needs a query"); return NULL;
        }
        n->start = p->start;
        n->end = psm_until(p, "do", NULL);
        expect_keyword(p, "do");
        if (p->status != DB_OK) return NULL;
        marker->loop = n;
        marker->outer = m->scope;
        scope = m->scope;
        m->scope = marker;
        psm_label_push(m, n);
        m->depth++;
        n->body = psm_list(m);
        m->depth--;
        m->label_count--;
        m->scope = scope;
        n->cursor_slot = m->r->cursors++;
        psm_end(m, "for", n);
    } else if (take_keyword(p, "leave") || take_keyword(p, "iterate")) {
        size_t i;
        n->kind = p->sql[n->start] == 'l' || p->sql[n->start] == 'L' ? PSM_LEAVE : PSM_ITERATE;
        copy_identifier(p, label);
        if (p->status != DB_OK) return NULL;
        for (i = m->label_count; i-- > 0;)
            if (!strcmp(m->labels[i]->label, label)) break;
        if (i == DB_NONE) { parse_fail(p, DB_NOT_FOUND, "unknown label"); return NULL; }
        if (n->kind == PSM_ITERATE && !psm_loop_kind(m->labels[i]->kind)) {
            parse_fail(p, DB_SYNTAX, "ITERATE needs the label of a loop"); return NULL;
        }
        n->target = m->labels[i];
    } else if (take_keyword(p, "signal")) {
        n->kind = PSM_SIGNAL;
        psm_signal(m, n);
    } else if (take_keyword(p, "resignal")) {
        n->kind = PSM_RESIGNAL;
        psm_signal(m, n);
    } else if (take_keyword(p, "get")) {
        n->kind = PSM_DIAGNOSTICS;
        psm_diagnostics(m, n);
    } else if (take_keyword(p, "open") || take_keyword(p, "close")) {
        char name[64];
        n->kind = p->sql[n->start] == 'o' || p->sql[n->start] == 'O' ? PSM_OPEN : PSM_CLOSE;
        copy_identifier(p, name);
        if (p->status != DB_OK) return NULL;
        n->target = psm_named(m, PSM_CURSOR, name);
        if (!n->target) { parse_fail(p, DB_NOT_FOUND, "unknown cursor"); return NULL; }
    } else if (take_keyword(p, "fetch")) {
        char name[64];
        n->kind = PSM_FETCH;
        if (take_keyword(p, "next")) expect_keyword(p, "from");
        else if (keyword(p, "prior") || keyword(p, "first") || keyword(p, "last") || keyword(p, "absolute") ||
                 keyword(p, "relative")) {
            parse_fail(p, DB_SYNTAX, "a routine's cursor fetches NEXT only"); return NULL;
        } else take_keyword(p, "from");
        copy_identifier(p, name);
        if (p->status != DB_OK) return NULL;
        n->target = psm_named(m, PSM_CURSOR, name);
        if (!n->target) { parse_fail(p, DB_NOT_FOUND, "unknown cursor"); return NULL; }
        expect_keyword(p, "into");
        if (p->status == DB_OK) psm_targets(m, n);
    } else if (keyword(p, "set")) {
        look = *p;
        advance(&look);
        if (look.token == TK_LPAREN) {
            /* SET (a, b, ...) = (row) */
            advance(p);
            advance(p);
            n->kind = PSM_SET;
            n->flag = 1;
            if (!psm_targets(m, n)) return NULL;
            expect(p, TK_RPAREN);
            expect(p, TK_EQ);
            if (p->status == DB_OK && p->token != TK_LPAREN) { parse_fail(p, DB_SYNTAX, "expected a row"); return NULL; }
            advance(p);
            n->start = p->start;
            n->end = scan_span(p, 0, 0);
            expect(p, TK_RPAREN);
        } else {
            parser_t after;
            after = look;
            if (after.token == TK_NAME) advance(&after);
            if (after.token == TK_DOT) { advance(&after); if (after.token == TK_NAME) advance(&after); }
            if (look.token == TK_NAME && after.token == TK_EQ) {
                advance(p);
                n->kind = PSM_SET;
                n->targets = (db_psm_var_t **)psm_array(m, 1, sizeof(*n->targets));
                if (!n->targets) return NULL;
                n->targets[0] = psm_target(m);
                if (!n->targets[0]) return NULL;
                n->target_count = 1;
                expect(p, TK_EQ);
                n->start = p->start;
                n->end = scan_span(p, 0, 1);
                if (p->status == DB_OK && n->end == n->start) { parse_fail(p, DB_SYNTAX, "expected a value"); return NULL; }
            } else {
                parse_fail(p, DB_SYNTAX, "SET in a routine assigns to a variable"); return NULL;
            }
        }
    } else if (take_keyword(p, "call")) {
        n->kind = PSM_CALL;
        psm_call(m, n);
    } else if (starts_query(p) || keyword(p, "values") || p->token == TK_LPAREN) {
        n->kind = PSM_SELECT_INTO;
        psm_select_into(m, n);
    } else if (keyword(p, "insert") || keyword(p, "update") || keyword(p, "delete") || keyword(p, "merge") ||
               keyword(p, "truncate")) {
        n->end = scan_span(p, 0, 1);
    } else if (keyword(p, "return")) {
        if (!m->r->function) { parse_fail(p, DB_SYNTAX, "RETURN ends a function; a procedure uses LEAVE"); return NULL; }
        advance(p);
        n->kind = PSM_RETURN;
        n->start = p->start;
        n->end = scan_span(p, 0, 1);
        if (p->status == DB_OK && n->end == n->start) { parse_fail(p, DB_SYNTAX, "expected a value"); return NULL; }
        m->r->returns_count++;
    } else if (keyword(p, "create") || keyword(p, "drop") || keyword(p, "alter") || keyword(p, "grant") ||
               keyword(p, "revoke") || keyword(p, "comment")) {
        /* SQL-schema statements in procedures (T651); a function changes
         * nothing, its schema included. */
        if (m->r->function) {
            parse_fail(p, DB_SYNTAX, "a function cannot contain schema statements"); return NULL;
        }
        n->end = scan_span(p, 0, 1);
        m->r->changes_schema = 1;
    } else if (keyword(p, "execute")) {
        /* EXECUTE IMMEDIATE value: a statement made at run time (T652). */
        advance(p);
        if (!take_keyword(p, "immediate")) {
            parse_fail(p, DB_SYNTAX, "a routine runs dynamic SQL with EXECUTE IMMEDIATE"); return NULL;
        }
        n->kind = PSM_EXECUTE;
        n->start = p->start;
        n->end = scan_span(p, 0, 1);
        if (p->status == DB_OK && n->end == n->start) { parse_fail(p, DB_SYNTAX, "expected a statement"); return NULL; }
    } else if (keyword(p, "commit") || keyword(p, "rollback") || keyword(p, "start") || keyword(p, "savepoint") ||
               keyword(p, "release")) {
        parse_fail(p, DB_SYNTAX, "a routine cannot end or start transactions"); return NULL;
    } else if (keyword(p, "declare")) {
        parse_fail(p, DB_SYNTAX, "declarations come first in BEGIN ... END"); return NULL;
    } else {
        parse_fail(p, DB_SYNTAX, "unsupported statement in a routine"); return NULL;
    }
    return p->status == DB_OK ? n : NULL;
}

/* A stored procedure: "PROCEDURE (parameters) characteristics body". */
db_status_t db_routine_parse(db_t *db, const char *text, int body, db_routine_t *out)
{
    parser_t q;
    psm_parse_t m;
    function_def_t *def;
    db_psm_var_t *v;
    db_status_t status;
    size_t i;
    memset(out, 0, sizeof(*out));
    status = db_statement_new(db, &out->owner);
    if (status != DB_OK) return status;
    def = (function_def_t *)db_arena_alloc(out->owner, sizeof(*def));
    if (!def) { db_finalize(out->owner); out->owner = NULL; return db_alloc_error(db); }
    memset(&q, 0, sizeof(q));
    q.stmt = out->owner;
    q.sql = text;
    q.size = strlen(text);
    out->function = !strncmp(text, "FUNCTION ", 9);
    q.position = out->function ? 9 : 10;
    out->text = text;
    advance(&q);
    if (out->function) {
        function_signature(&q, def);
        out->returns = def->returns;
        /* RETURN value is inlined where it is called: no body here. */
        if (!def->compound) body = 0;
        for (i = 0; i < def->count; i++) def->modes[i] = 1;
    } else procedure_signature(&q, def);
    out->count = def->count;
    out->result_sets = def->result_sets;
    out->access = def->access;
    out->deterministic = def->deterministic;
    for (i = 0; i < def->count; i++) {
        out->names[i] = def->names[i];
        out->types[i] = def->types[i];
        out->modes[i] = def->modes[i];
    }
    memset(&m, 0, sizeof(m));
    m.p = &q;
    m.r = out;
    for (i = 0; q.status == DB_OK && i < def->count; i++) {
        v = (db_psm_var_t *)psm_array(&m, 1, sizeof(*v));
        if (!v) break;
        strcpy(v->name, def->names[i]);
        v->type = def->types[i];
        v->slot = out->slots++;
        v->outer = m.scope;
        m.scope = v;
    }
    out->params = (db_psm_var_t *)m.scope;
    if (q.status == DB_OK && body) {
        if (q.token == TK_END) q.status = db_fail(db, DB_SYNTAX, q.start, "expected a procedure body");
        else out->body = psm_statement(&m);
        if (q.status == DB_OK && q.token == TK_SEMI) advance(&q);
        if (q.status == DB_OK && q.token != TK_END)
            q.status = db_fail(db, DB_SYNTAX, q.start, "a routine body is one statement; use BEGIN ... END");
        if (q.status == DB_OK && out->function && !out->returns_count)
            q.status = db_fail(db, DB_SYNTAX, 0, "a function needs a RETURN statement");
    }
    if (q.status != DB_OK) {
        status = q.status;
        db_finalize(out->owner);
        out->owner = NULL;
        return status;
    }
    return DB_OK;
}

/* Parameters qualified by the procedure's name; set once it is known. */
void db_routine_label(db_routine_t *r, const char *name)
{
    db_psm_var_t *v;
    for (v = r->params; v; v = (db_psm_var_t *)v->outer)
        if (strlen(name) < sizeof(v->label)) strcpy(v->label, name);
}

/* CREATE [OR REPLACE] PROCEDURE name (parameters) characteristics body */
static void create_procedure(parser_t *p)
{
    db_column_t column;
    char *text;
    size_t begin, end, mark;
    db_routine_t *r;
    db_status_t status;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->table_name = object_name(p, 1);
    if (p->status != DB_OK) return;
    begin = p->start;
    end = p->size;
    while (end > begin && (space((unsigned char)p->sql[end - 1]) || p->sql[end - 1] == ';')) end--;
    text = routine_text(p, "PROCEDURE ", begin, end, &mark);
    if (!text) return;
    /* The syntax now; db_procedure_check compiles it when it runs. */
    r = (db_routine_t *)db_alloc(p->stmt->db, sizeof(*r));
    if (!r) { p->status = db_alloc_error(p->stmt->db); return; }
    status = db_routine_parse(p->stmt->db, text, 1, r);
    if (status == DB_OK) db_routine_free(p->stmt->db, r);
    db_free(p->stmt->db, r);
    if (status != DB_OK) {
        p->status = status;
        if (p->stmt->db->error.offset >= 10 + mark) p->stmt->db->error.offset += begin - 10 - mark;
        return;
    }
    while (p->status == DB_OK && p->token != TK_END) advance(p);
    memset(&column, 0, sizeof(column));
    column.name = "procedure";
    column.type = DB_BOOLEAN;
    add_column(p, &column);
    p->stmt->view_text = text;
}

/* The key of a routine's n-th overload (n >= 2) into out[64]: name#n. */
int db_overload_key(const char *name, unsigned n, char *out)
{
    if (strlen(name) + 4 > 63 || n < 2 || n > DB_MAX_OVERLOADS) return 0;
    sprintf(out, "%s#%u", name, n);
    return 1;
}

/* A key's routine name: without an overload's #n. */
size_t db_routine_name_length(const char *key)
{
    size_t n, i;
    n = strlen(key);
    for (i = n; i > 0 && key[i - 1] >= '0' && key[i - 1] <= '9'; i--) {}
    return i > 1 && i < n && key[i - 1] == '#' ? i - 1 : n;
}

/* A module's catalog entry: "MODULE " and the text after its name. */
int db_is_module(const db_table_t *t)
{
    return t->view_text && !strncmp(t->view_text, "MODULE ", 7);
}

/* The ';' that ends one of a module's routines: outside parentheses,
 * BEGIN ... END blocks and CASE ... END; END IF, END LOOP, END WHILE,
 * END REPEAT and END FOR close statements that opened no block. */
static size_t routine_end(parser_t *p)
{
    parser_t look;
    size_t depth, blocks;
    depth = blocks = 0;
    while (p->status == DB_OK && p->token != TK_END) {
        if (p->token == TK_LPAREN) depth++;
        else if (p->token == TK_RPAREN && depth) depth--;
        else if (p->token == TK_NAME && !p->quoted && !depth) {
            if (keyword(p, "begin") || keyword(p, "case")) blocks++;
            else if (keyword(p, "end")) {
                look = *p;
                advance(&look);
                if (keyword(&look, "if") || keyword(&look, "loop") || keyword(&look, "while") ||
                    keyword(&look, "repeat") || keyword(&look, "for")) *p = look;
                else {
                    if (keyword(&look, "case")) *p = look;
                    if (!blocks) break;
                    blocks--;
                }
            }
        } else if (p->token == TK_SEMI && !depth && !blocks) break;
        advance(p);
    }
    return p->start;
}

/* CREATE MODULE name [NAMES ARE charset] [SCHEMA name] [PATH name, ...]
 * {[DECLARE] {PROCEDURE | FUNCTION} ...;}... END MODULE (SQL/PSM P001).
 * Its routines are created with it, in its schema, each marked as the
 * module's; DROP MODULE drops them with it. */
static void create_module(parser_t *p)
{
    db_column_t column;
    char **elements, **grown, *text;
    size_t begin, start, end, count;
    p->stmt->kind = ST_CREATE;
    p->stmt->no_data = 1;
    p->stmt->table_name = object_name(p, 1);
    if (p->status != DB_OK) return;
    if (strstr(p->stmt->table_name, "*/")) { parse_fail(p, DB_SYNTAX, "a module's name cannot contain */"); return; }
    begin = p->start;
    for (;;) {
        if (take_keyword(p, "names")) {
            expect_keyword(p, "are");
            identifier(p);
        } else if (take_keyword(p, "schema")) identifier(p);
        else if (take_keyword(p, "path")) {
            identifier(p);
            while (p->status == DB_OK && p->token == TK_COMMA) {
                advance(p);
                identifier(p);
            }
        } else break;
        if (p->status != DB_OK) return;
    }
    elements = NULL;
    count = 0;
    while (p->status == DB_OK && !keyword(p, "end")) {
        if (p->token == TK_END) { parse_fail(p, DB_SYNTAX, "expected END MODULE"); return; }
        take_keyword(p, "declare");
        if (keyword(p, "local") || keyword(p, "global") || keyword(p, "temporary")) {
            parse_fail(p, DB_SYNTAX, "a module's temporary tables are not supported"); return;
        }
        if (!keyword(p, "procedure") && !keyword(p, "function")) {
            parse_fail(p, DB_SYNTAX, "a module contains procedures and functions"); return;
        }
        start = p->start;
        end = routine_end(p);
        if (p->status != DB_OK) return;
        if (p->token != TK_SEMI) { parse_fail(p, DB_SYNTAX, "a module's routine ends with ;"); return; }
        if (count % 8 == 0) {
            grown = (char **)db_arena_alloc(p->stmt, (count + 8) * sizeof(char *));
            if (!grown) { p->status = db_alloc_error(p->stmt->db); return; }
            if (count) memcpy(grown, elements, count * sizeof(char *));
            elements = grown;
        }
        text = (char *)db_arena_alloc(p->stmt, end - start + 8);
        if (!text) { p->status = db_alloc_error(p->stmt->db); return; }
        memcpy(text, "CREATE ", 7);
        memcpy(text + 7, p->sql + start, end - start);
        text[7 + end - start] = '\0';
        elements[count++] = text;
        advance(p);
    }
    expect_keyword(p, "end");
    expect_keyword(p, "module");
    if (p->status != DB_OK) return;
    if (!count) { parse_fail(p, DB_SYNTAX, "a module needs a procedure or function"); return; }
    end = p->token == TK_END ? p->size : p->start;
    while (end > begin && (space((unsigned char)p->sql[end - 1]) || p->sql[end - 1] == ';')) end--;
    text = (char *)db_arena_alloc(p->stmt, end - begin + 8);
    if (!text) { p->status = db_alloc_error(p->stmt->db); return; }
    memcpy(text, "MODULE ", 7);
    memcpy(text + 7, p->sql + begin, end - begin);
    text[7 + end - begin] = '\0';
    p->stmt->view_text = text;
    p->stmt->schema_elements = elements;
    p->stmt->schema_element_count = count;
    memset(&column, 0, sizeof(column));
    column.name = "module";
    column.type = DB_INTEGER;
    add_column(p, &column);
}

/* Whether the name token is followed by =>: a named argument. */
static int named_argument(const parser_t *p)
{
    size_t at;
    if (p->token != TK_NAME) return 0;
    for (at = p->position; at < p->size && (p->sql[at] == ' ' || p->sql[at] == '\t' || p->sql[at] == '\n' ||
                                             p->sql[at] == '\r'); at++) {}
    return at + 1 < p->size && p->sql[at] == '=' && p->sql[at + 1] == '>';
}

/* CALL name (arguments) (SQL:2023 15.1), positional arguments first,
 * then any named ones (name => value, T521). */
static void call_statement(parser_t *p)
{
    db_stmt_t *s;
    db_table_t **found;
    const char *key;
    db_expr_t *args[DB_MAX_COLUMNS];
    char *names[DB_MAX_COLUMNS];
    size_t n, i;
    s = p->stmt;
    s->kind = ST_CALL;
    s->call_name = relation_name(p, NULL);
    if (p->status != DB_OK) return;
    key = s->call_name;
    found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
    if ((!found || !db_is_procedure(*found)) && s->db->overloads) {
        /* Overloads (T341): CALL picks among them by its arguments. */
        char overload[64];
        unsigned k;
        for (k = 2; k <= DB_MAX_OVERLOADS && db_overload_key(s->call_name, k, overload); k++) {
            key = overload;
            found = (db_table_t **)ds_rh_map_get(&s->db->catalog, &key);
            if (found && db_is_procedure(*found)) break;
        }
    }
    if (!found || !db_is_procedure(*found)) { parse_fail(p, DB_NOT_FOUND, "unknown procedure"); return; }
    depend(p, *found);
    db_require(s, s->call_name, NULL, PRIV_EXECUTE);
    expect(p, TK_LPAREN);
    n = 0;
    while (p->status == DB_OK && p->token != TK_RPAREN) {
        if (n == DB_MAX_COLUMNS) { parse_fail(p, DB_LIMIT, "too many arguments"); return; }
        names[n] = NULL;
        if (named_argument(p)) {
            names[n] = identifier(p);
            if (!names[n]) return;
            for (i = 0; i < n; i++)
                if (names[i] && !strcmp(names[i], names[n])) {
                    parse_fail(p, DB_SYNTAX, "an argument is named twice"); return;
                }
            expect(p, TK_EQ);
            expect(p, TK_GT);
            if (p->status != DB_OK) return;
        } else if (n && names[n - 1]) {
            parse_fail(p, DB_SYNTAX, "a positional argument follows a named one"); return;
        }
        args[n] = expression(p, 0);
        if (!args[n]) return;
        n++;
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    expect(p, TK_RPAREN);
    if (p->status != DB_OK) return;
    s->call_args = (db_expr_t **)db_arena_alloc(s, (n ? n : 1) * sizeof(*s->call_args));
    s->call_arg_names = (char **)db_arena_alloc(s, (n ? n : 1) * sizeof(*s->call_arg_names));
    if (!s->call_args || !s->call_arg_names) { p->status = db_alloc_error(s->db); return; }
    memcpy(s->call_args, args, n * sizeof(*args));
    memcpy(s->call_arg_names, names, n * sizeof(*names));
    s->call_count = n;
}

/* An expression in parentheses after USING or WITH CHECK: its text. */
static char *policy_text(parser_t *p)
{
    size_t start, end;
    expect(p, TK_LPAREN);
    if (p->status != DB_OK) return NULL;
    start = p->start;
    if (!expression(p, 0)) return NULL;
    end = p->start;
    expect(p, TK_RPAREN);
    while (end > start && space((unsigned char)p->sql[end - 1])) end--;
    return p->status == DB_OK ? db_arena_copy(p->stmt, p->sql + start, end - start) : NULL;
}

/* CREATE POLICY name ON table [AS {PERMISSIVE | RESTRICTIVE}] [FOR {ALL |
 * SELECT | INSERT | UPDATE | DELETE}] [TO role, ...] [USING (condition)]
 * [WITH CHECK (condition)]; ALTER POLICY name ON table {RENAME TO name |
 * [TO role, ...] [USING (...)] [WITH CHECK (...)]}; DROP POLICY [IF
 * EXISTS] name ON table (src/policy.c). */
static void policy_statement(parser_t *p, int action)
{
    db_stmt_t *s;
    text_buffer_t roles;
    static const char *const commands[] = {"all", "select", "insert", "update", "delete"};
    int i;
    s = p->stmt;
    s->kind = ST_POLICY;
    s->policy_action = action;
    if (action == 3 && take_keyword(p, "if")) {
        expect_keyword(p, "exists");
        s->if_exists = 1;
    }
    s->policy_name = identifier(p);
    expect_keyword(p, "on");
    s->table_name = relation_name(p, NULL);
    if (p->status != DB_OK) return;
    if (action == 3) {
        if (!take_keyword(p, "cascade")) take_keyword(p, "restrict");
        return;
    }
    if (action == 2 && take_keyword(p, "rename")) {
        expect_keyword(p, "to");
        s->new_name = identifier(p);
        return;
    }
    if (action == 1 && take_keyword(p, "as")) {
        if (take_keyword(p, "restrictive")) s->policy_restrictive = 1;
        else expect_keyword(p, "permissive");
    }
    if (action == 1 && take_keyword(p, "for")) {
        for (i = 0; i < 5 && !keyword(p, commands[i]); i++) {}
        if (i == 5) { parse_fail(p, DB_SYNTAX, "expected ALL, SELECT, INSERT, UPDATE or DELETE"); return; }
        advance(p);
        s->policy_command = i;
    }
    if (take_keyword(p, "to")) {
        memset(&roles, 0, sizeof(roles));
        roles.db = s->db;
        while (p->status == DB_OK) {
            if (roles.size) text_put(&roles, ",");
            if (take_keyword(p, "public")) text_put(&roles, "PUBLIC");
            else if (keyword(p, "current_user") || keyword(p, "session_user") || keyword(p, "current_role")) {
                /* The role the session has now, as PostgreSQL resolves it. */
                const char *who;
                who = keyword(p, "current_role") && s->db->session_role ? s->db->session_role :
                      db_current_user(s->db);
                advance(p);
                text_quoted(&roles, who, '"');
            } else {
                char *name;
                name = identifier(p);
                if (name) text_quoted(&roles, name, '"');
            }
            if (p->token != TK_COMMA) break;
            advance(p);
        }
        if (p->status == DB_OK && (roles.failed || !roles.data)) p->status = db_alloc_error(s->db);
        if (p->status == DB_OK) s->policy_roles = db_arena_copy(s, roles.data, roles.size);
        db_free(roles.db, roles.data);
        if (p->status == DB_OK && !s->policy_roles) p->status = db_alloc_error(s->db);
    }
    if (p->status == DB_OK && take_keyword(p, "using")) s->policy_using = policy_text(p);
    if (p->status == DB_OK && keyword(p, "with")) {
        advance(p);
        expect_keyword(p, "check");
        if (p->status == DB_OK) s->policy_check = policy_text(p);
    }
    if (p->status != DB_OK) return;
    if (action == 1 && s->policy_command == 2 && s->policy_using)
        parse_fail(p, DB_SYNTAX, "only WITH CHECK applies to INSERT policies");
    else if (action == 1 && (s->policy_command == 1 || s->policy_command == 4) && s->policy_check)
        parse_fail(p, DB_SYNTAX, "WITH CHECK does not apply to SELECT or DELETE policies");
}

/* ALTER TABLE t {ENABLE | DISABLE | FORCE | NO FORCE} ROW LEVEL SECURITY. */
static int row_security_follows(const parser_t *p)
{
    parser_t look;
    look = *p;
    if (!keyword(&look, "enable") && !keyword(&look, "disable") && !keyword(&look, "force") &&
        !keyword(&look, "no"))
        return 0;
    if (keyword(&look, "no")) {
        advance(&look);
        if (!keyword(&look, "force")) return 0;
    }
    advance(&look);
    return keyword(&look, "row");
}

static void alter_row_security(parser_t *p)
{
    p->stmt->kind = ST_POLICY;
    p->stmt->policy_action = take_keyword(p, "enable") ? 4 : take_keyword(p, "disable") ? 5 :
                             take_keyword(p, "force") ? 6 : 7;
    if (p->stmt->policy_action == 7) {
        expect_keyword(p, "no");
        expect_keyword(p, "force");
    }
    expect_keyword(p, "row");
    expect_keyword(p, "level");
    expect_keyword(p, "security");
}

/* Whether text, case aside, holds word as a whole word. */
static int has_word(const char *text, size_t size, const char *word)
{
    size_t n, i, j;
    n = strlen(word);
    for (i = 0; i + n <= size; i++) {
        for (j = 0; j < n && lower_ascii((unsigned char)text[i + j]) == word[j]; j++) {}
        if (j == n && (!i || !(name_start((unsigned char)text[i - 1]) || digit((unsigned char)text[i - 1]))) &&
            (i + n == size || !(name_start((unsigned char)text[i + n]) || digit((unsigned char)text[i + n]))))
            return 1;
    }
    return 0;
}

/* SET [SESSION | GLOBAL] name = value [, ...], with MySQL's @variables and
 * @@system variables: session settings, accepted with nothing to change,
 * but for sql_mode (MySQL's strings and quotes, unless NO_BACKSLASH_ESCAPES
 * and ANSI_QUOTES), standard_conforming_strings (PostgreSQL's backslash
 * escapes when off) and foreign_key_checks. A saved @value, or DEFAULT,
 * restores the standard. */
static void session_assignments(parser_t *p)
{
    db_stmt_t *s;
    char *name;
    size_t depth;
    int setting, local, which;
    s = p->stmt;
    s->kind = ST_MAINTENANCE;
    s->cursor_flags = 3;
    while (p->status == DB_OK) {
        setting = 1;
        local = 0;
        if (p->token == TK_AT) {
            /* A user variable: nothing here reads it. */
            advance(p);
            setting = 0;
        } else if (p->token == TK_ATAT) {
            advance(p);
            if ((keyword(p, "session") || keyword(p, "global") || keyword(p, "local") || keyword(p, "persist")) &&
                followed_by(p, TK_DOT, NULL)) {
                advance(p);
                advance(p);
            }
        } else if ((keyword(p, "session") || keyword(p, "global") || keyword(p, "local") || keyword(p, "persist")) &&
                   followed_by(p, TK_NAME, NULL)) {
            local = keyword(p, "local");
            advance(p);
        }
        name = identifier(p);
        if (p->status != DB_OK) return;
        if (p->token == TK_COLON) advance(p);   /* := */
        if (!take_keyword(p, "to")) expect(p, TK_EQ);
        if (p->status != DB_OK) return;
        which = setting ? db_setting_find(name, strlen(name)) : -1;
        if (which >= 0) {
            /* An engine setting (settings.c), for the connection. */
            char *text;
            size_t size;
            long value;
            if (local) s->set_local = 1;
            if (s->set_count == 4) {
                parse_fail(p, DB_LIMIT, "at most four engine settings in one SET");
                return;
            }
            if (take_keyword(p, "default")) value = db_setting_default(which);
            else {
                if (p->token == TK_STRING && !p->binary) text = string_literal(p, &size);
                else if (p->token == TK_NAME && db_setting_is_spec(which) && followed_by(p, TK_LPAREN, NULL)) {
                    /* A structure's spec with its parameters, unquoted:
                     * SET join_map = cuckoo(ways = 3). */
                    size_t begin;
                    int depth;
                    begin = p->start;
                    advance(p);
                    for (depth = 0; p->status == DB_OK && p->token != TK_END; advance(p)) {
                        if (p->token == TK_LPAREN) depth++;
                        else if (p->token == TK_RPAREN && !--depth) break;
                    }
                    if (p->token != TK_RPAREN) {
                        parse_fail(p, DB_SYNTAX, "expected ) after the structure's parameters");
                        return;
                    }
                    text = span_text(p, begin, p->end);
                    size = text ? strlen(text) : 0;
                    advance(p);
                } else if (p->token == TK_NAME || p->token == TK_NUMBER || p->token == TK_WIDE ||
                         p->token == TK_DECIMAL || p->token == TK_FLOAT) {
                    text = token_text(p, &size);
                    advance(p);
                } else if (p->token == TK_MINUS) {
                    /* A negative number: log_min_duration_statement's -1. */
                    char *digits;
                    size_t n;
                    advance(p);
                    if (p->token != TK_NUMBER) {
                        parse_fail(p, DB_RANGE, "invalid value for parameter");
                        return;
                    }
                    digits = token_text(p, &n);
                    if (!digits) return;
                    text = (char *)db_arena_alloc(p->stmt, n + 2);
                    if (!text) {
                        p->status = db_alloc_error(p->stmt->db);
                        return;
                    }
                    text[0] = '-';
                    memcpy(text + 1, digits, n);
                    text[n + 1] = '\0';
                    size = n + 1;
                    advance(p);
                } else {
                    parse_fail(p, DB_SYNTAX, "expected a value for the parameter");
                    return;
                }
                if (!text) return;
                if (!db_setting_parse(which, text, size, &value)) {
                    parse_fail(p, DB_RANGE, "invalid value for parameter");
                    return;
                }
            }
            s->set_which[s->set_count] = which;
            s->set_value[s->set_count++] = value;
            if (p->token != TK_COMMA) return;
            advance(p);
            continue;
        }
        if (setting && !strcmp(name, "sql_mode")) {
            int mode;
            mode = 0;
            if (p->token == TK_STRING && !p->binary) {
                char *text;
                size_t size;
                text = string_literal(p, &size);
                if (!text) return;
                mode = DB_TEXT_MYSQL;
                if (!has_word(text, size, "no_backslash_escapes")) mode |= DB_TEXT_BACKSLASH;
                if (!has_word(text, size, "ansi_quotes") && !has_word(text, size, "ansi")) mode |= DB_TEXT_DQUOTE;
            }
            s->set_text_mode = mode + 1;
        } else if (setting && !strcmp(name, "max_prepared_transactions")) {
            p->status = db_fail_state(p->stmt->db, "55P02", DB_STATE, p->start,
                                      "parameter \"max_prepared_transactions\" cannot be changed without restarting "
                                      "the server (--max-prepared-transactions)");
            return;
        } else if (setting && (!strcmp(name, "buffer_pool_size") || !strcmp(name, "shared_buffers"))) {
            p->status = db_fail_state(p->stmt->db, "55P02", DB_STATE, p->start,
                                      "parameter \"buffer_pool_size\" cannot be changed without restarting "
                                      "the server (--buffer-pool)");
            return;
        } else if (setting && !strcmp(name, "standard_conforming_strings")) {
            int off;
            off = keyword(p, "off") || keyword(p, "false") || (p->token == TK_NUMBER && !p->number);
            if (p->token == TK_STRING && !p->binary) {
                char *text;
                size_t size;
                text = token_text(p, &size);
                off = text && (!strcmp(text, "off") || !strcmp(text, "false") || !strcmp(text, "0"));
            }
            s->set_text_mode = (off ? DB_TEXT_BACKSLASH : 0) + 1;
        } else if (setting && !strcmp(name, "foreign_key_checks")) {
            int off;
            off = keyword(p, "off") || keyword(p, "false") || (p->token == TK_NUMBER && !p->number);
            if (p->token == TK_STRING && !p->binary) {
                char *text;
                size_t size;
                text = token_text(p, &size);
                off = text && (!strcmp(text, "off") || !strcmp(text, "0"));
            }
            s->set_foreign_checks = off ? 2 : 1;
        }
        /* The value, to a comma that starts another assignment. */
        depth = 0;
        while (p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI) {
            if (p->token == TK_LPAREN) depth++;
            else if (p->token == TK_RPAREN && depth) depth--;
            else if (p->token == TK_COMMA && !depth) {
                parser_t look;
                look = *p;
                advance(&look);
                if (look.token == TK_AT || look.token == TK_ATAT ||
                    (look.token == TK_NAME && (followed_by(&look, TK_EQ, NULL) || followed_by(&look, TK_COLON, NULL) ||
                     ((keyword(&look, "session") || keyword(&look, "global")) && followed_by(&look, TK_NAME, NULL)))))
                    break;
            }
            advance(p);
        }
        if (p->token != TK_COMMA) return;
        advance(p);
    }
}

/* LOCK [TABLE] t, ... [IN mode MODE] [NOWAIT] (PostgreSQL), LOCK TABLES t
 * [AS alias] {READ [LOCAL] | [LOW_PRIORITY] WRITE}, ... and UNLOCK TABLES
 * (MySQL). One writer runs at a time, so a transaction already holds
 * every lock it could take: the statement checks its tables and the
 * transaction, and waits for nothing. */
static void lock_statement(parser_t *p)
{
    db_table_t **found;
    const char *key;
    char *name;
    size_t offset;
    int mysql;
    p->stmt->kind = ST_LOCK;
    if (take_keyword(p, "unlock")) {
        expect_keyword(p, "tables");
        p->stmt->lock_any = 1;
        return;
    }
    expect_keyword(p, "lock");
    mysql = take_keyword(p, "tables");
    if (!mysql) take_keyword(p, "table");
    p->stmt->lock_any = mysql;
    while (p->status == DB_OK) {
        take_keyword(p, "only");
        offset = p->start;
        name = relation_name(p, NULL);
        if (p->status != DB_OK) return;
        key = name;
        found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
        if (!found || (*found)->sequence || db_is_function(*found) || db_is_trigger(*found) ||
            db_is_domain(*found) || db_is_assertion(*found) || db_is_schema(*found) || db_is_module(*found)) {
            p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, "unknown table");
            return;
        }
        if (p->token == TK_STAR) advance(p);
        if (mysql) {
            if (take_keyword(p, "as") || (p->token == TK_NAME && !keyword(p, "read") && !keyword(p, "write") &&
                                          !keyword(p, "low_priority")))
                identifier(p);
            if (take_keyword(p, "read")) {
                take_keyword(p, "local");
                db_require(p->stmt, name, NULL, PRIV_SELECT);
            } else {
                take_keyword(p, "low_priority");
                expect_keyword(p, "write");
                db_require(p->stmt, name, NULL, PRIV_UPDATE);
            }
        } else db_require(p->stmt, name, NULL, PRIV_SELECT);
        if (p->token != TK_COMMA) break;
        advance(p);
    }
    if (!mysql && take_keyword(p, "in")) {
        /* ACCESS SHARE | ROW SHARE | ROW EXCLUSIVE | SHARE UPDATE EXCLUSIVE
         * | SHARE | SHARE ROW EXCLUSIVE | EXCLUSIVE | ACCESS EXCLUSIVE. */
        if (take_keyword(p, "access")) {
            if (!take_keyword(p, "share")) expect_keyword(p, "exclusive");
        } else if (take_keyword(p, "row")) {
            if (!take_keyword(p, "share")) expect_keyword(p, "exclusive");
        } else if (take_keyword(p, "share")) {
            if (take_keyword(p, "update") || take_keyword(p, "row")) expect_keyword(p, "exclusive");
        } else expect_keyword(p, "exclusive");
        expect_keyword(p, "mode");
    }
    if (!mysql) take_keyword(p, "nowait");
}

/* CREATE MATERIALIZED VIEW [IF NOT EXISTS] name [(column, ...)] AS query
 * [WITH [NO] DATA], REFRESH MATERIALIZED VIEW [CONCURRENTLY] name [WITH
 * [NO] DATA] and DROP MATERIALIZED VIEW [IF EXISTS] name [CASCADE |
 * RESTRICT]: action 1, 2 and 3. They run as statements of their own. */
static void matview_statement(parser_t *p, int action)
{
    db_stmt_t *s;
    size_t begin, end, depth;
    s = p->stmt;
    s->kind = ST_MATVIEW;
    s->matview_action = action;
    if (action == 1) {
        if (keyword(p, "if")) {
            advance(p);
            expect_keyword(p, "not");
            expect_keyword(p, "exists");
            s->if_not_exists = 1;
        }
        s->table_name = object_name(p, 0);
        if (p->status == DB_OK && p->token == TK_LPAREN) {
            begin = p->start;
            for (depth = 0; p->status == DB_OK && p->token != TK_END; advance(p)) {
                if (p->token == TK_LPAREN) depth++;
                else if (p->token == TK_RPAREN && !--depth) break;
            }
            end = p->end;
            expect(p, TK_RPAREN);
            if (p->status != DB_OK) return;
            s->matview_columns = db_arena_copy(s, p->sql + begin, end - begin);
            if (!s->matview_columns) { p->status = db_alloc_error(s->db); return; }
        }
        expect_keyword(p, "as");
        if (p->status != DB_OK) return;
        /* The query runs to a top-level WITH [NO] DATA. */
        begin = end = p->start;
        for (depth = 0; p->status == DB_OK && p->token != TK_END && p->token != TK_SEMI; advance(p)) {
            if (p->token == TK_LPAREN) depth++;
            else if (p->token == TK_RPAREN && depth) depth--;
            else if (!depth && keyword(p, "with")) {
                parser_t look;
                look = *p;
                advance(&look);
                if (keyword(&look, "data") || keyword(&look, "no")) break;
            }
            end = p->end;
        }
        if (p->status != DB_OK) return;
        if (end == begin) { parse_fail(p, DB_SYNTAX, "expected a query"); return; }
        if (text_has_comment(p->sql + begin, end - begin)) {
            /* A comment would hide the text that follows it once stored. */
            parse_fail(p, DB_SYNTAX, "a materialized view's query cannot contain comments"); return;
        }
        s->cursor_query = db_arena_copy(s, p->sql + begin, end - begin);
        if (!s->cursor_query) { p->status = db_alloc_error(s->db); return; }
    } else if (action == 2) {
        take_keyword(p, "concurrently");
        s->table_name = relation_name(p, NULL);
    } else {
        if (take_keyword(p, "if")) {
            expect_keyword(p, "exists");
            s->if_exists = 1;
        }
        s->table_name = relation_name(p, NULL);
        if (take_keyword(p, "cascade")) s->drop_behavior = DROP_CASCADE;
        else if (take_keyword(p, "restrict")) s->drop_behavior = DROP_RESTRICT;
        return;
    }
    if (p->status == DB_OK && take_keyword(p, "with")) {
        if (take_keyword(p, "no")) s->no_data = 1;
        expect_keyword(p, "data");
    }
}

/* COMMENT ON {TABLE | VIEW | MATERIALIZED VIEW | COLUMN | SCHEMA |
 * SEQUENCE | FUNCTION | PROCEDURE | ROUTINE | TRIGGER | DOMAIN | INDEX}
 * name IS 'text' | NULL. A routine's parameter types and a trigger's ON
 * table may follow its name. */
static void comment_statement(parser_t *p)
{
    db_stmt_t *s;
    int kind;
    s = p->stmt;
    s->kind = ST_COMMENT;
    expect_keyword(p, "on");
    if (take_keyword(p, "table")) kind = DB_COMMENT_TABLE;
    else if (take_keyword(p, "view")) kind = DB_COMMENT_VIEW;
    else if (take_keyword(p, "materialized")) { expect_keyword(p, "view"); kind = DB_COMMENT_MATVIEW; }
    else if (take_keyword(p, "column")) kind = DB_COMMENT_COLUMN;
    else if (take_keyword(p, "schema") || take_keyword(p, "database")) kind = DB_COMMENT_SCHEMA;
    else if (take_keyword(p, "sequence")) kind = DB_COMMENT_SEQUENCE;
    else if (take_keyword(p, "function") || take_keyword(p, "procedure") || take_keyword(p, "routine"))
        kind = DB_COMMENT_ROUTINE;
    else if (take_keyword(p, "trigger")) kind = DB_COMMENT_TRIGGER;
    else if (take_keyword(p, "domain")) kind = DB_COMMENT_DOMAIN;
    else if (take_keyword(p, "index")) kind = DB_COMMENT_INDEX;
    else { parse_fail(p, DB_SYNTAX, "COMMENT ON a table, view, column, schema, sequence, routine, trigger, "
                      "domain or index"); return; }
    s->comment_kind = kind;
    if (kind == DB_COMMENT_COLUMN) {
        /* [schema.]table.column */
        char *parts[3];
        size_t n;
        n = 0;
        parts[n++] = identifier(p);
        while (p->status == DB_OK && p->token == TK_DOT && n < 3) {
            advance(p);
            parts[n++] = identifier(p);
        }
        if (p->status != DB_OK) return;
        if (n < 2) { parse_fail(p, DB_SYNTAX, "COMMENT ON COLUMN names table.column"); return; }
        s->old_column = parts[n - 1];
        if (n == 3) {
            int bare;
            if (!known_schema(p, NULL, parts[0], &bare)) return;
            s->table_name = bare ? parts[1] : schema_key(p, parts[0], strlen(parts[0]), parts[1]);
        } else s->table_name = resolve_name(p, parts[0]);
    } else if (kind == DB_COMMENT_SCHEMA) {
        char *name;
        name = schema_name(p);
        if (p->status != DB_OK) return;
        s->table_name = schema_key(p, name, strlen(name), "");
        if (!s->table_name) return;
        s->table_name[strlen(name) + 1] = '\0';
    } else if (kind == DB_COMMENT_INDEX) {
        int qualified;
        s->constraint_name = qualified_name(p, NULL, &qualified);
        if (s->constraint_name) s->constraint_name = (char *)db_bare_name(s->constraint_name);
    } else {
        s->table_name = relation_name(p, NULL);
        if (p->status == DB_OK && kind == DB_COMMENT_ROUTINE && p->token == TK_LPAREN) {
            size_t depth;
            for (depth = 0; p->status == DB_OK && p->token != TK_END; advance(p)) {
                if (p->token == TK_LPAREN) depth++;
                else if (p->token == TK_RPAREN && !--depth) break;
            }
            expect(p, TK_RPAREN);
        }
        if (p->status == DB_OK && kind == DB_COMMENT_TRIGGER && take_keyword(p, "on")) relation_name(p, NULL);
    }
    expect_keyword(p, "is");
    if (p->status != DB_OK) return;
    if (take_keyword(p, "null")) return;
    if (p->token != TK_STRING || p->binary) { parse_fail(p, DB_SYNTAX, "a comment is a string literal or NULL"); return; }
    s->comment_text = token_text(p, NULL);
    advance(p);
}

/* ---- SHOW and DESCRIBE ------------------------------------------------- */

/* The table or view a SHOW COLUMNS, SHOW INDEXES or DESCRIBE names, as
 * schema and name literals for a query of information_schema. */
static void shown_table(parser_t *p, text_buffer_t *where, const char *alias)
{
    db_table_t **found;
    const char *key;
    char *name, schema[64];
    size_t n;
    size_t offset;
    offset = p->start;
    name = relation_name(p, NULL);
    if (p->status != DB_OK) return;
    if (take_keyword(p, "from") || take_keyword(p, "in")) {
        /* MySQL's SHOW COLUMNS FROM t FROM db. */
        char *qualified, *in;
        in = identifier(p);
        if (p->status != DB_OK) return;
        qualified = (char *)db_arena_alloc(p->stmt, strlen(in) + strlen(db_bare_name(name)) + 2);
        if (!qualified) { p->status = db_alloc_error(p->stmt->db); return; }
        if (!strcmp(in, "public")) strcpy(qualified, db_bare_name(name));
        else sprintf(qualified, "%s.%s", in, db_bare_name(name));
        name = qualified;
    }
    key = name;
    found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
    if (!found || (*found)->sequence || db_is_function(*found) || db_is_trigger(*found) || db_is_domain(*found) ||
        db_is_assertion(*found) || db_is_schema(*found) || db_is_module(*found)) {
        p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, "unknown table");
        return;
    }
    n = db_schema_length(name);
    if (n) memcpy(schema, name, n);
    else { strcpy(schema, "public"); n = 6; }
    schema[n] = '\0';
    text_put(where, alias);
    text_put(where, ".table_schema = ");
    text_quoted(where, schema, '\'');
    text_put(where, " AND ");
    text_put(where, alias);
    text_put(where, ".table_name = ");
    text_quoted(where, db_bare_name(name), '\'');
}

/* [LIKE 'pattern']: one more condition on the named column. */
static void shown_like(parser_t *p, text_buffer_t *where, const char *column)
{
    if (!take_keyword(p, "like")) return;
    if (p->token != TK_STRING) { parse_fail(p, DB_SYNTAX, "LIKE takes a string literal"); return; }
    text_put(where, " AND ");
    text_put(where, column);
    text_put(where, " LIKE ");
    text_add(where, p->sql + p->start, p->end - p->start);
    advance(p);
}

/* SHOW TABLES [FROM | IN schema] [LIKE 'pattern'], SHOW SCHEMAS (or
 * DATABASES), SHOW [FULL] COLUMNS (or FIELDS) FROM t [FROM schema] [LIKE
 * 'pattern'], DESCRIBE t (or DESC t), SHOW INDEXES (or INDEX or KEYS) FROM
 * t [FROM schema], and SHOW search_path, SHOW TRANSACTION ISOLATION LEVEL
 * and SHOW server_version: each is a query of information_schema, read in
 * the statement's place. */
static void show_statement(parser_t *p)
{
    text_buffer_t b, where;
    char *text;
    char report_buffer[32];
    int describe;
    memset(&b, 0, sizeof(b));
    memset(&where, 0, sizeof(where));
    b.db = where.db = p->stmt->db;
    describe = take_keyword(p, "describe") || take_keyword(p, "desc");
    if (!describe) {
        expect_keyword(p, "show");
        take_keyword(p, "full");
    }
    if (describe || take_keyword(p, "columns") || take_keyword(p, "fields")) {
        if (!describe && !take_keyword(p, "from")) expect_keyword(p, "in");
        shown_table(p, &where, "c");
        shown_like(p, &where, "c.column_name");
        text_put(&b, "SELECT c.column_name, c.data_type || CASE WHEN c.character_maximum_length IS NOT NULL "
                     "THEN '(' || CAST(c.character_maximum_length AS VARCHAR(20)) || ')' "
                     "WHEN c.data_type IN ('decimal', 'numeric') THEN '(' || CAST(c.numeric_precision AS VARCHAR(20)) || "
                     "', ' || CAST(c.numeric_scale AS VARCHAR(20)) || ')' ELSE '' END AS column_type, ");
        text_put(&b, "c.is_nullable, c.column_default, CASE k.rank WHEN 1 THEN 'PRIMARY KEY' WHEN 2 THEN 'UNIQUE' "
                     "WHEN 3 THEN 'FOREIGN KEY' END AS key, CASE WHEN c.is_identity = 'YES' THEN 'identity ' || "
                     "LOWER(c.identity_generation) WHEN c.is_generated = 'ALWAYS' THEN 'generated' END AS extra, "
                     "cm.comment ");
        text_put(&b, "FROM information_schema.columns c LEFT JOIN (SELECT u.table_schema, u.table_name, u.column_name, "
                     "MIN(CASE t.constraint_type WHEN 'PRIMARY KEY' THEN 1 WHEN 'UNIQUE' THEN 2 ELSE 3 END) AS rank ");
        text_put(&b, "FROM information_schema.key_column_usage u JOIN information_schema.table_constraints t "
                     "ON t.constraint_schema = u.constraint_schema AND t.constraint_name = u.constraint_name "
                     "GROUP BY u.table_schema, u.table_name, u.column_name) k ");
        text_put(&b, "ON k.table_schema = c.table_schema "
                     "AND k.table_name = c.table_name AND k.column_name = c.column_name "
                     "LEFT JOIN information_schema.comments cm ON cm.object_schema = c.table_schema "
                     "AND cm.object_name = c.table_name AND cm.column_name = c.column_name WHERE ");
        text_add(&b, where.data ? where.data : "", where.size);
        text_put(&b, " ORDER BY c.ordinal_position");
    } else if (take_keyword(p, "tables")) {
        if (take_keyword(p, "from") || take_keyword(p, "in")) {
            char *schema;
            schema = identifier(p);
            if (p->status == DB_OK) {
                text_put(&where, "t.table_schema = ");
                text_quoted(&where, schema, '\'');
            }
        } else text_put(&where, "t.table_schema = CURRENT_SCHEMA");
        shown_like(p, &where, "t.table_name");
        text_put(&b, "SELECT t.table_name, t.table_type, cm.comment FROM information_schema.tables t "
                     "LEFT JOIN information_schema.comments cm ON cm.object_schema = t.table_schema "
                     "AND cm.object_name = t.table_name AND cm.column_name IS NULL "
                     "AND cm.object_type IN ('TABLE', 'VIEW', 'MATERIALIZED VIEW') WHERE ");
        text_add(&b, where.data ? where.data : "", where.size);
        text_put(&b, " ORDER BY t.table_name");
    } else if (take_keyword(p, "schemas") || take_keyword(p, "databases")) {
        text_put(&where, "TRUE");
        shown_like(p, &where, "s.schema_name");
        text_put(&b, "SELECT s.schema_name FROM information_schema.schemata s WHERE ");
        text_add(&b, where.data ? where.data : "", where.size);
        text_put(&b, " ORDER BY s.schema_name");
    } else if (take_keyword(p, "indexes") || take_keyword(p, "index") || take_keyword(p, "keys")) {
        if (!take_keyword(p, "from")) expect_keyword(p, "in");
        shown_table(p, &where, "i");
        text_put(&b, "SELECT i.index_name, i.is_unique, i.column_name, i.ordinal_position "
                     "FROM information_schema.indexes i WHERE ");
        text_add(&b, where.data ? where.data : "", where.size);
        text_put(&b, " ORDER BY i.index_name, i.ordinal_position");
    } else if (take_keyword(p, "create")) {
        /* SHOW CREATE TABLE t | VIEW v (MySQL): the name and its
         * definition as SQL that makes it again. */
        db_table_t **found;
        const char *key;
        char *name;
        size_t offset;
        int view;
        view = keyword(p, "view");
        if (!view) expect_keyword(p, "table");
        else advance(p);
        offset = p->start;
        name = relation_name(p, NULL);
        if (p->status != DB_OK) return;
        if (!view && db_partitions_present(p->stmt->db)) {
            /* A partition: CREATE TABLE ... PARTITION OF, not its view. */
            db_sql_text_t ddl;
            int partition;
            memset(&ddl, 0, sizeof(ddl));
            ddl.db = p->stmt->db;
            partition = 0;
            p->status = db_partition_show(p->stmt->db, name, &ddl, &partition);
            if (p->status == DB_OK && partition) {
                if (ddl.failed) p->status = db_alloc_error(p->stmt->db);
                else {
                    text_put(&b, "SELECT ");
                    text_quoted(&b, db_bare_name(name), '\'');
                    text_put(&b, " AS \"Table\", ");
                    text_quoted(&b, ddl.data, '\'');
                    text_put(&b, " AS \"Create Table\"");
                }
            }
            db_free(ddl.db, ddl.data);
            if (p->status != DB_OK) return;
            if (partition) goto shown;
        }
        key = name;
        found = (db_table_t **)ds_rh_map_get(&p->stmt->db->catalog, &key);
        if (!found || (*found)->sequence || db_is_function(*found) || db_is_trigger(*found) ||
            db_is_domain(*found) || db_is_assertion(*found) || db_is_schema(*found) || db_is_module(*found) ||
            (view != ((*found)->view_text != NULL)) || (*found)->info) {
            p->status = db_fail(p->stmt->db, DB_NOT_FOUND, offset, view ? "unknown view" : "unknown table");
            return;
        }
        db_require(p->stmt, name, NULL, PRIV_SELECT);
        /* The text is the catalog's now: a schema change prepares it again. */
        p->stmt->catalog_text = 1;
        p->stmt->ddl_serial = p->stmt->db->ddl_serial;
        {
            db_sql_text_t ddl;
            memset(&ddl, 0, sizeof(ddl));
            ddl.db = p->stmt->db;
            if (view) {
                db_sql_put(&ddl, "CREATE VIEW ");
                if (db_schema_length(name)) db_sql_qualified(&ddl, name);
                else db_sql_quoted(&ddl, name, '"');
                db_sql_put(&ddl, " AS ");
                db_sql_put(&ddl, (*found)->view_text);
            } else p->status = db_table_ddl(p->stmt->db, name, *found, &ddl);
            if (p->status == DB_OK && ddl.failed) p->status = db_alloc_error(p->stmt->db);
            if (p->status == DB_OK) {
                text_put(&b, view ? "SELECT " : "SELECT ");
                text_quoted(&b, db_bare_name(name), '\'');
                text_put(&b, view ? " AS \"View\", " : " AS \"Table\", ");
                text_quoted(&b, ddl.data, '\'');
                text_put(&b, view ? " AS \"Create View\"" : " AS \"Create Table\"");
            }
            db_free(ddl.db, ddl.data);
            if (p->status != DB_OK) return;
        }
    shown: ;
    } else if (take_keyword(p, "search_path") || take_keyword(p, "schema")) {
        text_put(&b, "SELECT CURRENT_SCHEMA AS search_path");
    } else if (take_keyword(p, "server_version")) {
        text_put(&b, "SELECT '" DB_VERSION "' AS server_version");
    } else if (take_keyword(p, "all")) {
        /* The engine settings, as PostgreSQL's SHOW ALL lists its own. */
        int i;
        text_put(&b, "SELECT name, setting, description FROM (VALUES ");
        for (i = 0; i < DB_SETTING_COUNT; i++) {
            if (i) text_put(&b, ", ");
            text_put(&b, "('");
            text_put(&b, db_setting_name(i));
            text_put(&b, "', current_setting('");
            text_put(&b, db_setting_name(i));
            text_put(&b, "'), ");
            text_quoted(&b, db_setting_description(i), '\'');
            text_put(&b, ")");
        }
        text_put(&b, ") AS settings(name, setting, description) ORDER BY name");
    } else if (p->token == TK_NAME && !p->quoted &&
               db_setting_find(p->sql + p->start, p->end - p->start) >= 0) {
        int which;
        which = db_setting_find(p->sql + p->start, p->end - p->start);
        advance(p);
        text_put(&b, "SELECT current_setting('");
        text_put(&b, db_setting_name(which));
        text_put(&b, "') AS ");
        text_put(&b, db_setting_name(which));
    } else if ((p->token == TK_NAME && !p->quoted &&
                db_setting_report(p->stmt->db, p->sql + p->start, p->end - p->start, report_buffer)) ||
               (keyword(p, "time") && followed_by(p, TK_END, "zone"))) {
        /* PostgreSQL's reports: SHOW server_version_num, TimeZone, ... */
        char name[40];
        size_t n, i;
        if (keyword(p, "time")) {
            advance(p);
            strcpy(name, "timezone");
        } else {
            n = p->end - p->start < sizeof(name) - 1 ? p->end - p->start : sizeof(name) - 1;
            for (i = 0; i < n; i++) name[i] = (char)lower_ascii((unsigned char)p->sql[p->start + i]);
            name[n] = '\0';
        }
        advance(p);
        text_put(&b, "SELECT current_setting('");
        text_put(&b, name);
        text_put(&b, "') AS ");
        text_put(&b, name);
    } else if (take_keyword(p, "transaction")) {
        expect_keyword(p, "isolation");
        expect_keyword(p, "level");
        /* The open transaction's level, else the next one's. */
        text_put(&b, "SELECT current_setting('transaction_isolation') AS transaction_isolation");
    } else parse_fail(p, DB_SYNTAX, "SHOW TABLES, COLUMNS, INDEXES or SCHEMAS expected");
    if (p->status == DB_OK && p->token == TK_SEMI) advance(p);
    if (p->status == DB_OK && p->token != TK_END) parse_fail(p, DB_SYNTAX, "unsupported clause or extra SQL statement");
    if (p->status == DB_OK && (b.failed || where.failed || !b.data)) p->status = db_alloc_error(p->stmt->db);
    text = p->status == DB_OK ? db_arena_copy(p->stmt, b.data, b.size) : NULL;
    db_free(b.db, b.data);
    db_free(where.db, where.data);
    if (p->status == DB_OK && !text) p->status = db_alloc_error(p->stmt->db);
    if (p->status != DB_OK) return;
    /* The query is read in the statement's place. */
    p->sql = text;
    p->size = strlen(text);
    p->position = 0;
    advance(p);
    read_query(p);
}

/* PostgreSQL's OPERATOR(schema.op) syntax, as psql writes its catalog
 * queries: the operator itself, padded with spaces so offsets stay; and
 * pg_catalog.f( of a function, f( (a table function in FROM too). A copy
 * when there is one; sql otherwise. */
static const char *operator_syntax(db_stmt_t *stmt, const char *sql, size_t size)
{
    char *copy;
    size_t i, j, k, op, op_end;
    char quote;
    copy = NULL;
    quote = 0;
    for (i = 0; i + 8 < size; i++) {
        char c;
        c = sql[i];
        if (quote) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '\'' || c == '"') {
            quote = c;
            continue;
        }
        if ((c == 'p' || c == 'P') && i + 11 < size && (!i || !(isalnum((unsigned char)sql[i - 1]) || sql[i - 1] == '_' ||
                                                             sql[i - 1] == '.'))) {
            for (k = 0; k < 11 && tolower((unsigned char)sql[i + k]) == "pg_catalog."[k]; k++) continue;
            if (k == 11) {
                j = i + 11;
                while (j < size && (isalnum((unsigned char)sql[j]) || sql[j] == '_')) j++;
                k = j;
                while (k < size && isspace((unsigned char)sql[k])) k++;
                if (j > i + 11 && k < size && sql[k] == '(') {
                    if (!copy) {
                        copy = (char *)db_arena_alloc(stmt, size + 1);
                        if (!copy) return sql;
                        memcpy(copy, sql, size);
                        copy[size] = '\0';
                    }
                    memset(copy + i, ' ', 11);
                    i = j - 1;
                    continue;
                }
            }
        }
        if ((c != 'o' && c != 'O') || (i && (isalnum((unsigned char)sql[i - 1]) || sql[i - 1] == '_'))) continue;
        for (k = 0; k < 8 && tolower((unsigned char)sql[i + k]) == "operator"[k]; k++) continue;
        if (k < 8) continue;
        j = i + 8;
        while (j < size && isspace((unsigned char)sql[j])) j++;
        if (j >= size || sql[j] != '(') continue;
        j++;
        while (j < size && isspace((unsigned char)sql[j])) j++;
        k = j;
        while (k < size && (isalnum((unsigned char)sql[k]) || sql[k] == '_')) k++;
        if (k < size && sql[k] == '.' && k > j) j = k + 1;
        while (j < size && isspace((unsigned char)sql[j])) j++;
        op = j;
        while (j < size && strchr("+-*/<>=~!@#%^&|`?", sql[j])) j++;
        op_end = j;
        while (j < size && isspace((unsigned char)sql[j])) j++;
        if (op_end == op || j >= size || sql[j] != ')') continue;
        if (!copy) {
            copy = (char *)db_arena_alloc(stmt, size + 1);
            if (!copy) return sql;
            memcpy(copy, sql, size);
            copy[size] = '\0';
        }
        memset(copy + i, ' ', j + 1 - i);
        memcpy(copy + i, sql + op, op_end - op);
        i = j;
    }
    return copy ? copy : sql;
}

/* One public vertex relation and one public edge relation. Qualified
 * spelling is accepted only with schema public; no implicit search path. */
static char *graph_public_name(parser_t *p, int relation)
{
    char *name;
    name = identifier(p);
    if (p->status != DB_OK) return NULL;
    if (p->token == TK_DOT) {
        if (strcmp(name, "public")) {
            parse_fail(p, DB_SYNTAX, "property graphs use only the public schema");
            return NULL;
        }
        advance(p);
        name = identifier(p);
    }
    if (p->status == DB_OK && (name[0] == '.' || (relation && strchr(name, '.'))))
        parse_fail(p, DB_SYNTAX, "invalid property graph object name");
    return name;
}

static char *graph_column(parser_t *p)
{
    char *name;
    expect(p, TK_LPAREN);
    name = identifier(p);
    expect(p, TK_RPAREN);
    return name;
}

static void graph_reference(parser_t *p, char *rel, char *key)
{
    const char *table, *col;
    expect_keyword(p, "references");
    table = graph_public_name(p, 1);
    col = graph_column(p);
    if (p->status == DB_OK) {
        strcpy(rel, table);
        strcpy(key, col);
    }
}

static void graph_label(parser_t *p, char *label, const char *table)
{
    const char *name;
    name = take_keyword(p, "label") ? identifier(p) : table;
    if (p->status == DB_OK) {
        if (name[0] == '.') parse_fail(p, DB_SYNTAX, "invalid property graph label");
        else strcpy(label, name);
    }
}

/* Only simple backing columns, optionally renamed. Expressions and
 * implicit ALL COLUMNS are deliberately not part of this grammar. */
static void graph_properties(parser_t *p, db_graph_properties_t **out)
{
    db_graph_properties_t *fields;
    const char *column, *name;
    if (!take_keyword(p, "properties")) return;
    fields = (db_graph_properties_t *)db_arena_alloc(p->stmt, sizeof(*fields));
    if (!fields) { p->status = db_alloc_error(p->stmt->db); return; }
    fields->count = 0;
    *out = fields;
    expect(p, TK_LPAREN);
    do {
        if (p->status != DB_OK) return;
        if (fields->count == DB_GRAPH_PROPERTY_LIMIT) {
            parse_fail(p, DB_LIMIT, "too many graph properties in one mapping");
            return;
        }
        column = identifier(p);
        name = take_keyword(p, "as") ? identifier(p) : column;
        if (p->status != DB_OK) return;
        strcpy(fields->items[fields->count].column, column);
        strcpy(fields->items[fields->count++].name, name);
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    expect(p, TK_RPAREN);
}

static void graph_vertex_table(parser_t *p, db_graph_vertex_def_t *v)
{
    const char *name;
    name = graph_public_name(p, 1);
    if (p->status == DB_OK) strcpy(v->table, name);
    expect_keyword(p, "key");
    name = graph_column(p);
    if (p->status == DB_OK) strcpy(v->id, name);
    graph_label(p, v->label, v->table);
    graph_properties(p, &v->properties);
}

static void graph_edge_table(parser_t *p, db_graph_edge_def_t *e)
{
    const char *name;
    name = graph_public_name(p, 1);
    if (p->status == DB_OK) strcpy(e->table, name);
    expect_keyword(p, "key");
    name = graph_column(p);
    if (p->status == DB_OK) strcpy(e->id, name);
    expect_keyword(p, "source");
    expect_keyword(p, "key");
    name = graph_column(p);
    if (p->status == DB_OK) strcpy(e->src, name);
    graph_reference(p, e->src_table, e->src_id);
    expect_keyword(p, "destination");
    expect_keyword(p, "key");
    name = graph_column(p);
    if (p->status == DB_OK) strcpy(e->dst, name);
    graph_reference(p, e->dst_table, e->dst_id);
    graph_label(p, e->label, e->table);
    graph_properties(p, &e->properties);
}

/* CREATE [OR REPLACE] CUBE and DROP CUBE: the text after CUBE, read by
 * cube.c, now for its errors and again as it runs. */
static void cube_statement(parser_t *p, int creating, int replace)
{
    db_stmt_t *s;
    size_t begin, end;
    db_status_t status;
    s = p->stmt;
    s->kind = ST_CUBE;
    s->cube_flags = (creating ? 1 : 0) | (replace ? 2 : 0);
    begin = p->start;
    end = p->size;
    while (end > begin && (space((unsigned char)p->sql[end - 1]) || p->sql[end - 1] == ';')) end--;
    s->cube_text = db_arena_copy(s, p->sql + begin, end - begin);
    if (!s->cube_text) {
        p->status = db_alloc_error(s->db);
        return;
    }
    status = db_cube_check(s, begin);
    if (status != DB_OK) {
        p->status = status;
        return;
    }
    while (p->status == DB_OK && p->token != TK_END) advance(p);
}

/* CREATE [SESSION] [CALCULATED] MEMBER, CREATE [SESSION] SET, DROP
 * [SESSION] MEMBER and DROP [SESSION] SET: MDX's session objects, read by
 * mdx.c from the text after CREATE or DROP. */
static void mdx_session_statement(parser_t *p, int creating)
{
    db_stmt_t *s;
    size_t begin, end;
    db_status_t status;
    s = p->stmt;
    s->kind = ST_CUBE;
    s->cube_flags = 4 | (creating ? 1 : 0);
    begin = p->start;
    end = p->size;
    while (end > begin && (space((unsigned char)p->sql[end - 1]) || p->sql[end - 1] == ';')) end--;
    s->cube_text = db_arena_copy(s, p->sql + begin, end - begin);
    if (!s->cube_text) {
        p->status = db_alloc_error(s->db);
        return;
    }
    status = db_cube_check(s, begin);
    if (status != DB_OK) {
        p->status = status;
        return;
    }
    while (p->status == DB_OK && p->token != TK_END) advance(p);
}

static void property_graph_statement(parser_t *p, int creating)
{
    db_graph_spec_t *g;
    p->stmt->kind = ST_PROPERTY_GRAPH;
    expect_keyword(p, "graph");
    p->stmt->table_name = graph_public_name(p, 0);
    if (p->status != DB_OK) return;
    if (!creating) {
        take_keyword(p, "restrict");
        return;
    }
    g = (db_graph_spec_t *)db_arena_alloc(p->stmt, sizeof(*g));
    if (!g) {
        p->status = db_alloc_error(p->stmt->db);
        return;
    }
    memset(g, 0, sizeof(*g));
    p->stmt->graph_definition = g;
    expect_keyword(p, "vertex");
    expect_keyword(p, "tables");
    expect(p, TK_LPAREN);
    do {
        if (p->status != DB_OK) return;
        if (g->vertices == DB_GRAPH_MAPPINGS) {
            parse_fail(p, DB_LIMIT, "too many property graph vertex tables"); return;
        }
        graph_vertex_table(p, &g->vertex[g->vertices++]);
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    expect(p, TK_RPAREN);
    /* EDGE TABLES are optional: a graph of vertices alone. */
    if (p->status != DB_OK || !take_keyword(p, "edge")) return;
    expect_keyword(p, "tables");
    expect(p, TK_LPAREN);
    do {
        if (p->status != DB_OK) return;
        if (g->edges == DB_GRAPH_MAPPINGS) {
            parse_fail(p, DB_LIMIT, "too many property graph edge tables"); return;
        }
        graph_edge_table(p, &g->edge[g->edges++]);
        if (p->token != TK_COMMA) break;
        advance(p);
    } while (p->status == DB_OK);
    expect(p, TK_RPAREN);
}

db_status_t db_parse(db_stmt_t *stmt, const char *sql, size_t size)
{
    parser_t p;
    db_t *db;
    const char *scope;
    unsigned long resolved;
    int scoped;
    if (size > 8 && size < 1000000) sql = operator_syntax(stmt, sql, size);
    db = stmt->db;
    scope = db->scope_schema;
    scoped = db->scope_set;
    resolved = db->resolved_names;
    memset(&p, 0, sizeof(p));
    p.stmt = stmt; p.sql = sql; p.size = size;
    parse_statement(&p);
    if (p.advisory) stmt->advisory_calls = 1;
    if (!scoped && db->resolved_names != resolved) {
        stmt->resolves = 1;
        stmt->resolution_serial = db->resolution_serial;
    }
    db->scope_schema = scope;
    db->scope_set = scoped;
    return p.status;
}

static void parse_statement(parser_t *pp)
{
#define p (*pp)
    db_stmt_t *stmt;
    stmt = pp->stmt;
    advance(&p);
    if (p.status == DB_OK && (p.token == TK_END || (p.token == TK_SEMI && followed_by(&p, TK_END, NULL)))) {
        /* Nothing but comments (or MySQL's executable comments a newer
         * server reads): an empty statement, as PostgreSQL's empty query. */
        stmt->kind = ST_MAINTENANCE;
        stmt->cursor_flags = 3;
        return;
    }
    if (take_keyword(&p, "explain")) {
        int analyze, costs;
        analyze = 0;
        if (p.token == TK_LPAREN) {
            /* PostgreSQL's (option [value], ...): ANALYZE runs the query;
             * COSTS adds each table's engine, rows and cost (analyze.c);
             * VERBOSE, BUFFERS, TIMING, SUMMARY, SETTINGS, WAL and FORMAT
             * TEXT change nothing here. */
            parser_t look;
            look = p;
            advance(&look);
            if (look.token == TK_NAME && !starts_query(&look) && !keyword(&look, "values")) {
                p = look;
                while (p.status == DB_OK) {
                    int on;
                    if (p.token != TK_NAME) { parse_fail(&p, DB_SYNTAX, "expected an EXPLAIN option"); return; }
                    if (keyword(&p, "analyze") || keyword(&p, "analyse")) analyze = 1;
                    else if (keyword(&p, "format")) {
                        advance(&p);
                        if (!keyword(&p, "text")) { parse_fail(&p, DB_SYNTAX, "EXPLAIN gives FORMAT TEXT only"); return; }
                    } else if (!keyword(&p, "verbose") && !keyword(&p, "costs") && !keyword(&p, "buffers") &&
                               !keyword(&p, "timing") && !keyword(&p, "summary") && !keyword(&p, "settings") &&
                               !keyword(&p, "wal") && !keyword(&p, "generic_plan") && !keyword(&p, "memory")) {
                        parse_fail(&p, DB_SYNTAX, "unknown EXPLAIN option"); return;
                    }
                    on = keyword(&p, "analyze") || keyword(&p, "analyse");
                    costs = keyword(&p, "costs");
                    advance(&p);
                    if (costs) stmt->explain_costs = 1;
                    if (keyword(&p, "true") || keyword(&p, "on") || p.token == TK_NUMBER) advance(&p);
                    else if (keyword(&p, "false") || keyword(&p, "off")) {
                        if (on) analyze = 0;
                        if (costs) stmt->explain_costs = 0;
                        advance(&p);
                    }
                    if (p.token != TK_COMMA) break;
                    advance(&p);
                }
                expect(&p, TK_RPAREN);
                if (p.status != DB_OK) return;
            }
        } else if (take_keyword(&p, "analyze") || take_keyword(&p, "analyse")) analyze = 1;
        take_keyword(&p, "verbose");
        if (analyze) p.status = db_prepare_profile(stmt);
        else stmt->explain_only = 1;
        if (p.status != DB_OK) return;
        if (!starts_query(&p) && !keyword(&p, "values") && p.token != TK_LPAREN)
            { p.status = db_fail(stmt->db, DB_SYNTAX, p.start, "EXPLAIN requires a query"); return; }
    }
    if (!stmt->explain_only && starts_query(&p) && outfile_statement(&p)) {}
    else if (starts_query(&p) || keyword(&p,"values") || p.token == TK_LPAREN) {
        p.with_modify = !stmt->explain_only;
        read_query(&p);
        p.with_modify = 0;
    }
    else if (!stmt->explain_only && (keyword(&p, "show") || keyword(&p, "describe") || keyword(&p, "desc")))
        show_statement(&p);
    else if (!stmt->explain_only && take_keyword(&p, "grant")) grant_statement(&p, 0);
    else if (!stmt->explain_only && take_keyword(&p, "revoke")) grant_statement(&p, 1);
    else if (!stmt->explain_only && take_keyword(&p,"truncate")) {
        take_keyword(&p,"table");
        take_keyword(&p,"only");
        stmt->kind = ST_TRUNCATE;
        stmt->table_name = relation_name(&p, NULL);
        if (p.status == DB_OK && p.token == TK_COMMA) {
            /* TRUNCATE a, b, ...: each in turn, all or nothing. */
            char *names[DB_MAX_COLUMNS];
            size_t n;
            n = 0;
            names[n++] = stmt->table_name;
            while (p.status == DB_OK && p.token == TK_COMMA) {
                advance(&p);
                if (n == DB_MAX_COLUMNS) { parse_fail(&p, DB_LIMIT, "too many names"); break; }
                names[n++] = relation_name(&p, NULL);
            }
            stmt->drop_list = p.status == DB_OK ? (char **)db_arena_alloc(stmt, n * sizeof(char *)) : NULL;
            if (p.status == DB_OK && !stmt->drop_list) p.status = db_alloc_error(stmt->db);
            if (p.status == DB_OK) {
                memcpy(stmt->drop_list, names, n * sizeof(char *));
                stmt->drop_list_count = n;
                stmt->kind = ST_DROP_LIST;
                stmt->drop_verb = "TRUNCATE";
            }
            if (take_keyword(&p,"continue")) expect_keyword(&p,"identity");
            else if (take_keyword(&p,"restart")) {
                expect_keyword(&p,"identity");
                stmt->restart_identity = 1;
            }
            if (!take_keyword(&p, "restrict")) take_keyword(&p, "cascade");
        } else
        foreign_refuse(&p, "truncate");
        if (p.status == DB_OK && db_is_partition(stmt->db, stmt->table_name)) {
            /* A partition's rows are its parent's within its bound. */
            stmt->kind = ST_PARTITION;
            stmt->partition_action = DB_PARTITION_TRUNCATE;
        }
        if (p.status == DB_OK) db_require(stmt, stmt->table_name, NULL, PRIV_DELETE);
        if (stmt->kind != ST_DROP_LIST) {
            if (take_keyword(&p,"continue")) expect_keyword(&p,"identity");
            else if (take_keyword(&p,"restart")) {
                expect_keyword(&p,"identity");
                stmt->restart_identity = 1;
            }
            if (!take_keyword(&p, "restrict")) take_keyword(&p, "cascade");
        }
    }
    else if (!stmt->explain_only && (keyword(&p, "drop") || keyword(&p, "create") || keyword(&p, "alter")) &&
             (followed_by(&p, TK_END, "publication") || followed_by(&p, TK_END, "subscription")))
        logical_statement(&p);
    else if (!stmt->explain_only && take_keyword(&p, "drop")) {
        if (take_keyword(&p, "property")) property_graph_statement(&p, 0);
        else if (take_keyword(&p, "cube")) cube_statement(&p, 0, 0);
        else if (keyword(&p, "member") || keyword(&p, "set") || keyword(&p, "session")) mdx_session_statement(&p, 0);
        else if (take_keyword(&p, "policy")) policy_statement(&p, 3);
        else if (keyword(&p, "foreign") && followed_by(&p, TK_END, "data")) {
            advance(&p);
            advance(&p);
            expect_keyword(&p, "wrapper");
            if (p.status == DB_OK) foreign_statement(&p, 2, "WRAPPER");
        } else if (take_keyword(&p, "server")) foreign_statement(&p, 2, "SERVER");
        else if (keyword(&p, "user") && followed_by(&p, TK_END, "mapping")) {
            advance(&p);
            advance(&p);
            foreign_statement(&p, 2, "MAPPING");
        } else if (take_keyword(&p, "extension")) extension_statement(&p, 0);
        else if (take_keyword(&p, "index")) {
            stmt->kind = ST_DROP_INDEX;
            if (take_keyword(&p, "if")) {
                expect_keyword(&p, "exists");
                stmt->if_exists = 1;
            }
            {
                /* Index names belong to the database: a schema is accepted and ignored. */
                int qualified;
                stmt->constraint_name = qualified_name(&p, NULL, &qualified);
                if (stmt->constraint_name) stmt->constraint_name = (char *)db_bare_name(stmt->constraint_name);
            }
            if (take_keyword(&p, "cascade")) parse_fail(&p, DB_SYNTAX, "DROP INDEX ... CASCADE is not supported");
            else take_keyword(&p, "restrict");
        } else if (take_keyword(&p, "schema")) {
            drop_schema(&p);
        } else if (take_keyword(&p, "materialized")) {
            expect_keyword(&p, "view");
            if (p.status == DB_OK) matview_statement(&p, 3);
        } else if (take_keyword(&p, "database")) {
            /* MySQL's DROP DATABASE: the schema and everything in it. */
            drop_schema(&p);
            if (p.status == DB_OK && !stmt->drop_behavior) stmt->drop_behavior = DROP_CASCADE;
        } else if (take_keyword(&p, "module")) {
            /* DROP MODULE name [RESTRICT | CASCADE]: with its routines. */
            stmt->kind = ST_DROP;
            stmt->drop_module = stmt->drop_view = 1;
            if (take_keyword(&p, "if")) {
                expect_keyword(&p, "exists");
                stmt->if_exists = 1;
            }
            stmt->table_name = relation_name(&p, NULL);
            if (take_keyword(&p, "cascade")) stmt->drop_behavior = DROP_CASCADE;
            else if (take_keyword(&p, "restrict")) stmt->drop_behavior = DROP_RESTRICT;
        } else if (take_keyword(&p, "role")) {
            role_statement(&p, 1);
        } else if (take_keyword(&p, "user")) {
            role_statement_as(&p, 1, 1);
        } else if (take_keyword(&p, "collation")) {
            collation_statement(&p, 2);
        } else {
            /* DROP SPECIFIC {FUNCTION | PROCEDURE} key: one overload (T341). */
            stmt->drop_specific = take_keyword(&p, "specific");
            stmt->drop_function = take_keyword(&p, "function");
            if (!stmt->drop_function && take_keyword(&p, "procedure")) stmt->drop_function = stmt->drop_procedure = 1;
            if (stmt->drop_specific && !stmt->drop_function) expect_keyword(&p, "function");
            if (!stmt->drop_function) stmt->drop_trigger = take_keyword(&p, "trigger");
            if (!stmt->drop_function && !stmt->drop_trigger)
                stmt->drop_domain = take_keyword(&p, "domain") || take_keyword(&p, "type");
            if (!stmt->drop_function && !stmt->drop_trigger && !stmt->drop_domain)
                stmt->drop_assertion = take_keyword(&p, "assertion");
            stmt->drop_view = stmt->drop_function || stmt->drop_trigger || stmt->drop_domain ||
                              stmt->drop_assertion || take_keyword(&p, "view");
            if (!stmt->drop_view) stmt->drop_sequence = take_keyword(&p, "sequence");
            if (!stmt->drop_view && !stmt->drop_sequence) {
                stmt->foreign_table = take_keyword(&p, "foreign");
                expect_keyword(&p, "table");
            }
            stmt->kind = ST_DROP;
            if (take_keyword(&p, "if")) {
                expect_keyword(&p, "exists");
                stmt->if_exists = 1;
            }
            stmt->table_name = relation_name(&p, NULL);
            if (p.status == DB_OK && p.token == TK_COMMA && !stmt->drop_function && !stmt->drop_trigger &&
                !stmt->drop_domain && !stmt->drop_assertion) {
                /* DROP TABLE a, b, ...: each in turn, all or nothing. */
                char *names[DB_MAX_COLUMNS];
                size_t n;
                n = 0;
                names[n++] = stmt->table_name;
                while (p.status == DB_OK && p.token == TK_COMMA) {
                    advance(&p);
                    if (n == DB_MAX_COLUMNS) { parse_fail(&p, DB_LIMIT, "too many names"); break; }
                    names[n++] = relation_name(&p, NULL);
                }
                stmt->drop_list = p.status == DB_OK ? (char **)db_arena_alloc(stmt, n * sizeof(char *)) : NULL;
                if (p.status == DB_OK && !stmt->drop_list) p.status = db_alloc_error(stmt->db);
                if (p.status == DB_OK) {
                    memcpy(stmt->drop_list, names, n * sizeof(char *));
                    stmt->drop_list_count = n;
                    stmt->kind = ST_DROP_LIST;
                    stmt->drop_verb = stmt->foreign_table ? "FOREIGN TABLE" : stmt->drop_view ? "VIEW" :
                                      stmt->drop_sequence ? "SEQUENCE" : "TABLE";
                }
            } else if (p.status == DB_OK && !stmt->drop_view && !stmt->drop_sequence &&
                (stmt->foreign_table || db_foreign_present(stmt->db))) {
                /* DROP FOREIGN TABLE for foreign tables, DROP TABLE for the others. */
                const char *key;
                char message[160];
                int foreign;
                key = stmt->table_name;
                stmt->db->resolved_names++;
                foreign = db_is_foreign_table(stmt->db, key);
                if (foreign != stmt->foreign_table && ds_rh_map_contains(&stmt->db->catalog, &key)) {
                    sprintf(message, foreign ? "\"%.60s\" is not a table; use DROP FOREIGN TABLE" :
                            "\"%.60s\" is not a foreign table", db_bare_name(key));
                    p.status = db_fail_state(stmt->db, "42809", DB_TYPE, p.start, message);
                }
            }
            if (p.status == DB_OK && stmt->kind == ST_DROP && !stmt->drop_view && !stmt->drop_sequence &&
                db_partitions_present(stmt->db)) {
                /* DROP TABLE of a partition deletes its rows; of a
                 * partitioned table, its partitions go with it. */
                if (db_is_partition(stmt->db, stmt->table_name)) {
                    stmt->kind = ST_PARTITION;
                    stmt->partition_action = DB_PARTITION_DROP;
                } else if (db_is_partitioned(stmt->db, stmt->table_name)) stmt->drop_partitions = 1;
            }
            if (p.status == DB_OK && stmt->drop_function && !stmt->drop_specific && p.token == TK_LPAREN) {
                /* name (types): the overload with these parameters (T341). */
                advance(&p);
                stmt->drop_typed = 1;
                stmt->drop_types = (db_column_t *)db_arena_alloc(stmt, DB_MAX_COLUMNS * sizeof(db_column_t));
                if (!stmt->drop_types) p.status = db_alloc_error(stmt->db);
                while (p.status == DB_OK && p.token != TK_RPAREN) {
                    if (stmt->drop_type_count == DB_MAX_COLUMNS) { parse_fail(&p, DB_LIMIT, "too many parameters"); break; }
                    if (!take_keyword(&p, "in") && !take_keyword(&p, "out")) take_keyword(&p, "inout");
                    {
                        /* A type, or a parameter's name and then its type. */
                        parser_t look;
                        db_column_t *type;
                        type = &stmt->drop_types[stmt->drop_type_count++];
                        look = p;
                        column_type(&look, type);
                        if (look.status == DB_OK && (look.token == TK_COMMA || look.token == TK_RPAREN)) p = look;
                        else {
                            if (look.status != DB_OK) db_clear_error(stmt->db);
                            memset(type, 0, sizeof(*type));
                            identifier(&p);
                            column_type(&p, type);
                        }
                    }
                    if (p.token != TK_COMMA) break;
                    advance(&p);
                }
                expect(&p, TK_RPAREN);
            }
            /* A table's or a view's dependents: refused or dropped with it. */
            if (take_keyword(&p, "cascade")) {
                if (stmt->drop_function || stmt->drop_trigger || stmt->drop_domain || stmt->drop_assertion)
                    parse_fail(&p, DB_SYNTAX, "DROP ... CASCADE needs a table, a view or a sequence");
                stmt->drop_behavior = DROP_CASCADE;
            } else if (take_keyword(&p, "restrict")) stmt->drop_behavior = DROP_RESTRICT;
        }
    } else if (!stmt->explain_only && take_keyword(&p, "alter")) {
        if (take_keyword(&p, "policy")) policy_statement(&p, 2);
        else if (take_keyword(&p, "domain")) alter_domain(&p);
        else if (take_keyword(&p, "type")) alter_type(&p);
        else if (take_keyword(&p, "schema")) alter_schema(&p);
        else if (keyword(&p, "view") || (keyword(&p, "materialized") && followed_by(&p, TK_END, "view")))
            alter_owned_object(&p, 0);
        else if (keyword(&p, "function") || keyword(&p, "procedure")) alter_owned_object(&p, 1);
        else if (take_keyword(&p, "role")) alter_role(&p, 0);
        else if (keyword(&p, "user") && followed_by(&p, TK_END, "mapping")) {
            advance(&p);
            advance(&p);
            foreign_statement(&p, 3, "MAPPING");
        } else if (take_keyword(&p, "user")) alter_role(&p, 1);
        else if (take_keyword(&p, "server")) foreign_statement(&p, 3, "SERVER");
        else if (keyword(&p, "foreign") && followed_by(&p, TK_END, "data")) {
            advance(&p);
            advance(&p);
            expect_keyword(&p, "wrapper");
            if (p.status == DB_OK) foreign_statement(&p, 3, "WRAPPER");
        }
        else if (take_keyword(&p, "index")) alter_index(&p);
        else if (take_keyword(&p, "sequence")) {
            size_t offset;
            stmt->kind = ST_ALTER_SEQUENCE;
            offset = p.start;
            stmt->table_name = relation_name(&p, NULL);
            if (p.status == DB_OK && (owner_to_follows(&p) || (keyword(&p, "owned") && followed_by(&p, TK_END, "by")))) {
                const char *key;
                db_table_t **found;
                key = stmt->table_name;
                found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &key);
                if (!found || !(*found)->sequence) p.status = db_fail(stmt->db, DB_NOT_FOUND, offset, "unknown sequence");
                else if (keyword(&p, "owner")) owner_to(&p, stmt->table_name);
                else owned_by(&p);
            } else {
                stmt->sequence_def = new_sequence_def(&p);
                if (stmt->sequence_def) sequence_options(&p, stmt->sequence_def, 1, 0);
            }
        } else {
        int foreign;
        foreign = take_keyword(&p, "foreign");
        expect_keyword(&p, "table");
        if (foreign && take_keyword(&p, "if")) {
            expect_keyword(&p, "exists");
            stmt->if_exists = 1;
        }
        /* PostgreSQL's ONLY: the table's partitions are views of it here. */
        take_keyword(&p, "only");
        stmt->table_name = relation_name(&p, NULL);
        if (p.status == DB_OK && owner_to_follows(&p)) {
            const char *key;
            db_table_t **found;
            key = stmt->table_name;
            found = (db_table_t **)ds_rh_map_get(&stmt->db->catalog, &key);
            if (!found || db_is_function(*found) || db_is_trigger(*found) || db_is_domain(*found) ||
                db_is_schema(*found) || db_is_assertion(*found) || db_is_module(*found))
                parse_fail(&p, DB_NOT_FOUND, "unknown table");
            else owner_to(&p, stmt->table_name);
        } else if (p.status == DB_OK && foreign && !db_is_foreign_table(stmt->db, stmt->table_name)) {
            char message[160];
            sprintf(message, "\"%.60s\" is not a foreign table", db_bare_name(stmt->table_name));
            p.status = db_fail_state(stmt->db, "42809", DB_TYPE, p.start, message);
        }
        if (p.status != DB_OK || stmt->kind == ST_MAINTENANCE) {
            /* Failed, or OWNER TO read. */
        } else if (foreign && keyword(&p, "options")) {
            advance(&p);
            foreign_table_options(&p);
        } else if ((keyword(&p, "attach") || keyword(&p, "detach")) && followed_by(&p, TK_END, "partition")) {
            /* ALTER TABLE parent {ATTACH PARTITION t {FOR VALUES ... |
             * DEFAULT} | DETACH PARTITION t [CONCURRENTLY | FINALIZE]}. */
            int attach;
            attach = take_keyword(&p, "attach");
            if (!attach) advance(&p);
            advance(&p);
            stmt->kind = ST_PARTITION;
            stmt->partition_action = attach ? DB_PARTITION_ATTACH : DB_PARTITION_DETACH;
            stmt->partition_parent = stmt->table_name;
            stmt->table_name = relation_name(&p, NULL);
            if (p.status == DB_OK && attach) partition_bound(&p);
            else if (p.status == DB_OK && !take_keyword(&p, "concurrently")) take_keyword(&p, "finalize");
        } else if ((keyword(&p, "drop") || keyword(&p, "truncate")) && followed_by(&p, TK_END, "partition")) {
            /* MySQL's ALTER TABLE t {DROP | TRUNCATE} PARTITION p. */
            int drop;
            drop = take_keyword(&p, "drop");
            if (!drop) advance(&p);
            advance(&p);
            stmt->kind = ST_PARTITION;
            stmt->partition_action = drop ? DB_PARTITION_DROP : DB_PARTITION_TRUNCATE;
            stmt->mysql_partition_name = identifier(&p);
            if (p.status == DB_OK && p.token == TK_COMMA)
                p.status = db_fail_state(stmt->db, "0A000", DB_SYNTAX, p.start, "one partition at a time");
        } else if (row_security_follows(&p)) alter_row_security(&p);
        else if ((keyword(&p, "set") || keyword(&p, "reset")) &&
                 (followed_by(&p, TK_LPAREN, NULL) || followed_by(&p, TK_END, "access"))) {
            /* SET (parameter = value, ...), RESET (parameter, ...), SET
             * ACCESS METHOD heap | columnar: the storage policy. */
            int reset;
            stmt->kind = ST_TABLE_STORAGE;
            reset = take_keyword(&p, "reset");
            if (!reset) advance(&p);
            if (!reset && take_keyword(&p, "access")) {
                expect_keyword(&p, "method");
                if (p.status == DB_OK) stmt->storage_policy = storage_choice(&p);
            } else table_parameters(&p, reset);
        }
        else if (keyword(&p, "add") || keyword(&p, "drop") || keyword(&p, "alter") ||
            ((keyword(&p, "disable") || keyword(&p, "enable")) && followed_by(&p, TK_END, "keys")))
            alter_columns(&p);
        else {
        expect_keyword(&p, "rename");
        if (take_keyword(&p, "to")) stmt->kind = ST_RENAME_TABLE;
        else {
            stmt->kind = ST_RENAME_COLUMN;
            take_keyword(&p, "column");
            stmt->old_column = identifier(&p);
            expect_keyword(&p, "to");
        }
        stmt->new_name = identifier(&p);
        if (p.status == DB_OK && stmt->kind == ST_RENAME_COLUMN && !stmt->db->internal_auth &&
            (stmt->new_name[0] == '.' || stmt->old_column[0] == '.'))
            parse_fail(&p, DB_NOT_FOUND, stmt->old_column[0] == '.' ? "unknown column" :
                       "a column's name cannot begin with '.'");
        if (p.status == DB_OK && stmt->kind == ST_RENAME_TABLE) {
            /* A table keeps its schema. */
            if (strchr(stmt->new_name, '.'))
                parse_fail(&p, DB_SYNTAX, "a schema object's name cannot contain '.'");
            else if (db_schema_length(stmt->table_name))
                stmt->new_name = schema_key(&p, stmt->table_name, db_schema_length(stmt->table_name),
                                            stmt->new_name);
        }
        }
        }
    }
    else if (!stmt->explain_only && take_keyword(&p, "create")) {
        view_options(&p);
        if (take_keyword(&p, "or")) {
            expect_keyword(&p, "replace");
            stmt->or_replace = 1;
            view_options(&p);
            if (take_keyword(&p, "function")) {
                if (p.status == DB_OK) create_function(&p);
            } else if (take_keyword(&p, "procedure")) {
                if (p.status == DB_OK) create_procedure(&p);
            } else if (take_keyword(&p, "cube")) {
                if (p.status == DB_OK) cube_statement(&p, 1, 1);
            } else {
                int recursive;
                recursive = take_keyword(&p, "recursive");
                expect_keyword(&p, "view");
                if (p.status == DB_OK) create_view(&p, recursive);
            }
        } else if (take_keyword(&p, "property")) property_graph_statement(&p, 1);
        else if (take_keyword(&p, "cube")) cube_statement(&p, 1, 0);
        else if (keyword(&p, "member") || keyword(&p, "set") || keyword(&p, "session") || keyword(&p, "calculated"))
            mdx_session_statement(&p, 1);
        else if (take_keyword(&p, "view")) create_view(&p, 0);
        else if (take_keyword(&p, "materialized")) {
            expect_keyword(&p, "view");
            if (p.status == DB_OK) matview_statement(&p, 1);
        } else if (keyword(&p, "incremental") && followed_by(&p, TK_END, "materialized")) {
            advance(&p);
            advance(&p);
            expect_keyword(&p, "view");
            if (p.status == DB_OK) matview_statement(&p, 1);
            stmt->matview_action = 4;
        }
        else if (take_keyword(&p, "schema") || take_keyword(&p, "database")) create_schema(&p);
        else if (take_keyword(&p, "role")) role_statement(&p, 0);
        else if (keyword(&p, "user") && followed_by(&p, TK_END, "mapping")) {
            advance(&p);
            advance(&p);
            foreign_statement(&p, 1, "MAPPING");
        } else if (take_keyword(&p, "user")) role_statement_as(&p, 0, 1);
        else if (take_keyword(&p, "collation")) collation_statement(&p, 1);
        else if (take_keyword(&p, "policy")) policy_statement(&p, 1);
        else if (keyword(&p, "foreign") && followed_by(&p, TK_END, "data")) {
            advance(&p);
            advance(&p);
            expect_keyword(&p, "wrapper");
            if (p.status == DB_OK) foreign_statement(&p, 1, "WRAPPER");
        } else if (keyword(&p, "foreign") && followed_by(&p, TK_END, "table")) {
            /* CREATE FOREIGN TABLE: a table's columns, its file's rows. */
            advance(&p);
            stmt->foreign_table = 1;
            create_table(&p);
        } else if (take_keyword(&p, "server")) foreign_statement(&p, 1, "SERVER");
        else if (take_keyword(&p, "extension")) extension_statement(&p, 1);
        else if (take_keyword(&p, "recursive")) {
            expect_keyword(&p, "view");
            if (p.status == DB_OK) create_view(&p, 1);
        }
        else if (take_keyword(&p, "domain")) create_domain(&p);
        else if (take_keyword(&p, "type")) create_type(&p);
        else if (take_keyword(&p, "assertion")) create_assertion(&p);
        else if (take_keyword(&p, "function")) create_function(&p);
        else if (take_keyword(&p, "procedure")) create_procedure(&p);
        else if (take_keyword(&p, "module")) create_module(&p);
        else if (take_keyword(&p, "trigger")) create_trigger(&p);
        else if (take_keyword(&p, "sequence")) create_sequence(&p);
        else if (keyword(&p, "index") || keyword(&p, "unique") ||
                 ((keyword(&p, "fulltext") || keyword(&p, "spatial")) && followed_by(&p, TK_END, "index")))
            create_index(&p);
        else {
            /* GLOBAL | LOCAL TEMPORARY (11.3), and TEMP or TEMPORARY. */
            if (take_keyword(&p, "global")) { expect_keyword(&p, "temporary"); stmt->temporary = 1; }
            else if (take_keyword(&p, "local")) { expect_keyword(&p, "temporary"); stmt->temporary = 2; }
            else if (take_keyword(&p, "temporary") || take_keyword(&p, "temp")) stmt->temporary = 3;
            /* PostgreSQL's UNLOGGED: every table is logged here. */
            else if (!take_keyword(&p, "unlogged")) take_keyword(&p, "logged");
            /* The standard empties a temporary table at COMMIT unless told
             * otherwise; TEMP tables keep their rows, as elsewhere. */
            stmt->on_commit_delete = stmt->temporary == 1 || stmt->temporary == 2;
            if (p.status == DB_OK) create_table(&p);
        }
    }
    else if (!stmt->explain_only && keyword(&p, "declare") && declare_temporary(&p)) {}
    else if (!stmt->explain_only && take_keyword(&p, "declare")) declare_cursor(&p);
    else if (!stmt->explain_only && (keyword(&p, "insert") || keyword(&p, "replace"))) insert_statement(&p);
    else if (!stmt->explain_only && take_keyword(&p, "update")) modify_rows(&p, ST_UPDATE);
    else if (!stmt->explain_only && take_keyword(&p, "call")) call_statement(&p);
    else if (!stmt->explain_only && take_keyword(&p, "merge")) merge_statement(&p);
    else if (!stmt->explain_only && take_keyword(&p, "delete")) {
        /* MySQL's modifiers; IGNORE turns errors into warnings there. */
        take_keyword(&p, "low_priority");
        take_keyword(&p, "quick");
        if (keyword(&p, "ignore") && !followed_by(&p, TK_DOT, NULL))
            p.status = db_fail_state(stmt->db, "0A000", DB_SYNTAX, p.start, "DELETE IGNORE is not supported");
        else if (!mysql_delete(&p) && p.status == DB_OK) modify_rows(&p, ST_DELETE);
    }
    else if (!stmt->explain_only && take_keyword(&p, "use")) {
        /* MySQL's USE db: SET SCHEMA db. */
        stmt->kind = ST_SET_SCHEMA;
        stmt->cursor_name = identifier(&p);
    }
    else if (!stmt->explain_only && take_keyword(&p, "comment")) comment_statement(&p);
    else if (!stmt->explain_only && take_keyword(&p, "refresh")) {
        expect_keyword(&p, "materialized");
        expect_keyword(&p, "view");
        if (p.status == DB_OK) matview_statement(&p, 2);
    }
    else if (!stmt->explain_only && (keyword(&p, "analyze") || keyword(&p, "analyse") || keyword(&p, "cluster") ||
                                     keyword(&p, "optimize")))
        maintenance_statement(&p);
    else if (!stmt->explain_only && take_keyword(&p, "copy")) copy_statement(&p);
    else if (!stmt->explain_only && keyword(&p, "load") && followed_by(&p, TK_END, "data")) {
        advance(&p);
        load_data(&p);
    }
    else if (!stmt->explain_only && keyword(&p, "lock")) lock_statement(&p);
    else if (!stmt->explain_only && keyword(&p, "unlock")) lock_statement(&p);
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
#undef p
}
