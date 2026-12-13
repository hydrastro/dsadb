/* Compound statements in scripts: BEGIN ... END keeps its semicolons. */
#include "script.h"

#include <string.h>


void script_block_word(script_block_t *b)
{
    const char *w;
    b->word[b->length < sizeof(b->word) ? b->length : sizeof(b->word) - 1] = '\0';
    w = b->word;
    if (b->length && b->length < sizeof(b->word)) {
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

