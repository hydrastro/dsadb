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

db_status_t db_similar(db_t *db, const db_text_t *text, const db_text_t *pattern, int escape,
                       size_t offset, int *match)
{
    matcher_t m;
    int root, start, *current, *next, *swap;
    size_t i, j, count, next_count;
    unsigned *mark, step;
    const state_t *s;
    int c;
    memset(&m, 0, sizeof(m));
    m.db = db; m.p = (const unsigned char *)pattern->data; m.n = pattern->size;
    m.escape = escape; m.offset = offset; m.status = DB_OK;
    current = next = NULL;
    mark = NULL;
    ds_vec_init(&m.states, sizeof(state_t), &db->context);
    if (m.n > MAX_NODES) { fail(&m, "SIMILAR TO pattern is too complex"); goto done; }
    /* Each pattern byte adds at most a primary, a repetition and a concatenation. */
    m.node_limit = 3 * m.n + 2;
    m.nodes = (node_t *)db_alloc(db, m.node_limit * sizeof(*m.nodes));
    m.classes = (unsigned char (*)[32])db_alloc(db, (m.n / 2 + 1) * 32);
    if (!m.nodes || !m.classes) { m.status = db_alloc_error(db); goto done; }
    root = parse_alternation(&m);
    if (m.status == DB_OK && m.at != m.n) fail(&m, "unbalanced ) in SIMILAR TO pattern");
    start = compile(&m, root, new_state(&m, S_MATCH, -1, -1));
    if (m.status != DB_OK) goto done;
    current = (int *)db_alloc(db, ds_vec_size(&m.states) * sizeof(int));
    next = (int *)db_alloc(db, ds_vec_size(&m.states) * sizeof(int));
    mark = (unsigned *)db_calloc(db, ds_vec_size(&m.states), sizeof(unsigned));
    if (!current || !next || !mark) { m.status = db_alloc_error(db); goto done; }
    step = 1;
    count = 0;
    add_state(&m, start, current, &count, mark, step);
    for (i = 0; i < text->size && count; i++) {
        c = (unsigned char)text->data[i];
        step++;
        next_count = 0;
        for (j = 0; j < count; j++) {
            s = STATE(&m, current[j]);
            if ((s->kind == S_BYTE && s->byte == c) || s->kind == S_ANY ||
                (s->kind == S_CLASS && (m.classes[s->cls][c / 8] >> (c % 8) & 1)))
                add_state(&m, s->out1, next, &next_count, mark, step);
        }
        swap = current; current = next; next = swap;
        count = next_count;
    }
    *match = 0;
    for (j = 0; j < count; j++) if (STATE(&m, current[j])->kind == S_MATCH) *match = 1;
done:
    db_free(db, m.nodes);
    db_free(db, m.classes);
    ds_vec_destroy(&m.states);
    db_free(db, current);
    db_free(db, next);
    db_free(db, mark);
    return m.status;
}
