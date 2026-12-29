#include "internal.h"
#include <dsa/structures/inverted_index.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>

#ifdef DSADB_OMIT_FTS
/* This build leaves full-text search out (make OMIT=...): calls that need it fail
 * with SQLSTATE 0A000, and the engine keeps working without it. */

static db_status_t omitted(db_t *db)
{
    return db_fail_state(db, "0A000", DB_UNSUPPORTED, 0, "full-text search is not in this build (OMIT=fts)");
}

db_status_t db_fts_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    (void)ins; (void)args; (void)out;
    return omitted(s->db);
}
db_status_t db_fts_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    (void)ins; (void)args; (void)out;
    return omitted(s->db);
}
int db_text_candidates(db_stmt_t *s, db_index_t *ix, const db_value_t *query, size_t *count, int *exact,
                       size_t limit, size_t range)
{
    (void)s; (void)ix; (void)query; (void)count; (void)exact; (void)limit; (void)range;
    return 0;
}
size_t db_text_frequency(db_stmt_t *s, db_index_t *ix, const db_value_t *query)
{
    (void)s; (void)ix; (void)query;
    return DB_NONE;
}
db_status_t db_text_check(db_t *db, db_table_t *t, db_index_t *ix) { (void)db; (void)t; (void)ix; return DB_OK; }
int db_tsvector_lexemes(db_t *db, const char *text, size_t size, db_lexeme_fn fn, void *user)
{
    (void)db; (void)text; (void)size; (void)fn; (void)user;
    return 0;
}
int db_tsquery_cover(db_stmt_t *s, const db_value_t *query, db_lexeme_count_fn count, db_lexeme_fn emit,
                     void *user, unsigned long *rows)
{
    (void)s; (void)query; (void)count; (void)emit; (void)user;
    *rows = 0;
    return 0;
}
int db_tsquery_lexeme(db_stmt_t *s, const db_value_t *query, db_lexeme_fn emit, void *user)
{
    (void)s; (void)query; (void)emit; (void)user;
    return 0;
}
void db_text_drop(db_index_t *ix) { (void)ix; }
int db_text_index_built(const db_index_t *ix) { (void)ix; return 0; }
void db_text_note(db_index_t *ix, size_t slot) { (void)ix; (void)slot; }

#else

/* Full-text search, as PostgreSQL has it (tsvector, tsquery, @@,
 * TO_TSVECTOR, TO_TSQUERY, PLAINTO_TSQUERY, PHRASETO_TSQUERY,
 * WEBSEARCH_TO_TSQUERY, TS_RANK, SETWEIGHT, STRIP, TS_HEADLINE) and as
 * MySQL has it (MATCH (columns) AGAINST (text [IN BOOLEAN MODE])).
 *
 * Vectors and queries are character strings in PostgreSQL's text forms:
 * 'cat':3 'fat':2A and 'fat' & ( 'cat' | 'rat' ). @@ reads an operand in
 * that form as it is, and any other string as a document (TO_TSVECTOR)
 * or as words to find (PLAINTO_TSQUERY), so a vector stored in a column,
 * one a function returns and plain text all work.
 *
 * Words are parsed as PostgreSQL's default parser does for most text:
 * words of letters, words of letters and digits, numbers, hyphenated
 * words (the whole, then each part), e-mail addresses and host names;
 * tags and entities are skipped. The english configuration (the default)
 * drops PostgreSQL's 127 English stop words and stems the rest with the
 * Snowball English (Porter2) stemmer; simple only folds case. */

/* ---- scratch memory ------------------------------------------------- */

typedef struct fts_block {
    struct fts_block *next;
} fts_block_t;

typedef struct fts_mem {
    db_t *db;
    fts_block_t *blocks;
    int failed;
} fts_mem_t;

static void *fts_alloc(fts_mem_t *m, size_t size)
{
    fts_block_t *b;
    if (m->failed) return NULL;
    if (size > DB_NONE / 2) { m->failed = 1; return NULL; }
    b = (fts_block_t *)db_alloc(m->db, sizeof(fts_block_t) + size + 16);
    if (!b) { m->failed = 1; return NULL; }
    b->next = m->blocks;
    m->blocks = b;
    return (void *)((char *)b + ((sizeof(fts_block_t) + 15) / 16) * 16);
}

static void fts_release(fts_mem_t *m)
{
    fts_block_t *b;
    while (m->blocks) {
        b = m->blocks;
        m->blocks = b->next;
        db_free(m->db, b);
    }
}

/* ---- UTF-8 ------------------------------------------------------------ */

/* The code point at s (size n), its length in *len; invalid bytes are
 * one-byte code points of their own. */
static unsigned long utf8_next(const unsigned char *s, size_t n, size_t *len)
{
    unsigned long c;
    size_t k, i;
    c = s[0];
    if (c < 0x80 || n < 2) { *len = 1; return c; }
    k = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    if (k == 1 || k > n) { *len = 1; return c; }
    c &= k == 2 ? 0x1F : k == 3 ? 0x0F : 0x07;
    for (i = 1; i < k; i++) {
        if ((s[i] & 0xC0) != 0x80) { *len = 1; return s[0]; }
        c = (c << 6) | (s[i] & 0x3F);
    }
    *len = k;
    return c;
}

static size_t utf8_put(unsigned long c, char *out)
{
    if (c < 0x80) { out[0] = (char)c; return 1; }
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

static int is_letter(unsigned long c)
{
    if (c < 0x80) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    /* Letters beyond ASCII: everything but punctuation, symbols and spaces
     * of the common blocks. */
    if (c == 0xA0 || (c >= 0xA1 && c <= 0xBF) || c == 0xD7 || c == 0xF7) return 0;
    if (c >= 0x2000 && c <= 0x206F) return 0;
    if (c >= 0x3000 && c <= 0x303F) return 0;
    if (c >= 0xFF00 && c <= 0xFF0F) return 0;
    if (c >= 0xFE30 && c <= 0xFE4F) return 0;
    return 1;
}

static int is_digit(unsigned long c)
{
    return c >= '0' && c <= '9';
}

static unsigned long lower_code(unsigned long c)
{
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c >= 0x100 && c <= 0x17F && !(c & 1) && c != 0x130 && c != 0x138) return c + 1;
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return c + 32;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    return c;
}

/* ---- the Snowball English (Porter2) stemmer -------------------------- */

#define STEM_MAX 64

typedef struct stem {
    unsigned long c[STEM_MAX];
    int n, r1, r2;
} stem_t;

static int vowel(unsigned long c)
{
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y';
}

static int ends(const stem_t *w, const char *s)
{
    int k, i;
    k = (int)strlen(s);
    if (k > w->n) return 0;
    for (i = 0; i < k; i++) if (w->c[w->n - k + i] != (unsigned long)(unsigned char)s[i]) return 0;
    return 1;
}

static int starts(const stem_t *w, const char *s)
{
    int k, i;
    k = (int)strlen(s);
    if (k > w->n) return 0;
    for (i = 0; i < k; i++) if (w->c[i] != (unsigned long)(unsigned char)s[i]) return 0;
    return 1;
}

static void set_to(stem_t *w, int keep, const char *s)
{
    int i;
    w->n = keep;
    for (i = 0; s[i] && w->n < STEM_MAX; i++) w->c[w->n++] = (unsigned long)(unsigned char)s[i];
}

/* A short syllable ending at i (the last letter of the syllable). */
static int short_syllable(const stem_t *w, int i)
{
    if (i == 1) return vowel(w->c[0]) && !vowel(w->c[1]);
    if (i < 2) return 0;
    return !vowel(w->c[i - 2]) && vowel(w->c[i - 1]) && !vowel(w->c[i]) &&
           w->c[i] != 'w' && w->c[i] != 'x' && w->c[i] != 'Y';
}

static int short_word(const stem_t *w)
{
    return w->r1 >= w->n && short_syllable(w, w->n - 1);
}

static int has_vowel(const stem_t *w, int stop)
{
    int i;
    for (i = 0; i < stop; i++) if (vowel(w->c[i])) return 1;
    return 0;
}

static int region_after(const stem_t *w, int from)
{
    int i;
    for (i = from + 1; i < w->n; i++)
        if (!vowel(w->c[i]) && vowel(w->c[i - 1])) return i + 1;
    return w->n;
}

static int is_double(const stem_t *w)
{
    unsigned long c;
    if (w->n < 2) return 0;
    c = w->c[w->n - 1];
    return c == w->c[w->n - 2] &&
           (c == 'b' || c == 'd' || c == 'f' || c == 'g' || c == 'm' || c == 'n' || c == 'p' || c == 'r' ||
            c == 't');
}

static int li_ending(unsigned long c)
{
    return c == 'c' || c == 'd' || c == 'e' || c == 'g' || c == 'h' || c == 'k' || c == 'm' || c == 'n' ||
           c == 'r' || c == 't';
}

static int same_word(const stem_t *w, const char *s)
{
    return (int)strlen(s) == w->n && ends(w, s);
}

/* The longest of the suffixes that the word ends with, or -1. */
static int longest(const stem_t *w, const char *const *list, size_t count)
{
    size_t i;
    int best, length;
    best = -1;
    length = 0;
    for (i = 0; i < count; i++) {
        int k;
        k = (int)strlen(list[i]);
        if (k > length && ends(w, list[i])) {
            best = (int)i;
            length = k;
        }
    }
    return best;
}

static void step1a(stem_t *w)
{
    if (ends(w, "sses")) w->n -= 2;
    else if (ends(w, "ied") || ends(w, "ies")) w->n -= w->n > 4 ? 2 : 1;
    else if (ends(w, "us") || ends(w, "ss")) {}
    else if (ends(w, "s") && w->n >= 2 && has_vowel(w, w->n - 2)) w->n -= 1;
}

static void step1b(stem_t *w)
{
    static const char *const list[] = { "eed", "eedly", "ed", "edly", "ing", "ingly" };
    int k, keep;
    k = longest(w, list, 6);
    if (k < 0) return;
    keep = w->n - (int)strlen(list[k]);
    if (k <= 1) {
        if (keep >= w->r1) set_to(w, keep, "ee");
        return;
    }
    if (!has_vowel(w, keep)) return;
    w->n = keep;
    if (ends(w, "at") || ends(w, "bl") || ends(w, "iz")) set_to(w, w->n, "e");
    else if (is_double(w)) w->n--;
    else if (short_word(w)) set_to(w, w->n, "e");
}

static void step1c(stem_t *w)
{
    if (w->n > 2 && (w->c[w->n - 1] == 'y' || w->c[w->n - 1] == 'Y') && !vowel(w->c[w->n - 2]))
        w->c[w->n - 1] = 'i';
}

static void step2(stem_t *w)
{
    static const char *const list[] = {
        "tional", "enci", "anci", "abli", "entli", "izer", "ization", "ational", "ation", "ator",
        "alism", "aliti", "alli", "fulness", "ousli", "ousness", "iveness", "iviti", "biliti", "bli",
        "ogi", "fulli", "lessli", "li"
    };
    static const char *const to[] = {
        "tion", "ence", "ance", "able", "ent", "ize", "ize", "ate", "ate", "ate",
        "al", "al", "al", "ful", "ous", "ous", "ive", "ive", "ble", "ble",
        "og", "ful", "less", ""
    };
    int k, keep;
    k = longest(w, list, sizeof(list) / sizeof(list[0]));
    if (k < 0) return;
    keep = w->n - (int)strlen(list[k]);
    if (keep < w->r1) return;
    if (!strcmp(list[k], "ogi") && !(keep > 0 && w->c[keep - 1] == 'l')) return;
    if (!strcmp(list[k], "li") && !(keep > 0 && li_ending(w->c[keep - 1]))) return;
    set_to(w, keep, to[k]);
}

static void step3(stem_t *w)
{
    static const char *const list[] = {
        "tional", "ational", "alize", "icate", "iciti", "ical", "ful", "ness", "ative"
    };
    static const char *const to[] = { "tion", "ate", "al", "ic", "ic", "ic", "", "", "" };
    int k, keep;
    k = longest(w, list, sizeof(list) / sizeof(list[0]));
    if (k < 0) return;
    keep = w->n - (int)strlen(list[k]);
    if (keep < w->r1) return;
    if (!strcmp(list[k], "ative") && keep < w->r2) return;
    set_to(w, keep, to[k]);
}

static void step4(stem_t *w)
{
    static const char *const list[] = {
        "al", "ance", "ence", "er", "ic", "able", "ible", "ant", "ement", "ment", "ent", "ism", "ate",
        "iti", "ous", "ive", "ize", "ion"
    };
    int k, keep;
    k = longest(w, list, sizeof(list) / sizeof(list[0]));
    if (k < 0) return;
    keep = w->n - (int)strlen(list[k]);
    if (keep < w->r2) return;
    if (!strcmp(list[k], "ion") && !(keep > 0 && (w->c[keep - 1] == 's' || w->c[keep - 1] == 't'))) return;
    w->n = keep;
}

static void step5(stem_t *w)
{
    if (ends(w, "e")) {
        int keep;
        keep = w->n - 1;
        if (keep >= w->r2 || (keep >= w->r1 && !short_syllable(w, keep - 1))) w->n = keep;
    } else if (ends(w, "l")) {
        if (w->n - 1 >= w->r2 && w->n >= 2 && w->c[w->n - 2] == 'l') w->n--;
    }
}

/* The stem of a lowercase word: in place, at most STEM_MAX code points. */
static void stem_word(stem_t *w)
{
    static const char *const exceptions[][2] = {
        { "skis", "ski" }, { "skies", "sky" }, { "dying", "die" }, { "lying", "lie" }, { "tying", "tie" },
        { "idly", "idl" }, { "gently", "gentl" }, { "ugly", "ugli" }, { "early", "earli" },
        { "only", "onli" }, { "singly", "singl" }, { "sky", "sky" }, { "news", "news" },
        { "howe", "howe" }, { "atlas", "atlas" }, { "cosmos", "cosmos" }, { "bias", "bias" },
        { "andes", "andes" }
    };
    static const char *const invariant[] = {
        "inning", "outing", "canning", "herring", "earring", "proceed", "exceed", "succeed"
    };
    size_t i;
    int k;
    if (w->n <= 2) return;
    for (i = 0; i < sizeof(exceptions) / sizeof(exceptions[0]); i++)
        if (same_word(w, exceptions[i][0])) { set_to(w, 0, exceptions[i][1]); return; }
    if (w->c[0] == '\'') {
        for (k = 1; k < w->n; k++) w->c[k - 1] = w->c[k];
        w->n--;
    }
    if (w->n > 0 && w->c[0] == 'y') w->c[0] = 'Y';
    for (k = 1; k < w->n; k++)
        if (w->c[k] == 'y' && vowel(w->c[k - 1])) w->c[k] = 'Y';
    /* R1 and R2; R1 follows these prefixes whole. */
    if (starts(w, "gener")) w->r1 = 5;
    else if (starts(w, "commun")) w->r1 = 6;
    else if (starts(w, "arsen")) w->r1 = 5;
    else w->r1 = region_after(w, 0);
    w->r2 = w->r1 < w->n ? region_after(w, w->r1) : w->n;
    if (w->r2 < w->r1) w->r2 = w->r1;
    /* Step 0: ' 's 's'. */
    if (ends(w, "'s'")) w->n -= 3;
    else if (ends(w, "'s")) w->n -= 2;
    else if (ends(w, "'")) w->n -= 1;
    step1a(w);
    for (i = 0; i < sizeof(invariant) / sizeof(invariant[0]); i++)
        if (same_word(w, invariant[i])) goto done;
    step1b(w);
    step1c(w);
    step2(w);
    step3(w);
    step4(w);
    step5(w);
done:
    for (k = 0; k < w->n; k++) if (w->c[k] == 'Y') w->c[k] = 'y';
}

/* ---- stop words ------------------------------------------------------- */

static const char *const stop_words[] = {
    "a", "about", "above", "after", "again", "against", "all", "am", "an", "and", "any", "are", "as", "at",
    "be", "because", "been", "before", "being", "below", "between", "both", "but", "by", "can", "did", "do",
    "does", "doing", "don", "down", "during", "each", "few", "for", "from", "further", "had", "has", "have",
    "having", "he", "her", "here", "hers", "herself", "him", "himself", "his", "how", "i", "if", "in",
    "into", "is", "it", "its", "itself", "just", "me", "more", "most", "my", "myself", "no", "nor", "not",
    "now", "of", "off", "on", "once", "only", "or", "other", "our", "ours", "ourselves", "out", "over",
    "own", "s", "same", "she", "should", "so", "some", "such", "t", "than", "that", "the", "their",
    "theirs", "them", "themselves", "then", "there", "these", "they", "this", "those", "through", "to",
    "too", "under", "until", "up", "very", "was", "we", "were", "what", "when", "where", "which", "while",
    "who", "whom", "why", "will", "with", "you", "your", "yours", "yourself", "yourselves"
};

static int stop_word(const char *word, size_t size)
{
    size_t lo, hi, mid;
    int cmp;
    lo = 0;
    hi = sizeof(stop_words) / sizeof(stop_words[0]);
    while (lo < hi) {
        mid = (lo + hi) / 2;
        cmp = strncmp(stop_words[mid], word, size);
        if (!cmp) cmp = stop_words[mid][size] ? 1 : 0;
        if (!cmp) return 1;
        if (cmp < 0) lo = mid + 1;
        else hi = mid;
    }
    return 0;
}

/* ---- configurations ------------------------------------------------- */

static int ascii_ndiffer(const char *a, const char *b, size_t n)
{
    size_t i;
    int x, y;
    for (i = 0; i < n; i++) {
        x = (unsigned char)a[i];
        y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 1;
    }
    return 0;
}

#define FTS_SIMPLE 0
#define FTS_ENGLISH 1

/* Whether a value names a configuration, english or simple. */
static int config_known(const db_value_t *v)
{
    const char *s;
    size_t n;
    s = v->u.basic.text.data;
    n = v->u.basic.text.size;
    if (n > 11 && !strncmp(s, "pg_catalog.", 11)) { s += 11; n -= 11; }
    return (n == 7 && !ascii_ndiffer(s, "english", 7)) || (n == 6 && !ascii_ndiffer(s, "simple", 6));
}

static int config_named(db_t *db, const db_value_t *v, int *config)
{
    const char *s;
    size_t n;
    s = v->u.basic.text.data;
    n = v->u.basic.text.size;
    if (n > 11 && !strncmp(s, "pg_catalog.", 11)) { s += 11; n -= 11; }
    if (n == 7 && !ascii_ndiffer(s, "english", 7)) { *config = FTS_ENGLISH; return 1; }
    if (n == 6 && !ascii_ndiffer(s, "simple", 6)) { *config = FTS_SIMPLE; return 1; }
    db_fail_state(db, "42704", DB_NOT_FOUND, 0, "text search configuration does not exist: use english or simple");
    return 0;
}

/* ---- tokens ------------------------------------------------------------ */

#define TOK_WORD 1                 /* Letters, stemmed under english. */
#define TOK_PLAIN 2                /* Numbers, words with digits, addresses: folded only. */
#define TOK_GAP 3                  /* Text between tokens, for headlines only. */

/* What ts_headline makes of a token (PostgreSQL's token types). */
#define HL_WORD 0                  /* Words, e-mail, hosts, paths ... */
#define HL_NUMBER 1                /* int, uint, float, sfloat, version: no end point. */
#define HL_SKIP 2                  /* A hyphenated word's or URL's whole: its parts follow. */
#define HL_SPACE 3                 /* Spaces and punctuation. */
#define HL_TAG 4                   /* A tag: one space in a headline. */
#define HL_IGNORED 5               /* An entity or protocol: no lexeme, no end point. */

/* PostgreSQL ignores longer tokens (MAXSTRLEN). */
#define TOKEN_LIMIT 2047

typedef struct fts_token {
    const char *text;
    size_t size;
    int kind;
    int compound;                  /* A hyphenated word: its parts follow it. */
    int hl;                        /* HL_* */
} fts_token_t;

typedef void (*token_fn)(void *user, const fts_token_t *t);

/* Letters or digits from s[i]: the end, and what they held. */
static size_t word_run(const unsigned char *s, size_t n, size_t i, int *letters, int *digits)
{
    size_t len;
    unsigned long c;
    *letters = *digits = 0;
    while (i < n) {
        c = utf8_next(s + i, n - i, &len);
        if (is_letter(c)) *letters = 1;
        else if (is_digit(c)) *digits = 1;
        else break;
        i += len;
    }
    return i;
}

static int ascii_alnum(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int ascii_alpha(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* A host name from i: labels of letters, digits, - and _ joined by dots,
 * at least two, the last of two letters or more. Its end, or 0. */
static size_t host_at(const unsigned char *s, size_t n, size_t i)
{
    size_t j, label, labels, end;
    int alpha;
    j = i;
    labels = 0;
    end = 0;
    for (;;) {
        label = j;
        alpha = 1;
        while (j < n && (ascii_alnum(s[j]) || s[j] == '-' || s[j] == '_')) {
            if (!ascii_alpha(s[j])) alpha = 0;
            j++;
        }
        if (j == label || s[label] == '-' || s[j - 1] == '-') break;
        labels++;
        if (labels >= 2 && alpha && j - label >= 2) end = j;
        if (j + 1 < n && s[j] == '.' && (ascii_alnum(s[j + 1]) || s[j + 1] == '_')) j++;
        else break;
    }
    return end;
}

static int path_char(int c)
{
    return ascii_alnum(c) || c == '.' || c == '-' || c == '_' || c == '/' || c == '~';
}

/* The tokenizer's output: fn gets each token, and with gaps also the
 * text between tokens (TOK_GAP), so that the tokens cover the text. */
typedef struct tok_out {
    token_fn fn;
    void *user;
    const char *text;
    int gaps;
    size_t gap;                    /* Where the text not yet covered starts. */
} tok_out_t;

static void emit_raw(tok_out_t *o, size_t at, size_t size, int kind, int compound, int hl)
{
    fts_token_t t;
    t.text = o->text + at;
    t.size = size;
    t.kind = kind;
    t.compound = compound;
    t.hl = hl;
    o->fn(o->user, &t);
}

/* The text up to at, as one gap of the given kind (spaces unless told). */
static void gap_to(tok_out_t *o, size_t at, int hl)
{
    if (at <= o->gap) return;
    if (o->gaps) emit_raw(o, o->gap, at - o->gap, TOK_GAP, 0, hl);
    o->gap = at;
}

/* A token at text + at. Tokens may overlap (a whole, then its parts); a
 * token longer than TOKEN_LIMIT is dropped, as PostgreSQL drops it. */
static void emit(tok_out_t *o, size_t at, size_t size, int kind, int compound, int hl)
{
    gap_to(o, at, HL_SPACE);
    if (size <= TOKEN_LIMIT) emit_raw(o, at, size, kind, compound, hl);
    if (at + size > o->gap) o->gap = at + size;
}

/* MATCH ... AGAINST's words: fn gets each word, number, hyphenated word
 * (the whole, then the parts), e-mail address, host name, URL (the whole,
 * the host, the path) and file path; tags, entities and protocols are
 * skipped, or with gaps given as gaps of their kind. */
static void split_text(const char *text, size_t size, token_fn fn, void *user, int gaps)
{
    const unsigned char *s;
    size_t i, len, j, k, end;
    unsigned long c;
    int letters, digits, after_compound;
    tok_out_t o;
    o.fn = fn;
    o.user = user;
    o.text = text;
    o.gaps = gaps;
    o.gap = 0;
    s = (const unsigned char *)text;
    i = 0;
    after_compound = 0;
    while (i < size) {
        int was_compound;
        was_compound = after_compound;
        after_compound = 0;
        c = utf8_next(s + i, size - i, &len);
        if (c == '<' && i + 1 < size && (s[i + 1] == '/' || ascii_alpha(s[i + 1]) || s[i + 1] == '!' ||
                                         s[i + 1] == '?')) {
            /* A tag: skipped to its >. */
            for (j = i + 1; j < size && s[j] != '>' && s[j] != '<'; j++) {}
            if (j < size && s[j] == '>') {
                gap_to(&o, i, HL_SPACE);
                gap_to(&o, j + 1, HL_TAG);
                i = j + 1;
                continue;
            }
        }
        if (c == '&') {
            /* An entity, &name; or &#digits;, skipped. */
            for (j = i + 1; j < size && j - i < 12 && (ascii_alnum(s[j]) || s[j] == '#'); j++) {}
            if (j < size && s[j] == ';' && j > i + 1) {
                gap_to(&o, i, HL_SPACE);
                gap_to(&o, j + 1, HL_IGNORED);
                i = j + 1;
                continue;
            }
        }
        if (ascii_alpha((int)c)) {
            /* A protocol before a host: skipped. */
            for (j = i; j < size && ascii_alpha(s[j]); j++) {}
            if (j + 2 < size && s[j] == ':' && s[j + 1] == '/' && s[j + 2] == '/' && host_at(s, size, j + 3)) {
                gap_to(&o, i, HL_SPACE);
                gap_to(&o, j + 3, HL_IGNORED);
                i = j + 3;
                continue;
            }
        }
        if ((c == '/' && i + 1 < size && (ascii_alnum(s[i + 1]) || s[i + 1] == '.' || s[i + 1] == '_')) ||
            (c == '~' && i + 1 < size && s[i + 1] == '/')) {
            /* A file path from the root or home. */
            for (j = i + 1; j < size && path_char(s[j]); j++) {}
            while (j > i + 1 && (s[j - 1] == '.' || s[j - 1] == '-')) j--;
            emit(&o, i, j - i, TOK_PLAIN, 0, HL_WORD);
            i = j;
            continue;
        }
        if ((c == '-' || c == '+') && i + 1 < size && s[i + 1] >= '0' && s[i + 1] <= '9' && !was_compound) {
            /* A signed number. */
            for (j = i + 1; j < size && s[j] >= '0' && s[j] <= '9'; j++) {}
            if (j + 1 < size && s[j] == '.' && s[j + 1] >= '0' && s[j + 1] <= '9')
                for (j += 1; j < size && s[j] >= '0' && s[j] <= '9'; j++) {}
            if (j >= size || !(ascii_alpha(s[j]) || s[j] >= 0x80)) {
                emit(&o, i, j - i, TOK_PLAIN, 0, HL_NUMBER);
                i = j;
                continue;
            }
        }
        if (!is_letter(c) && !is_digit(c)) { i += len; continue; }
        /* e-mail: local@host */
        for (j = i; j < size && (ascii_alnum(s[j]) || s[j] == '.' || s[j] == '_' || s[j] == '-'); j++) {}
        k = j > i && j + 1 < size && s[j] == '@' && ascii_alnum(s[i]) ? host_at(s, size, j + 1) : 0;
        if (k) {
            emit(&o, i, k - i, TOK_PLAIN, 0, HL_WORD);
            i = k;
            continue;
        }
        end = word_run(s, size, i, &letters, &digits);
        /* Numbers: 1.5, 1.2.3, 1.5e3. */
        if (digits && !letters && end + 1 < size && s[end] == '.' && s[end + 1] >= '0' && s[end + 1] <= '9') {
            j = end;
            while (j + 1 < size && s[j] == '.' && s[j + 1] >= '0' && s[j + 1] <= '9')
                for (j++; j < size && s[j] >= '0' && s[j] <= '9'; j++) {}
            if (j < size && (s[j] == 'e' || s[j] == 'E')) {
                k = j + 1;
                if (k < size && (s[k] == '+' || s[k] == '-')) k++;
                if (k < size && s[k] >= '0' && s[k] <= '9') {
                    for (j = k; j < size && s[j] >= '0' && s[j] <= '9'; j++) {}
                }
            }
            emit(&o, i, j - i, TOK_PLAIN, 0, HL_NUMBER);
            i = j;
            continue;
        }
        /* Host names and URLs: host/path is the URL, then the host, then
         * the path. */
        k = ascii_alnum(s[i]) ? host_at(s, size, i) : 0;
        if (k && !(k + 1 < size && s[k] == '.' && ascii_alnum(s[k + 1]))) {
            if (k + 1 < size && s[k] == '/' && path_char(s[k + 1]) && s[k + 1] != '/') {
                for (j = k + 1; j < size && (path_char(s[j]) || strchr("?=&%#+:", s[j])); j++) {}
                while (j > k + 1 && (s[j - 1] == '.' || s[j - 1] == '-' || s[j - 1] == '?')) j--;
                emit(&o, i, j - i, TOK_PLAIN, 0, HL_SKIP);
                emit(&o, i, k - i, TOK_PLAIN, 0, HL_WORD);
                emit(&o, k, j - k, TOK_PLAIN, 0, HL_WORD);
                i = j;
                continue;
            }
            emit(&o, i, k - i, TOK_PLAIN, 0, HL_WORD);
            i = k;
            continue;
        }
        /* File names: letters, digits and . / - _ ~ with a / or a dot
         * between word characters. */
        if (ascii_alnum(s[i]) && end < size && (s[end] == '/' || s[end] == '.' || s[end] == '_')) {
            int slash, dot;
            slash = dot = 0;
            for (j = i; j < size && path_char(s[j]); j++) {
                if (s[j] == '/') slash = 1;
            }
            while (j > i && (s[j - 1] == '.' || s[j - 1] == '-' || s[j - 1] == '/' || s[j - 1] == '_')) j--;
            for (k = i; k < j; k++) if (s[k] == '.' && k + 1 < j && ascii_alnum(s[k + 1]) && k > i &&
                                        ascii_alnum(s[k - 1])) dot = 1;
            if (!slash) {
                /* Without a slash a hyphen ends it. */
                for (k = i; k < j && s[k] != '-'; k++) {}
                j = k;
                while (j > i && (s[j - 1] == '.' || s[j - 1] == '_')) j--;
                dot = 0;
                for (k = i; k < j; k++) if (s[k] == '.' && k + 1 < j && k > i) dot = 1;
            }
            if ((slash || dot) && (j >= size || !(s[j] >= 0x80))) {
                emit(&o, i, j - i, TOK_PLAIN, 0, HL_WORD);
                i = j;
                continue;
            }
        }
        /* Hyphenated words: the first part with a letter, and each later
         * part with a letter; the whole, then the parts. */
        if (letters && end + 1 < size && s[end] == '-') {
            size_t stop, part, parts;
            int l2, d2, all_letters;
            stop = end;
            parts = 1;
            all_letters = !digits;
            while (stop + 1 < size && s[stop] == '-') {
                c = utf8_next(s + stop + 1, size - stop - 1, &len);
                if (!is_letter(c) && !is_digit(c)) break;
                k = word_run(s, size, stop + 1, &l2, &d2);
                if (!l2) break;
                if (d2) all_letters = 0;
                stop = k;
                parts++;
            }
            if (parts > 1) {
                emit(&o, i, stop - i, all_letters ? TOK_WORD : TOK_PLAIN, 1, HL_SKIP);
                part = i;
                while (part < stop) {
                    k = word_run(s, size, part, &l2, &d2);
                    if (k - part <= TOKEN_LIMIT) emit_raw(&o, part, k - part, d2 ? TOK_PLAIN : TOK_WORD, 0, HL_WORD);
                    /* The hyphen between two parts. */
                    if (k < stop && o.gaps) emit_raw(&o, k, 1, TOK_GAP, 0, HL_SPACE);
                    part = k + 1;
                }
                i = stop;
                after_compound = 1;
                continue;
            }
        }
        emit(&o, i, end - i, digits ? TOK_PLAIN : TOK_WORD, 0, digits && !letters ? HL_NUMBER : HL_WORD);
        i = end;
    }
    gap_to(&o, size, HL_SPACE);
}

static void *parser_alloc(void *user, size_t size)
{
    return fts_alloc((fts_mem_t *)user, size);
}

/* PostgreSQL's token types (tsparser.c): what its english and simple
 * configurations do with each (TOK_WORD english_stem, TOK_PLAIN simple,
 * TOK_GAP nothing) and what a headline makes of it. */
static const struct { int kind, hl, compound; } pg_types[24] = {
    { TOK_GAP, HL_SPACE, 0 },      /* unused */
    { TOK_WORD, HL_WORD, 0 },      /* asciiword */
    { TOK_WORD, HL_WORD, 0 },      /* word */
    { TOK_PLAIN, HL_WORD, 0 },     /* numword */
    { TOK_PLAIN, HL_WORD, 0 },     /* email */
    { TOK_PLAIN, HL_SKIP, 0 },     /* url */
    { TOK_PLAIN, HL_WORD, 0 },     /* host */
    { TOK_PLAIN, HL_NUMBER, 0 },   /* sfloat */
    { TOK_PLAIN, HL_NUMBER, 0 },   /* version */
    { TOK_PLAIN, HL_WORD, 0 },     /* hword_numpart */
    { TOK_WORD, HL_WORD, 0 },      /* hword_part */
    { TOK_WORD, HL_WORD, 0 },      /* hword_asciipart */
    { TOK_GAP, HL_SPACE, 0 },      /* blank */
    { TOK_GAP, HL_TAG, 0 },        /* tag */
    { TOK_GAP, HL_IGNORED, 0 },    /* protocol */
    { TOK_PLAIN, HL_SKIP, 1 },     /* numhword */
    { TOK_WORD, HL_SKIP, 1 },      /* asciihword */
    { TOK_WORD, HL_SKIP, 1 },      /* hword */
    { TOK_PLAIN, HL_WORD, 0 },     /* url_path */
    { TOK_PLAIN, HL_WORD, 0 },     /* file */
    { TOK_PLAIN, HL_NUMBER, 0 },   /* float */
    { TOK_PLAIN, HL_NUMBER, 0 },   /* int */
    { TOK_PLAIN, HL_NUMBER, 0 },   /* uint */
    { TOK_GAP, HL_IGNORED, 0 }     /* entity */
};

/* Calls fn for each token PostgreSQL's default parser finds in the text,
 * in order, and with gaps for the spaces, tags, protocols and entities
 * between them too. Tokens longer than TOKEN_LIMIT are dropped, as
 * PostgreSQL drops them. */
static void tokenize_text(fts_mem_t *m, const char *text, size_t size, token_fn fn, void *user, int gaps)
{
    db_ts_parser_t *p;
    fts_token_t t;
    const char *token;
    size_t n;
    int type;
    if (m->failed) return;
    p = db_ts_parser_new(text, size, parser_alloc, m);
    if (!p) {
        m->failed = 1;
        return;
    }
    while ((type = db_ts_parser_next(p, &token, &n)) > 0) {
        if (n > TOKEN_LIMIT || type > 23 || (pg_types[type].kind == TOK_GAP && !gaps)) continue;
        t.text = token;
        t.size = n;
        t.kind = pg_types[type].kind;
        t.hl = pg_types[type].hl;
        t.compound = pg_types[type].compound;
        fn(user, &t);
        if (m->failed) return;
    }
    if (type < 0) m->failed = 1;
}

static void tokenize(fts_mem_t *m, const char *text, size_t size, token_fn fn, void *user)
{
    tokenize_text(m, text, size, fn, user, 0);
}

/* The lexeme of a token under the configuration into out (at least
 * 4 * size + 4 bytes): its length, 0 for a stop word. */
static size_t lexeme(int config, const fts_token_t *t, char *out)
{
    stem_t w;
    size_t i, len, n;
    unsigned long c;
    int k, plain;
    n = 0;
    plain = config == FTS_SIMPLE || t->kind != TOK_WORD;
    w.n = 0;
    for (i = 0; i < t->size; i += len) {
        c = lower_code(utf8_next((const unsigned char *)t->text + i, t->size - i, &len));
        if (plain || w.n == STEM_MAX) n += utf8_put(c, out + n);
        else w.c[w.n++] = c;
    }
    if (plain) return n;
    for (k = 0; k < w.n; k++) n += utf8_put(w.c[k], out + n);
    if (stop_word(out, n)) return 0;
    if (t->size > 4 * STEM_MAX) return n;
    stem_word(&w);
    for (k = 0, n = 0; k < w.n; k++) n += utf8_put(w.c[k], out + n);
    return n;
}

/* ---- vectors -------------------------------------------------------- */

#define MAX_POS 16383
#define MAX_POSITIONS 256

typedef struct fts_entry {
    const char *text;
    size_t size;
    unsigned short *pos;           /* position | weight << 14, ascending; weight 3 A ... 0 D. */
    size_t count;
} fts_entry_t;

typedef struct fts_vector {
    fts_entry_t *entries;
    size_t count;
} fts_vector_t;

typedef struct occurrence {
    const char *text;
    size_t size;
    unsigned short pos;
} occurrence_t;

typedef struct collect {
    fts_mem_t *m;
    int config;
    occurrence_t *items;
    size_t count, capacity;
    char *buf;                     /* Lexeme bytes. */
    size_t used, room;
    long position;
} collect_t;

static int compare_lexemes(const char *a, size_t na, const char *b, size_t nb)
{
    int cmp;
    cmp = memcmp(a, b, na < nb ? na : nb);
    if (cmp) return cmp;
    return na < nb ? -1 : na > nb;
}

static int compare_occurrences(const void *x, const void *y)
{
    const occurrence_t *a, *b;
    int cmp;
    a = (const occurrence_t *)x;
    b = (const occurrence_t *)y;
    cmp = compare_lexemes(a->text, a->size, b->text, b->size);
    if (cmp) return cmp;
    return (a->pos & 0x3FFF) < (b->pos & 0x3FFF) ? -1 : (a->pos & 0x3FFF) > (b->pos & 0x3FFF);
}

static void collect_token(void *user, const fts_token_t *t)
{
    collect_t *c;
    char *out;
    size_t n;
    c = (collect_t *)user;
    if (c->m->failed) return;
    c->position++;
    if (c->room - c->used < 4 * t->size + 8) {
        size_t room;
        room = 4 * t->size + 8 > 4096 ? 4 * t->size + 8 : 4096;
        c->buf = (char *)fts_alloc(c->m, room);
        if (!c->buf) return;
        c->used = 0;
        c->room = room;
    }
    out = c->buf + c->used;
    n = lexeme(c->config, t, out);
    if (!n) return;
    if (c->count == c->capacity) {
        occurrence_t *bigger;
        c->capacity = c->capacity ? 2 * c->capacity : 64;
        bigger = (occurrence_t *)fts_alloc(c->m, c->capacity * sizeof(*bigger));
        if (!bigger) return;
        if (c->count) memcpy(bigger, c->items, c->count * sizeof(*bigger));
        c->items = bigger;
    }
    c->items[c->count].text = out;
    c->items[c->count].size = n;
    c->items[c->count].pos = (unsigned short)(c->position > MAX_POS ? MAX_POS : c->position);
    c->count++;
    c->used += n;
}

/* Occurrences sorted by lexeme into a vector: positions unique, at most
 * MAX_POSITIONS a lexeme. */
static int vector_of(fts_mem_t *m, occurrence_t *items, size_t count, fts_vector_t *v)
{
    size_t i, j;
    v->count = 0;
    v->entries = NULL;
    if (!count) return 1;
    qsort(items, count, sizeof(*items), compare_occurrences);
    v->entries = (fts_entry_t *)fts_alloc(m, count * sizeof(fts_entry_t));
    if (!v->entries) return 0;
    for (i = 0; i < count; i = j) {
        fts_entry_t *e;
        for (j = i + 1; j < count && !compare_lexemes(items[i].text, items[i].size, items[j].text, items[j].size);
             j++) {}
        e = &v->entries[v->count++];
        e->text = items[i].text;
        e->size = items[i].size;
        e->pos = (unsigned short *)fts_alloc(m, (j - i) * sizeof(unsigned short));
        if (!e->pos) return 0;
        e->count = 0;
        {
            size_t k;
            for (k = i; k < j; k++) {
                if (items[k].pos == 0xFFFF) continue;   /* no position */
                if (e->count && (e->pos[e->count - 1] & 0x3FFF) == (items[k].pos & 0x3FFF)) {
                    /* The same position: the higher weight. */
                    if ((items[k].pos >> 14) > (e->pos[e->count - 1] >> 14)) e->pos[e->count - 1] = items[k].pos;
                    continue;
                }
                if (e->count < MAX_POSITIONS) e->pos[e->count++] = items[k].pos;
            }
        }
    }
    return 1;
}

static int document_vector(fts_mem_t *m, int config, const char *text, size_t size, fts_vector_t *v)
{
    collect_t c;
    memset(&c, 0, sizeof(c));
    c.m = m;
    c.config = config;
    tokenize(m, text, size, collect_token, &c);
    if (m->failed) return 0;
    return vector_of(m, c.items, c.count, v);
}

static int space_char(int ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
}

/* A vector's text form: 'lexeme':1,2A ... (or, not strict, bare
 * lexemes). 1 when the text is one; 0 when it is not. */
static int parse_vector(fts_mem_t *m, const char *s, size_t n, fts_vector_t *v, int strict)
{
    occurrence_t *items;
    size_t i, count, capacity, w;
    char *buf;
    items = NULL;
    count = capacity = 0;
    buf = (char *)fts_alloc(m, n + 1);
    if (!buf) return 0;
    i = w = 0;
    for (;;) {
        size_t start, len;
        while (i < n && space_char((unsigned char)s[i])) i++;
        if (i == n) break;
        start = w;
        if (s[i] == '\'') {
            i++;
            while (i < n) {
                if (s[i] == '\'' && i + 1 < n && s[i + 1] == '\'') { buf[w++] = '\''; i += 2; continue; }
                if (s[i] == '\\' && i + 1 < n) { buf[w++] = s[i + 1]; i += 2; continue; }
                if (s[i] == '\'') break;
                buf[w++] = s[i++];
            }
            if (i == n) return 0;
            i++;
        } else {
            if (strict) return 0;
            while (i < n && !space_char((unsigned char)s[i]) && s[i] != ':') {
                if (s[i] == '\\' && i + 1 < n) i++;
                buf[w++] = s[i++];
            }
        }
        len = w - start;
        if (!len) return 0;
        if (count + MAX_POSITIONS + 1 > capacity) {
            occurrence_t *bigger;
            capacity = 2 * capacity + MAX_POSITIONS + 16;
            bigger = (occurrence_t *)fts_alloc(m, capacity * sizeof(*bigger));
            if (!bigger) return 0;
            if (count) memcpy(bigger, items, count * sizeof(*bigger));
            items = bigger;
        }
        if (i < n && s[i] == ':') {
            size_t listed;
            i++;
            listed = 0;
            for (;;) {
                unsigned long p;
                int weight;
                if (i == n || s[i] < '0' || s[i] > '9') return 0;
                for (p = 0; i < n && s[i] >= '0' && s[i] <= '9'; i++) {
                    p = p * 10 + (unsigned long)(s[i] - '0');
                    if (p > 1000000UL) p = 1000000UL;
                }
                if (p == 0) return 0;
                if (p > MAX_POS) p = MAX_POS;
                weight = 0;
                if (i < n && ((s[i] | 32) >= 'a' && (s[i] | 32) <= 'd')) {
                    weight = 'd' - (s[i] | 32);
                    i++;
                }
                if (listed++ < MAX_POSITIONS) {
                    items[count].text = buf + start;
                    items[count].size = len;
                    items[count].pos = (unsigned short)(p | ((unsigned long)weight << 14));
                    count++;
                }
                if (i < n && s[i] == ',') { i++; continue; }
                break;
            }
        } else {
            items[count].text = buf + start;
            items[count].size = len;
            items[count].pos = 0xFFFF;
            count++;
        }
        if (i < n && !space_char((unsigned char)s[i])) return 0;
    }
    return vector_of(m, items, count, v);
}

/* The vector's text form, PostgreSQL's: lexemes quoted, ' and \ doubled. */
static db_status_t vector_text(db_stmt_t *s, const fts_vector_t *v, db_value_t *out)
{
    size_t i, k, size;
    char *text, *at;
    size = 0;
    for (i = 0; i < v->count; i++) size += 2 * v->entries[i].size + 3 + 7 * v->entries[i].count + 1;
    text = (char *)db_text_alloc(s, size + 1);
    if (!text) return db_alloc_error(s->db);
    at = text;
    for (i = 0; i < v->count; i++) {
        const fts_entry_t *e;
        e = &v->entries[i];
        if (i) *at++ = ' ';
        *at++ = '\'';
        for (k = 0; k < e->size; k++) {
            if (e->text[k] == '\'' || e->text[k] == '\\') *at++ = e->text[k];
            *at++ = e->text[k];
        }
        *at++ = '\'';
        for (k = 0; k < e->count; k++) {
            at += sprintf(at, "%c%u", k ? ',' : ':', (unsigned)(e->pos[k] & 0x3FFF));
            if (e->pos[k] >> 14) *at++ = (char)('D' - (e->pos[k] >> 14));
        }
    }
    *at = '\0';
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = text;
    out->u.basic.text.size = (size_t)(at - text);
    return DB_OK;
}

/* ---- queries ---------------------------------------------------------- */

#define Q_LEXEME 0
#define Q_NOT 1
#define Q_AND 2
#define Q_OR 3
#define Q_PHRASE 4
#define Q_STOP 5                   /* A word that normalized to nothing: removed by clean_stops. */

typedef struct fts_node {
    int kind;
    int distance;                  /* Q_PHRASE: <N>. */
    int prefix;                    /* Q_LEXEME: :* */
    int weights;                   /* Q_LEXEME: bits of A (8) B (4) C (2) D (1); 0 all. */
    const char *text;
    size_t size;
    struct fts_node *left, *right;
} fts_node_t;

static fts_node_t *new_node(fts_mem_t *m, int kind, fts_node_t *left, fts_node_t *right)
{
    fts_node_t *n;
    n = (fts_node_t *)fts_alloc(m, sizeof(*n));
    if (!n) return NULL;
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    n->left = left;
    n->right = right;
    n->distance = 1;
    return n;
}

/* The operator's priority in the text form: | 1, & 2, <-> 3, ! 4. */
static int priority(const fts_node_t *n)
{
    return n->kind == Q_OR ? 1 : n->kind == Q_AND ? 2 : n->kind == Q_PHRASE ? 3 : n->kind == Q_NOT ? 4 : 5;
}

typedef struct text_out {
    fts_mem_t *m;
    char *data;
    size_t size, capacity;
} text_out_t;

static void out_add(text_out_t *o, const char *s, size_t n)
{
    char *bigger;
    if (o->m->failed) return;
    if (o->size + n + 1 > o->capacity) {
        size_t capacity;
        capacity = o->capacity ? 2 * o->capacity : 64;
        while (capacity < o->size + n + 1) capacity *= 2;
        bigger = (char *)fts_alloc(o->m, capacity);
        if (!bigger) return;
        if (o->size) memcpy(bigger, o->data, o->size);
        o->data = bigger;
        o->capacity = capacity;
    }
    memcpy(o->data + o->size, s, n);
    o->size += n;
}

static void out_put(text_out_t *o, const char *s)
{
    out_add(o, s, strlen(s));
}

static void query_out(text_out_t *o, const fts_node_t *n, int parent)
{
    size_t k;
    int paren;
    if (n->kind == Q_LEXEME) {
        out_put(o, "'");
        for (k = 0; k < n->size; k++) {
            if (n->text[k] == '\'' || n->text[k] == '\\') out_add(o, n->text + k, 1);
            out_add(o, n->text + k, 1);
        }
        out_put(o, "'");
        if (n->prefix || n->weights) {
            out_put(o, ":");
            if (n->prefix) out_put(o, "*");
            if (n->weights & 8) out_put(o, "A");
            if (n->weights & 4) out_put(o, "B");
            if (n->weights & 2) out_put(o, "C");
            if (n->weights & 1) out_put(o, "D");
        }
        return;
    }
    if (n->kind == Q_NOT) {
        out_put(o, "!");
        paren = n->left->kind != Q_LEXEME && n->left->kind != Q_NOT;
        if (paren) out_put(o, "( ");
        query_out(o, n->left, paren ? 0 : 4);
        if (paren) out_put(o, " )");
        return;
    }
    paren = priority(n) < parent;
    if (paren) out_put(o, "( ");
    query_out(o, n->left, priority(n));
    if (n->kind == Q_AND) out_put(o, " & ");
    else if (n->kind == Q_OR) out_put(o, " | ");
    else {
        char buf[24];
        if (n->distance == 1) out_put(o, " <-> ");
        else {
            sprintf(buf, " <%d> ", n->distance);
            out_put(o, buf);
        }
    }
    /* Phrases associate to the left: a right operand of the same priority
     * keeps its parentheses. */
    query_out(o, n->right, priority(n) + (n->kind == Q_PHRASE ? 1 : 0));
    if (paren) out_put(o, " )");
}

static db_status_t query_text(db_stmt_t *s, fts_mem_t *m, const fts_node_t *q, db_value_t *out)
{
    text_out_t o;
    char *text;
    memset(&o, 0, sizeof(o));
    o.m = m;
    if (q) query_out(&o, q, 0);
    if (m->failed) return db_alloc_error(s->db);
    text = (char *)db_text_alloc(s, o.size + 1);
    if (!text) return db_alloc_error(s->db);
    if (o.size) memcpy(text, o.data, o.size);
    text[o.size] = '\0';
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = text;
    out->u.basic.text.size = o.size;
    return DB_OK;
}

/* The lexemes of a word under the configuration, joined by <->: NULL for
 * a stop word only. */
typedef struct word_lexemes {
    fts_mem_t *m;
    int config;
    fts_node_t *node;
    long last, position;
} word_lexemes_t;

static void word_token(void *user, const fts_token_t *t)
{
    word_lexemes_t *w;
    fts_node_t *leaf, *joined;
    char *out;
    size_t n;
    w = (word_lexemes_t *)user;
    w->position++;
    if (w->m->failed) return;
    out = (char *)fts_alloc(w->m, 4 * t->size + 8);
    if (!out) return;
    n = lexeme(w->config, t, out);
    if (!n) return;
    leaf = new_node(w->m, Q_LEXEME, NULL, NULL);
    if (!leaf) return;
    leaf->text = out;
    leaf->size = n;
    if (!w->node) w->node = leaf;
    else {
        joined = new_node(w->m, Q_PHRASE, w->node, leaf);
        if (!joined) return;
        joined->distance = (int)(w->position - w->last);
        w->node = joined;
    }
    w->last = w->position;
}

typedef struct query_parser {
    fts_mem_t *m;
    db_t *db;
    int config;
    int literal;                   /* Operands as they are: tsquery's input form. */
    int quoted_only;               /* Every operand quoted: the text form PostgreSQL writes. */
    const char *s;
    size_t n, i;
    int error;
} query_parser_t;

static void qp_space(query_parser_t *qp)
{
    while (qp->i < qp->n && space_char((unsigned char)qp->s[qp->i])) qp->i++;
}

static fts_node_t *qp_or(query_parser_t *qp);

/* An operand: a word (or 'quoted lexeme'), with :* and weights. A stop
 * word yields NULL without an error. */
static fts_node_t *qp_operand(query_parser_t *qp)
{
    fts_node_t *node;
    char *word;
    size_t len, start;
    int quoted, prefix, weights;
    qp_space(qp);
    if (qp->i >= qp->n) { qp->error = 1; return NULL; }
    if (qp->s[qp->i] == '(') {
        qp->i++;
        node = qp_or(qp);
        qp_space(qp);
        if (qp->error) return NULL;
        if (qp->i >= qp->n || qp->s[qp->i] != ')') { qp->error = 1; return NULL; }
        qp->i++;
        return node;
    }
    if (qp->s[qp->i] == '!') {
        fts_node_t *inner;
        qp->i++;
        inner = qp_operand(qp);
        if (qp->error || !inner) return NULL;
        return new_node(qp->m, Q_NOT, inner, NULL);
    }
    word = (char *)fts_alloc(qp->m, qp->n - qp->i + 1);
    if (!word) return NULL;
    len = 0;
    quoted = qp->s[qp->i] == '\'';
    if (quoted) {
        qp->i++;
        while (qp->i < qp->n) {
            if (qp->s[qp->i] == '\'' && qp->i + 1 < qp->n && qp->s[qp->i + 1] == '\'') {
                word[len++] = '\'';
                qp->i += 2;
                continue;
            }
            if (qp->s[qp->i] == '\\' && qp->i + 1 < qp->n) {
                word[len++] = qp->s[qp->i + 1];
                qp->i += 2;
                continue;
            }
            if (qp->s[qp->i] == '\'') break;
            word[len++] = qp->s[qp->i++];
        }
        if (qp->i >= qp->n) { qp->error = 1; return NULL; }
        qp->i++;
    } else {
        if (qp->quoted_only) { qp->error = 1; return NULL; }
        /* To a space, an operator or ':' (gettoken_tsvector): a quote
         * inside the word is a character of it. */
        start = qp->i;
        while (qp->i < qp->n && !space_char((unsigned char)qp->s[qp->i]) && !strchr("&|!():<", qp->s[qp->i])) {
            if (qp->s[qp->i] == '\\' && qp->i + 1 < qp->n) qp->i++;
            word[len++] = qp->s[qp->i++];
        }
        if (qp->i == start) { qp->error = 1; return NULL; }
    }
    prefix = weights = 0;
    if (qp->i < qp->n && qp->s[qp->i] == ':') {
        qp->i++;
        while (qp->i < qp->n) {
            int c;
            c = qp->s[qp->i] | 32;
            if (qp->s[qp->i] == '*') prefix = 1;
            else if (c >= 'a' && c <= 'd') weights |= 1 << ('d' - c);
            else break;
            qp->i++;
        }
    }
    if (qp->literal || (quoted && qp->literal)) {
        if (!len) { qp->error = 1; return NULL; }
        node = new_node(qp->m, Q_LEXEME, NULL, NULL);
        if (!node) return NULL;
        node->text = word;
        node->size = len;
    } else {
        word_lexemes_t w;
        memset(&w, 0, sizeof(w));
        w.m = qp->m;
        w.config = qp->config;
        tokenize(qp->m, word, len, word_token, &w);
        node = w.node;
        if (!node) return qp->m->failed ? NULL : new_node(qp->m, Q_STOP, NULL, NULL);
    }
    if (prefix || weights) {
        /* Each lexeme of the word takes them. */
        fts_node_t *stack[64];
        size_t top;
        top = 0;
        stack[top++] = node;
        while (top) {
            fts_node_t *x;
            x = stack[--top];
            if (x->kind == Q_LEXEME) {
                x->prefix = prefix;
                x->weights = weights;
            } else {
                if (x->left && top < 64) stack[top++] = x->left;
                if (x->right && top < 64) stack[top++] = x->right;
            }
        }
    }
    return node;
}

/* Two operands under an operator, either of which a stop word may have
 * taken away. */
static fts_node_t *join_nodes(query_parser_t *qp, int kind, fts_node_t *a, fts_node_t *b, int distance)
{
    fts_node_t *n;
    if (!a || !b) return NULL;
    n = new_node(qp->m, kind, a, b);
    if (n) n->distance = distance;
    return n;
}

/* Stop words leave the query as PostgreSQL's clean_stopword_intree takes
 * them out: a phrase around one keeps its distance, so `fat <-> the <->
 * cat` is 'fat' <2> 'cat'. *ladd and *radd: the width taken from the left
 * and right of what is returned. */
static fts_node_t *clean_stops(fts_node_t *n, int *ladd, int *radd)
{
    int lladd, lradd, rladd, rradd, distance, phrase;
    *ladd = *radd = 0;
    if (!n) return NULL;
    if (n->kind == Q_LEXEME) return n;
    if (n->kind == Q_STOP) return NULL;
    if (n->kind == Q_NOT) {
        n->left = clean_stops(n->left, ladd, radd);
        return n->left ? n : NULL;
    }
    n->left = clean_stops(n->left, &lladd, &lradd);
    n->right = clean_stops(n->right, &rladd, &rradd);
    phrase = n->kind == Q_PHRASE;
    distance = phrase ? n->distance : 0;
    if (!n->left && !n->right) {
        *ladd = *radd = lladd + distance + rradd;
        return NULL;
    }
    if (!n->left) {
        *ladd = phrase ? lladd + distance + rladd : rladd;
        *radd = rradd;
        return n->right;
    }
    if (!n->right) {
        *ladd = lladd;
        *radd = phrase ? lradd + distance + rradd : lradd;
        return n->left;
    }
    if (phrase) {
        n->distance += lradd + rladd;
        if (n->distance > MAX_POS) n->distance = MAX_POS;
        *ladd = lladd;
        *radd = rradd;
    }
    return n;
}

static fts_node_t *qp_phrase(query_parser_t *qp)
{
    fts_node_t *left, *right;
    int distance;
    left = qp_operand(qp);
    for (;;) {
        qp_space(qp);
        if (qp->error || qp->i >= qp->n || qp->s[qp->i] != '<') return left;
        qp->i++;
        if (qp->i < qp->n && qp->s[qp->i] == '-') {
            distance = 1;
            qp->i++;
        } else {
            distance = 0;
            if (qp->i >= qp->n || qp->s[qp->i] < '0' || qp->s[qp->i] > '9') { qp->error = 1; return NULL; }
            while (qp->i < qp->n && qp->s[qp->i] >= '0' && qp->s[qp->i] <= '9') {
                distance = distance * 10 + (qp->s[qp->i] - '0');
                if (distance > MAX_POS) { qp->error = 1; return NULL; }
                qp->i++;
            }
        }
        if (qp->i >= qp->n || qp->s[qp->i] != '>') { qp->error = 1; return NULL; }
        qp->i++;
        right = qp_operand(qp);
        if (qp->error) return NULL;
        left = join_nodes(qp, Q_PHRASE, left, right, distance);
    }
}

static fts_node_t *qp_and(query_parser_t *qp)
{
    fts_node_t *left, *right;
    left = qp_phrase(qp);
    for (;;) {
        qp_space(qp);
        if (qp->error || qp->i >= qp->n || qp->s[qp->i] != '&') return left;
        qp->i++;
        right = qp_phrase(qp);
        if (qp->error) return NULL;
        left = join_nodes(qp, Q_AND, left, right, 1);
    }
}

static fts_node_t *qp_or(query_parser_t *qp)
{
    fts_node_t *left, *right;
    left = qp_and(qp);
    for (;;) {
        qp_space(qp);
        if (qp->error || qp->i >= qp->n || qp->s[qp->i] != '|') return left;
        qp->i++;
        right = qp_and(qp);
        if (qp->error) return NULL;
        left = join_nodes(qp, Q_OR, left, right, 1);
    }
}

/* TO_TSQUERY's syntax (literal: the tsquery text form). *ok 0 on a
 * syntax error, reported. */
static fts_node_t *parse_query(fts_mem_t *m, db_t *db, int config, int literal, const char *s, size_t n, int *ok)
{
    query_parser_t qp;
    fts_node_t *q;
    memset(&qp, 0, sizeof(qp));
    qp.m = m;
    qp.db = db;
    qp.config = config;
    qp.literal = literal != 0;
    qp.quoted_only = literal == 2;
    qp.s = s;
    qp.n = n;
    qp_space(&qp);
    if (qp.i == qp.n) { *ok = 1; return NULL; }
    q = qp_or(&qp);
    qp_space(&qp);
    if (!qp.error && qp.i < qp.n) qp.error = 1;
    if (qp.error) {
        char message[160];
        if (!qp.quoted_only) {
            sprintf(message, "syntax error in tsquery: \"%.100s\"", n > 100 ? "..." : s);
            db_fail_state(db, "42601", DB_SYNTAX, 0, message);
        }
        *ok = 0;
        return NULL;
    }
    *ok = !m->failed;
    if (!literal) {
        int ladd, radd;
        q = clean_stops(q, &ladd, &radd);
    }
    return q;
}

/* PLAINTO_TSQUERY (and) and PHRASETO_TSQUERY (phrase): the text's
 * lexemes, joined. */
typedef struct plain_query {
    fts_mem_t *m;
    int config, phrase;
    fts_node_t *node;
    long last, position;
} plain_query_t;

static void plain_token(void *user, const fts_token_t *t)
{
    plain_query_t *pq;
    fts_node_t *leaf, *joined;
    char *out;
    size_t n;
    pq = (plain_query_t *)user;
    pq->position++;
    if (pq->m->failed) return;
    out = (char *)fts_alloc(pq->m, 4 * t->size + 8);
    if (!out) return;
    n = lexeme(pq->config, t, out);
    if (!n) return;
    leaf = new_node(pq->m, Q_LEXEME, NULL, NULL);
    if (!leaf) return;
    leaf->text = out;
    leaf->size = n;
    if (!pq->node) pq->node = leaf;
    else {
        joined = new_node(pq->m, pq->phrase ? Q_PHRASE : Q_AND, pq->node, leaf);
        if (!joined) return;
        joined->distance = (int)(pq->position - pq->last);
        pq->node = joined;
    }
    pq->last = pq->position;
}

static fts_node_t *plain_query(fts_mem_t *m, int config, int phrase, const char *s, size_t n)
{
    plain_query_t pq;
    memset(&pq, 0, sizeof(pq));
    pq.m = m;
    pq.config = config;
    pq.phrase = phrase;
    tokenize(m, s, n, plain_token, &pq);
    return pq.node;
}

/* WEBSEARCH_TO_TSQUERY: words are ANDed, "quoted text" is a phrase, or
 * between operands is OR, and -word negates. */
/* websearch_to_tsquery as PostgreSQL reads it (gettoken_query_websearch,
 * makepol): a word runs to a space, an operator character (! & | ( ) <),
 * a double quote or a colon; operator characters between words are
 * skipped; "..." is one operand; - before an operand negates it; OR
 * between operands (not inside a word) is OR, and operands side by side
 * are ANDed, NOT binding tightest and OR loosest. Each operand becomes
 * the phrase of its lexemes, a stop word a placeholder the cleanup drops,
 * as an operator left without an operand gets one. */
#define WS_WAITFIRST 0
#define WS_WAITOPERAND 1
#define WS_WAITOPERATOR 2
#define WS_VAL 1
#define WS_OPR 2
#define WS_END 3
#define WS_STACK 32

typedef struct ws_parser {
    const char *s;
    size_t n, i;
    int state;
} ws_parser_t;

/* The character at i: its code point and bytes. */
static unsigned long ws_char(const ws_parser_t *p, size_t i, size_t *len)
{
    if (i >= p->n) {
        *len = 0;
        return 0;
    }
    return utf8_next((const unsigned char *)p->s + i, p->n - i, len);
}

static int ws_space(const ws_parser_t *p, size_t i)
{
    size_t len;
    return i < p->n && db_ts_space(ws_char(p, i, &len));
}

static int ws_operator_char(const ws_parser_t *p, size_t i)
{
    return i < p->n && strchr("!&|()<", p->s[i]) && p->s[i];
}

/* parse_or_operator: "or" as an operator, not part of a word, with an
 * operand somewhere after it. */
static int ws_or(ws_parser_t *p)
{
    size_t i, len;
    i = p->i;
    if (i + 2 > p->n || (p->s[i] | 32) != 'o' || (p->s[i + 1] | 32) != 'r') return 0;
    i += 2;
    if (i >= p->n) return 0;
    if (p->s[i] == '-' || p->s[i] == '_' || db_ts_alnum(ws_char(p, i, &len))) return 0;
    for (;;) {
        ws_char(p, i, &len);
        i += len ? len : 1;
        if (i >= p->n) return 0;
        if (!ws_space(p, i)) break;
    }
    p->i += 2;
    return 1;
}

static int ws_token(ws_parser_t *p, int *op, const char **value, size_t *size)
{
    size_t len, start;
    for (;;) {
        if (p->state != WS_WAITOPERATOR) {
            if (p->i < p->n && p->s[p->i] == '-') {
                p->i++;
                p->state = WS_WAITOPERAND;
                *op = Q_NOT;
                return WS_OPR;
            }
            if (p->i < p->n && p->s[p->i] == '"') {
                p->i++;
                start = p->i;
                while (p->i < p->n && p->s[p->i] != '"') p->i++;
                *value = p->s + start;
                *size = p->i - start;
                if (p->i < p->n) p->i++;
                p->state = WS_WAITOPERATOR;
                return WS_VAL;
            }
            if (ws_operator_char(p, p->i)) {
                p->i++;
                p->state = WS_WAITOPERAND;
                continue;
            }
            if (!ws_space(p, p->i)) {
                /* gettoken_tsvector: a word, or none at the end. */
                if (p->i >= p->n) {
                    if (p->state == WS_WAITFIRST) return WS_END;
                    *value = NULL;
                    *size = 0;
                    p->state = WS_WAITOPERATOR;
                    return WS_VAL;
                }
                start = p->i;
                ws_char(p, p->i, &len);
                p->i += len;
                while (p->i < p->n && !ws_space(p, p->i) && !ws_operator_char(p, p->i) && p->s[p->i] != '"' &&
                       p->s[p->i] != ':') {
                    ws_char(p, p->i, &len);
                    p->i += len ? len : 1;
                }
                *value = p->s + start;
                *size = p->i - start;
                p->state = WS_WAITOPERATOR;
                return WS_VAL;
            }
        } else {
            if (p->i >= p->n) return WS_END;
            if (ws_or(p)) {
                p->state = WS_WAITOPERAND;
                *op = Q_OR;
                return WS_OPR;
            }
            if (ws_operator_char(p, p->i)) {
                p->i++;
                continue;
            }
            if (!ws_space(p, p->i)) {
                p->state = WS_WAITOPERAND;
                *op = Q_AND;
                return WS_OPR;
            }
        }
        ws_char(p, p->i, &len);
        p->i += len ? len : 1;
    }
}

static int ws_priority(int op)
{
    return op == Q_NOT ? 4 : op == Q_PHRASE ? 3 : op == Q_AND ? 2 : 1;
}

/* Applies the top operator of the stack to the operands it takes. */
static int ws_apply(fts_mem_t *m, int op, fts_node_t **nodes, size_t *count)
{
    fts_node_t *n;
    if (op == Q_NOT) {
        if (!*count) return 0;
        n = new_node(m, Q_NOT, nodes[*count - 1], NULL);
        if (!n) return 0;
        nodes[*count - 1] = n;
        return 1;
    }
    if (*count < 2) return 0;
    n = new_node(m, op, nodes[*count - 2], nodes[*count - 1]);
    if (!n) return 0;
    nodes[*count - 2] = n;
    (*count)--;
    return 1;
}

static fts_node_t *websearch_query(fts_mem_t *m, db_t *db, int config, const char *s, size_t n, int *ok)
{
    ws_parser_t p;
    fts_node_t **nodes, *value;
    int ops[WS_STACK], op, type, ladd, radd;
    size_t count, depth, capacity;
    const char *text;
    size_t size;
    *ok = 0;
    p.s = s;
    p.n = n;
    p.i = 0;
    p.state = WS_WAITFIRST;
    capacity = n + 2;
    nodes = (fts_node_t **)fts_alloc(m, capacity * sizeof(*nodes));
    if (!nodes) return NULL;
    count = depth = 0;
    while ((type = ws_token(&p, &op, &text, &size)) != WS_END) {
        if (type == WS_VAL) {
            value = text ? plain_query(m, config, 1, text, size) : NULL;
            if (m->failed) return NULL;
            if (!value && !(value = new_node(m, Q_STOP, NULL, NULL))) return NULL;
            if (count == capacity) return NULL;
            nodes[count++] = value;
            if (!text) break;
            continue;
        }
        /* cleanOpStack: NOT is right associative, the others left. */
        while (depth && !((op != Q_NOT && ws_priority(op) > ws_priority(ops[depth - 1])) ||
                          (op == Q_NOT && ws_priority(op) >= ws_priority(ops[depth - 1])))) {
            if (!ws_apply(m, ops[--depth], nodes, &count)) return NULL;
        }
        if (depth >= WS_STACK) {
            db_fail_state(db, "54000", DB_LIMIT, 0, "tsquery is too complex");
            return NULL;
        }
        ops[depth++] = op;
    }
    while (depth) if (!ws_apply(m, ops[--depth], nodes, &count)) return NULL;
    *ok = 1;
    if (!count) return NULL;
    return clean_stops(nodes[0], &ladd, &radd);
}

/* ---- matching ------------------------------------------------------- */

/* The entries a lexeme operand matches: [*first, *first + *count). */
static void find_entries(const fts_vector_t *v, const fts_node_t *q, size_t *first, size_t *count)
{
    size_t lo, hi, mid;
    int cmp;
    lo = 0;
    hi = v->count;
    while (lo < hi) {
        mid = (lo + hi) / 2;
        cmp = compare_lexemes(v->entries[mid].text, v->entries[mid].size, q->text, q->size);
        if (cmp < 0) lo = mid + 1;
        else hi = mid;
    }
    *first = lo;
    if (!q->prefix) {
        *count = lo < v->count && !compare_lexemes(v->entries[lo].text, v->entries[lo].size, q->text, q->size);
        return;
    }
    for (hi = lo; hi < v->count && v->entries[hi].size >= q->size &&
                  !memcmp(v->entries[hi].text, q->text, q->size); hi++) {}
    *count = hi - lo;
}

static int weight_ok(const fts_node_t *q, unsigned short pos)
{
    return !q->weights || (q->weights & (1 << (pos >> 14)));
}

/* PostgreSQL's phrase matching (TS_phrase_execute): an operand's match
 * is the sorted end positions of its occurrences, the width from its
 * first lexeme to its last, and whether the set is negated (positions
 * where it does not match). A lexeme without positions makes the phrase a
 * plain AND of its operands (maybe). */
typedef struct posset {
    unsigned short *p;
    size_t n;
    int negate, width, maybe;
} posset_t;

static int compare_short(const void *a, const void *b)
{
    unsigned short x, y;
    x = *(const unsigned short *)a;
    y = *(const unsigned short *)b;
    return x < y ? -1 : x > y;
}

#define EMIT_L 1
#define EMIT_BOTH 2
#define EMIT_R 4

/* Merge two position lists (shifted by the offsets) keeping what emit
 * names: those in both, in the left only, or in the right only. */
static int phrase_output(fts_mem_t *m, posset_t *out, const posset_t *l, const posset_t *r, int emit,
                         int loffset, int roffset)
{
    size_t li, ri;
    long lpos, rpos;
    out->p = (unsigned short *)fts_alloc(m, (l->n + r->n + 1) * sizeof(unsigned short));
    if (!out->p) return 0;
    out->n = 0;
    li = ri = 0;
    while (li < l->n || ri < r->n) {
        lpos = li < l->n ? (long)l->p[li] + loffset : 1L << 30;
        rpos = ri < r->n ? (long)r->p[ri] + roffset : 1L << 30;
        if (lpos < rpos) {
            if ((emit & EMIT_L) && lpos <= MAX_POS) out->p[out->n++] = (unsigned short)lpos;
            li++;
        } else if (lpos == rpos) {
            if ((emit & EMIT_BOTH) && rpos <= MAX_POS) out->p[out->n++] = (unsigned short)rpos;
            li++;
            ri++;
        } else {
            if ((emit & EMIT_R) && rpos <= MAX_POS) out->p[out->n++] = (unsigned short)rpos;
            ri++;
        }
    }
    return 1;
}

#define TS_NO 0
#define TS_YES 1
#define TS_MAYBE 2
#define TS_FAILED 3                /* Out of memory. */

static int phrase_result(posset_t *out)
{
    return out->n > 0 || out->negate ? TS_YES : TS_NO;
}

static int phrase_emit(fts_mem_t *m, posset_t *out, const posset_t *l, const posset_t *r, int emit,
                       int loffset, int roffset)
{
    if (!phrase_output(m, out, l, r, emit, loffset, roffset)) return TS_FAILED;
    return phrase_result(out);
}

/* TS_phrase_execute: TS_YES with the positions, TS_NO, or TS_MAYBE when
 * positions are not known. */
static int phrase_positions(fts_mem_t *m, const fts_vector_t *v, const fts_node_t *q, posset_t *out)
{
    size_t first, count, i, k, total;
    posset_t a, b;
    int lmatch, rmatch, loffset, roffset, maxwidth, result;
    memset(out, 0, sizeof(*out));
    if (q->kind == Q_LEXEME) {
        find_entries(v, q, &first, &count);
        if (!count) return TS_NO;
        total = 0;
        for (i = 0; i < count; i++) {
            if (!v->entries[first + i].count) return TS_MAYBE;
            total += v->entries[first + i].count;
        }
        out->p = (unsigned short *)fts_alloc(m, total * sizeof(unsigned short));
        if (!out->p) return TS_FAILED;
        for (i = 0; i < count; i++) {
            const fts_entry_t *e;
            e = &v->entries[first + i];
            for (k = 0; k < e->count; k++)
                if (weight_ok(q, e->pos[k])) out->p[out->n++] = (unsigned short)(e->pos[k] & 0x3FFF);
        }
        if (count > 1) {
            size_t w;
            qsort(out->p, out->n, sizeof(unsigned short), compare_short);
            for (i = w = 0; i < out->n; i++) if (!w || out->p[w - 1] != out->p[i]) out->p[w++] = out->p[i];
            out->n = w;
        }
        return out->n ? TS_YES : TS_NO;
    }
    if (q->kind == Q_NOT) {
        result = phrase_positions(m, v, q->left, out);
        if (result == TS_NO) {
            out->negate = 1;
            return TS_YES;
        }
        if (result == TS_YES) {
            if (out->n > 0) {
                out->negate = !out->negate;
                return TS_YES;
            }
            out->negate = 0;
            return TS_NO;
        }
        return result;
    }
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    if (q->kind == Q_PHRASE || q->kind == Q_AND) {
        lmatch = phrase_positions(m, v, q->left, &a);
        if (lmatch == TS_NO || lmatch == TS_FAILED) return lmatch;
        rmatch = phrase_positions(m, v, q->right, &b);
        if (rmatch == TS_NO || rmatch == TS_FAILED) return rmatch;
        if (lmatch == TS_MAYBE || rmatch == TS_MAYBE) return TS_MAYBE;
        if (q->kind == Q_PHRASE) {
            loffset = q->distance + b.width;
            roffset = 0;
            out->width = q->distance + a.width + b.width;
        } else {
            maxwidth = a.width > b.width ? a.width : b.width;
            loffset = maxwidth - a.width;
            roffset = maxwidth - b.width;
            out->width = maxwidth;
        }
        if (a.negate && b.negate) {
            out->negate = 1;
            return phrase_emit(m, out, &a, &b, EMIT_BOTH | EMIT_L | EMIT_R, loffset, roffset);
        }
        if (a.negate) return phrase_emit(m, out, &a, &b, EMIT_R, loffset, roffset);
        if (b.negate) return phrase_emit(m, out, &a, &b, EMIT_L, loffset, roffset);
        return phrase_emit(m, out, &a, &b, EMIT_BOTH, loffset, roffset);
    }
    /* OR */
    lmatch = phrase_positions(m, v, q->left, &a);
    if (lmatch == TS_FAILED) return lmatch;
    rmatch = phrase_positions(m, v, q->right, &b);
    if (rmatch == TS_FAILED) return rmatch;
    if (lmatch == TS_NO && rmatch == TS_NO) return TS_NO;
    if (lmatch == TS_MAYBE || rmatch == TS_MAYBE) return TS_MAYBE;
    if (lmatch == TS_NO) a.width = 0;
    if (rmatch == TS_NO) b.width = 0;
    maxwidth = a.width > b.width ? a.width : b.width;
    loffset = maxwidth - a.width;
    roffset = maxwidth - b.width;
    out->width = maxwidth;
    if (a.negate && b.negate) {
        out->negate = 1;
        return phrase_emit(m, out, &a, &b, EMIT_BOTH, loffset, roffset);
    }
    if (a.negate) {
        out->negate = 1;
        return phrase_emit(m, out, &a, &b, EMIT_L, loffset, roffset);
    }
    if (b.negate) {
        out->negate = 1;
        return phrase_emit(m, out, &a, &b, EMIT_R, loffset, roffset);
    }
    return phrase_emit(m, out, &a, &b, EMIT_BOTH | EMIT_L | EMIT_R, loffset, roffset);
}

static int matches(fts_mem_t *m, const fts_vector_t *v, const fts_node_t *q)
{
    size_t first, count, i, k;
    posset_t set;
    switch (q->kind) {
    case Q_LEXEME:
        find_entries(v, q, &first, &count);
        if (!q->weights) return count > 0;
        for (i = 0; i < count; i++) {
            const fts_entry_t *e;
            e = &v->entries[first + i];
            if (!e->count) return 1;
            for (k = 0; k < e->count; k++) if (weight_ok(q, e->pos[k])) return 1;
        }
        return 0;
    case Q_NOT: return !matches(m, v, q->left);
    case Q_AND: return matches(m, v, q->left) && matches(m, v, q->right);
    case Q_OR: return matches(m, v, q->left) || matches(m, v, q->right);
    case Q_PHRASE:
        /* Without positions a phrase is as AND: maybe, which matches. */
        k = (size_t)phrase_positions(m, v, q, &set);
        return k == TS_YES || k == TS_MAYBE;
    default:
        return 0;
    }
}

/* ---- headlines (PostgreSQL's ts_headline) --------------------------------
 * The document's tokens, the text between them included, as PostgreSQL's
 * hlparsetext lists them: each word's lexeme position and whether its
 * lexeme matches a query operand (an "item"); a word matching several
 * operands is repeated once for each other. prsd_headline's selectors
 * (mark_hl_words, mark_hl_fragments) then choose the words to show, and
 * generateHeadline writes them, the matched ones between StartSel and
 * StopSel and fragments apart by FragmentDelimiter. Adapted from
 * PostgreSQL 16 (PostgreSQL License; see DEPENDENCIES.md). */

typedef struct hl_word {
    const char *text;
    size_t size;
    int type;                      /* HL_* */
    unsigned short pos;            /* Lexeme position; 0 without a lexeme. */
    const char *lexeme;
    size_t lexeme_size;
    unsigned char item, repeated, selected, in, replace, skip;
} hl_word_t;

typedef struct hl_build {
    fts_mem_t *m;
    int config;
    const fts_node_t *q;
    hl_word_t *words;
    size_t count, capacity;
    long position;
    char *buf;
    size_t used, room;
} hl_build_t;

/* Whether a lexeme is the operand's (PostgreSQL's tsCompareString). */
static int operand_is(const fts_node_t *q, const char *lexeme, size_t size)
{
    if (q->prefix) return size >= q->size && (!q->size || !memcmp(lexeme, q->text, q->size));
    return size == q->size && (!size || !memcmp(lexeme, q->text, size));
}

static size_t operand_matches(const fts_node_t *q, const char *lexeme, size_t size)
{
    if (!q) return 0;
    if (q->kind == Q_LEXEME) return operand_is(q, lexeme, size);
    return operand_matches(q->left, lexeme, size) + operand_matches(q->right, lexeme, size);
}

static hl_word_t *hl_add(hl_build_t *b)
{
    if (b->count == b->capacity) {
        hl_word_t *bigger;
        size_t capacity;
        capacity = b->capacity ? 2 * b->capacity : 64;
        bigger = (hl_word_t *)fts_alloc(b->m, capacity * sizeof(*bigger));
        if (!bigger) return NULL;
        if (b->count) memcpy(bigger, b->words, b->count * sizeof(*bigger));
        b->words = bigger;
        b->capacity = capacity;
    }
    memset(&b->words[b->count], 0, sizeof(hl_word_t));
    return &b->words[b->count++];
}

static void hl_token(void *user, const fts_token_t *t)
{
    hl_build_t *b;
    hl_word_t *w, copy;
    char *out;
    size_t n, k;
    b = (hl_build_t *)user;
    if (b->m->failed) return;
    w = hl_add(b);
    if (!w) return;
    w->text = t->text;
    w->size = t->size;
    w->type = t->hl;
    if (t->kind == TOK_GAP) return;
    b->position++;
    if (b->room - b->used < 4 * t->size + 8) {
        size_t room;
        room = 4 * t->size + 8 > 4096 ? 4 * t->size + 8 : 4096;
        b->buf = (char *)fts_alloc(b->m, room);
        if (!b->buf) return;
        b->used = 0;
        b->room = room;
    }
    out = b->buf + b->used;
    n = lexeme(b->config, t, out);
    if (!n) return;
    b->used += n;
    w->lexeme = out;
    w->lexeme_size = n;
    w->pos = (unsigned short)(b->position > MAX_POS ? MAX_POS : b->position);
    k = operand_matches(b->q, out, n);
    if (!k) return;
    w->item = 1;
    copy = *w;
    copy.repeated = 1;
    while (--k > 0) {
        w = hl_add(b);
        if (!w) return;
        *w = copy;
    }
}

/* A vector of the lexemes of words first..last that match the query,
 * every position kept. */
static int hl_vector(fts_mem_t *m, const hl_word_t *w, size_t first, size_t last, fts_vector_t *v)
{
    occurrence_t *items;
    size_t i, j, n, k;
    v->entries = NULL;
    v->count = 0;
    for (i = first, n = 0; i <= last; i++) if (w[i].item && !w[i].repeated) n++;
    if (!n) return 1;
    items = (occurrence_t *)fts_alloc(m, n * sizeof(*items));
    if (!items) return 0;
    for (i = first, n = 0; i <= last; i++) {
        if (!w[i].item || w[i].repeated) continue;
        items[n].text = w[i].lexeme;
        items[n].size = w[i].lexeme_size;
        items[n].pos = w[i].pos;
        n++;
    }
    qsort(items, n, sizeof(*items), compare_occurrences);
    v->entries = (fts_entry_t *)fts_alloc(m, n * sizeof(fts_entry_t));
    if (!v->entries) return 0;
    for (i = 0; i < n; i = j) {
        fts_entry_t *e;
        for (j = i + 1; j < n && !compare_lexemes(items[i].text, items[i].size, items[j].text, items[j].size); j++) {}
        e = &v->entries[v->count++];
        e->text = items[i].text;
        e->size = items[i].size;
        e->pos = (unsigned short *)fts_alloc(m, (j - i) * sizeof(unsigned short));
        if (!e->pos) return 0;
        e->count = 0;
        for (k = i; k < j; k++)
            if (!e->count || e->pos[e->count - 1] != items[k].pos) e->pos[e->count++] = items[k].pos;
    }
    return 1;
}

/* The query without weights: a headline's words have none, and match
 * whatever weights an operand asks for. */
static fts_node_t *unweighted(fts_mem_t *m, const fts_node_t *q)
{
    fts_node_t *n;
    if (!q) return NULL;
    n = (fts_node_t *)fts_alloc(m, sizeof(*n));
    if (!n) return NULL;
    *n = *q;
    n->weights = 0;
    if (q->left && !(n->left = unweighted(m, q->left))) return NULL;
    if (q->right && !(n->right = unweighted(m, q->right))) return NULL;
    return n;
}

typedef struct hl_locations {
    posset_t *items;
    size_t count, capacity;
} hl_locations_t;

static int locations_add(fts_mem_t *m, hl_locations_t *l, const posset_t *p)
{
    if (l->count == l->capacity) {
        posset_t *bigger;
        size_t capacity;
        capacity = l->capacity ? 2 * l->capacity : 8;
        bigger = (posset_t *)fts_alloc(m, capacity * sizeof(*bigger));
        if (!bigger) return 0;
        if (l->count) memcpy(bigger, l->items, l->count * sizeof(*bigger));
        l->items = bigger;
        l->capacity = capacity;
    }
    l->items[l->count++] = *p;
    return 1;
}

/* TS_execute_locations: 1 on a match, with the positions of each AND'ed
 * term or phrase in *out (an OR's union; a NOT's none), 0 without, -1
 * when memory is short. */
static int hl_locate(fts_mem_t *m, const fts_vector_t *v, const fts_node_t *q, hl_locations_t *out)
{
    hl_locations_t l, r;
    posset_t set;
    size_t i, k;
    int lmatch, rmatch, result;
    memset(out, 0, sizeof(*out));
    switch (q->kind) {
    case Q_LEXEME: case Q_PHRASE:
        result = phrase_positions(m, v, q, &set);
        if (result == TS_FAILED) return -1;
        if (result != TS_YES) return 0;
        if (q->kind == Q_LEXEME || !set.negate) return locations_add(m, out, &set) ? 1 : -1;
        return 1;
    case Q_NOT:
        result = hl_locate(m, v, q->left, &l);
        return result < 0 ? -1 : !result;
    case Q_AND:
        lmatch = hl_locate(m, v, q->left, &l);
        if (lmatch <= 0) return lmatch;
        rmatch = hl_locate(m, v, q->right, &r);
        if (rmatch <= 0) return rmatch;
        for (i = 0; i < l.count; i++) if (!locations_add(m, out, &l.items[i])) return -1;
        for (i = 0; i < r.count; i++) if (!locations_add(m, out, &r.items[i])) return -1;
        return 1;
    default:
        lmatch = hl_locate(m, v, q->left, &l);
        if (lmatch < 0) return -1;
        rmatch = hl_locate(m, v, q->right, &r);
        if (rmatch < 0) return -1;
        if (!lmatch && !rmatch) return 0;
        if (!l.count) { *out = r; return 1; }
        if (!r.count) { *out = l; return 1; }
        for (i = 0; i < l.count; i++)
            for (k = 0; k < r.count; k++) {
                memset(&set, 0, sizeof(set));
                if (!phrase_output(m, &set, &l.items[i], &r.items[k], EMIT_BOTH | EMIT_L | EMIT_R, 0, 0)) return -1;
                set.width = l.items[i].width > r.items[k].width ? l.items[i].width : r.items[k].width;
                if (!locations_add(m, out, &set)) return -1;
            }
        return 1;
    }
}

/* hlCover: the next shortest range of words, from lexeme position
 * *nextpos, holding a match of the query; 1 with its first and last word
 * in *p and *q, 0 when there is none, -1 when memory is short. */
static int hl_cover(fts_mem_t *m, const hl_word_t *w, size_t count, const fts_node_t *query,
                    const hl_locations_t *locations, long *nextpos, long *p, long *q)
{
    long pos, posb, pose, first, last, startp;
    long idxb, idxe;
    size_t i, k;
    fts_vector_t range;
    pos = *nextpos;
    for (;;) {
        pose = -1;
        for (k = 0; k < locations->count; k++) {
            const posset_t *d;
            d = &locations->items[k];
            first = -1;
            for (i = 0; i < d->n; i++)
                if ((long)d->p[i] >= pos) { first = d->p[i]; break; }
            if (first < 0) return 0;
            if (first > pose) pose = first;
        }
        if (pose < 0) return 0;
        posb = LONG_MAX - 1;
        for (k = 0; k < locations->count; k++) {
            const posset_t *d;
            d = &locations->items[k];
            last = -1;
            for (i = d->n; i-- > 0;) {
                startp = (long)d->p[i] - d->width;
                if (startp <= pose) { last = startp; break; }
            }
            if (last < posb) posb = last;
        }
        if (posb < pos) posb = pos;
        if (posb <= pose) {
            idxb = idxe = -1;
            for (i = 0; i < count; i++) {
                if (!w[i].item) continue;
                if (idxb < 0 && (long)w[i].pos >= posb) idxb = (long)i;
                if ((long)w[i].pos <= pose) idxe = (long)i;
                else break;
            }
            if (idxb >= 0 && idxe >= idxb) {
                if (!hl_vector(m, w, (size_t)idxb, (size_t)idxe, &range)) return -1;
                if (matches(m, &range, query)) {
                    *nextpos = posb + 1;
                    *p = idxb;
                    *q = idxe;
                    return 1;
                }
                if (m->failed) return -1;
            }
        }
        pos = posb + 1;
    }
}

#define HL_NONWORD(t) ((t) == HL_SPACE || (t) == HL_TAG || (t) == HL_SKIP)
#define HL_NOEND(t) (HL_NONWORD(t) || (t) == HL_NUMBER || (t) == HL_IGNORED)
#define HL_INTERESTING(j) (w[j].item && !w[j].repeated)
#define HL_BADEND(j) ((HL_NOEND(w[j].type) || w[j].size <= (size_t)shortword) && !HL_INTERESTING(j))

typedef struct hl_options {
    long min_words, max_words, shortword, max_fragments;
    int highlightall;
    const char *startsel, *stopsel, *fragdelim;
    size_t startsel_size, stopsel_size, fragdelim_size;
} hl_options_t;

static void mark_fragment(hl_word_t *w, int highlightall, long startpos, long endpos)
{
    long i;
    for (i = startpos; i <= endpos; i++) {
        if (w[i].item) w[i].selected = 1;
        if (!highlightall) {
            if (w[i].type == HL_TAG) w[i].replace = 1;
            else if (w[i].type == HL_SKIP) w[i].skip = 1;
        } else if (w[i].type == HL_SKIP) w[i].skip = 1;
        w[i].in = w[i].repeated ? 0 : 1;
    }
}

/* get_next_fragment: at most max_words words of a cover, from and to
 * query words. */
static void next_fragment(const hl_word_t *w, long *startpos, long *endpos, long *curlen, long *poslen,
                          long max_words)
{
    long i;
    for (i = *startpos; i <= *endpos; i++) {
        *startpos = i;
        if (HL_INTERESTING(i)) break;
    }
    *curlen = *poslen = 0;
    for (i = *startpos; i <= *endpos && *curlen < max_words; i++) {
        if (!HL_NONWORD(w[i].type)) *curlen += 1;
        if (HL_INTERESTING(i)) *poslen += 1;
    }
    if (*endpos > i) {
        *endpos = i;
        for (i = *endpos; i >= *startpos; i--) {
            *endpos = i;
            if (HL_INTERESTING(i)) break;
            if (!HL_NONWORD(w[i].type)) *curlen -= 1;
        }
    }
}

typedef struct hl_cover {
    long startpos, endpos, poslen, curlen;
    int chosen, excluded;
} hl_cover_t;

/* mark_hl_fragments: MaxFragments > 0. */
static int mark_fragments(fts_mem_t *m, hl_word_t *w, long count, const fts_node_t *query,
                          const hl_locations_t *locations, const hl_options_t *o)
{
    hl_cover_t *covers, *bigger;
    long numcovers, maxcovers, i, f, num_f, startpos, endpos, curlen, poslen, p, q, nextpos;
    long stretch, maxstretch, posmarker, mini, minwords, maxitems, shortword, max_words;
    int found;
    shortword = o->shortword;
    max_words = o->max_words;
    numcovers = 0;
    maxcovers = 32;
    covers = (hl_cover_t *)fts_alloc(m, maxcovers * sizeof(*covers));
    if (!covers) return 0;
    nextpos = 0;
    p = q = 0;
    num_f = 0;
    curlen = 0;
    while ((found = hl_cover(m, w, (size_t)count, query, locations, &nextpos, &p, &q)) > 0) {
        startpos = p;
        endpos = q;
        while (startpos <= endpos) {
            next_fragment(w, &startpos, &endpos, &curlen, &poslen, max_words);
            if (numcovers >= maxcovers) {
                bigger = (hl_cover_t *)fts_alloc(m, 2 * maxcovers * sizeof(*covers));
                if (!bigger) return 0;
                memcpy(bigger, covers, numcovers * sizeof(*covers));
                covers = bigger;
                maxcovers *= 2;
            }
            covers[numcovers].startpos = startpos;
            covers[numcovers].endpos = endpos;
            covers[numcovers].curlen = curlen;
            covers[numcovers].poslen = poslen;
            covers[numcovers].chosen = covers[numcovers].excluded = 0;
            numcovers++;
            startpos = endpos + 1;
            endpos = q;
        }
    }
    if (found < 0) return 0;
    for (f = 0; f < o->max_fragments; f++) {
        maxitems = 0;
        minwords = LONG_MAX;
        mini = -1;
        for (i = 0; i < numcovers; i++)
            if (!covers[i].chosen && !covers[i].excluded &&
                (maxitems < covers[i].poslen || (maxitems == covers[i].poslen && minwords > covers[i].curlen))) {
                maxitems = covers[i].poslen;
                minwords = covers[i].curlen;
                mini = i;
            }
        if (mini < 0) break;
        covers[mini].chosen = 1;
        startpos = covers[mini].startpos;
        endpos = covers[mini].endpos;
        curlen = covers[mini].curlen;
        if (curlen < max_words) {
            maxstretch = (max_words - curlen) / 2;
            stretch = 0;
            posmarker = startpos;
            for (i = startpos - 1; i >= 0 && stretch < maxstretch && !w[i].in; i--) {
                if (!HL_NONWORD(w[i].type)) {
                    curlen++;
                    stretch++;
                }
                posmarker = i;
            }
            for (i = posmarker; i < startpos && HL_BADEND(i); i++)
                if (!HL_NONWORD(w[i].type)) curlen--;
            startpos = i;
            posmarker = endpos;
            for (i = endpos + 1; i < count && curlen < max_words && !w[i].in; i++) {
                if (!HL_NONWORD(w[i].type)) curlen++;
                posmarker = i;
            }
            for (i = posmarker; i > endpos && HL_BADEND(i); i--)
                if (!HL_NONWORD(w[i].type)) curlen--;
            endpos = i;
        }
        covers[mini].startpos = startpos;
        covers[mini].endpos = endpos;
        covers[mini].curlen = curlen;
        mark_fragment(w, o->highlightall, startpos, endpos);
        num_f++;
        for (i = 0; i < numcovers; i++)
            if (i != mini && ((covers[i].startpos >= startpos && covers[i].startpos <= endpos) ||
                              (covers[i].endpos >= startpos && covers[i].endpos <= endpos) ||
                              (covers[i].startpos < startpos && covers[i].endpos > endpos)))
                covers[i].excluded = 1;
    }
    if (num_f <= 0) {
        startpos = curlen = 0;
        endpos = -1;
        for (i = 0; i < count && curlen < o->min_words; i++) {
            if (!HL_NONWORD(w[i].type)) curlen++;
            endpos = i;
        }
        mark_fragment(w, o->highlightall, startpos, endpos);
    }
    return 1;
}

/* mark_hl_words: MaxFragments 0, the best cover stretched to a headline. */
static int mark_words(fts_mem_t *m, hl_word_t *w, long count, const fts_node_t *query,
                      const hl_locations_t *locations, const hl_options_t *o)
{
    long nextpos, p, q, bestb, beste, bestlen, pose, posb, poslen, curlen, i, shortword, min_words, max_words;
    int bestcover, poscover, found;
    shortword = o->shortword;
    min_words = o->min_words;
    max_words = o->max_words;
    nextpos = p = q = 0;
    bestb = beste = bestlen = -1;
    bestcover = 0;
    if (o->highlightall) {
        mark_fragment(w, 1, 0, count - 1);
        return 1;
    }
    while ((found = hl_cover(m, w, (size_t)count, query, locations, &nextpos, &p, &q)) > 0) {
        curlen = poslen = 0;
        posb = pose = p;
        for (i = p; i <= q && curlen < max_words; i++) {
            if (!HL_NONWORD(w[i].type)) curlen++;
            if (HL_INTERESTING(i)) poslen++;
            pose = i;
        }
        if (curlen < max_words) {
            for (i = i - 1; i < count && curlen < max_words; i++) {
                if (i > q) {
                    if (!HL_NONWORD(w[i].type)) curlen++;
                    if (HL_INTERESTING(i)) poslen++;
                }
                pose = i;
                if (HL_BADEND(i)) continue;
                if (curlen >= min_words) break;
            }
            if (curlen < min_words) {
                for (i = p - 1; i >= 0; i--) {
                    if (!HL_NONWORD(w[i].type)) curlen++;
                    if (HL_INTERESTING(i)) poslen++;
                    if (curlen >= max_words) break;
                    if (HL_BADEND(i)) continue;
                    if (curlen >= min_words) break;
                }
                posb = i >= 0 ? i : 0;
            }
        } else {
            if (i > q) i = q;
            for (; curlen > min_words; i--) {
                if (!HL_BADEND(i)) break;
                if (!HL_NONWORD(w[i].type)) curlen--;
                if (HL_INTERESTING(i)) poslen--;
                pose = i - 1;
            }
        }
        poscover = posb <= p && pose >= q;
        if (poscover > bestcover || (poscover == bestcover && poslen > bestlen) ||
            (poscover == bestcover && poslen == bestlen && !HL_BADEND(pose) && (beste < 0 || HL_BADEND(beste)))) {
            bestb = posb;
            beste = pose;
            bestlen = poslen;
            bestcover = poscover;
        }
    }
    if (found < 0) return 0;
    if (bestlen < 0) {
        curlen = 0;
        pose = -1;
        for (i = 0; i < count && curlen < min_words; i++) {
            if (!HL_NONWORD(w[i].type)) curlen++;
            pose = i;
        }
        bestb = 0;
        beste = pose;
    }
    mark_fragment(w, 0, bestb, beste);
    return 1;
}

/* generateHeadline. */
static void hl_write(text_out_t *out, const hl_word_t *w, size_t count, const hl_options_t *o)
{
    size_t i;
    int infrag, fragments;
    infrag = fragments = 0;
    for (i = 0; i < count; i++) {
        if (w[i].in && !w[i].repeated) {
            if (!infrag) {
                infrag = 1;
                if (++fragments > 1) out_add(out, o->fragdelim, o->fragdelim_size);
            }
            if (w[i].replace) out_add(out, " ", 1);
            else if (!w[i].skip) {
                if (w[i].selected) out_add(out, o->startsel, o->startsel_size);
                out_add(out, w[i].text, w[i].size);
                if (w[i].selected) out_add(out, o->stopsel, o->stopsel_size);
            }
        } else if (!w[i].repeated) infrag = 0;
    }
}

/* An option's integer, as pg_strtoint32 reads one. */
static int option_integer(const char *s, long *out)
{
    long v;
    int negative, digits;
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    negative = *s == '-';
    if (*s == '-' || *s == '+') s++;
    v = 0;
    digits = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s++ - '0');
        if (v > 2147483648L) return 0;
        digits = 1;
    }
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    if (!digits || *s || v > 2147483647L + negative) return 0;
    *out = negative ? -v : v;
    return 1;
}

static int same_option(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (lower_code((unsigned char)*a) != lower_code((unsigned char)*b)) return 0;
    return !*a && !*b;
}

/* One name=value pair: a value read unquoted that is an integer goes by
 * its value (so MaxWords=010 is 10), as PostgreSQL's DefElem keeps it. */
static db_status_t hl_option(db_stmt_t *s, fts_mem_t *m, size_t offset, hl_options_t *o, const char *name,
                             char *value, int quoted)
{
    char number[24], *copy;
    long *target;
    target = same_option(name, "MaxWords") ? &o->max_words : same_option(name, "MinWords") ? &o->min_words :
             same_option(name, "ShortWord") ? &o->shortword : same_option(name, "MaxFragments") ?
             &o->max_fragments : NULL;
    if (!quoted && *value) {
        long v;
        char *end;
        errno = 0;
        v = strtol(value, &end, 10);
        if (errno == 0 && !*end && v >= -2147483647L - 1 && v <= 2147483647L) {
            sprintf(number, "%ld", v);
            value = number;
        }
    }
    if (target) {
        if (!option_integer(value, target)) {
            char message[160];
            sprintf(message, "invalid input syntax for type integer: \"%.80s\"", value);
            return db_fail_state(s->db, "22P02", DB_TYPE, offset, message);
        }
    } else if (same_option(name, "StartSel") || same_option(name, "StopSel") ||
               same_option(name, "FragmentDelimiter")) {
        /* The value outlives the workspace the next pair reuses. */
        copy = (char *)fts_alloc(m, strlen(value) + 1);
        if (!copy) return db_alloc_error(s->db);
        strcpy(copy, value);
        if (same_option(name, "StartSel")) { o->startsel = copy; o->startsel_size = strlen(copy); }
        else if (same_option(name, "StopSel")) { o->stopsel = copy; o->stopsel_size = strlen(copy); }
        else { o->fragdelim = copy; o->fragdelim_size = strlen(copy); }
    } else if (same_option(name, "HighlightAll")) {
        o->highlightall = same_option(value, "1") || same_option(value, "on") || same_option(value, "true") ||
                          same_option(value, "t") || same_option(value, "y") || same_option(value, "yes");
    } else {
        char message[160];
        sprintf(message, "unrecognized headline parameter: \"%.80s\"", name);
        return db_fail_state(s->db, "22023", DB_RANGE, offset, message);
    }
    return DB_OK;
}

/* PostgreSQL's deserialize_deflist: name=value pairs apart by commas or
 * spaces, names optionally in double quotes, values in single quotes
 * (E'' too), double quotes or bare. */
static db_status_t hl_options(db_stmt_t *s, fts_mem_t *m, size_t offset, const char *text, size_t size,
                              hl_options_t *o)
{
    enum { WAITKEY, INKEY, INQKEY, WAITEQ, WAITVALUE, INSQVALUE, INDQVALUE, INWVALUE } state;
    char *work, *ws, *value;
    const char *p, *end;
    db_status_t status;
    work = (char *)fts_alloc(m, size + 2);
    if (!work) return db_alloc_error(s->db);
    ws = value = work;
    state = WAITKEY;
    for (p = text, end = text + size; p < end; p++) {
        switch (state) {
        case WAITKEY:
            if (isspace((unsigned char)*p) || *p == ',') continue;
            ws = work;
            if (*p == '"') state = INQKEY;
            else {
                *ws++ = *p;
                state = INKEY;
            }
            break;
        case INKEY:
            if (isspace((unsigned char)*p)) { *ws++ = '\0'; state = WAITEQ; }
            else if (*p == '=') { *ws++ = '\0'; state = WAITVALUE; }
            else *ws++ = *p;
            break;
        case INQKEY:
            if (*p == '"') {
                if (p + 1 < end && p[1] == '"') *ws++ = *p++;
                else { *ws++ = '\0'; state = WAITEQ; }
            } else *ws++ = *p;
            break;
        case WAITEQ:
            if (*p == '=') state = WAITVALUE;
            else if (!isspace((unsigned char)*p)) goto syntax;
            break;
        case WAITVALUE:
            if (*p == '\'') { value = ws; state = INSQVALUE; }
            else if (*p == 'E' && p + 1 < end && p[1] == '\'') { p++; value = ws; state = INSQVALUE; }
            else if (*p == '"') { value = ws; state = INDQVALUE; }
            else if (!isspace((unsigned char)*p)) { value = ws; *ws++ = *p; state = INWVALUE; }
            break;
        case INSQVALUE:
            if (*p == '\'') {
                if (p + 1 < end && p[1] == '\'') *ws++ = *p++;
                else {
                    *ws++ = '\0';
                    status = hl_option(s, m, offset, o, work, value, 1);
                    if (status != DB_OK) return status;
                    state = WAITKEY;
                }
            } else if (*p == '\\') {
                if (p + 1 < end && p[1] == '\\') *ws++ = *p++;
                else *ws++ = *p;
            } else *ws++ = *p;
            break;
        case INDQVALUE:
            if (*p == '"') {
                if (p + 1 < end && p[1] == '"') *ws++ = *p++;
                else {
                    *ws++ = '\0';
                    status = hl_option(s, m, offset, o, work, value, 1);
                    if (status != DB_OK) return status;
                    state = WAITKEY;
                }
            } else *ws++ = *p;
            break;
        case INWVALUE:
            if (*p == ',' || isspace((unsigned char)*p)) {
                *ws++ = '\0';
                status = hl_option(s, m, offset, o, work, value, 0);
                if (status != DB_OK) return status;
                state = WAITKEY;
            } else *ws++ = *p;
            break;
        }
        /* Each pair is applied as it ends; the next reuses the room. */
        if (state == WAITKEY) ws = work;
    }
    if (state == INWVALUE) {
        *ws++ = '\0';
        return hl_option(s, m, offset, o, work, value, 0);
    }
    if (state == WAITKEY) return DB_OK;
syntax:
    {
        char message[200];
        sprintf(message, "invalid parameter list format: \"%.*s\"", (int)(size > 120 ? 120 : size), text);
        return db_fail_state(s->db, "42601", DB_SYNTAX, offset, message);
    }
}

/* ts_headline(config, document, query, options): the headline text. */
static db_status_t headline(db_stmt_t *s, fts_mem_t *m, size_t offset, int config, const db_value_t *document,
                            const fts_node_t *q, const db_value_t *options, db_value_t *out)
{
    hl_build_t b;
    hl_options_t o;
    hl_locations_t locations;
    fts_vector_t v;
    fts_node_t *plain;
    text_out_t text;
    char *result;
    db_status_t status;
    int located;
    memset(&o, 0, sizeof(o));
    o.min_words = 15;
    o.max_words = 35;
    o.shortword = 3;
    if (options) {
        status = hl_options(s, m, offset, options->u.basic.text.data, options->u.basic.text.size, &o);
        if (status != DB_OK) return status;
    }
    if (!o.highlightall) {
        if (o.min_words >= o.max_words)
            return db_fail_state(s->db, "22023", DB_RANGE, offset, "MinWords should be less than MaxWords");
        if (o.min_words <= 0) return db_fail_state(s->db, "22023", DB_RANGE, offset, "MinWords should be positive");
        if (o.shortword < 0) return db_fail_state(s->db, "22023", DB_RANGE, offset, "ShortWord should be >= 0");
        if (o.max_fragments < 0)
            return db_fail_state(s->db, "22023", DB_RANGE, offset, "MaxFragments should be >= 0");
    }
    if (!o.startsel) { o.startsel = "<b>"; o.startsel_size = 3; }
    if (!o.stopsel) { o.stopsel = "</b>"; o.stopsel_size = 4; }
    if (!o.fragdelim) { o.fragdelim = " ... "; o.fragdelim_size = 5; }
    plain = unweighted(m, q);
    if (q && !plain) return db_alloc_error(s->db);
    memset(&b, 0, sizeof(b));
    b.m = m;
    b.config = config;
    b.q = plain;
    tokenize_text(m, document->u.basic.text.data, document->u.basic.text.size, hl_token, &b, 1);
    if (m->failed) return db_alloc_error(s->db);
    memset(&locations, 0, sizeof(locations));
    located = 0;
    if (plain && b.count) {
        if (!hl_vector(m, b.words, 0, b.count - 1, &v)) return db_alloc_error(s->db);
        located = hl_locate(m, &v, plain, &locations);
        if (located < 0) return db_alloc_error(s->db);
    }
    if (!located) memset(&locations, 0, sizeof(locations));
    if (!(o.max_fragments == 0 ? mark_words(m, b.words, (long)b.count, plain, &locations, &o) :
                                 mark_fragments(m, b.words, (long)b.count, plain, &locations, &o)))
        return db_alloc_error(s->db);
    memset(&text, 0, sizeof(text));
    text.m = m;
    hl_write(&text, b.words, b.count, &o);
    if (m->failed) return db_alloc_error(s->db);
    result = (char *)db_text_alloc(s, text.size + 1);
    if (!result) return db_alloc_error(s->db);
    if (text.size) memcpy(result, text.data, text.size);
    result[text.size] = '\0';
    db_value_clear(out);
    out->type = DB_TEXT;
    out->u.basic.text.data = result;
    out->u.basic.text.size = text.size;
    return DB_OK;
}

/* ---- ranking ----------------------------------------------------------- */

static float word_distance(int w)
{
    if (w > 100) return 1e-30f;
    return (float)(1.0 / (1.005 + 0.05 * exp(((float)w) / 1.5 - 2)));
}

typedef struct rank_items {
    const fts_node_t *item[256];
    size_t count;
} rank_items_t;

/* The query's lexemes, one an item whatever its flags: the first in
 * PostgreSQL's stored order, which lists an operator's right operand
 * before its left. */
static void query_items(const fts_node_t *q, rank_items_t *r)
{
    size_t i;
    if (!q) return;
    if (q->kind == Q_LEXEME) {
        for (i = 0; i < r->count; i++)
            if (!compare_lexemes(r->item[i]->text, r->item[i]->size, q->text, q->size)) return;
        if (r->count < 256) r->item[r->count++] = q;
        return;
    }
    if (q->right) query_items(q->right, r);
    query_items(q->left, r);
}

static float pos_weight(const float *w, unsigned short pos)
{
    return w[pos >> 14];
}

static size_t count_length(const fts_vector_t *v)
{
    size_t i, n;
    n = 0;
    for (i = 0; i < v->count; i++) n += v->entries[i].count ? v->entries[i].count : 1;
    return n;
}

/* PostgreSQL's ts_rank: calc_rank_or and calc_rank_and. */
static float rank_or(const float *w, const fts_vector_t *v, rank_items_t *r)
{
    size_t i, e, first, count;
    float res;
    int j, jm, dimt;
    res = 0.0f;
    for (i = 0; i < r->count; i++) {
        find_entries(v, r->item[i], &first, &count);
        for (e = first; e < first + count; e++) {
            const fts_entry_t *entry;
            unsigned short none;
            const unsigned short *post;
            float resj, wjm;
            entry = &v->entries[e];
            none = MAX_POS;
            post = entry->count ? entry->pos : &none;
            dimt = entry->count ? (int)entry->count : 1;
            resj = 0.0f;
            wjm = -1.0f;
            jm = 0;
            for (j = 0; j < dimt; j++) {
                resj = resj + pos_weight(w, post[j]) / (float)((j + 1) * (j + 1));
                if (pos_weight(w, post[j]) > wjm) {
                    wjm = pos_weight(w, post[j]);
                    jm = j;
                }
            }
            res = res + (wjm + resj - wjm / (float)((jm + 1) * (jm + 1))) / 1.64493406685f;
        }
    }
    if (r->count) res = res / (float)r->count;
    return res;
}

static float rank_and(const float *w, const fts_vector_t *v, rank_items_t *r)
{
    const unsigned short *pos[256];
    size_t npos[256], i, k, first, count, e;
    int l, p;
    float res;
    unsigned short none;
    if (r->count < 2) return rank_or(w, v, r);
    none = MAX_POS;
    res = -1.0f;
    for (i = 0; i < r->count; i++) { pos[i] = NULL; npos[i] = 0; }
    for (i = 0; i < r->count; i++) {
        find_entries(v, r->item[i], &first, &count);
        for (e = first; e < first + count; e++) {
            const unsigned short *post;
            size_t dimt;
            if (v->entries[e].count) {
                pos[i] = v->entries[e].pos;
                npos[i] = v->entries[e].count;
            } else {
                pos[i] = &none;
                npos[i] = 1;
            }
            post = pos[i];
            dimt = npos[i];
            for (k = 0; k < i; k++) {
                const unsigned short *ct;
                size_t lenct;
                if (!pos[k]) continue;
                lenct = npos[k];
                ct = pos[k];
                for (l = 0; l < (int)dimt; l++) {
                    for (p = 0; p < (int)lenct; p++) {
                        int dist;
                        dist = (int)(post[l] & 0x3FFF) - (int)(ct[p] & 0x3FFF);
                        if (dist < 0) dist = -dist;
                        if (dist || (dist == 0 && (pos[i] == &none || pos[k] == &none))) {
                            float curw;
                            if (!dist) dist = MAX_POS + 1;
                            curw = (float)sqrt(pos_weight(w, post[l]) * pos_weight(w, ct[p]) * word_distance(dist));
                            res = (res < 0) ? curw : 1.0f - (1.0f - res) * (1.0f - curw);
                        }
                    }
                }
            }
        }
    }
    return res;
}

static int compare_items(const void *a, const void *b)
{
    const fts_node_t *x, *y;
    x = *(const fts_node_t *const *)a;
    y = *(const fts_node_t *const *)b;
    return compare_lexemes(x->text, x->size, y->text, y->size);
}

static float rank(const float *w, const fts_vector_t *v, const fts_node_t *q, long method)
{
    rank_items_t r;
    float res;
    size_t len;
    if (!v->count || !q) return 0.0f;
    r.count = 0;
    query_items(q, &r);
    /* In lexeme order, as PostgreSQL's SortAndUniqItems leaves them. */
    qsort(r.item, r.count, sizeof(r.item[0]), compare_items);
    res = (q->kind == Q_AND || q->kind == Q_PHRASE) ? rank_and(w, v, &r) : rank_or(w, v, &r);
    if (res < 0) res = 1e-20f;
    if ((method & 1) && v->count > 0) res /= (float)(log((double)(count_length(v) + 1)) / log(2.0));
    if (method & 2) {
        len = count_length(v);
        if (len > 0) res /= (float)len;
    }
    if ((method & 8) && v->count > 0) res /= (float)v->count;
    if ((method & 16) && v->count > 0) res /= (float)(log((double)(v->count + 1)) / log(2.0));
    if (method & 32) res /= (res + 1);
    return res;
}

/* ---- MySQL's MATCH ... AGAINST ------------------------------------- */

static const char *const mysql_stop[] = {
    "a", "about", "an", "are", "as", "at", "be", "by", "com", "de", "en", "for", "from", "how", "i", "in", "is",
    "it", "la", "of", "on", "or", "that", "the", "this", "to", "was", "what", "when", "where", "who", "will",
    "with", "und", "www"
};

typedef struct mysql_words {
    fts_mem_t *m;
    occurrence_t *items;
    size_t count, capacity;
    long position;
} mysql_words_t;

static void mysql_token(void *user, const fts_token_t *t)
{
    mysql_words_t *mw;
    char *out;
    size_t n, i;
    mw = (mysql_words_t *)user;
    mw->position++;
    if (mw->m->failed) return;
    out = (char *)fts_alloc(mw->m, 4 * t->size + 8);
    if (!out) return;
    n = lexeme(FTS_SIMPLE, t, out);
    if (n < 3 && t->kind == TOK_WORD) return;
    for (i = 0; i < sizeof(mysql_stop) / sizeof(mysql_stop[0]); i++)
        if (strlen(mysql_stop[i]) == n && !memcmp(mysql_stop[i], out, n)) return;
    if (mw->count == mw->capacity) {
        occurrence_t *bigger;
        mw->capacity = mw->capacity ? 2 * mw->capacity : 64;
        bigger = (occurrence_t *)fts_alloc(mw->m, mw->capacity * sizeof(*bigger));
        if (!bigger) return;
        if (mw->count) memcpy(bigger, mw->items, mw->count * sizeof(*bigger));
        mw->items = bigger;
    }
    mw->items[mw->count].text = out;
    mw->items[mw->count].size = n;
    mw->items[mw->count].pos = (unsigned short)(mw->position > MAX_POS ? MAX_POS : mw->position);
    mw->count++;
}

static int mysql_vector(fts_mem_t *m, const char *s, size_t n, fts_vector_t *v)
{
    mysql_words_t mw;
    memset(&mw, 0, sizeof(mw));
    mw.m = m;
    split_text(s, n, mysql_token, &mw, 0);
    if (m->failed) return 0;
    return vector_of(m, mw.items, mw.count, v);
}

static double term_score(const fts_vector_t *v, const fts_node_t *q)
{
    size_t first, count, i;
    double score;
    find_entries(v, q, &first, &count);
    score = 0.0;
    for (i = first; i < first + count; i++) score += v->entries[i].count ? (double)v->entries[i].count : 1.0;
    return score;
}

/* IN BOOLEAN MODE: +word (required), -word (excluded), word* (prefix),
 * "phrase", (group) and plain words; > < ~ shift a word's share. The
 * score is the matched words' frequencies, 0 when the row fails. */
static double boolean_mode(fts_mem_t *m, const fts_vector_t *v, const char *s, size_t n, size_t *i, int depth,
                           int *failed)
{
    double score, part;
    int required, any_required, optional_hit, has_optional;
    score = 0.0;
    any_required = optional_hit = has_optional = 0;
    *failed = 0;
    while (*i < n) {
        int op, weight, sub_failed;
        while (*i < n && space_char((unsigned char)s[*i])) (*i)++;
        if (*i >= n) break;
        if (s[*i] == ')') {
            if (depth) { (*i)++; break; }
            (*i)++;
            continue;
        }
        op = 0;
        weight = 0;
        while (*i < n && strchr("+-~<>", s[*i])) {
            if (s[*i] == '+' || s[*i] == '-') op = s[*i];
            else if (s[*i] == '~') weight = -1;
            else weight = s[*i] == '>' ? 1 : 0;
            (*i)++;
        }
        part = 0.0;
        sub_failed = 0;
        if (*i < n && s[*i] == '(') {
            (*i)++;
            part = boolean_mode(m, v, s, n, i, depth + 1, &sub_failed);
            if (sub_failed) part = 0.0;
        } else if (*i < n && s[*i] == '"') {
            size_t start;
            fts_node_t *phrase;
            posset_t set;
            (*i)++;
            start = *i;
            while (*i < n && s[*i] != '"') (*i)++;
            phrase = plain_query(m, FTS_SIMPLE, 1, s + start, *i - start);
            if (*i < n) (*i)++;
            if (phrase) {
                int r;
                r = phrase_positions(m, v, phrase, &set);
                if (r == TS_YES || r == TS_MAYBE) part = (double)(set.n ? set.n : 1);
            }
        } else {
            size_t start;
            fts_node_t *word;
            int prefix;
            start = *i;
            while (*i < n && !space_char((unsigned char)s[*i]) && !strchr("()\"", s[*i])) (*i)++;
            prefix = *i > start && s[*i - 1] == '*';
            word = plain_query(m, FTS_SIMPLE, 1, s + start, *i - start - (prefix ? 1 : 0));
            if (word && word->kind == Q_LEXEME) {
                word->prefix = prefix;
                part = term_score(v, word);
            } else if (word) {
                posset_t set;
                {
                    int r;
                    r = phrase_positions(m, v, word, &set);
                    if (r == TS_YES || r == TS_MAYBE) part = (double)(set.n ? set.n : 1);
                }
            } else if (op != '-') continue;
        }
        if (m->failed) return 0.0;
        required = op == '+';
        if (op == '-') {
            if (part > 0) *failed = 1;
            continue;
        }
        if (required) {
            any_required = 1;
            if (part <= 0) *failed = 1;
        } else {
            has_optional = 1;
            if (part > 0) optional_hit = 1;
        }
        score += weight < 0 ? -part * 0.5 : weight > 0 ? part * 1.5 : part;
    }
    if (!any_required && has_optional && !optional_hit) *failed = 1;
    if (!any_required && !has_optional) *failed = 1;
    if (*failed) return 0.0;
    return score > 0 ? score : 1e-6;
}

/* ---- the functions ------------------------------------------------- */

static db_status_t vector_operand(fts_mem_t *m, db_stmt_t *s, int config, const db_value_t *v, fts_vector_t *out)
{
    (void)s;
    if (parse_vector(m, v->u.basic.text.data, v->u.basic.text.size, out, 1)) return DB_OK;
    if (m->failed) return db_alloc_error(m->db);
    if (!document_vector(m, config, v->u.basic.text.data, v->u.basic.text.size, out))
        return db_alloc_error(m->db);
    return DB_OK;
}

/* A query operand: its text form when it is one (every operand a quoted
 * lexeme), else the words to find. */
static db_status_t query_operand(fts_mem_t *m, db_stmt_t *s, int config, const db_value_t *v, fts_node_t **out)
{
    const char *t;
    size_t n, i;
    int ok, form;
    t = v->u.basic.text.data;
    n = v->u.basic.text.size;
    /* The text form quotes every operand. */
    for (i = 0; i < n && space_char((unsigned char)t[i]); i++) {}
    form = i < n && (t[i] == '\'' || t[i] == '!' || t[i] == '(');
    if (form) {
        *out = parse_query(m, s->db, config, 2, t, n, &ok);
        if (ok) return DB_OK;
    }
    if (m->failed) return db_alloc_error(s->db);
    *out = plain_query(m, config, 0, t, n);
    return m->failed ? db_alloc_error(s->db) : DB_OK;
}

/* A REAL result as PostgreSQL shows it: the shortest decimal that reads
 * back as the same single-precision value. */
static double shortest_float(float f)
{
    char buf[32];
    int digits;
    double x;
    for (digits = 1; digits <= 9; digits++) {
        sprintf(buf, "%.*g", digits, (double)f);
        x = strtod(buf, NULL);
        if ((float)x == f) return x;
    }
    return (double)f;
}

static db_status_t double_result(db_value_t *out, double x)
{
    db_value_clear(out);
    out->type = DB_DOUBLE;
    out->u.real = x;
    return DB_OK;
}

static db_status_t bm25(db_stmt_t *s, fts_mem_t *m, const db_instruction_t *ins, const db_value_t *args,
                        db_value_t *out);

/* RRF (k, rank, ...): the sum of 1 / (k + rank) over the ranks that are
 * not NULL (a list the row is missing from), NULL when none is. */
static db_status_t reciprocal_rank(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args,
                                   db_value_t *out)
{
    double k, sum, r;
    size_t i;
    int any;
    if (args[0].type == DB_NULL) return DB_OK;
    k = db_to_double(&args[0]);
    if (k < 0) return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, "RRF's k must not be negative");
    sum = 0;
    any = 0;
    for (i = 1; i < ins->index; i++) {
        if (args[i].type == DB_NULL) continue;
        r = db_to_double(&args[i]);
        if (r < 1) return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, "a rank counts from 1");
        sum += 1.0 / (k + r);
        any = 1;
    }
    if (!any) return DB_OK;
    return db_double_value(s->db, sum, ins->offset, out);
}

/* args: OP_TO_TSVECTOR ([config,] text), OP_TO_TSQUERY, OP_PLAINTO_TSQUERY,
 * OP_PHRASETO_TSQUERY, OP_WEBSEARCH_TO_TSQUERY ([config,] text),
 * OP_TS_MATCH (vector, query), OP_TS_RANK ([weights,] vector, query
 * [, normalization]), OP_SETWEIGHT (vector, weight), OP_STRIP (vector),
 * OP_TSVECTOR_IN and OP_TSQUERY_IN (text), OP_TS_HEADLINE ([config,]
 * document, query [, options]), OP_MATCH_AGAINST (mode, query, column...). */
db_status_t db_fts_function(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, db_value_t *out)
{
    fts_mem_t m;
    db_status_t status;
    fts_vector_t v;
    fts_node_t *q;
    size_t i, n;
    int config, ok;
    db_op_t op;
    op = ins->op;
    n = ins->index;
    db_value_clear(out);
    if (op == OP_RRF) return reciprocal_rank(s, ins, args, out);
    for (i = 0; i < n; i++) if (args[i].type == DB_NULL) return DB_OK;
    m.db = s->db;
    m.blocks = NULL;
    m.failed = 0;
    config = FTS_ENGLISH;
    status = DB_OK;
    q = NULL;
    switch (op) {
    case OP_TO_TSVECTOR:
        if (n == 2 && !config_named(s->db, &args[0], &config)) { status = s->db->error.code; break; }
        if (!document_vector(&m, config, args[n - 1].u.basic.text.data, args[n - 1].u.basic.text.size, &v)) {
            status = db_alloc_error(s->db);
            break;
        }
        status = vector_text(s, &v, out);
        break;
    case OP_TSVECTOR_IN:
        if (!parse_vector(&m, args[0].u.basic.text.data, args[0].u.basic.text.size, &v, 0)) {
            status = m.failed ? db_alloc_error(s->db) :
                     db_fail_state(s->db, "42601", DB_SYNTAX, ins->offset, "syntax error in tsvector");
            break;
        }
        status = vector_text(s, &v, out);
        break;
    case OP_TO_TSQUERY: case OP_TSQUERY_IN: case OP_PLAINTO_TSQUERY: case OP_PHRASETO_TSQUERY:
    case OP_WEBSEARCH_TO_TSQUERY:
        if (n == 2 && !config_named(s->db, &args[0], &config)) { status = s->db->error.code; break; }
        if (op == OP_TO_TSQUERY || op == OP_TSQUERY_IN) {
            q = parse_query(&m, s->db, config, op == OP_TSQUERY_IN, args[n - 1].u.basic.text.data,
                            args[n - 1].u.basic.text.size, &ok);
            if (!ok) {
                status = m.failed ? db_alloc_error(s->db) : s->db->error.code;
                if (status != DB_NOMEM) s->db->error.offset = ins->offset;
                break;
            }
        } else if (op == OP_WEBSEARCH_TO_TSQUERY) {
            q = websearch_query(&m, s->db, config, args[n - 1].u.basic.text.data, args[n - 1].u.basic.text.size,
                                &ok);
            if (!ok) {
                status = m.failed ? db_alloc_error(s->db) : s->db->error.code;
                if (status != DB_NOMEM) s->db->error.offset = ins->offset;
                break;
            }
        } else q = plain_query(&m, config, op == OP_PHRASETO_TSQUERY, args[n - 1].u.basic.text.data,
                             args[n - 1].u.basic.text.size);
        if (m.failed) { status = db_alloc_error(s->db); break; }
        status = query_text(s, &m, q, out);
        break;
    case OP_TS_MATCH:
        status = vector_operand(&m, s, config, &args[0], &v);
        if (status == DB_OK) status = query_operand(&m, s, config, &args[1], &q);
        if (status != DB_OK) break;
        out->type = DB_BOOLEAN;
        out->u.basic.integer = q ? matches(&m, &v, q) : 0;
        if (m.failed) status = db_alloc_error(s->db);
        break;
    case OP_TS_RANK_BM25:
        status = bm25(s, &m, ins, args, out);
        break;
    case OP_TS_RANK: {
        float weights[4];
        size_t first;
        long method;
        weights[0] = 0.1f; weights[1] = 0.2f; weights[2] = 0.4f; weights[3] = 1.0f;
        first = 0;
        method = 0;
        if (db_is_collection(args[0].type)) {
            db_value_t *elements;
            size_t count, k;
            status = db_collection_unpack(s->db, &args[0], &elements, &count);
            if (status != DB_OK) break;
            if (count < 4) {
                db_free(s->db, elements);
                status = db_fail_state(s->db, "22023", DB_RANGE, ins->offset, "the weights array is too short");
                break;
            }
            for (k = 0; k < 4; k++) {
                double x;
                if (elements[k].type == DB_NULL) {
                    db_free(s->db, elements);
                    elements = NULL;
                    status = db_fail_state(s->db, "22004", DB_RANGE, ins->offset, "the weights array may not contain nulls");
                    break;
                }
                x = elements[k].type == DB_DOUBLE ? elements[k].u.real : elements[k].type == DB_INTEGER ?
                    (double)elements[k].u.basic.integer : db_to_double(&elements[k]);
                if (x > 1.0) {
                    db_free(s->db, elements);
                    elements = NULL;
                    status = db_fail_state(s->db, "22023", DB_RANGE, ins->offset, "a weight is out of range");
                    break;
                }
                weights[k] = x >= 0 ? (float)x : weights[k];
            }
            if (status != DB_OK) break;
            db_free(s->db, elements);
            first = 1;
        }
        if (n > first + 2) method = args[first + 2].u.basic.integer;
        status = vector_operand(&m, s, config, &args[first], &v);
        if (status == DB_OK) status = query_operand(&m, s, config, &args[first + 1], &q);
        if (status != DB_OK) break;
        status = double_result(out, shortest_float(rank(weights, &v, q, method)));
        break;
    }
    case OP_SETWEIGHT: case OP_STRIP: {
        int weight;
        status = vector_operand(&m, s, config, &args[0], &v);
        if (status != DB_OK) break;
        weight = -1;
        if (op == OP_SETWEIGHT) {
            int c;
            c = args[1].u.basic.text.size == 1 ? args[1].u.basic.text.data[0] | 32 : 0;
            if (c < 'a' || c > 'd') {
                status = db_fail_state(s->db, "22023", DB_RANGE, ins->offset, "unrecognized weight");
                break;
            }
            weight = 'd' - c;
        }
        for (i = 0; i < v.count; i++) {
            size_t k;
            if (op == OP_STRIP) v.entries[i].count = 0;
            else for (k = 0; k < v.entries[i].count; k++)
                v.entries[i].pos[k] = (unsigned short)((v.entries[i].pos[k] & 0x3FFF) | (weight << 14));
        }
        status = vector_text(s, &v, out);
        break;
    }
    case OP_MATCH_AGAINST: {
        /* args[0] the mode (0 natural, 1 boolean), args[1] the query,
         * then the columns, read as one text. */
        char *joined;
        size_t total, at;
        double score;
        total = 0;
        for (i = 2; i < n; i++) if (args[i].type == DB_TEXT) total += args[i].u.basic.text.size + 1;
        joined = (char *)fts_alloc(&m, total + 1);
        if (!joined) { status = db_alloc_error(s->db); break; }
        for (i = 2, at = 0; i < n; i++) {
            if (args[i].type != DB_TEXT) continue;
            memcpy(joined + at, args[i].u.basic.text.data, args[i].u.basic.text.size);
            at += args[i].u.basic.text.size;
            joined[at++] = ' ';
        }
        if (!mysql_vector(&m, joined, at, &v)) { status = db_alloc_error(s->db); break; }
        if (args[0].u.basic.integer == 1) {
            size_t pos;
            int failed;
            pos = 0;
            score = boolean_mode(&m, &v, args[1].u.basic.text.data, args[1].u.basic.text.size, &pos, 0, &failed);
        } else {
            fts_vector_t words;
            score = 0.0;
            if (!mysql_vector(&m, args[1].u.basic.text.data, args[1].u.basic.text.size, &words)) {
                status = db_alloc_error(s->db);
                break;
            }
            for (i = 0; i < words.count; i++) {
                fts_node_t word;
                memset(&word, 0, sizeof(word));
                word.text = words.entries[i].text;
                word.size = words.entries[i].size;
                score += term_score(&v, &word);
            }
        }
        if (m.failed) { status = db_alloc_error(s->db); break; }
        status = double_result(out, score);
        break;
    }
    case OP_TS_HEADLINE: {
        size_t doc;
        /* (document, query), (config, document, query), (document,
         * query, options), (config, document, query, options): three
         * arguments take a configuration when the first names one. */
        doc = n == 4 || (n == 3 && config_known(&args[0])) ? 1 : 0;
        if (doc && !config_named(s->db, &args[0], &config)) { status = s->db->error.code; break; }
        status = query_operand(&m, s, config, &args[doc + 1], &q);
        if (status == DB_OK)
            status = headline(s, &m, ins->offset, config, &args[doc], q, doc + 2 < n ? &args[doc + 2] : NULL, out);
        break;
    }
    default:
        status = db_fail(s->db, DB_ERROR, ins->offset, "unknown text search function");
    }
    if (status == DB_OK && m.failed) status = db_alloc_error(s->db);
    fts_release(&m);
    return status;
}

/* Argument and result types. */
db_status_t db_fts_type(db_stmt_t *s, const db_instruction_t *ins, const db_value_t *args, int *out)
{
    size_t i, n;
    int t;
    n = ins->index;
    for (i = 0; i < n; i++) {
        t = (int)args[i].u.basic.integer;
        if (t == DB_NULL || t == DB_UNKNOWN) continue;
        if (ins->op == OP_TS_RANK && i == 0 && db_is_array(t)) continue;
        if (ins->op == OP_TS_RANK && i == n - 1 && n >= 3 && t == DB_INTEGER &&
            !db_is_array((int)args[0].u.basic.integer)) continue;
        if (ins->op == OP_TS_RANK && i == 3 && t == DB_INTEGER) continue;
        if (ins->op == OP_MATCH_AGAINST && i == 0) continue;
        if (ins->op == OP_MATCH_AGAINST && i >= 2) continue;
        if ((ins->op == OP_RRF || (ins->op == OP_TS_RANK_BM25 && i >= 2)) && db_is_numeric(t)) continue;
        if (ins->op == OP_RRF) return db_fail(s->db, DB_TYPE, ins->offset, "RRF takes numbers: k, then ranks");
        if (t != DB_TEXT) return db_fail(s->db, DB_TYPE, ins->offset, "text search operands are character strings");
    }
    *out = ins->op == OP_TS_MATCH ? DB_BOOLEAN : ins->op == OP_TS_RANK || ins->op == OP_MATCH_AGAINST ||
           ins->op == OP_TS_RANK_BM25 || ins->op == OP_RRF ? DB_DOUBLE : DB_TEXT;
    return DB_OK;
}

/* ---- text indexes --------------------------------------------------------
 * CREATE INDEX i ON t USING GIN (to_tsvector('english', body)) keeps each
 * row's tsvector, as text, in the hidden column of the expression
 * (exprindex.c). Once a query reads that column with @@, the index also
 * keeps an inverted index over those tsvectors (DSA's ds_inverted_index_t,
 * its dictionary ordered for prefix queries): a document per row version,
 * its terms the row's lexemes. Writes note their slots, as they do for the
 * ordered view, and the next query folds them in: a written row's
 * document is removed and its tsvector now added under the next document
 * id, so ids keep increasing as the inverted index requires. Built in
 * INTEGER primary key order, documents stay in key order while rows come
 * in ascending keys, and a row limit in key order takes the first ones.
 *
 * A query's lexemes name the candidate rows: AND intersects, OR unites,
 * NOT complements, a phrase intersects its positive sides. Those sets are
 * exactly the matches while lexemes, prefixes, AND, OR and NOT make the
 * query. Otherwise (phrases, weights) each candidate is judged from a
 * forward index, built when first wanted: by document, its lexemes (term
 * ids of the inverted index, in lexeme order) with their positions and
 * weights, which is the row's tsvector; matches() runs on it as on the
 * row, a phrase of lexemes one position apart checked directly. Documents
 * of deleted rows stay until enough gather for a rebuild. */

typedef struct text_doc {
    size_t first, count;           /* Its lexemes in fwd_terms. */
} text_doc_t;

typedef struct text_term {
    unsigned int term, first;      /* The term id; its positions in fwd_pos. */
    unsigned int count;
} text_term_t;

struct db_index_text {
    db_t *db;
    ds_inverted_index_t inv;       /* Documents and their lexemes. */
    ds_vec_t doc_slot;             /* size_t by document: the slot it was added for. */
    ds_vec_t slot_doc;             /* size_t by slot: its current document, DB_NONE for none. */
    ds_vec_t pending;              /* size_t: slots written since the last query. */
    ds_vec_t tokens;               /* ds_invidx_term_t: scratch for one document. */
    int has_fwd;                   /* The forward index, once wanted: */
    ds_vec_t fwd_doc;              /* text_doc_t by document, */
    ds_vec_t fwd_terms;            /* text_term_t, */
    ds_vec_t fwd_pos;              /* unsigned short: position | weight << 14. */
    size_t next_doc;
    unsigned long version;
    int broken;                    /* A value that is no tsvector: the index cannot answer. */
    /* Documents added in ascending INTEGER primary key so far. */
    int key_ordered, has_last;
    db_key_t last_key;
    db_row_holder_t held;          /* An evicted row read for a document (evict.c). */
};

#define TEXT_PENDING_FLOOR 4096
#define TEXT_DEPTH 64
#define TEXT_LEAVES 64

static void text_drop_forward(struct db_index_text *x)
{
    if (!x->has_fwd) return;
    ds_vec_destroy(&x->fwd_doc);
    ds_vec_destroy(&x->fwd_terms);
    ds_vec_destroy(&x->fwd_pos);
    x->has_fwd = 0;
}

void db_text_drop(db_index_t *ix)
{
    struct db_index_text *x;
    x = ix->text;
    if (!x) return;
    ix->text = NULL;
    db_row_holder_release(x->db, &x->held);
    ds_invidx_destroy(&x->inv);
    text_drop_forward(x);
    ds_vec_destroy(&x->doc_slot);
    ds_vec_destroy(&x->slot_doc);
    ds_vec_destroy(&x->pending);
    ds_vec_destroy(&x->tokens);
    db_free(x->db, x);
}

void db_text_note(db_index_t *ix, size_t slot)
{
    struct db_index_text *x;
    x = ix->text;
    if (!x) return;
    /* Past many writes a rebuild costs less than folding them in. */
    if (ds_vec_size(&x->pending) >= TEXT_PENDING_FLOOR &&
        ds_vec_size(&x->pending) >= ds_invidx_documents(&x->inv) / 2) {
        db_text_drop(ix);
        return;
    }
    if (ds_vec_push(&x->pending, &slot) != DS_OK) db_text_drop(ix);
}

/* The document's record in the forward index (its lexemes already in the
 * inverted index); 0 when memory runs out or ids outgrow their fields. */
static int text_forward(struct db_index_text *x, size_t doc, const fts_vector_t *v)
{
    text_doc_t d;
    text_term_t t;
    size_t i, term;
    d.first = ds_vec_size(&x->fwd_terms);
    d.count = v->count;
    while (ds_vec_size(&x->fwd_doc) < doc) {
        text_doc_t none;
        none.first = d.first;
        none.count = 0;
        if (ds_vec_push(&x->fwd_doc, &none) != DS_OK) return 0;
    }
    for (i = 0; i < v->count; i++) {
        term = ds_invidx_term_id(&x->inv, v->entries[i].text, v->entries[i].size);
        if (term == DS_INVIDX_NONE || term > UINT_MAX || ds_vec_size(&x->fwd_pos) > UINT_MAX - v->entries[i].count)
            return 0;
        t.term = (unsigned int)term;
        t.first = (unsigned int)ds_vec_size(&x->fwd_pos);
        t.count = (unsigned int)v->entries[i].count;
        if (ds_vec_push(&x->fwd_terms, &t) != DS_OK ||
            (v->entries[i].count && ds_vec_append(&x->fwd_pos, v->entries[i].pos, v->entries[i].count) != DS_OK))
            return 0;
    }
    return ds_vec_push(&x->fwd_doc, &d) == DS_OK;
}

/* The row at slot as a new document; 0 when memory runs out. */
static int text_add(struct db_index_text *x, const db_table_t *t, const db_index_t *ix, size_t slot)
{
    const db_value_t *row, *v;
    ds_invidx_term_t term;
    fts_mem_t m;
    fts_vector_t vector;
    size_t i, none, doc;
    int ok;
    row = slot < ds_vec_size((ds_vec_t *)&t->rows) ?
          db_row_peek(x->db, (db_table_t *)t, db_slot((db_table_t *)t, slot), &x->held) : NULL;
    if (!row) return 1;
    v = &row[ix->columns[0]];
    if (v->type == DB_NULL) return 1;
    if (v->type != DB_TEXT) {
        x->broken = 1;
        return 1;
    }
    m.db = x->db;
    m.blocks = NULL;
    m.failed = 0;
    if (!parse_vector(&m, v->u.basic.text.data, v->u.basic.text.size, &vector, 1)) {
        ok = !m.failed;
        if (ok) x->broken = 1;
        fts_release(&m);
        return ok;
    }
    ds_vec_clear(&x->tokens);
    ok = 1;
    for (i = 0; ok && i < vector.count; i++) {
        /* A lexeme once for each position (once when stripped): its
         * frequency and the document's length are BM25's. */
        size_t times;
        term.text = vector.entries[i].text;
        term.length = vector.entries[i].size;
        for (times = vector.entries[i].count ? vector.entries[i].count : 1; ok && times; times--)
            ok = ds_vec_push(&x->tokens, &term) == DS_OK;
    }
    doc = x->next_doc;
    ok = ok && ds_invidx_add(&x->inv, doc, (const ds_invidx_term_t *)ds_vec_data(&x->tokens),
                             ds_vec_size(&x->tokens)) == DS_OK;
    if (ok && x->has_fwd && !text_forward(x, doc, &vector)) text_drop_forward(x);
    fts_release(&m);
    if (!ok || ds_vec_push(&x->doc_slot, &slot) != DS_OK) return 0;
    x->next_doc++;
    if (x->key_ordered) {
        db_key_t key;
        if (!db_primary_key(&row[t->primary], &key) || (x->has_last && db_key_compare(&key, &x->last_key) <= 0))
            x->key_ordered = 0;
        x->last_key = key;
        x->has_last = 1;
    }
    none = DB_NONE;
    if (ds_vec_size(&x->slot_doc) <= slot && ds_vec_resize(&x->slot_doc, slot + 1, &none) != DS_OK) return 0;
    *(size_t *)ds_vec_at(&x->slot_doc, slot) = doc;
    return 1;
}

typedef struct text_key {
    db_key_t key;
    size_t slot;
} text_key_t;

static int compare_text_keys(const void *a, const void *b)
{
    return db_key_compare(&((const text_key_t *)a)->key, &((const text_key_t *)b)->key);
}

static db_status_t text_build(db_t *db, const db_table_t *t, db_index_t *ix)
{
    struct db_index_text *x;
    ds_invidx_options_t options;
    text_key_t *keys;
    const db_value_t *row;
    size_t i, n, rows;
    x = (struct db_index_text *)db_calloc(db, 1, sizeof(*x));
    if (!x) return db_alloc_error(db);
    memset(&options, 0, sizeof(options));
    options.mode = DS_INVIDX_DOCUMENT;
    options.dictionary = ds_invidx_dict_sorted();
    if (ds_invidx_init_opts(&x->inv, &options, &db->context) != DS_OK) {
        db_free(db, x);
        return db_alloc_error(db);
    }
    x->db = db;
    x->version = t->version;
    ds_vec_init(&x->doc_slot, sizeof(size_t), &db->context);
    ds_vec_init(&x->slot_doc, sizeof(size_t), &db->context);
    ds_vec_init(&x->pending, sizeof(size_t), &db->context);
    ds_vec_init(&x->tokens, sizeof(ds_invidx_term_t), &db->context);
    ix->text = x;
    rows = ds_vec_size((ds_vec_t *)&t->rows);
    /* In INTEGER primary key order when there is one. */
    keys = NULL;
    n = 0;
    if (t->primary != DB_NONE && rows) {
        keys = (text_key_t *)db_alloc(db, rows * sizeof(*keys));
        for (i = 0; keys && i < rows; i++) {
            row = db_row_peek(db, (db_table_t *)t, db_slot((db_table_t *)t, i), &x->held);
            if (!row) continue;
            if (!db_primary_key(&row[t->primary], &keys[n].key)) break;
            keys[n++].slot = i;
        }
        if (keys && i == rows) {
            qsort(keys, n, sizeof(*keys), compare_text_keys);
            x->key_ordered = 1;
        } else {
            db_free(db, keys);
            keys = NULL;
            db_clear_error(db);
        }
    }
    for (i = 0; i < (keys ? n : rows) && !x->broken; i++)
        if (!text_add(x, t, ix, keys ? keys[i].slot : i)) break;
    db_row_holder_release(db, &x->held);
    db_free(db, keys);
    if (i < (keys ? n : rows) && !x->broken) {
        db_text_drop(ix);
        return db_alloc_error(db);
    }
    if (x->broken) {
        /* A value that is no tsvector: keep the verdict alone, an empty
         * index, until a write (db_text_note) asks for another look; with
         * no memory for it, the next search looks again. */
        db_text_drop(ix);
        x = (struct db_index_text *)db_calloc(db, 1, sizeof(*x));
        if (!x) {
            db_clear_error(db);
            return DB_OK;
        }
        if (ds_invidx_init_opts(&x->inv, &options, &db->context) != DS_OK) {
            db_free(db, x);
            return DB_OK;
        }
        x->db = db;
        x->version = t->version;
        x->broken = 1;
        ds_vec_init(&x->doc_slot, sizeof(size_t), &db->context);
        ds_vec_init(&x->slot_doc, sizeof(size_t), &db->context);
        ds_vec_init(&x->pending, sizeof(size_t), &db->context);
        ds_vec_init(&x->tokens, sizeof(ds_invidx_term_t), &db->context);
        ix->text = x;
    }
    return DB_OK;
}

static int compare_slots_text(const void *a, const void *b)
{
    size_t x, y;
    x = *(const size_t *)a;
    y = *(const size_t *)b;
    return (x > y) - (x < y);
}

/* Current for a query: built, or the noted writes folded in. */
static db_status_t text_ready(db_t *db, const db_table_t *t, db_index_t *ix)
{
    struct db_index_text *x;
    size_t i, live, *slots, *doc;
    x = ix->text;
    live = ds_vec_size((ds_vec_t *)&t->rows) - t->holes;
    if (x && x->broken) {
        if (!ds_vec_size(&x->pending) && x->version == t->version) return DB_OK;
        db_text_drop(ix);
        x = NULL;
    }
    if (x && (x->version != t->version || ds_invidx_documents(&x->inv) > live + live / 2 + TEXT_PENDING_FLOOR ||
              ds_invidx_deleted(&x->inv) > ds_invidx_documents(&x->inv) + TEXT_PENDING_FLOOR)) {
        db_text_drop(ix);
        x = NULL;
    }
    if (!x) return text_build(db, t, ix);
    if (!ds_vec_size(&x->pending)) return DB_OK;
    slots = (size_t *)ds_vec_data(&x->pending);
    qsort(slots, ds_vec_size(&x->pending), sizeof(size_t), compare_slots_text);
    for (i = 0; i < ds_vec_size(&x->pending) && !x->broken; i++) {
        if (i && slots[i] == slots[i - 1]) continue;
        if (slots[i] < ds_vec_size(&x->slot_doc)) {
            doc = (size_t *)ds_vec_at(&x->slot_doc, slots[i]);
            if (*doc != DB_NONE) ds_invidx_remove(&x->inv, *doc);
            *doc = DB_NONE;
        }
        if (!text_add(x, t, ix, slots[i])) {
            db_text_drop(ix);
            return db_alloc_error(db);
        }
    }
    ds_vec_clear(&x->pending);
    return DB_OK;
}

/* The forward index of the live documents, from their rows, when a query
 * first wants positions. */
static int text_forwards(struct db_index_text *x, const db_table_t *t, const db_index_t *ix)
{
    const db_value_t *v;
    fts_mem_t m;
    fts_vector_t vector;
    size_t doc;
    int ok;
    if (x->has_fwd) return 1;
    ds_vec_init(&x->fwd_doc, sizeof(text_doc_t), &x->db->context);
    ds_vec_init(&x->fwd_terms, sizeof(text_term_t), &x->db->context);
    ds_vec_init(&x->fwd_pos, sizeof(unsigned short), &x->db->context);
    x->has_fwd = 1;
    for (doc = 0; doc < x->next_doc; doc++) {
        const db_value_t *row;
        size_t slot;
        if (!ds_invidx_contains(&x->inv, doc)) continue;
        /* A live document's row holds the tsvector it was added from. */
        slot = *(size_t *)ds_vec_at(&x->doc_slot, doc);
        row = slot < ds_vec_size((ds_vec_t *)&t->rows) ?
              db_row_peek(x->db, (db_table_t *)t, db_slot((db_table_t *)t, slot), &x->held) : NULL;
        if (!row || row[ix->columns[0]].type != DB_TEXT) {
            text_drop_forward(x);
            return 0;
        }
        v = &row[ix->columns[0]];
        m.db = x->db;
        m.blocks = NULL;
        m.failed = 0;
        ok = parse_vector(&m, v->u.basic.text.data, v->u.basic.text.size, &vector, 1) &&
             text_forward(x, doc, &vector);
        fts_release(&m);
        if (!ok) {
            text_drop_forward(x);
            return 0;
        }
    }
    return 1;
}

/* A query's candidate documents: ids ascending, or (neg) every document
 * but those; all when it may match documents the index cannot name.
 * exact: the candidates are just the matches. */
typedef struct text_set {
    size_t *ids;
    size_t count;
    int all, neg, exact;
} text_set_t;

static int text_lexeme(fts_mem_t *m, const ds_inverted_index_t *inv, const fts_node_t *q, text_set_t *out)
{
    ds_invidx_cursor_t c;
    size_t df;
    out->exact = !q->weights;
    if (q->prefix) {
        ds_invidx_result_t r;
        if (ds_invidx_prefix(inv, q->text, q->size, &r, NULL) != DS_OK) {
            m->failed = 1;
            return 0;
        }
        out->ids = (size_t *)fts_alloc(m, (r.count ? r.count : 1) * sizeof(size_t));
        if (out->ids && r.count) memcpy(out->ids, r.docs, r.count * sizeof(size_t));
        out->count = r.count;
        ds_invidx_result_free(inv, &r);
        return out->ids != NULL;
    }
    /* Removed documents still count in df: room enough. */
    df = ds_invidx_document_frequency(inv, q->text, q->size);
    out->ids = (size_t *)fts_alloc(m, (df ? df : 1) * sizeof(size_t));
    if (!out->ids) return 0;
    ds_invidx_cursor_open(inv, q->text, q->size, &c);
    while (out->count < df && ds_invidx_cursor_next(&c)) out->ids[out->count++] = c.doc;
    return 1;
}

/* a and b merged: kind 0 both, 1 either, 2 a but not b. */
static int text_merge(fts_mem_t *m, const text_set_t *a, const text_set_t *b, int kind, text_set_t *out)
{
    size_t i, j, room;
    room = kind == 1 ? a->count + b->count : kind == 0 && b->count < a->count ? b->count : a->count;
    out->ids = (size_t *)fts_alloc(m, (room ? room : 1) * sizeof(size_t));
    if (!out->ids) return 0;
    out->count = 0;
    for (i = j = 0; i < a->count || (kind == 1 && j < b->count);) {
        if (j == b->count || (i < a->count && a->ids[i] < b->ids[j])) {
            if (kind != 0) out->ids[out->count++] = a->ids[i];
            i++;
        } else if (i == a->count || b->ids[j] < a->ids[i]) {
            if (kind == 1) out->ids[out->count++] = b->ids[j];
            j++;
        } else {
            if (kind != 2) out->ids[out->count++] = a->ids[i];
            i++;
            j++;
        }
    }
    return 1;
}

static int text_set(fts_mem_t *m, const ds_inverted_index_t *inv, const fts_node_t *q, text_set_t *out, size_t depth)
{
    text_set_t a, b;
    int exact;
    memset(out, 0, sizeof(*out));
    if (depth > TEXT_DEPTH) {
        out->all = 1;
        return 1;
    }
    switch (q->kind) {
    case Q_LEXEME:
        return text_lexeme(m, inv, q, out);
    case Q_NOT:
        if (!text_set(m, inv, q->left, &a, depth + 1)) return 0;
        /* A superset's complement is no superset of the complement. */
        if (a.all || !a.exact) {
            out->all = 1;
            return 1;
        }
        *out = a;
        out->neg = !a.neg;
        return 1;
    case Q_AND: case Q_PHRASE: case Q_OR:
        if (!text_set(m, inv, q->left, &a, depth + 1) || !text_set(m, inv, q->right, &b, depth + 1)) return 0;
        exact = a.exact && b.exact;
        if (q->kind == Q_PHRASE) {
            /* Both sides at some positions: their documents, a negated
             * side's left out (it can hold at a position elsewhere). */
            if (a.neg) a.all = 1;
            if (b.neg) b.all = 1;
            exact = 0;
        }
        if (q->kind == Q_OR) {
            if (a.all || b.all) out->all = 1;
            else if (!a.neg && !b.neg) {
                if (!text_merge(m, &a, &b, 1, out)) return 0;
                out->exact = exact;
            } else if (a.neg && b.neg) {
                if (!text_merge(m, &a, &b, 0, out)) return 0;
                out->neg = 1;
                out->exact = exact;
            } else {
                if (!text_merge(m, a.neg ? &a : &b, a.neg ? &b : &a, 2, out)) return 0;
                out->neg = 1;
                out->exact = exact;
            }
            return 1;
        }
        /* AND, or the documents of a phrase. */
        if (a.all && b.all) out->all = 1;
        else if (a.all || b.all) {
            *out = a.all ? b : a;
            out->exact = 0;
        } else if (!a.neg && !b.neg) {
            if (!text_merge(m, &a, &b, 0, out)) return 0;
            out->exact = exact;
        } else if (a.neg && b.neg) {
            if (!text_merge(m, &a, &b, 1, out)) return 0;
            out->neg = 1;
            out->exact = exact;
        } else {
            if (!text_merge(m, a.neg ? &b : &a, a.neg ? &a : &b, 2, out)) return 0;
            out->exact = exact;
        }
        return 1;
    default:
        /* Anything else: every document. */
        out->all = 1;
        return 1;
    }
}

/* A phrase of plain lexemes one position apart (a <-> b <-> c), in
 * order into chain: 0 for any other query. */
static int text_chain(const fts_node_t *q, const fts_node_t **chain, size_t *count, size_t depth)
{
    if (!q || depth > TEXT_DEPTH) return 0;
    if (q->kind == Q_LEXEME) {
        if (q->prefix || q->weights || *count == TEXT_LEAVES) return 0;
        chain[(*count)++] = q;
        return 1;
    }
    return q->kind == Q_PHRASE && q->distance == 1 && text_chain(q->left, chain, count, depth + 1) &&
           text_chain(q->right, chain, count, depth + 1);
}

/* A document's lexemes from the forward index, as entries of a vector in
 * lexeme order (entries room for all of them). */
static void text_vector(const struct db_index_text *x, size_t doc, fts_entry_t *entries, fts_vector_t *v)
{
    const text_doc_t *d;
    const text_term_t *t;
    const void *text;
    size_t i, size;
    d = (const text_doc_t *)ds_vec_at((ds_vec_t *)&x->fwd_doc, doc);
    t = (const text_term_t *)ds_vec_data((ds_vec_t *)&x->fwd_terms) + d->first;
    v->entries = entries;
    v->count = d->count;
    for (i = 0; i < d->count; i++) {
        ds_invidx_term_text(&x->inv, t[i].term, &text, &size);
        entries[i].text = (const char *)text;
        entries[i].size = size;
        entries[i].pos = (unsigned short *)ds_vec_data((ds_vec_t *)&x->fwd_pos) + t[i].first;
        entries[i].count = t[i].count;
    }
}

/* Whether the chain's lexemes stand at consecutive positions in the
 * document d: terms are the chain's term ids; all_terms and pos the
 * forward index's arrays. */
static int text_consecutive(const text_doc_t *d, const text_term_t *all_terms, const unsigned short *pos,
                            const size_t *terms, size_t count)
{
    const text_term_t *t, *found[TEXT_LEAVES];
    size_t i, k, j, p;
    t = all_terms + d->first;
    for (i = 0; i < count; i++) {
        found[i] = NULL;
        for (k = 0; k < d->count; k++)
            if (t[k].term == terms[i]) {
                found[i] = &t[k];
                break;
            }
        if (!found[i]) return 0;
    }
    /* Without positions a phrase is as AND: maybe, which matches. */
    for (i = 0; i < count; i++)
        if (!found[i]->count) return 1;
    for (j = 0; j < found[0]->count; j++) {
        p = pos[found[0]->first + j] & 0x3FFF;
        for (i = 1; i < count; i++) {
            const unsigned short *ps;
            size_t lo, hi, mid, want;
            ps = pos + found[i]->first;
            want = p + i;
            lo = 0;
            hi = found[i]->count;
            while (lo < hi) {
                mid = (lo + hi) / 2;
                if ((size_t)(ps[mid] & 0x3FFF) < want) lo = mid + 1;
                else hi = mid;
            }
            if (lo == found[i]->count || (size_t)(ps[lo] & 0x3FFF) != want) break;
        }
        if (i == count) return 1;
    }
    return 0;
}

/* Room in s->index_slots for n slots. */
static int text_room(db_stmt_t *s, size_t n)
{
    size_t *bigger;
    bigger = (size_t *)db_alloc(s->db, (n ? n : 1) * sizeof(size_t));
    if (!bigger) {
        db_clear_error(s->db);
        return 0;
    }
    db_free(s->db, s->index_slots);
    s->index_slots = bigger;
    s->index_capacity = n ? n : 1;
    return 1;
}

/* The query's lexemes that count for BM25: those a document is searched
 * for, not those under NOT; each once. */
static size_t bm25_terms(const fts_node_t *q, const fts_node_t **out, size_t n, size_t room, int negated)
{
    size_t i;
    if (!q || n >= room) return n;
    if (q->kind == Q_NOT) return bm25_terms(q->left, out, n, room, !negated);
    if (q->kind != Q_LEXEME) {
        n = bm25_terms(q->left, out, n, room, negated);
        return bm25_terms(q->right, out, n, room, negated);
    }
    if (negated) return n;
    for (i = 0; i < n; i++)
        if (out[i]->size == q->size && !memcmp(out[i]->text, q->text, q->size)) return n;
    out[n++] = q;
    return n;
}

/* TS_RANK_BM25 (vector, query [, k1 [, b]]): Okapi BM25 of the row's
 * tsvector for the query's lexemes, with the collection's statistics read
 * from the text index plan.c bound: its documents, their average length
 * and each lexeme's document frequency (deleted documents compacted out
 * first, so the counts are exact). Term frequencies and the length are
 * the row's: positions, once for a stripped lexeme. A prefix lexeme
 * (:*) counts its exact spelling. */
static db_status_t bm25(db_stmt_t *s, fts_mem_t *m, const db_instruction_t *ins, const db_value_t *args,
                        db_value_t *out)
{
    const fts_node_t *terms[64];
    struct db_index_text *x;
    db_index_t *ix;
    fts_vector_t v;
    fts_node_t *q;
    db_status_t status;
    double k1, b, documents, average, length, score;
    size_t i, k, count, position;
    position = (size_t)ins->value.u.basic.integer;
    if (!position || !s->table || s->table->disk || position > ds_vec_size(&s->table->indexes))
        return db_fail_state(s->db, "0A000", DB_UNSUPPORTED, ins->offset,
                             "TS_RANK_BM25 reads a text index's statistics: index the document "
                             "(CREATE INDEX ... USING GIN) and rank the indexed column or expression");
    k1 = ins->index > 2 ? db_to_double(&args[2]) : 1.2;
    b = ins->index > 3 ? db_to_double(&args[3]) : 0.75;
    if (k1 < 0 || b < 0 || b > 1)
        return db_fail_state(s->db, "22023", DB_RANGE, ins->offset, "BM25 needs k1 >= 0 and b from 0 to 1");
    ix = *(db_index_t **)ds_vec_at(&s->table->indexes, position - 1);
    status = text_ready(s->db, s->table, ix);
    if (status != DB_OK) return status;
    x = ix->text;
    if (!x || x->broken)
        return db_fail(s->db, DB_TYPE, ins->offset, "the text index holds a value that is no tsvector");
    if (ds_invidx_deleted(&x->inv) && ds_invidx_compact(&x->inv) != DS_OK) return db_alloc_error(s->db);
    status = vector_operand(m, s, FTS_ENGLISH, &args[0], &v);
    if (status == DB_OK) status = query_operand(m, s, FTS_ENGLISH, &args[1], &q);
    if (status != DB_OK) return status;
    documents = (double)ds_invidx_documents(&x->inv);
    if (documents < 1) return double_result(out, 0);
    average = (double)(x->inv.total_tokens - x->inv.deleted_tokens) / documents;
    length = 0;
    for (i = 0; i < v.count; i++) length += v.entries[i].count ? (double)v.entries[i].count : 1;
    count = bm25_terms(q, terms, 0, sizeof(terms) / sizeof(terms[0]), 0);
    score = 0;
    for (k = 0; k < count; k++) {
        double tf, df, idf;
        tf = 0;
        for (i = 0; i < v.count; i++)
            if (v.entries[i].size == terms[k]->size && !memcmp(v.entries[i].text, terms[k]->text, terms[k]->size)) {
                tf = v.entries[i].count ? (double)v.entries[i].count : 1;
                break;
            }
        if (tf == 0) continue;
        df = (double)ds_invidx_document_frequency(&x->inv, terms[k]->text, terms[k]->size);
        idf = log(1.0 + (documents - df + 0.5) / (df + 0.5));
        score += idf * tf * (k1 + 1) / (tf + k1 * (1 - b + b * (average > 0 ? length / average : 0)));
    }
    return double_result(out, score);
}

int db_text_index_built(const db_index_t *ix)
{
    return ix->text != NULL && !ix->text->broken;
}

/* Plain lexemes under AND admit an exact intersection of monotone
 * posting cursors. Keep the stack bounded. Larger expressions, weights,
 * prefixes, phrases and negation stay on the general text_set path. */
#define TEXT_STREAM_TERMS 8
static int text_conjuncts(const fts_node_t *q, const fts_node_t **words, size_t *n, size_t depth)
{
    if (!q || depth >= TEXT_STREAM_TERMS || *n >= TEXT_STREAM_TERMS) return 0;
    if (q->kind == Q_AND)
        return text_conjuncts(q->left, words, n, depth + 1) &&
               text_conjuncts(q->right, words, n, depth + 1);
    if (q->kind != Q_LEXEME || q->prefix || q->weights) return 0;
    words[(*n)++] = q;
    return 1;
}

/* Seek the other postings to each document of the shortest one. The
 * room bound counts deleted documents too. Only current slots survive. */
static int text_stream(db_stmt_t *s, struct db_index_text *x, const fts_node_t **words, size_t terms,
                       size_t limit, size_t range, size_t *count)
{
    ds_invidx_cursor_t cursors[TEXT_STREAM_TERMS];
    const size_t *doc_slot, *slot_doc;
    size_t i, n, slot, slots, rows, doc, df, room, deleted, first;
    const fts_node_t *word;
    first = 0;
    room = DB_NONE;
    for (i = 0; i < terms; ++i) {
        df = ds_invidx_document_frequency(&x->inv, words[i]->text, words[i]->size);
        if (!df) return 1;
        if (df < room) { room = df; first = i; }
    }
    if (terms == 1 && range != DB_NONE) {
        /* Even if every deleted document contained this word, the range
         * heuristic would discard this posting after materializing it. */
        deleted = ds_invidx_deleted(&x->inv);
        if (room > deleted && range < (room - deleted) / 4) return 0;
    }
    word = words[first];
    words[first] = words[0];
    words[0] = word;
    if (x->key_ordered && limit < room) room = limit;
    if (room > s->index_capacity && !text_room(s, room)) return 0;
    for (i = 0; i < terms; ++i)
        ds_invidx_cursor_open(&x->inv, words[i]->text, words[i]->size, &cursors[i]);
    doc_slot = (const size_t *)ds_vec_data(&x->doc_slot);
    slot_doc = (const size_t *)ds_vec_data(&x->slot_doc);
    slots = ds_vec_size(&x->slot_doc);
    rows = ds_vec_size(&s->table->rows);
    for (n = 0; n < room && ds_invidx_cursor_next(cursors);) {
        if (DB_INTERRUPTED(s->db)) return 0;
        doc = cursors[0].doc;
        for (i = 1; i < terms; ++i) {
            if (!ds_invidx_cursor_advance(&cursors[i], doc)) {
                *count = n;
                return 1;
            }
            if (cursors[i].doc != doc) break;
        }
        if (i != terms) continue;
        slot = doc_slot[doc];
        if (slot < slots && slot_doc[slot] == doc && slot < rows && db_slot(s->table, slot)->stored)
            s->index_slots[n++] = slot;
    }
    *count = n;
    return 1;
}

size_t db_text_frequency(db_stmt_t *s, db_index_t *ix, const db_value_t *query)
{
    struct db_index_text *x;
    fts_mem_t m;
    fts_node_t *q;
    const fts_node_t *chain[TEXT_LEAVES];
    size_t i, chained, df, least;
    /* The index as the candidates would read it, built or brought up to
     * date first, so that the choice does not depend on which query came
     * first. */
    if (s->table->disk || query->type != DB_TEXT) return DB_NONE;
    if (text_ready(s->db, s->table, ix) != DB_OK) {
        db_clear_error(s->db);
        return DB_NONE;
    }
    x = ix->text;
    if (!x || x->broken) return DB_NONE;
    m.db = s->db;
    m.blocks = NULL;
    m.failed = 0;
    q = NULL;
    least = DB_NONE;
    if (query_operand(&m, s, FTS_ENGLISH, query, &q) != DB_OK) db_clear_error(s->db);
    else if (q) {
        chained = 0;
        if (text_conjuncts(q, chain, &chained, 0))
            for (i = 0; i < chained; i++) {
                df = ds_invidx_document_frequency(&x->inv, chain[i]->text, chain[i]->size);
                if (df < least) least = df;
            }
    }
    fts_release(&m);
    return least;
}

int db_tsvector_lexemes(db_t *db, const char *text, size_t size, db_lexeme_fn fn, void *user)
{
    fts_mem_t m;
    fts_vector_t v;
    size_t i;
    int ok;
    m.db = db;
    m.blocks = NULL;
    m.failed = 0;
    ok = parse_vector(&m, text, size, &v, 0);
    if (m.failed) ok = -1;
    for (i = 0; ok == 1 && i < v.count; i++) fn(user, v.entries[i].text, v.entries[i].size);
    fts_release(&m);
    return ok;
}

/* A cover of a query: lexemes one of which every row it matches holds,
 * of the fewest rows as count tells: a lexeme's own (not a prefix's); the
 * cheaper of either side's under AND and a phrase; both sides' under OR;
 * none under NOT (COVER_NONE). At most COVER_WORDS lexemes. */
#define COVER_WORDS 16
#define COVER_NONE ((unsigned long)-1)
typedef struct cover {
    const fts_node_t *words[COVER_WORDS];
    size_t count;
    unsigned long rows;
} cover_t;

typedef struct cover_context {
    db_lexeme_count_fn count;
    void *user;
    const fts_node_t *seen[COVER_WORDS * 4];
    unsigned long seen_rows[COVER_WORDS * 4];
    size_t seen_count;
} cover_context_t;

static unsigned long lexeme_rows(cover_context_t *c, const fts_node_t *w)
{
    size_t i;
    unsigned long rows;
    for (i = 0; i < c->seen_count; i++)
        if (c->seen[i]->size == w->size && !memcmp(c->seen[i]->text, w->text, w->size)) return c->seen_rows[i];
    rows = c->count(c->user, w->text, w->size);
    if (c->seen_count < sizeof(c->seen) / sizeof(c->seen[0])) {
        c->seen[c->seen_count] = w;
        c->seen_rows[c->seen_count++] = rows;
    }
    return rows;
}

static void cover_of(cover_context_t *c, const fts_node_t *q, cover_t *out, size_t depth)
{
    cover_t a, b;
    size_t i, k;
    out->count = 0;
    out->rows = COVER_NONE;
    if (!q || depth > 64) return;
    if (q->kind == Q_LEXEME) {
        if (q->prefix) return;
        out->words[out->count++] = q;
        out->rows = lexeme_rows(c, q);
        return;
    }
    if (q->kind != Q_AND && q->kind != Q_PHRASE && q->kind != Q_OR) return;
    cover_of(c, q->left, &a, depth + 1);
    cover_of(c, q->right, &b, depth + 1);
    if (q->kind != Q_OR) {
        *out = a.rows <= b.rows ? a : b;
        return;
    }
    if (a.rows == COVER_NONE || b.rows == COVER_NONE) return;
    *out = a;
    for (i = 0; i < b.count; i++) {
        for (k = 0; k < out->count; k++)
            if (out->words[k]->size == b.words[i]->size &&
                !memcmp(out->words[k]->text, b.words[i]->text, b.words[i]->size))
                break;
        if (k < out->count) continue;
        if (out->count == COVER_WORDS) {
            out->count = 0;
            out->rows = COVER_NONE;
            return;
        }
        out->words[out->count++] = b.words[i];
    }
    out->rows = a.rows + b.rows < a.rows ? COVER_NONE - 1 : a.rows + b.rows;
}

int db_tsquery_cover(db_stmt_t *s, const db_value_t *query, db_lexeme_count_fn count, db_lexeme_fn emit,
                     void *user, unsigned long *rows)
{
    fts_mem_t m;
    fts_node_t *q;
    cover_context_t c;
    cover_t cover;
    size_t i;
    *rows = 0;
    if (query->type != DB_TEXT) return 0;
    m.db = s->db;
    m.blocks = NULL;
    m.failed = 0;
    q = NULL;
    /* The query as @@ reads it (db_fts_function's OP_TS_MATCH), as the
     * resident index reads it (db_text_candidates). */
    if (query_operand(&m, s, FTS_ENGLISH, query, &q) != DB_OK) {
        fts_release(&m);
        db_clear_error(s->db);
        return 0;
    }
    if (!q) {
        fts_release(&m);
        return 2;
    }
    memset(&c, 0, sizeof(c));
    c.count = count;
    c.user = user;
    cover_of(&c, q, &cover, 0);
    for (i = 0; cover.rows != COVER_NONE && i < cover.count; i++)
        emit(user, cover.words[i]->text, cover.words[i]->size);
    fts_release(&m);
    *rows = cover.rows;
    return cover.rows != COVER_NONE;
}

/* A query of one lexeme, as @@ reads it, of any weight and no prefix: 1,
 * the lexeme given to emit; 0 for any other query. */
int db_tsquery_lexeme(db_stmt_t *s, const db_value_t *query, db_lexeme_fn emit, void *user)
{
    fts_mem_t m;
    fts_node_t *q;
    int single;
    if (query->type != DB_TEXT) return 0;
    m.db = s->db;
    m.blocks = NULL;
    m.failed = 0;
    q = NULL;
    if (query_operand(&m, s, FTS_ENGLISH, query, &q) != DB_OK) {
        fts_release(&m);
        db_clear_error(s->db);
        return 0;
    }
    single = q && q->kind == Q_LEXEME && !q->prefix && !q->weights;
    if (single) emit(user, q->text, q->size);
    fts_release(&m);
    return single;
}

int db_text_candidates(db_stmt_t *s, db_index_t *ix, const db_value_t *query, size_t *count, int *exact,
                       size_t limit, size_t range)
{
    struct db_index_text *x;
    fts_mem_t m;
    fts_node_t *q;
    text_set_t set;
    const fts_node_t *chain[TEXT_LEAVES];
    size_t terms[TEXT_LEAVES];
    fts_entry_t *entries;
    fts_vector_t v;
    const size_t *doc_slot, *slot_doc;
    size_t i, j, n, slot, room, doc, docs, slots, rows, chained, widest, fwd_docs;
    const text_doc_t *fwd_doc;
    const text_term_t *fwd_terms;
    const unsigned short *fwd_pos;
    int judge, unjudged;
    *count = 0;
    *exact = 0;
    if (s->table->disk || query->type != DB_TEXT) return 0;
    if (text_ready(s->db, s->table, ix) != DB_OK) {
        db_clear_error(s->db);
        return 0;
    }
    x = ix->text;
    if (!x || x->broken) return 0;
    m.db = s->db;
    m.blocks = NULL;
    m.failed = 0;
    q = NULL;
    /* The query as @@ reads it (db_fts_function's OP_TS_MATCH). */
    if (query_operand(&m, s, FTS_ENGLISH, query, &q) != DB_OK) {
        fts_release(&m);
        db_clear_error(s->db);
        return 0;
    }
    if (!q) {
        fts_release(&m);
        *exact = 1;
        return 1;
    }
    chained = 0;
    if (text_conjuncts(q, chain, &chained, 0)) {
        *exact = text_stream(s, x, chain, chained, limit, range, count);
        fts_release(&m);
        return *exact;
    }
    doc_slot = (const size_t *)ds_vec_data(&x->doc_slot);
    slot_doc = (const size_t *)ds_vec_data(&x->slot_doc);
    slots = ds_vec_size(&x->slot_doc);
    rows = ds_vec_size(&s->table->rows);
    if (!text_set(&m, &x->inv, q, &set, 0) || set.all) {
        fts_release(&m);
        return 0;
    }
    /* Inexact candidates are judged from the forward index; without one
     * the WHERE judges them, or reads every row for a complement. */
    judge = !set.exact;
    unjudged = 0;
    if (judge && !text_forwards(x, s->table, ix)) {
        if (set.neg) {
            fts_release(&m);
            return 0;
        }
        judge = 0;
        unjudged = 1;
    }
    chained = 0;
    if (judge && text_chain(q, chain, &chained, 0))
        for (i = 0; i < chained; i++) {
            terms[i] = ds_invidx_term_id(&x->inv, chain[i]->text, chain[i]->size);
            if (terms[i] == DS_INVIDX_NONE) set.count = 0, set.neg = 0;
        }
    else chained = 0;
    entries = NULL;
    if (judge && !chained) {
        /* Room for the most lexemes a document has. */
        const text_doc_t *d;
        d = (const text_doc_t *)ds_vec_data(&x->fwd_doc);
        for (i = widest = 0; i < ds_vec_size(&x->fwd_doc); i++)
            if (d[i].count > widest) widest = d[i].count;
        entries = (fts_entry_t *)fts_alloc(&m, (widest ? widest : 1) * sizeof(*entries));
        if (!entries) {
            fts_release(&m);
            db_clear_error(s->db);
            return 0;
        }
    }
    docs = x->next_doc;
    room = set.neg ? docs : set.count;
    if (room > s->index_capacity && !text_room(s, room)) {
        fts_release(&m);
        return 0;
    }
    fwd_doc = judge ? (const text_doc_t *)ds_vec_data(&x->fwd_doc) : NULL;
    fwd_docs = judge ? ds_vec_size(&x->fwd_doc) : 0;
    fwd_terms = judge ? (const text_term_t *)ds_vec_data(&x->fwd_terms) : NULL;
    fwd_pos = judge ? (const unsigned short *)ds_vec_data(&x->fwd_pos) : NULL;
    /* Each candidate document, ascending: a complement walks every live
     * document past the ids. */
    for (i = j = n = 0; set.neg ? i < docs : j < set.count; set.neg ? i++ : j++) {
        if (set.neg) {
            doc = i;
            while (j < set.count && set.ids[j] < doc) j++;
            if (j < set.count && set.ids[j] == doc) continue;
            if (!ds_invidx_contains(&x->inv, doc)) continue;
        } else doc = set.ids[j];
        /* A row written since its document was added has a later one. */
        slot = doc_slot[doc];
        if (slot >= slots || slot_doc[slot] != doc || slot >= rows || !db_slot(s->table, slot)->stored) continue;
        if (judge) {
            if (doc >= fwd_docs) continue;
            if (chained) {
                if (!text_consecutive(&fwd_doc[doc], fwd_terms, fwd_pos, terms, chained)) continue;
            } else {
                text_vector(x, doc, entries, &v);
                if (!matches(&m, &v, q)) continue;
            }
        }
        s->index_slots[n++] = slot;
        /* Matches in key order: the first limit are the ones wanted. */
        if (n == limit && x->key_ordered && !unjudged) break;
    }
    if (m.failed) {
        fts_release(&m);
        db_clear_error(s->db);
        return 0;
    }
    fts_release(&m);
    *count = n;
    *exact = !unjudged;
    return 1;
}

/* integrity_check: every live row with a tsvector has its current
 * document, holding the row's lexemes, and the forward index, when built,
 * holds the row's tsvector. */
db_status_t db_text_check(db_t *db, db_table_t *t, db_index_t *ix)
{
    struct db_index_text *x;
    const db_value_t *row;
    fts_mem_t m;
    fts_vector_t vector, stored;
    fts_entry_t *entries;
    ds_invidx_cursor_t c;
    size_t slot, doc, k, i;
    int bad;
    x = ix->text;
    if (!x || x->broken || x->version != t->version || ds_vec_size(&x->pending)) return DB_OK;
    for (slot = 0; slot < ds_vec_size(&t->rows); slot++) {
        row = db_row_peek(db, t, db_slot(t, slot), &x->held);
        if (!row || row[ix->columns[0]].type != DB_TEXT) continue;
        doc = slot < ds_vec_size(&x->slot_doc) ? *(size_t *)ds_vec_at(&x->slot_doc, slot) : DB_NONE;
        if (doc == DB_NONE || *(size_t *)ds_vec_at(&x->doc_slot, doc) != slot)
            return db_fail(db, DB_CORRUPT, 0, "text index lost a row");
        m.db = db;
        m.blocks = NULL;
        m.failed = 0;
        if (!parse_vector(&m, row[ix->columns[0]].u.basic.text.data, row[ix->columns[0]].u.basic.text.size,
                          &vector, 1)) {
            fts_release(&m);
            continue;
        }
        bad = 0;
        for (k = 0; !bad && k < vector.count; k++) {
            ds_invidx_cursor_open(&x->inv, vector.entries[k].text, vector.entries[k].size, &c);
            bad = !ds_invidx_cursor_advance(&c, doc) || c.doc != doc;
        }
        if (!bad && x->has_fwd) {
            entries = (fts_entry_t *)fts_alloc(&m, (vector.count ? vector.count : 1) * sizeof(*entries));
            bad = !entries || doc >= ds_vec_size(&x->fwd_doc) ||
                  ((const text_doc_t *)ds_vec_at(&x->fwd_doc, doc))->count != vector.count;
            if (!bad) text_vector(x, doc, entries, &stored);
            for (k = 0; !bad && k < vector.count; k++) {
                bad = compare_lexemes(stored.entries[k].text, stored.entries[k].size, vector.entries[k].text,
                                      vector.entries[k].size) || stored.entries[k].count != vector.entries[k].count;
                for (i = 0; !bad && i < vector.entries[k].count; i++)
                    bad = stored.entries[k].pos[i] != vector.entries[k].pos[i];
            }
        }
        fts_release(&m);
        if (bad) return db_fail(db, DB_CORRUPT, 0, "text index lost a lexeme");
    }
    return DB_OK;
}
#endif /* DSADB_OMIT_FTS */
