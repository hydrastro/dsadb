/* jsonpath.c: PostgreSQL 16's jsonpath over JSONB documents, read in place.
 *
 * jsonb @? path answers whether the path gives an item, jsonb @@ path its
 * one boolean (NULL for null, for anything else, or for an error inside):
 * both silent, as PostgreSQL's operators are, though a $variable there is
 * an error no silence hides, as the operators have none. jsonb_path_exists,
 * _match, _query_first and _query_array take the variables from an object
 * and report errors unless asked to be silent; silent, _match and the
 * queries keep the items found before an error. CAST(text AS jsonpath)
 * checks a path and writes it as PostgreSQL does. A path's text is parsed
 * once and kept (db->jsonpaths, the latest first).
 *
 * The language: lax (the default) or strict; $, @, $name, literals
 * (numbers as PostgreSQL 16 writes them: 1_000, 0x1F, 0o17, 0b101), last;
 * .key, ."key", .*, [*], [subscripts, from to to], .** and its levels, the
 * methods size, type, double, abs, floor, ceiling and keyvalue; filters
 * ? (predicate); + - * / % and signs, exact at any size as numeric; the
 * comparisons, && || !, exists (...), (...) is unknown, starts with, and
 * like_regex as a PostgreSQL regular expression under its flags. Keywords
 * are read in any case but true, false and null. Evaluation follows
 * PostgreSQL's step for step: depth first, members in key order; in lax
 * mode arrays unwrap for member accessors, filters, comparisons,
 * arithmetic and the numeric methods, a non-array takes subscripts as an
 * array of one, and errors of structure pass, as they do in strict mode
 * below .**; @? and a lax exists (...) stop at the first item; a
 * predicate's operands fail into unknown. keyvalue's ids are PostgreSQL's:
 * a container's byte offset in its binary jsonb, plus ten billion times
 * its base document's number. .datetime() is not read. */
#include "jsonb.h"

#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JP_CACHE_COUNT 16
#define JP_MAX_DEPTH 64            /* Nesting of a path's expressions. */
#define JP_MAX_RUN 512             /* Accessors applied one inside another. */
#define JP_NUMBER_ROOM 1100        /* A number's text: its expansion keeps under a thousand digits. */
#define JP_LEVEL_LAST ((unsigned long)-1)
#define JP_TERM_DEPTH 16           /* Predicates read for index terms, one inside another. */

enum {
    JP_ROOT, JP_CURRENT, JP_VARIABLE, JP_LAST, JP_LITERAL,
    JP_KEY, JP_ANY_KEY, JP_ANY_INDEX, JP_INDEX, JP_ANY, JP_FILTER, JP_METHOD,
    JP_ADD, JP_SUB, JP_MUL, JP_DIV, JP_MOD, JP_PLUS, JP_MINUS,
    JP_EQ, JP_NE, JP_LT, JP_LE, JP_GT, JP_GE,
    JP_AND, JP_OR, JP_NOT, JP_EXISTS, JP_IS_UNKNOWN, JP_STARTS_WITH, JP_LIKE_REGEX
};
#define JP_COMPARISON(k) ((k) >= JP_EQ && (k) <= JP_GE)

enum { JM_SIZE, JM_TYPE, JM_DOUBLE, JM_ABS, JM_FLOOR, JM_CEILING, JM_KEYVALUE };
static const char *const method_names[] = {"size", "type", "double", "abs", "floor", "ceiling", "keyvalue"};
#define JP_METHODS (sizeof(method_names) / sizeof(method_names[0]))

/* Three values, and an error that no predicate catches. */
enum { JPB_FALSE, JPB_TRUE, JPB_UNKNOWN, JPB_ABORT };

typedef struct jp_node {
    int kind, method, paren;       /* paren: a predicate written in parentheses. */
    struct jp_node *next;          /* The accessor after this one. */
    struct jp_node *left, *right;  /* Operands; a filter's, exists' and like_regex's in left. */
    db_text_t text, flags;         /* A key, a variable's name; like_regex's pattern and flags. */
    db_jsonb_t value;              /* A literal, in the path's memory. */
    struct jp_node **subscripts;   /* JP_INDEX: count pairs of from and to (NULL: from alone). */
    size_t count;
    unsigned long first, last;     /* JP_ANY: the levels, JP_LEVEL_LAST for last. */
} jp_node_t;

/* A predicate as a predicate, not a value with accessors after it. */
static int is_predicate(const jp_node_t *x)
{
    return x->kind >= JP_EQ && !x->next;
}

typedef struct jp_block {
    struct jp_block *next;
    size_t used, size;
} jp_block_t;

struct db_jsonpath {
    struct db_jsonpath *next;
    char *text;
    size_t size;
    int strict;
    jp_node_t *expr;
    jp_node_t *answers[3];         /* false, true and null, a predicate's answers. */
    jp_block_t *blocks;
};

/* ---- parsing ------------------------------------------------------------- */

typedef struct jp_parser {
    db_t *db;
    struct db_jsonpath *path;
    const char *s;
    size_t n, at;
    int bad, nomem;
    const char *why;
    char state[6];
    int filters, subscripts;
    unsigned depth;
} jp_parser_t;

static void *jp_alloc(jp_parser_t *p, size_t n)
{
    jp_block_t *b;
    void *out;
    size_t room;
    n = (n + 7) & ~(size_t)7;
    b = p->path->blocks;
    if (!b || b->size - b->used < n) {
        room = n > 2048 ? n : 2048;
        b = (jp_block_t *)db_alloc(p->db, sizeof(*b) + room);
        if (!b) {
            p->nomem = 1;
            return NULL;
        }
        b->used = 0;
        b->size = room;
        b->next = p->path->blocks;
        p->path->blocks = b;
    }
    out = (char *)(b + 1) + b->used;
    b->used += n;
    memset(out, 0, n);
    return out;
}

static jp_node_t *node(jp_parser_t *p, int kind)
{
    jp_node_t *n;
    n = (jp_node_t *)jp_alloc(p, sizeof(*n));
    if (n) n->kind = kind;
    return n;
}

static int refuse(jp_parser_t *p, const char *state, const char *why)
{
    if (!p->bad) {
        p->bad = 1;
        p->why = why;
        memcpy(p->state, state, 6);
    }
    return 0;
}

static int syntax(jp_parser_t *p, const char *why)
{
    return refuse(p, "42601", why);
}

static int blank(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static void space(jp_parser_t *p)
{
    while (p->at < p->n && blank((unsigned char)p->s[p->at])) p->at++;
}

static int peek(jp_parser_t *p)
{
    space(p);
    return p->at < p->n ? (unsigned char)p->s[p->at] : -1;
}

static int take(jp_parser_t *p, const char *punct)
{
    size_t k;
    k = strlen(punct);
    space(p);
    if (p->n - p->at < k || memcmp(p->s + p->at, punct, k)) return 0;
    p->at += k;
    return 1;
}

/* PostgreSQL's jsonpath "other": what a name is made of. */
static int name_char(int c)
{
    return c != 0 && !strchr("?%$.[]{}()|&!=<>@#,*:-+/\\\" \t\n\r\f", c);
}

/* A keyword at the cursor, a whole name: any case, but true, false and
 * null in lower case only. */
static int word_at(jp_parser_t *p, const char *word)
{
    size_t k, i;
    int exact;
    k = strlen(word);
    space(p);
    if (p->n - p->at < k || (p->at + k < p->n && name_char((unsigned char)p->s[p->at + k]))) return 0;
    exact = !strcmp(word, "true") || !strcmp(word, "false") || !strcmp(word, "null");
    for (i = 0; i < k; i++)
        if (exact ? p->s[p->at + i] != word[i] : tolower((unsigned char)p->s[p->at + i]) != word[i]) return 0;
    return 1;
}

static int take_word(jp_parser_t *p, const char *word)
{
    if (!word_at(p, word)) return 0;
    p->at += strlen(word);
    return 1;
}

/* An unquoted name at the cursor. */
static int name(jp_parser_t *p, db_text_t *out)
{
    size_t start;
    space(p);
    start = p->at;
    while (p->at < p->n && name_char((unsigned char)p->s[p->at])) p->at++;
    if (p->at == start) return syntax(p, "a name was expected");
    out->data = p->s + start;
    out->size = p->at - start;
    return 1;
}

static int hex(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 :
           -1;
}

static size_t utf8(unsigned long c, char *out)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* One \u escape at *at (past the backslash and u): its code point, or -1. */
static long unicode_escape(const char *s, size_t end, size_t *at)
{
    unsigned long c;
    size_t i;
    int d;
    c = 0;
    if (*at < end && s[*at] == '{') {
        for (i = *at + 1; i < end && s[i] != '}' && i - *at <= 6; i++) {
            if ((d = hex((unsigned char)s[i])) < 0) return -1;
            c = c * 16 + (unsigned long)d;
        }
        if (i >= end || s[i] != '}' || i == *at + 1) return -1;
        *at = i + 1;
        return (long)c;
    }
    for (i = 0; i < 4; i++) {
        if (*at + i >= end || (d = hex((unsigned char)s[*at + i])) < 0) return -1;
        c = c * 16 + (unsigned long)d;
    }
    *at += 4;
    return (long)c;
}

/* A quoted string's characters, its escapes undone, in the path's memory. */
static int string(jp_parser_t *p, db_text_t *out)
{
    char *buf;
    size_t k, at, end;
    long c, low;
    space(p);
    if (p->at >= p->n || p->s[p->at] != '"') return syntax(p, "a string was expected");
    at = ++p->at;
    while (p->at < p->n && p->s[p->at] != '"') p->at += p->s[p->at] == '\\' && p->at + 1 < p->n ? 2 : 1;
    if (p->at >= p->n) return syntax(p, "unterminated quoted string");
    end = p->at++;
    buf = (char *)jp_alloc(p, end - at + 1);
    if (!buf) return 0;
    k = 0;
    while (at < end) {
        if (p->s[at] != '\\') {
            buf[k++] = p->s[at++];
            continue;
        }
        at++;
        switch (p->s[at]) {
        case 'b': buf[k++] = '\b'; at++; break;
        case 'f': buf[k++] = '\f'; at++; break;
        case 'n': buf[k++] = '\n'; at++; break;
        case 'r': buf[k++] = '\r'; at++; break;
        case 't': buf[k++] = '\t'; at++; break;
        case 'v': buf[k++] = '\v'; at++; break;
        case 'x':
            at++;
            if (at + 2 > end || hex((unsigned char)p->s[at]) < 0 || hex((unsigned char)p->s[at + 1]) < 0)
                return syntax(p, "invalid hexadecimal character sequence");
            c = hex((unsigned char)p->s[at]) * 16 + hex((unsigned char)p->s[at + 1]);
            at += 2;
            if (!c) return refuse(p, "22P05", "unsupported Unicode escape sequence");
            k += utf8((unsigned long)c, buf + k);
            break;
        case 'u':
            at++;
            c = unicode_escape(p->s, end, &at);
            if (c < 0) return syntax(p, "invalid Unicode escape sequence");
            if (c >= 0xD800 && c < 0xDC00) {
                if (at + 2 > end || p->s[at] != '\\' || p->s[at + 1] != 'u')
                    return refuse(p, "22P02", "Unicode low surrogate must follow a high surrogate");
                at += 2;
                low = unicode_escape(p->s, end, &at);
                if (low < 0xDC00 || low > 0xDFFF)
                    return refuse(p, "22P02", "Unicode low surrogate must follow a high surrogate");
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
            } else if (c >= 0xDC00 && c <= 0xDFFF)
                return refuse(p, "22P02", "Unicode low surrogate must follow a high surrogate");
            if (!c) return refuse(p, "22P05", "unsupported Unicode escape sequence");
            if (c > 0x10FFFF) return syntax(p, "invalid Unicode code point");
            k += utf8((unsigned long)c, buf + k);
            break;
        default:
            /* \" \\ \/ and any other character as itself. */
            buf[k++] = p->s[at++];
        }
    }
    out->data = buf;
    out->size = k;
    return 1;
}

/* A literal from its JSON text, as a document in the path's memory. */
static jp_node_t *literal(jp_parser_t *p, const char *json, size_t n)
{
    jp_node_t *x;
    unsigned char *doc, *copy;
    size_t size, at;
    if (db_jsonb_encode(p->db, json, n, &doc, &size, &at) != DB_OK) {
        if (p->db->error.code == DB_NOMEM) p->nomem = 1;
        db_clear_error(p->db);
        syntax(p, "an invalid literal");
        return NULL;
    }
    copy = (unsigned char *)jp_alloc(p, size);
    x = copy ? node(p, JP_LITERAL) : NULL;
    if (x) {
        memcpy(copy, doc, size);
        db_jsonb_root(copy, size, &x->value);
    }
    db_free(p->db, doc);
    return x;
}

/* Text as a JSON string. */
static size_t json_string(const char *text, size_t n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    size_t i, k;
    k = 0;
    out[k++] = '"';
    for (i = 0; i < n; i++) {
        unsigned char c;
        c = (unsigned char)text[i];
        if (c == '"' || c == '\\') {
            out[k++] = '\\';
            out[k++] = (char)c;
        } else if (c < 0x20) {
            memcpy(out + k, "\\u00", 4);
            out[k + 4] = digits[c >> 4];
            out[k + 5] = digits[c & 15];
            k += 6;
        } else out[k++] = (char)c;
    }
    out[k++] = '"';
    return k;
}

static jp_node_t *string_literal(jp_parser_t *p, const db_text_t *t)
{
    char *json;
    json = (char *)jp_alloc(p, t->size * 6 + 3);
    return json ? literal(p, json, json_string(t->data, t->size, json)) : NULL;
}

/* digits (base 2, 8 or 16) in decimal, into out (room bytes): its length,
 * or 0 when it does not fit. */
static size_t to_decimal(const char *digits, size_t n, int base, char *out, size_t room)
{
    size_t i, k, len;
    int d, carry;
    len = 1;
    out[0] = 0;   /* Least significant first, values 0..9. */
    for (i = 0; i < n; i++) {
        carry = hex((unsigned char)digits[i]);
        for (k = 0; k < len; k++) {
            d = out[k] * base + carry;
            out[k] = (char)(d % 10);
            carry = d / 10;
        }
        while (carry) {
            if (len == room) return 0;
            out[len++] = (char)(carry % 10);
            carry /= 10;
        }
    }
    for (i = 0; i < len / 2; i++) {
        char t;
        t = out[i];
        out[i] = out[len - 1 - i];
        out[len - 1 - i] = t;
    }
    for (i = 0; i < len; i++) out[i] = (char)('0' + out[i]);
    return len;
}

/* Digits of a base with single underscores between them, from the
 * cursor, into out: their count (0: none). */
static size_t digit_run(jp_parser_t *p, int base, char *out, size_t *k, size_t room)
{
    size_t count;
    count = 0;
    while (p->at < p->n) {
        int c, d;
        c = (unsigned char)p->s[p->at];
        if (c == '_' && count && p->at + 1 < p->n) {
            d = hex((unsigned char)p->s[p->at + 1]);
            if (d < 0 || d >= base) break;
            p->at++;
            continue;
        }
        d = hex(c);
        if (d < 0 || d >= base) break;
        if (*k < room) out[(*k)++] = (char)c;
        p->at++;
        count++;
    }
    return count;
}

/* A number, as PostgreSQL 16's jsonpath reads one. integral: no fraction
 * or exponent. */
static jp_node_t *number(jp_parser_t *p, int *integral)
{
    char json[1200];
    size_t k, room;
    int base;
    space(p);
    k = 0;
    room = 1100;
    *integral = 1;
    base = 0;
    if (p->at + 1 < p->n && p->s[p->at] == '0') {
        int c;
        c = tolower((unsigned char)p->s[p->at + 1]);
        base = c == 'x' ? 16 : c == 'o' ? 8 : c == 'b' ? 2 : 0;
    }
    if (base) {
        char digits[1100];
        p->at += 2;
        if (!digit_run(p, base, digits, &k, sizeof(digits)) || k >= sizeof(digits) ||
            (p->at < p->n && name_char((unsigned char)p->s[p->at]))) {
            syntax(p, "trailing junk after numeric literal");
            return NULL;
        }
        k = to_decimal(digits, k, base, json, room);
        if (!k) {
            syntax(p, "a number too long");
            return NULL;
        }
        return literal(p, json, k);
    }
    if (p->at < p->n && p->s[p->at] == '0') json[k++] = p->s[p->at++];
    else (void)digit_run(p, 10, json, &k, room);
    if (p->at < p->n && p->s[p->at] == '.') {
        p->at++;
        *integral = 0;
        if (!k) json[k++] = '0';
        if (p->at < p->n && isdigit((unsigned char)p->s[p->at])) {
            json[k++] = '.';
            (void)digit_run(p, 10, json, &k, room);
        }
    }
    if (p->at < p->n && (p->s[p->at] == 'e' || p->s[p->at] == 'E') && p->at + 1 < p->n &&
        (isdigit((unsigned char)p->s[p->at + 1]) ||
         ((p->s[p->at + 1] == '+' || p->s[p->at + 1] == '-') && p->at + 2 < p->n &&
          isdigit((unsigned char)p->s[p->at + 2])))) {
        *integral = 0;
        json[k++] = 'e';
        p->at++;
        if (p->s[p->at] == '+' || p->s[p->at] == '-') json[k++] = p->s[p->at++];
        (void)digit_run(p, 10, json, &k, room);
    }
    if (!k || k >= room || (p->at < p->n && name_char((unsigned char)p->s[p->at]))) {
        syntax(p, "trailing junk after numeric literal");
        return NULL;
    }
    return literal(p, json, k);
}

static jp_node_t *parse_or(jp_parser_t *p);
static jp_node_t *parse_additive(jp_parser_t *p);

static jp_node_t *primary(jp_parser_t *p)
{
    jp_node_t *x;
    int c, integral;
    c = peek(p);
    if (c == '$') {
        p->at++;
        if (p->at < p->n && (p->s[p->at] == '"' || name_char((unsigned char)p->s[p->at]))) {
            x = node(p, JP_VARIABLE);
            if (!x) return NULL;
            if (p->s[p->at] == '"' ? !string(p, &x->text) : !name(p, &x->text)) return NULL;
            return x;
        }
        return node(p, JP_ROOT);
    }
    if (c == '@') {
        p->at++;
        if (!p->filters) {
            syntax(p, "@ is not allowed in root expressions");
            return NULL;
        }
        return node(p, JP_CURRENT);
    }
    if (c == '"') {
        db_text_t t;
        if (!string(p, &t)) return NULL;
        return string_literal(p, &t);
    }
    if (c >= 0 && (isdigit(c) || (c == '.' && p->at + 1 < p->n && isdigit((unsigned char)p->s[p->at + 1]))))
        return number(p, &integral);
    if (take_word(p, "true")) return literal(p, "true", 4);
    if (take_word(p, "false")) return literal(p, "false", 5);
    if (take_word(p, "null")) return literal(p, "null", 4);
    if (take_word(p, "last")) {
        if (!p->subscripts) {
            syntax(p, "LAST is allowed only in array subscripts");
            return NULL;
        }
        return node(p, JP_LAST);
    }
    if (take(p, "(")) {
        x = parse_or(p);
        if (!x) return NULL;
        if (!take(p, ")")) {
            syntax(p, "a ) was expected");
            return NULL;
        }
        if (is_predicate(x)) x->paren = 1;
        return x;
    }
    syntax(p, p->at >= p->n ? "unexpected end of jsonpath input" : "unexpected character");
    return NULL;
}

/* .**{levels}: an integer or last. */
static int levels(jp_parser_t *p, unsigned long *out)
{
    jp_node_t *x;
    char text[64];
    size_t n;
    int integral;
    if (take_word(p, "last")) {
        *out = JP_LEVEL_LAST;
        return 1;
    }
    if (peek(p) < 0 || !isdigit(peek(p))) return syntax(p, "a level was expected");
    x = number(p, &integral);
    if (!x) return 0;
    if (!integral) return syntax(p, "a level is an integer");
    n = db_jsonb_text(&x->value, DB_JSONB_TEXT_SQL, text, sizeof(text) - 1);
    if (n > 10 || (n == 10 && strncmp(text, "2147483647", 10) > 0)) return refuse(p, "22003", "a level out of range");
    text[n] = '\0';
    *out = strtoul(text, NULL, 10);
    return 1;
}

static jp_node_t *accessor(jp_parser_t *p)
{
    jp_node_t *x;
    size_t i;
    if (take(p, ".")) {
        if (take(p, "**")) {
            x = node(p, JP_ANY);
            if (!x) return NULL;
            x->last = JP_LEVEL_LAST;
            if (take(p, "{")) {
                if (!levels(p, &x->first)) return NULL;
                x->last = x->first;
                if (take_word(p, "to") && !levels(p, &x->last)) return NULL;
                if (!take(p, "}")) {
                    syntax(p, "a } was expected");
                    return NULL;
                }
            }
            return x;
        }
        if (take(p, "*")) return node(p, JP_ANY_KEY);
        if (peek(p) >= 0 && isdigit(peek(p))) {
            syntax(p, "trailing junk after numeric literal");
            return NULL;
        }
        x = node(p, JP_KEY);
        if (!x) return NULL;
        if (peek(p) == '"') {
            if (!string(p, &x->text)) return NULL;
            return x;
        }
        if (!name(p, &x->text)) return NULL;
        if (peek(p) == '(') {
            for (i = 0; i < JP_METHODS; i++)
                if (strlen(method_names[i]) == x->text.size) {
                    size_t j;
                    for (j = 0; j < x->text.size && tolower((unsigned char)x->text.data[j]) == method_names[i][j];
                         j++) {}
                    if (j == x->text.size) break;
                }
            if (i == JP_METHODS) {
                if (x->text.size == 8 && !memcmp(x->text.data, "datetime", 8))
                    refuse(p, "0A000", "jsonpath item method .datetime() is not supported");
                else syntax(p, "syntax error in jsonpath input");
                return NULL;
            }
            if (!take(p, "(") || !take(p, ")")) {
                syntax(p, "an item method takes no argument");
                return NULL;
            }
            x->kind = JP_METHOD;
            x->method = (int)i;
        }
        return x;
    }
    if (take(p, "[")) {
        jp_node_t *pairs[64];
        if (take(p, "*")) {
            if (!take(p, "]")) {
                syntax(p, "a ] was expected");
                return NULL;
            }
            return node(p, JP_ANY_INDEX);
        }
        x = node(p, JP_INDEX);
        if (!x) return NULL;
        p->subscripts++;
        for (;;) {
            if (x->count == 32) {
                syntax(p, "too many subscripts");
                return NULL;
            }
            pairs[2 * x->count] = parse_additive(p);
            if (!pairs[2 * x->count]) return NULL;
            pairs[2 * x->count + 1] = NULL;
            if (take_word(p, "to")) {
                pairs[2 * x->count + 1] = parse_additive(p);
                if (!pairs[2 * x->count + 1]) return NULL;
            }
            x->count++;
            if (!take(p, ",")) break;
        }
        p->subscripts--;
        if (!take(p, "]")) {
            syntax(p, "a ] was expected");
            return NULL;
        }
        x->subscripts = (jp_node_t **)jp_alloc(p, 2 * x->count * sizeof(*x->subscripts));
        if (!x->subscripts) return NULL;
        memcpy(x->subscripts, pairs, 2 * x->count * sizeof(*x->subscripts));
        return x;
    }
    if (take(p, "?")) {
        x = node(p, JP_FILTER);
        if (!x) return NULL;
        if (!take(p, "(")) {
            syntax(p, "a filter wants (");
            return NULL;
        }
        p->filters++;
        x->left = parse_or(p);
        p->filters--;
        if (!x->left) return NULL;
        if (!is_predicate(x->left)) {
            syntax(p, "a filter expression must be a predicate");
            return NULL;
        }
        if (!take(p, ")")) {
            syntax(p, "a ) was expected");
            return NULL;
        }
        return x;
    }
    return NULL;
}

/* A primary and its accessors: the chain hangs from the primary. */
static jp_node_t *chain(jp_parser_t *p)
{
    jp_node_t *x, *tail, *a;
    x = primary(p);
    if (!x) return NULL;
    for (tail = x; tail->next; tail = tail->next) {}
    for (;;) {
        a = accessor(p);
        if (!a) break;
        tail->next = a;
        tail = a;
        x->paren = 0;
    }
    return p->bad || p->nomem ? NULL : x;
}

static jp_node_t *binary(jp_parser_t *p, int kind, jp_node_t *left, jp_node_t *right)
{
    jp_node_t *x;
    if (!left || !right) return NULL;
    if (kind <= JP_GE && (is_predicate(left) || is_predicate(right))) {
        syntax(p, "a value was expected");
        return NULL;
    }
    if ((kind == JP_AND || kind == JP_OR) && (!is_predicate(left) || !is_predicate(right))) {
        syntax(p, "a predicate was expected");
        return NULL;
    }
    x = node(p, kind);
    if (!x) return NULL;
    x->left = left;
    x->right = right;
    return x;
}

/* A sign on a number literal folds into it, as PostgreSQL folds it. */
static jp_node_t *signed_number(jp_parser_t *p, jp_node_t *x, int minus)
{
    char text[JP_NUMBER_ROOM + 2];
    size_t n;
    if (!minus) return x;
    n = db_jsonb_text(&x->value, DB_JSONB_TEXT_SQL, text + 1, JP_NUMBER_ROOM);
    if (n >= JP_NUMBER_ROOM) return x;
    text[1 + n] = '\0';
    if (text[1] == '-') return literal(p, text + 2, n - 1);
    if (strspn(text + 1, "0.") == n) return literal(p, text + 1, n);
    text[0] = '-';
    return literal(p, text, n + 1);
}

static jp_node_t *parse_unary(jp_parser_t *p)
{
    jp_node_t *x, *operand;
    int minus;
    if (++p->depth > JP_MAX_DEPTH) {
        syntax(p, "jsonpath is nested too deeply");
        return NULL;
    }
    if (peek(p) == '+' || peek(p) == '-') {
        minus = p->s[p->at++] == '-';
        operand = parse_unary(p);
        p->depth--;
        if (!operand) return NULL;
        if (is_predicate(operand)) {
            syntax(p, "a sign wants a number");
            return NULL;
        }
        if (operand->kind == JP_LITERAL && !operand->next && db_jsonb_kind(&operand->value) == DB_JSONB_NUMBER)
            return signed_number(p, operand, minus);
        x = node(p, minus ? JP_MINUS : JP_PLUS);
        if (!x) return NULL;
        x->left = operand;
        return x;
    }
    x = chain(p);
    p->depth--;
    return x;
}

static jp_node_t *parse_multiplicative(jp_parser_t *p)
{
    jp_node_t *x;
    int kind;
    x = parse_unary(p);
    while (x) {
        kind = take(p, "*") ? JP_MUL : take(p, "/") ? JP_DIV : take(p, "%") ? JP_MOD : -1;
        if (kind < 0) break;
        x = binary(p, kind, x, parse_unary(p));
    }
    return x;
}

static jp_node_t *parse_additive(jp_parser_t *p)
{
    jp_node_t *x;
    int kind;
    x = parse_multiplicative(p);
    while (x) {
        kind = take(p, "+") ? JP_ADD : take(p, "-") ? JP_SUB : -1;
        if (kind < 0) break;
        x = binary(p, kind, x, parse_multiplicative(p));
    }
    return x;
}

static jp_node_t *parse_exists(jp_parser_t *p)
{
    jp_node_t *x;
    x = node(p, JP_EXISTS);
    if (!x || !take(p, "(")) {
        syntax(p, "exists wants (");
        return NULL;
    }
    x->left = parse_or(p);
    if (!x->left) return NULL;
    if (is_predicate(x->left)) {
        syntax(p, "exists wants a path");
        return NULL;
    }
    if (!take(p, ")")) {
        syntax(p, "a ) was expected");
        return NULL;
    }
    return x;
}

static jp_node_t *parse_comparison(jp_parser_t *p)
{
    static const struct { const char *text; int kind; } ops[] = {
        {"==", JP_EQ}, {"!=", JP_NE}, {"<>", JP_NE}, {"<=", JP_LE}, {">=", JP_GE}, {"<", JP_LT}, {">", JP_GT}
    };
    jp_node_t *x, *y;
    size_t i;
    if (take_word(p, "exists")) return parse_exists(p);
    x = parse_additive(p);
    if (!x) return NULL;
    for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
        if (take(p, ops[i].text)) return binary(p, ops[i].kind, x, parse_additive(p));
    if (take_word(p, "starts")) {
        if (!take_word(p, "with")) {
            syntax(p, "starts wants with");
            return NULL;
        }
        if (peek(p) == '$') {
            y = primary(p);
            if (y && y->kind != JP_VARIABLE) {
                syntax(p, "starts with wants a string or a variable");
                return NULL;
            }
        } else {
            db_text_t t;
            y = string(p, &t) ? string_literal(p, &t) : NULL;
        }
        return binary(p, JP_STARTS_WITH, x, y);
    }
    if (take_word(p, "like_regex")) {
        int matched;
        y = node(p, JP_LIKE_REGEX);
        if (!y || !string(p, &y->text)) return NULL;
        if (take_word(p, "flag") && !string(p, &y->flags)) return NULL;
        if (is_predicate(x)) {
            syntax(p, "like_regex wants a value");
            return NULL;
        }
        for (i = 0; i < y->flags.size; i++)
            if (!strchr("ismxq", y->flags.data[i])) {
                syntax(p, "invalid flag in like_regex");
                return NULL;
            }
        if (y->flags.size && memchr(y->flags.data, 'x', y->flags.size) &&
            !memchr(y->flags.data, 'q', y->flags.size)) {
            refuse(p, "0A000", "XQuery \"x\" flag (expanded regular expressions) is not implemented");
            return NULL;
        }
        /* The pattern compiled now: its errors are the path's. */
        if (db_regex_jsonpath(p->db, &y->text, &y->flags, NULL, &matched) != DB_OK) {
            if (p->db->error.code == DB_NOMEM) p->nomem = 1;
            db_clear_error(p->db);
            refuse(p, "2201B", "invalid regular expression");
            return NULL;
        }
        y->left = x;
        return y;
    }
    if (x->paren && is_predicate(x) && take_word(p, "is")) {
        if (!take_word(p, "unknown")) {
            syntax(p, "is wants unknown");
            return NULL;
        }
        y = node(p, JP_IS_UNKNOWN);
        if (y) y->left = x;
        return y;
    }
    return x;
}

static jp_node_t *parse_not(jp_parser_t *p)
{
    jp_node_t *x;
    space(p);
    if (p->at < p->n && p->s[p->at] == '!' && (p->at + 1 >= p->n || p->s[p->at + 1] != '=')) {
        p->at++;
        x = node(p, JP_NOT);
        if (!x) return NULL;
        /* ! (predicate) or ! exists (path), no other. */
        if (take_word(p, "exists")) x->left = parse_exists(p);
        else if (take(p, "(")) {
            x->left = parse_or(p);
            if (x->left && !is_predicate(x->left)) {
                syntax(p, "! wants a predicate");
                return NULL;
            }
            if (x->left && !take(p, ")")) {
                syntax(p, "a ) was expected");
                return NULL;
            }
        } else {
            syntax(p, "! wants a predicate in parentheses");
            return NULL;
        }
        return x->left ? x : NULL;
    }
    return parse_comparison(p);
}

static jp_node_t *parse_and(jp_parser_t *p)
{
    jp_node_t *x;
    x = parse_not(p);
    while (x && take(p, "&&")) x = binary(p, JP_AND, x, parse_not(p));
    return x;
}

static jp_node_t *parse_or(jp_parser_t *p)
{
    jp_node_t *x;
    if (++p->depth > JP_MAX_DEPTH) {
        syntax(p, "jsonpath is nested too deeply");
        return NULL;
    }
    x = parse_and(p);
    while (x && take(p, "||")) x = binary(p, JP_OR, x, parse_and(p));
    p->depth--;
    return x;
}

static void path_free(db_t *db, struct db_jsonpath *path)
{
    jp_block_t *b, *next;
    for (b = path->blocks; b; b = next) {
        next = b->next;
        db_free(db, b);
    }
    db_free(db, path->text);
    db_free(db, path);
}

void db_jsonpath_cache_clear(db_t *db)
{
    struct db_jsonpath *path, *next;
    for (path = db->jsonpaths; path; path = next) {
        next = path->next;
        path_free(db, path);
    }
    db->jsonpaths = NULL;
}

/* The parsed path of text, from the cache or parsed now: NULL with the
 * error (42601 for a syntax error, as PostgreSQL's input function). */
static struct db_jsonpath *parsed(db_t *db, const db_text_t *text, size_t offset)
{
    struct db_jsonpath *path, **link;
    jp_parser_t p;
    size_t n;
    for (link = &db->jsonpaths; (path = *link) != NULL; link = &path->next)
        if (path->size == text->size && !memcmp(path->text, text->data, text->size)) {
            *link = path->next;
            path->next = db->jsonpaths;
            db->jsonpaths = path;
            return path;
        }
    path = (struct db_jsonpath *)db_calloc(db, 1, sizeof(*path));
    if (!path) {
        db_alloc_error(db);
        return NULL;
    }
    path->text = (char *)db_alloc(db, text->size + 1);
    if (!path->text) {
        db_free(db, path);
        db_alloc_error(db);
        return NULL;
    }
    if (text->size) memcpy(path->text, text->data, text->size);
    path->text[text->size] = '\0';
    path->size = text->size;
    memset(&p, 0, sizeof(p));
    p.db = db;
    p.path = path;
    p.s = path->text;
    p.n = path->size;
    if (take_word(&p, "strict")) path->strict = 1;
    else if (!take_word(&p, "lax") && peek(&p) < 0) refuse(&p, "22P02", "invalid input syntax for type jsonpath");
    if (!p.bad) path->expr = parse_or(&p);
    if (!p.bad && !p.nomem && path->expr && peek(&p) >= 0) syntax(&p, "syntax error in jsonpath input");
    if (!p.bad && !p.nomem && path->expr) {
        path->answers[0] = literal(&p, "false", 5);
        path->answers[1] = literal(&p, "true", 4);
        path->answers[2] = literal(&p, "null", 4);
    }
    if (p.nomem || p.bad || !path->expr) {
        char message[200];
        path_free(db, path);
        if (p.nomem) {
            db_alloc_error(db);
            return NULL;
        }
        if (!p.bad) syntax(&p, "an invalid path");
        if (!memcmp(p.state, "42601", 5)) sprintf(message, "syntax error in jsonpath input: %.150s", p.why);
        else sprintf(message, "%.180s", p.why);
        db_fail_state(db, p.state, !memcmp(p.state, "42601", 5) ? DB_SYNTAX : DB_RANGE, offset, message);
        return NULL;
    }
    path->next = db->jsonpaths;
    db->jsonpaths = path;
    /* Keep a few. */
    for (link = &db->jsonpaths, n = 0; *link; link = &(*link)->next)
        if (++n == JP_CACHE_COUNT && (*link)->next) {
            struct db_jsonpath *rest, *next;
            for (rest = (*link)->next; rest; rest = next) {
                next = rest->next;
                path_free(db, rest);
            }
            (*link)->next = NULL;
            break;
        }
    return path;
}

/* ---- evaluation ---------------------------------------------------------- */

#define JP_OK 0
#define JP_ERR 1                   /* An error, in e->sqlstate and e->message. */
#define JP_FOUND 2                 /* Asked only whether an item comes, one came. */

typedef struct jp_made {
    struct jp_made *next;
} jp_made_t;

typedef struct jp_seq {
    db_jsonb_t *items;
    size_t count, room;
    db_jsonb_t own[4];
} jp_seq_t;

/* The document whose containers keyvalue's ids count in. */
typedef struct jp_base {
    int set;
    db_jsonb_t doc;
    unsigned long id;
} jp_base_t;

typedef struct jp_eval {
    db_t *db;
    const struct db_jsonpath *path;
    int strict, ignore, throws, hard, nomem, have_vars;
    db_jsonb_t root, vars, current;
    jp_base_t base;
    unsigned long next_id;
    long last;                     /* The subscripted array's last index; -2 outside a subscript. */
    unsigned depth;
    jp_made_t *made;
    char sqlstate[6];
    char message[200];
    char text[2][JP_NUMBER_ROOM + 2];  /* Last: not cleared for each evaluation. */
} jp_eval_t;

static void seq_init(jp_seq_t *q)
{
    q->items = q->own;
    q->count = 0;
    q->room = sizeof(q->own) / sizeof(q->own[0]);
}

static void seq_free(jp_eval_t *e, jp_seq_t *q)
{
    if (q->items != q->own) db_free(e->db, q->items);
    seq_init(q);
}

static int push(jp_eval_t *e, jp_seq_t *q, const db_jsonb_t *v)
{
    if (q->count == q->room) {
        db_jsonb_t *grown;
        grown = (db_jsonb_t *)db_alloc(e->db, 2 * q->room * sizeof(*grown));
        if (!grown) {
            e->nomem = e->hard = 1;
            return JP_ERR;
        }
        memcpy(grown, q->items, q->count * sizeof(*grown));
        if (q->items != q->own) db_free(e->db, q->items);
        q->items = grown;
        q->room *= 2;
    }
    q->items[q->count++] = *v;
    return JP_OK;
}

/* An error, thrown when errors are (no predicate then catches it). */
static int fail(jp_eval_t *e, const char *state, const char *message)
{
    memcpy(e->sqlstate, state, 5);
    e->sqlstate[5] = '\0';
    if (message != e->message) {
        strncpy(e->message, message, sizeof(e->message) - 1);
        e->message[sizeof(e->message) - 1] = '\0';
    }
    if (e->throws) e->hard = 1;
    return JP_ERR;
}

/* An error that is thrown whatever is asked. */
static int fail_hard(jp_eval_t *e, const char *state, const char *message)
{
    fail(e, state, message);
    e->hard = 1;
    return JP_ERR;
}

/* A value made here from its JSON text, kept until the evaluation ends. */
static int make(jp_eval_t *e, const char *json, size_t n, db_jsonb_t *out)
{
    unsigned char *doc;
    size_t size, at;
    jp_made_t *m;
    if (db_jsonb_encode(e->db, json, n, &doc, &size, &at) != DB_OK) {
        if (e->db->error.code == DB_NOMEM) {
            db_clear_error(e->db);
            e->nomem = e->hard = 1;
            return JP_ERR;
        }
        db_clear_error(e->db);
        return fail_hard(e, "XX000", "an invalid value made in jsonpath");
    }
    m = (jp_made_t *)db_alloc(e->db, sizeof(*m) + size);
    if (!m) {
        db_free(e->db, doc);
        e->nomem = e->hard = 1;
        return JP_ERR;
    }
    memcpy(m + 1, doc, size);
    db_free(e->db, doc);
    m->next = e->made;
    e->made = m;
    db_jsonb_root((const unsigned char *)(m + 1), size, out);
    return JP_OK;
}

static int container(const db_jsonb_t *v)
{
    return db_jsonb_kind(v) == DB_JSONB_ARRAY || db_jsonb_kind(v) == DB_JSONB_OBJECT;
}

/* A number's text as PostgreSQL's numeric prints it, in e->text[which]. */
static int number_text(jp_eval_t *e, const db_jsonb_t *v, int which, size_t *n)
{
    *n = db_jsonb_text(v, DB_JSONB_TEXT_SQL, e->text[which], JP_NUMBER_ROOM - 1);
    if (*n >= JP_NUMBER_ROOM - 1) return fail(e, "22003", "a number too long for jsonpath");
    e->text[which][*n] = '\0';
    return JP_OK;
}

/* A double as numeric reads one: fifteen significant digits, as
 * PostgreSQL's float8 to numeric writes them. */
static int make_double(jp_eval_t *e, double d, db_jsonb_t *out)
{
    char text[64];
    if (d != d || d > 1.7976931348623157e308 || d < -1.7976931348623157e308)
        return fail(e, "22003", "value overflows numeric format");
    if (d == 0) d = 0;
    sprintf(text, "%.15g", d);
    return make(e, text, strlen(text), out);
}

static int eval(jp_eval_t *e, const jp_node_t *x, jp_seq_t *out);
static int item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out, int unwrap);
static int predicate(jp_eval_t *e, const jp_node_t *x);

/* v at the end of a chain, or on through its accessors from next; with
 * no out the first item at the end answers (JP_FOUND). */
static int deliver(jp_eval_t *e, const jp_node_t *next, const db_jsonb_t *v, jp_seq_t *out)
{
    if (next) return item(e, next, v, out, !e->strict);
    return out ? push(e, out, v) : JP_FOUND;
}

/* Each element of an array through a, unwrapped no further. */
static int each_element(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out)
{
    db_jsonb_t x;
    size_t i, n;
    int status;
    n = db_jsonb_count(v);
    for (i = 0; i < n; i++) {
        (void)db_jsonb_element(v, i, &x);
        status = item(e, a, &x, out, 0);
        if (status != JP_OK) return status;
    }
    return JP_OK;
}

/* x's items fully into out, arrays unwrapped once in lax mode when asked. */
static int sequence(jp_eval_t *e, const jp_node_t *x, int unwrap, jp_seq_t *out)
{
    jp_seq_t raw;
    db_jsonb_t y;
    size_t i, k, n;
    int status;
    seq_init(out);
    if (!unwrap || e->strict) return eval(e, x, out);
    seq_init(&raw);
    status = eval(e, x, &raw);
    for (i = 0; status == JP_OK && i < raw.count; i++) {
        if (db_jsonb_kind(&raw.items[i]) != DB_JSONB_ARRAY) {
            status = push(e, out, &raw.items[i]);
            continue;
        }
        n = db_jsonb_count(&raw.items[i]);
        for (k = 0; status == JP_OK && k < n; k++) {
            (void)db_jsonb_element(&raw.items[i], k, &y);
            status = push(e, out, &y);
        }
    }
    seq_free(e, &raw);
    return status;
}

static const char *operator_name(int kind)
{
    switch (kind) {
    case JP_ADD: case JP_PLUS: return "+";
    case JP_SUB: case JP_MINUS: return "-";
    case JP_MUL: return "*";
    case JP_DIV: return "/";
    default: return "%";
    }
}

/* ---- arithmetic as PostgreSQL's numeric does it ------------------------- */

/* A number: its digits (values, the most significant first, none for
 * zero), its sign and its scale (the digits after the point). */
typedef struct jp_num {
    unsigned char *d;
    size_t n, scale;
    int negative;
} jp_num_t;

static int num_room(jp_eval_t *e, jp_num_t *x, size_t n)
{
    x->d = (unsigned char *)db_alloc(e->db, n + 1);
    if (!x->d) {
        e->nomem = e->hard = 1;
        return JP_ERR;
    }
    x->n = 0;
    return JP_OK;
}

static void num_free(jp_eval_t *e, jp_num_t *x)
{
    db_free(e->db, x->d);
    x->d = NULL;
}

/* A number's text, as numeric prints it, as a jp_num_t. */
static int num_of(jp_eval_t *e, const db_jsonb_t *v, int which, jp_num_t *x)
{
    const char *s;
    size_t n;
    int point;
    if (number_text(e, v, which, &n) != JP_OK || num_room(e, x, n) != JP_OK) return JP_ERR;
    s = e->text[which];
    x->negative = *s == '-';
    s += x->negative;
    x->scale = 0;
    for (point = 0; *s; s++) {
        if (*s == '.') {
            point = 1;
            continue;
        }
        if (x->n || *s != '0') x->d[x->n++] = (unsigned char)(*s - '0');
        x->scale += (size_t)point;
    }
    return JP_OK;
}

static void num_trim(jp_num_t *x)
{
    size_t k;
    for (k = 0; k < x->n && !x->d[k]; k++) {}
    if (k) {
        memmove(x->d, x->d + k, x->n - k);
        x->n -= k;
    }
}

/* |a| against |b|, both integers (their digits alone). */
static int num_cmp(const unsigned char *a, size_t na, const unsigned char *b, size_t nb)
{
    if (na != nb) return na < nb ? -1 : 1;
    return memcmp(a, b, na);
}

/* x's digits times 10^k into a new number. */
static int num_shift(jp_eval_t *e, const jp_num_t *x, size_t k, jp_num_t *out)
{
    if (num_room(e, out, x->n + k) != JP_OK) return JP_ERR;
    memcpy(out->d, x->d, x->n);
    out->n = x->n;
    if (x->n) {
        memset(out->d + x->n, 0, k);
        out->n += k;
    }
    out->negative = x->negative;
    out->scale = x->scale + k;
    return JP_OK;
}

/* |a| + |b| or |a| - |b| (|a| >= |b|) on digits, into out. */
static int num_addsub(jp_eval_t *e, const jp_num_t *a, const jp_num_t *b, int subtract, jp_num_t *out)
{
    size_t i, n;
    int carry, d;
    n = (a->n > b->n ? a->n : b->n) + 1;
    if (num_room(e, out, n) != JP_OK) return JP_ERR;
    carry = 0;
    for (i = 0; i < n; i++) {
        d = (i < a->n ? a->d[a->n - 1 - i] : 0) + (subtract ? -carry : carry);
        d += (subtract ? -1 : 1) * (i < b->n ? b->d[b->n - 1 - i] : 0);
        carry = subtract ? d < 0 : d > 9;
        d += subtract ? (d < 0 ? 10 : 0) : (d > 9 ? -10 : 0);
        out->d[n - 1 - i] = (unsigned char)d;
    }
    out->n = n;
    num_trim(out);
    return JP_OK;
}

/* a + b (or a - b) at the larger scale. */
static int num_add(jp_eval_t *e, const jp_num_t *a, const jp_num_t *b, int minus, jp_num_t *out)
{
    jp_num_t x, y;
    size_t scale;
    int bneg, status;
    scale = a->scale > b->scale ? a->scale : b->scale;
    if (num_shift(e, a, scale - a->scale, &x) != JP_OK) return JP_ERR;
    if (num_shift(e, b, scale - b->scale, &y) != JP_OK) {
        num_free(e, &x);
        return JP_ERR;
    }
    bneg = y.negative != minus;
    if (x.negative == bneg) {
        status = num_addsub(e, &x, &y, 0, out);
        out->negative = x.negative;
    } else if (num_cmp(x.d, x.n, y.d, y.n) >= 0) {
        status = num_addsub(e, &x, &y, 1, out);
        out->negative = x.negative;
    } else {
        status = num_addsub(e, &y, &x, 1, out);
        out->negative = bneg;
    }
    out->scale = scale;
    num_free(e, &x);
    num_free(e, &y);
    return status;
}

static int num_mul(jp_eval_t *e, const jp_num_t *a, const jp_num_t *b, jp_num_t *out)
{
    unsigned long *acc;
    size_t i, k, n;
    n = a->n + b->n;
    acc = (unsigned long *)db_calloc(e->db, n + 1, sizeof(*acc));
    if (!acc || num_room(e, out, n) != JP_OK) {
        db_free(e->db, acc);
        e->nomem = e->hard = 1;
        return JP_ERR;
    }
    /* Digit i of a and k of b weigh in at i + k + 1 of the n. */
    for (i = 0; i < a->n; i++)
        for (k = 0; k < b->n; k++) acc[i + k + 1] += (unsigned long)a->d[i] * b->d[k];
    for (i = n; i > 0; i--) {
        acc[i - 1] += acc[i] / 10;
        acc[i] %= 10;
    }
    for (i = 0; i < n; i++) out->d[i] = (unsigned char)acc[i];
    out->n = n;
    db_free(e->db, acc);
    out->negative = a->negative != b->negative;
    out->scale = a->scale + b->scale;
    num_trim(out);
    return JP_OK;
}

/* The integer quotient of the integers a / b (b not zero), truncated; the
 * remainder into rem when asked. */
static int num_divide(jp_eval_t *e, const jp_num_t *a, const jp_num_t *b, jp_num_t *q, jp_num_t *rem)
{
    unsigned char *r;
    size_t i, rn;
    int digit;
    if (num_room(e, q, a->n) != JP_OK) return JP_ERR;
    r = (unsigned char *)db_alloc(e->db, b->n + 2);
    if (!r) {
        num_free(e, q);
        e->nomem = e->hard = 1;
        return JP_ERR;
    }
    rn = 0;
    for (i = 0; i < a->n; i++) {
        /* r = r * 10 + the next digit, then as many b off as go. */
        if (rn || a->d[i]) r[rn++] = a->d[i];
        for (digit = 0; num_cmp(r, rn, b->d, b->n) >= 0; digit++) {
            size_t k;
            int borrow, d;
            borrow = 0;
            for (k = 0; k < rn; k++) {
                d = r[rn - 1 - k] - borrow - (k < b->n ? b->d[b->n - 1 - k] : 0);
                borrow = d < 0;
                r[rn - 1 - k] = (unsigned char)(d + (borrow ? 10 : 0));
            }
            for (k = 0; k < rn && !r[k]; k++) {}
            memmove(r, r + k, rn - k);
            rn -= k;
        }
        q->d[q->n++] = (unsigned char)digit;
    }
    num_trim(q);
    q->scale = 0;
    q->negative = a->negative != b->negative;
    if (rem) {
        if (num_room(e, rem, rn) != JP_OK) {
            db_free(e->db, r);
            num_free(e, q);
            return JP_ERR;
        }
        memcpy(rem->d, r, rn);
        rem->n = rn;
        rem->negative = a->negative;
        rem->scale = 0;
    }
    db_free(e->db, r);
    return JP_OK;
}

/* PostgreSQL's base-10000 weight and first digit of x. */
static void num_weight(const jp_num_t *x, long *weight, int *first)
{
    long top;
    size_t i, k;
    if (!x->n) {
        *weight = 0;
        *first = 0;
        return;
    }
    top = (long)x->n - 1 - (long)x->scale;
    *weight = top >= 0 ? top / 4 : -((-top + 3) / 4);
    k = (size_t)(top - 4 * *weight + 1);
    *first = 0;
    for (i = 0; i < k; i++) *first = *first * 10 + (i < x->n ? x->d[i] : 0);
}

/* a / b as PostgreSQL's numeric: at least sixteen significant digits, no
 * fewer than either scale, rounded half away from zero. */
static int num_div(jp_eval_t *e, const jp_num_t *a, const jp_num_t *b, jp_num_t *out)
{
    jp_num_t n, d, q;
    long w1, w2, qweight, rscale;
    int f1, f2, status;
    size_t i;
    num_weight(a, &w1, &f1);
    num_weight(b, &w2, &f2);
    qweight = w1 - w2 - (f1 <= f2);
    rscale = 16 - qweight * 4;
    if (rscale < (long)a->scale) rscale = (long)a->scale;
    if (rscale < (long)b->scale) rscale = (long)b->scale;
    if (rscale < 0) rscale = 0;
    if (rscale > 1000) rscale = 1000;
    /* a's digits times 10^(b's scale + rscale + 1) over b's times 10^(a's
     * scale): the quotient with one more digit, to round by. */
    if (num_shift(e, a, b->scale + (size_t)rscale + 1, &n) != JP_OK) return JP_ERR;
    if (num_shift(e, b, a->scale, &d) != JP_OK) {
        num_free(e, &n);
        return JP_ERR;
    }
    status = num_divide(e, &n, &d, &q, NULL);
    num_free(e, &n);
    num_free(e, &d);
    if (status != JP_OK) return JP_ERR;
    if (q.n && q.d[q.n - 1] >= 5) {
        for (i = q.n - 1; i > 0 && q.d[i - 1] == 9; i--) q.d[i - 1] = 0;
        if (i) q.d[i - 1]++;
        else {
            /* All nines: one more digit in front. */
            unsigned char *grown;
            grown = (unsigned char *)db_alloc(e->db, q.n + 2);
            if (!grown) {
                num_free(e, &q);
                e->nomem = e->hard = 1;
                return JP_ERR;
            }
            grown[0] = 1;
            memset(grown + 1, 0, q.n);
            db_free(e->db, q.d);
            q.d = grown;
            q.n++;
        }
    }
    if (q.n) q.n--;
    num_trim(&q);
    q.scale = (size_t)rscale;
    *out = q;
    return JP_OK;
}

/* a % b: a's sign, the larger scale. */
static int num_mod(jp_eval_t *e, const jp_num_t *a, const jp_num_t *b, jp_num_t *out)
{
    jp_num_t x, y, q;
    size_t scale;
    int status;
    scale = a->scale > b->scale ? a->scale : b->scale;
    if (num_shift(e, a, scale - a->scale, &x) != JP_OK) return JP_ERR;
    if (num_shift(e, b, scale - b->scale, &y) != JP_OK) {
        num_free(e, &x);
        return JP_ERR;
    }
    status = num_divide(e, &x, &y, &q, out);
    num_free(e, &x);
    num_free(e, &y);
    if (status != JP_OK) return JP_ERR;
    num_free(e, &q);
    out->scale = scale;
    return JP_OK;
}

/* A number as numeric prints it, as a value. */
static int num_make(jp_eval_t *e, const jp_num_t *x, db_jsonb_t *made)
{
    char *text;
    size_t k, i, whole;
    int status;
    text = (char *)db_alloc(e->db, x->n + x->scale + 4);
    if (!text) {
        e->nomem = e->hard = 1;
        return JP_ERR;
    }
    k = 0;
    if (x->negative && x->n) text[k++] = '-';
    whole = x->n > x->scale ? x->n - x->scale : 0;
    if (!whole) text[k++] = '0';
    for (i = 0; i < whole; i++) text[k++] = (char)('0' + x->d[i]);
    if (x->scale) {
        text[k++] = '.';
        for (i = 0; i < x->scale; i++)
            text[k++] = x->scale - i > x->n ? '0' : (char)('0' + x->d[x->n - (x->scale - i)]);
    }
    status = make(e, text, k, made);
    db_free(e->db, text);
    return status;
}

/* Two numbers' sum, difference, product, quotient or remainder. */
static int compute(jp_eval_t *e, int kind, const db_jsonb_t *l, const db_jsonb_t *r, db_jsonb_t *out)
{
    jp_num_t a, b, c;
    int status;
    if (num_of(e, l, 0, &a) != JP_OK) return JP_ERR;
    if (num_of(e, r, 1, &b) != JP_OK) {
        num_free(e, &a);
        return JP_ERR;
    }
    c.d = NULL;
    if ((kind == JP_DIV || kind == JP_MOD) && !b.n) status = fail(e, "22012", "division by zero");
    else if (kind == JP_ADD || kind == JP_SUB) status = num_add(e, &a, &b, kind == JP_SUB, &c);
    else if (kind == JP_MUL) status = num_mul(e, &a, &b, &c);
    else if (kind == JP_DIV) status = num_div(e, &a, &b, &c);
    else status = num_mod(e, &a, &b, &c);
    if (status == JP_OK) status = num_make(e, &c, out);
    num_free(e, &a);
    num_free(e, &b);
    num_free(e, &c);
    return status;
}

static int arithmetic(jp_eval_t *e, const jp_node_t *x, jp_seq_t *out)
{
    jp_seq_t l, r;
    db_jsonb_t made;
    int status;
    seq_init(&l);
    seq_init(&r);
    status = sequence(e, x->left, 1, &l);
    if (status == JP_OK) status = sequence(e, x->right, 1, &r);
    if (status == JP_OK && (l.count != 1 || db_jsonb_kind(&l.items[0]) != DB_JSONB_NUMBER)) {
        sprintf(e->message, "left operand of jsonpath operator %s is not a single numeric value",
                operator_name(x->kind));
        status = fail(e, "22038", e->message);
    }
    if (status == JP_OK && (r.count != 1 || db_jsonb_kind(&r.items[0]) != DB_JSONB_NUMBER)) {
        sprintf(e->message, "right operand of jsonpath operator %s is not a single numeric value",
                operator_name(x->kind));
        status = fail(e, "22038", e->message);
    }
    if (status == JP_OK) status = compute(e, x->kind, &l.items[0], &r.items[0], &made);
    seq_free(e, &l);
    seq_free(e, &r);
    return status == JP_OK ? deliver(e, x->next, &made, out) : status;
}

/* A number with its sign changed. */
static int negated(jp_eval_t *e, const db_jsonb_t *v, db_jsonb_t *out)
{
    char *text;
    size_t n;
    if (number_text(e, v, 0, &n) != JP_OK) return JP_ERR;
    text = e->text[0];
    if (text[0] == '-') return make(e, text + 1, n - 1, out);
    if (strspn(text, "0.") == n) return make(e, text, n, out);
    memmove(text + 1, text, n);
    text[0] = '-';
    return make(e, text, n + 1, out);
}

static int unary(jp_eval_t *e, const jp_node_t *x, jp_seq_t *out)
{
    jp_seq_t q;
    db_jsonb_t made;
    size_t i;
    int status;
    status = sequence(e, x->left, 1, &q);
    for (i = 0; status == JP_OK && i < q.count; i++) {
        if (db_jsonb_kind(&q.items[i]) != DB_JSONB_NUMBER) {
            /* Asked only whether one comes, others are passed over. */
            if (!out && !x->next) continue;
            sprintf(e->message, "operand of unary jsonpath operator %s is not a numeric value", operator_name(x->kind));
            status = fail(e, "2203B", e->message);
            break;
        }
        if (!out && !x->next) {
            status = JP_FOUND;
            break;
        }
        if (x->kind == JP_PLUS) status = deliver(e, x->next, &q.items[i], out);
        else if ((status = negated(e, &q.items[i], &made)) == JP_OK) status = deliver(e, x->next, &made, out);
    }
    seq_free(e, &q);
    return status;
}

/* A subscript's value: one number, toward zero, in int4's range. */
static int subscript(jp_eval_t *e, const jp_node_t *x, long *out)
{
    jp_seq_t q;
    double d;
    size_t n;
    int status;
    status = sequence(e, x, 0, &q);
    if (status == JP_OK && (q.count != 1 || db_jsonb_kind(&q.items[0]) != DB_JSONB_NUMBER))
        status = fail(e, "22033", "jsonpath array subscript is not a single numeric value");
    if (status == JP_OK) status = number_text(e, &q.items[0], 0, &n);
    seq_free(e, &q);
    if (status != JP_OK) return status;
    d = strtod(e->text[0], NULL);
    d = d < 0 ? ceil(d) : floor(d);
    if (d > 2147483647.0 || d < -2147483648.0)
        return fail(e, "22033", "jsonpath array subscript is out of integer range");
    *out = (long)d;
    return JP_OK;
}

static int index_item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out)
{
    db_jsonb_t x;
    size_t k, size;
    long lo, hi, i, saved;
    int array, status;
    array = db_jsonb_kind(v) == DB_JSONB_ARRAY;
    if (!array && e->strict)
        return e->ignore ? JP_OK : fail(e, "22039", "jsonpath array accessor can only be applied to an array");
    size = array ? db_jsonb_count(v) : 1;
    saved = e->last;
    e->last = (long)size - 1;
    status = JP_OK;
    for (k = 0; status == JP_OK && k < a->count; k++) {
        status = subscript(e, a->subscripts[2 * k], &lo);
        hi = lo;
        if (status == JP_OK && a->subscripts[2 * k + 1]) status = subscript(e, a->subscripts[2 * k + 1], &hi);
        if (status != JP_OK) break;
        if (!e->ignore && (lo < 0 || lo > hi || hi >= (long)size)) {
            status = fail(e, "22033", "jsonpath array subscript is out of bounds");
            break;
        }
        if (lo < 0) lo = 0;
        if (hi >= (long)size) hi = (long)size - 1;
        for (i = lo; status == JP_OK && i <= hi; i++) {
            if (!array) x = *v;
            else (void)db_jsonb_element(v, (size_t)i, &x);
            status = deliver(e, a->next, &x, out);
        }
    }
    e->last = saved;
    return status;
}

/* .**'s levels from level on, below v. */
static int any_levels(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, unsigned long level, jp_seq_t *out)
{
    db_jsonb_t x;
    db_text_t key;
    size_t i, n;
    int status, saved;
    if (level > a->last) return JP_OK;
    if (++e->depth > JP_MAX_RUN) return fail_hard(e, "54001", "jsonpath evaluation is nested too deeply");
    n = db_jsonb_count(v);
    status = JP_OK;
    for (i = 0; status == JP_OK && i < n; i++) {
        if (db_jsonb_kind(v) == DB_JSONB_OBJECT) (void)db_jsonb_member_sorted(v, i, &key, &x);
        else (void)db_jsonb_element(v, i, &x);
        if (level >= a->first || (a->first == JP_LEVEL_LAST && a->last == JP_LEVEL_LAST && !container(&x))) {
            saved = e->ignore;
            e->ignore = 1;
            status = deliver(e, a->next, &x, out);
            e->ignore = saved;
        }
        if (status == JP_OK && level < a->last && container(&x)) status = any_levels(e, a, &x, level + 1, out);
    }
    e->depth--;
    return status;
}

static int any_item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out)
{
    int status, saved;
    status = JP_OK;
    if (a->first == 0) {
        saved = e->ignore;
        e->ignore = 1;
        status = deliver(e, a->next, v, out);
        e->ignore = saved;
        if (status == JP_FOUND || (status == JP_ERR && e->hard)) return status;
    }
    /* Below a container PostgreSQL goes on past an error at level 0 that
     * it does not throw, and forgets it. */
    return container(v) ? any_levels(e, a, v, 1, out) : status;
}

static int key_item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out, int unwrap)
{
    db_jsonb_t x;
    if (db_jsonb_kind(v) == DB_JSONB_OBJECT) {
        if (db_jsonb_member(v, a->text.data, a->text.size, &x)) return deliver(e, a->next, &x, out);
        if (e->ignore) return JP_OK;
        sprintf(e->message, "JSON object does not contain key \"%.*s\"", (int)(a->text.size > 120 ? 120 : a->text.size),
                a->text.data);
        return fail(e, "2203A", e->message);
    }
    if (unwrap && db_jsonb_kind(v) == DB_JSONB_ARRAY) return each_element(e, a, v, out);
    return e->ignore ? JP_OK : fail(e, "2203A", "jsonpath member accessor can only be applied to an object");
}

static int any_key_item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out, int unwrap)
{
    db_jsonb_t x;
    db_text_t key;
    size_t i, n;
    int status;
    if (db_jsonb_kind(v) == DB_JSONB_OBJECT) {
        n = db_jsonb_count(v);
        for (i = 0; i < n; i++) {
            (void)db_jsonb_member_sorted(v, i, &key, &x);
            if ((status = deliver(e, a->next, &x, out)) != JP_OK) return status;
        }
        return JP_OK;
    }
    if (unwrap && db_jsonb_kind(v) == DB_JSONB_ARRAY) return each_element(e, a, v, out);
    return e->ignore ? JP_OK : fail(e, "2203C", "jsonpath wildcard member accessor can only be applied to an object");
}

static int any_index_item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out)
{
    db_jsonb_t x;
    size_t i, n;
    int status;
    if (db_jsonb_kind(v) == DB_JSONB_ARRAY) {
        n = db_jsonb_count(v);
        for (i = 0; i < n; i++) {
            (void)db_jsonb_element(v, i, &x);
            if ((status = deliver(e, a->next, &x, out)) != JP_OK) return status;
        }
        return JP_OK;
    }
    if (!e->strict) return deliver(e, a->next, v, out);
    return e->ignore ? JP_OK : fail(e, "22039", "jsonpath wildcard array accessor can only be applied to an array");
}

/* ---- keyvalue's ids ------------------------------------------------------ */

static size_t pad4(size_t at)
{
    return (at + 3) & ~(size_t)3;
}

/* A number's bytes in PostgreSQL's jsonb: a numeric with a 4-byte varlena
 * header, a short (2) or long (4) numeric header, two bytes a base-10000
 * digit, zeros at either end left out. */
static size_t pg_numeric_bytes(jp_eval_t *e, const db_jsonb_t *v)
{
    const char *text, *point;
    size_t n, ilen, flen, i, groups, group, first, last;
    long weight;
    int any;
    if (number_text(e, v, 1, &n) != JP_OK) return 8;
    text = e->text[1] + (e->text[1][0] == '-');
    point = strchr(text, '.');
    ilen = point ? (size_t)(point - text) : strlen(text);
    flen = point ? strlen(point + 1) : 0;
    groups = (ilen + 3) / 4;
    first = last = 0;
    any = 0;
    for (i = 0; i < ilen + flen; i++) {
        char c;
        c = i < ilen ? text[i] : point[1 + i - ilen];
        if (c == '0') continue;
        group = i < ilen ? groups - 1 - (ilen - 1 - i) / 4 : groups + (i - ilen) / 4;
        if (!any || group < first) first = group;
        if (!any || group > last) last = group;
        any = 1;
    }
    weight = any ? (long)groups - 1 - (long)first : 0;
    n = any ? last - first + 1 : 0;
    return (flen <= 63 && weight <= 63 && weight >= -64 ? 6 : 8) + 2 * n;
}

/* PostgreSQL's place for v from at: the place past it; *found the start
 * of the container at target, when v holds it. */
static size_t pg_place(jp_eval_t *e, const db_jsonb_t *v, size_t at, const unsigned char *target, size_t *found)
{
    db_jsonb_t x;
    db_text_t key;
    size_t i, n;
    int object;
    if (db_jsonb_kind(v) == DB_JSONB_STRING) {
        (void)db_jsonb_scalar(v, &key);
        return at + key.size;
    }
    if (db_jsonb_kind(v) == DB_JSONB_NUMBER) return pad4(at) + pg_numeric_bytes(e, v);
    if (!container(v)) return at;
    at = pad4(at);
    if (v->at == target) *found = at;
    object = db_jsonb_kind(v) == DB_JSONB_OBJECT;
    n = db_jsonb_count(v);
    at += 4 + 4 * (object ? 2 * n : n);
    if (object)
        for (i = 0; i < n; i++) {
            (void)db_jsonb_member_sorted(v, i, &key, &x);
            at += key.size;
        }
    for (i = 0; i < n && *found == (size_t)-1; i++) {
        if (object) (void)db_jsonb_member_sorted(v, i, &key, &x);
        else (void)db_jsonb_element(v, i, &x);
        at = pg_place(e, &x, at, target, found);
    }
    return at;
}

/* The id keyvalue gives the object v: its offset in its base document
 * and, ten billion times over, the document's number; as text. */
static void object_id(jp_eval_t *e, const db_jsonb_t *v, char *out)
{
    size_t found;
    found = (size_t)-1;
    if (e->base.set) (void)pg_place(e, &e->base.doc, 0, v->at, &found);
    if (found == (size_t)-1) found = 0;
    if (e->base.id) sprintf(out, "%lu%010lu", e->base.id, (unsigned long)found);
    else sprintf(out, "%lu", (unsigned long)found);
}

static int keyvalue_item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out)
{
    db_jsonb_t x, pair;
    db_text_t key;
    jp_base_t saved;
    char id[48], *json;
    size_t i, n, k, room;
    int status;
    if (db_jsonb_kind(v) != DB_JSONB_OBJECT)
        return fail(e, "2203C", "jsonpath item method .keyvalue() can only be applied to an object");
    object_id(e, v, id);
    n = db_jsonb_count(v);
    for (i = 0; i < n; i++) {
        (void)db_jsonb_member_sorted(v, i, &key, &x);
        room = 40 + strlen(id) + 6 * key.size + db_jsonb_text(&x, DB_JSONB_TEXT_DOCUMENT, NULL, 0);
        json = (char *)db_alloc(e->db, room);
        if (!json) {
            e->nomem = e->hard = 1;
            return JP_ERR;
        }
        memcpy(json, "{\"id\":", 6);
        k = 6;
        k += strlen(strcpy(json + k, id));
        memcpy(json + k, ",\"key\":", 7);
        k += 7;
        k += json_string(key.data, key.size, json + k);
        memcpy(json + k, ",\"value\":", 9);
        k += 9;
        k += db_jsonb_text(&x, DB_JSONB_TEXT_DOCUMENT, json + k, room - k);
        json[k++] = '}';
        status = make(e, json, k, &pair);
        db_free(e->db, json);
        if (status != JP_OK) return status;
        saved = e->base;
        e->base.set = 1;
        e->base.doc = pair;
        e->base.id = e->next_id++;
        status = deliver(e, a->next, &pair, out);
        e->base = saved;
        if (status != JP_OK) return status;
    }
    return JP_OK;
}

/* The numeric methods' result (and .double()'s of a string), in made. */
static int number_method(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, db_jsonb_t *made)
{
    const char *mname;
    char *text, *end;
    size_t n, i;
    double d;
    mname = method_names[a->method];
    if (a->method == JM_DOUBLE && db_jsonb_kind(v) == DB_JSONB_STRING) {
        db_text_t t;
        (void)db_jsonb_scalar(v, &t);
        text = e->text[0];
        n = t.size < JP_NUMBER_ROOM ? t.size : JP_NUMBER_ROOM;
        memcpy(text, t.data, n);
        text[n] = '\0';
        d = strtod(text, &end);
        while (blank((unsigned char)*end) || *end == '\v') end++;
        if (!n || end == text || end != text + n || t.size >= JP_NUMBER_ROOM || d != d ||
            d > 1.7976931348623157e308 || d < -1.7976931348623157e308) {
            sprintf(e->message, "string argument of jsonpath item method .%s() is not a valid representation of a "
                    "double precision number", mname);
            return fail(e, "22036", e->message);
        }
        return make_double(e, d, made);
    }
    if (db_jsonb_kind(v) != DB_JSONB_NUMBER) {
        sprintf(e->message, a->method == JM_DOUBLE ?
                "jsonpath item method .%s() can only be applied to a string or numeric value" :
                "jsonpath item method .%s() can only be applied to a numeric value", mname);
        return fail(e, "22036", e->message);
    }
    if (number_text(e, v, 0, &n) != JP_OK) return JP_ERR;
    text = e->text[0];
    if (a->method == JM_DOUBLE) {
        /* The number itself, if a double holds it. */
        d = strtod(text, NULL);
        if (d != d || d > 1.7976931348623157e308 || d < -1.7976931348623157e308 ||
            (d == 0 && strspn(text, "-0.") != n)) {
            sprintf(e->message, "numeric argument of jsonpath item method .%s() is out of range for type double "
                    "precision", mname);
            return fail(e, "22036", e->message);
        }
        *made = *v;
        return JP_OK;
    }
    if (a->method == JM_ABS) return text[0] == '-' ? make(e, text + 1, n - 1, made) : make(e, text, n, made);
    /* floor and ceiling: the integer part, one further from zero where a
     * fraction was cut off on the side that wants it. */
    {
        char *digits, *point;
        int fraction, negative;
        negative = text[0] == '-';
        digits = text + negative;
        point = strchr(digits, '.');
        fraction = point && strspn(point + 1, "0") != strlen(point + 1);
        if (point) *point = '\0';
        n = strlen(digits);
        if (fraction && (a->method == JM_FLOOR) == negative) {
            for (i = n; i > 0 && digits[i - 1] == '9'; i--) digits[i - 1] = '0';
            if (i) digits[i - 1]++;
            else {
                memmove(digits + 1, digits, n + 1);
                digits[0] = '1';
                n++;
            }
        }
        if (strspn(digits, "0") == n) return make(e, "0", 1, made);
        return make(e, text, (size_t)negative + n, made);
    }
}

static int method_item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out, int unwrap)
{
    static const char *const types[] = {"\"null\"", "\"boolean\"", "\"boolean\"", "\"number\"", "\"string\"",
                                        "\"array\"", "\"object\""};
    db_jsonb_t made;
    char text[32];
    size_t n;
    int status;
    switch (a->method) {
    case JM_TYPE:
        status = make(e, types[db_jsonb_kind(v)], strlen(types[db_jsonb_kind(v)]), &made);
        return status == JP_OK ? deliver(e, a->next, &made, out) : status;
    case JM_SIZE:
        if (db_jsonb_kind(v) != DB_JSONB_ARRAY) {
            if (e->strict)
                return e->ignore ? JP_OK :
                       fail(e, "22039", "jsonpath item method .size() can only be applied to an array");
            n = 1;
        } else n = db_jsonb_count(v);
        sprintf(text, "%lu", (unsigned long)n);
        status = make(e, text, strlen(text), &made);
        return status == JP_OK ? deliver(e, a->next, &made, out) : status;
    default:
        if (unwrap && db_jsonb_kind(v) == DB_JSONB_ARRAY) return each_element(e, a, v, out);
        if (a->method == JM_KEYVALUE) return keyvalue_item(e, a, v, out);
        status = number_method(e, a, v, &made);
        return status == JP_OK ? deliver(e, a->next, &made, out) : status;
    }
}

static int filter_item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out, int unwrap)
{
    db_jsonb_t saved;
    int answer;
    if (unwrap && db_jsonb_kind(v) == DB_JSONB_ARRAY) return each_element(e, a, v, out);
    saved = e->current;
    e->current = *v;
    answer = predicate(e, a->left);
    e->current = saved;
    if (answer == JPB_ABORT) return JP_ERR;
    return answer == JPB_TRUE ? deliver(e, a->next, v, out) : JP_OK;
}

/* One accessor over one item: its items on through the rest. */
static int item(jp_eval_t *e, const jp_node_t *a, const db_jsonb_t *v, jp_seq_t *out, int unwrap)
{
    int status;
    if (++e->depth > JP_MAX_RUN) return fail_hard(e, "54001", "jsonpath evaluation is nested too deeply");
    switch (a->kind) {
    case JP_KEY: status = key_item(e, a, v, out, unwrap); break;
    case JP_ANY_KEY: status = any_key_item(e, a, v, out, unwrap); break;
    case JP_ANY_INDEX: status = any_index_item(e, a, v, out); break;
    case JP_INDEX: status = index_item(e, a, v, out); break;
    case JP_ANY: status = any_item(e, a, v, out); break;
    case JP_FILTER: status = filter_item(e, a, v, out, unwrap); break;
    case JP_METHOD: status = method_item(e, a, v, out, unwrap); break;
    default: status = fail_hard(e, "XX000", "an unexpected jsonpath accessor");
    }
    e->depth--;
    return status;
}

/* x's items (x heads a chain), on through its accessors into out. */
static int eval(jp_eval_t *e, const jp_node_t *x, jp_seq_t *out)
{
    jp_base_t saved;
    db_jsonb_t v;
    char text[32];
    int status;
    switch (x->kind) {
    case JP_ROOT:
        saved = e->base;
        e->base.set = container(&e->root);
        e->base.doc = e->root;
        e->base.id = 0;
        status = deliver(e, x->next, &e->root, out);
        e->base = saved;
        return status;
    case JP_CURRENT:
        v = e->current;
        return deliver(e, x->next, &v, out);
    case JP_VARIABLE:
        if (!e->have_vars || !db_jsonb_member(&e->vars, x->text.data, x->text.size, &v)) {
            sprintf(e->message, "could not find jsonpath variable \"%.*s\"",
                    (int)(x->text.size > 120 ? 120 : x->text.size), x->text.data);
            return fail_hard(e, "42704", e->message);
        }
        saved = e->base;
        e->base.set = 1;
        e->base.doc = e->vars;
        e->base.id = 1;
        status = deliver(e, x->next, &v, out);
        e->base = saved;
        return status;
    case JP_LAST:
        if (e->last < -1) return fail_hard(e, "XX000", "evaluating jsonpath LAST outside of array subscript");
        sprintf(text, "%ld", e->last);
        status = make(e, text, strlen(text), &v);
        return status == JP_OK ? deliver(e, x->next, &v, out) : status;
    case JP_LITERAL:
        v = x->value;
        return deliver(e, x->next, &v, out);
    case JP_ADD: case JP_SUB: case JP_MUL: case JP_DIV: case JP_MOD:
        return arithmetic(e, x, out);
    case JP_PLUS: case JP_MINUS:
        return unary(e, x, out);
    default:
        /* A predicate as a value: true, false, or null for unknown. */
        status = predicate(e, x);
        if (status == JPB_ABORT) return JP_ERR;
        v = e->path->answers[status == JPB_TRUE ? 1 : status == JPB_FALSE ? 0 : 2]->value;
        return deliver(e, x->next, &v, out);
    }
}

/* Two values compared as jsonpath compares them. */
static int compare_items(int kind, const db_jsonb_t *a, const db_jsonb_t *b)
{
    int ta, tb, cmp;
    ta = db_jsonb_kind(a) == DB_JSONB_TRUE ? DB_JSONB_FALSE : (int)db_jsonb_kind(a);
    tb = db_jsonb_kind(b) == DB_JSONB_TRUE ? DB_JSONB_FALSE : (int)db_jsonb_kind(b);
    if (ta != tb) {
        if (ta == DB_JSONB_NULL || tb == DB_JSONB_NULL) return kind == JP_NE ? JPB_TRUE : JPB_FALSE;
        return JPB_UNKNOWN;
    }
    switch (ta) {
    case DB_JSONB_NULL:
        cmp = 0;
        break;
    case DB_JSONB_FALSE:
        cmp = (db_jsonb_kind(a) == DB_JSONB_TRUE) - (db_jsonb_kind(b) == DB_JSONB_TRUE);
        break;
    case DB_JSONB_NUMBER:
        cmp = db_jsonb_compare(a, b);
        break;
    case DB_JSONB_STRING: {
        /* By code point, as PostgreSQL's jsonpath compares UTF-8. */
        db_text_t x, y;
        (void)db_jsonb_scalar(a, &x);
        (void)db_jsonb_scalar(b, &y);
        cmp = memcmp(x.data, y.data, x.size < y.size ? x.size : y.size);
        if (!cmp) cmp = (x.size > y.size) - (x.size < y.size);
        break;
    }
    default:
        return JPB_UNKNOWN;
    }
    switch (kind) {
    case JP_EQ: return cmp == 0 ? JPB_TRUE : JPB_FALSE;
    case JP_NE: return cmp != 0 ? JPB_TRUE : JPB_FALSE;
    case JP_LT: return cmp < 0 ? JPB_TRUE : JPB_FALSE;
    case JP_LE: return cmp <= 0 ? JPB_TRUE : JPB_FALSE;
    case JP_GT: return cmp > 0 ? JPB_TRUE : JPB_FALSE;
    default: return cmp >= 0 ? JPB_TRUE : JPB_FALSE;
    }
}

/* An error under a predicate makes it unknown, unless it is one no
 * predicate catches. */
static int caught(jp_eval_t *e)
{
    return e->hard ? JPB_ABORT : JPB_UNKNOWN;
}

/* An operand's items for a predicate, its errors not thrown. */
static int operand(jp_eval_t *e, const jp_node_t *x, int unwrap, jp_seq_t *out)
{
    int status, throws;
    throws = e->throws;
    e->throws = 0;
    status = sequence(e, x, unwrap, out);
    e->throws = throws;
    if (status == JP_OK) return JPB_TRUE;
    seq_free(e, out);
    return caught(e);
}

/* One left item against one right one (or the pattern). */
static int pair(jp_eval_t *e, const jp_node_t *x, const db_jsonb_t *l, const db_jsonb_t *r)
{
    db_text_t a, b;
    int matched;
    if (JP_COMPARISON(x->kind)) return compare_items(x->kind, l, r);
    if (db_jsonb_kind(l) != DB_JSONB_STRING) return JPB_UNKNOWN;
    (void)db_jsonb_scalar(l, &a);
    if (x->kind == JP_STARTS_WITH) {
        if (db_jsonb_kind(r) != DB_JSONB_STRING) return JPB_UNKNOWN;
        (void)db_jsonb_scalar(r, &b);
        return a.size >= b.size && !memcmp(a.data, b.data, b.size) ? JPB_TRUE : JPB_FALSE;
    }
    if (db_regex_jsonpath(e->db, &x->text, &x->flags, &a, &matched) != DB_OK) {
        if (e->db->error.code == DB_NOMEM) {
            db_clear_error(e->db);
            e->nomem = e->hard = 1;
            return JPB_ABORT;
        }
        db_clear_error(e->db);
        return JPB_UNKNOWN;
    }
    return matched ? JPB_TRUE : JPB_FALSE;
}

/* A comparison, starts with or like_regex over every pair of items: in lax
 * mode true at the first true pair, else unknown if a pair was; in strict
 * mode unknown at the first unknown pair, else true if a pair was. */
static int any_pair(jp_eval_t *e, const jp_node_t *x)
{
    jp_seq_t l, r;
    size_t i, k, rights;
    int status, found, unknown;
    seq_init(&l);
    seq_init(&r);
    status = operand(e, x->left, 1, &l);
    if (status != JPB_TRUE) return status;
    if (x->kind != JP_LIKE_REGEX) {
        status = operand(e, x->right, x->kind != JP_STARTS_WITH, &r);
        if (status != JPB_TRUE) {
            seq_free(e, &l);
            return status;
        }
    }
    rights = x->kind == JP_LIKE_REGEX ? 1 : r.count;
    found = unknown = 0;
    status = JPB_FALSE;
    for (i = 0; i < l.count && status == JPB_FALSE; i++)
        for (k = 0; k < rights; k++) {
            int answer;
            answer = pair(e, x, &l.items[i], x->kind == JP_LIKE_REGEX ? NULL : &r.items[k]);
            if (answer == JPB_ABORT || (answer == JPB_UNKNOWN && e->strict) || (answer == JPB_TRUE && !e->strict)) {
                status = answer;
                break;
            }
            if (answer == JPB_UNKNOWN) unknown = 1;
            if (answer == JPB_TRUE) found = 1;
        }
    seq_free(e, &l);
    seq_free(e, &r);
    if (status != JPB_FALSE) return status;
    return found ? JPB_TRUE : unknown ? JPB_UNKNOWN : JPB_FALSE;
}

static int predicate(jp_eval_t *e, const jp_node_t *x)
{
    jp_seq_t q;
    int l, r, throws;
    if (++e->depth > JP_MAX_RUN) {
        fail_hard(e, "54001", "jsonpath evaluation is nested too deeply");
        return JPB_ABORT;
    }
    switch (x->kind) {
    case JP_AND:
        l = predicate(e, x->left);
        if (l == JPB_FALSE || l == JPB_ABORT) break;
        r = predicate(e, x->right);
        l = r == JPB_TRUE ? l : r;
        break;
    case JP_OR:
        l = predicate(e, x->left);
        if (l == JPB_TRUE || l == JPB_ABORT) break;
        r = predicate(e, x->right);
        l = r == JPB_FALSE ? l : r;
        break;
    case JP_NOT:
        l = predicate(e, x->left);
        l = l == JPB_TRUE ? JPB_FALSE : l == JPB_FALSE ? JPB_TRUE : l;
        break;
    case JP_IS_UNKNOWN:
        l = predicate(e, x->left);
        l = l == JPB_ABORT ? l : l == JPB_UNKNOWN ? JPB_TRUE : JPB_FALSE;
        break;
    case JP_EXISTS:
        throws = e->throws;
        e->throws = 0;
        seq_init(&q);
        /* Lax mode stops at the first item; strict mode wants them all,
         * to see that none fails. */
        l = eval(e, x->left, e->strict ? &q : NULL);
        e->throws = throws;
        if (l == JP_ERR) l = caught(e);
        else l = l == JP_FOUND || q.count ? JPB_TRUE : JPB_FALSE;
        seq_free(e, &q);
        break;
    default:
        l = any_pair(e, x);
    }
    e->depth--;
    return l;
}

/* ---- the path as text ---------------------------------------------------- */

/* PostgreSQL's jsonpath output: keys and variables quoted, numbers as its
 * numeric prints them, operators spaced, parentheses by its priorities. */
typedef struct jp_out {
    db_t *db;
    char *data;
    size_t size, room;
    int nomem;
} jp_out_t;

static void put(jp_out_t *o, const char *s, size_t n)
{
    if (o->nomem) return;
    if (o->size + n + 1 > o->room) {
        size_t room;
        char *grown;
        room = 2 * (o->size + n + 1) + 64;
        grown = (char *)db_alloc(o->db, room);
        if (!grown) {
            o->nomem = 1;
            return;
        }
        if (o->size) memcpy(grown, o->data, o->size);
        db_free(o->db, o->data);
        o->data = grown;
        o->room = room;
    }
    memcpy(o->data + o->size, s, n);
    o->size += n;
    o->data[o->size] = '\0';
}

static void puts_(jp_out_t *o, const char *s)
{
    put(o, s, strlen(s));
}

/* PostgreSQL's escape_json. */
static void put_string(jp_out_t *o, const char *s, size_t n)
{
    char hexa[8];
    size_t i;
    put(o, "\"", 1);
    for (i = 0; i < n; i++) {
        unsigned char c;
        c = (unsigned char)s[i];
        switch (c) {
        case '\b': puts_(o, "\\b"); break;
        case '\f': puts_(o, "\\f"); break;
        case '\n': puts_(o, "\\n"); break;
        case '\r': puts_(o, "\\r"); break;
        case '\t': puts_(o, "\\t"); break;
        case '"': puts_(o, "\\\""); break;
        case '\\': puts_(o, "\\\\"); break;
        default:
            if (c < ' ') {
                sprintf(hexa, "\\u%04x", c);
                puts_(o, hexa);
            } else put(o, s + i, 1);
        }
    }
    put(o, "\"", 1);
}

static int priority(int kind)
{
    switch (kind) {
    case JP_OR: return 0;
    case JP_AND: return 1;
    case JP_EQ: case JP_NE: case JP_LT: case JP_GT: case JP_LE: case JP_GE: case JP_STARTS_WITH: return 2;
    case JP_ADD: case JP_SUB: return 3;
    case JP_MUL: case JP_DIV: case JP_MOD: return 4;
    case JP_PLUS: case JP_MINUS: return 5;
    default: return 6;
    }
}

static const char *operation(int kind)
{
    static const char *const names[] = {"==", "!=", "<", "<=", ">", ">=", "&&", "||"};
    if (kind >= JP_EQ && kind <= JP_OR) return names[kind - JP_EQ];
    return kind == JP_STARTS_WITH ? "starts with" : operator_name(kind);
}

static void print_item(jp_out_t *o, const jp_node_t *x, int in_key, int brackets, unsigned depth)
{
    char text[64];
    size_t i;
    if (depth > JP_MAX_RUN) {
        o->nomem = 1;
        return;
    }
    switch (x->kind) {
    case JP_LITERAL:
        if (db_jsonb_kind(&x->value) == DB_JSONB_STRING) {
            db_text_t t;
            (void)db_jsonb_scalar(&x->value, &t);
            put_string(o, t.data, t.size);
        } else {
            size_t n;
            char *number;
            n = db_jsonb_text(&x->value, DB_JSONB_TEXT_SQL, NULL, 0);
            number = (char *)db_alloc(o->db, n + 1);
            if (!number) {
                o->nomem = 1;
                return;
            }
            (void)db_jsonb_text(&x->value, DB_JSONB_TEXT_SQL, number, n);
            if (x->next && db_jsonb_kind(&x->value) == DB_JSONB_NUMBER) puts_(o, "(");
            put(o, number, n);
            if (x->next && db_jsonb_kind(&x->value) == DB_JSONB_NUMBER) puts_(o, ")");
            db_free(o->db, number);
        }
        break;
    case JP_ADD: case JP_SUB: case JP_MUL: case JP_DIV: case JP_MOD:
    case JP_EQ: case JP_NE: case JP_LT: case JP_LE: case JP_GT: case JP_GE: case JP_AND: case JP_OR:
    case JP_STARTS_WITH:
        if (brackets) puts_(o, "(");
        print_item(o, x->left, 0, priority(x->left->kind) <= priority(x->kind), depth + 1);
        puts_(o, " ");
        puts_(o, operation(x->kind));
        puts_(o, " ");
        print_item(o, x->right, 0, priority(x->right->kind) <= priority(x->kind), depth + 1);
        if (brackets) puts_(o, ")");
        break;
    case JP_LIKE_REGEX:
        if (brackets) puts_(o, "(");
        print_item(o, x->left, 0, priority(x->left->kind) <= priority(x->kind), depth + 1);
        puts_(o, " like_regex ");
        put_string(o, x->text.data, x->text.size);
        if (x->flags.size) {
            puts_(o, " flag \"");
            for (i = 0; i < 5; i++)
                if (memchr(x->flags.data, "ismxq"[i], x->flags.size)) put(o, "ismxq" + i, 1);
            puts_(o, "\"");
        }
        if (brackets) puts_(o, ")");
        break;
    case JP_PLUS: case JP_MINUS:
        if (brackets) puts_(o, "(");
        puts_(o, x->kind == JP_PLUS ? "+" : "-");
        print_item(o, x->left, 0, priority(x->left->kind) <= priority(x->kind), depth + 1);
        if (brackets) puts_(o, ")");
        break;
    case JP_FILTER:
        puts_(o, "?(");
        print_item(o, x->left, 0, 0, depth + 1);
        puts_(o, ")");
        break;
    case JP_NOT:
        puts_(o, "!(");
        print_item(o, x->left, 0, 0, depth + 1);
        puts_(o, ")");
        break;
    case JP_IS_UNKNOWN:
        puts_(o, "(");
        print_item(o, x->left, 0, 0, depth + 1);
        puts_(o, ") is unknown");
        break;
    case JP_EXISTS:
        puts_(o, "exists (");
        print_item(o, x->left, 0, 0, depth + 1);
        puts_(o, ")");
        break;
    case JP_CURRENT: puts_(o, "@"); break;
    case JP_ROOT: puts_(o, "$"); break;
    case JP_LAST: puts_(o, "last"); break;
    case JP_ANY_INDEX: puts_(o, "[*]"); break;
    case JP_ANY_KEY:
        puts_(o, in_key ? ".*" : "*");
        break;
    case JP_INDEX:
        puts_(o, "[");
        for (i = 0; i < x->count; i++) {
            if (i) puts_(o, ",");
            print_item(o, x->subscripts[2 * i], 0, 0, depth + 1);
            if (x->subscripts[2 * i + 1]) {
                puts_(o, " to ");
                print_item(o, x->subscripts[2 * i + 1], 0, 0, depth + 1);
            }
        }
        puts_(o, "]");
        break;
    case JP_ANY:
        if (in_key) puts_(o, ".");
        if (x->first == 0 && x->last == JP_LEVEL_LAST) puts_(o, "**");
        else if (x->first == x->last) {
            if (x->first == JP_LEVEL_LAST) puts_(o, "**{last}");
            else {
                sprintf(text, "**{%lu}", x->first);
                puts_(o, text);
            }
        } else if (x->first == JP_LEVEL_LAST) {
            sprintf(text, "**{last to %lu}", x->last);
            puts_(o, text);
        } else if (x->last == JP_LEVEL_LAST) {
            sprintf(text, "**{%lu to last}", x->first);
            puts_(o, text);
        } else {
            sprintf(text, "**{%lu to %lu}", x->first, x->last);
            puts_(o, text);
        }
        break;
    case JP_KEY:
        if (in_key) puts_(o, ".");
        put_string(o, x->text.data, x->text.size);
        break;
    case JP_VARIABLE:
        puts_(o, "$");
        put_string(o, x->text.data, x->text.size);
        break;
    case JP_METHOD:
        puts_(o, ".");
        puts_(o, method_names[x->method]);
        puts_(o, "()");
        break;
    default:
        break;
    }
    if (x->next) print_item(o, x->next, 1, 1, depth + 1);
}

/* CAST(text AS jsonpath): the path checked, and as PostgreSQL writes it. */
static db_status_t path_text(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    struct db_jsonpath *path;
    jp_out_t o;
    char *copy;
    path = parsed(s->db, &args[0].u.basic.text, ins->offset);
    if (!path) return s->db->error.code;
    memset(&o, 0, sizeof(o));
    o.db = s->db;
    if (path->strict) puts_(&o, "strict ");
    print_item(&o, path->expr, 0, 1, 0);
    copy = o.nomem ? NULL : (char *)db_text_alloc(s, o.size + 1);
    if (copy) memcpy(copy, o.data, o.size + 1);
    db_free(s->db, o.data);
    if (!copy) return db_alloc_error(s->db);
    out->type = DB_TEXT;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = strlen(copy);
    return DB_OK;
}

/* ---- the SQL functions --------------------------------------------------- */

static void jp_end(jp_eval_t *e)
{
    jp_made_t *m, *next;
    for (m = e->made; m; m = next) {
        next = m->next;
        db_free(e->db, m);
    }
    e->made = NULL;
}

/* A part of a document as a JSONB value (in the statement's text). */
static db_status_t whole(db_stmt_t *s, const db_jsonb_t *v, db_value_t *out)
{
    char *copy;
    copy = (char *)db_text_alloc(s, v->size + 2);
    if (!copy) return db_alloc_error(s->db);
    copy[0] = DB_JSONB_VERSION;
    memcpy(copy + 1, v->at, v->size);
    db_value_clear(out);
    out->type = DB_JSONB;
    out->u.basic.text.data = copy;
    out->u.basic.text.size = v->size + 1;
    return DB_OK;
}

/* Items as one JSONB array. */
static db_status_t array_of(db_stmt_t *s, const jp_seq_t *q, size_t offset, db_value_t *out)
{
    char *text, *copy;
    size_t i, n, at;
    db_value_t made;
    db_status_t status;
    for (i = 0, n = 2; i < q->count; i++) n += db_jsonb_text(&q->items[i], DB_JSONB_TEXT_DOCUMENT, NULL, 0) + 1;
    text = (char *)db_alloc(s->db, n + 1);
    if (!text) return db_alloc_error(s->db);
    at = 0;
    text[at++] = '[';
    for (i = 0; i < q->count; i++) {
        if (i) text[at++] = ',';
        at += db_jsonb_text(&q->items[i], DB_JSONB_TEXT_DOCUMENT, text + at, n - at);
    }
    text[at++] = ']';
    status = db_jsonb_value(s->db, text, at, offset, &made);
    db_free(s->db, text);
    if (status != DB_OK) return status;
    copy = (char *)db_text_alloc(s, made.u.basic.text.size + 1);
    if (copy) memcpy(copy, made.u.basic.text.data, made.u.basic.text.size);
    db_value_clear(out);
    if (copy) {
        out->type = DB_JSONB;
        out->u.basic.text.data = copy;
        out->u.basic.text.size = made.u.basic.text.size;
    }
    db_value_release(s->db, &made);
    return copy ? DB_OK : db_alloc_error(s->db);
}

db_status_t db_jsonpath_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                 db_value_t *out)
{
    jp_eval_t *e;
    jp_seq_t q;
    struct db_jsonpath *path;
    db_status_t status;
    int op, silent, exists, result, kind;
    op = ins->op;
    db_value_clear(out);
    if (op == OP_JSONPATH_IN) {
        if (args[0].type != DB_TEXT) return db_fail_state(s->db, "42804", DB_TYPE, ins->offset, "a jsonpath is text");
        return path_text(s, ins, args, out);
    }
    if (args[1].type != DB_TEXT)
        return db_fail_state(s->db, "42804", DB_TYPE, ins->offset, "a jsonpath is text");
    path = parsed(s->db, &args[1].u.basic.text, ins->offset);
    if (!path) return s->db->error.code;
    /* Cleared but for its scratch text. */
    e = (jp_eval_t *)db_alloc(s->db, sizeof(*e));
    if (!e) return db_alloc_error(s->db);
    memset(e, 0, offsetof(jp_eval_t, text));
    e->db = s->db;
    e->path = path;
    e->strict = path->strict;
    e->ignore = !path->strict;
    e->last = -2;
    db_jsonb_of(&args[0], &e->root);
    e->current = e->root;
    e->have_vars = ins->index > 2;
    e->next_id = e->have_vars ? 2 : 1;
    silent = op == OP_JSONB_PATH_EXISTS || op == OP_JSONB_PATH_MATCH ||
             (ins->index > 3 && args[3].type == DB_BOOLEAN && args[3].u.basic.integer);
    e->throws = !silent;
    if (e->have_vars) {
        db_jsonb_of(&args[2], &e->vars);
        if (db_jsonb_kind(&e->vars) != DB_JSONB_OBJECT) {
            db_free(s->db, e);
            return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, "\"vars\" argument is not an object");
        }
    }
    /* Whether an item comes: lax mode stops at the first one. */
    exists = op == OP_JSONB_PATH_EXISTS || op == OP_JSONB_PATH_EXISTS_FN;
    seq_init(&q);
    result = eval(e, path->expr, exists && !e->strict ? NULL : &q);
    status = DB_OK;
    if (e->nomem) status = db_alloc_error(s->db);
    else if (result == JP_ERR && e->hard)
        status = db_fail_state(s->db, e->sqlstate, DB_RANGE, ins->offset, e->message);
    else if (exists) {
        if (result != JP_ERR) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = result == JP_FOUND || q.count > 0;
        }
    } else if (op == OP_JSONB_PATH_MATCH || op == OP_JSONB_PATH_MATCH_FN) {
        /* Silent, the items found before an error count. */
        kind = q.count == 1 ? (int)db_jsonb_kind(&q.items[0]) : -1;
        if (kind == DB_JSONB_TRUE || kind == DB_JSONB_FALSE) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = kind == DB_JSONB_TRUE;
        } else if (kind != DB_JSONB_NULL && !silent)
            status = db_fail_state(s->db, "22038", DB_RANGE, ins->offset, "single boolean result is expected");
    } else if (op == OP_JSONB_PATH_QUERY_FIRST) {
        if (q.count) status = whole(s, &q.items[0], out);
    } else status = array_of(s, &q, ins->offset, out);
    seq_free(e, &q);
    jp_end(e);
    db_free(s->db, e);
    return status;
}

/* ---- index terms --------------------------------------------------------- */

/* A formula of terms: all (nothing narrows it), or any of clauses, each
 * all of its terms. */
typedef struct jp_terms {
    int all;
    db_jsonpath_clauses_t c;
} jp_terms_t;

static void terms_all(jp_terms_t *t)
{
    t->all = 1;
    t->c.count = 0;
}

static void terms_one(jp_terms_t *t, int tag, unsigned long path, unsigned long value)
{
    t->all = 0;
    t->c.count = 1;
    t->c.terms[0] = 1;
    t->c.term[0][0].tag = tag;
    t->c.term[0][0].path = path;
    t->c.term[0][0].value = value;
}

/* a and b: every pair of clauses joined (a clause cut to its first terms,
 * or one side alone when the pairs are too many: a wider answer). */
static void terms_and(jp_terms_t *a, const jp_terms_t *b)
{
    jp_terms_t out;
    size_t i, k, j, n;
    if (b->all) return;
    if (a->all) {
        *a = *b;
        return;
    }
    if (a->c.count * b->c.count > DB_JSONPATH_CLAUSES) {
        if (b->c.count < a->c.count) *a = *b;
        return;
    }
    out.all = 0;
    out.c.count = 0;
    for (i = 0; i < a->c.count; i++)
        for (k = 0; k < b->c.count; k++) {
            n = 0;
            for (j = 0; j < a->c.terms[i] && n < DB_JSONPATH_TERMS; j++) out.c.term[out.c.count][n++] = a->c.term[i][j];
            for (j = 0; j < b->c.terms[k] && n < DB_JSONPATH_TERMS; j++) out.c.term[out.c.count][n++] = b->c.term[k][j];
            out.c.terms[out.c.count++] = n;
        }
    *a = out;
}

/* a or b: their clauses side by side (all when they are too many). */
static void terms_or(jp_terms_t *a, const jp_terms_t *b)
{
    size_t i;
    if (a->all || b->all || a->c.count + b->c.count > DB_JSONPATH_CLAUSES) {
        terms_all(a);
        return;
    }
    for (i = 0; i < b->c.count; i++) {
        a->c.terms[a->c.count] = b->c.terms[i];
        memcpy(a->c.term[a->c.count], b->c.term[i], b->c.terms[i] * sizeof(b->c.term[i][0]));
        a->c.count++;
    }
}

static void pred_terms(const jp_node_t *x, int known, unsigned long at, jp_terms_t *out, unsigned depth);

/* What a chain that gives an item needs: each member on its way, and its
 * filters'. *known and *path: where its items are (unknown past .*, .**
 * or a method, or from a variable, a literal or arithmetic). The index
 * keeps a member's path of keys, array positions left out, as lax mode's
 * unwrapping leaves them out. */
static void chain_terms(const jp_node_t *x, int at_known, unsigned long at, jp_terms_t *out, int *known,
                        unsigned long *path, unsigned depth)
{
    const jp_node_t *a;
    jp_terms_t more;
    terms_all(out);
    *known = 0;
    *path = 0;
    if (depth > JP_TERM_DEPTH) return;
    if (x->kind == JP_ROOT) {
        *known = 1;
        *path = DB_JSON_PATH_ROOT;
    } else if (x->kind == JP_CURRENT) {
        *known = at_known;
        *path = at;
    } else return;
    for (a = x->next; a; a = a->next) {
        if (a->kind == JP_KEY) {
            if (!*known) continue;
            *path = db_json_path_hash(*path, &a->text);
            terms_one(&more, 'p', *path, 0);
            terms_and(out, &more);
        } else if (a->kind == JP_ANY_INDEX || a->kind == JP_INDEX) {
            /* Positions are not in the index: the path goes on. */
        } else if (a->kind == JP_FILTER) {
            pred_terms(a->left, *known, *path, &more, depth + 1);
            terms_and(out, &more);
        } else *known = 0;
    }
}

static void pred_terms(const jp_node_t *x, int known, unsigned long at, jp_terms_t *out, unsigned depth)
{
    jp_terms_t r;
    int k;
    unsigned long p;
    terms_all(out);
    if (depth > JP_TERM_DEPTH) return;
    switch (x->kind) {
    case JP_AND:
        pred_terms(x->left, known, at, out, depth + 1);
        pred_terms(x->right, known, at, &r, depth + 1);
        terms_and(out, &r);
        return;
    case JP_OR:
        pred_terms(x->left, known, at, out, depth + 1);
        pred_terms(x->right, known, at, &r, depth + 1);
        terms_or(out, &r);
        return;
    case JP_EXISTS:
        chain_terms(x->left, known, at, out, &k, &p, depth + 1);
        return;
    case JP_EQ: {
        const jp_node_t *side, *other;
        side = x->left->kind == JP_LITERAL && !x->left->next ? x->right : x->left;
        other = side == x->left ? x->right : x->left;
        chain_terms(side, known, at, out, &k, &p, depth + 1);
        if (other->kind == JP_LITERAL && !other->next) {
            if (k && !container(&other->value)) {
                terms_one(&r, 'v', p, db_jsonb_hash(&other->value));
                terms_and(out, &r);
            }
        } else {
            chain_terms(other, known, at, &r, &k, &p, depth + 1);
            terms_and(out, &r);
        }
        return;
    }
    case JP_NE: case JP_LT: case JP_LE: case JP_GT: case JP_GE: case JP_STARTS_WITH:
        chain_terms(x->left, known, at, out, &k, &p, depth + 1);
        chain_terms(x->right, known, at, &r, &k, &p, depth + 1);
        terms_and(out, &r);
        return;
    case JP_LIKE_REGEX:
        chain_terms(x->left, known, at, out, &k, &p, depth + 1);
        return;
    default:
        /* !, is unknown: no term narrows them. */
        return;
    }
}

int db_jsonpath_index_terms(db_t *db, const db_value_t *text, int match, db_jsonpath_clauses_t *out)
{
    struct db_jsonpath *path;
    jp_terms_t t, v;
    int known;
    unsigned long p;
    if (text->type != DB_TEXT) return 0;
    path = parsed(db, &text->u.basic.text, 0);
    if (!path) {
        db_clear_error(db);
        return 0;
    }
    if (is_predicate(path->expr)) {
        /* @? of a predicate always has its item: only @@ narrows. */
        if (!match) return 0;
        pred_terms(path->expr, 1, DB_JSON_PATH_ROOT, &t, 0);
    } else {
        chain_terms(path->expr, 1, DB_JSON_PATH_ROOT, &t, &known, &p, 0);
        if (match && known) {
            /* @@ of a path: its one item is true, where the path ends. */
            unsigned char *doc;
            size_t size, at;
            db_jsonb_t yes;
            if (db_jsonb_encode(db, "true", 4, &doc, &size, &at) == DB_OK) {
                db_jsonb_root(doc, size, &yes);
                terms_one(&v, 'v', p, db_jsonb_hash(&yes));
                terms_and(&t, &v);
                db_free(db, doc);
            } else db_clear_error(db);
        }
    }
    if (t.all || !t.c.count) return 0;
    *out = t.c;
    return 1;
}
