/* Compound statements in scripts: BEGIN ... END keeps its semicolons. */
#include "script.h"

#include <string.h>


void script_block_word(script_block_t *b)
{
    const char *w;
    b->word[b->length < sizeof(b->word) ? b->length : sizeof(b->word) - 1] = '\0';
    w = b->word;
    if (b->length && b->length < sizeof(b->word)) {
        if (!b->words) b->begin = !strcmp(w, "begin");
        else if (b->begin && b->words < 3) {
            /* BEGIN [NOT] ATOMIC opens a block the BEGIN already began;
             * BEGIN [UNLOGGED | LOGGED | COUNTER] BATCH a CQL batch. */
            if (!strcmp(w, "atomic") && (b->words == 1 || b->begin == 2)) {
                b->routine = 1;
                b->depth = 1;
            } else if (!strcmp(w, "batch") && (b->words == 1 || b->begin == 3)) b->batch = 1;
            else if (b->words == 1 && !strcmp(w, "not")) b->begin = 2;
            else if (b->words == 1 && (!strcmp(w, "unlogged") || !strcmp(w, "logged") || !strcmp(w, "counter")))
                b->begin = 3;
            b->begin = b->routine || b->batch || b->words == 1 ? b->begin : 0;
        }
        if (b->batch == 1) {
            if (b->after_apply && !strcmp(w, "batch") && b->words > 2) b->batch = 2;
            b->after_apply = !strcmp(w, "apply");
        }
        if (!b->words) b->create = !strcmp(w, "create");
        else if (b->words == 1 && b->create && !strcmp(w, "module")) b->module = 1;
        else if (b->words < 4 && b->create &&
                 (!strcmp(w, "procedure") || !strcmp(w, "function") || !strcmp(w, "trigger"))) b->routine = 1;
        if (b->module == 1 && b->after_end && !strcmp(w, "module")) b->module = 2;
        b->after_end = !strcmp(w, "end");
        b->words++;
        if (b->ended == 2) {
            b->ended = 0;
            if (!strcmp(w, "case")) { b->length = 0; return; }
        } else if (b->ended == 1) {
            b->ended = 0;
            if (strcmp(w, "if") && strcmp(w, "loop") && strcmp(w, "while") && strcmp(w, "repeat") &&
                strcmp(w, "for") && b->depth) b->depth--;
        }
        if (b->routine && !strcmp(w, "begin")) b->depth++;
        else if (b->depth && !strcmp(w, "case")) b->cases++;
        else if (b->depth && !strcmp(w, "end")) {
            if (b->cases) { b->cases--; b->ended = 2; }
            else b->ended = 1;
        }
    } else if (b->length) b->words++;
    b->length = 0;
}

/* At a semicolon: whether a block is still open. */
int script_block_open(script_block_t *b)
{
    script_block_word(b);
    if (b->module) return b->module == 1;
    if (b->batch) return b->batch == 1;
    if (b->ended == 1 && b->depth) b->depth--;
    b->ended = 0;
    return b->depth != 0;
}

void script_block_char(script_block_t *b, int ch)
{
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_') {
        if (b->length < sizeof(b->word)) b->word[b->length] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
        b->length++;
    } else script_block_word(b);
}


/* "DELIMITER" and a blank at a statement's start: a MySQL client command. */
static int delimiter_command(const char *buffer, size_t used)
{
    static const char word[] = "delimiter";
    size_t i, k;
    for (i = 0; i < used && (buffer[i] == ' ' || buffer[i] == '\t' || buffer[i] == '\r' || buffer[i] == '\n'); i++) {}
    for (k = 0; k < 9 && i < used; k++, i++)
        if (buffer[i] != word[k] && buffer[i] != word[k] - 32) return 0;
    if (k < 9 || i >= used || (buffer[i] != ' ' && buffer[i] != '\t')) return 0;
    return 1;
}

void script_scan_init(script_scan_t *s)
{
    memset(s, 0, sizeof(*s));
    strcpy(s->delimiter, ";");
    s->delimiter_length = 1;
}

void script_scan_next(script_scan_t *s)
{
    s->meaningful = 0;
    s->parens = 0;
    memset(&s->block, 0, sizeof(s->block));
}

int script_scan_pending(const script_scan_t *s)
{
    return s->meaningful || s->quote || s->comment == 2 || s->dollar_length;
}

static int identifier_byte(int ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' ||
           ch == '$' || ch >= 0x80;
}

/* The buffer ends with a dollar quote's opening delimiter, $tag$: its
 * length (0: none). The tag is empty or an identifier not starting with
 * a digit; the $ before it does not continue an identifier. */
static size_t dollar_opening(const char *buffer, size_t used)
{
    size_t j;
    int ch;
    j = used - 1;
    while (j > 0) {
        ch = (unsigned char)buffer[j - 1];
        if (ch == '$') break;
        if (!identifier_byte(ch)) return 0;
        j--;
    }
    if (j == 0) return 0;
    j--;                                /* The opening $. */
    if (used - j > 63) return 0;
    if (used - j > 2 && buffer[j + 1] >= '0' && buffer[j + 1] <= '9') return 0;
    if (j > 0 && identifier_byte((unsigned char)buffer[j - 1])) return 0;
    return used - j;
}

int script_scan_delimiter(script_scan_t *s, const char *buffer, size_t used)
{
    size_t i, n;
    char out[sizeof(s->delimiter)];
    for (i = 0; i < used && (buffer[i] == ' ' || buffer[i] == '\t' || buffer[i] == '\r' || buffer[i] == '\n'); i++) {}
    i += 9;
    while (i < used && (buffer[i] == ' ' || buffer[i] == '\t')) i++;
    for (n = 0; i < used && n + 1 < sizeof(out) && buffer[i] != ' ' && buffer[i] != '\t' && buffer[i] != '\r' &&
                buffer[i] != '\n'; i++)
        out[n++] = buffer[i];
    out[n] = '\0';
    s->command = 0;
    script_scan_next(s);
    if (!n) return 0;
    memcpy(s->delimiter, out, n + 1);
    s->delimiter_length = n;
    return 1;
}

int script_scan_char(script_scan_t *s, const char *buffer, size_t used, int backslashes)
{
    int ch, before, result;
    ch = (unsigned char)buffer[used - 1];
    result = SCRIPT_MORE;
    before = s->meaningful;
    if (s->command) {
        /* DELIMITER x: the rest of the line names the terminator. */
        s->previous = ch;
        return ch == '\n' ? SCRIPT_DELIMITER : SCRIPT_MORE;
    }
    if (s->comment == 1) { if (ch == '\n') s->comment = 0; }
    else if (s->comment == 2) {
        /* Bracketed comments nest. MySQL's executable comment, slash
         * star bang, holds SQL: the statement has content. */
        if (s->opened && ch == '!' && s->depth == 1) s->meaningful = 1;
        s->opened = 0;
        if (s->previous == '/' && ch == '*') { s->depth++; ch = 0; }
        else if (s->previous == '*' && ch == '/' && !--s->depth) { s->comment = 0; ch = 0; }
        else if (s->previous == '*' && ch == '/') ch = 0;
    }
    else if (s->quote != 0) {
        /* After SET sql_mode (MySQL) a backslash escapes the next
         * character of a string. */
        if (s->escaped) s->escaped = 0;
        else if (ch == '\\' && s->quote != '`' && (backslashes || s->estring)) s->escaped = 1;
        else if (ch == s->quote) s->quote = s->estring = 0;
    }
    else if (s->dollar_length) {
        /* A dollar quote ends at its own delimiter. */
        if (ch == '$' && used - s->dollar_open >= s->dollar_length &&
            !memcmp(buffer + used - s->dollar_length, s->dollar, s->dollar_length))
            s->dollar_length = 0;
    }
    else if (s->previous == '-' && ch == '-') { s->comment = 1; s->meaningful = s->previous_meaningful; }
    else if (s->previous == '/' && ch == '*') {
        s->comment = 2; s->depth = 1; s->meaningful = s->previous_meaningful; ch = 0; s->opened = 1;
    }
    else if ((ch == ' ' || ch == '\t') && delimiter_command(buffer, used)) s->command = 1;
    else if (ch == '\'' || ch == '"' || ch == '`') {
        /* PostgreSQL's E'...' reads backslash escapes. */
        s->estring = ch == '\'' && (s->previous == 'E' || s->previous == 'e') &&
                     (used < 3 || !identifier_byte((unsigned char)buffer[used - 3]));
        s->quote = ch;
        s->meaningful = 1;
        script_block_word(&s->block);
    }
    else if (ch == '$' && s->delimiter_length == 1 && s->delimiter[0] == ';' &&
             (s->dollar_length = dollar_opening(buffer, used)) != 0) {
        /* PostgreSQL's $tag$ ... $tag$: semicolons inside are text. */
        memcpy(s->dollar, buffer + used - s->dollar_length, s->dollar_length);
        s->dollar_open = used;
        s->meaningful = 1;
        script_block_word(&s->block);
    }
    else if (s->delimiter_length != 1 || s->delimiter[0] != ';' ?
             used >= s->delimiter_length && !memcmp(buffer + used - s->delimiter_length, s->delimiter, s->delimiter_length) :
             ch == ';' && !script_block_open(&s->block)) {
        /* The terminator ends the statement; ";" not inside a block. */
        result = SCRIPT_STATEMENT;
    } else {
        script_block_char(&s->block, ch);
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n' && ch != '\f') s->meaningful = 1;
        if (ch == '(') s->parens++;
        else if (ch == ')' && s->parens) s->parens--;
    }
    s->previous = ch;
    s->previous_meaningful = before;
    return result;
}
