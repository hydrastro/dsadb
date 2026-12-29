/* fuzzystrmatch's phonetic codes: soundex (and difference), metaphone,
 * Double Metaphone (dmetaphone, dmetaphone_alt) and Daitch-Mokotoff
 * soundex. Each reads the text as the module reads it in a UTF-8
 * database with the C character type: the first three see ASCII letters
 * and take every other byte for a break (a few Latin-1 bytes are letters
 * to Double Metaphone, as they are to the module), and Daitch-Mokotoff
 * reads characters, Latin-1 letters as their ASCII letter and the
 * chart's A and E with ogonek and T with cedilla or comma as themselves.
 * The rules are the published ones; where the module's codes differ from
 * the textbook (soundex's H and W part letters as vowels do, metaphone's
 * CHR, SCH and TH), they are its. */
#include "internal.h"

#include <string.h>

/* Text up to its first NUL, as the module sees a C string. */
static size_t c_length(const db_text_t *text)
{
    const char *nul;
    nul = text->size ? (const char *)memchr(text->data, 0, text->size) : NULL;
    return nul ? (size_t)(nul - text->data) : text->size;
}

static int upper(int c)
{
    return c >= 'a' && c <= 'z' ? c - 32 : c;
}

static int ascii_letter(int c)
{
    c = upper(c);
    return c >= 'A' && c <= 'Z';
}

/* ---- soundex ------------------------------------------------------------- */

/* A letter's digit; any other character is its own code, so it parts two
 * letters of one digit unless it is that digit. */
static int soundex_code(int c)
{
    static const char digits[] = "01230120022455012623010202";
    c = upper(c);
    return c >= 'A' && c <= 'Z' ? digits[c - 'A'] : c;
}

/* The first letter, then the digit of each later letter whose digit is
 * not the code of the character before it (vowels, H and W, which are
 * 0, are not written), four characters padded with zeros; the empty
 * string for text without a letter. */
void db_soundex(const db_text_t *text, char out[5])
{
    const unsigned char *w;
    size_t n, at, length;
    int code;
    memset(out, 0, 5);
    w = (const unsigned char *)text->data;
    n = c_length(text);
    for (at = 0; at < n && !ascii_letter(w[at]); at++) continue;
    if (at == n) return;
    out[0] = (char)upper(w[at]);
    length = 1;
    for (at++; at < n && length < 4; at++) {
        if (!ascii_letter(w[at])) continue;
        code = soundex_code(w[at]);
        if (code != soundex_code(w[at - 1]) && code != '0') out[length++] = (char)code;
    }
    while (length < 4) out[length++] = '0';
}

/* ---- metaphone ----------------------------------------------------------- */

#define MP_VOWEL 1                     /* A E I O U */
#define MP_SOFTENS 2                   /* E I Y: C and G are soft before them */
#define MP_HUSHES 4                    /* C G P S T: an H after them is silent */
#define MP_KEEPS_GH 8                  /* B D H: GH after them is not F */

static int mp_class(int c)
{
    switch (c) {
    case 'A': case 'O': case 'U': return MP_VOWEL;
    case 'E': case 'I': return MP_VOWEL | MP_SOFTENS;
    case 'Y': return MP_SOFTENS;
    case 'C': case 'G': case 'P': case 'S': case 'T': return MP_HUSHES;
    case 'B': case 'D': case 'H': return MP_KEEPS_GH;
    }
    return 0;
}

/* The upper-cased character at i, 0 before the start and past the end. */
static int mp_at(const unsigned char *w, long n, long i)
{
    return i >= 0 && i < n ? upper(w[i]) : 0;
}

/* The phonemes of the word's letters, at most most of them (1 to 255). */
static void metaphone(const unsigned char *w, long n, long most, char *out)
{
    long i, p;
    int c, prev, next, after, skip;
    p = 0;
    for (i = 0; i < n && !ascii_letter(w[i]); i++) continue;
    if (i == n) {
        out[0] = '\0';
        return;
    }
    /* A word's first letters: AE is E, GN, KN and PN are N, WH and WR
     * their second letter, W before a vowel W (the vowel with it), X is
     * S, and a first vowel stays. */
    next = mp_at(w, n, i + 1);
    switch (upper(w[i])) {
    case 'A':
        out[p++] = next == 'E' ? 'E' : 'A';
        i += next == 'E' ? 2 : 1;
        break;
    case 'G': case 'K': case 'P':
        if (next == 'N') {
            out[p++] = 'N';
            i += 2;
        }
        break;
    case 'W':
        if (next == 'H' || next == 'R') {
            out[p++] = (char)next;
            i += 2;
        } else if (mp_class(next) & MP_VOWEL) {
            out[p++] = 'W';
            i += 2;
        }
        break;
    case 'X':
        out[p++] = 'S';
        i++;
        break;
    case 'E': case 'I': case 'O': case 'U':
        out[p++] = (char)upper(w[i]);
        i++;
        break;
    }
    for (; i < n && p < most; i++) {
        c = upper(w[i]);
        if (!ascii_letter(c)) continue;
        prev = mp_at(w, n, i - 1);
        if (c == prev && c != 'C') continue;
        next = mp_at(w, n, i + 1);
        after = next ? mp_at(w, n, i + 2) : 0;
        skip = 0;
        switch (c) {
        case 'B':
            if (prev != 'M') out[p++] = 'B';
            break;
        case 'C':
            /* CIA is X; CE, CI and CY S, nothing after S; CH X, K in CHR
             * and SCH (the H with it); else K. */
            if (mp_class(next) & MP_SOFTENS) {
                if (next == 'I' && after == 'A') out[p++] = 'X';
                else if (prev != 'S') out[p++] = 'S';
            } else if (next == 'H') {
                out[p++] = after == 'R' || prev == 'S' ? 'K' : 'X';
                skip = 1;
            } else out[p++] = 'K';
            break;
        case 'D':
            if (next == 'G' && (mp_class(after) & MP_SOFTENS)) {
                out[p++] = 'J';
                skip = 1;
            } else out[p++] = 'T';
            break;
        case 'G':
            /* GH is F unless B, D or H is three back or H four back;
             * GN at a break or in GNED is silent; G before E, I or Y
             * (not after G) is J; else K. */
            if (next == 'H') {
                if (!((mp_class(mp_at(w, n, i - 3)) & MP_KEEPS_GH) || mp_at(w, n, i - 4) == 'H')) {
                    out[p++] = 'F';
                    skip = 1;
                }
            } else if (next == 'N') {
                if (ascii_letter(after) && !(after == 'E' && mp_at(w, n, i + 3) == 'D')) out[p++] = 'K';
            } else if ((mp_class(next) & MP_SOFTENS) && prev != 'G') out[p++] = 'J';
            else out[p++] = 'K';
            break;
        case 'H':
            if ((mp_class(next) & MP_VOWEL) && !(mp_class(prev) & MP_HUSHES)) out[p++] = 'H';
            break;
        case 'K':
            if (prev != 'C') out[p++] = 'K';
            break;
        case 'P':
            out[p++] = next == 'H' ? 'F' : 'P';
            break;
        case 'Q':
            out[p++] = 'K';
            break;
        case 'S':
            if (next == 'I' && (after == 'O' || after == 'A')) out[p++] = 'X';
            else if (next == 'H') {
                out[p++] = 'X';
                skip = 1;
            } else if (next == 'C' && mp_at(w, n, i + 2) == 'H' && mp_at(w, n, i + 3) == 'W') {
                out[p++] = 'X';
                skip = 2;
            } else out[p++] = 'S';
            break;
        case 'T':
            if (next == 'I' && (after == 'O' || after == 'A')) out[p++] = 'X';
            else if (next == 'H') {
                out[p++] = '0';
                skip = 1;
            } else out[p++] = 'T';
            break;
        case 'V':
            out[p++] = 'F';
            break;
        case 'W': case 'Y':
            if (mp_class(next) & MP_VOWEL) out[p++] = (char)c;
            break;
        case 'X':
            out[p++] = 'K';
            if (p < most) out[p++] = 'S';
            break;
        case 'Z':
            out[p++] = 'S';
            break;
        case 'F': case 'J': case 'L': case 'M': case 'N': case 'R':
            out[p++] = (char)c;
            break;
        }
        i += skip;
    }
    out[p] = '\0';
}

/* metaphone(text, most): '' for '', else the text at most 255 bytes and
 * most 1 to 255 (22023, 2200F), as the module checks them. */
db_status_t db_metaphone(db_t *db, const db_text_t *text, double most, size_t offset, char out[256])
{
    size_t n;
    n = c_length(text);
    out[0] = '\0';
    if (!n) return DB_OK;
    if (n > 255)
        return db_fail_state(db, "22023", DB_RANGE, offset, "argument exceeds the maximum length of 255 bytes");
    if (most > 255)
        return db_fail_state(db, "22023", DB_RANGE, offset, "output exceeds the maximum length of 255 bytes");
    if (!(most >= 1)) return db_fail_state(db, "2200F", DB_RANGE, offset, "output cannot be empty string");
    metaphone((const unsigned char *)text->data, (long)n, (long)most, out);
    return DB_OK;
}

/* ---- Double Metaphone ---------------------------------------------------- */

/* The word read as Lawrence Philips' Double Metaphone reads it: upper
 * case, five spaces after its end; the two codes, four characters kept
 * of each, their full lengths counted. */
typedef struct {
    const unsigned char *w;
    long n;
    int slavic;                        /* Slavic or Germanic: a W, a K or CZ */
    char code[2][5];
    size_t length[2];
} dmeta_t;

static int dm_at(const dmeta_t *m, long i)
{
    if (i < 0 || i >= m->n + 5) return 0;
    return i < m->n ? upper(m->w[i]) : ' ';
}

/* Whether the letters at i are one of the options ("A|B|..."). */
static int dm_is(const dmeta_t *m, long i, const char *options)
{
    const char *o;
    long k;
    if (i < 0 || i >= m->n + 5) return 0;
    for (o = options;;) {
        for (k = 0; o[k] && o[k] != '|' && dm_at(m, i + k) == (unsigned char)o[k]; k++) continue;
        if (!o[k] || o[k] == '|') return 1;
        while (*o && *o != '|') o++;
        if (!*o) return 0;
        o++;
    }
}

static int dm_vowel(const dmeta_t *m, long i)
{
    int c;
    c = dm_at(m, i);
    return c == 'A' || c == 'E' || c == 'I' || c == 'O' || c == 'U' || c == 'Y';
}

static void dm_add(dmeta_t *m, const char *primary, const char *alternate)
{
    const char *s;
    int which;
    for (which = 0; which < 2; which++)
        for (s = which ? alternate : primary; *s; s++) {
            if (m->length[which] < 4) m->code[which][m->length[which]] = *s;
            m->length[which]++;
        }
}

/* C: K in Germanic ACH and in CHIA, S in CAESAR; CH is K, X or both by
 * where it stands; CZ S or X; CIA X; CC KS before E or I in ACC and
 * UCCEE, X in other Italian, else K; CE, CI and CY S (X too in CIO, CIE
 * and CIA); else K, with a C, K or Q after it and Mac C... */
static long dm_c(dmeta_t *m, long i)
{
    if (i > 1 && !dm_vowel(m, i - 2) && dm_is(m, i - 1, "ACH") && dm_at(m, i + 2) != 'I' &&
        (dm_at(m, i + 2) != 'E' || dm_is(m, i - 2, "BACHER|MACHER"))) {
        dm_add(m, "K", "K");
        return i + 2;
    }
    if (i == 0 && dm_is(m, i, "CAESAR")) {
        dm_add(m, "S", "S");
        return i + 2;
    }
    if (dm_is(m, i, "CHIA")) {
        dm_add(m, "K", "K");
        return i + 2;
    }
    if (dm_is(m, i, "CH")) {
        if (i > 0 && dm_is(m, i, "CHAE")) dm_add(m, "K", "X");
        else if (i == 0 && (dm_is(m, i + 1, "HARAC|HARIS") || dm_is(m, i + 1, "HOR|HYM|HIA|HEM")) &&
                 !dm_is(m, 0, "CHORE"))
            dm_add(m, "K", "K");
        else if (dm_is(m, 0, "VAN |VON ") || dm_is(m, 0, "SCH") || dm_is(m, i - 2, "ORCHES|ARCHIT|ORCHID") ||
                 dm_is(m, i + 2, "T|S") ||
                 ((dm_is(m, i - 1, "A|O|U|E") || i == 0) && dm_is(m, i + 2, "L|R|N|M|B|H|F|V|W| ")))
            dm_add(m, "K", "K");
        else if (i == 0) dm_add(m, "X", "X");
        else if (dm_is(m, 0, "MC")) dm_add(m, "K", "K");
        else dm_add(m, "X", "K");
        return i + 2;
    }
    if (dm_is(m, i, "CZ") && !dm_is(m, i - 2, "WICZ")) {
        dm_add(m, "S", "X");
        return i + 2;
    }
    if (dm_is(m, i + 1, "CIA")) {
        dm_add(m, "X", "X");
        return i + 3;
    }
    if (dm_is(m, i, "CC") && !(i == 1 && dm_at(m, 0) == 'M')) {
        if (dm_is(m, i + 2, "I|E|H") && !dm_is(m, i + 2, "HU")) {
            if ((i == 1 && dm_at(m, i - 1) == 'A') || dm_is(m, i - 1, "UCCEE|UCCES")) dm_add(m, "KS", "KS");
            else dm_add(m, "X", "X");
            return i + 3;
        }
        dm_add(m, "K", "K");
        return i + 2;
    }
    if (dm_is(m, i, "CK|CG|CQ")) {
        dm_add(m, "K", "K");
        return i + 2;
    }
    if (dm_is(m, i, "CI|CE|CY")) {
        if (dm_is(m, i, "CIO|CIE|CIA")) dm_add(m, "S", "X");
        else dm_add(m, "S", "S");
        return i + 2;
    }
    dm_add(m, "K", "K");
    if (dm_is(m, i + 1, " C| Q| G")) return i + 3;
    if (dm_is(m, i + 1, "C|K|Q") && !dm_is(m, i + 1, "CE|CI")) return i + 2;
    return i + 1;
}

/* G: GH is K after a consonant, J or K first, silent after B, D or H
 * two to four back, F in the -UGH of laugh and cough, else K; GN is KN,
 * N or both; GLI KL or L; a first GE, GI or GY K or J, as -GER- and -GY-
 * are; G before E, I or Y (or in AGGI, OGGI) J, K or both; else K. */
static long dm_g(dmeta_t *m, long i)
{
    if (dm_at(m, i + 1) == 'H') {
        if (i > 0 && !dm_vowel(m, i - 1)) dm_add(m, "K", "K");
        else if (i == 0) dm_add(m, dm_at(m, i + 2) == 'I' ? "J" : "K", dm_at(m, i + 2) == 'I' ? "J" : "K");
        else if ((i > 1 && dm_is(m, i - 2, "B|H|D")) || (i > 2 && dm_is(m, i - 3, "B|H|D")) ||
                 (i > 3 && dm_is(m, i - 4, "B|H")))
            return i + 2;
        else if (i > 2 && dm_at(m, i - 1) == 'U' && dm_is(m, i - 3, "C|G|L|R|T")) dm_add(m, "F", "F");
        else if (dm_at(m, i - 1) != 'I') dm_add(m, "K", "K");
        return i + 2;
    }
    if (dm_at(m, i + 1) == 'N') {
        if (i == 1 && dm_vowel(m, 0) && !m->slavic) dm_add(m, "KN", "N");
        else if (!dm_is(m, i + 2, "EY") && !m->slavic) dm_add(m, "N", "KN");
        else dm_add(m, "KN", "KN");
        return i + 2;
    }
    if (dm_is(m, i + 1, "LI") && !m->slavic) {
        dm_add(m, "KL", "L");
        return i + 2;
    }
    if (i == 0 && (dm_at(m, i + 1) == 'Y' || dm_is(m, i + 1, "ES|EP|EB|EL|EY|IB|IL|IN|IE|EI|ER"))) {
        dm_add(m, "K", "J");
        return i + 2;
    }
    if ((dm_is(m, i + 1, "ER") || dm_at(m, i + 1) == 'Y') && !dm_is(m, 0, "DANGER|RANGER|MANGER") &&
        !dm_is(m, i - 1, "E|I") && !dm_is(m, i - 1, "RGY|OGY")) {
        dm_add(m, "K", "J");
        return i + 2;
    }
    if (dm_is(m, i + 1, "E|I|Y") || dm_is(m, i - 1, "AGGI|OGGI")) {
        if (dm_is(m, 0, "VAN |VON ") || dm_is(m, 0, "SCH") || dm_is(m, i + 1, "ET")) dm_add(m, "K", "K");
        else if (dm_is(m, i + 1, "IER ")) dm_add(m, "J", "J");
        else dm_add(m, "J", "K");
        return i + 2;
    }
    dm_add(m, "K", "K");
    return dm_at(m, i + 1) == 'G' ? i + 2 : i + 1;
}

/* J: H in Spanish JOSE and SAN ..., first J or A, J or H between a
 * vowel and A or O, a last J only first, else J unless a consonant of
 * LTKSNMBZ follows or S, K or L comes before. */
static long dm_j(dmeta_t *m, long i)
{
    if (dm_is(m, i, "JOSE") || dm_is(m, 0, "SAN ")) {
        if ((i == 0 && dm_at(m, i + 4) == ' ') || dm_is(m, 0, "SAN ")) dm_add(m, "H", "H");
        else dm_add(m, "J", "H");
        return i + 1;
    }
    if (i == 0) dm_add(m, "J", "A");
    else if (dm_vowel(m, i - 1) && !m->slavic && (dm_at(m, i + 1) == 'A' || dm_at(m, i + 1) == 'O'))
        dm_add(m, "J", "H");
    else if (i == m->n - 1) dm_add(m, "J", "");
    else if (!dm_is(m, i + 1, "L|T|K|S|N|M|B|Z") && !dm_is(m, i - 1, "S|K|L")) dm_add(m, "J", "J");
    return dm_at(m, i + 1) == 'J' ? i + 2 : i + 1;
}

/* S: silent in ISL and YSL; SUGAR X or S; SH X (S in Germanic SHEIM,
 * SHOEK, SHOLM, SHOLZ); SIO, SIA, SIAN S or X; a first SM, SN, SL, SW and
 * any SZ S or X; SCH by its Dutch and German forms, SCE, SCI and SCY S,
 * other SC SK; a French last S after AI or OI only the alternate's; S. */
static long dm_s(dmeta_t *m, long i)
{
    long last;
    last = m->n - 1;
    if (dm_is(m, i - 1, "ISL|YSL")) return i + 1;
    if (i == 0 && dm_is(m, i, "SUGAR")) {
        dm_add(m, "X", "S");
        return i + 1;
    }
    if (dm_is(m, i, "SH")) {
        if (dm_is(m, i + 1, "HEIM|HOEK|HOLM|HOLZ")) dm_add(m, "S", "S");
        else dm_add(m, "X", "X");
        return i + 2;
    }
    if (dm_is(m, i, "SIO|SIA") || dm_is(m, i, "SIAN")) {
        dm_add(m, "S", m->slavic ? "S" : "X");
        return i + 3;
    }
    if ((i == 0 && dm_is(m, i + 1, "M|N|L|W")) || dm_is(m, i + 1, "Z")) {
        dm_add(m, "S", "X");
        return dm_is(m, i + 1, "Z") ? i + 2 : i + 1;
    }
    if (dm_is(m, i, "SC")) {
        if (dm_at(m, i + 2) == 'H') {
            if (dm_is(m, i + 3, "OO|ER|EN|UY|ED|EM")) dm_add(m, dm_is(m, i + 3, "ER|EN") ? "X" : "SK", "SK");
            else if (i == 0 && !dm_vowel(m, 3) && dm_at(m, 3) != 'W') dm_add(m, "X", "S");
            else dm_add(m, "X", "X");
        } else if (dm_is(m, i + 2, "I|E|Y")) dm_add(m, "S", "S");
        else dm_add(m, "SK", "SK");
        return i + 3;
    }
    if (i == last && dm_is(m, i - 2, "AI|OI")) dm_add(m, "", "S");
    else dm_add(m, "S", "S");
    return dm_is(m, i + 1, "S|Z") ? i + 2 : i + 1;
}

/* W: WR is R; a first W before a vowel A or F, in WH A; a last W after a
 * vowel, -EWSKI, -OWSKI and German SCH- words only the alternate's F;
 * WICZ and WITZ TS or FX; else silent. */
static long dm_w(dmeta_t *m, long i)
{
    if (dm_is(m, i, "WR")) {
        dm_add(m, "R", "R");
        return i + 2;
    }
    if (i == 0 && (dm_vowel(m, i + 1) || dm_is(m, i, "WH"))) dm_add(m, "A", dm_vowel(m, i + 1) ? "F" : "A");
    if ((i == m->n - 1 && dm_vowel(m, i - 1)) || dm_is(m, i - 1, "EWSKI|EWSKY|OWSKI|OWSKY") || dm_is(m, 0, "SCH")) {
        dm_add(m, "", "F");
        return i + 1;
    }
    if (dm_is(m, i, "WICZ|WITZ")) {
        dm_add(m, "TS", "FX");
        return i + 4;
    }
    return i + 1;
}

/* One letter (or a few read together) of the word at i: where the next
 * letter is. */
static long dm_letter(dmeta_t *m, long i)
{
    long last;
    int c, next;
    last = m->n - 1;
    c = dm_at(m, i);
    next = dm_at(m, i + 1);
    switch (c) {
    case 'A': case 'E': case 'I': case 'O': case 'U': case 'Y':
        if (i == 0) dm_add(m, "A", "A");
        return i + 1;
    case 'B':
        dm_add(m, "P", "P");
        return next == 'B' ? i + 2 : i + 1;
    case 0xC7:                         /* Latin-1 C with cedilla */
        dm_add(m, "S", "S");
        return i + 1;
    case 0xD1:                         /* Latin-1 N with tilde */
        dm_add(m, "N", "N");
        return i + 1;
    case 'C': return dm_c(m, i);
    case 'D':
        if (dm_is(m, i, "DG")) {
            if (dm_is(m, i + 2, "I|E|Y")) {
                dm_add(m, "J", "J");
                return i + 3;
            }
            dm_add(m, "TK", "TK");
            return i + 2;
        }
        dm_add(m, "T", "T");
        return dm_is(m, i, "DT|DD") ? i + 2 : i + 1;
    case 'F': case 'V':
        dm_add(m, "F", "F");
        return next == c ? i + 2 : i + 1;
    case 'K': case 'Q':
        dm_add(m, "K", "K");
        return next == c ? i + 2 : i + 1;
    case 'N':
        dm_add(m, "N", "N");
        return next == 'N' ? i + 2 : i + 1;
    case 'G': return dm_g(m, i);
    case 'H':
        /* Kept first or between vowels, before a vowel. */
        if ((i == 0 || dm_vowel(m, i - 1)) && dm_vowel(m, i + 1)) {
            dm_add(m, "H", "H");
            return i + 2;
        }
        return i + 1;
    case 'J': return dm_j(m, i);
    case 'L':
        if (next == 'L') {
            /* Spanish -ILLO, -ILLA, -ALLE: only the primary's L. */
            if ((i == m->n - 3 && dm_is(m, i - 1, "ILLO|ILLA|ALLE")) ||
                ((dm_is(m, last - 1, "AS|OS") || dm_is(m, last, "A|O")) && dm_is(m, i - 1, "ALLE")))
                dm_add(m, "L", "");
            else dm_add(m, "L", "L");
            return i + 2;
        }
        dm_add(m, "L", "L");
        return i + 1;
    case 'M':
        dm_add(m, "M", "M");
        return (dm_is(m, i - 1, "UMB") && (i + 1 == last || dm_is(m, i + 2, "ER"))) || next == 'M' ? i + 2 : i + 1;
    case 'P':
        if (next == 'H') {
            dm_add(m, "F", "F");
            return i + 2;
        }
        dm_add(m, "P", "P");
        return dm_is(m, i + 1, "P|B") ? i + 2 : i + 1;
    case 'R':
        /* A French last R after IE (not in -MEIER, -MAIER): the alternate's. */
        if (i == last && !m->slavic && dm_is(m, i - 2, "IE") && !dm_is(m, i - 4, "ME|MA")) dm_add(m, "", "R");
        else dm_add(m, "R", "R");
        return next == 'R' ? i + 2 : i + 1;
    case 'S': return dm_s(m, i);
    case 'T':
        if (dm_is(m, i, "TION|TIA|TCH")) {
            dm_add(m, "X", "X");
            return i + 3;
        }
        if (dm_is(m, i, "TH") || dm_is(m, i, "TTH")) {
            if (dm_is(m, i + 2, "OM|AM") || dm_is(m, 0, "VAN |VON ") || dm_is(m, 0, "SCH")) dm_add(m, "T", "T");
            else dm_add(m, "0", "T");
            return i + 2;
        }
        dm_add(m, "T", "T");
        return dm_is(m, i + 1, "T|D") ? i + 2 : i + 1;
    case 'W': return dm_w(m, i);
    case 'X':
        /* Silent in a French last -IAUX, -EAUX, -AUX, -OUX. */
        if (!(i == last && (dm_is(m, i - 3, "IAU|EAU") || dm_is(m, i - 2, "AU|OU")))) dm_add(m, "KS", "KS");
        return dm_is(m, i + 1, "C|X") ? i + 2 : i + 1;
    case 'Z':
        if (next == 'H') {
            dm_add(m, "J", "J");
            return i + 2;
        }
        if (dm_is(m, i + 1, "ZO|ZI|ZA") || (m->slavic && i > 0 && dm_at(m, i - 1) != 'T')) dm_add(m, "S", "TS");
        else dm_add(m, "S", "S");
        return next == 'Z' ? i + 2 : i + 1;
    }
    return i + 1;
}

/* dmetaphone and dmetaphone_alt: the primary and the alternate code,
 * each at most four characters ('' for text without a coded letter). */
void db_double_metaphone(const db_text_t *text, char primary[5], char alternate[5])
{
    dmeta_t m;
    long i;
    memset(&m, 0, sizeof(m));
    m.w = (const unsigned char *)text->data;
    m.n = (long)c_length(text);
    for (i = 0; i < m.n && !m.slavic; i++)
        m.slavic = upper(m.w[i]) == 'W' || upper(m.w[i]) == 'K' || (dm_is(&m, i, "CZ"));
    i = 0;
    if (dm_is(&m, 0, "GN|KN|PN|WR|PS")) i = 1;
    if (dm_at(&m, 0) == 'X') {
        dm_add(&m, "S", "S");
        i = 1;
    }
    while ((m.length[0] < 4 || m.length[1] < 4) && i < m.n) i = dm_letter(&m, i);
    memcpy(primary, m.code[0], 5);
    memcpy(alternate, m.code[1], 5);
    primary[m.length[0] < 4 ? m.length[0] : 4] = '\0';
    alternate[m.length[1] < 4 ? m.length[1] : 4] = '\0';
}

/* ---- Daitch-Mokotoff soundex --------------------------------------------- */

/* A coding of the chart: one or two, each the code at the start of a
 * name, before a vowel and elsewhere, of one or two digits or X (not
 * coded). A vowel's first code is 0 or 1. */
typedef struct {
    int count;
    char code[2][3][3];
} dmk_codes_t;

static const dmk_codes_t dmk_codings[] = {
    {1, {{"0", "1", "X"}}}, {1, {{"0", "7", "X"}}}, {1, {{"0", "X", "X"}}},
    {2, {{"X", "X", "6"}, {"X", "X", "X"}}}, {1, {{"7", "7", "7"}}}, {1, {{"5", "54", "54"}}},
    {2, {{"5", "5", "5"}, {"4", "4", "4"}}}, {2, {{"5", "5", "5"}, {"45", "45", "45"}}}, {1, {{"4", "4", "4"}}},
    {1, {{"3", "3", "3"}}}, {1, {{"1", "1", "X"}}}, {1, {{"5", "5", "5"}}}, {1, {{"5", "5", "X"}}},
    {1, {{"1", "X", "X"}}}, {2, {{"1", "X", "X"}, {"4", "4", "4"}}}, {1, {{"8", "8", "8"}}},
    {1, {{"66", "66", "66"}}}, {1, {{"6", "6", "6"}}}, {2, {{"94", "94", "94"}, {"4", "4", "4"}}},
    {1, {{"9", "9", "9"}}}, {1, {{"2", "4", "4"}}}, {1, {{"2", "43", "43"}}}, {2, {{"3", "3", "3"}, {"4", "4", "4"}}}
};

enum {
    DMK_01X, DMK_07X, DMK_0XX, DMK_OGONEK, DMK_7, DMK_5_54, DMK_5_OR_4, DMK_5_OR_45, DMK_4, DMK_3, DMK_11X, DMK_5,
    DMK_55X, DMK_1XX, DMK_J, DMK_8, DMK_66, DMK_6, DMK_94_OR_4, DMK_9, DMK_2_4, DMK_2_43, DMK_3_OR_4
};

/* The chart's spellings by first letter, the longest first, each list
 * ending with the letter alone ('[' is A with ogonek, '\' E with ogonek,
 * ']' T with cedilla or comma below). */
typedef struct {
    const char *spelling;
    int coding;
} dmk_rule_t;

static const dmk_rule_t dmk_a[] = {{"AI", DMK_01X}, {"AJ", DMK_01X}, {"AY", DMK_01X}, {"AU", DMK_07X},
                                   {"A", DMK_0XX}};
static const dmk_rule_t dmk_b[] = {{"B", DMK_7}};
static const dmk_rule_t dmk_c[] = {{"CHS", DMK_5_54}, {"CSZ", DMK_4}, {"CZS", DMK_4}, {"CH", DMK_5_OR_4},
                                   {"CK", DMK_5_OR_45}, {"CZ", DMK_4}, {"CS", DMK_4}, {"C", DMK_5_OR_4}};
static const dmk_rule_t dmk_d[] = {{"DRZ", DMK_4}, {"DRS", DMK_4}, {"DSH", DMK_4}, {"DSZ", DMK_4}, {"DZH", DMK_4},
                                   {"DZS", DMK_4}, {"DS", DMK_4}, {"DZ", DMK_4}, {"DT", DMK_3}, {"D", DMK_3}};
static const dmk_rule_t dmk_e[] = {{"EI", DMK_01X}, {"EJ", DMK_01X}, {"EY", DMK_01X}, {"EU", DMK_11X},
                                   {"E", DMK_0XX}};
static const dmk_rule_t dmk_f[] = {{"FB", DMK_7}, {"F", DMK_7}};
static const dmk_rule_t dmk_g[] = {{"G", DMK_5}};
static const dmk_rule_t dmk_h[] = {{"H", DMK_55X}};
static const dmk_rule_t dmk_i[] = {{"IA", DMK_1XX}, {"IE", DMK_1XX}, {"IO", DMK_1XX}, {"IU", DMK_1XX},
                                   {"I", DMK_0XX}};
static const dmk_rule_t dmk_j[] = {{"J", DMK_J}};
static const dmk_rule_t dmk_k[] = {{"KS", DMK_5_54}, {"KH", DMK_5}, {"K", DMK_5}};
static const dmk_rule_t dmk_l[] = {{"L", DMK_8}};
static const dmk_rule_t dmk_m[] = {{"MN", DMK_66}, {"M", DMK_6}};
static const dmk_rule_t dmk_n[] = {{"NM", DMK_66}, {"N", DMK_6}};
static const dmk_rule_t dmk_o[] = {{"OI", DMK_01X}, {"OJ", DMK_01X}, {"OY", DMK_01X}, {"O", DMK_0XX}};
static const dmk_rule_t dmk_p[] = {{"PF", DMK_7}, {"PH", DMK_7}, {"P", DMK_7}};
static const dmk_rule_t dmk_q[] = {{"Q", DMK_5}};
static const dmk_rule_t dmk_r[] = {{"RZ", DMK_94_OR_4}, {"RS", DMK_94_OR_4}, {"R", DMK_9}};
static const dmk_rule_t dmk_s[] = {
    {"SCHTSCH", DMK_2_4}, {"SCHTSH", DMK_2_4}, {"SCHTCH", DMK_2_4}, {"SHTCH", DMK_2_4}, {"SHTSH", DMK_2_4},
    {"STSCH", DMK_2_4}, {"SHCH", DMK_2_4}, {"SCHT", DMK_2_43}, {"SCHD", DMK_2_43}, {"STCH", DMK_2_4},
    {"STRZ", DMK_2_4}, {"STRS", DMK_2_4}, {"STSH", DMK_2_4}, {"SZCZ", DMK_2_4}, {"SZCS", DMK_2_4},
    {"SCH", DMK_4}, {"SHT", DMK_2_43}, {"SZT", DMK_2_43}, {"SHD", DMK_2_43}, {"SZD", DMK_2_43}, {"SH", DMK_4},
    {"SC", DMK_2_4}, {"ST", DMK_2_43}, {"SD", DMK_2_43}, {"SZ", DMK_4}, {"S", DMK_4}};
static const dmk_rule_t dmk_t[] = {{"TTSCH", DMK_4}, {"TTCH", DMK_4}, {"TSCH", DMK_4}, {"TTSZ", DMK_4},
                                   {"TCH", DMK_4}, {"TRZ", DMK_4}, {"TRS", DMK_4}, {"TSH", DMK_4}, {"TTS", DMK_4},
                                   {"TTZ", DMK_4}, {"TZS", DMK_4}, {"TSZ", DMK_4}, {"TH", DMK_3}, {"TS", DMK_4},
                                   {"TC", DMK_4}, {"TZ", DMK_4}, {"T", DMK_3}};
static const dmk_rule_t dmk_u[] = {{"UI", DMK_01X}, {"UJ", DMK_01X}, {"UY", DMK_01X}, {"UE", DMK_01X},
                                   {"U", DMK_0XX}};
static const dmk_rule_t dmk_v[] = {{"V", DMK_7}};
static const dmk_rule_t dmk_w[] = {{"W", DMK_7}};
static const dmk_rule_t dmk_x[] = {{"X", DMK_5_54}};
static const dmk_rule_t dmk_y[] = {{"Y", DMK_1XX}};
static const dmk_rule_t dmk_z[] = {{"ZHDZH", DMK_2_4}, {"ZDZH", DMK_2_4}, {"ZSCH", DMK_4}, {"ZDZ", DMK_2_4},
                                   {"ZHD", DMK_2_43}, {"ZSH", DMK_4}, {"ZD", DMK_2_43}, {"ZH", DMK_4},
                                   {"ZS", DMK_4}, {"Z", DMK_4}};
static const dmk_rule_t dmk_a_ogonek[] = {{"[", DMK_OGONEK}};
static const dmk_rule_t dmk_e_ogonek[] = {{"\\", DMK_OGONEK}};
static const dmk_rule_t dmk_t_cedilla[] = {{"]", DMK_3_OR_4}};

static const dmk_rule_t *const dmk_rules[] = {
    dmk_a, dmk_b, dmk_c, dmk_d, dmk_e, dmk_f, dmk_g, dmk_h, dmk_i, dmk_j, dmk_k, dmk_l, dmk_m, dmk_n, dmk_o, dmk_p,
    dmk_q, dmk_r, dmk_s, dmk_t, dmk_u, dmk_v, dmk_w, dmk_x, dmk_y, dmk_z, dmk_a_ogonek, dmk_e_ogonek, dmk_t_cedilla
};

/* The character a code point reads as (0 for one not read). */
static int dmk_char(unsigned long c)
{
    static const char latin1[] = "AAAAAAECEEEEIIIIDNOOOOO\0OUUUUYDSAAAAAAECEEEEIIIIDNOOOOO\0OUUUUYDY";
    if (c >= 'a' && c <= 'z') return (int)c - 32;
    if (c >= 'A' && c <= 'Z') return (int)c;
    if (c >= 0xC0 && c <= 0xFF) return latin1[c - 0xC0];
    if (c == 0x104 || c == 0x105) return '[';
    if (c == 0x118 || c == 0x119) return '\\';
    if (c == 0x162 || c == 0x163 || c == 0x21A || c == 0x21B) return ']';
    return 0;
}

/* The longest spelling of the chart the characters start with: how many
 * it takes, its codings in *out. */
static size_t dmk_letter(const unsigned char *chars, size_t n, const dmk_codes_t **out)
{
    const dmk_rule_t *rule;
    size_t k;
    for (rule = dmk_rules[chars[0] - 'A'];; rule++) {
        for (k = 1; rule->spelling[k] && k < n && chars[k] == (unsigned char)rule->spelling[k]; k++) continue;
        if (!rule->spelling[k]) break;
    }
    *out = &dmk_codings[rule->coding];
    return k;
}

/* A node of the tree of codes: the digits so far; the digits (or X) that
 * reached it at the letter before and at this one, and the codes used
 * (1 before a vowel, 2 elsewhere, 0 at the start), turned over when a
 * new letter first touches it. */
typedef struct {
    char digits[6];
    char length, leaf, came_kind, got_kind;
    char came[2], got[2];
    int stamp;
    int child[10];                     /* node + 1, 0 for none */
} dmk_node_t;

#define DMK_ROOM 64                    /* nodes, leaves and codes kept on the stack */

typedef struct {
    db_t *db;
    dmk_node_t *nodes, first_nodes[DMK_ROOM];
    size_t count, room;
    int *leaves[2], first_leaves[2][DMK_ROOM];   /* this letter's and the next letter's leaves */
    size_t leaf_count[2], leaf_room[2];
    int turn;                          /* leaves[turn] are the next letter's */
    char *done, first_done[6 * DMK_ROOM];         /* complete codes, six digits each */
    size_t done_count, done_room;
    int failed;
} dmk_tree_t;

/* Room for need items of size bytes in list, which holds *room of them:
 * a bigger block of the heap's once the first (first) is full. */
static void *dmk_grow(dmk_tree_t *k, void *list, const void *first, size_t size, size_t *room, size_t need)
{
    void *bigger;
    size_t room2;
    if (need <= *room) return list;
    for (room2 = *room * 2; room2 < need; room2 *= 2) continue;
    bigger = db_alloc(k->db, room2 * size);
    if (!bigger) {
        k->failed = 1;
        return list;
    }
    memcpy(bigger, list, *room * size);
    if (list != first) db_free(k->db, list);
    *room = room2;
    return bigger;
}

static int dmk_new(dmk_tree_t *k)
{
    k->nodes = (dmk_node_t *)dmk_grow(k, k->nodes, k->first_nodes, sizeof(*k->nodes), &k->room, k->count + 1);
    if (k->failed) return -1;
    memset(&k->nodes[k->count], 0, sizeof(*k->nodes));
    memset(k->nodes[k->count].digits, '0', 6);
    return (int)k->count++;
}

static void dmk_touch(dmk_tree_t *k, int node, int letter)
{
    dmk_node_t *x;
    x = &k->nodes[node];
    if (x->stamp >= letter) return;
    x->came[0] = x->got[0];
    x->came[1] = x->got[1];
    x->got[0] = x->got[1] = 0;
    x->came_kind = x->got_kind;
    x->got_kind = 0;
    x->leaf = 0;
    x->stamp = letter;
}

static void dmk_leaf(dmk_tree_t *k, int node)
{
    int t;
    if (k->nodes[node].leaf) return;
    k->nodes[node].leaf = 1;
    t = k->turn;
    k->leaves[t] = (int *)dmk_grow(k, k->leaves[t], k->first_leaves[t], sizeof(int), &k->leaf_room[t],
                                   k->leaf_count[t] + 1);
    if (!k->failed) k->leaves[t][k->leaf_count[t]++] = node;
}

/* The node one digit on, made if it is new; -1 once its code is
 * complete (six digits, kept as found the first time). */
static int dmk_child(dmk_tree_t *k, int node, char digit)
{
    int c;
    c = k->nodes[node].child[digit - '0'] - 1;
    if (c >= 0) return k->nodes[c].length < 6 ? c : -1;
    c = dmk_new(k);
    if (c < 0) return -1;
    memcpy(k->nodes[c].digits, k->nodes[node].digits, 6);
    k->nodes[c].length = k->nodes[node].length;
    k->nodes[c].digits[(int)k->nodes[c].length++] = digit;
    k->nodes[node].child[digit - '0'] = c + 1;
    if (k->nodes[c].length < 6) return c;
    k->done = (char *)dmk_grow(k, k->done, k->first_done, 6, &k->done_room, k->done_count + 1);
    if (!k->failed) memcpy(k->done + 6 * k->done_count++, k->nodes[c].digits, 6);
    return -1;
}

/* The code's digits from digit on, for a coding of a vowel (sound 1) or
 * a consonant (2) used as kind says (what follows the letter). A digit
 * the letter before ended in is not written again, unless an X stood
 * between them on another way here. */
static void dmk_step(dmk_tree_t *k, int node, int letter, int sound, int kind, const char *code, int digit)
{
    int reached[2], count, r;
    char d;
    dmk_node_t *x;
    dmk_touch(k, node, letter);
    x = &k->nodes[node];
    if (x->came_kind && !(x->came_kind & sound)) return;
    d = code[digit];
    count = 0;
    if (d == 'X' || (digit == 0 && (x->came[0] == d || x->came[1] == d))) reached[count++] = node;
    if (d != 'X' && (digit > 0 || x->came[0] != d || x->came[1])) {
        int c;
        c = dmk_child(k, node, d);
        if (k->failed) return;
        if (c >= 0) {
            dmk_touch(k, c, letter);
            reached[count++] = c;
        }
    }
    /* Each way on reads the code one digit further than the one before
     * it, as the module does: reached both again and anew at a two-digit
     * code's first digit, the new node ends there. */
    for (r = 0; r < count; r++) {
        x = &k->nodes[reached[r]];
        x->got_kind = (char)(x->got_kind | kind);
        if (!x->got[0]) x->got[0] = d;
        else if (x->got[0] != d) x->got[1] = d;
        if (digit + 1 + r < 3 && code[digit + 1 + r])
            dmk_step(k, reached[r], letter, sound, kind, code, digit + 1 + r);
        else dmk_leaf(k, reached[r]);
        if (k->failed) return;
    }
}

/* daitch_mokotoff(text): every code of the name, six digits each, in the
 * module's order; NULL when no character is coded. */
db_status_t db_daitch_mokotoff(db_stmt_t *s, const db_text_t *text, db_value_t *out)
{
    static const dmk_codes_t end = {1, {{"X", "X", "X"}}};
    dmk_tree_t k;
    unsigned char first_chars[256], *chars;
    db_value_t first_elements[DMK_ROOM], *elements;
    size_t n, at, size, i, used, next_used;
    const dmk_codes_t *codes, *next;
    db_status_t status;
    int letter, a, b;
    db_value_clear(out);
    size = c_length(text);
    chars = size < sizeof(first_chars) ? first_chars : (unsigned char *)db_alloc(s->db, size + 1);
    if (!chars) return db_alloc_error(s->db);
    for (n = at = 0; at < size;) {
        unsigned long c;
        int read;
        c = (unsigned char)text->data[at];
        if (c < 0x80) at++;
        else c = db_utf8_next(text, &at);
        read = dmk_char(c);
        if (read) chars[n++] = (unsigned char)read;
    }
    if (!n) {
        if (chars != first_chars) db_free(s->db, chars);
        return DB_OK;
    }
    k.db = s->db;
    k.nodes = k.first_nodes;
    k.leaves[0] = k.first_leaves[0];
    k.leaves[1] = k.first_leaves[1];
    k.done = k.first_done;
    k.count = k.done_count = k.leaf_count[1] = 0;
    k.room = k.done_room = k.leaf_room[0] = k.leaf_room[1] = DMK_ROOM;
    k.turn = 0;
    k.failed = 0;
    k.leaves[0][0] = dmk_new(&k);
    k.leaf_count[0] = 1;
    next = NULL;
    used = dmk_letter(chars, n, &codes);
    for (at = used, letter = 0; !k.failed && used && k.leaf_count[k.turn]; letter++) {
        int from;
        next_used = at < n ? dmk_letter(chars + at, n - at, &next) : 0;
        from = k.turn;
        k.turn = !from;
        k.leaf_count[k.turn] = 0;
        for (i = 0; i < k.leaf_count[from] && !k.failed; i++)
            for (a = 0; a < codes->count; a++) {
                const dmk_codes_t *after;
                int sound;
                after = next_used ? next : &end;
                sound = codes->code[a][0][0] > '1' ? 2 : 1;
                for (b = 0; b < after->count && !k.failed; b++) {
                    int kind;
                    kind = letter == 0 ? 0 : after->code[b][0][0] <= '1' ? 1 : 2;
                    dmk_step(&k, k.leaves[from][i], letter, sound, kind, codes->code[a][kind], 0);
                }
            }
        codes = next;
        used = next_used;
        at += next_used;
    }
    status = k.failed ? db_alloc_error(s->db) : DB_OK;
    used = k.done_count + k.leaf_count[k.turn];
    elements = used <= DMK_ROOM ? first_elements : (db_value_t *)db_alloc(s->db, used * sizeof(*elements));
    if (status == DB_OK && !elements) status = db_alloc_error(s->db);
    for (i = 0; status == DB_OK && i < used; i++) {
        memset(&elements[i], 0, sizeof(elements[i]));
        elements[i].type = DB_TEXT;
        elements[i].u.basic.text.data = i < k.done_count ? k.done + 6 * i
                                                         : k.nodes[k.leaves[k.turn][i - k.done_count]].digits;
        elements[i].u.basic.text.size = 6;
    }
    if (status == DB_OK) status = db_collection_pack(s->db, s, DB_ARRAY + DB_TEXT, elements, used, out);
    if (elements != first_elements) db_free(s->db, elements);
    if (chars != first_chars) db_free(s->db, chars);
    if (k.nodes != k.first_nodes) db_free(s->db, k.nodes);
    if (k.leaves[0] != k.first_leaves[0]) db_free(s->db, k.leaves[0]);
    if (k.leaves[1] != k.first_leaves[1]) db_free(s->db, k.leaves[1]);
    if (k.done != k.first_done) db_free(s->db, k.done);
    return status;
}
