#include "internal.h"

/* SIMILAR TO (SQL:2023 8.6, feature T141). The pattern is parsed into a
 * small tree and compiled into a Thompson automaton, which is simulated
 * over the input bytes with a set of active states: time is linear in the
 * input for a given pattern, whatever its nesting. Like LIKE in this
 * engine, `_` and classes match single bytes. */

enum { N_EMPTY, N_BYTE, N_ANY, N_CLASS, N_CONCAT, N_ALT, N_REPEAT };
enum { S_BYTE, S_ANY, S_CLASS, S_SPLIT, S_MATCH };

#define MAX_NODES 2048
#define MAX_STATES 8192
#define UNBOUNDED ((unsigned)-1)

typedef struct node {
    int kind;
    unsigned char byte;
    size_t cls;                    /* N_CLASS: index into classes */
    int left, right;               /* N_CONCAT, N_ALT; N_REPEAT uses left */
    unsigned low, high;
} node_t;

typedef struct state {
    int kind;
    unsigned char byte;
    size_t cls;
    int out1, out2;
} state_t;

typedef struct matcher {
    db_t *db;
    const unsigned char *p;
    size_t n, at, offset;
    int escape;
    node_t *nodes;
    size_t node_count, node_limit;
    unsigned char (*classes)[32];
    size_t class_count;
    ds_vec_t states;               /* state_t, grown as repetitions expand */
    db_status_t status;
} matcher_t;

static int fail(matcher_t *m, const char *message)
{
    if (m->status == DB_OK) m->status = db_fail(m->db, DB_SYNTAX, m->offset, message);
    return -1;
}

static int new_node(matcher_t *m, int kind)
{
    node_t *x;
    if (m->status != DB_OK) return -1;
    if (m->node_count == m->node_limit) return fail(m, "SIMILAR TO pattern is too complex");
    x = &m->nodes[m->node_count];
    memset(x, 0, sizeof(*x));
    x->kind = kind;
    x->left = x->right = -1;
    return (int)m->node_count++;
}

static int special(int c)
{
    return c == '%' || c == '_' || c == '|' || c == '*' || c == '+' || c == '?' || c == '{' ||
           c == '}' || c == '(' || c == ')' || c == '[' || c == ']';
}

static int named_class(const char *name, size_t length, int c)
{
#define IS(word) (length == sizeof(word) - 1 && !memcmp(name, word, length))
    if (IS("ALPHA")) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    if (IS("UPPER")) return c >= 'A' && c <= 'Z';
    if (IS("LOWER")) return c >= 'a' && c <= 'z';
    if (IS("DIGIT")) return c >= '0' && c <= '9';
    if (IS("ALNUM")) return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    if (IS("SPACE")) return c == ' ' || (c >= 9 && c <= 13);
    if (IS("WHITESPACE")) return c == ' ' || (c >= 9 && c <= 13);
    return -1;
#undef IS
}

/* [ [^] items ] with ranges a-z and [:NAME:] classes; ] first is literal. */
static int parse_class(matcher_t *m)
{
    unsigned char *bits;
    int id, negate, c, last, k, first;
    size_t start;
    id = new_node(m, N_CLASS);
    if (id < 0) return -1;
    bits = m->classes[m->class_count];
    memset(bits, 0, 32);
    m->nodes[id].cls = m->class_count++;
    negate = m->at < m->n && m->p[m->at] == '^';
    if (negate) m->at++;
    first = 1;
    for (;;) {
        if (m->at >= m->n) return fail(m, "unterminated [ in SIMILAR TO pattern");
        c = m->p[m->at];
        if (c == ']' && !first) { m->at++; break; }
        first = 0;
        if (c == '[' && m->at + 1 < m->n && m->p[m->at + 1] == ':') {
            start = m->at + 2;
            for (m->at = start; m->at + 1 < m->n && !(m->p[m->at] == ':' && m->p[m->at + 1] == ']'); m->at++) {}
            if (m->at + 1 >= m->n) return fail(m, "unterminated character class name");
            for (k = 0; k < 256; k++) {
                int in;
                in = named_class((const char *)m->p + start, m->at - start, k);
                if (in < 0) return fail(m, "unknown character class name");
                if (in) bits[k / 8] |= (unsigned char)(1u << (k % 8));
            }
            m->at += 2;
            continue;
        }
        if (c == m->escape && m->at + 1 < m->n) c = m->p[++m->at];
        m->at++;
        last = c;
        if (m->at + 1 < m->n && m->p[m->at] == '-' && m->p[m->at + 1] != ']') {
            m->at++;
            last = m->p[m->at];
            if (last == m->escape && m->at + 1 < m->n) last = m->p[++m->at];
            m->at++;
            if (last < c) return fail(m, "invalid range in SIMILAR TO pattern");
        }
        for (k = c; k <= last; k++) bits[k / 8] |= (unsigned char)(1u << (k % 8));
    }
    if (negate) for (k = 0; k < 32; k++) bits[k] = (unsigned char)~bits[k];
    return id;
}

static int parse_alternation(matcher_t *m);

static unsigned number(matcher_t *m)
{
    unsigned long value;
    if (m->at >= m->n || m->p[m->at] < '0' || m->p[m->at] > '9') { fail(m, "expected a repetition count"); return 0; }
    value = 0;
    while (m->at < m->n && m->p[m->at] >= '0' && m->p[m->at] <= '9') {
        value = value * 10 + (unsigned long)(m->p[m->at++] - '0');
        if (value > 1000) { fail(m, "repetition count above 1000"); return 0; }
    }
    return (unsigned)value;
}

static int parse_primary(matcher_t *m)
{
    int c, id;
    c = m->p[m->at];
    if (c == '(') {
        m->at++;
        id = parse_alternation(m);
        if (m->at >= m->n || m->p[m->at] != ')') return fail(m, "unbalanced ( in SIMILAR TO pattern");
        m->at++;
        return id;
    }
    if (c == '[') { m->at++; return parse_class(m); }
    if (c == '%' || c == '_') {
        m->at++;
        id = new_node(m, N_ANY);
        if (id < 0 || c == '_') return id;
        {
            int star;
            star = new_node(m, N_REPEAT);
            if (star < 0) return -1;
            m->nodes[star].left = id;
            m->nodes[star].low = 0;
            m->nodes[star].high = UNBOUNDED;
            return star;
        }
    }
    if (c == m->escape) {
        if (m->at + 1 >= m->n) return fail(m, "SIMILAR TO pattern ends with the escape character");
        c = m->p[++m->at];
    } else if (special(c)) return fail(m, "misplaced special character in SIMILAR TO pattern");
    m->at++;
    id = new_node(m, N_BYTE);
    if (id >= 0) m->nodes[id].byte = (unsigned char)c;
    return id;
}

static int parse_factor(matcher_t *m)
{
    int id, rep, c;
    unsigned low, high;
    id = parse_primary(m);
    while (id >= 0 && m->at < m->n) {
        c = m->p[m->at];
        if (c == '*') { low = 0; high = UNBOUNDED; m->at++; }
        else if (c == '+') { low = 1; high = UNBOUNDED; m->at++; }
        else if (c == '?') { low = 0; high = 1; m->at++; }
        else if (c == '{') {
            m->at++;
            low = number(m);
            high = low;
            if (m->at < m->n && m->p[m->at] == ',') {
                m->at++;
                high = m->at < m->n && m->p[m->at] == '}' ? UNBOUNDED : number(m);
            }
            if (m->at >= m->n || m->p[m->at] != '}') return fail(m, "unterminated { in SIMILAR TO pattern");
            m->at++;
            if (high < low) return fail(m, "invalid repetition bounds");
        } else break;
        rep = new_node(m, N_REPEAT);
        if (rep < 0) return -1;
        m->nodes[rep].left = id;
        m->nodes[rep].low = low;
        m->nodes[rep].high = high;
        id = rep;
    }
    return id;
}

static int parse_term(matcher_t *m)
{
    int id, next, cat;
    id = new_node(m, N_EMPTY);
    while (id >= 0 && m->at < m->n && m->p[m->at] != '|' && m->p[m->at] != ')') {
        next = parse_factor(m);
        if (next < 0) return -1;
        cat = new_node(m, N_CONCAT);
        if (cat < 0) return -1;
        m->nodes[cat].left = id;
        m->nodes[cat].right = next;
        id = cat;
    }
    return id;
}

static int parse_alternation(matcher_t *m)
{
    int id, next, alt;
    id = parse_term(m);
    while (id >= 0 && m->at < m->n && m->p[m->at] == '|') {
        m->at++;
        next = parse_term(m);
        if (next < 0) return -1;
        alt = new_node(m, N_ALT);
        if (alt < 0) return -1;
        m->nodes[alt].left = id;
        m->nodes[alt].right = next;
        id = alt;
    }
    return id;
}

#define STATE(m, i) ((state_t *)ds_vec_at(&(m)->states, (size_t)(i)))

static int new_state(matcher_t *m, int kind, int out1, int out2)
{
    state_t s;
    if (m->status != DB_OK) return -1;
    if (ds_vec_size(&m->states) == MAX_STATES) return fail(m, "SIMILAR TO pattern is too complex");
    s.kind = kind;
    s.out1 = out1;
    s.out2 = out2;
    s.byte = 0;
    s.cls = 0;
    if (ds_vec_push(&m->states, &s) != DS_OK) {
        m->status = db_alloc_error(m->db);
        return -1;
    }
    return (int)ds_vec_size(&m->states) - 1;
}

/* Compile in continuation style: the returned state matches the node and
 * then continues at `next`. Repetitions copy their body. */
static int compile(matcher_t *m, int id, int next)
{
    node_t *x;
    int s, loop, i;
    if (id < 0 || m->status != DB_OK) return -1;
    x = &m->nodes[id];
    switch (x->kind) {
    case N_EMPTY: return next;
    case N_BYTE:
        s = new_state(m, S_BYTE, next, -1);
        if (s >= 0) STATE(m, s)->byte = x->byte;
        return s;
    case N_ANY: return new_state(m, S_ANY, next, -1);
    case N_CLASS:
        s = new_state(m, S_CLASS, next, -1);
        if (s >= 0) STATE(m, s)->cls = x->cls;
        return s;
    case N_CONCAT: return compile(m, x->left, compile(m, x->right, next));
    case N_ALT: return new_state(m, S_SPLIT, compile(m, x->left, next), compile(m, x->right, next));
    default:
        if (x->high == UNBOUNDED) {
            loop = new_state(m, S_SPLIT, -1, next);
            if (loop < 0) return -1;
            i = compile(m, x->left, loop);
            if (m->status == DB_OK) STATE(m, loop)->out1 = i;
            s = loop;
        } else {
            s = next;
            for (i = 0; (unsigned)i < x->high - x->low; i++)
                s = new_state(m, S_SPLIT, compile(m, x->left, s), next);
        }
        for (i = 0; (unsigned)i < x->low; i++) s = compile(m, x->left, s);
        return s;
    }
}

/* Add a state and everything reachable through splits, once per step. */
static void add_state(matcher_t *m, int s, int *list, size_t *count, unsigned *mark, unsigned step)
{
    while (s >= 0) {
        if (mark[s] == step) return;
        mark[s] = step;
        if (STATE(m, s)->kind != S_SPLIT) { list[(*count)++] = s; return; }
        add_state(m, STATE(m, s)->out1, list, count, mark, step);
        s = STATE(m, s)->out2;
    }
}

/* A compiled pattern, run over any number of texts. */
typedef struct similar {
    matcher_t m;
    int start, *current, *next;
    unsigned *mark, step;
} similar_t;

static void similar_close(similar_t *x)
{
    db_free(x->m.db, x->m.nodes);
    db_free(x->m.db, x->m.classes);
    ds_vec_destroy(&x->m.states);
    db_free(x->m.db, x->current);
    db_free(x->m.db, x->next);
    db_free(x->m.db, x->mark);
    x->m.nodes = NULL;
    x->m.classes = NULL;
    x->current = x->next = NULL;
    x->mark = NULL;
}

static db_status_t similar_open(db_t *db, const char *pattern, size_t size, int escape, size_t offset,
                                similar_t *x)
{
    matcher_t *m;
    int root;
    size_t states;
    memset(x, 0, sizeof(*x));
    m = &x->m;
    m->db = db; m->p = (const unsigned char *)pattern; m->n = size;
    m->escape = escape; m->offset = offset; m->status = DB_OK;
    ds_vec_init(&m->states, sizeof(state_t), &db->context);
    if (m->n > MAX_NODES) { fail(m, "SIMILAR TO pattern is too complex"); goto done; }
    /* Each pattern byte adds at most a primary, a repetition and a concatenation. */
    m->node_limit = 3 * m->n + 2;
    m->nodes = (node_t *)db_alloc(db, m->node_limit * sizeof(*m->nodes));
    m->classes = (unsigned char (*)[32])db_alloc(db, (m->n / 2 + 1) * 32);
    if (!m->nodes || !m->classes) { m->status = db_alloc_error(db); goto done; }
    root = parse_alternation(m);
    if (m->status == DB_OK && m->at != m->n) fail(m, "unbalanced ) in SIMILAR TO pattern");
    x->start = compile(m, root, new_state(m, S_MATCH, -1, -1));
    if (m->status != DB_OK) goto done;
    states = ds_vec_size(&m->states);
    x->current = (int *)db_alloc(db, states * sizeof(int));
    x->next = (int *)db_alloc(db, states * sizeof(int));
    x->mark = (unsigned *)db_calloc(db, states, sizeof(unsigned));
    if (!x->current || !x->next || !x->mark) m->status = db_alloc_error(db);
done:
    if (m->status != DB_OK) similar_close(x);
    return m->status;
}

static int any_match(similar_t *x, const int *list, size_t count)
{
    size_t j;
    for (j = 0; j < count; j++) if (STATE(&x->m, list[j])->kind == S_MATCH) return 1;
    return 0;
}

/* Whether the text matches; prefixes, when given, receives for each length
 * 0 .. size whether the text's prefix of that length matches. */
static int similar_run(similar_t *x, const unsigned char *text, size_t size, unsigned char *prefixes)
{
    int *current, *next, *swap, c;
    size_t i, j, count, next_count;
    const state_t *s;
    if (x->step > UINT_MAX - size - 2) {
        memset(x->mark, 0, ds_vec_size(&x->m.states) * sizeof(*x->mark));
        x->step = 0;
    }
    current = x->current;
    next = x->next;
    count = 0;
    add_state(&x->m, x->start, current, &count, x->mark, ++x->step);
    if (prefixes) prefixes[0] = (unsigned char)any_match(x, current, count);
    for (i = 0; i < size && count; i++) {
        c = text[i];
        x->step++;
        next_count = 0;
        for (j = 0; j < count; j++) {
            s = STATE(&x->m, current[j]);
            if ((s->kind == S_BYTE && s->byte == c) || s->kind == S_ANY ||
                (s->kind == S_CLASS && (x->m.classes[s->cls][c / 8] >> (c % 8) & 1)))
                add_state(&x->m, s->out1, next, &next_count, x->mark, x->step);
        }
        swap = current; current = next; next = swap;
        count = next_count;
        if (prefixes) prefixes[i + 1] = (unsigned char)any_match(x, current, count);
    }
    if (prefixes) for (j = i; j < size; j++) prefixes[j + 1] = 0;
    return i == size && any_match(x, current, count);
}

db_status_t db_similar(db_t *db, const db_text_t *text, const db_text_t *pattern, int escape,
                       size_t offset, int *match)
{
    similar_t x;
    db_status_t status;
    *match = 0;
    status = similar_open(db, pattern->data, pattern->size, escape, offset, &x);
    if (status != DB_OK) return status;
    *match = similar_run(&x, (const unsigned char *)text->data, text->size, NULL);
    similar_close(&x);
    return DB_OK;
}

/* SUBSTRING (text SIMILAR pattern ESCAPE e) (6.32, T581). Two separators,
 * the escape character and a double quote, split the pattern into R1, R2
 * and R3. When the text matches R1 R2 R3, the result is the part matching
 * R2 after the shortest prefix matching R1 and before the shortest suffix
 * matching R3; otherwise it is NULL. */
db_status_t db_similar_substring(db_t *db, const db_text_t *text, const db_text_t *pattern, int escape,
                                 size_t offset, db_value_t *out)
{
    similar_t part[3], whole;
    size_t mark[2], marks, i, j, n, size;
    const unsigned char *t;
    unsigned char *prefix, *middle;
    char *joined;
    db_status_t status;
    int opened;
    db_value_clear(out);
    marks = 0;
    for (i = 0; i < pattern->size; i++) {
        if ((unsigned char)pattern->data[i] != escape || i + 1 == pattern->size) continue;
        if (pattern->data[i + 1] == '"') {
            if (marks == 2) { marks = 3; break; }
            mark[marks++] = i;
        }
        i++;
    }
    if (marks != 2)
        return db_fail(db, DB_RANGE, offset, "SUBSTRING SIMILAR needs two escaped double quotes in its pattern");
    /* (R1)(R2)(R3) checks the whole text first. */
    size = pattern->size + 8;
    joined = (char *)db_alloc(db, size);
    prefix = (unsigned char *)db_alloc(db, 2 * (text->size + 1));
    if (!joined || !prefix) {
        db_free(db, joined);
        db_free(db, prefix);
        return db_alloc_error(db);
    }
    middle = prefix + text->size + 1;
    n = 0;
    joined[n++] = '(';
    memcpy(joined + n, pattern->data, mark[0]); n += mark[0];
    joined[n++] = ')'; joined[n++] = '(';
    memcpy(joined + n, pattern->data + mark[0] + 2, mark[1] - mark[0] - 2); n += mark[1] - mark[0] - 2;
    joined[n++] = ')'; joined[n++] = '(';
    memcpy(joined + n, pattern->data + mark[1] + 2, pattern->size - mark[1] - 2);
    n += pattern->size - mark[1] - 2;
    joined[n++] = ')';
    opened = 0;
    status = similar_open(db, joined, n, escape, offset, &whole);
    if (status == DB_OK) opened = 1;
    if (status == DB_OK) status = similar_open(db, pattern->data, mark[0], escape, offset, &part[0]);
    if (status == DB_OK) opened = 2;
    if (status == DB_OK) status = similar_open(db, pattern->data + mark[0] + 2, mark[1] - mark[0] - 2,
                                               escape, offset, &part[1]);
    if (status == DB_OK) opened = 3;
    if (status == DB_OK) status = similar_open(db, pattern->data + mark[1] + 2, pattern->size - mark[1] - 2,
                                               escape, offset, &part[2]);
    if (status == DB_OK) opened = 4;
    t = (const unsigned char *)text->data;
    if (status == DB_OK && similar_run(&whole, t, text->size, NULL)) {
        /* (R2)(R3) is the whole pattern without (R1): reuse its text. */
        similar_t rest;
        status = similar_open(db, joined + mark[0] + 2, n - mark[0] - 2, escape, offset, &rest);
        if (status == DB_OK) {
            similar_run(&part[0], t, text->size, prefix);
            for (i = 0; i <= text->size; i++)
                if (prefix[i] && similar_run(&rest, t + i, text->size - i, NULL)) break;
            similar_close(&rest);
            if (i <= text->size) {
                similar_run(&part[1], t + i, text->size - i, middle);
                for (j = text->size + 1; j-- > i;)
                    if (middle[j - i] && similar_run(&part[2], t + j, text->size - j, NULL)) break;
                if (j + 1 > i) {
                    out->type = DB_TEXT;
                    out->u.basic.text.data = text->data + i;
                    out->u.basic.text.size = j - i;
                }
            }
        }
    }
    if (opened >= 1) similar_close(&whole);
    for (i = 0; i + 2 <= (size_t)opened; i++) similar_close(&part[i]);
    db_free(db, joined);
    db_free(db, prefix);
    return status;
}
