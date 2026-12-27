/* MDX's text: the tokens cube DDL and MDX share, MDX's function names,
 * and the parser that makes a query's tree (mdx.h). */
#include "mdx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Memory ------------------------------------------------------------ */

#define MDX_ALIGN 16
#define MDX_CHUNK 65536

void mdx_pool_init(mdx_pool_t *p, db_t *db)
{
    p->db = db;
    p->chunks = NULL;
    p->bytes = 0;
}

static mdx_chunk_t *new_chunk(mdx_pool_t *p, size_t size)
{
    mdx_chunk_t *c;
    c = (mdx_chunk_t *)db_alloc(p->db, sizeof(*c));
    if (!c) {
        db_alloc_error(p->db);
        return NULL;
    }
    if (ds_arena_create(&c->arena, size, &p->db->context) != DS_OK) {
        db_free(p->db, c);
        p->db->allocation_error = DB_NOMEM;
        db_alloc_error(p->db);
        return NULL;
    }
    p->bytes += size;
    return c;
}

void *mdx_alloc(mdx_pool_t *p, size_t size)
{
    mdx_chunk_t *c;
    void *at;
    if (!size) size = 1;
    if (size > ((size_t)-1) / 4) {
        p->db->allocation_error = DB_LIMIT;
        db_alloc_error(p->db);
        return NULL;
    }
    if (p->chunks) {
        at = ds_arena_alloc_aligned(&p->chunks->arena, size, MDX_ALIGN);
        if (at) {
            memset(at, 0, size);
            return at;
        }
    }
    if (size > MDX_CHUNK / 4) {
        /* A large block gets a chunk of its own, behind the current one. */
        c = new_chunk(p, size + MDX_ALIGN);
        if (!c) return NULL;
        if (p->chunks) {
            c->next = p->chunks->next;
            p->chunks->next = c;
        } else {
            c->next = NULL;
            p->chunks = c;
        }
    } else {
        c = new_chunk(p, MDX_CHUNK);
        if (!c) return NULL;
        c->next = p->chunks;
        p->chunks = c;
    }
    at = ds_arena_alloc_aligned(&c->arena, size, MDX_ALIGN);
    if (!at) {
        p->db->allocation_error = DB_NOMEM;
        db_alloc_error(p->db);
        return NULL;
    }
    memset(at, 0, size);
    return at;
}

char *mdx_copy(mdx_pool_t *p, const char *text, size_t size)
{
    char *copy;
    copy = (char *)mdx_alloc(p, size + 1);
    if (copy && size) memcpy(copy, text, size);
    return copy;
}

void mdx_pool_free(mdx_pool_t *p)
{
    mdx_chunk_t *c, *next;
    for (c = p->chunks; c; c = next) {
        next = c->next;
        ds_arena_destroy(&c->arena, &p->db->context);
        db_free(p->db, c);
    }
    p->chunks = NULL;
    p->bytes = 0;
}

/* ---- Tokens ------------------------------------------------------------ */

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

int mdx_same(const char *a, size_t an, const char *b, size_t bn)
{
    size_t i;
    if (an != bn) return 0;
    for (i = 0; i < an; i++)
        if (lower((unsigned char)a[i]) != lower((unsigned char)b[i])) return 0;
    return 1;
}

static int name_start(int c, int sql)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80 || (!sql && c == '$');
}

static int name_char(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' ||
           c >= 0x80;
}

static int digit(int c)
{
    return c >= '0' && c <= '9';
}

db_status_t mdx_syntax(mdx_lex_t *l, const char *message)
{
    if (l->status == DB_OK)
        l->status = db_fail_state(l->db, "42601", DB_SYNTAX, l->base + l->start, message);
    l->token = MT_END;
    return l->status;
}

void mdx_lex_init(mdx_lex_t *l, db_t *db, mdx_pool_t *pool, const char *text, size_t size, int sql)
{
    memset(l, 0, sizeof(*l));
    l->db = db;
    l->pool = pool;
    l->text = text;
    l->size = size;
    l->sql = sql;
    l->status = DB_OK;
    mdx_next(l);
}

static int peek(const mdx_lex_t *l, size_t k)
{
    return l->at + k < l->size ? (unsigned char)l->text[l->at + k] : 0;
}

/* Whitespace and comments. 0 for an unterminated comment. */
static int skip_space(mdx_lex_t *l)
{
    int c;
    l->spaced = 0;
    for (;;) {
        c = peek(l, 0);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            l->at++;
            l->spaced = 1;
        } else if ((c == '-' && peek(l, 1) == '-') || (!l->sql && c == '/' && peek(l, 1) == '/')) {
            while (l->at < l->size && l->text[l->at] != '\n') l->at++;
            l->spaced = 1;
        } else if (c == '/' && peek(l, 1) == '*') {
            size_t from;
            from = l->at;
            l->at += 2;
            while (l->at + 1 < l->size && !(l->text[l->at] == '*' && l->text[l->at + 1] == '/')) l->at++;
            if (l->at + 1 >= l->size) {
                l->start = from;
                return 0;
            }
            l->at += 2;
            l->spaced = 1;
        } else return 1;
    }
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* An E'...' escape at l->at, its backslash, as PostgreSQL reads it: its
 * bytes to out (never more than it takes), l->at past it. */
static size_t escape(mdx_lex_t *l, char *out)
{
    const char *t;
    size_t at, k, digits;
    unsigned long code;
    int c;
    t = l->text;
    at = l->at + 1;
    c = (unsigned char)t[at];
    l->at = at + 1;
    switch (c) {
    case 'b': out[0] = '\b'; return 1;
    case 'f': out[0] = '\f'; return 1;
    case 'n': out[0] = '\n'; return 1;
    case 'r': out[0] = '\r'; return 1;
    case 't': out[0] = '\t'; return 1;
    case 'x':
        code = 0;
        for (k = 0; k < 2 && at + 1 + k < l->size && hex_digit((unsigned char)t[at + 1 + k]) >= 0; k++)
            code = code * 16 + (unsigned long)hex_digit((unsigned char)t[at + 1 + k]);
        if (!k) break;
        l->at = at + 1 + k;
        out[0] = (char)code;
        return 1;
    case 'u': case 'U':
        digits = c == 'u' ? 4 : 8;
        code = 0;
        for (k = 0; k < digits && at + 1 + k < l->size && hex_digit((unsigned char)t[at + 1 + k]) >= 0; k++)
            code = code * 16 + (unsigned long)hex_digit((unsigned char)t[at + 1 + k]);
        if (k < digits || code > 0x10FFFF) break;
        l->at = at + 1 + k;
        if (code < 0x80) {
            out[0] = (char)code;
            return 1;
        }
        if (code < 0x800) {
            out[0] = (char)(0xC0 | (code >> 6));
            out[1] = (char)(0x80 | (code & 0x3F));
            return 2;
        }
        if (code < 0x10000) {
            out[0] = (char)(0xE0 | (code >> 12));
            out[1] = (char)(0x80 | ((code >> 6) & 0x3F));
            out[2] = (char)(0x80 | (code & 0x3F));
            return 3;
        }
        out[0] = (char)(0xF0 | (code >> 18));
        out[1] = (char)(0x80 | ((code >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((code >> 6) & 0x3F));
        out[3] = (char)(0x80 | (code & 0x3F));
        return 4;
    default:
        if (c >= '0' && c <= '7') {
            code = 0;
            for (k = 0; k < 3 && at + k < l->size && t[at + k] >= '0' && t[at + k] <= '7'; k++)
                code = code * 8 + (unsigned long)(t[at + k] - '0');
            l->at = at + k;
            out[0] = (char)(code & 0xFF);
            return 1;
        }
        break;
    }
    out[0] = (char)c;
    return 1;
}

/* A quoted name or string from l->at (its opening quote): close doubled
 * inside. backslash: E'...' escapes. */
static int quoted(mdx_lex_t *l, int close, int backslash, int token)
{
    size_t from, n;
    char *out;
    from = ++l->at;
    n = 0;
    out = (char *)mdx_alloc(l->pool, l->size - from + 1);
    if (!out) {
        l->status = l->db->error.code;
        l->token = MT_END;
        return MT_END;
    }
    for (;;) {
        int c;
        if (l->at >= l->size) {
            mdx_syntax(l, token == MT_STRING ? "unterminated string" : "unterminated quoted name");
            return MT_END;
        }
        c = (unsigned char)l->text[l->at];
        if (backslash && c == '\\' && l->at + 1 < l->size) {
            n += escape(l, out + n);
            continue;
        }
        if (c == close) {
            if (peek(l, 1) == close) {
                out[n++] = (char)c;
                l->at += 2;
                continue;
            }
            l->at++;
            break;
        }
        out[n++] = (char)c;
        l->at++;
    }
    out[n] = '\0';
    l->value = out;
    l->length = n;
    return token;
}

static int sql_operator_char(int c)
{
    return c && strchr("+-*/<>=~!@#%^&|`?:", c) != NULL;
}

int mdx_next(mdx_lex_t *l)
{
    int c, d;
    l->value = NULL;
    l->length = 0;
    if (l->status != DB_OK) return l->token = MT_END;
    if (!skip_space(l)) return mdx_syntax(l, "unterminated comment"), MT_END;
    l->start = l->at;
    c = peek(l, 0);
    d = peek(l, 1);
    if (!c) {
        l->end = l->at;
        return l->token = MT_END;
    }
    if (l->sql && (c == 'e' || c == 'E' || c == 'x' || c == 'X' || c == 'b' || c == 'B' || c == 'n' || c == 'N') &&
        d == '\'') {
        l->at++;
        l->token = quoted(l, '\'', c == 'e' || c == 'E', MT_STRING);
    } else if (name_start(c, l->sql)) {
        while (l->at < l->size && name_char((unsigned char)l->text[l->at])) l->at++;
        l->value = mdx_copy(l->pool, l->text + l->start, l->at - l->start);
        if (!l->value) {
            l->status = l->db->error.code;
            return l->token = MT_END;
        }
        l->length = l->at - l->start;
        l->token = MT_NAME;
    } else if (digit(c) || (c == '.' && digit(d))) {
        while (digit(peek(l, 0))) l->at++;
        if (peek(l, 0) == '.' && digit(peek(l, 1))) {
            l->at++;
            while (digit(peek(l, 0))) l->at++;
        } else if (peek(l, 0) == '.' && !name_start(peek(l, 1), l->sql) && peek(l, 1) != '[')
            l->at++;
        if ((peek(l, 0) == 'e' || peek(l, 0) == 'E') &&
            (digit(peek(l, 1)) || ((peek(l, 1) == '+' || peek(l, 1) == '-') && digit(peek(l, 2))))) {
            l->at += 2;
            while (digit(peek(l, 0))) l->at++;
        }
        if (name_char(peek(l, 0))) return mdx_syntax(l, "a name cannot begin with a digit"), MT_END;
        l->value = mdx_copy(l->pool, l->text + l->start, l->at - l->start);
        if (!l->value) {
            l->status = l->db->error.code;
            return l->token = MT_END;
        }
        l->length = l->at - l->start;
        l->token = MT_NUMBER;
    } else if (c == '\'') l->token = quoted(l, '\'', 0, MT_STRING);
    else if (c == '"') l->token = quoted(l, '"', 0, l->sql ? MT_QUOTED : MT_STRING);
    else if (!l->sql && c == '[') l->token = quoted(l, ']', 0, MT_QUOTED);
    else if (!l->sql && c == '&' && d == '[') {
        l->at++;
        l->token = quoted(l, ']', 0, MT_KEY);
    } else if (l->sql && c == '$' && digit(d)) {
        l->at++;
        while (digit(peek(l, 0))) l->at++;
        l->token = MT_PARAM;
    } else if (l->sql && sql_operator_char(c)) {
        size_t n;
        while (sql_operator_char(peek(l, 0)) && !(peek(l, 0) == '-' && peek(l, 1) == '-') &&
               !(peek(l, 0) == '/' && peek(l, 1) == '*'))
            l->at++;
        if (l->at == l->start) l->at++;
        n = l->at - l->start;
        l->token = MT_OP;
        if (n == 1) {
            switch (c) {
            case '+': l->token = MT_PLUS; break;
            case '-': l->token = MT_MINUS; break;
            case '*': l->token = MT_STAR; break;
            case '/': l->token = MT_SLASH; break;
            case '=': l->token = MT_EQ; break;
            case '<': l->token = MT_LT; break;
            case '>': l->token = MT_GT; break;
            case '?': l->token = MT_PARAM; break;
            case ':': l->token = MT_COLON; break;
            default: break;
            }
        }
    } else {
        l->at++;
        switch (c) {
        case '(': l->token = MT_LPAREN; break;
        case ')': l->token = MT_RPAREN; break;
        case '{': l->token = MT_LBRACE; break;
        case '}': l->token = MT_RBRACE; break;
        case '[': l->token = MT_LBRACKET; break;
        case ']': l->token = MT_RBRACKET; break;
        case ',': l->token = MT_COMMA; break;
        case '.': l->token = MT_DOT; break;
        case ':': l->token = MT_COLON; break;
        case ';': l->token = MT_SEMI; break;
        case '+': l->token = MT_PLUS; break;
        case '-': l->token = MT_MINUS; break;
        case '*': l->token = MT_STAR; break;
        case '/': l->token = MT_SLASH; break;
        case '=': l->token = MT_EQ; break;
        case '<':
            if (peek(l, 0) == '>') l->at++, l->token = MT_NE;
            else if (peek(l, 0) == '=') l->at++, l->token = MT_LE;
            else l->token = MT_LT;
            break;
        case '>':
            if (peek(l, 0) == '=') l->at++, l->token = MT_GE;
            else l->token = MT_GT;
            break;
        case '|':
            if (peek(l, 0) == '|') {
                l->at++;
                l->token = MT_CONCAT;
                break;
            }
            l->at--;
            return mdx_syntax(l, "unexpected character"), MT_END;
        default:
            l->at--;
            return mdx_syntax(l, "unexpected character"), MT_END;
        }
    }
    l->end = l->at;
    return l->token;
}

int mdx_word(const mdx_lex_t *l, const char *word)
{
    return l->token == MT_NAME && mdx_same(l->value, l->length, word, strlen(word));
}

int mdx_take(mdx_lex_t *l, const char *word)
{
    if (!mdx_word(l, word)) return 0;
    mdx_next(l);
    return 1;
}

/* ---- Functions --------------------------------------------------------- */

#define MANY 255

static const mdx_function_t functions[] = {
    {"Abs", MDX_F_ABS, 1, 1, 0},
    {"AddCalculatedMembers", MDX_F_ADDCALCULATEDMEMBERS, 1, 1, 0},
    {"Aggregate", MDX_F_AGGREGATE, 1, 2, 0},
    {"AllMembers", MDX_F_ALLMEMBERS, 1, 1, 1},
    {"Ancestor", MDX_F_ANCESTOR, 2, 2, 0},
    {"Ancestors", MDX_F_ANCESTORS, 2, 2, 0},
    {"Ascendants", MDX_F_ASCENDANTS, 1, 1, 0},
    {"Avg", MDX_F_AVG, 1, 2, 0},
    {"BottomCount", MDX_F_BOTTOMCOUNT, 2, 3, 0},
    {"BottomPercent", MDX_F_BOTTOMPERCENT, 3, 3, 0},
    {"BottomSum", MDX_F_BOTTOMSUM, 3, 3, 0},
    {"Caption", MDX_F_CAPTION, 1, 1, 1},
    {"CDbl", MDX_F_CDBL, 1, 1, 0},
    {"Children", MDX_F_CHILDREN, 1, 1, 1},
    {"CInt", MDX_F_CINT, 1, 1, 0},
    {"ClosingPeriod", MDX_F_CLOSINGPERIOD, 1, 2, 0},
    {"CoalesceEmpty", MDX_F_COALESCEEMPTY, 2, MANY, 0},
    {"Correlation", MDX_F_CORRELATION, 2, 3, 0},
    {"Count", MDX_F_COUNT, 1, 2, 1},
    {"Cousin", MDX_F_COUSIN, 2, 2, 0},
    {"Covariance", MDX_F_COVARIANCE, 2, 3, 0},
    {"CovarianceN", MDX_F_COVARIANCEN, 2, 3, 0},
    {"CrossJoin", MDX_F_CROSSJOIN, 1, MANY, 0},
    {"CStr", MDX_F_CSTR, 1, 1, 0},
    {"Current", MDX_F_CURRENT, 1, 1, 1},
    {"CurrentMember", MDX_F_CURRENTMEMBER, 1, 1, 1},
    {"CurrentOrdinal", MDX_F_CURRENTORDINAL, 1, 1, 1},
    {"DataMember", MDX_F_DATAMEMBER, 1, 1, 1},
    {"DefaultMember", MDX_F_DEFAULTMEMBER, 1, 1, 1},
    {"Descendants", MDX_F_DESCENDANTS, 1, 3, 0},
    {"Dimension", MDX_F_DIMENSION, 1, 1, 1},
    {"Distinct", MDX_F_DISTINCT, 1, 1, 0},
    {"DistinctCount", MDX_F_DISTINCTCOUNT, 1, 1, 0},
    {"DrilldownLevel", MDX_F_DRILLDOWNLEVEL, 1, 2, 0},
    {"DrilldownLevelBottom", MDX_F_DRILLDOWNLEVELBOTTOM, 2, 5, 0},
    {"DrilldownLevelTop", MDX_F_DRILLDOWNLEVELTOP, 2, 5, 0},
    {"DrilldownMember", MDX_F_DRILLDOWNMEMBER, 2, 3, 0},
    {"DrilldownMemberBottom", MDX_F_DRILLDOWNMEMBERBOTTOM, 3, 7, 0},
    {"DrilldownMemberTop", MDX_F_DRILLDOWNMEMBERTOP, 3, 7, 0},
    {"DrillupLevel", MDX_F_DRILLUPLEVEL, 1, 2, 0},
    {"DrillupMember", MDX_F_DRILLUPMEMBER, 2, 2, 0},
    {"Error", MDX_F_ERROR, 0, 1, 0},
    {"Except", MDX_F_EXCEPT, 2, 3, 0},
    {"Exists", MDX_F_EXISTS, 1, 3, 0},
    {"Exp", MDX_F_EXP, 1, 1, 0},
    {"Extract", MDX_F_EXTRACT, 2, MANY, 0},
    {"Filter", MDX_F_FILTER, 2, 2, 0},
    {"FirstChild", MDX_F_FIRSTCHILD, 1, 1, 1},
    {"FirstSibling", MDX_F_FIRSTSIBLING, 1, 1, 1},
    {"Generate", MDX_F_GENERATE, 2, 3, 0},
    {"Head", MDX_F_HEAD, 1, 2, 0},
    {"Hierarchize", MDX_F_HIERARCHIZE, 1, 2, 0},
    {"Hierarchy", MDX_F_HIERARCHY, 1, 1, 1},
    {"IIf", MDX_F_IIF, 3, 3, 0},
    {"InStr", MDX_F_INSTR, 2, 3, 0},
    {"Int", MDX_F_INT, 1, 1, 0},
    {"Intersect", MDX_F_INTERSECT, 2, 3, 0},
    {"IsAncestor", MDX_F_ISANCESTOR, 2, 2, 0},
    {"IsEmpty", MDX_F_ISEMPTY, 1, 1, 0},
    {"IsGeneration", MDX_F_ISGENERATION, 2, 2, 0},
    {"IsLeaf", MDX_F_ISLEAF, 1, 1, 0},
    {"IsSibling", MDX_F_ISSIBLING, 2, 2, 0},
    {"Item", MDX_F_ITEM, 2, MANY, 0},
    {"Key", MDX_F_KEY, 1, 1, 1},
    {"Lag", MDX_F_LAG, 2, 2, 0},
    {"LastChild", MDX_F_LASTCHILD, 1, 1, 1},
    {"LastPeriods", MDX_F_LASTPERIODS, 2, 2, 0},
    {"LastSibling", MDX_F_LASTSIBLING, 1, 1, 1},
    {"LCase", MDX_F_LCASE, 1, 1, 0},
    {"Lead", MDX_F_LEAD, 2, 2, 0},
    {"Leaves", MDX_F_LEAVES, 1, 1, 0},
    {"Left", MDX_F_LEFT, 2, 2, 0},
    {"Len", MDX_F_LEN, 1, 1, 0},
    {"Level", MDX_F_LEVEL, 1, 1, 1},
    {"Levels", MDX_F_LEVELS, 2, 2, 0},
    {"LinkMember", MDX_F_LINKMEMBER, 2, 2, 0},
    {"LinRegIntercept", MDX_F_LINREGINTERCEPT, 2, 3, 0},
    {"LinRegPoint", MDX_F_LINREGPOINT, 3, 4, 0},
    {"LinRegR2", MDX_F_LINREGR2, 2, 3, 0},
    {"LinRegSlope", MDX_F_LINREGSLOPE, 2, 3, 0},
    {"LinRegVariance", MDX_F_LINREGVARIANCE, 2, 3, 0},
    {"Ln", MDX_F_LN, 1, 1, 0},
    {"Log", MDX_F_LN, 1, 1, 0},
    {"Max", MDX_F_MAX, 1, 2, 0},
    {"Median", MDX_F_MEDIAN, 1, 2, 0},
    {"Member_Caption", MDX_F_CAPTION, 1, 1, 1},
    {"Member_Key", MDX_F_KEY, 1, 1, 1},
    {"Member_Name", MDX_F_NAME, 1, 1, 1},
    {"Member_Unique_Name", MDX_F_UNIQUENAME, 1, 1, 1},
    {"Members", MDX_F_MEMBERS, 1, 1, 1},
    {"MemberToStr", MDX_F_UNIQUENAME, 1, 1, 0},
    {"MemberValue", MDX_F_MEMBERVALUE, 1, 1, 1},
    {"Mid", MDX_F_MID, 2, 3, 0},
    {"Min", MDX_F_MIN, 1, 2, 0},
    {"Mtd", MDX_F_MTD, 0, 1, 0},
    {"Name", MDX_F_NAME, 1, 1, 1},
    {"NameToSet", MDX_F_STRTOSET, 1, 1, 0},
    {"NextMember", MDX_F_NEXTMEMBER, 1, 1, 1},
    {"NonEmpty", MDX_F_NONEMPTY, 1, 2, 0},
    {"NonEmptyCrossJoin", MDX_F_NONEMPTYCROSSJOIN, 1, MANY, 0},
    {"OpeningPeriod", MDX_F_OPENINGPERIOD, 1, 2, 0},
    {"Order", MDX_F_ORDER, 2, 3, 0},
    {"Ordinal", MDX_F_ORDINAL, 1, 1, 1},
    {"ParallelPeriod", MDX_F_PARALLELPERIOD, 1, 3, 0},
    {"Parent", MDX_F_PARENT, 1, 1, 1},
    {"PeriodsToDate", MDX_F_PERIODSTODATE, 1, 2, 0},
    {"Power", MDX_F_POWER, 2, 2, 0},
    {"PrevMember", MDX_F_PREVMEMBER, 1, 1, 1},
    {"Properties", MDX_F_PROPERTIES, 2, 3, 0},
    {"Qtd", MDX_F_QTD, 0, 1, 0},
    {"Rank", MDX_F_RANK, 2, 3, 0},
    {"Right", MDX_F_RIGHT, 2, 2, 0},
    {"Root", MDX_F_ROOT, 0, 1, 0},
    {"Round", MDX_F_ROUND, 1, 2, 0},
    {"SetToStr", MDX_F_SETTOSTR, 1, 1, 0},
    {"Siblings", MDX_F_SIBLINGS, 1, 1, 1},
    {"Sqr", MDX_F_SQRT, 1, 1, 0},
    {"Sqrt", MDX_F_SQRT, 1, 1, 0},
    {"StdDev", MDX_F_STDEV, 1, 2, 0},
    {"StdDevP", MDX_F_STDEVP, 1, 2, 0},
    {"Stdev", MDX_F_STDEV, 1, 2, 0},
    {"StdevP", MDX_F_STDEVP, 1, 2, 0},
    {"StripCalculatedMembers", MDX_F_STRIPCALCULATEDMEMBERS, 1, 1, 0},
    {"StrToMember", MDX_F_STRTOMEMBER, 1, 2, 0},
    {"StrToSet", MDX_F_STRTOSET, 1, 2, 0},
    {"StrToTuple", MDX_F_STRTOTUPLE, 1, 2, 0},
    {"StrToValue", MDX_F_STRTOVALUE, 1, 2, 0},
    {"Subset", MDX_F_SUBSET, 2, 3, 0},
    {"Sum", MDX_F_SUM, 1, 2, 0},
    {"Tail", MDX_F_TAIL, 1, 2, 0},
    {"ToggleDrillState", MDX_F_TOGGLEDRILLSTATE, 2, 4, 0},
    {"TopCount", MDX_F_TOPCOUNT, 2, 3, 0},
    {"TopPercent", MDX_F_TOPPERCENT, 3, 3, 0},
    {"TopSum", MDX_F_TOPSUM, 3, 3, 0},
    {"Trim", MDX_F_TRIM, 1, 1, 0},
    {"TupleToStr", MDX_F_TUPLETOSTR, 1, 1, 0},
    {"UCase", MDX_F_UCASE, 1, 1, 0},
    {"Union", MDX_F_UNION, 2, MANY, 0},
    {"UniqueName", MDX_F_UNIQUENAME, 1, 1, 1},
    {"Unorder", MDX_F_UNORDER, 1, 1, 0},
    {"UserName", MDX_F_USERNAME, 0, 0, 0},
    {"ValidMeasure", MDX_F_VALIDMEASURE, 1, 1, 0},
    {"Value", MDX_F_VALUE, 1, 1, 1},
    {"Var", MDX_F_VAR, 1, 2, 0},
    {"Variance", MDX_F_VAR, 1, 2, 0},
    {"VarianceP", MDX_F_VARP, 1, 2, 0},
    {"VarP", MDX_F_VARP, 1, 2, 0},
    {"Wtd", MDX_F_WTD, 0, 1, 0},
    {"Ytd", MDX_F_YTD, 0, 1, 0}
};

/* TYPE's words, by MDX_LEVEL_*. */
const char *const mdx_level_types[] = {
    "REGULAR", "YEARS", "HALF_YEARS", "QUARTERS", "MONTHS", "WEEKS", "DAYS", "HOURS", "MINUTES", "SECONDS", NULL
};

const mdx_function_t *mdx_function(const char *name, size_t length)
{
    size_t i;
    for (i = 0; i < sizeof(functions) / sizeof(functions[0]); i++)
        if (mdx_same(name, length, functions[i].name, strlen(functions[i].name))) return &functions[i];
    return NULL;
}

/* ---- Expressions -------------------------------------------------------- */

typedef struct parser {
    mdx_lex_t lex;
    mdx_pool_t *pool;
    db_t *db;
    unsigned depth;
} parser_t;

#define MAX_NESTING 256

static mdx_node_t *expression(parser_t *p);

static mdx_node_t *node(parser_t *p, int kind, size_t at)
{
    mdx_node_t *n;
    n = (mdx_node_t *)mdx_alloc(p->pool, sizeof(*n));
    if (!n) {
        p->lex.status = p->db->error.code;
        p->lex.token = MT_END;
        return NULL;
    }
    n->kind = kind;
    n->at = at;
    return n;
}

static int failed(parser_t *p)
{
    return p->lex.status != DB_OK;
}

static int expect(parser_t *p, int token, const char *message)
{
    if (failed(p)) return 0;
    if (p->lex.token != token) {
        mdx_syntax(&p->lex, message);
        return 0;
    }
    mdx_next(&p->lex);
    return 1;
}

/* Arguments and elements: up to the closing token, by commas. A comma
 * with nothing before it leaves an argument out. */
static int list(parser_t *p, int close, int missing, mdx_node_t ***out, size_t *count)
{
    mdx_node_t **items, **grown, *n;
    size_t cap;
    items = NULL;
    cap = 0;
    *count = 0;
    if (p->lex.token == close) {
        mdx_next(&p->lex);
        *out = NULL;
        return 1;
    }
    for (;;) {
        if (missing && (p->lex.token == MT_COMMA || p->lex.token == close)) n = node(p, MN_MISSING, p->lex.start);
        else n = expression(p);
        if (!n || failed(p)) return 0;
        if (*count == cap) {
            cap = cap ? cap * 2 : 4;
            grown = (mdx_node_t **)mdx_alloc(p->pool, cap * sizeof(*grown));
            if (!grown) {
                p->lex.status = p->db->error.code;
                return 0;
            }
            if (*count) memcpy(grown, items, *count * sizeof(*items));
            items = grown;
        }
        items[(*count)++] = n;
        if (p->lex.token == MT_COMMA) {
            mdx_next(&p->lex);
            continue;
        }
        if (p->lex.token != close) {
            mdx_syntax(&p->lex, close == MT_RBRACE ? "expected , or }" : "expected , or )");
            return 0;
        }
        mdx_next(&p->lex);
        *out = items;
        return 1;
    }
}

static int append_seg(parser_t *p, mdx_node_t *n, const char *name, size_t length, int quoted_name, int key)
{
    mdx_seg_t *segs;
    segs = (mdx_seg_t *)mdx_alloc(p->pool, (n->seg_count + 1) * sizeof(*segs));
    if (!segs) {
        p->lex.status = p->db->error.code;
        return 0;
    }
    if (n->seg_count) memcpy(segs, n->segs, n->seg_count * sizeof(*segs));
    segs[n->seg_count].name = name;
    segs[n->seg_count].length = length;
    segs[n->seg_count].quoted = quoted_name;
    segs[n->seg_count].key = key;
    n->segs = segs;
    n->seg_count++;
    return 1;
}

static mdx_node_t *call(parser_t *p, const mdx_function_t *f, mdx_node_t *object, size_t at)
{
    mdx_node_t *n, **args;
    size_t count, i;
    n = node(p, MN_CALL, at);
    if (!n) return NULL;
    n->fn = f->fn;
    n->text = f->name;
    n->length = strlen(f->name);
    n->method = object != NULL;
    args = NULL;
    count = 0;
    if (p->lex.token == MT_LPAREN) {
        mdx_next(&p->lex);
        if (!list(p, MT_RPAREN, 1, &args, &count)) return NULL;
    } else if (!f->property || !object) {
        mdx_syntax(&p->lex, "expected ( after the function's name");
        return NULL;
    }
    n->arg_count = count + (object ? 1 : 0);
    n->args = (mdx_node_t **)mdx_alloc(p->pool, (n->arg_count ? n->arg_count : 1) * sizeof(*n->args));
    if (!n->args) {
        p->lex.status = p->db->error.code;
        return NULL;
    }
    i = 0;
    if (object) n->args[i++] = object;
    if (count) memcpy(n->args + i, args, count * sizeof(*args));
    if (n->arg_count < f->min || n->arg_count > f->max) {
        p->lex.start = at;
        mdx_syntax(&p->lex, "wrong number of arguments");
        return NULL;
    }
    return n;
}

static mdx_node_t *case_expression(parser_t *p)
{
    mdx_node_t *n, *items[2 * 128 + 2];
    size_t count;
    n = node(p, MN_CASE, p->lex.start);
    if (!n) return NULL;
    mdx_next(&p->lex);
    count = 0;
    if (!mdx_word(&p->lex, "when")) {
        items[count++] = expression(p);
        n->case_operand = 1;
    }
    while (!failed(p) && mdx_take(&p->lex, "when")) {
        if (count + 2 > sizeof(items) / sizeof(items[0]) - 1) {
            mdx_syntax(&p->lex, "too many WHEN clauses");
            return NULL;
        }
        items[count++] = expression(p);
        if (!failed(p) && !mdx_take(&p->lex, "then")) {
            mdx_syntax(&p->lex, "expected THEN");
            return NULL;
        }
        items[count++] = expression(p);
    }
    if (failed(p)) return NULL;
    if (count < 2 + (size_t)n->case_operand) {
        mdx_syntax(&p->lex, "expected WHEN");
        return NULL;
    }
    if (mdx_take(&p->lex, "else")) {
        items[count++] = expression(p);
        n->case_else = 1;
    }
    if (failed(p)) return NULL;
    if (!mdx_take(&p->lex, "end")) {
        mdx_syntax(&p->lex, "expected END");
        return NULL;
    }
    n->args = (mdx_node_t **)mdx_alloc(p->pool, count * sizeof(*n->args));
    if (!n->args) {
        p->lex.status = p->db->error.code;
        return NULL;
    }
    memcpy(n->args, items, count * sizeof(*items));
    n->arg_count = count;
    return n;
}

static mdx_node_t *primary(parser_t *p)
{
    mdx_node_t *n;
    size_t at;
    at = p->lex.start;
    switch (p->lex.token) {
    case MT_NUMBER: {
        char *end;
        n = node(p, MN_NUMBER, at);
        if (!n) return NULL;
        n->text = p->lex.value;
        n->length = p->lex.length;
        n->number = strtod(p->lex.value, &end);
        if (!strchr(p->lex.value, '.') && !strchr(p->lex.value, 'e') && !strchr(p->lex.value, 'E') &&
            p->lex.length < 19) {
            n->integral = 1;
            n->integer = strtol(p->lex.value, &end, 10);
        }
        mdx_next(&p->lex);
        return n;
    }
    case MT_STRING:
        n = node(p, MN_STRING, at);
        if (!n) return NULL;
        n->text = p->lex.value;
        n->length = p->lex.length;
        mdx_next(&p->lex);
        return n;
    case MT_LBRACE:
        n = node(p, MN_SET, at);
        if (!n) return NULL;
        mdx_next(&p->lex);
        if (!list(p, MT_RBRACE, 0, &n->args, &n->arg_count)) return NULL;
        return n;
    case MT_LPAREN: {
        mdx_node_t **items;
        size_t count;
        mdx_next(&p->lex);
        if (p->lex.token == MT_RPAREN) {
            mdx_syntax(&p->lex, "a tuple needs a member");
            return NULL;
        }
        if (!list(p, MT_RPAREN, 0, &items, &count)) return NULL;
        if (count == 1) return items[0];
        n = node(p, MN_TUPLE, at);
        if (!n) return NULL;
        n->args = items;
        n->arg_count = count;
        return n;
    }
    case MT_QUOTED:
    case MT_KEY:
        n = node(p, MN_ID, at);
        if (!n || !append_seg(p, n, p->lex.value, p->lex.length, 1, p->lex.token == MT_KEY)) return NULL;
        mdx_next(&p->lex);
        return n;
    case MT_NAME: {
        const mdx_function_t *f;
        if (mdx_word(&p->lex, "null")) {
            mdx_next(&p->lex);
            return node(p, MN_NULL, at);
        }
        if (mdx_word(&p->lex, "true") || mdx_word(&p->lex, "false")) {
            n = node(p, MN_BOOL, at);
            if (!n) return NULL;
            n->boolean = mdx_word(&p->lex, "true");
            mdx_next(&p->lex);
            return n;
        }
        if (mdx_word(&p->lex, "case")) return case_expression(p);
        {
            /* Name( calls a function; any other name begins a path. */
            const char *name;
            size_t length;
            name = p->lex.value;
            length = p->lex.length;
            mdx_next(&p->lex);
            if (p->lex.token == MT_LPAREN) {
                f = mdx_function(name, length);
                if (!f) {
                    p->lex.start = at;
                    mdx_syntax(&p->lex, "unknown function");
                    return NULL;
                }
                return call(p, f, NULL, at);
            }
            n = node(p, MN_ID, at);
            if (!n || !append_seg(p, n, name, length, 0, 0)) return NULL;
            return n;
        }
    }
    default:
        mdx_syntax(&p->lex, "expected an expression");
        return NULL;
    }
}

/* object.Name, object.Name(...), object.[name], object.&[key]. */
static mdx_node_t *postfix(parser_t *p)
{
    mdx_node_t *n;
    n = primary(p);
    while (n && !failed(p) && p->lex.token == MT_DOT) {
        size_t at;
        mdx_next(&p->lex);
        at = p->lex.start;
        if (p->lex.token == MT_QUOTED || p->lex.token == MT_KEY) {
            if (n->kind != MN_ID) {
                /* A member's child by name, after a function. */
                mdx_node_t *id;
                id = node(p, MN_ID, at);
                if (!id || !append_seg(p, id, p->lex.value, p->lex.length, 1, p->lex.token == MT_KEY)) return NULL;
                mdx_next(&p->lex);
                {
                    mdx_node_t *c;
                    c = node(p, MN_CALL, at);
                    if (!c) return NULL;
                    c->fn = MDX_F_NAMED_CHILD;
                    c->text = "child";
                    c->length = 5;
                    c->args = (mdx_node_t **)mdx_alloc(p->pool, 2 * sizeof(*c->args));
                    if (!c->args) {
                        p->lex.status = p->db->error.code;
                        return NULL;
                    }
                    c->args[0] = n;
                    c->args[1] = id;
                    c->arg_count = 2;
                    c->method = 1;
                    n = c;
                }
                continue;
            }
            if (!append_seg(p, n, p->lex.value, p->lex.length, 1, p->lex.token == MT_KEY)) return NULL;
            mdx_next(&p->lex);
        } else if (p->lex.token == MT_NAME) {
            const mdx_function_t *f;
            const char *name;
            size_t length;
            name = p->lex.value;
            length = p->lex.length;
            f = mdx_function(name, length);
            mdx_next(&p->lex);
            if (f && (p->lex.token == MT_LPAREN || f->property)) {
                n = call(p, f, n, at);
            } else if (p->lex.token == MT_LPAREN) {
                p->lex.start = at;
                mdx_syntax(&p->lex, "unknown function");
                return NULL;
            } else if (n->kind == MN_ID) {
                if (!append_seg(p, n, name, length, 0, 0)) return NULL;
            } else {
                p->lex.start = at;
                mdx_syntax(&p->lex, "expected a function's name");
                return NULL;
            }
        } else {
            mdx_syntax(&p->lex, "expected a name after .");
            return NULL;
        }
    }
    return n;
}

static mdx_node_t *binary(parser_t *p, int op, size_t at, mdx_node_t *left, mdx_node_t *right)
{
    mdx_node_t *n;
    if (!left || !right) return NULL;
    n = node(p, MN_BINARY, at);
    if (!n) return NULL;
    n->op = op;
    n->args = (mdx_node_t **)mdx_alloc(p->pool, 2 * sizeof(*n->args));
    if (!n->args) {
        p->lex.status = p->db->error.code;
        return NULL;
    }
    n->args[0] = left;
    n->args[1] = right;
    n->arg_count = 2;
    return n;
}

static mdx_node_t *unary(parser_t *p, int op, size_t at, mdx_node_t *operand)
{
    mdx_node_t *n;
    if (!operand) return NULL;
    n = node(p, MN_UNARY, at);
    if (!n) return NULL;
    n->op = op;
    n->args = (mdx_node_t **)mdx_alloc(p->pool, sizeof(*n->args));
    if (!n->args) {
        p->lex.status = p->db->error.code;
        return NULL;
    }
    n->args[0] = operand;
    n->arg_count = 1;
    return n;
}

static mdx_node_t *range(parser_t *p)
{
    mdx_node_t *n;
    n = postfix(p);
    while (n && !failed(p) && p->lex.token == MT_COLON) {
        size_t at;
        at = p->lex.start;
        mdx_next(&p->lex);
        n = binary(p, MT_COLON, at, n, postfix(p));
    }
    return n;
}

static mdx_node_t *sign(parser_t *p)
{
    if (p->lex.token == MT_MINUS || p->lex.token == MT_PLUS) {
        size_t at;
        int op;
        at = p->lex.start;
        op = p->lex.token;
        mdx_next(&p->lex);
        if (++p->depth > MAX_NESTING) {
            mdx_syntax(&p->lex, "expression nested too deeply");
            return NULL;
        }
        {
            mdx_node_t *operand;
            operand = sign(p);
            p->depth--;
            if (op == MT_PLUS) return operand;
            return unary(p, MT_MINUS, at, operand);
        }
    }
    return range(p);
}

static mdx_node_t *product(parser_t *p)
{
    mdx_node_t *n;
    n = sign(p);
    while (n && !failed(p) && (p->lex.token == MT_STAR || p->lex.token == MT_SLASH)) {
        size_t at;
        int op;
        at = p->lex.start;
        op = p->lex.token;
        mdx_next(&p->lex);
        n = binary(p, op, at, n, sign(p));
    }
    return n;
}

static mdx_node_t *sum(parser_t *p)
{
    mdx_node_t *n;
    n = product(p);
    while (n && !failed(p) && (p->lex.token == MT_PLUS || p->lex.token == MT_MINUS || p->lex.token == MT_CONCAT)) {
        size_t at;
        int op;
        at = p->lex.start;
        op = p->lex.token;
        mdx_next(&p->lex);
        n = binary(p, op, at, n, product(p));
    }
    return n;
}

static mdx_node_t *comparison(parser_t *p)
{
    mdx_node_t *n;
    n = sum(p);
    while (n && !failed(p)) {
        size_t at;
        int op;
        at = p->lex.start;
        op = p->lex.token;
        if (op == MT_EQ || op == MT_NE || op == MT_LT || op == MT_GT || op == MT_LE || op == MT_GE) {
            mdx_next(&p->lex);
            n = binary(p, op, at, n, sum(p));
        } else if (mdx_word(&p->lex, "is")) {
            mdx_next(&p->lex);
            n = binary(p, MDX_OP_IS, at, n, sum(p));
        } else break;
    }
    return n;
}

static mdx_node_t *negation(parser_t *p)
{
    if (mdx_word(&p->lex, "not")) {
        size_t at;
        mdx_node_t *operand;
        at = p->lex.start;
        mdx_next(&p->lex);
        if (++p->depth > MAX_NESTING) {
            mdx_syntax(&p->lex, "expression nested too deeply");
            return NULL;
        }
        operand = negation(p);
        p->depth--;
        return unary(p, MDX_OP_NOT, at, operand);
    }
    return comparison(p);
}

static mdx_node_t *conjunction(parser_t *p)
{
    mdx_node_t *n;
    n = negation(p);
    while (n && !failed(p) && mdx_word(&p->lex, "and")) {
        size_t at;
        at = p->lex.start;
        mdx_next(&p->lex);
        n = binary(p, MDX_OP_AND, at, n, negation(p));
    }
    return n;
}

static mdx_node_t *expression(parser_t *p)
{
    mdx_node_t *n;
    if (++p->depth > MAX_NESTING) {
        mdx_syntax(&p->lex, "expression nested too deeply");
        return NULL;
    }
    n = conjunction(p);
    while (n && !failed(p) && (mdx_word(&p->lex, "or") || mdx_word(&p->lex, "xor"))) {
        size_t at;
        int op;
        at = p->lex.start;
        op = mdx_word(&p->lex, "or") ? MDX_OP_OR : MDX_OP_XOR;
        mdx_next(&p->lex);
        n = binary(p, op, at, n, conjunction(p));
    }
    p->depth--;
    if (failed(p)) return NULL;
    return n;
}

/* ---- Queries ------------------------------------------------------------ */

/* A name as WITH and FROM write it: [a].[b] or a.b. */
static int path(parser_t *p, mdx_seg_t **segs, size_t *count)
{
    mdx_node_t holder;
    memset(&holder, 0, sizeof(holder));
    for (;;) {
        if (p->lex.token == MT_QUOTED || p->lex.token == MT_NAME || p->lex.token == MT_KEY) {
            if (!append_seg(p, &holder, p->lex.value, p->lex.length, p->lex.token != MT_NAME,
                            p->lex.token == MT_KEY))
                return 0;
            mdx_next(&p->lex);
        } else {
            mdx_syntax(&p->lex, "expected a name");
            return 0;
        }
        if (p->lex.token != MT_DOT) break;
        mdx_next(&p->lex);
    }
    *segs = holder.segs;
    *count = holder.seg_count;
    return 1;
}

/* A formula given as a string, as older MDX writes it: AS 'expr'. */
static mdx_node_t *formula(parser_t *p)
{
    if (p->lex.token == MT_STRING) {
        mdx_node_t *n;
        parser_t inner;
        size_t at;
        at = p->lex.start;
        memset(&inner, 0, sizeof(inner));
        inner.pool = p->pool;
        inner.db = p->db;
        mdx_lex_init(&inner.lex, p->db, p->pool, p->lex.value, p->lex.length, 0);
        inner.lex.base = p->lex.base + at + 1;
        n = expression(&inner);
        if (!failed(&inner) && inner.lex.token != MT_END) mdx_syntax(&inner.lex, "unexpected text after the formula");
        if (failed(&inner)) {
            p->lex.status = inner.lex.status;
            p->lex.token = MT_END;
            return NULL;
        }
        mdx_next(&p->lex);
        return n;
    }
    return expression(p);
}

static int with_clause(parser_t *p, mdx_query_t *q)
{
    mdx_with_t *items, *grown;
    size_t cap;
    items = NULL;
    cap = 0;
    while (!failed(p) && (mdx_word(&p->lex, "member") || mdx_word(&p->lex, "set") ||
                          mdx_word(&p->lex, "calculated"))) {
        mdx_with_t w;
        memset(&w, 0, sizeof(w));
        if (mdx_take(&p->lex, "calculated")) {
            if (!mdx_word(&p->lex, "member")) {
                mdx_syntax(&p->lex, "expected MEMBER");
                return 0;
            }
        }
        w.set = mdx_word(&p->lex, "set");
        mdx_next(&p->lex);
        w.at = p->lex.start;
        if (!path(p, &w.segs, &w.seg_count)) return 0;
        if (!mdx_take(&p->lex, "as")) {
            mdx_syntax(&p->lex, "expected AS");
            return 0;
        }
        w.formula = formula(p);
        if (!w.formula) return 0;
        while (!failed(p) && p->lex.token == MT_COMMA) {
            /* Properties: SOLVE_ORDER = n counts; the rest are read. */
            int solve;
            mdx_node_t *value;
            mdx_next(&p->lex);
            if (p->lex.token != MT_NAME) {
                mdx_syntax(&p->lex, "expected a property's name");
                return 0;
            }
            solve = mdx_word(&p->lex, "solve_order");
            mdx_next(&p->lex);
            if (!expect(p, MT_EQ, "expected =")) return 0;
            value = expression(p);
            if (!value) return 0;
            if (solve) {
                if (value->kind == MN_UNARY && value->args[0]->kind == MN_NUMBER && value->args[0]->integral)
                    w.solve_order = -value->args[0]->integer;
                else if (value->kind == MN_NUMBER && value->integral) w.solve_order = value->integer;
                else {
                    p->lex.start = value->at;
                    mdx_syntax(&p->lex, "SOLVE_ORDER needs an integer");
                    return 0;
                }
            }
        }
        if (q->with_count == cap) {
            cap = cap ? cap * 2 : 8;
            grown = (mdx_with_t *)mdx_alloc(p->pool, cap * sizeof(*grown));
            if (!grown) {
                p->lex.status = p->db->error.code;
                return 0;
            }
            if (q->with_count) memcpy(grown, items, q->with_count * sizeof(*items));
            items = grown;
        }
        items[q->with_count++] = w;
        q->withs = items;
    }
    if (failed(p)) return 0;
    if (!q->with_count) {
        mdx_syntax(&p->lex, "expected MEMBER or SET");
        return 0;
    }
    return 1;
}

/* ON COLUMNS, ROWS, PAGES, SECTIONS, CHAPTERS, AXIS(n) or n. */
static int axis_number(parser_t *p, size_t *out)
{
    static const char *const names[] = {"columns", "rows", "pages", "sections", "chapters"};
    size_t i;
    for (i = 0; i < 5; i++)
        if (mdx_take(&p->lex, names[i])) {
            *out = i;
            return 1;
        }
    if (mdx_take(&p->lex, "axis")) {
        if (!expect(p, MT_LPAREN, "expected (")) return 0;
        if (p->lex.token != MT_NUMBER || strchr(p->lex.value, '.') || strchr(p->lex.value, 'e') ||
            strchr(p->lex.value, 'E') || p->lex.length > 3) {
            mdx_syntax(&p->lex, "expected an axis number");
            return 0;
        }
        *out = (size_t)atoi(p->lex.value);
        mdx_next(&p->lex);
        return expect(p, MT_RPAREN, "expected )");
    }
    if (p->lex.token == MT_NUMBER && !strchr(p->lex.value, '.') && !strchr(p->lex.value, 'e') &&
        !strchr(p->lex.value, 'E') && p->lex.length <= 3) {
        *out = (size_t)atoi(p->lex.value);
        mdx_next(&p->lex);
        return 1;
    }
    mdx_syntax(&p->lex, "expected COLUMNS, ROWS, PAGES, SECTIONS, CHAPTERS or AXIS(n)");
    return 0;
}

/* DIMENSION PROPERTIES and CELL PROPERTIES name what a cell set carries:
 * read, and the rows stay as they are. */
static int property_names(parser_t *p)
{
    for (;;) {
        mdx_seg_t *segs;
        size_t count;
        if (!path(p, &segs, &count)) return 0;
        if (p->lex.token != MT_COMMA) return 1;
        mdx_next(&p->lex);
    }
}

static int axes(parser_t *p, mdx_query_t *q)
{
    int seen[MDX_MAX_AXES];
    size_t i;
    memset(seen, 0, sizeof(seen));
    if (mdx_word(&p->lex, "from")) return 1;
    for (;;) {
        mdx_axis_t a;
        size_t number, at;
        memset(&a, 0, sizeof(a));
        a.at = p->lex.start;
        if (mdx_word(&p->lex, "non")) {
            mdx_next(&p->lex);
            if (!mdx_take(&p->lex, "empty")) {
                mdx_syntax(&p->lex, "expected EMPTY");
                return 0;
            }
            a.non_empty = 1;
        }
        a.set = expression(p);
        if (!a.set) return 0;
        if (mdx_word(&p->lex, "dimension") || mdx_word(&p->lex, "properties")) {
            if (mdx_take(&p->lex, "dimension") && !mdx_word(&p->lex, "properties")) {
                mdx_syntax(&p->lex, "expected PROPERTIES");
                return 0;
            }
            mdx_next(&p->lex);
            if (!property_names(p)) return 0;
        }
        if (!mdx_take(&p->lex, "on")) {
            mdx_syntax(&p->lex, "expected ON and an axis");
            return 0;
        }
        at = p->lex.start;
        if (!axis_number(p, &number)) return 0;
        if (number >= MDX_MAX_AXES) {
            p->lex.start = at;
            mdx_syntax(&p->lex, "too many axes");
            return 0;
        }
        if (seen[number]) {
            p->lex.start = at;
            mdx_syntax(&p->lex, "the axis is named twice");
            return 0;
        }
        seen[number] = 1;
        q->axes[number] = a;
        if (number + 1 > q->axis_count) q->axis_count = number + 1;
        if (p->lex.token != MT_COMMA) break;
        mdx_next(&p->lex);
    }
    for (i = 0; i < q->axis_count; i++)
        if (!seen[i]) {
            mdx_syntax(&p->lex, i == 0 ? "a query with axes needs axis 0 (COLUMNS)"
                                       : "axes must be numbered from 0 without gaps");
            return 0;
        }
    return 1;
}

/* RETURN a, b, ...: what DRILLTHROUGH's rows hold. */
static int return_list(parser_t *p, mdx_query_t *q)
{
    mdx_node_t **items, **grown;
    size_t cap;
    items = NULL;
    cap = 0;
    for (;;) {
        mdx_node_t *n;
        n = expression(p);
        if (!n) return 0;
        if (q->return_count == cap) {
            cap = cap ? cap * 2 : 8;
            grown = (mdx_node_t **)mdx_alloc(p->pool, cap * sizeof(*grown));
            if (!grown) {
                p->lex.status = p->db->error.code;
                return 0;
            }
            if (q->return_count) memcpy(grown, items, q->return_count * sizeof(*items));
            items = grown;
        }
        items[q->return_count++] = n;
        q->returns = items;
        if (p->lex.token != MT_COMMA) return 1;
        mdx_next(&p->lex);
    }
}

/* Offsets of a formula kept in the cube point into no statement's text. */
static void unplace(mdx_node_t *n, unsigned depth)
{
    size_t i;
    if (!n || depth > 1000) return;
    n->at = 0;
    for (i = 0; i < n->arg_count; i++) unplace(n->args[i], depth + 1);
}

/* The cube's CALCULATED MEASUREs, as WITH MEMBERs ahead of the query's own:
 * a query's member of the same name hides the cube's. */
static db_status_t cube_members(db_t *db, mdx_query_t *q)
{
    const mdx_cube_def_t *c;
    mdx_with_t *all;
    size_t i, n, objects;
    db_status_t status;
    c = q->cube;
    for (i = objects = 0; i < ds_vec_size(&db->mdx_objects); i++) {
        const db_mdx_object_t *o;
        o = (const db_mdx_object_t *)ds_vec_at(&db->mdx_objects, i);
        if (mdx_same(o->cube, strlen(o->cube), c->name, strlen(c->name))) objects++;
    }
    if (!c->calc_count && !objects) return DB_OK;
    all = (mdx_with_t *)mdx_alloc(&q->pool, (c->calc_count + objects + q->with_count) * sizeof(*all));
    if (!all) return db->error.code;
    for (i = 0; i < c->calc_count; i++) {
        mdx_with_t *w;
        mdx_seg_t *segs;
        w = &all[i];
        segs = (mdx_seg_t *)mdx_alloc(&q->pool, 2 * sizeof(*segs));
        if (!segs) return db->error.code;
        segs[0].name = "Measures";
        segs[0].length = 8;
        segs[0].quoted = 1;
        segs[1].name = c->calcs[i].name;
        segs[1].length = strlen(c->calcs[i].name);
        segs[1].quoted = 1;
        w->segs = segs;
        w->seg_count = 2;
        w->solve_order = c->calcs[i].solve_order;
        status = mdx_parse_expression(db, &q->pool, c->calcs[i].formula, strlen(c->calcs[i].formula), &w->formula);
        if (status != DB_OK) {
            db->error.offset = 0;
            return status;
        }
        unplace(w->formula, 0);
    }
    /* Then the session's members and sets of the cube, as CREATEd. */
    for (i = 0, n = c->calc_count; i < ds_vec_size(&db->mdx_objects); i++) {
        const db_mdx_object_t *o;
        mdx_with_t *w;
        parser_t p;
        char *text;
        o = (const db_mdx_object_t *)ds_vec_at(&db->mdx_objects, i);
        if (!mdx_same(o->cube, strlen(o->cube), c->name, strlen(c->name))) continue;
        w = &all[n++];
        memset(w, 0, sizeof(*w));
        memset(&p, 0, sizeof(p));
        p.pool = &q->pool;
        p.db = db;
        text = mdx_copy(&q->pool, o->path, strlen(o->path));
        if (!text) return db->error.code;
        mdx_lex_init(&p.lex, db, &q->pool, text, strlen(text), 0);
        if (failed(&p) || !path(&p, &w->segs, &w->seg_count)) return p.lex.status;
        w->set = o->set;
        w->solve_order = o->solve_order;
        status = mdx_parse_expression(db, &q->pool, o->formula, strlen(o->formula), &w->formula);
        if (status != DB_OK) {
            db->error.offset = 0;
            return status;
        }
        unplace(w->formula, 0);
    }
    if (q->with_count) memcpy(all + n, q->withs, q->with_count * sizeof(*all));
    q->withs = all;
    q->with_count += n;
    q->cube_withs = n;
    return DB_OK;
}

/* ---- Session members and sets -------------------------------------------- */

typedef struct session_item {
    int set;
    mdx_seg_t *segs;               /* The cube, then the name's own segments. */
    size_t seg_count;
    char *formula;                 /* CREATE: the formula as text. */
    long solve_order;
} session_item_t;

/* The text after CREATE or DROP: [SESSION] [CALCULATED] MEMBER
 * cube.dimension...name [AS formula [, property = value]...], or
 * [SESSION] SET cube.name [AS formula]. The formula is parsed now and kept
 * as text; its names are resolved by each query, as a cube's are. */
static db_status_t session_parse(db_t *db, mdx_pool_t *pool, const char *text, size_t size, size_t base,
                                 int creating, session_item_t *out)
{
    parser_t p;
    size_t at, i;
    memset(out, 0, sizeof(*out));
    memset(&p, 0, sizeof(p));
    p.pool = pool;
    p.db = db;
    mdx_lex_init(&p.lex, db, pool, text, size, 0);
    p.lex.base = base;
    mdx_take(&p.lex, "session");
    if (creating) mdx_take(&p.lex, "calculated");
    if (!mdx_word(&p.lex, "member") && !mdx_word(&p.lex, "set")) return mdx_syntax(&p.lex, "expected MEMBER or SET");
    out->set = mdx_word(&p.lex, "set");
    mdx_next(&p.lex);
    at = p.lex.start;
    if (!path(&p, &out->segs, &out->seg_count)) return p.lex.status;
    for (i = 0; i < out->seg_count && !out->segs[i].key; i++) {}
    if (i < out->seg_count || out->seg_count < (out->set ? 2u : 3u) || (out->set && out->seg_count > 2) ||
        mdx_same(out->segs[0].name, out->segs[0].length, "currentcube", 11)) {
        p.lex.start = at;
        return mdx_syntax(&p.lex, out->set ? "expected [cube].[set's name]" :
                                  "expected [cube].[dimension or Measures]...[member's name]");
    }
    if (creating) {
        size_t from, end;
        if (!mdx_take(&p.lex, "as")) return mdx_syntax(&p.lex, "expected AS");
        from = p.lex.start;
        if (p.lex.token == MT_STRING) {
            out->formula = mdx_copy(pool, p.lex.value, p.lex.length);
            if (!out->formula) return db->error.code;
        }
        if (!formula(&p)) return p.lex.status;
        if (!out->formula) {
            end = p.lex.start;
            while (end > from && (text[end - 1] == ' ' || text[end - 1] == '\n' || text[end - 1] == '\t' ||
                                  text[end - 1] == '\r')) end--;
            out->formula = mdx_copy(pool, text + from, end - from);
            if (!out->formula) return db->error.code;
        }
        while (!failed(&p) && p.lex.token == MT_COMMA) {
            /* Properties: SOLVE_ORDER = n counts; the rest are read. */
            mdx_node_t *value;
            int solve;
            mdx_next(&p.lex);
            if (p.lex.token != MT_NAME) return mdx_syntax(&p.lex, "expected a property's name");
            solve = mdx_word(&p.lex, "solve_order");
            mdx_next(&p.lex);
            if (!expect(&p, MT_EQ, "expected =")) return p.lex.status;
            value = expression(&p);
            if (!value) return p.lex.status;
            if (!solve) continue;
            if (value->kind == MN_UNARY && value->args[0]->kind == MN_NUMBER && value->args[0]->integral)
                out->solve_order = -value->args[0]->integer;
            else if (value->kind == MN_NUMBER && value->integral) out->solve_order = value->integer;
            else {
                p.lex.start = value->at - base;
                return mdx_syntax(&p.lex, "SOLVE_ORDER needs an integer");
            }
        }
    }
    if (!failed(&p) && p.lex.token != MT_END) return mdx_syntax(&p.lex, "unexpected text after the statement");
    return failed(&p) ? p.lex.status : DB_OK;
}

/* [segment].[segment]...: the name's own segments after the cube. */
static char *session_path(mdx_pool_t *pool, const session_item_t *item)
{
    db_sql_text_t b;
    size_t i, j;
    char *out;
    memset(&b, 0, sizeof(b));
    b.db = pool->db;
    for (i = 1; i < item->seg_count; i++) {
        if (i > 1) db_sql_add(&b, ".", 1);
        db_sql_add(&b, "[", 1);
        for (j = 0; j < item->segs[i].length; j++) {
            db_sql_add(&b, item->segs[i].name + j, 1);
            if (item->segs[i].name[j] == ']') db_sql_add(&b, "]", 1);
        }
        db_sql_add(&b, "]", 1);
    }
    out = b.failed ? NULL : mdx_copy(pool, b.data ? b.data : "", b.size);
    db_free(pool->db, b.data);
    return out;
}

static void object_free(db_t *db, db_mdx_object_t *o)
{
    db_free(db, o->cube);
    db_free(db, o->path);
    db_free(db, o->formula);
}

void db_mdx_objects_free(db_t *db, ds_vec_t *objects)
{
    size_t i;
    for (i = 0; i < ds_vec_size(objects); i++) object_free(db, (db_mdx_object_t *)ds_vec_at(objects, i));
    ds_vec_destroy(objects);
}

db_status_t db_mdx_session_check(db_stmt_t *s, size_t base)
{
    mdx_pool_t pool;
    session_item_t item;
    db_status_t status;
    mdx_pool_init(&pool, s->db);
    status = session_parse(s->db, &pool, s->cube_text, strlen(s->cube_text), base, s->cube_flags & 1, &item);
    if (status == DB_OK && item.set) s->cube_flags |= 8;
    mdx_pool_free(&pool);
    return status;
}

const char *db_mdx_session_tag(const db_stmt_t *s)
{
    if (s->cube_flags & 1) return (s->cube_flags & 8) ? "CREATE SET" : "CREATE MEMBER";
    return (s->cube_flags & 8) ? "DROP SET" : "DROP MEMBER";
}

/* A member's dimension (or Measures) must be the cube's; a measure's name
 * must not be one the cube has. */
static db_status_t session_names(db_t *db, const mdx_cube_def_t *c, const session_item_t *item)
{
    const mdx_seg_t *d, *last;
    size_t i;
    char message[MDX_MAX_NAME + 80];
    if (item->set) return DB_OK;
    d = &item->segs[1];
    last = &item->segs[item->seg_count - 1];
    if (mdx_same(d->name, d->length, "measures", 8)) {
        int taken;
        taken = 0;
        for (i = 0; i < c->measure_count; i++)
            if (mdx_same(c->measures[i].name, strlen(c->measures[i].name), last->name, last->length)) taken = 1;
        for (i = 0; i < c->calc_count; i++)
            if (mdx_same(c->calcs[i].name, strlen(c->calcs[i].name), last->name, last->length)) taken = 1;
        if (!taken) return DB_OK;
        sprintf(message, "the cube already has a measure %.*s", (int)(last->length > 100 ? 100 : last->length),
                last->name);
        return db_fail_state(db, "42710", DB_CONSTRAINT, 0, message);
    }
    for (i = 0; i < c->dim_count; i++)
        if (mdx_same(c->dims[i].name, strlen(c->dims[i].name), d->name, d->length)) return DB_OK;
    sprintf(message, "the cube has no dimension %.*s", (int)(d->length > 100 ? 100 : d->length), d->name);
    return db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
}

db_status_t db_mdx_session(db_stmt_t *s)
{
    db_t *db;
    mdx_pool_t pool;
    session_item_t item;
    mdx_cube_def_t *cube;
    db_mdx_object_t o, *x;
    char *path, message[MDX_MAX_NAME + 80];
    size_t i, n;
    db_status_t status;
    db = s->db;
    mdx_pool_init(&pool, db);
    path = NULL;
    status = session_parse(db, &pool, s->cube_text, strlen(s->cube_text), 0, s->cube_flags & 1, &item);
    if (status == DB_OK) {
        status = mdx_cube_load(db, &pool, item.segs[0].name, item.segs[0].length, &cube);
        if (status == DB_NOT_FOUND) {
            n = item.segs[0].length > 100 ? 100 : item.segs[0].length;
            sprintf(message, "unknown cube %.*s", (int)n, item.segs[0].name);
            status = db_fail_state(db, "42P01", DB_NOT_FOUND, 0, message);
        }
    }
    if (status == DB_OK) {
        path = session_path(&pool, &item);
        if (!path) status = db_alloc_error(db);
    }
    for (i = 0; status == DB_OK && i < ds_vec_size(&db->mdx_objects); i++) {
        x = (db_mdx_object_t *)ds_vec_at(&db->mdx_objects, i);
        if (x->set == item.set && mdx_same(x->cube, strlen(x->cube), cube->name, strlen(cube->name)) &&
            mdx_same(x->path, strlen(x->path), path, strlen(path))) break;
    }
    if (status == DB_OK && !(s->cube_flags & 1)) {
        if (i == ds_vec_size(&db->mdx_objects)) {
            sprintf(message, "the session has no %s %.*s", item.set ? "set" : "member", 100, path);
            status = db_fail_state(db, "42704", DB_NOT_FOUND, 0, message);
        } else {
            object_free(db, (db_mdx_object_t *)ds_vec_at(&db->mdx_objects, i));
            ds_vec_erase(&db->mdx_objects, i, NULL);
        }
    } else if (status == DB_OK) {
        if (i < ds_vec_size(&db->mdx_objects)) {
            sprintf(message, "the session already has the %s %.*s; drop it first", item.set ? "set" : "member", 100,
                    path);
            status = db_fail_state(db, "42710", DB_CONSTRAINT, 0, message);
        }
        if (status == DB_OK) status = session_names(db, cube, &item);
        if (status == DB_OK) {
            memset(&o, 0, sizeof(o));
            o.cube = db_copy(db, cube->name, strlen(cube->name));
            o.path = db_copy(db, path, strlen(path));
            o.formula = db_copy(db, item.formula, strlen(item.formula));
            o.solve_order = item.solve_order;
            o.set = item.set;
            if (!o.cube || !o.path || !o.formula || ds_vec_push(&db->mdx_objects, &o) != DS_OK) {
                object_free(db, &o);
                status = db_alloc_error(db);
            }
        }
    }
    mdx_pool_free(&pool);
    return status;
}

/* FROM ( SELECT axes FROM cube-or-subselect [WHERE slicer] ): a
 * subselect, whose axes' members become the space the query reads. */
static int subselect(parser_t *p, mdx_query_t *owner, mdx_seg_t **cube, size_t *cube_count, size_t *cube_at)
{
    mdx_query_t *sub;
    if (++p->depth > MAX_NESTING) {
        mdx_syntax(&p->lex, "subselects nest too deeply");
        return 0;
    }
    mdx_next(&p->lex);
    if (!mdx_take(&p->lex, "select")) {
        mdx_syntax(&p->lex, "expected SELECT in the subselect");
        return 0;
    }
    sub = (mdx_query_t *)mdx_alloc(p->pool, sizeof(*sub));
    if (!sub) {
        p->lex.status = p->db->error.code;
        return 0;
    }
    memset(sub, 0, sizeof(*sub));
    if (!axes(p, sub)) return 0;
    if (!mdx_take(&p->lex, "from")) {
        mdx_syntax(&p->lex, "expected FROM");
        return 0;
    }
    *cube_at = p->lex.start;
    if (p->lex.token == MT_LPAREN) {
        if (!subselect(p, sub, cube, cube_count, cube_at)) return 0;
    } else if (!path(p, cube, cube_count)) return 0;
    if (mdx_take(&p->lex, "where")) {
        sub->slicer = expression(p);
        if (!sub->slicer) return 0;
    }
    if (!expect(p, MT_RPAREN, "expected ) after the subselect")) return 0;
    p->depth--;
    owner->sub = sub;
    return 1;
}

static db_status_t finish(parser_t *p, mdx_query_t *q, db_status_t status)
{
    if (status != DB_OK) {
        mdx_query_free(p->db, q);
        return status;
    }
    return DB_OK;
}

db_status_t mdx_parse_query(db_t *db, const char *text, size_t size, mdx_query_t **out)
{
    mdx_query_t *q, holder;
    parser_t p;
    mdx_seg_t *cube;
    size_t cube_count, cube_at;
    db_status_t status;
    *out = NULL;
    memset(&holder, 0, sizeof(holder));
    mdx_pool_init(&holder.pool, db);
    q = (mdx_query_t *)mdx_alloc(&holder.pool, sizeof(*q));
    if (!q) {
        mdx_pool_free(&holder.pool);
        return db->error.code;
    }
    q->pool = holder.pool;
    memset(&p, 0, sizeof(p));
    p.pool = &q->pool;
    p.db = db;
    q->text = mdx_copy(&q->pool, text, size);
    if (!q->text) return finish(&p, q, db->error.code);
    mdx_lex_init(&p.lex, db, &q->pool, q->text, size, 0);
    if (mdx_take(&p.lex, "explain")) q->explain = 1;
    if (mdx_take(&p.lex, "drillthrough")) {
        /* DRILLTHROUGH [MAXROWS n] [FIRSTROWSET n] SELECT ... [RETURN ...]:
         * one rowset, so FIRSTROWSET is read and changes nothing. */
        q->drillthrough = 1;
        for (;;) {
            int rows;
            rows = mdx_word(&p.lex, "maxrows");
            if (!rows && !mdx_word(&p.lex, "firstrowset")) break;
            mdx_next(&p.lex);
            if (p.lex.token != MT_NUMBER || strspn(p.lex.value, "0123456789") != p.lex.length || p.lex.length > 9)
                return finish(&p, q, mdx_syntax(&p.lex, "expected a row count"));
            if (rows) q->max_rows = atol(p.lex.value);
            mdx_next(&p.lex);
        }
    }
    if (mdx_take(&p.lex, "with") && !with_clause(&p, q)) return finish(&p, q, p.lex.status);
    if (!mdx_take(&p.lex, "select")) return finish(&p, q, mdx_syntax(&p.lex, "expected SELECT"));
    if (!axes(&p, q)) return finish(&p, q, p.lex.status);
    if (!mdx_take(&p.lex, "from")) return finish(&p, q, mdx_syntax(&p.lex, "expected FROM"));
    cube_at = p.lex.start;
    if (p.lex.token == MT_LPAREN) {
        if (!subselect(&p, q, &cube, &cube_count, &cube_at)) return finish(&p, q, p.lex.status);
    } else if (!path(&p, &cube, &cube_count)) return finish(&p, q, p.lex.status);
    if (cube_count != 1 || cube[0].key) {
        p.lex.start = cube_at;
        return finish(&p, q, mdx_syntax(&p.lex, "expected a cube's name"));
    }
    if (mdx_take(&p.lex, "where")) {
        q->slicer = expression(&p);
        if (!q->slicer) return finish(&p, q, p.lex.status);
    }
    if (mdx_word(&p.lex, "cell")) {
        mdx_next(&p.lex);
        if (!mdx_take(&p.lex, "properties")) return finish(&p, q, mdx_syntax(&p.lex, "expected PROPERTIES"));
        if (!property_names(&p)) return finish(&p, q, p.lex.status);
    }
    if (q->drillthrough && mdx_take(&p.lex, "return") && !return_list(&p, q)) return finish(&p, q, p.lex.status);
    while (p.lex.token == MT_SEMI) mdx_next(&p.lex);
    if (p.lex.token != MT_END) return finish(&p, q, mdx_syntax(&p.lex, "unexpected text after the query"));
    if (failed(&p)) return finish(&p, q, p.lex.status);
    status = mdx_cube_load(db, &q->pool, cube[0].name, cube[0].length, &q->cube);
    if (status == DB_NOT_FOUND) {
        char message[MDX_MAX_NAME + 32];
        sprintf(message, "unknown cube %.*s", (int)(cube[0].length < 100 ? cube[0].length : 100), cube[0].name);
        status = db_fail_state(db, "42P01", DB_NOT_FOUND, cube_at, message);
    }
    if (status == DB_OK) status = cube_members(db, q);
    if (status != DB_OK) return finish(&p, q, status);
    *out = q;
    return DB_OK;
}

db_status_t mdx_parse_expression(db_t *db, mdx_pool_t *pool, const char *text, size_t size, mdx_node_t **out)
{
    parser_t p;
    char *copy;
    *out = NULL;
    memset(&p, 0, sizeof(p));
    p.pool = pool;
    p.db = db;
    copy = mdx_copy(pool, text, size);
    if (!copy) return db->error.code;
    mdx_lex_init(&p.lex, db, pool, copy, size, 0);
    *out = expression(&p);
    if (!failed(&p) && p.lex.token != MT_END) mdx_syntax(&p.lex, "unexpected text after the expression");
    if (failed(&p)) {
        *out = NULL;
        return p.lex.status;
    }
    return DB_OK;
}

void mdx_query_free(db_t *db, mdx_query_t *q)
{
    mdx_pool_t pool;
    (void)db;
    if (!q) return;
    pool = q->pool;
    mdx_pool_free(&pool);
}

/* ---- Statements ---------------------------------------------------------- */

/* A scan for words only: names, numbers, quoted runs and punctuation. */
typedef struct scan {
    const char *text;
    size_t size, at;
    size_t start, length;          /* The current word. */
    int kind;                      /* 0 end, 'w' word, 'n' number, or the character. */
} scan_t;

static void scan_next(scan_t *s)
{
    int c;
    for (;;) {
        while (s->at < s->size && (s->text[s->at] == ' ' || s->text[s->at] == '\t' || s->text[s->at] == '\n' ||
                                   s->text[s->at] == '\r' || s->text[s->at] == '\f'))
            s->at++;
        if (s->at + 1 < s->size && ((s->text[s->at] == '-' && s->text[s->at + 1] == '-') ||
                                    (s->text[s->at] == '/' && s->text[s->at + 1] == '/'))) {
            while (s->at < s->size && s->text[s->at] != '\n') s->at++;
            continue;
        }
        if (s->at + 1 < s->size && s->text[s->at] == '/' && s->text[s->at + 1] == '*') {
            s->at += 2;
            while (s->at + 1 < s->size && !(s->text[s->at] == '*' && s->text[s->at + 1] == '/')) s->at++;
            s->at = s->at + 2 <= s->size ? s->at + 2 : s->size;
            continue;
        }
        break;
    }
    s->start = s->at;
    if (s->at >= s->size) {
        s->kind = 0;
        s->length = 0;
        return;
    }
    c = (unsigned char)s->text[s->at];
    if (name_start(c, 0)) {
        while (s->at < s->size && name_char((unsigned char)s->text[s->at])) s->at++;
        s->kind = 'w';
    } else if (digit(c)) {
        while (s->at < s->size && (digit((unsigned char)s->text[s->at]) || s->text[s->at] == '.')) s->at++;
        s->kind = 'n';
    } else if (c == '\'' || c == '"' || c == '[') {
        int close;
        close = c == '[' ? ']' : c;
        s->at++;
        while (s->at < s->size) {
            if (s->text[s->at] == close) {
                if (s->at + 1 < s->size && s->text[s->at + 1] == close) {
                    s->at += 2;
                    continue;
                }
                s->at++;
                break;
            }
            s->at++;
        }
        s->kind = c;
    } else {
        s->at++;
        s->kind = c;
    }
    s->length = s->at - s->start;
}

static int scan_word(const scan_t *s, const char *word)
{
    return s->kind == 'w' && mdx_same(s->text + s->start, s->length, word, strlen(word));
}

/* SELECT ... ON COLUMNS before FROM, SELECT NON EMPTY, SELECT {, SELECT
 * FROM [cube], WITH MEMBER or SET and a name: text only MDX reads. */
static int mdx_select(scan_t *s)
{
    size_t depth;
    scan_next(s);
    if (scan_word(s, "non") || s->kind == '{') return 1;
    if (scan_word(s, "from")) {
        scan_next(s);
        if (s->kind == '(') {
            /* SELECT FROM (SELECT ...): MDX when the subselect is. */
            scan_next(s);
            return scan_word(s, "select") && mdx_select(s);
        }
        return s->kind == '[';
    }
    depth = 0;
    while (s->kind) {
        if (s->kind == '(' || s->kind == '{') depth++;
        else if ((s->kind == ')' || s->kind == '}') && depth) depth--;
        else if (!depth && scan_word(s, "from")) return 0;
        else if (!depth && scan_word(s, "on")) {
            scan_next(s);
            if (s->kind == 'n' || scan_word(s, "columns") || scan_word(s, "rows") || scan_word(s, "pages") ||
                scan_word(s, "sections") || scan_word(s, "chapters") || scan_word(s, "axis"))
                return 1;
            continue;
        }
        scan_next(s);
    }
    return 0;
}

int db_mdx_text(const char *sql, size_t size, int mdx_mode)
{
    scan_t s;
    memset(&s, 0, sizeof(s));
    s.text = sql;
    s.size = size;
    scan_next(&s);
    if (scan_word(&s, "explain")) scan_next(&s);
    if (scan_word(&s, "drillthrough")) return 1;
    if (mdx_mode) return scan_word(&s, "select") || scan_word(&s, "with");
    if (scan_word(&s, "with")) {
        scan_next(&s);
        if (scan_word(&s, "calculated")) return 1;
        if (!scan_word(&s, "member") && !scan_word(&s, "set")) return 0;
        scan_next(&s);
        return s.kind && s.kind != '(' && !scan_word(&s, "as") && s.kind != ',';
    }
    if (scan_word(&s, "select")) return mdx_select(&s);
    return 0;
}

db_status_t db_mdx_prepare(db_t *db, const char *sql, size_t size, db_stmt_t **out)
{
    mdx_query_t *q;
    db_stmt_t *s;
    db_status_t status;
    *out = NULL;
    db_clear_error(db);
    status = mdx_parse_query(db, sql, size, &q);
    if (status != DB_OK) return status;
    status = db_statement_new(db, &s);
    if (status != DB_OK) {
        mdx_query_free(db, q);
        return status;
    }
    s->kind = ST_MDX;
    s->mdx = q;
    s->plan = "MDX";
    /* A cube's DDL, as any, prepares it again. */
    s->catalog_text = 1;
    s->ddl_serial = db->ddl_serial;
    *out = s;
    return DB_OK;
}

db_status_t db_mdx_execute(db_stmt_t *s)
{
    if (s->result_sets) {
        db_result_sets_free(s->db, s->result_sets);
        s->result_sets = NULL;
        s->result_count = s->result_index = s->result_row = 0;
    }
    return mdx_run(s, s->mdx);
}

void db_mdx_free(db_stmt_t *s)
{
    mdx_query_free(s->db, s->mdx);
    s->mdx = NULL;
}
