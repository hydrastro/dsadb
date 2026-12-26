#include "internal.h"
#include <ctype.h>
#include <stdlib.h>

/* XQuery regular expressions for LIKE_REGEX, OCCURRENCES_REGEX,
 * POSITION_REGEX, SUBSTRING_REGEX and TRANSLATE_REGEX (SQL:2023 F841-F847;
 * syntax and semantics from XQuery F&O 3.1, 5.6). A pattern is parsed into
 * a tree and compiled into a small instruction program over Unicode code
 * points. Without back-references the program runs as a Pike VM: threads
 * advance together through the subject in priority order, which yields the
 * leftmost match that a backtracking matcher would report, with its groups,
 * in time linear in the subject. Back-references need a backtracking
 * executor, bounded by a step budget. Compiled patterns are cached per
 * database. */

#define RX_NONE ((size_t)-1)
#define RX_INF ((unsigned long)-1)
#define RX_MAX_CP 0x10FFFFUL
#define RX_MAX_CODE 32768
#define RX_MAX_DEPTH 200
#define RX_MAX_COUNT 100000UL
#define RX_MAX_CELLS 262144UL
#define RX_STEP_LIMIT 20000000UL
#define RX_CACHE_COUNT 16
#define RX_CACHE_BYTES 1048576UL

/* F_PG: PostgreSQL's advanced regular expressions (~ and the regexp_
 * functions), whose syntax and classes differ from XQuery's. */
enum { F_S = 1, F_M = 2, F_I = 4, F_X = 8, F_Q = 16, F_PG = 32 };

/* Bit 0 of an instruction's mode: positions count octets. Bit 1:
 * occurrence 0 selects every match (REGEXP_REPLACE). */
#define MODE_OCTETS 1
#define MODE_ZERO_ALL 2
/* Bit 2: PostgreSQL's dialect (F_PG), its flags ('g' replaces every
 * match) and its replacement text (\1 and \&). */
#define MODE_PG 4
/* Bit 3: PostgreSQL's SUBSTRING (text FROM pattern): its first group's
 * match when it has groups, else the whole match. */
#define MODE_PG_GROUP 8

typedef struct rx_range { unsigned long lo, hi; } rx_range_t;

typedef struct rx_set {
    rx_range_t *r;
    size_t n, cap;
} rx_set_t;

typedef struct rx_class {
    rx_range_t *ranges;
    size_t count;
    unsigned char ascii[16];
} rx_class_t;

/* Consuming instructions and MATCH come first: only they enter thread lists. */
enum { X_CHAR, X_ANY, X_ANYNL, X_CLASS, X_MATCH,
       X_SPLIT, X_JMP, X_SAVE, X_BOL, X_EOL, X_MARK, X_CHECK, X_BACKREF, X_ASSERT, X_LOOK, X_LOOKEND };
/* X_LOOK (PostgreSQL's lookaround, backtracking only): arg 0 (?=, 1 (?!,
 * 2 (?<=, 3 (?<!; its pattern runs from x to an X_LOOKEND, then y goes on. */
/* X_ASSERT's kinds: PostgreSQL's \m (a word starts), \M (one ends),
 * \y (either), \Y (neither), \A (the subject's start), \Z (its end). */
enum { A_WORD_START, A_WORD_END, A_WORD_EDGE, A_NOT_EDGE, A_START, A_END };

typedef struct rx_inst {
    int op;
    unsigned long arg;
    size_t x, y;
} rx_inst_t;

/* Explicit stacks: kind 0 explores a pc (with a position for backtracking),
 * kind 1 restores a register to an earlier value. */
typedef struct rx_entry { size_t kind, a, b; } rx_entry_t;

struct db_regex {
    struct db_regex *next;
    unsigned char *pattern;
    size_t pattern_size;
    int flags;
    int asked;                     /* The flags the pattern was asked with (the cache's key). */
    size_t word_class;             /* PostgreSQL's word characters, for \m \M \y \Y; RX_NONE. */
    rx_inst_t *code;
    size_t count, code_cap;
    rx_class_t *classes;
    size_t class_count, class_cap;
    size_t groups, marks, consumers;
    int backtrack;
    int prefix;                    /* Lead byte of every match, or -1. */
    int anchored;                  /* Every match starts at the subject's start. */
    size_t bytes, base_bytes;      /* Memory held, and the part without buffers. */
    /* Execution buffers, kept with a cached pattern. */
    size_t slots;                  /* Capture slots the thread lists hold. */
    size_t *pcs[2], *caps[2], *scratch, *regs;
    unsigned long *mark, generation;
    rx_entry_t *stack;
    size_t stack_cap;
};

/* Unicode general categories, in scripts/unicode_tables.py order. */
static const char *const category_names[] = {
    "Lu", "Ll", "Lt", "Lm", "Lo", "Mn", "Mc", "Me", "Nd", "Nl", "No",
    "Pc", "Pd", "Ps", "Pe", "Pi", "Pf", "Po", "Sm", "Sc", "Sk", "So",
    "Zs", "Zl", "Zp", "Cc", "Cf", "Cs", "Co", "Cn"
};
#define CATEGORY_COUNT 30
#define CAT_ND 8

int db_unicode_category(unsigned long cp)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = db_category_runs;
    while (hi - lo > 1) {
        mid = lo + (hi - lo) / 2;
        if (db_category_start[mid] <= cp) lo = mid;
        else hi = mid;
    }
    return db_category_code[lo];
}

static unsigned long case_map(const db_case_run_t *runs, size_t count, unsigned long cp)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (runs[mid].last < cp) lo = mid + 1;
        else hi = mid;
    }
    if (lo < count && runs[lo].first <= cp && cp <= runs[lo].last &&
        (cp - runs[lo].first) % (unsigned long)runs[lo].stride == 0)
        return (unsigned long)((long)cp + runs[lo].delta);
    return cp;
}

unsigned long db_unicode_lower(unsigned long cp) { return case_map(db_case_lower, db_case_lower_runs, cp); }
unsigned long db_unicode_upper(unsigned long cp) { return case_map(db_case_upper, db_case_upper_runs, cp); }

/* Decodes validated UTF-8. */
static unsigned long decode(const unsigned char *s, size_t at, size_t *len)
{
    unsigned long c;
    c = s[at];
    if (c < 0x80) { *len = 1; return c; }
    if (c < 0xE0) { *len = 2; return ((c & 0x1FUL) << 6) | (s[at + 1] & 0x3FUL); }
    if (c < 0xF0) {
        *len = 3;
        return ((c & 0x0FUL) << 12) | ((s[at + 1] & 0x3FUL) << 6) | (s[at + 2] & 0x3FUL);
    }
    *len = 4;
    return ((c & 0x07UL) << 18) | ((s[at + 1] & 0x3FUL) << 12) | ((s[at + 2] & 0x3FUL) << 6) |
           (s[at + 3] & 0x3FUL);
}

static size_t count_chars(const unsigned char *s, size_t bytes)
{
    size_t i, n;
    for (i = n = 0; i < bytes; i++) if ((s[i] & 0xC0) != 0x80) n++;
    return n;
}

/* ---- Code point sets ---------------------------------------------------- */

static int set_add(db_t *db, rx_set_t *s, unsigned long lo, unsigned long hi)
{
    rx_range_t *grown;
    if (s->n == s->cap) {
        size_t cap;
        cap = s->cap ? 2 * s->cap : 8;
        grown = (rx_range_t *)db_alloc(db, cap * sizeof(*grown));
        if (!grown) return 0;
        if (s->n) memcpy(grown, s->r, s->n * sizeof(*grown));
        db_free(db, s->r);
        s->r = grown;
        s->cap = cap;
    }
    s->r[s->n].lo = lo;
    s->r[s->n].hi = hi;
    s->n++;
    return 1;
}

static void set_free(db_t *db, rx_set_t *s)
{
    db_free(db, s->r);
    s->r = NULL;
    s->n = s->cap = 0;
}

static int range_order(const void *a, const void *b)
{
    const rx_range_t *x, *y;
    x = (const rx_range_t *)a;
    y = (const rx_range_t *)b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static void set_normalize(rx_set_t *s)
{
    size_t i, k;
    if (s->n < 2) return;
    qsort(s->r, s->n, sizeof(*s->r), range_order);
    for (i = 1, k = 0; i < s->n; i++) {
        if (s->r[i].lo <= s->r[k].hi || s->r[i].lo == s->r[k].hi + 1) {
            if (s->r[i].hi > s->r[k].hi) s->r[k].hi = s->r[i].hi;
        } else s->r[++k] = s->r[i];
    }
    s->n = k + 1;
}

static int set_has(const rx_range_t *r, size_t n, unsigned long c)
{
    size_t lo, hi, mid;
    lo = 0;
    hi = n;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (r[mid].hi < c) lo = mid + 1;
        else if (r[mid].lo > c) hi = mid;
        else return 1;
    }
    return 0;
}

/* Normalized sets only. */
static int set_complement(db_t *db, rx_set_t *s)
{
    rx_set_t out;
    unsigned long next;
    size_t i;
    memset(&out, 0, sizeof(out));
    next = 0;
    for (i = 0; i < s->n; i++) {
        if (s->r[i].lo > next && !set_add(db, &out, next, s->r[i].lo - 1)) goto fail;
        next = s->r[i].hi + 1;
    }
    if (next <= RX_MAX_CP && !set_add(db, &out, next, RX_MAX_CP)) goto fail;
    set_free(db, s);
    *s = out;
    return 1;
fail:
    set_free(db, &out);
    return 0;
}

/* a = a - b, both normalized. */
static int set_subtract(db_t *db, rx_set_t *a, rx_set_t *b)
{
    rx_set_t out;
    size_t i, j;
    unsigned long lo;
    memset(&out, 0, sizeof(out));
    j = 0;
    for (i = 0; i < a->n; i++) {
        lo = a->r[i].lo;
        while (j < b->n && b->r[j].hi < lo) j++;
        while (j < b->n && b->r[j].lo <= a->r[i].hi) {
            if (b->r[j].lo > lo && !set_add(db, &out, lo, b->r[j].lo - 1)) goto fail;
            if (b->r[j].hi >= a->r[i].hi) { lo = RX_INF; break; }
            lo = b->r[j].hi + 1;
            j++;
        }
        if (lo != RX_INF && lo <= a->r[i].hi && !set_add(db, &out, lo, a->r[i].hi)) goto fail;
    }
    set_free(db, a);
    *a = out;
    return 1;
fail:
    set_free(db, &out);
    return 0;
}

static int set_union(db_t *db, rx_set_t *a, const rx_set_t *b)
{
    size_t i;
    for (i = 0; i < b->n; i++) if (!set_add(db, a, b->r[i].lo, b->r[i].hi)) return 0;
    set_normalize(a);
    return 1;
}

/* Adds simple case variants of members; two passes reach chains such as
 * k, K and KELVIN SIGN. */
static int case_close(db_t *db, rx_set_t *s)
{
    const db_case_run_t *runs;
    size_t count, i, base, pass, table;
    unsigned long cp, other;
    set_normalize(s);
    for (pass = 0; pass < 2; pass++) {
        base = s->n;
        for (table = 0; table < 2; table++) {
            runs = table ? db_case_upper : db_case_lower;
            count = table ? db_case_upper_runs : db_case_lower_runs;
            for (i = 0; i < count; i++) {
                for (cp = runs[i].first; cp <= runs[i].last; cp += (unsigned long)runs[i].stride) {
                    int in_cp, in_other;
                    other = (unsigned long)((long)cp + runs[i].delta);
                    in_cp = set_has(s->r, base, cp);
                    in_other = set_has(s->r, base, other);
                    if (in_cp && !in_other && !set_add(db, s, other, other)) return 0;
                    if (in_other && !in_cp && !set_add(db, s, cp, cp)) return 0;
                }
            }
        }
        set_normalize(s);
    }
    return 1;
}

static int set_category(db_t *db, rx_set_t *s, const char *name, size_t length)
{
    size_t i, k;
    int wanted[CATEGORY_COUNT];
    unsigned long hi;
    int any;
    any = 0;
    for (k = 0; k < CATEGORY_COUNT; k++) {
        wanted[k] = (length == 1 && category_names[k][0] == name[0]) ||
                    (length == 2 && category_names[k][0] == name[0] && category_names[k][1] == name[1]);
        any |= wanted[k];
    }
    if (!any) return -1;
    for (i = 0; i < db_category_runs; i++) {
        if (!wanted[db_category_code[i]]) continue;
        hi = i + 1 < db_category_runs ? db_category_start[i + 1] - 1 : RX_MAX_CP;
        if (!set_add(db, s, db_category_start[i], hi)) return 0;
    }
    set_normalize(s);
    return 1;
}

/* XML 1.0 (fifth edition) NameStartChar and NameChar. */
static int set_name_chars(db_t *db, rx_set_t *s, int initial)
{
    static const unsigned long start[][2] = {
        {':', ':'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}, {0xC0, 0xD6}, {0xD8, 0xF6}, {0xF8, 0x2FF},
        {0x370, 0x37D}, {0x37F, 0x1FFF}, {0x200C, 0x200D}, {0x2070, 0x218F}, {0x2C00, 0x2FEF},
        {0x3001, 0xD7FF}, {0xF900, 0xFDCF}, {0xFDF0, 0xFFFD}, {0x10000, 0xEFFFF}
    };
    static const unsigned long more[][2] = {
        {'-', '-'}, {'.', '.'}, {'0', '9'}, {0xB7, 0xB7}, {0x300, 0x36F}, {0x203F, 0x2040}
    };
    size_t i;
    for (i = 0; i < sizeof(start) / sizeof(start[0]); i++)
        if (!set_add(db, s, start[i][0], start[i][1])) return 0;
    if (!initial)
        for (i = 0; i < sizeof(more) / sizeof(more[0]); i++)
            if (!set_add(db, s, more[i][0], more[i][1])) return 0;
    set_normalize(s);
    return 1;
}

/* ---- Parser --------------------------------------------------------------- */

enum { N_EMPTY, N_CHAR, N_CLASS, N_ANY, N_CAT, N_ALT, N_REPEAT, N_GROUP, N_BOL, N_EOL, N_BACKREF, N_ASSERT,
       N_LOOK };

typedef struct rx_node {
    int kind;
    unsigned long value;
    size_t child, next;
    unsigned long low, high;
    int lazy;
} rx_node_t;

typedef struct rx_parser {
    db_t *db;
    db_regex_t *re;
    const unsigned char *p;
    size_t n, at, offset, depth;
    rx_node_t *nodes;
    size_t node_count, node_cap;
    unsigned char *closed;         /* Per group: its ')' has been seen. */
    size_t closed_cap;
    size_t loops;
    size_t look;                   /* Lookarounds open here: their parentheses do not capture. */
    db_status_t status;
} rx_parser_t;

static size_t fail(rx_parser_t *P, db_status_t code, const char *message)
{
    if (P->status == DB_OK) P->status = db_fail(P->db, code, P->offset, message);
    return RX_NONE;
}

static size_t nomem(rx_parser_t *P)
{
    if (P->status == DB_OK) P->status = db_alloc_error(P->db);
    return RX_NONE;
}

static int grow(db_t *db, void **array, size_t *cap, size_t need, size_t size)
{
    void *bigger;
    size_t want;
    if (need <= *cap) return 1;
    want = *cap ? *cap : 8;
    while (want < need) want *= 2;
    bigger = db_alloc(db, want * size);
    if (!bigger) return 0;
    if (*cap) memcpy(bigger, *array, *cap * size);
    db_free(db, *array);
    *array = bigger;
    *cap = want;
    return 1;
}

static size_t new_node(rx_parser_t *P, int kind)
{
    rx_node_t *x;
    if (P->status != DB_OK) return RX_NONE;
    if (!grow(P->db, (void **)&P->nodes, &P->node_cap, P->node_count + 1, sizeof(*P->nodes)))
        return nomem(P);
    x = &P->nodes[P->node_count];
    memset(x, 0, sizeof(*x));
    x->kind = kind;
    x->child = x->next = RX_NONE;
    return P->node_count++;
}

static int peek(const rx_parser_t *P)
{
    return P->at < P->n ? P->p[P->at] : -1;
}

/* Stores a finished set as a class of the pattern. */
static size_t add_class(rx_parser_t *P, rx_set_t *s)
{
    rx_class_t *cls;
    size_t i;
    unsigned long c;
    db_regex_t *re;
    re = P->re;
    if (!grow(P->db, (void **)&re->classes, &re->class_cap, re->class_count + 1, sizeof(*re->classes)))
        return nomem(P);
    cls = &re->classes[re->class_count];
    memset(cls, 0, sizeof(*cls));
    if (s->n) {
        cls->ranges = (rx_range_t *)db_alloc(P->db, s->n * sizeof(*cls->ranges));
        if (!cls->ranges) return nomem(P);
        memcpy(cls->ranges, s->r, s->n * sizeof(*cls->ranges));
        re->bytes += s->n * sizeof(*cls->ranges);
    }
    cls->count = s->n;
    for (i = 0; i < s->n && s->r[i].lo < 128; i++)
        for (c = s->r[i].lo; c <= s->r[i].hi && c < 128; c++)
            cls->ascii[c / 8] |= (unsigned char)(1u << (c % 8));
    return re->class_count++;
}

/* A literal code point: a CHAR node, or a class of its case variants. */
static size_t literal(rx_parser_t *P, unsigned long c)
{
    size_t id, cls;
    rx_set_t s;
    if (P->re->flags & F_I) {
        memset(&s, 0, sizeof(s));
        if (!set_add(P->db, &s, c, c) || !case_close(P->db, &s)) { set_free(P->db, &s); return nomem(P); }
        if (s.n > 1 || s.r[0].lo != s.r[0].hi) {
            cls = add_class(P, &s);
            set_free(P->db, &s);
            if (cls == RX_NONE) return RX_NONE;
            id = new_node(P, N_CLASS);
            if (id != RX_NONE) P->nodes[id].value = cls;
            return id;
        }
        set_free(P->db, &s);
    }
    id = new_node(P, N_CHAR);
    if (id != RX_NONE) P->nodes[id].value = c;
    return id;
}

static int single_escape(int e, unsigned long *c)
{
    switch (e) {
    case 'n': *c = '\n'; return 1;
    case 'r': *c = '\r'; return 1;
    case 't': *c = '\t'; return 1;
    case '\\': case '|': case '.': case '?': case '*': case '+': case '(': case ')':
    case '{': case '}': case '-': case '[': case ']': case '^': case '$':
        *c = (unsigned long)e;
        return 1;
    default: return 0;
    }
}

/* Multi-character escapes and \p{..}/\P{..}, after the backslash. The
 * set is case-closed before any complement. Returns 0 if not one. */
static int class_escape(rx_parser_t *P, rx_set_t *s)
{
    int e, negate, done;
    size_t start;
    e = P->p[P->at];
    negate = e == 'S' || e == 'I' || e == 'C' || e == 'D' || e == 'W' || e == 'P';
    switch (e) {
    case 's': case 'S':
        /* PostgreSQL's [[:space:]] adds \v, \f and the separators. */
        done = set_add(P->db, s, 9, 10) && set_add(P->db, s, 13, 13) && set_add(P->db, s, 32, 32) &&
               (!(P->re->flags & F_PG) || (set_add(P->db, s, 11, 12) && set_category(P->db, s, "Z", 1) == 1));
        set_normalize(s);
        P->at++;
        break;
    case 'i': case 'I': case 'c': case 'C':
        done = set_name_chars(P->db, s, e == 'i' || e == 'I');
        P->at++;
        break;
    case 'd': case 'D':
        done = set_category(P->db, s, "Nd", 2) == 1;
        P->at++;
        break;
    case 'w': case 'W':
        if (P->re->flags & F_PG) {
            /* PostgreSQL's [[:alnum:]_]. */
            done = set_category(P->db, s, "L", 1) == 1 && set_category(P->db, s, "Nd", 2) == 1 &&
                   set_add(P->db, s, '_', '_');
            if (done) set_normalize(s);
            negate = e == 'W';
            P->at++;
            break;
        }
        /* All characters except punctuation, separators and others. */
        done = set_category(P->db, s, "P", 1) == 1 && set_category(P->db, s, "Z", 1) == 1 &&
               set_category(P->db, s, "C", 1) == 1;
        if (done) set_normalize(s);
        negate = e == 'w';
        P->at++;
        break;
    case 'p': case 'P':
        P->at++;
        if (peek(P) != '{') { fail(P, DB_SYNTAX, "expected { after \\p in regular expression"); return -1; }
        start = ++P->at;
        while (P->at < P->n && P->p[P->at] != '}') P->at++;
        if (P->at >= P->n) { fail(P, DB_SYNTAX, "missing } in regular expression property"); return -1; }
        if (P->at - start > 2 && P->p[start] == 'I' && P->p[start + 1] == 's') {
            fail(P, DB_SYNTAX, "Unicode block escapes are not supported");
            return -1;
        }
        done = P->at - start >= 1 && P->at - start <= 2 ?
               set_category(P->db, s, (const char *)P->p + start, P->at - start) : -1;
        if (done < 0) { fail(P, DB_SYNTAX, "unknown Unicode category in regular expression"); return -1; }
        P->at++;
        break;
    default:
        return 0;
    }
    if (done && (P->re->flags & F_I)) done = case_close(P->db, s);
    if (done && negate) done = set_complement(P->db, s);
    if (!done) { nomem(P); return -1; }
    return 1;
}

/* A POSIX class's members, [:name:] in a bracket expression (PostgreSQL). */
static int posix_class(rx_parser_t *P, const char *name, size_t length, rx_set_t *s)
{
    static const char *const names[] = { "alpha", "digit", "alnum", "upper", "lower", "space", "blank", "punct",
                                         "cntrl", "graph", "print", "xdigit", "word", NULL };
    size_t k;
    int done;
    for (k = 0; names[k] && !(strlen(names[k]) == length && !memcmp(names[k], name, length)); k++) {}
    if (!names[k]) return -1;
    switch (k) {
    case 0: done = set_category(P->db, s, "L", 1) == 1; break;
    case 1: done = set_category(P->db, s, "Nd", 2) == 1; break;
    case 2: done = set_category(P->db, s, "L", 1) == 1 && set_category(P->db, s, "Nd", 2) == 1; break;
    case 3: done = set_category(P->db, s, "Lu", 2) == 1; break;
    case 4: done = set_category(P->db, s, "Ll", 2) == 1; break;
    case 5: done = set_add(P->db, s, 9, 13) && set_add(P->db, s, 32, 32) && set_category(P->db, s, "Z", 1) == 1;
        break;
    case 6: done = set_add(P->db, s, 9, 9) && set_add(P->db, s, 32, 32); break;
    case 7: done = set_category(P->db, s, "P", 1) == 1 && set_category(P->db, s, "S", 1) == 1; break;
    case 8: done = set_category(P->db, s, "Cc", 2) == 1; break;
    case 9: case 10:
        done = set_category(P->db, s, "L", 1) == 1 && set_category(P->db, s, "M", 1) == 1 &&
               set_category(P->db, s, "N", 1) == 1 && set_category(P->db, s, "P", 1) == 1 &&
               set_category(P->db, s, "S", 1) == 1 && (k == 9 || set_add(P->db, s, 32, 32));
        break;
    case 11: done = set_add(P->db, s, '0', '9') && set_add(P->db, s, 'A', 'F') && set_add(P->db, s, 'a', 'f'); break;
    default: done = set_category(P->db, s, "L", 1) == 1 && set_category(P->db, s, "Nd", 2) == 1 &&
                    set_add(P->db, s, '_', '_');
    }
    if (done) set_normalize(s);
    return done ? 1 : 0;
}

/* A character class expression after its '['; consumes the closing ']'. */
static int class_group(rx_parser_t *P, rx_set_t *out)
{
    rx_set_t lits, sub, esc;
    int negate, first, c, kind;
    unsigned long lo, hi;
    size_t len;
    memset(&lits, 0, sizeof(lits));
    memset(&sub, 0, sizeof(sub));
    negate = peek(P) == '^';
    if (negate) P->at++;
    first = 1;
    for (;;) {
        if (P->status != DB_OK) goto fail;
        if (P->at >= P->n) { fail(P, DB_SYNTAX, "missing ] in regular expression"); goto fail; }
        c = P->p[P->at];
        if (c == ']' && first && (P->re->flags & F_PG)) {
            /* PostgreSQL: a ] first in the brackets is itself. */
            P->at++;
            if (!set_add(P->db, &lits, ']', ']')) { nomem(P); goto fail; }
            first = 0;
            continue;
        }
        if (c == ']') {
            if (first) { fail(P, DB_SYNTAX, "empty character class in regular expression"); goto fail; }
            P->at++;
            break;
        }
        if (c == '[' && (P->re->flags & F_PG)) {
            size_t start, end;
            int kind;
            if (P->at + 1 < P->n && (P->p[P->at + 1] == ':' || P->p[P->at + 1] == '.' || P->p[P->at + 1] == '=')) {
                /* [:class:], or [.c.] and [=c=] of one character. */
                kind = P->p[P->at + 1];
                start = P->at + 2;
                for (end = start; end + 1 < P->n && !(P->p[end] == kind && P->p[end + 1] == ']'); end++) {}
                if (end + 1 >= P->n) { fail(P, DB_SYNTAX, "unterminated [: :] in regular expression"); goto fail; }
                P->at = end + 2;
                if (kind == ':') {
                    memset(&esc, 0, sizeof(esc));
                    kind = posix_class(P, (const char *)P->p + start, end - start, &esc);
                    if (kind < 0) fail(P, DB_SYNTAX, "invalid character class in regular expression");
                    else if (!kind || !set_union(P->db, &lits, &esc)) nomem(P);
                    set_free(P->db, &esc);
                    if (P->status != DB_OK) goto fail;
                    first = 0;
                    continue;
                }
                lo = decode(P->p, start, &len);
                if (start + len != end) { fail(P, DB_SYNTAX, "invalid collating element in regular expression"); goto fail; }
            } else {
                lo = '[';
                P->at++;
            }
            if (!set_add(P->db, &lits, lo, lo)) { nomem(P); goto fail; }
            first = 0;
            continue;
        }
        if (c == '-') {
            if (P->at + 1 < P->n && P->p[P->at + 1] == '[') {
                if (first) { fail(P, DB_SYNTAX, "character class subtraction needs a group"); goto fail; }
                P->at += 2;
                if (!class_group(P, &sub)) goto fail;
                if (peek(P) != ']') {
                    fail(P, DB_SYNTAX, "character class subtraction must end the class");
                    goto fail;
                }
                P->at++;
                break;
            }
            if (!first && !(P->at + 1 < P->n && P->p[P->at + 1] == ']')) {
                fail(P, DB_SYNTAX, "invalid - in character class");
                goto fail;
            }
            P->at++;
            if (!set_add(P->db, &lits, '-', '-')) { nomem(P); goto fail; }
            first = 0;
            continue;
        }
        if (c == '[') { fail(P, DB_SYNTAX, "unescaped [ in character class"); goto fail; }
        if (c == '\\') {
            if (P->at + 1 >= P->n) { fail(P, DB_SYNTAX, "regular expression ends with \\"); goto fail; }
            P->at++;
            if (single_escape(P->p[P->at], &lo)) P->at++;
            else {
                memset(&esc, 0, sizeof(esc));
                kind = class_escape(P, &esc);
                if (kind == 0) fail(P, DB_SYNTAX, "invalid escape in regular expression");
                if (kind > 0 && !set_union(P->db, out, &esc)) nomem(P);
                set_free(P->db, &esc);
                if (P->status != DB_OK) goto fail;
                if (peek(P) == '-' && P->at + 1 < P->n && P->p[P->at + 1] != ']' && P->p[P->at + 1] != '[') {
                    fail(P, DB_SYNTAX, "a character class escape cannot start a range");
                    goto fail;
                }
                first = 0;
                continue;
            }
        } else {
            lo = decode(P->p, P->at, &len);
            P->at += len;
        }
        hi = lo;
        if (peek(P) == '-' && P->at + 1 < P->n && P->p[P->at + 1] != ']' && P->p[P->at + 1] != '[') {
            P->at++;
            c = P->p[P->at];
            if (c == '\\') {
                if (P->at + 1 >= P->n || !single_escape(P->p[P->at + 1], &hi)) {
                    fail(P, DB_SYNTAX, "invalid range end in character class");
                    goto fail;
                }
                P->at += 2;
            } else {
                hi = decode(P->p, P->at, &len);
                P->at += len;
            }
            if (hi < lo) { fail(P, DB_SYNTAX, "invalid range in character class"); goto fail; }
        }
        if (!set_add(P->db, &lits, lo, hi)) { nomem(P); goto fail; }
        first = 0;
    }
    if (P->re->flags & F_I) {
        if (!case_close(P->db, &lits)) { nomem(P); goto fail; }
    }
    if (!set_union(P->db, out, &lits)) { nomem(P); goto fail; }
    if (negate && !set_complement(P->db, out)) { nomem(P); goto fail; }
    /* PostgreSQL's newline-sensitive [^...] never takes a newline. */
    if (negate && (P->re->flags & F_PG) && !(P->re->flags & F_S) && !set_add(P->db, &sub, '\n', '\n')) {
        nomem(P);
        goto fail;
    }
    if (sub.n && !set_subtract(P->db, out, &sub)) { nomem(P); goto fail; }
    set_free(P->db, &lits);
    set_free(P->db, &sub);
    return 1;
fail:
    set_free(P->db, &lits);
    set_free(P->db, &sub);
    return 0;
}

static size_t class_node(rx_parser_t *P, rx_set_t *s)
{
    size_t cls, id;
    cls = add_class(P, s);
    set_free(P->db, s);
    if (cls == RX_NONE) return RX_NONE;
    id = new_node(P, N_CLASS);
    if (id != RX_NONE) P->nodes[id].value = cls;
    return id;
}

static size_t parse_regexp(rx_parser_t *P);

static size_t parse_escape(rx_parser_t *P)
{
    int e, kind;
    unsigned long c;
    size_t id;
    rx_set_t s;
    if (P->at + 1 >= P->n) return fail(P, DB_SYNTAX, "regular expression ends with \\");
    P->at++;
    e = P->p[P->at];
    if (single_escape(e, &c)) {
        P->at++;
        return literal(P, c);
    }
    if (P->re->flags & F_PG) {
        int kind;
        kind = e == 'm' ? A_WORD_START : e == 'M' ? A_WORD_END : e == 'y' ? A_WORD_EDGE : e == 'Y' ? A_NOT_EDGE :
               e == 'A' ? A_START : e == 'Z' ? A_END : -1;
        if (kind >= 0) {
            P->at++;
            if (kind <= A_NOT_EDGE && P->re->word_class == RX_NONE) {
                rx_set_t w;
                memset(&w, 0, sizeof(w));
                if (set_category(P->db, &w, "L", 1) != 1 || set_category(P->db, &w, "Nd", 2) != 1 ||
                    !set_add(P->db, &w, '_', '_')) {
                    set_free(P->db, &w);
                    return nomem(P);
                }
                set_normalize(&w);
                P->re->word_class = add_class(P, &w);
                set_free(P->db, &w);
                if (P->re->word_class == RX_NONE) return RX_NONE;
            }
            id = new_node(P, N_ASSERT);
            if (id != RX_NONE) P->nodes[id].value = (unsigned long)kind;
            return id;
        }
        if (e == 'x' || e == 'u' || e == 'U') {
            /* \xhh..., \uhhhh and \Uhhhhhhhh: a code point. */
            size_t most, digits;
            most = e == 'x' ? 8 : e == 'u' ? 4 : 8;
            P->at++;
            for (c = 0, digits = 0; digits < most && P->at < P->n && isxdigit(P->p[P->at]); digits++, P->at++)
                c = c * 16 + (unsigned long)(isdigit(P->p[P->at]) ? P->p[P->at] - '0' :
                                             tolower(P->p[P->at]) - 'a' + 10);
            if (!digits || c == 0 || c > 0x10FFFF) return fail(P, DB_SYNTAX, "invalid escape in regular expression");
            return literal(P, c);
        }
        if (e == 'f' || e == 'v' || e == 'e' || e == 'a' || e == 'b' || e == 'B') {
            P->at++;
            return literal(P, e == 'f' ? 12UL : e == 'v' ? 11UL : e == 'e' ? 27UL : e == 'a' ? 7UL :
                              e == 'b' ? 8UL : (unsigned long)'\\');
        }
    }
    if (e >= '1' && e <= '9') {
        unsigned long value;
        value = (unsigned long)(e - '0');
        P->at++;
        while (P->at < P->n && P->p[P->at] >= '0' && P->p[P->at] <= '9' &&
               value * 10 + (unsigned long)(P->p[P->at] - '0') <= P->re->groups) {
            value = value * 10 + (unsigned long)(P->p[P->at] - '0');
            P->at++;
        }
        if (P->look) return fail(P, DB_SYNTAX, "a back-reference cannot be inside a lookaround");
        if (value > P->re->groups) return fail(P, DB_SYNTAX, "back-reference to a missing group");
        if (!P->closed[value]) return fail(P, DB_SYNTAX, "back-reference to an unfinished group");
        P->re->backtrack = 1;
        id = new_node(P, N_BACKREF);
        if (id != RX_NONE) P->nodes[id].value = value;
        return id;
    }
    memset(&s, 0, sizeof(s));
    kind = class_escape(P, &s);
    if (kind <= 0) {
        set_free(P->db, &s);
        if (kind == 0) return fail(P, DB_SYNTAX, "invalid escape in regular expression");
        return RX_NONE;
    }
    return class_node(P, &s);
}

static size_t parse_atom(rx_parser_t *P)
{
    int c;
    size_t id, inner, group, len;
    rx_set_t s;
    c = P->p[P->at];
    switch (c) {
    case '(':
        P->at++;
        group = 0;
        if (peek(P) == '?' && (P->re->flags & F_PG) && P->at + 1 < P->n &&
            (P->p[P->at + 1] == '=' || P->p[P->at + 1] == '!' ||
             (P->p[P->at + 1] == '<' && P->at + 2 < P->n && (P->p[P->at + 2] == '=' || P->p[P->at + 2] == '!')))) {
            /* PostgreSQL's lookahead (?= (?! and lookbehind (?<= (?<!. */
            int kind;
            kind = P->p[P->at + 1] == '<' ? (P->p[P->at + 2] == '=' ? 2 : 3) : P->p[P->at + 1] == '=' ? 0 : 1;
            P->at += kind >= 2 ? 3 : 2;
            P->look++;
            inner = parse_regexp(P);
            P->look--;
            if (inner == RX_NONE) return RX_NONE;
            if (peek(P) != ')') return fail(P, DB_SYNTAX, "missing ) in regular expression");
            P->at++;
            P->re->backtrack = 1;
            id = new_node(P, N_LOOK);
            if (id != RX_NONE) { P->nodes[id].value = (unsigned long)kind; P->nodes[id].child = inner; }
            return id;
        }
        if (peek(P) == '?') {
            if (P->at + 1 >= P->n || P->p[P->at + 1] != ':')
                return fail(P, DB_SYNTAX, "unsupported (? group in regular expression");
            P->at += 2;
        } else if (P->look) {
            /* Inside a lookaround a group does not capture (PostgreSQL). */
        } else {
            group = ++P->re->groups;
            if (!grow(P->db, (void **)&P->closed, &P->closed_cap, group + 1, 1)) return nomem(P);
            P->closed[group] = 0;
        }
        inner = parse_regexp(P);
        if (inner == RX_NONE) return RX_NONE;
        if (peek(P) != ')') return fail(P, DB_SYNTAX, "missing ) in regular expression");
        P->at++;
        if (!group) return inner;
        P->closed[group] = 1;
        id = new_node(P, N_GROUP);
        if (id != RX_NONE) { P->nodes[id].value = group; P->nodes[id].child = inner; }
        return id;
    case ')': return fail(P, DB_SYNTAX, "unmatched ) in regular expression");
    case '[':
        P->at++;
        memset(&s, 0, sizeof(s));
        if (!class_group(P, &s)) { set_free(P->db, &s); return RX_NONE; }
        return class_node(P, &s);
    case '.':
        P->at++;
        return new_node(P, N_ANY);
    case '^':
        P->at++;
        return new_node(P, N_BOL);
    case '$':
        P->at++;
        return new_node(P, N_EOL);
    case '\\':
        return parse_escape(P);
    case '*': case '+': case '?': case '{':
        return fail(P, DB_SYNTAX, "quantifier without an operand in regular expression");
    case '}': case ']':
        if (P->re->flags & F_PG) {
            P->at++;
            return literal(P, (unsigned long)c);
        }
        return fail(P, DB_SYNTAX, "unescaped } or ] in regular expression");
    default:
        {
            unsigned long cp;
            cp = decode(P->p, P->at, &len);
            P->at += len;
            return literal(P, cp);
        }
    }
}

static int quantity(rx_parser_t *P, unsigned long *out)
{
    unsigned long value;
    if (P->at >= P->n || P->p[P->at] < '0' || P->p[P->at] > '9') {
        fail(P, DB_SYNTAX, "invalid quantifier in regular expression");
        return 0;
    }
    value = 0;
    while (P->at < P->n && P->p[P->at] >= '0' && P->p[P->at] <= '9') {
        value = value * 10 + (unsigned long)(P->p[P->at++] - '0');
        if (value > RX_MAX_COUNT) {
            fail(P, DB_LIMIT, "regular expression repetition count is too large");
            return 0;
        }
    }
    *out = value;
    return 1;
}

static size_t parse_piece(rx_parser_t *P)
{
    size_t atom, id;
    unsigned long low, high;
    int c, lazy;
    atom = parse_atom(P);
    if (atom == RX_NONE) return RX_NONE;
    c = peek(P);
    if (c == '*') { low = 0; high = RX_INF; P->at++; }
    else if (c == '+') { low = 1; high = RX_INF; P->at++; }
    else if (c == '?') { low = 0; high = 1; P->at++; }
    else if (c == '{') {
        P->at++;
        if (!quantity(P, &low)) return RX_NONE;
        high = low;
        if (peek(P) == ',') {
            P->at++;
            if (peek(P) == '}') high = RX_INF;
            else if (!quantity(P, &high)) return RX_NONE;
        }
        if (peek(P) != '}') return fail(P, DB_SYNTAX, "missing } in regular expression quantifier");
        P->at++;
        if (high < low) return fail(P, DB_SYNTAX, "invalid quantifier range in regular expression");
    } else return atom;
    lazy = peek(P) == '?';
    if (lazy) P->at++;
    c = peek(P);
    if (c == '*' || c == '+' || c == '?' || c == '{')
        return fail(P, DB_SYNTAX, "repeated quantifier in regular expression");
    id = new_node(P, N_REPEAT);
    if (id == RX_NONE) return RX_NONE;
    P->nodes[id].child = atom;
    P->nodes[id].low = low;
    P->nodes[id].high = high;
    P->nodes[id].lazy = lazy;
    if (high == RX_INF) P->loops++;
    return id;
}

static size_t parse_branch(rx_parser_t *P)
{
    size_t first, last, piece, id;
    int c;
    first = last = RX_NONE;
    while (P->status == DB_OK && P->at < P->n) {
        c = P->p[P->at];
        if (c == '|' || c == ')') break;
        piece = parse_piece(P);
        if (piece == RX_NONE) return RX_NONE;
        if (first == RX_NONE) first = piece;
        else P->nodes[last].next = piece;
        last = piece;
    }
    if (P->status != DB_OK) return RX_NONE;
    if (first == RX_NONE) return new_node(P, N_EMPTY);
    if (P->nodes[first].next == RX_NONE) return first;
    id = new_node(P, N_CAT);
    if (id != RX_NONE) P->nodes[id].child = first;
    return id;
}

static size_t parse_regexp(rx_parser_t *P)
{
    size_t first, last, branch, id;
    if (++P->depth > RX_MAX_DEPTH) return fail(P, DB_LIMIT, "regular expression nesting is too deep");
    first = parse_branch(P);
    if (first == RX_NONE) return RX_NONE;
    if (peek(P) == '|') {
        id = new_node(P, N_ALT);
        if (id == RX_NONE) return RX_NONE;
        P->nodes[id].child = first;
        last = first;
        while (peek(P) == '|') {
            P->at++;
            branch = parse_branch(P);
            if (branch == RX_NONE) return RX_NONE;
            P->nodes[last].next = branch;
            last = branch;
        }
        first = id;
    }
    P->depth--;
    return first;
}

/* ---- Code generation ------------------------------------------------------ */

static size_t emit(rx_parser_t *P, int op, unsigned long arg)
{
    db_regex_t *re;
    re = P->re;
    if (P->status != DB_OK) return RX_NONE;
    if (re->count >= RX_MAX_CODE) return fail(P, DB_LIMIT, "regular expression is too complex");
    if (!grow(P->db, (void **)&re->code, &re->code_cap, re->count + 1, sizeof(*re->code))) return nomem(P);
    re->code[re->count].op = op;
    re->code[re->count].arg = arg;
    re->code[re->count].x = re->code[re->count].y = RX_NONE;
    return re->count++;
}

static void gen(rx_parser_t *P, size_t id)
{
    rx_node_t x;
    size_t child, split, jump, pc, start, i, ends, *patch;
    db_regex_t *re;
    re = P->re;
    if (P->status != DB_OK) return;
    x = P->nodes[id];
    switch (x.kind) {
    case N_EMPTY: return;
    case N_CHAR: emit(P, X_CHAR, x.value); return;
    case N_CLASS: emit(P, X_CLASS, x.value); return;
    case N_ANY: emit(P, re->flags & F_S ? X_ANY : X_ANYNL, 0); return;
    case N_BOL: emit(P, X_BOL, 0); return;
    case N_EOL: emit(P, X_EOL, 0); return;
    case N_BACKREF: emit(P, X_BACKREF, x.value); return;
    case N_ASSERT: emit(P, X_ASSERT, x.value); return;
    case N_LOOK:
        jump = emit(P, X_LOOK, x.value);
        if (jump == RX_NONE) return;
        re->code[jump].x = re->count;
        gen(P, x.child);
        emit(P, X_LOOKEND, 0);
        if (P->status == DB_OK) re->code[jump].y = re->count;
        return;
    case N_CAT:
        for (child = x.child; child != RX_NONE && P->status == DB_OK; child = P->nodes[child].next)
            gen(P, child);
        return;
    case N_GROUP:
        emit(P, X_SAVE, 2 * x.value);
        gen(P, x.child);
        emit(P, X_SAVE, 2 * x.value + 1);
        return;
    case N_ALT:
        /* Each branch but the last: SPLIT branch, next; branch; JMP end.
         * The JMPs are chained through their x fields until patched. */
        ends = RX_NONE;
        for (child = x.child; child != RX_NONE && P->status == DB_OK; child = P->nodes[child].next) {
            if (P->nodes[child].next == RX_NONE) { gen(P, child); break; }
            split = emit(P, X_SPLIT, 0);
            if (split == RX_NONE) return;
            re->code[split].x = split + 1;
            gen(P, child);
            jump = emit(P, X_JMP, 0);
            if (jump == RX_NONE) return;
            re->code[jump].x = ends;
            ends = jump;
            re->code[split].y = re->count;
        }
        while (ends != RX_NONE && P->status == DB_OK) {
            jump = re->code[ends].x;
            re->code[ends].x = re->count;
            ends = jump;
        }
        return;
    default:                       /* N_REPEAT */
        for (i = 0; i < x.low && P->status == DB_OK; i++) gen(P, x.child);
        if (x.high == RX_INF) {
            size_t mark;
            mark = RX_NONE;
            split = emit(P, X_SPLIT, 0);
            if (split == RX_NONE) return;
            start = re->count;
            if (re->backtrack) {
                mark = 2 * (re->groups + 1) + re->marks++;
                emit(P, X_MARK, mark);
            }
            gen(P, x.child);
            if (re->backtrack) emit(P, X_CHECK, mark);
            jump = emit(P, X_JMP, 0);
            if (jump == RX_NONE) return;
            re->code[jump].x = split;
            re->code[split].x = x.lazy ? re->count : start;
            re->code[split].y = x.lazy ? start : re->count;
            return;
        }
        /* Optional copies: each SPLIT skips to the end. The SPLITs are
         * chained through the field that will hold the end. */
        ends = RX_NONE;
        for (i = x.low; i < x.high && P->status == DB_OK; i++) {
            split = emit(P, X_SPLIT, 0);
            if (split == RX_NONE) return;
            if (x.lazy) { re->code[split].y = split + 1; re->code[split].x = ends; }
            else { re->code[split].x = split + 1; re->code[split].y = ends; }
            ends = split;
            gen(P, x.child);
        }
        pc = re->count;
        while (ends != RX_NONE && P->status == DB_OK) {
            patch = x.lazy ? &re->code[ends].x : &re->code[ends].y;
            ends = *patch;
            *patch = pc;
        }
        return;
    }
}

/* ---- Compilation and the cache -------------------------------------------- */

static void drop_buffers(db_t *db, db_regex_t *re);

static void regex_free(db_t *db, db_regex_t *re)
{
    size_t i;
    if (!re) return;
    for (i = 0; i < re->class_count; i++) db_free(db, re->classes[i].ranges);
    db_free(db, re->classes);
    db_free(db, re->code);
    db_free(db, re->pattern);
    drop_buffers(db, re);
    db_free(db, re);
}

void db_regex_cache_clear(db_t *db)
{
    db_regex_t *re, *next;
    for (re = db->regex_cache; re; re = next) {
        next = re->next;
        regex_free(db, re);
    }
    db->regex_cache = NULL;
}

static db_status_t parse_flags(db_t *db, const db_text_t *text, size_t offset, int *flags)
{
    size_t i;
    *flags = 0;
    for (i = 0; i < text->size; i++) {
        switch (text->data[i]) {
        case 's': *flags |= F_S; break;
        case 'm': *flags |= F_M; break;
        case 'i': *flags |= F_I; break;
        case 'x': *flags |= F_X; break;
        case 'q': *flags |= F_Q; break;
        default: return db_fail(db, DB_SYNTAX, offset, "invalid regular expression flag");
        }
    }
    return DB_OK;
}

/* One of PostgreSQL's regular expression options into *flags; 'g' (every
 * match) into *global when it is wanted there. */
static db_status_t pg_option(int *flags, int c, int *global)
{
    switch (c) {
    case 'i': *flags |= F_I; break;
    case 'c': *flags &= ~F_I; break;
    case 'n': case 'm': *flags = (*flags & ~F_S) | F_M; break;  /* Newline-sensitive. */
    case 's': *flags = (*flags | F_S) & ~F_M; break;
    case 'p': *flags &= ~(F_S | F_M); break;                    /* Partial newline-sensitive. */
    case 'w': *flags |= F_S | F_M; break;                       /* Inverse partial. */
    case 'x': *flags |= F_X; break;
    case 'q': *flags |= F_Q; break;
    case 't': break;
    case 'g':
        if (!global) return DB_SYNTAX;
        *global = 1;
        break;
    default: return DB_SYNTAX;
    }
    return DB_OK;
}

static db_status_t compile(db_t *db, const db_text_t *pattern, int flags, size_t offset, db_regex_t **out)
{
    rx_parser_t P;
    db_regex_t *re;
    unsigned char *clean;
    size_t root, i, depth, chars, pc, pattern_skip;
    int escaped;
    *out = NULL;
    pattern_skip = 0;
    if (!db_utf8_length(pattern, &chars))
        return db_fail(db, DB_TYPE, offset, "invalid UTF-8 in regular expression");
    re = (db_regex_t *)db_calloc(db, 1, sizeof(*re));
    if (!re) return db_alloc_error(db);
    re->asked = flags;
    re->word_class = RX_NONE;
    if (flags & F_PG) {
        /* PostgreSQL's ***= (the rest is literal), ***: (an ARE), and
         * embedded options first: (?i), (?n), ... */
        if (pattern->size >= 4 && !memcmp(pattern->data, "***", 3) &&
            (pattern->data[3] == '=' || pattern->data[3] == ':')) {
            if (pattern->data[3] == '=') flags |= F_Q;
            pattern_skip = 4;
        } else if (pattern->size >= 3 && pattern->data[0] == '(' && pattern->data[1] == '?' &&
                   isalpha((unsigned char)pattern->data[2])) {
            size_t k;
            int options;
            options = flags;
            for (k = 2; k < pattern->size && isalpha((unsigned char)pattern->data[k]); k++)
                if (pg_option(&options, pattern->data[k], NULL) != DB_OK) break;
            if (k < pattern->size && pattern->data[k] == ')') {
                flags = options;
                pattern_skip = k + 1;
            }
        }
    }
    re->flags = flags;
    re->prefix = -1;
    re->pattern = (unsigned char *)db_alloc(db, pattern->size + 1);
    if (!re->pattern) { db_free(db, re); return db_alloc_error(db); }
    if (pattern->size) memcpy(re->pattern, pattern->data, pattern->size);
    re->pattern_size = pattern->size;
    memset(&P, 0, sizeof(P));
    P.db = db;
    P.re = re;
    P.offset = offset;
    P.status = DB_OK;
    P.p = (const unsigned char *)pattern->data + pattern_skip;
    P.n = pattern->size - pattern_skip;
    clean = NULL;
    if ((flags & F_X) && !(flags & F_Q)) {
        /* Whitespace outside character class expressions is removed first. */
        clean = (unsigned char *)db_alloc(db, pattern->size + 1);
        if (!clean) { regex_free(db, re); return db_alloc_error(db); }
        depth = 0;
        escaped = 0;
        P.n = 0;
        for (i = pattern_skip; i < pattern->size; i++) {
            unsigned char c;
            c = (unsigned char)pattern->data[i];
            if (!escaped && depth == 0 && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) continue;
            if (!escaped && c == '[') depth++;
            else if (!escaped && c == ']' && depth) depth--;
            escaped = !escaped && c == '\\';
            clean[P.n++] = c;
        }
        P.p = clean;
    }
    if (!grow(db, (void **)&P.closed, &P.closed_cap, 1, 1)) {
        db_free(db, clean);
        regex_free(db, re);
        return db_alloc_error(db);
    }
    if (flags & F_Q) {
        size_t first, last, piece, len;
        unsigned long cp;
        first = last = RX_NONE;
        while (P.at < P.n && P.status == DB_OK) {
            cp = decode(P.p, P.at, &len);
            P.at += len;
            piece = literal(&P, cp);
            if (piece == RX_NONE) break;
            if (first == RX_NONE) first = piece;
            else P.nodes[last].next = piece;
            last = piece;
        }
        root = first == RX_NONE ? new_node(&P, N_EMPTY) : new_node(&P, N_CAT);
        if (root != RX_NONE && first != RX_NONE) P.nodes[root].child = first;
    } else {
        root = parse_regexp(&P);
        if (P.status == DB_OK && P.at != P.n) fail(&P, DB_SYNTAX, "unmatched ) in regular expression");
    }
    if (P.status == DB_OK) {
        emit(&P, X_SAVE, 0);
        gen(&P, root);
        emit(&P, X_SAVE, 1);
        emit(&P, X_MATCH, 0);
    }
    db_free(db, P.nodes);
    db_free(db, P.closed);
    db_free(db, clean);
    if (P.status != DB_OK) { regex_free(db, re); return P.status; }
    for (pc = 0; pc < re->count; pc++) if (re->code[pc].op <= X_MATCH) re->consumers++;
    for (pc = 1; pc < re->count && re->code[pc].op == X_SAVE; pc++) {}
    re->anchored = re->code[pc].op == X_BOL && !(flags & F_M);
    if (re->code[pc].op == X_CHAR) {
        unsigned long c;
        c = re->code[pc].arg;
        re->prefix = c < 0x80 ? (int)c : c < 0x800 ? (int)(0xC0 | (c >> 6)) :
                     c < 0x10000 ? (int)(0xE0 | (c >> 12)) : (int)(0xF0 | (c >> 18));
    }
    re->bytes += sizeof(*re) + re->pattern_size + 1 + re->code_cap * sizeof(*re->code) +
                 re->class_cap * sizeof(*re->classes);
    re->base_bytes = re->bytes;
    *out = re;
    return DB_OK;
}

/* A compiled pattern, from the cache when possible. *temporary is set when
 * the caller must free it. */
static db_status_t lookup(db_t *db, const db_text_t *pattern, int flags, size_t offset,
                          db_regex_t **out, int *temporary)
{
    db_regex_t *re, **link, *last;
    size_t n, total;
    db_status_t status;
    *temporary = 0;
    for (link = &db->regex_cache; (re = *link) != NULL; link = &re->next) {
        if (re->asked == flags && re->pattern_size == pattern->size &&
            (!pattern->size || !memcmp(re->pattern, pattern->data, pattern->size))) {
            *link = re->next;
            re->next = db->regex_cache;
            db->regex_cache = re;
            *out = re;
            return DB_OK;
        }
    }
    status = compile(db, pattern, flags, offset, &re);
    if (status != DB_OK) return status;
    if (re->bytes > RX_CACHE_BYTES / 4) { *out = re; *temporary = 1; return DB_OK; }
    re->next = db->regex_cache;
    db->regex_cache = re;
    /* Keep at most RX_CACHE_COUNT patterns and RX_CACHE_BYTES. */
    for (;;) {
        n = total = 0;
        last = NULL;
        for (re = db->regex_cache; re; re = re->next) { n++; total += re->bytes; last = re; }
        if (n <= 1 || (n <= RX_CACHE_COUNT && total <= RX_CACHE_BYTES)) break;
        for (link = &db->regex_cache; *link != last; link = &(*link)->next) {}
        *link = NULL;
        regex_free(db, last);
    }
    *out = db->regex_cache;
    return DB_OK;
}

/* ---- Matching ------------------------------------------------------------- */

static int class_has(const rx_class_t *cls, unsigned long c)
{
    if (c < 128) return cls->ascii[c / 8] >> (c % 8) & 1;
    return set_has(cls->ranges, cls->count, c);
}

static int consumes(const db_regex_t *re, const rx_inst_t *inst, unsigned long c)
{
    switch (inst->op) {
    case X_CHAR: return c == inst->arg;
    case X_ANY: return 1;
    case X_ANYNL: return c != '\n' && c != '\r';
    case X_CLASS: return class_has(&re->classes[inst->arg], c);
    default: return 0;
    }
}

/* Whether a word character (PostgreSQL's [[:alnum:]_]) ends before pos or
 * starts at pos. */
static int word_before(const db_regex_t *re, const unsigned char *text, size_t pos)
{
    size_t start, len;
    if (!pos) return 0;
    for (start = pos - 1; start > 0 && (text[start] & 0xC0) == 0x80; start--) {}
    return class_has(&re->classes[re->word_class], decode(text, start, &len));
}

static int word_at(const db_regex_t *re, const unsigned char *text, size_t size, size_t pos)
{
    size_t len;
    return pos < size && class_has(&re->classes[re->word_class], decode(text, pos, &len));
}

static int assertion(const db_regex_t *re, unsigned long kind, const unsigned char *text, size_t size, size_t pos)
{
    int before, after;
    if (kind == A_START) return pos == 0;
    if (kind == A_END) return pos == size;
    before = word_before(re, text, pos);
    after = word_at(re, text, size, pos);
    if (kind == A_WORD_START) return !before && after;
    if (kind == A_WORD_END) return before && !after;
    return kind == A_WORD_EDGE ? before != after : before == after;
}

static int at_bol(const db_regex_t *re, const unsigned char *text, size_t pos)
{
    return pos == 0 || ((re->flags & F_M) && !(re->flags & F_Q) && text[pos - 1] == '\n');
}

static int at_eol(const db_regex_t *re, const unsigned char *text, size_t size, size_t pos)
{
    return pos == size || ((re->flags & F_M) && !(re->flags & F_Q) && text[pos] == '\n');
}

static void drop_buffers(db_t *db, db_regex_t *re)
{
    size_t k;
    for (k = 0; k < 2; k++) {
        db_free(db, re->pcs[k]);
        db_free(db, re->caps[k]);
        re->pcs[k] = re->caps[k] = NULL;
    }
    db_free(db, re->scratch); db_free(db, re->regs); db_free(db, re->mark); db_free(db, re->stack);
    re->scratch = re->regs = NULL;
    re->mark = NULL;
    re->stack = NULL;
    re->stack_cap = re->slots = 0;
    re->bytes = re->base_bytes;
}

/* Buffers for thread lists of `slots` capture slots, registers and stacks. */
static db_status_t prepare(db_t *db, db_regex_t *re, size_t slots, size_t offset)
{
    size_t k, regs;
    if (re->mark && re->slots >= slots) return DB_OK;
    if (re->consumers > RX_MAX_CELLS / slots)
        return db_fail(db, DB_LIMIT, offset, "regular expression is too complex");
    drop_buffers(db, re);
    regs = 2 * (re->groups + 1) + re->marks;
    for (k = 0; k < 2; k++) {
        re->pcs[k] = (size_t *)db_alloc(db, re->consumers * sizeof(size_t));
        re->caps[k] = (size_t *)db_alloc(db, re->consumers * slots * sizeof(size_t));
        if (!re->pcs[k] || !re->caps[k]) goto nomem;
    }
    re->scratch = (size_t *)db_alloc(db, slots * sizeof(size_t));
    re->regs = (size_t *)db_alloc(db, regs * sizeof(size_t));
    re->mark = (unsigned long *)db_calloc(db, re->count, sizeof(unsigned long));
    re->stack_cap = 2 * re->count + 2;
    re->stack = (rx_entry_t *)db_alloc(db, re->stack_cap * sizeof(rx_entry_t));
    if (!re->scratch || !re->regs || !re->mark || !re->stack) goto nomem;
    re->generation = 0;
    re->slots = slots;
    re->bytes = re->base_bytes + 2 * re->consumers * (slots + 1) * sizeof(size_t) +
                (slots + regs) * sizeof(size_t) + re->count * sizeof(unsigned long) +
                re->stack_cap * sizeof(rx_entry_t);
    return DB_OK;
nomem:
    drop_buffers(db, re);
    return db_alloc_error(db);
}

static unsigned long next_generation(db_regex_t *re)
{
    if (++re->generation == 0 || re->generation == RX_INF) {
        memset(re->mark, 0, re->count * sizeof(unsigned long));
        re->generation = 1;
    }
    return re->generation;
}

/* Adds pc and everything reachable through empty transitions to a thread
 * list, in priority order. cap is restored before returning. */
static void add_thread(db_regex_t *re, int list, size_t *length, size_t pc, size_t pos,
                       size_t *cap, size_t slots, const unsigned char *text, size_t size,
                       unsigned long generation)
{
    rx_entry_t *stack;
    size_t top, id;
    const rx_inst_t *inst;
    stack = re->stack;
    top = 0;
    stack[top].kind = 0; stack[top].a = pc; top++;
    while (top) {
        top--;
        if (stack[top].kind) { cap[stack[top].a] = stack[top].b; continue; }
        pc = stack[top].a;
        if (re->mark[pc] == generation) continue;
        re->mark[pc] = generation;
        inst = &re->code[pc];
        switch (inst->op) {
        case X_JMP:
            stack[top].kind = 0; stack[top].a = inst->x; top++;
            break;
        case X_SPLIT:
            stack[top].kind = 0; stack[top].a = inst->y; top++;
            stack[top].kind = 0; stack[top].a = inst->x; top++;
            break;
        case X_SAVE:
            if (inst->arg < slots) {
                stack[top].kind = 1; stack[top].a = inst->arg; stack[top].b = cap[inst->arg]; top++;
                cap[inst->arg] = pos;
            }
            stack[top].kind = 0; stack[top].a = pc + 1; top++;
            break;
        case X_BOL:
            if (at_bol(re, text, pos)) { stack[top].kind = 0; stack[top].a = pc + 1; top++; }
            break;
        case X_EOL:
            if (at_eol(re, text, size, pos)) { stack[top].kind = 0; stack[top].a = pc + 1; top++; }
            break;
        case X_ASSERT:
            if (assertion(re, inst->arg, text, size, pos)) { stack[top].kind = 0; stack[top].a = pc + 1; top++; }
            break;
        case X_MARK: case X_CHECK:
            stack[top].kind = 0; stack[top].a = pc + 1; top++;
            break;
        default:
            id = (*length)++;
            re->pcs[list][id] = pc;
            memcpy(re->caps[list] + id * slots, cap, slots * sizeof(size_t));
            break;
        }
    }
}

/* Leftmost match in text[0..size) starting at or after `from`. A match that
 * is empty at `empty` is skipped. With `any`, the first match found wins. */
static void pike(db_regex_t *re, const unsigned char *text, size_t size, size_t from, size_t empty,
                 int any, size_t slots, size_t *out, int *found)
{
    size_t pos, len, i, length[2], *caps;
    unsigned long c, current, upcoming;
    int cur, nxt, matched;
    const rx_inst_t *inst;
    for (i = 0; i < slots; i++) re->scratch[i] = RX_NONE;
    length[0] = length[1] = 0;
    cur = 0;
    matched = 0;
    pos = from;
    current = next_generation(re);
    for (;;) {
        if (!matched && re->anchored && pos > 0) {
            if (!length[cur]) break;
        } else if (!matched) {
            if (!length[cur] && re->prefix >= 0 && pos < size && text[pos] != re->prefix) {
                const unsigned char *hit;
                hit = (const unsigned char *)memchr(text + pos, re->prefix, size - pos);
                pos = hit ? (size_t)(hit - text) : size;
                current = next_generation(re);
            }
            add_thread(re, cur, &length[cur], 0, pos, re->scratch, slots, text, size, current);
        }
        if (!length[cur]) {
            if (matched || pos >= size) break;
            decode(text, pos, &len);
            pos += len;
            current = next_generation(re);
            continue;
        }
        c = 0;
        len = 0;
        if (pos < size) c = decode(text, pos, &len);
        upcoming = next_generation(re);
        nxt = 1 - cur;
        length[nxt] = 0;
        for (i = 0; i < length[cur]; i++) {
            inst = &re->code[re->pcs[cur][i]];
            caps = re->caps[cur] + i * slots;
            if (inst->op == X_MATCH) {
                if (caps[0] == empty && caps[1] == empty) continue;
                memcpy(out, caps, slots * sizeof(size_t));
                matched = 1;
                if (any) { *found = 1; return; }
                break;
            }
            if (pos < size && consumes(re, inst, c)) {
                memcpy(re->scratch, caps, slots * sizeof(size_t));
                add_thread(re, nxt, &length[nxt], re->pcs[cur][i] + 1, pos + len, re->scratch, slots,
                           text, size, upcoming);
            }
        }
        for (i = 0; i < slots; i++) re->scratch[i] = RX_NONE;
        length[cur] = 0;
        cur = nxt;
        current = upcoming;
        if (pos >= size) break;
        pos += len;
    }
    *found = matched;
}

static int same_char(const db_regex_t *re, unsigned long a, unsigned long b)
{
    if (a == b) return 1;
    if (!(re->flags & F_I)) return 0;
    return db_unicode_lower(a) == db_unicode_lower(b) || db_unicode_upper(a) == db_unicode_upper(b);
}

static db_status_t push(db_t *db, db_regex_t *re, size_t *top, size_t kind, size_t a, size_t b)
{
    if (*top == re->stack_cap) {
        rx_entry_t *bigger;
        bigger = (rx_entry_t *)db_alloc(db, 2 * re->stack_cap * sizeof(*bigger));
        if (!bigger) return db_alloc_error(db);
        memcpy(bigger, re->stack, re->stack_cap * sizeof(*bigger));
        db_free(db, re->stack);
        re->bytes += re->stack_cap * sizeof(*bigger);
        re->stack = bigger;
        re->stack_cap *= 2;
    }
    re->stack[*top].kind = kind;
    re->stack[*top].a = a;
    re->stack[*top].b = b;
    (*top)++;
    return DB_OK;
}

/* Backtracking search for patterns with back-references. */
static db_status_t look_match(db_t *db, db_regex_t *re, const unsigned char *text, size_t size,
                              const rx_inst_t *look, size_t pos, size_t base, unsigned long *steps, int *ok,
                              size_t offset);

/* A lookaround's pattern from pc at pos, on the stack above base: *matched
 * once it reaches its X_LOOKEND (at end, unless end is RX_NONE). The stack
 * and the registers it used are as they were when it returns. */
static db_status_t look_run(db_t *db, db_regex_t *re, const unsigned char *text, size_t size, size_t pc,
                            size_t pos, size_t end, size_t base, unsigned long *steps, int *matched, size_t offset)
{
    size_t top, la;
    unsigned long c;
    const rx_inst_t *inst;
    db_status_t status;
    int ok;
    *matched = 0;
    top = base;
    status = DB_OK;
    for (;;) {
        if (++*steps > RX_STEP_LIMIT) {
            status = db_fail(db, DB_LIMIT, offset, "regular expression backtracking limit exceeded");
            break;
        }
        inst = &re->code[pc];
        switch (inst->op) {
        case X_CHAR: case X_ANY: case X_ANYNL: case X_CLASS:
            if (pos >= size) goto fail;
            c = decode(text, pos, &la);
            if (!consumes(re, inst, c)) goto fail;
            pos += la;
            pc++;
            continue;
        case X_SPLIT:
            status = push(db, re, &top, 0, inst->y, pos);
            if (status != DB_OK) goto done;
            pc = inst->x;
            continue;
        case X_JMP:
            pc = inst->x;
            continue;
        case X_SAVE: case X_MARK:
            status = push(db, re, &top, 1, inst->arg, re->regs[inst->arg]);
            if (status != DB_OK) goto done;
            re->regs[inst->arg] = pos;
            pc++;
            continue;
        case X_CHECK:
            if (re->regs[inst->arg] == pos) goto fail;
            pc++;
            continue;
        case X_BOL: if (!at_bol(re, text, pos)) goto fail; pc++; continue;
        case X_EOL: if (!at_eol(re, text, size, pos)) goto fail; pc++; continue;
        case X_ASSERT: if (!assertion(re, inst->arg, text, size, pos)) goto fail; pc++; continue;
        case X_LOOK:
            status = look_match(db, re, text, size, inst, pos, top, steps, &ok, offset);
            if (status != DB_OK) goto done;
            if (!ok) goto fail;
            pc = inst->y;
            continue;
        case X_LOOKEND:
            if (end != RX_NONE && pos != end) goto fail;
            *matched = 1;
            goto done;
        default:                   /* X_BACKREF, X_MATCH: never inside a lookaround. */
            goto fail;
        }
    fail:
        while (top > base && re->stack[top - 1].kind) {
            top--;
            re->regs[re->stack[top].a] = re->stack[top].b;
        }
        if (top == base) break;
        top--;
        pc = re->stack[top].a;
        pos = re->stack[top].b;
    }
done:
    while (top > base) {
        top--;
        if (re->stack[top].kind) re->regs[re->stack[top].a] = re->stack[top].b;
    }
    return status;
}

/* Whether a lookaround holds at pos: (?= and (?! from pos on, (?<= and
 * (?<! ending at pos (from any earlier character's start). */
static db_status_t look_match(db_t *db, db_regex_t *re, const unsigned char *text, size_t size,
                              const rx_inst_t *look, size_t pos, size_t base, unsigned long *steps, int *ok,
                              size_t offset)
{
    size_t start;
    int matched;
    db_status_t status;
    if (look->arg <= 1) status = look_run(db, re, text, size, look->x, pos, RX_NONE, base, steps, &matched, offset);
    else {
        for (start = pos;;) {
            status = look_run(db, re, text, size, look->x, start, pos, base, steps, &matched, offset);
            if (status != DB_OK || matched || start == 0) break;
            do start--; while (start > 0 && (text[start] & 0xC0) == 0x80);
        }
    }
    if (status != DB_OK) return status;
    *ok = look->arg == 0 || look->arg == 2 ? matched : !matched;
    return DB_OK;
}

static db_status_t backtrack(db_t *db, db_regex_t *re, const unsigned char *text, size_t size,
                             size_t from, size_t empty, size_t slots, size_t *out, int *found,
                             size_t offset)
{
    size_t regs, start, pc, pos, top, len, i, s, e, a, b, la, lb;
    unsigned long steps, c;
    const rx_inst_t *inst;
    db_status_t status;
    regs = 2 * (re->groups + 1) + re->marks;
    steps = 0;
    *found = 0;
    for (start = from; start <= size; start += len) {
        len = 1;
        if (start < size) decode(text, start, &len);
        if (re->anchored && start > 0) break;
        if (re->prefix >= 0 && (start >= size || text[start] != re->prefix)) continue;
        for (i = 0; i < regs; i++) re->regs[i] = RX_NONE;
        top = 0;
        pc = 0;
        pos = start;
        for (;;) {
            if (++steps > RX_STEP_LIMIT)
                return db_fail(db, DB_LIMIT, offset, "regular expression backtracking limit exceeded");
            inst = &re->code[pc];
            switch (inst->op) {
            case X_CHAR: case X_ANY: case X_ANYNL: case X_CLASS:
                if (pos >= size) goto fail;
                c = decode(text, pos, &la);
                if (!consumes(re, inst, c)) goto fail;
                pos += la;
                pc++;
                continue;
            case X_SPLIT:
                status = push(db, re, &top, 0, inst->y, pos);
                if (status != DB_OK) return status;
                pc = inst->x;
                continue;
            case X_JMP:
                pc = inst->x;
                continue;
            case X_SAVE: case X_MARK:
                status = push(db, re, &top, 1, inst->arg, re->regs[inst->arg]);
                if (status != DB_OK) return status;
                re->regs[inst->arg] = pos;
                pc++;
                continue;
            case X_CHECK:
                if (re->regs[inst->arg] == pos) goto fail;
                pc++;
                continue;
            case X_BOL:
                if (!at_bol(re, text, pos)) goto fail;
                pc++;
                continue;
            case X_EOL:
                if (!at_eol(re, text, size, pos)) goto fail;
                pc++;
                continue;
            case X_ASSERT:
                if (!assertion(re, inst->arg, text, size, pos)) goto fail;
                pc++;
                continue;
            case X_LOOK: {
                int ok;
                status = look_match(db, re, text, size, inst, pos, top, &steps, &ok, offset);
                if (status != DB_OK) return status;
                if (!ok) goto fail;
                pc = inst->y;
                continue;
            }
            case X_BACKREF:
                s = re->regs[2 * inst->arg];
                e = re->regs[2 * inst->arg + 1];
                if (s != RX_NONE && e != RX_NONE) {
                    a = s;
                    b = pos;
                    while (a < e) {
                        if (b >= size) goto fail;
                        if (!same_char(re, decode(text, a, &la), decode(text, b, &lb))) goto fail;
                        a += la;
                        b += lb;
                    }
                    pos = b;
                }
                pc++;
                continue;
            default:               /* X_MATCH */
                if (re->regs[0] == empty && pos == empty) goto fail;
                memcpy(out, re->regs, slots * sizeof(size_t));
                *found = 1;
                return DB_OK;
            }
        fail:
            while (top && re->stack[top - 1].kind) {
                top--;
                re->regs[re->stack[top].a] = re->stack[top].b;
            }
            if (!top) break;
            top--;
            pc = re->stack[top].a;
            pos = re->stack[top].b;
        }
        if (start >= size) break;
    }
    return DB_OK;
}

static db_status_t search(db_t *db, db_regex_t *re, const unsigned char *text, size_t size, size_t from,
                          size_t empty, int any, size_t slots, size_t *out, int *found, size_t offset)
{
    if (re->backtrack) return backtrack(db, re, text, size, from, empty, slots, out, found, offset);
    pike(re, text, size, from, empty, any, slots, out, found);
    return DB_OK;
}

/* ---- SQL functions --------------------------------------------------------- */

typedef struct rx_call {
    db_t *db;
    db_regex_t *re;
    const unsigned char *text;
    size_t size, base, slots, offset;
    size_t next, empty;            /* Where the next search starts. */
    size_t caps[2 * 10 + 2];
    size_t *wide;                  /* Capture slots beyond the inline ones. */
} rx_call_t;

static size_t *call_caps(rx_call_t *c)
{
    return c->wide ? c->wide : c->caps;
}

static db_status_t next_match(rx_call_t *c, int *found)
{
    db_status_t status;
    size_t *caps;
    *found = 0;
    if (c->next == RX_NONE) return DB_OK;
    caps = call_caps(c);
    status = search(c->db, c->re, c->text + c->base, c->size - c->base, c->next, c->empty, 0, c->slots,
                    caps, found, c->offset);
    if (status != DB_OK || !*found) { c->next = RX_NONE; return status; }
    /* After an empty match the next one may start at the same place only
     * if it is not empty. */
    c->next = caps[1];
    c->empty = caps[0] == caps[1] ? caps[1] : RX_NONE;
    return DB_OK;
}

/* Positions in the requested units, one-based. */
static long position_of(const rx_call_t *c, size_t byte, int octets)
{
    size_t at;
    at = c->base + byte;
    return (long)(octets ? at : count_chars(c->text, at)) + 1;
}

static db_status_t check_replacement(db_t *db, const db_text_t *r, size_t offset)
{
    size_t i;
    for (i = 0; i < r->size; i++) {
        if (r->data[i] == '\\') {
            if (i + 1 >= r->size || (r->data[i + 1] != '\\' && r->data[i + 1] != '$'))
                return db_fail(db, DB_SYNTAX, offset, "invalid \\ in regular expression replacement");
            i++;
        } else if (r->data[i] == '$') {
            if (i + 1 >= r->size || r->data[i + 1] < '0' || r->data[i + 1] > '9')
                return db_fail(db, DB_SYNTAX, offset, "invalid $ in regular expression replacement");
        }
    }
    return DB_OK;
}

/* PostgreSQL's replacement text: \N names group N (1 to 9), \& the
 * whole match, \\ a backslash; any other character, a backslash before
 * another included, is itself. Returns the size; writes when dst is set. */
static size_t pg_expand(const db_text_t *r, const unsigned char *text, const size_t *caps, size_t groups, char *dst)
{
    size_t i, used, g, from, to;
    used = 0;
    for (i = 0; i < r->size; i++) {
        if (r->data[i] == '\\' && i + 1 < r->size &&
            ((r->data[i + 1] >= '1' && r->data[i + 1] <= '9') || r->data[i + 1] == '&')) {
            g = r->data[i + 1] == '&' ? 0 : (size_t)(r->data[i + 1] - '0');
            i++;
            if (g > groups || caps[2 * g] == RX_NONE || caps[2 * g + 1] == RX_NONE) continue;
            from = caps[2 * g];
            to = caps[2 * g + 1];
            if (dst) memcpy(dst + used, text + from, to - from);
            used += to - from;
            continue;
        }
        if (r->data[i] == '\\' && i + 1 < r->size && r->data[i + 1] == '\\') i++;
        if (dst) dst[used] = r->data[i];
        used++;
    }
    return used;
}

/* XQuery fn:replace: $N names a group, \\ and \$ are literal. Returns the
 * size; writes when dst is set. */
static size_t expand(const db_text_t *r, const unsigned char *text, const size_t *caps, size_t groups,
                     char *dst)
{
    size_t i, used, k, digits, g;
    unsigned long value, limit;
    used = 0;
    limit = groups > 9 ? (unsigned long)groups : 9;
    for (i = 0; i < r->size; i++) {
        if (r->data[i] == '\\') {
            i++;
            if (dst) dst[used] = r->data[i];
            used++;
            continue;
        }
        if (r->data[i] != '$') {
            if (dst) dst[used] = r->data[i];
            used++;
            continue;
        }
        /* The longest digit prefix naming a group, or a single digit. */
        value = (unsigned long)(r->data[i + 1] - '0');
        digits = 1;
        for (k = i + 2; k < r->size && r->data[k] >= '0' && r->data[k] <= '9'; k++) {
            if (value * 10 + (unsigned long)(r->data[k] - '0') > limit) break;
            value = value * 10 + (unsigned long)(r->data[k] - '0');
            digits++;
        }
        i += digits;
        if (value > groups) continue;
        g = (size_t)value;
        if (caps[2 * g] == RX_NONE || caps[2 * g + 1] == RX_NONE) continue;
        if (dst) memcpy(dst + used, text + caps[2 * g], caps[2 * g + 1] - caps[2 * g]);
        used += caps[2 * g + 1] - caps[2 * g];
    }
    return used;
}

db_status_t db_regex_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                              db_value_t *out)
{
    db_t *db;
    db_op_t op;
    db_regex_t *re;
    rx_call_t call;
    db_status_t status;
    int flags, temporary, octets, found, after, all, beyond, global, pg;
    long start, occurrence, group, n;
    size_t chars, k, g, *caps, pass, used, copied, from, to;
    db_text_t subject, replacement;
    char *dst;
    db = s->db;
    op = ins->op;
    memset(&call, 0, sizeof(call));
    subject = args[0].u.basic.text;
    if (!db_utf8_length(&subject, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for regular expression subject");
    pg = (int)(ins->value.u.basic.integer & MODE_PG);
    global = 0;
    if (pg) {
        /* PostgreSQL's options; newlines are ordinary unless n, p or w. */
        flags = F_PG | F_S;
        for (k = 0; k < args[2].u.basic.text.size; k++)
            if (pg_option(&flags, (unsigned char)args[2].u.basic.text.data[k],
                          op == OP_TRANSLATE_REGEX ? &global : NULL) != DB_OK)
                return db_fail_state(db, "22023", DB_RANGE, ins->offset,
                                     op != OP_TRANSLATE_REGEX && args[2].u.basic.text.data[k] == 'g' ?
                                     "the \"global\" regular expression option is not supported here" :
                                     "invalid regular expression option");
    } else {
        status = parse_flags(db, &args[2].u.basic.text, ins->offset, &flags);
        if (status != DB_OK) return status;
    }
    octets = (int)(ins->value.u.basic.integer & MODE_OCTETS);
    start = occurrence = 1;
    group = 0;
    after = all = 0;
    memset(&replacement, 0, sizeof(replacement));
    if (op == OP_OCCURRENCES_REGEX) start = args[3].u.basic.integer;
    else if (op == OP_POSITION_REGEX || op == OP_SUBSTRING_REGEX) {
        start = args[3].u.basic.integer;
        occurrence = args[4].u.basic.integer;
        group = args[5].u.basic.integer;
        if (op == OP_POSITION_REGEX) {
            if (args[6].u.basic.integer != 0 && args[6].u.basic.integer != 1)
                return db_fail(db, DB_RANGE, ins->offset, "regular expression return option must be 0 or 1");
            after = (int)args[6].u.basic.integer;
        }
    } else if (op == OP_TRANSLATE_REGEX) {
        replacement = args[3].u.basic.text;
        start = args[4].u.basic.integer;
        occurrence = args[5].u.basic.integer;
        all = (occurrence == 0 && (ins->value.u.basic.integer & MODE_ZERO_ALL)) || global;
        if (!db_utf8_length(&replacement, &k))
            return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 in regular expression replacement");
        status = pg ? DB_OK : check_replacement(db, &replacement, ins->offset);
        if (status != DB_OK) return status;
    }
    if (start < 1)
        return db_fail(db, DB_RANGE, ins->offset, "regular expression start position must be positive");
    if (occurrence < 1 && !all)
        return db_fail(db, DB_RANGE, ins->offset, "regular expression occurrence must be positive");
    status = lookup(db, &args[1].u.basic.text, flags, ins->offset, &re, &temporary);
    if (status != DB_OK) return status;
    if (ins->value.u.basic.integer & MODE_PG_GROUP) group = re->groups ? 1 : 0;
    if (group < 0 || (unsigned long)group > re->groups) {
        status = db_fail(db, DB_RANGE, ins->offset, "regular expression group does not exist");
        goto done;
    }
    call.db = db;
    call.re = re;
    call.text = (const unsigned char *)subject.data;
    call.size = subject.size;
    call.offset = ins->offset;
    call.empty = RX_NONE;
    /* Capture slots: the match, the selected group, or every group a
     * replacement may name. */
    call.slots = 2 * ((op == OP_TRANSLATE_REGEX ? re->groups : (size_t)group) + 1);
    if (call.slots > sizeof(call.caps) / sizeof(call.caps[0])) {
        call.wide = (size_t *)db_alloc(db, call.slots * sizeof(size_t));
        if (!call.wide) { status = db_alloc_error(db); goto done; }
    }
    status = prepare(db, re, re->backtrack ? 2 : call.slots, ins->offset);
    if (status != DB_OK) goto done;
    caps = call_caps(&call);
    /* The search covers the subject from the start position on. */
    beyond = (unsigned long)(start - 1) > (octets ? subject.size : chars);
    if (!beyond && octets) {
        call.base = (size_t)(start - 1);
        if (call.base < subject.size && (call.text[call.base] & 0xC0) == 0x80) {
            status = db_fail(db, DB_RANGE, ins->offset, "regular expression start splits a character");
            goto done;
        }
    } else if (!beyond) {
        for (n = 1; n < start; n++) {
            decode(call.text, call.base, &g);
            call.base += g;
        }
    }
    call.next = beyond ? RX_NONE : 0;
    if (op == OP_LIKE_REGEX) {
        status = search(db, re, call.text, call.size, 0, RX_NONE, 1, 2, caps, &found, ins->offset);
        if (status == DB_OK) {
            out->type = DB_BOOLEAN;
            out->u.basic.integer = found;
        }
        goto done;
    }
    if (op == OP_OCCURRENCES_REGEX) {
        n = 0;
        for (;;) {
            status = next_match(&call, &found);
            if (status != DB_OK) goto done;
            if (!found) break;
            if (n == DB_INTEGER_MAX) {
                status = db_fail(db, DB_RANGE, ins->offset, "regular expression count exceeds INTEGER");
                goto done;
            }
            n++;
        }
        out->type = DB_INTEGER;
        out->u.basic.integer = n;
        goto done;
    }
    if (op == OP_POSITION_REGEX || op == OP_SUBSTRING_REGEX) {
        found = 0;
        for (n = 0; n < occurrence; n++) {
            status = next_match(&call, &found);
            if (status != DB_OK) goto done;
            if (!found) break;
        }
        g = (size_t)group;
        found = found && caps[2 * g] != RX_NONE && caps[2 * g + 1] != RX_NONE;
        if (op == OP_POSITION_REGEX) {
            long at;
            at = found ? position_of(&call, after ? caps[2 * g + 1] : caps[2 * g], octets) : 0;
            if (at > DB_INTEGER_MAX) {
                status = db_fail(db, DB_RANGE, ins->offset, "regular expression position exceeds INTEGER");
                goto done;
            }
            out->type = DB_INTEGER;
            out->u.basic.integer = at;
        } else if (found) {
            out->type = DB_TEXT;
            out->u.basic.text.size = caps[2 * g + 1] - caps[2 * g];
            out->u.basic.text.data = out->u.basic.text.size ? subject.data + call.base + caps[2 * g] : "";
            out->u.basic.integer = 0;
        }
        goto done;
    }
    /* TRANSLATE_REGEX: the first pass sizes the result, the second writes it. */
    dst = NULL;
    used = 0;
    for (pass = 0; pass < 2; pass++) {
        used = copied = 0;
        call.next = beyond ? RX_NONE : 0;
        call.empty = RX_NONE;
        n = 0;
        for (;;) {
            status = next_match(&call, &found);
            if (status != DB_OK) goto done;
            if (!found) break;
            n++;
            if (!all && n != occurrence) continue;
            from = call.base + caps[0];
            to = call.base + caps[1];
            if (dst) memcpy(dst + used, subject.data + copied, from - copied);
            used += from - copied;
            k = pg ? pg_expand(&replacement, call.text + call.base, caps, re->groups, dst ? dst + used : NULL) :
                     expand(&replacement, call.text + call.base, caps, re->groups, dst ? dst + used : NULL);
            if (k > DB_NONE / 2 - used) {
                status = db_fail(db, DB_LIMIT, ins->offset, "string result exceeds host size");
                goto done;
            }
            used += k;
            copied = to;
            if (!all) break;
        }
        if (dst) memcpy(dst + used, subject.data + copied, subject.size - copied);
        used += subject.size - copied;
        if (pass == 0) {
            if (!used) break;
            dst = (char *)db_text_alloc(s, used + 1);
            if (!dst) { status = db_alloc_error(db); goto done; }
        }
    }
    out->type = DB_TEXT;
    out->u.basic.text.data = dst ? dst : "";
    out->u.basic.text.size = used;
    out->u.basic.integer = 0;
done:
    db_free(db, call.wide);
    if (temporary) regex_free(db, re);
    return status;
}

/* ---- PostgreSQL's array functions ------------------------------------------ */

/* A match's groups as text[] (the whole match when there are none), an
 * unmatched group NULL; regexp_match's and regexp_matches' row. */
static db_status_t match_array(db_stmt_t *s, const db_regex_t *re, const rx_call_t *call, const size_t *caps,
                               db_value_t *out)
{
    db_collector_t c;
    db_value_t v;
    db_status_t status;
    size_t g, first, last;
    memset(&c, 0, sizeof(c));
    first = re->groups ? 1 : 0;
    last = re->groups ? re->groups : 0;
    status = DB_OK;
    for (g = first; g <= last && status == DB_OK; g++) {
        db_value_clear(&v);
        if (caps[2 * g] != RX_NONE && caps[2 * g + 1] != RX_NONE) {
            v.type = DB_TEXT;
            v.u.basic.text.data = (const char *)call->text + call->base + caps[2 * g];
            v.u.basic.text.size = caps[2 * g + 1] - caps[2 * g];
        }
        status = db_collector_add(s, &c, DB_TEXT, &v);
    }
    if (status != DB_OK) {
        db_free(s->db, c.data);
        return status;
    }
    return db_collector_finish(s->db, &c, (int)DB_ARRAY + DB_TEXT, out);
}

db_status_t db_regexp_array(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    db_t *db;
    db_op_t op;
    db_regex_t *re;
    rx_call_t call;
    db_status_t status;
    const db_value_t *subject, *pattern, *options;
    db_collector_t c;
    db_value_t piece;
    long wanted, n;
    size_t k, *caps, chars, last;
    int flags, global, temporary, found;
    db = s->db;
    op = ins->op;
    db_value_clear(out);
    wanted = 0;
    if (op == OP_REGEXP_NTH) {
        wanted = args[0].u.basic.integer;
        args++;
    }
    subject = &args[0];
    pattern = &args[1];
    options = ins->index > (size_t)(op == OP_REGEXP_NTH ? 3 : 2) ? &args[2] : NULL;
    if (!db_utf8_length(&subject->u.basic.text, &chars))
        return db_fail(db, DB_TYPE, ins->offset, "invalid UTF-8 for regular expression subject");
    flags = F_PG | F_S;
    global = 0;
    for (k = 0; options && k < options->u.basic.text.size; k++)
        if (pg_option(&flags, (unsigned char)options->u.basic.text.data[k],
                      op == OP_REGEXP_MATCH || op == OP_REGEXP_SPLIT ? NULL : &global) != DB_OK)
            return db_fail_state(db, "22023", DB_RANGE, ins->offset,
                                 options->u.basic.text.data[k] == 'g' ?
                                 "the \"global\" regular expression option is not supported here" :
                                 "invalid regular expression option");
    status = lookup(db, &pattern->u.basic.text, flags, ins->offset, &re, &temporary);
    if (status != DB_OK) return status;
    memset(&call, 0, sizeof(call));
    call.db = db;
    call.re = re;
    call.text = (const unsigned char *)subject->u.basic.text.data;
    call.size = subject->u.basic.text.size;
    call.offset = ins->offset;
    call.empty = RX_NONE;
    call.slots = 2 * (re->groups + 1);
    if (call.slots > sizeof(call.caps) / sizeof(call.caps[0])) {
        call.wide = (size_t *)db_alloc(db, call.slots * sizeof(size_t));
        if (!call.wide) { status = db_alloc_error(db); goto done; }
    }
    status = prepare(db, re, re->backtrack ? 2 : call.slots, ins->offset);
    if (status != DB_OK) goto done;
    caps = call_caps(&call);
    call.next = 0;
    if (op == OP_REGEXP_SPLIT) {
        /* The pieces between matches; an empty match at either end or
         * right after another match splits nothing (PostgreSQL's rule). */
        memset(&c, 0, sizeof(c));
        last = 0;
        for (;;) {
            status = next_match(&call, &found);
            if (status != DB_OK || !found) break;
            if (caps[0] == caps[1] && (caps[0] == 0 || caps[0] >= call.size || caps[0] == last)) continue;
            db_value_clear(&piece);
            piece.type = DB_TEXT;
            piece.u.basic.text.data = (const char *)call.text + last;
            piece.u.basic.text.size = caps[0] - last;
            status = db_collector_add(s, &c, DB_TEXT, &piece);
            if (status != DB_OK) break;
            last = caps[1];
        }
        if (status == DB_OK) {
            db_value_clear(&piece);
            piece.type = DB_TEXT;
            piece.u.basic.text.data = (const char *)call.text + last;
            piece.u.basic.text.size = call.size - last;
            status = db_collector_add(s, &c, DB_TEXT, &piece);
        }
        if (status == DB_OK) status = db_collector_finish(db, &c, (int)DB_ARRAY + DB_TEXT, out);
        else db_free(db, c.data);
        goto done;
    }
    for (n = 0;;) {
        status = next_match(&call, &found);
        if (status != DB_OK || !found) break;
        n++;
        if (op == OP_REGEXP_MATCH || (op == OP_REGEXP_NTH && n == wanted)) {
            status = match_array(s, re, &call, caps, out);
            break;
        }
        if (op == OP_REGEXP_MATCHES && !global) break;
    }
    if (status == DB_OK && op == OP_REGEXP_MATCHES) {
        out->type = DB_INTEGER;
        out->u.basic.integer = n > DB_INTEGER_MAX ? DB_INTEGER_MAX : n;
    }
done:
    db_free(db, call.wide);
    if (temporary) regex_free(db, re);
    return status;
}

/* jsonpath's like_regex (jsonpath.c): PostgreSQL's advanced regular
 * expressions under jsonpath's flags, as PostgreSQL converts them: newline
 * sensitive for . and [^...] unless s, its ^ and $ at lines under m, i
 * ignoring case, q the pattern as plain text (x is refused before). */
db_status_t db_regex_jsonpath(db_t *db, const db_text_t *pattern, const db_text_t *flags, const db_text_t *subject,
                              int *matched)
{
    db_regex_t *re;
    size_t caps[4], i;
    int bits, temporary, found;
    db_status_t status;
    *matched = 0;
    bits = F_PG;
    for (i = 0; i < flags->size; i++)
        bits |= flags->data[i] == 'i' ? F_I : flags->data[i] == 's' ? F_S : flags->data[i] == 'm' ? F_M :
                flags->data[i] == 'q' ? F_Q : 0;
    if (bits & F_Q) bits &= ~(F_S | F_M);
    status = lookup(db, pattern, bits, 0, &re, &temporary);
    if (status != DB_OK || !subject) {
        if (status == DB_OK && temporary) regex_free(db, re);
        return status;
    }
    found = 0;
    status = prepare(db, re, 2, 0);
    if (status == DB_OK)
        status = search(db, re, (const unsigned char *)subject->data, subject->size, 0, RX_NONE, 1, 2, caps, &found, 0);
    if (temporary) regex_free(db, re);
    *matched = found;
    return status;
}
