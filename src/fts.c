#include "internal.h"
#include <stdio.h>
#include <math.h>
#include <stdlib.h>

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

typedef struct fts_token {
    const char *text;
    size_t size;
    int kind;
    int compound;                  /* A hyphenated word: its parts follow it. */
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

static void emit(token_fn fn, void *user, const char *text, size_t size, int kind, int compound)
{
    fts_token_t t;
    t.text = text;
    t.size = size;
    t.kind = kind;
    t.compound = compound;
    fn(user, &t);
}

/* Calls fn for each token of the text, in order, as PostgreSQL's default
 * parser splits most text: words, words with digits, numbers, hyphenated
 * words (the whole, then the parts), e-mail addresses, host names, URLs
 * (the whole, the host, the path) and file paths; tags and entities are
 * skipped. */
static void tokenize(const char *text, size_t size, token_fn fn, void *user)
{
    const unsigned char *s;
    size_t i, len, j, k, end;
    unsigned long c;
    int letters, digits, after_compound;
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
            if (j < size && s[j] == '>') { i = j + 1; continue; }
        }
        if (c == '&') {
            /* An entity, &name; or &#digits;, skipped. */
            for (j = i + 1; j < size && j - i < 12 && (ascii_alnum(s[j]) || s[j] == '#'); j++) {}
            if (j < size && s[j] == ';' && j > i + 1) { i = j + 1; continue; }
        }
        if (ascii_alpha((int)c)) {
            /* A protocol before a host: skipped. */
            for (j = i; j < size && ascii_alpha(s[j]); j++) {}
            if (j + 2 < size && s[j] == ':' && s[j + 1] == '/' && s[j + 2] == '/' && host_at(s, size, j + 3)) {
                i = j + 3;
                continue;
            }
        }
        if ((c == '/' && i + 1 < size && (ascii_alnum(s[i + 1]) || s[i + 1] == '.' || s[i + 1] == '_')) ||
            (c == '~' && i + 1 < size && s[i + 1] == '/')) {
            /* A file path from the root or home. */
            for (j = i + 1; j < size && path_char(s[j]); j++) {}
            while (j > i + 1 && (s[j - 1] == '.' || s[j - 1] == '-')) j--;
            emit(fn, user, text + i, j - i, TOK_PLAIN, 0);
            i = j;
            continue;
        }
        if ((c == '-' || c == '+') && i + 1 < size && s[i + 1] >= '0' && s[i + 1] <= '9' && !was_compound) {
            /* A signed number. */
            for (j = i + 1; j < size && s[j] >= '0' && s[j] <= '9'; j++) {}
            if (j + 1 < size && s[j] == '.' && s[j + 1] >= '0' && s[j + 1] <= '9')
                for (j += 1; j < size && s[j] >= '0' && s[j] <= '9'; j++) {}
            if (j >= size || !(ascii_alpha(s[j]) || s[j] >= 0x80)) {
                emit(fn, user, text + i, j - i, TOK_PLAIN, 0);
                i = j;
                continue;
            }
        }
        if (!is_letter(c) && !is_digit(c)) { i += len; continue; }
        /* e-mail: local@host */
        for (j = i; j < size && (ascii_alnum(s[j]) || s[j] == '.' || s[j] == '_' || s[j] == '-'); j++) {}
        k = j > i && j + 1 < size && s[j] == '@' && ascii_alnum(s[i]) ? host_at(s, size, j + 1) : 0;
        if (k) {
            emit(fn, user, text + i, k - i, TOK_PLAIN, 0);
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
            emit(fn, user, text + i, j - i, TOK_PLAIN, 0);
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
                emit(fn, user, text + i, j - i, TOK_PLAIN, 0);
                emit(fn, user, text + i, k - i, TOK_PLAIN, 0);
                emit(fn, user, text + k, j - k, TOK_PLAIN, 0);
                i = j;
                continue;
            }
            emit(fn, user, text + i, k - i, TOK_PLAIN, 0);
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
                emit(fn, user, text + i, j - i, TOK_PLAIN, 0);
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
                emit(fn, user, text + i, stop - i, all_letters ? TOK_WORD : TOK_PLAIN, 1);
                part = i;
                while (part < stop) {
                    k = word_run(s, size, part, &l2, &d2);
                    emit(fn, user, text + part, k - part, d2 ? TOK_PLAIN : TOK_WORD, 0);
                    part = k + 1;
                }
                i = stop;
                after_compound = 1;
                continue;
            }
        }
        emit(fn, user, text + i, end - i, digits ? TOK_PLAIN : TOK_WORD, 0);
        i = end;
    }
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
    tokenize(text, size, collect_token, &c);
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
        start = qp->i;
        while (qp->i < qp->n && !space_char((unsigned char)qp->s[qp->i]) && !strchr("&|!():<'", qp->s[qp->i])) {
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
        tokenize(word, len, word_token, &w);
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
    tokenize(s, n, plain_token, &pq);
    return pq.node;
}

/* WEBSEARCH_TO_TSQUERY: words are ANDed, "quoted text" is a phrase, or
 * between operands is OR, and -word negates. */
static fts_node_t *websearch_query(fts_mem_t *m, int config, const char *s, size_t n)
{
    fts_node_t *result, *pending_or, *operand;
    size_t i, start;
    int negate, or_next;
    result = NULL;
    pending_or = NULL;
    or_next = 0;
    i = 0;
    while (i < n) {
        while (i < n && space_char((unsigned char)s[i])) i++;
        if (i >= n) break;
        negate = 0;
        if (s[i] == '-') {
            negate = 1;
            i++;
        }
        if (i < n && s[i] == '"') {
            i++;
            start = i;
            while (i < n && s[i] != '"') i++;
            operand = plain_query(m, config, 1, s + start, i - start);
            if (i < n) i++;
        } else {
            start = i;
            while (i < n && !space_char((unsigned char)s[i]) && s[i] != '"') i++;
            if (!negate && i - start == 2 && (s[start] | 32) == 'o' && (s[start + 1] | 32) == 'r') {
                if (result) or_next = 1;
                continue;
            }
            operand = plain_query(m, config, 1, s + start, i - start);
        }
        if (m->failed) return NULL;
        if (!operand) continue;
        if (negate) {
            operand = new_node(m, Q_NOT, operand, NULL);
            if (!operand) return NULL;
        }
        if (!result) result = operand;
        else if (or_next) {
            /* OR binds looser than the ANDs before it, as in PostgreSQL. */
            pending_or = pending_or ? new_node(m, Q_OR, pending_or, result) : result;
            result = operand;
            if (!pending_or) return NULL;
        } else {
            result = new_node(m, Q_AND, result, operand);
            if (!result) return NULL;
        }
        or_next = 0;
    }
    if (pending_or && result) return new_node(m, Q_OR, pending_or, result);
    return pending_or ? pending_or : result;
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
    tokenize(s, n, mysql_token, &mw);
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
        } else if (op == OP_WEBSEARCH_TO_TSQUERY)
            q = websearch_query(&m, config, args[n - 1].u.basic.text.data, args[n - 1].u.basic.text.size);
        else q = plain_query(&m, config, op == OP_PHRASETO_TSQUERY, args[n - 1].u.basic.text.data,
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
        if (t != DB_TEXT) return db_fail(s->db, DB_TYPE, ins->offset, "text search operands are character strings");
    }
    *out = ins->op == OP_TS_MATCH ? DB_BOOLEAN : ins->op == OP_TS_RANK || ins->op == OP_MATCH_AGAINST ? DB_DOUBLE :
           DB_TEXT;
    return DB_OK;
}
