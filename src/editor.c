/* A line editor for terminals (see editor.h): the terminal in raw mode
 * while a line is edited, the line drawn again after each key, wrapped
 * at the terminal's width. */
#define _POSIX_C_SOURCE 200809L
#include "editor.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define HISTORY_LIMIT 1000
#define LIST_ASK 100               /* More candidates than this: ask before listing them. */

/* What one drawing writes, gathered for a single write. */
typedef struct out {
    char *data;
    size_t used, capacity;
} out_t;

typedef struct candidates {
    char **items;
    size_t count, capacity;
} candidates_t;

struct editor {
    int in, out;
    struct termios terminal;        /* As it was before raw mode. */
    int raw;
    char *buf;                      /* The line, NUL-terminated. */
    size_t len, cap, pos;
    const char *prompt;
    int cursor_row;                 /* Rows the cursor was below the first, as last drawn. */
    char **history;
    size_t count, capacity, limit, index;
    char *saved;                    /* The line typed before history was browsed. */
    char *killed;                   /* What Ctrl-K, Ctrl-U and Ctrl-W took, for Ctrl-Y. */
    int tabs;                       /* Tab presses in a row. */
    editor_complete_fn complete;
    void *complete_user;
    editor_highlight_fn highlight;
    void *highlight_user;
    const char *const *colors;
    int color_count;
    unsigned char *classes;
    size_t classes_cap;
    int searching, search_failed;   /* Ctrl-R: reverse incremental search. */
    char query[256];
    size_t query_len, match;
    char *before_search;
    char search_prompt[320];
};

/* ---- characters --------------------------------------------------------- */

size_t editor_utf8(const char *s, size_t n, unsigned long *c)
{
    const unsigned char *u;
    size_t k, len;
    u = (const unsigned char *)s;
    if (!n) { *c = 0; return 0; }
    if (u[0] < 0x80) { *c = u[0]; return 1; }
    if ((u[0] & 0xE0) == 0xC0) { len = 2; *c = u[0] & 0x1F; }
    else if ((u[0] & 0xF0) == 0xE0) { len = 3; *c = u[0] & 0x0F; }
    else if ((u[0] & 0xF8) == 0xF0) { len = 4; *c = u[0] & 0x07; }
    else { *c = 0xFFFD; return 1; }
    if (len > n) { *c = 0xFFFD; return 1; }
    for (k = 1; k < len; k++) {
        if ((u[k] & 0xC0) != 0x80) { *c = 0xFFFD; return 1; }
        *c = (*c << 6) | (u[k] & 0x3F);
    }
    return len;
}

int editor_char_width(unsigned long c)
{
    if (c == 0) return 0;
    if (c < 0x300) return 1;
    /* Combining marks, zero-width spaces and joiners, variation selectors. */
    if ((c >= 0x300 && c <= 0x36F) || (c >= 0x483 && c <= 0x489) || (c >= 0x591 && c <= 0x5BD) ||
        (c >= 0x610 && c <= 0x61A) || (c >= 0x64B && c <= 0x65F) || (c >= 0x1AB0 && c <= 0x1AFF) ||
        (c >= 0x1DC0 && c <= 0x1DFF) || (c >= 0x200B && c <= 0x200F) || (c >= 0x20D0 && c <= 0x20FF) ||
        (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xFE20 && c <= 0xFE2F) || c == 0xFEFF ||
        (c >= 0xE0100 && c <= 0xE01EF))
        return 0;
    /* East Asian wide and fullwidth, emoji. */
    if ((c >= 0x1100 && c <= 0x115F) || (c >= 0x2E80 && c <= 0x303E) || (c >= 0x3041 && c <= 0x33FF) ||
        (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xA000 && c <= 0xA4CF) ||
        (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE4F) ||
        (c >= 0xFF00 && c <= 0xFF60) || (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x1F300 && c <= 0x1F64F) ||
        (c >= 0x1F900 && c <= 0x1F9FF) || (c >= 0x20000 && c <= 0x3FFFD))
        return 2;
    return 1;
}

/* An escape sequence at s: its length (0: none). */
static size_t escape_length(const char *s, size_t n)
{
    size_t i;
    if (n < 2 || s[0] != 27) return 0;
    if (s[1] != '[') return 2;
    for (i = 2; i < n; i++)
        if ((unsigned char)s[i] >= 0x40 && (unsigned char)s[i] <= 0x7E) return i + 1;
    return n;
}

size_t editor_text_width(const char *s, size_t n)
{
    size_t i, k, width;
    unsigned long c;
    width = 0;
    for (i = 0; i < n; i += k) {
        k = escape_length(s + i, n - i);
        if (k) continue;
        k = editor_utf8(s + i, n - i, &c);
        width += (size_t)editor_char_width(c);
    }
    return width;
}

int editor_columns(int fd)
{
    struct winsize ws;
    const char *env;
    if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    env = getenv("COLUMNS");
    if (env && atoi(env) > 0) return atoi(env);
    return 80;
}

int editor_rows(int fd)
{
    struct winsize ws;
    const char *env;
    if (ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) return ws.ws_row;
    env = getenv("LINES");
    if (env && atoi(env) > 0) return atoi(env);
    return 24;
}

/* ---- the terminal ----------------------------------------------------------- */

static int raw_on(editor_t *e)
{
    struct termios raw;
    if (e->raw) return 1;
    if (tcgetattr(e->in, &e->terminal) != 0) return 0;
    raw = e->terminal;
    raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_cflag |= CS8;
    raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    /* TCSADRAIN, not TCSAFLUSH: what was typed ahead stays. */
    if (tcsetattr(e->in, TCSADRAIN, &raw) != 0) return 0;
    e->raw = 1;
    return 1;
}

static void raw_off(editor_t *e)
{
    if (!e->raw) return;
    (void)tcsetattr(e->in, TCSADRAIN, &e->terminal);
    e->raw = 0;
}

static void write_all(int fd, const char *s, size_t n)
{
    ssize_t k;
    while (n) {
        k = write(fd, s, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return;
        s += k;
        n -= (size_t)k;
    }
}

/* A byte typed: -1 at the end of input, -2 when timeout ms (0 or more)
 * passed with none. */
static int read_byte(editor_t *e, int timeout)
{
    unsigned char c;
    ssize_t n;
    if (timeout >= 0) {
        struct pollfd p;
        int r;
        p.fd = e->in;
        p.events = POLLIN;
        p.revents = 0;
        do r = poll(&p, 1, timeout); while (r < 0 && errno == EINTR);
        if (r == 0) return -2;
        if (r < 0) return -1;
    }
    for (;;) {
        n = read(e->in, &c, 1);
        if (n == 1) return c;
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
}

static void out_put(out_t *o, const char *s, size_t n)
{
    char *grown;
    size_t want;
    if (o->used + n > o->capacity) {
        want = o->capacity ? o->capacity : 1024;
        while (want < o->used + n) want *= 2;
        grown = (char *)realloc(o->data, want);
        if (!grown) return;
        o->data = grown;
        o->capacity = want;
    }
    memcpy(o->data + o->used, s, n);
    o->used += n;
}

static void out_str(out_t *o, const char *s)
{
    out_put(o, s, strlen(s));
}

/* ESC [ n final, as a cursor movement. */
static void out_move(out_t *o, int n, int final)
{
    char seq[24];
    if (n <= 0) return;
    sprintf(seq, "\033[%d%c", n, final);
    out_str(o, seq);
}

/* ---- the open editor ------------------------------------------------------------ */

editor_t *editor_open(int in, int out)
{
    editor_t *e;
    if (!isatty(in)) return NULL;
    e = (editor_t *)calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->in = in;
    e->out = out;
    e->limit = HISTORY_LIMIT;
    e->cap = 256;
    e->buf = (char *)malloc(e->cap);
    if (!e->buf) { free(e); return NULL; }
    e->buf[0] = '\0';
    return e;
}

void editor_close(editor_t *e)
{
    size_t i;
    if (!e) return;
    raw_off(e);
    for (i = 0; i < e->count; i++) free(e->history[i]);
    free(e->history);
    free(e->buf);
    free(e->saved);
    free(e->killed);
    free(e->classes);
    free(e->before_search);
    free(e);
}

void editor_set_complete(editor_t *e, editor_complete_fn fn, void *user)
{
    e->complete = fn;
    e->complete_user = user;
}

void editor_set_highlight(editor_t *e, editor_highlight_fn fn, void *user, const char *const *colors, int count)
{
    e->highlight = fn;
    e->highlight_user = user;
    e->colors = colors;
    e->color_count = count;
}

/* ---- the line -------------------------------------------------------------------- */

static int line_room(editor_t *e, size_t more)
{
    char *grown;
    size_t want;
    if (e->len + more + 1 <= e->cap) return 1;
    want = e->cap * 2;
    while (want < e->len + more + 1) want *= 2;
    grown = (char *)realloc(e->buf, want);
    if (!grown) return 0;
    e->buf = grown;
    e->cap = want;
    return 1;
}

static void line_set(editor_t *e, const char *text)
{
    size_t n;
    n = strlen(text);
    e->len = 0;
    if (!line_room(e, n)) n = 0;
    memcpy(e->buf, text, n);
    e->len = e->pos = n;
    e->buf[n] = '\0';
}

static void insert(editor_t *e, const char *s, size_t n)
{
    if (!n || !line_room(e, n)) return;
    memmove(e->buf + e->pos + n, e->buf + e->pos, e->len - e->pos + 1);
    memcpy(e->buf + e->pos, s, n);
    e->pos += n;
    e->len += n;
}

/* The bytes from..to go; kill: kept for Ctrl-Y. */
static void erase(editor_t *e, size_t from, size_t to, int kill)
{
    if (to <= from) return;
    if (kill) {
        char *copy;
        copy = (char *)malloc(to - from + 1);
        if (copy) {
            memcpy(copy, e->buf + from, to - from);
            copy[to - from] = '\0';
            free(e->killed);
            e->killed = copy;
        }
    }
    memmove(e->buf + from, e->buf + to, e->len - to + 1);
    e->len -= to - from;
    if (e->pos >= to) e->pos -= to - from;
    else if (e->pos > from) e->pos = from;
}

static size_t char_before(const editor_t *e, size_t pos)
{
    if (!pos) return 0;
    pos--;
    while (pos && ((unsigned char)e->buf[pos] & 0xC0) == 0x80) pos--;
    /* Combining marks go with the character before them. */
    if (pos) {
        unsigned long c;
        editor_utf8(e->buf + pos, e->len - pos, &c);
        if (!editor_char_width(c) && c != 0) return char_before(e, pos);
    }
    return pos;
}

static size_t char_after(const editor_t *e, size_t pos)
{
    unsigned long c;
    if (pos >= e->len) return e->len;
    pos += editor_utf8(e->buf + pos, e->len - pos, &c);
    while (pos < e->len) {
        size_t k;
        k = editor_utf8(e->buf + pos, e->len - pos, &c);
        if (editor_char_width(c) || c == 0) break;
        pos += k;
    }
    return pos;
}

static int word_byte(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c >= 0x80;
}

static size_t word_before(const editor_t *e, size_t pos)
{
    while (pos && !word_byte((unsigned char)e->buf[pos - 1])) pos--;
    while (pos && word_byte((unsigned char)e->buf[pos - 1])) pos--;
    return pos;
}

static size_t word_after(const editor_t *e, size_t pos)
{
    while (pos < e->len && !word_byte((unsigned char)e->buf[pos])) pos++;
    while (pos < e->len && word_byte((unsigned char)e->buf[pos])) pos++;
    return pos;
}

/* ---- drawing --------------------------------------------------------------------- */

static const char *shown_prompt(editor_t *e)
{
    if (!e->searching) return e->prompt;
    sprintf(e->search_prompt, "(%sreverse-i-search)`%.*s': ", e->search_failed ? "failed " : "",
            (int)e->query_len, e->query);
    return e->search_prompt;
}

/* The prompt and the line again, from the row the line began on; the
 * cursor where pos is. */
static void refresh(editor_t *e)
{
    out_t o;
    const char *prompt;
    size_t i, k, prompt_width;
    int cols, row, col, cursor_row, cursor_col, shade, w;
    unsigned long c;
    memset(&o, 0, sizeof(o));
    cols = editor_columns(e->out);
    prompt = shown_prompt(e);
    prompt_width = editor_text_width(prompt, strlen(prompt));
    out_move(&o, e->cursor_row, 'A');
    out_str(&o, "\r\033[J");
    out_str(&o, prompt);
    row = (int)(prompt_width / (size_t)cols);
    col = (int)(prompt_width % (size_t)cols);
    if (row && !col) { row--; col = cols; }
    cursor_row = row;
    cursor_col = col;
    shade = 0;
    if (e->highlight && e->len && !e->searching) {
        if (e->classes_cap < e->len) {
            unsigned char *grown;
            grown = (unsigned char *)realloc(e->classes, e->len);
            if (grown) {
                e->classes = grown;
                e->classes_cap = e->len;
            }
        }
        if (e->classes_cap >= e->len) {
            memset(e->classes, 0, e->len);
            e->highlight(e->highlight_user, e->buf, e->len, e->classes);
        }
    }
    for (i = 0; i <= e->len; i += k) {
        if (i == e->pos) { cursor_row = row; cursor_col = col; }
        if (i == e->len) break;
        k = editor_utf8(e->buf + i, e->len - i, &c);
        if (e->highlight && !e->searching && e->classes_cap >= e->len && e->classes[i] != shade) {
            shade = e->classes[i];
            out_str(&o, "\033[0m");
            if (shade > 0 && shade <= e->color_count) out_str(&o, e->colors[shade - 1]);
        }
        if (c == '\n') {
            out_str(&o, "\r\n");
            row++;
            col = 0;
            continue;
        }
        w = editor_char_width(c);
        if (c < 32 || c == 127) {
            /* A tab or another control character takes one cell. */
            w = 1;
            if (col + w > cols) { row++; col = 0; }
            out_put(&o, c == '\t' ? " " : "?", 1);
            col += w;
            continue;
        }
        if (col + w > cols) { row++; col = 0; }
        out_put(&o, e->buf + i, k);
        col += w;
    }
    if (shade) out_str(&o, "\033[0m");
    /* At the right margin the cursor belongs at the next row's start. */
    if (cursor_col >= cols) { cursor_row++; cursor_col = 0; }
    if (col >= cols && cursor_row > row) {
        out_str(&o, "\r\n");
        row++;
        col = 0;
    }
    out_move(&o, row - cursor_row, 'A');
    out_str(&o, "\r");
    out_move(&o, cursor_col, 'C');
    e->cursor_row = cursor_row;
    write_all(e->out, o.data, o.used);
    free(o.data);
}

/* The cursor below the line, the line left as it is. */
static void leave_line(editor_t *e)
{
    e->pos = e->len;
    refresh(e);
    write_all(e->out, "\r\n", 2);
    e->cursor_row = 0;
}

/* ---- history -------------------------------------------------------------------------- */

void editor_history_limit(editor_t *e, size_t limit)
{
    e->limit = limit ? limit : 1;
    while (e->count > e->limit) {
        free(e->history[0]);
        memmove(e->history, e->history + 1, (e->count - 1) * sizeof(char *));
        e->count--;
    }
}

void editor_history_add(editor_t *e, const char *entry)
{
    char *copy;
    size_t n;
    if (!e || !entry) return;
    n = strlen(entry);
    while (n && (entry[n - 1] == '\n' || entry[n - 1] == ' ' || entry[n - 1] == '\r')) n--;
    if (!n) return;
    if (e->count && strlen(e->history[e->count - 1]) == n && !memcmp(e->history[e->count - 1], entry, n)) return;
    copy = (char *)malloc(n + 1);
    if (!copy) return;
    memcpy(copy, entry, n);
    copy[n] = '\0';
    if (e->count == e->capacity) {
        char **grown;
        size_t want;
        want = e->capacity ? e->capacity * 2 : 64;
        grown = (char **)realloc(e->history, want * sizeof(char *));
        if (!grown) { free(copy); return; }
        e->history = grown;
        e->capacity = want;
    }
    e->history[e->count++] = copy;
    editor_history_limit(e, e->limit);
}

size_t editor_history_count(const editor_t *e)
{
    return e ? e->count : 0;
}

const char *editor_history_entry(const editor_t *e, size_t index)
{
    return e && index < e->count ? e->history[index] : NULL;
}

int editor_history_load(editor_t *e, const char *path)
{
    FILE *f;
    char *line, *entry;
    size_t cap, n, i, k;
    int ch;
    f = fopen(path, "r");
    if (!f) return 0;
    cap = 256;
    line = (char *)malloc(cap);
    entry = NULL;
    if (!line) { fclose(f); return 0; }
    n = 0;
    for (;;) {
        ch = fgetc(f);
        if (ch == EOF || ch == '\n') {
            if (n) {
                /* \n and \\ back to what they stand for. */
                entry = (char *)malloc(n + 1);
                if (entry) {
                    for (i = k = 0; i < n; i++) {
                        if (line[i] == '\\' && i + 1 < n && line[i + 1] == 'n') { entry[k++] = '\n'; i++; }
                        else if (line[i] == '\\' && i + 1 < n && line[i + 1] == '\\') { entry[k++] = '\\'; i++; }
                        else entry[k++] = line[i];
                    }
                    entry[k] = '\0';
                    editor_history_add(e, entry);
                    free(entry);
                }
            }
            n = 0;
            if (ch == EOF) break;
            continue;
        }
        if (n + 1 >= cap) {
            char *grown;
            grown = (char *)realloc(line, cap * 2);
            if (!grown) break;
            line = grown;
            cap *= 2;
        }
        line[n++] = (char)ch;
    }
    free(line);
    fclose(f);
    return 1;
}

int editor_history_save(const editor_t *e, const char *path)
{
    char *temp;
    FILE *f;
    int fd, ok;
    size_t i;
    const char *p;
    if (!e) return 0;
    temp = (char *)malloc(strlen(path) + 8);
    if (!temp) return 0;
    sprintf(temp, "%s.new", path);
    /* Statements may hold passwords: the file is the user's alone. */
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { free(temp); return 0; }
    f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(temp); free(temp); return 0; }
    for (i = 0; i < e->count; i++) {
        for (p = e->history[i]; *p; p++) {
            if (*p == '\n') fputs("\\n", f);
            else if (*p == '\\') fputs("\\\\", f);
            else fputc(*p, f);
        }
        fputc('\n', f);
    }
    ok = fclose(f) == 0;
    if (ok) ok = rename(temp, path) == 0;
    if (!ok) unlink(temp);
    free(temp);
    return ok;
}

/* The entry index on the line, the typed line kept while browsing. */
static void history_show(editor_t *e, size_t index)
{
    if (e->index == e->count) {
        free(e->saved);
        e->saved = (char *)malloc(e->len + 1);
        if (e->saved) memcpy(e->saved, e->buf, e->len + 1);
    }
    e->index = index;
    line_set(e, index == e->count ? (e->saved ? e->saved : "") : e->history[index]);
}

/* ---- reverse search ------------------------------------------------------------------- */

/* The newest entry from index down that holds the query. */
static int search_from(editor_t *e, size_t index)
{
    size_t i;
    const char *found;
    char needle[257];
    memcpy(needle, e->query, e->query_len);
    needle[e->query_len] = '\0';
    for (i = index + 1; i-- > 0;) {
        if (i >= e->count) continue;
        found = strstr(e->history[i], needle);
        if (found) {
            e->match = i;
            line_set(e, e->history[i]);
            e->pos = (size_t)(found - e->history[i]);
            e->search_failed = 0;
            return 1;
        }
    }
    e->search_failed = 1;
    return 0;
}

static void search_start(editor_t *e)
{
    free(e->before_search);
    e->before_search = (char *)malloc(e->len + 1);
    if (e->before_search) memcpy(e->before_search, e->buf, e->len + 1);
    e->searching = 1;
    e->search_failed = 0;
    e->query_len = 0;
    e->match = e->count;
}

static void search_cancel(editor_t *e)
{
    e->searching = 0;
    line_set(e, e->before_search ? e->before_search : "");
}

/* ---- completion ----------------------------------------------------------------------- */

static void add_candidate(void *list, const char *candidate)
{
    candidates_t *l;
    char *copy;
    size_t i;
    l = (candidates_t *)list;
    for (i = 0; i < l->count; i++)
        if (!strcmp(l->items[i], candidate)) return;
    if (l->count == l->capacity) {
        char **grown;
        size_t want;
        want = l->capacity ? l->capacity * 2 : 32;
        grown = (char **)realloc(l->items, want * sizeof(char *));
        if (!grown) return;
        l->items = grown;
        l->capacity = want;
    }
    copy = (char *)malloc(strlen(candidate) + 1);
    if (!copy) return;
    strcpy(copy, candidate);
    l->items[l->count++] = copy;
}

static int compare_items(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static void list_candidates(editor_t *e, candidates_t *l)
{
    size_t i, widest, width, per_row, rows, r, col, at;
    int cols;
    out_t o;
    memset(&o, 0, sizeof(o));
    leave_line(e);
    if (l->count > LIST_ASK) {
        char ask[80];
        int answer;
        sprintf(ask, "Display all %lu possibilities? (y or n)", (unsigned long)l->count);
        write_all(e->out, ask, strlen(ask));
        answer = read_byte(e, -1);
        write_all(e->out, "\r\n", 2);
        if (answer != 'y' && answer != 'Y' && answer != ' ') { refresh(e); return; }
    }
    qsort(l->items, l->count, sizeof(char *), compare_items);
    widest = 0;
    for (i = 0; i < l->count; i++) {
        width = editor_text_width(l->items[i], strlen(l->items[i]));
        if (width > widest) widest = width;
    }
    cols = editor_columns(e->out);
    per_row = (size_t)cols / (widest + 2);
    if (!per_row) per_row = 1;
    rows = (l->count + per_row - 1) / per_row;
    for (r = 0; r < rows; r++) {
        for (col = 0; col < per_row; col++) {
            at = col * rows + r;
            if (at >= l->count) break;
            out_str(&o, l->items[at]);
            if (col + 1 < per_row && (col + 1) * rows + r < l->count) {
                width = editor_text_width(l->items[at], strlen(l->items[at]));
                while (width++ < widest + 2) out_put(&o, " ", 1);
            }
        }
        out_str(&o, "\r\n");
    }
    write_all(e->out, o.data, o.used);
    free(o.data);
    refresh(e);
}

static void complete(editor_t *e)
{
    candidates_t l;
    size_t start, common, typed, i, k;
    memset(&l, 0, sizeof(l));
    start = e->pos;
    e->complete(e->complete_user, e->buf, e->pos, &start, add_candidate, &l);
    if (start > e->pos) start = e->pos;
    typed = e->pos - start;
    if (!l.count) {
        write_all(e->out, "\a", 1);
    } else {
        common = strlen(l.items[0]);
        for (i = 1; i < l.count; i++) {
            for (k = 0; k < common && l.items[i][k] && lower((unsigned char)l.items[i][k]) ==
                                                         lower((unsigned char)l.items[0][k]); k++) {}
            common = k;
        }
        if (l.count == 1) {
            size_t n;
            int c;
            erase(e, start, e->pos, 0);
            n = strlen(l.items[0]);
            insert(e, l.items[0], n);
            c = n ? l.items[0][n - 1] : ' ';
            if (c != ' ' && c != '(' && c != '.' && c != '/' && c != '"' && (e->pos >= e->len || e->buf[e->pos] != ' '))
                insert(e, " ", 1);
            refresh(e);
        } else if (common > typed) {
            erase(e, start, e->pos, 0);
            insert(e, l.items[0], common);
            refresh(e);
        } else if (e->tabs >= 2) {
            list_candidates(e, &l);
        } else {
            write_all(e->out, "\a", 1);
        }
    }
    for (i = 0; i < l.count; i++) free(l.items[i]);
    free(l.items);
}

/* ---- keys ------------------------------------------------------------------------------- */

enum {
    KEY_NONE = 1000, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_HOME, KEY_END, KEY_DELETE,
    KEY_WORD_LEFT, KEY_WORD_RIGHT, KEY_KILL_WORD, KEY_KILL_WORD_BACK, KEY_PASTE, KEY_PAGE_UP, KEY_PAGE_DOWN
};

/* After ESC: the key its sequence names. */
static int escape_key(editor_t *e)
{
    int c, n, params[4], count;
    c = read_byte(e, 50);
    if (c < 0) return 27;
    if (c == 'b' || c == 'B') return KEY_WORD_LEFT;
    if (c == 'f' || c == 'F') return KEY_WORD_RIGHT;
    if (c == 'd' || c == 'D') return KEY_KILL_WORD;
    if (c == 127 || c == 8) return KEY_KILL_WORD_BACK;
    if (c == 'O') {
        c = read_byte(e, 50);
        switch (c) {
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
        case 'H': return KEY_HOME;
        case 'F': return KEY_END;
        default: return KEY_NONE;
        }
    }
    if (c != '[') return KEY_NONE;
    count = 0;
    n = 0;
    params[0] = params[1] = params[2] = params[3] = 0;
    for (;;) {
        c = read_byte(e, 50);
        if (c < 0) return KEY_NONE;
        if (c >= '0' && c <= '9') { n = n * 10 + (c - '0'); continue; }
        if (c == ';') { if (count < 4) params[count++] = n; n = 0; continue; }
        if (count < 4) params[count++] = n;
        break;
    }
    switch (c) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return count >= 2 && params[1] >= 3 ? KEY_WORD_RIGHT : KEY_RIGHT;
    case 'D': return count >= 2 && params[1] >= 3 ? KEY_WORD_LEFT : KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case '~':
        switch (params[0]) {
        case 1: case 7: return KEY_HOME;
        case 4: case 8: return KEY_END;
        case 3: return KEY_DELETE;
        case 5: return KEY_PAGE_UP;
        case 6: return KEY_PAGE_DOWN;
        case 200: return KEY_PASTE;
        default: return KEY_NONE;
        }
    default:
        return KEY_NONE;
    }
}

/* Bracketed paste: the text up to ESC [ 201 ~, inserted as it is. */
static void paste(editor_t *e)
{
    static const char end[] = "\033[201~";
    char *text;
    size_t n, cap;
    int c;
    cap = 256;
    n = 0;
    text = (char *)malloc(cap);
    if (!text) return;
    for (;;) {
        c = read_byte(e, -1);
        if (c < 0) break;
        if (n + 1 >= cap) {
            char *grown;
            grown = (char *)realloc(text, cap * 2);
            if (!grown) break;
            text = grown;
            cap *= 2;
        }
        text[n++] = (char)c;
        if (n >= 6 && !memcmp(text + n - 6, end, 6)) { n -= 6; break; }
    }
    /* Terminals paste line ends as \r (or \r\n): newlines. */
    {
        size_t i, k;
        for (i = k = 0; i < n; i++) {
            if (text[i] == '\r' && i + 1 < n && text[i + 1] == '\n') continue;
            text[k++] = text[i] == '\r' ? '\n' : text[i];
        }
        n = k;
    }
    insert(e, text, n);
    free(text);
}

int editor_read(editor_t *e, const char *prompt, char **line)
{
    int c, result;
    *line = NULL;
    if (!raw_on(e)) return EDITOR_ERROR;
    write_all(e->out, "\033[?2004h", 8);
    e->prompt = prompt;
    e->len = e->pos = 0;
    e->buf[0] = '\0';
    e->cursor_row = 0;
    e->index = e->count;
    e->tabs = 0;
    e->searching = 0;
    free(e->saved);
    e->saved = NULL;
    refresh(e);
    result = EDITOR_ERROR;
    for (;;) {
        c = read_byte(e, -1);
        if (c < 0) {
            result = e->len ? EDITOR_LINE : EDITOR_EOF;
            if (e->len) leave_line(e);
            break;
        }
        if (c == 27) c = escape_key(e);
        e->tabs = c == 9 ? e->tabs + 1 : 0;
        if (e->searching) {
            if (c == 18) {
                if (e->match > 0 && e->match <= e->count) search_from(e, e->match - 1);
                refresh(e);
                continue;
            }
            if (c == 7 || c == 3) {
                search_cancel(e);
                refresh(e);
                continue;
            }
            if (c == 127 || c == 8) {
                if (e->query_len) {
                    e->query_len--;
                    while (e->query_len && ((unsigned char)e->query[e->query_len] & 0xC0) == 0x80) e->query_len--;
                }
                if (e->query_len) search_from(e, e->count ? e->count - 1 : 0);
                else { e->search_failed = 0; line_set(e, e->before_search ? e->before_search : ""); }
                refresh(e);
                continue;
            }
            if (c >= 32 && c < KEY_NONE && c != 127) {
                if (e->query_len + 1 < sizeof(e->query)) e->query[e->query_len++] = (char)c;
                search_from(e, e->match < e->count ? e->match : (e->count ? e->count - 1 : 0));
                refresh(e);
                continue;
            }
            /* Any other key takes the match and goes on as itself. */
            e->searching = 0;
            refresh(e);
        }
        if (c == 13 || c == 10) {
            leave_line(e);
            result = EDITOR_LINE;
            break;
        }
        switch (c) {
        case 3:                     /* Ctrl-C */
            e->pos = e->len;
            refresh(e);
            write_all(e->out, "^C\r\n", 4);
            e->cursor_row = 0;
            e->len = 0;
            result = EDITOR_INTERRUPT;
            goto done;
        case 4:                     /* Ctrl-D: the end, or delete */
            if (!e->len) {
                result = EDITOR_EOF;
                goto done;
            }
            erase(e, e->pos, char_after(e, e->pos), 0);
            break;
        case 1: case KEY_HOME: e->pos = 0; break;
        case 5: case KEY_END: e->pos = e->len; break;
        case 2: case KEY_LEFT: e->pos = char_before(e, e->pos); break;
        case 6: case KEY_RIGHT: e->pos = char_after(e, e->pos); break;
        case KEY_WORD_LEFT: e->pos = word_before(e, e->pos); break;
        case KEY_WORD_RIGHT: e->pos = word_after(e, e->pos); break;
        case 127: case 8: erase(e, char_before(e, e->pos), e->pos, 0); break;
        case KEY_DELETE: erase(e, e->pos, char_after(e, e->pos), 0); break;
        case 11: erase(e, e->pos, e->len, 1); break;
        case 21: erase(e, 0, e->pos, 1); break;
        case 23: case KEY_KILL_WORD_BACK: {
            size_t from;
            from = e->pos;
            while (from && (e->buf[from - 1] == ' ' || e->buf[from - 1] == '\t' || e->buf[from - 1] == '\n')) from--;
            while (from && e->buf[from - 1] != ' ' && e->buf[from - 1] != '\t' && e->buf[from - 1] != '\n') from--;
            if (c == KEY_KILL_WORD_BACK) from = word_before(e, e->pos);
            erase(e, from, e->pos, 1);
            break;
        }
        case KEY_KILL_WORD: erase(e, e->pos, word_after(e, e->pos), 1); break;
        case 25: if (e->killed) insert(e, e->killed, strlen(e->killed)); break;
        case 20:                    /* Ctrl-T: the characters before the cursor swap */
            if (e->pos && e->len > 1) {
                size_t a, b, end;
                char swap[8];
                end = e->pos < e->len ? char_after(e, e->pos) : e->len;
                b = char_before(e, end);
                a = char_before(e, b);
                if (b > a && end - a <= sizeof(swap)) {
                    memcpy(swap, e->buf + b, end - b);
                    memcpy(swap + (end - b), e->buf + a, b - a);
                    memcpy(e->buf + a, swap, end - a);
                    e->pos = end;
                }
            }
            break;
        case 12:                    /* Ctrl-L */
            write_all(e->out, "\033[H\033[2J", 7);
            e->cursor_row = 0;
            break;
        case 16: case KEY_UP: if (e->index > 0) history_show(e, e->index - 1); break;
        case 14: case KEY_DOWN: if (e->index < e->count) history_show(e, e->index + 1); break;
        case KEY_PAGE_UP: if (e->count && e->index > 0) history_show(e, 0); break;
        case KEY_PAGE_DOWN: if (e->index < e->count) history_show(e, e->count); break;
        case 18: search_start(e); break;
        case 9:
            if (e->complete) {
                complete(e);
                continue;
            }
            insert(e, "    ", 4);
            break;
        case KEY_PASTE: paste(e); break;
        default:
            if (c >= 32 && c < 127) {
                char ch;
                ch = (char)c;
                insert(e, &ch, 1);
            } else if (c >= 128 && c < 256) {
                /* A UTF-8 character: its other bytes follow. */
                char bytes[4];
                int k, more;
                bytes[0] = (char)c;
                more = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
                for (k = 1; k <= more; k++) {
                    int next;
                    next = read_byte(e, 50);
                    if (next < 0) break;
                    bytes[k] = (char)next;
                }
                insert(e, bytes, (size_t)k);
            }
            break;
        }
        refresh(e);
    }
done:
    write_all(e->out, "\033[?2004l", 8);
    raw_off(e);
    if (result == EDITOR_LINE) {
        *line = (char *)malloc(e->len + 1);
        if (!*line) return EDITOR_ERROR;
        memcpy(*line, e->buf, e->len + 1);
    }
    return result;
}
