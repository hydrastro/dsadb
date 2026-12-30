#include "internal.h"
#include <stdio.h>
#include <dsa/algorithms/sort.h>

/* Row pattern recognition (MATCH_RECOGNIZE). A PATTERN compiles to a
 * backtracking program in the manner of a regular expression engine:
 * alternatives and quantifiers push choice points in preference order, so
 * the first match found is the preferred one (leftmost alternative, greedy
 * or reluctant repetition). A pattern variable consumes one row when its
 * DEFINE condition holds with the row tentatively mapped to it, which is
 * why the mapping so far is part of every condition's context. */

enum { P_VAR, P_SPLIT, P_JMP, P_START, P_END, P_MARK, P_PROGRESS, P_MATCH };
enum { N_VAR, N_SEQ, N_ALT, N_QUANT, N_START, N_END, N_EXCLUDE };

#define PATTERN_UNBOUNDED ((size_t)-1)
#define PATTERN_MAX_NODES 4096
#define PATTERN_MAX_CODE 65536
#define PATTERN_MAX_REGISTERS 64
#define PATTERN_STEP_LIMIT 4000000UL

typedef struct pattern_ins {
    int op;
    size_t a, b;
} pattern_ins_t;

struct db_pattern {
    pattern_ins_t *code;
    size_t count, registers;
    int excludes;
};

typedef struct pnode {
    int kind;
    size_t var, min, max;
    int greedy;
    size_t first, next;            /* Child and sibling, as pool indexes plus one. */
} pnode_t;

typedef struct pparse {
    db_t *db;
    db_match_t *m;
    const char *s;
    size_t n, i;
    pnode_t *pool;
    size_t used;
    pattern_ins_t *code;
    size_t count, capacity, registers;
    int excluding, excludes;
    db_status_t status;
} pparse_t;

static db_status_t pattern_fail(pparse_t *pp, const char *message)
{
    if (pp->status == DB_OK) pp->status = db_fail(pp->db, DB_SYNTAX, 0, message);
    return pp->status;
}

static void blank(pparse_t *pp)
{
    while (pp->i < pp->n && (pp->s[pp->i] == ' ' || pp->s[pp->i] == '\t' || pp->s[pp->i] == '\n' ||
                             pp->s[pp->i] == '\r'))
        pp->i++;
}

static int peek(pparse_t *pp)
{
    blank(pp);
    return pp->i < pp->n ? (unsigned char)pp->s[pp->i] : 0;
}

static size_t new_node(pparse_t *pp, int kind)
{
    pnode_t *x;
    if (pp->status != DB_OK) return 0;
    if (pp->used == PATTERN_MAX_NODES) { pattern_fail(pp, "row pattern too complex"); return 0; }
    x = &pp->pool[pp->used++];
    memset(x, 0, sizeof(*x));
    x->kind = kind;
    x->greedy = 1;
    return pp->used;
}

#define NODE(pp, k) (&(pp)->pool[(k) - 1])

static void append_child(pparse_t *pp, size_t parent, size_t child)
{
    size_t *at;
    if (!parent || !child) return;
    at = &NODE(pp, parent)->first;
    while (*at) at = &NODE(pp, *at)->next;
    *at = child;
}

static int word_char(int ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' ||
           ch >= 128;
}

/* A variable name: unquoted names fold to lower case, as identifiers do. */
static int read_name(pparse_t *pp, char *out)
{
    size_t k;
    int ch;
    k = 0;
    ch = peek(pp);
    if (ch == '"') {
        pp->i++;
        while (pp->i < pp->n) {
            ch = (unsigned char)pp->s[pp->i++];
            if (ch == '"') {
                if (pp->i < pp->n && pp->s[pp->i] == '"') pp->i++;
                else break;
            }
            if (k == 63) { pattern_fail(pp, "pattern variable name too long"); return 0; }
            out[k++] = (char)ch;
        }
    } else {
        if (!word_char(ch) || (ch >= '0' && ch <= '9')) return 0;
        while (pp->i < pp->n && word_char((unsigned char)pp->s[pp->i])) {
            ch = (unsigned char)pp->s[pp->i++];
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            if (k == 63) { pattern_fail(pp, "pattern variable name too long"); return 0; }
            out[k++] = (char)ch;
        }
    }
    out[k] = '\0';
    if (!k) { pattern_fail(pp, "empty pattern variable name"); return 0; }
    return 1;
}

static size_t variable(pparse_t *pp, const char *name)
{
    db_match_t *m;
    size_t i;
    m = pp->m;
    for (i = 0; i < m->var_count; i++)
        if (!strcmp(m->var_names[i], name)) return i;
    if (m->var_count == DB_MAX_PATTERN_VARS) { pattern_fail(pp, "too many pattern variables"); return 0; }
    strcpy(m->var_names[m->var_count], name);
    return m->var_count++;
}

static int read_count(pparse_t *pp, size_t *out)
{
    size_t v;
    int digits;
    v = 0;
    digits = 0;
    blank(pp);
    while (pp->i < pp->n && pp->s[pp->i] >= '0' && pp->s[pp->i] <= '9') {
        if (v > 100000) { pattern_fail(pp, "pattern quantifier too large"); return 0; }
        v = v * 10 + (size_t)(pp->s[pp->i++] - '0');
        digits = 1;
    }
    *out = v;
    return digits;
}

static size_t alternation(pparse_t *pp, size_t depth);

static size_t permute(pparse_t *pp, size_t depth)
{
    size_t items[6], perm[6], count, i, j, alt, seq, k, item, copy;
    count = 0;
    pp->i++;
    do {
        if (count == 6) { pattern_fail(pp, "PERMUTE takes at most 6 items"); return 0; }
        items[count++] = alternation(pp, depth + 1);
        if (pp->status != DB_OK) return 0;
    } while (peek(pp) == ',' && ++pp->i);
    if (peek(pp) != ')') { pattern_fail(pp, "expected ) after PERMUTE"); return 0; }
    pp->i++;
    /* Every order of the items, in lexicographic order of positions. */
    alt = new_node(pp, N_ALT);
    for (i = 0; i < count; i++) perm[i] = i;
    for (;;) {
        seq = new_node(pp, N_SEQ);
        append_child(pp, alt, seq);
        for (i = 0; i < count && pp->status == DB_OK; i++) {
            /* A node has one sibling link, so each use of an item is a copy
             * of its root sharing the item's children. */
            item = items[perm[i]];
            copy = new_node(pp, N_SEQ);
            if (!copy || !item) continue;
            *NODE(pp, copy) = *NODE(pp, item);
            NODE(pp, copy)->next = 0;
            append_child(pp, seq, copy);
        }
        if (pp->status != DB_OK) return 0;
        /* Next permutation. */
        for (i = count; i-- > 1 && perm[i - 1] > perm[i];) {}
        if (!i) break;
        for (j = count - 1; perm[j] < perm[i - 1]; j--) {}
        k = perm[i - 1]; perm[i - 1] = perm[j]; perm[j] = k;
        for (j = count - 1; i < j; i++, j--) { k = perm[i]; perm[i] = perm[j]; perm[j] = k; }
    }
    return alt;
}

static size_t primary(pparse_t *pp, size_t depth)
{
    char name[64];
    size_t x;
    int ch;
    ch = peek(pp);
    if (depth > 64) { pattern_fail(pp, "row pattern nested too deeply"); return 0; }
    if (ch == '(') {
        pp->i++;
        x = alternation(pp, depth + 1);
        if (peek(pp) != ')') { pattern_fail(pp, "expected ) in row pattern"); return 0; }
        pp->i++;
        return x ? x : new_node(pp, N_SEQ);
    }
    if (ch == '^') { pp->i++; return new_node(pp, N_START); }
    if (ch == '$') { pp->i++; return new_node(pp, N_END); }
    if (ch == '{' && pp->i + 1 < pp->n && pp->s[pp->i + 1] == '-') {
        pp->i += 2;
        x = new_node(pp, N_EXCLUDE);
        append_child(pp, x, alternation(pp, depth + 1));
        if (peek(pp) != '-' || pp->i + 1 >= pp->n || pp->s[pp->i + 1] != '}') {
            pattern_fail(pp, "expected -} in row pattern");
            return 0;
        }
        pp->i += 2;
        pp->excludes = 1;
        return x;
    }
    if (!read_name(pp, name)) {
        if (pp->status == DB_OK) pattern_fail(pp, "unexpected character in row pattern");
        return 0;
    }
    if (!strcmp(name, "permute") && peek(pp) == '(') return permute(pp, depth);
    x = new_node(pp, N_VAR);
    if (x) NODE(pp, x)->var = variable(pp, name);
    return x;
}

static size_t term(pparse_t *pp, size_t depth)
{
    size_t x, q, lo, hi;
    int ch;
    x = primary(pp, depth);
    while (pp->status == DB_OK) {
        ch = peek(pp);
        if (ch == '*') { lo = 0; hi = PATTERN_UNBOUNDED; pp->i++; }
        else if (ch == '+') { lo = 1; hi = PATTERN_UNBOUNDED; pp->i++; }
        else if (ch == '?') { lo = 0; hi = 1; pp->i++; }
        else if (ch == '{' && !(pp->i + 1 < pp->n && pp->s[pp->i + 1] == '-')) {
            pp->i++;
            if (!read_count(pp, &lo)) lo = 0;
            if (peek(pp) == ',') {
                pp->i++;
                if (!read_count(pp, &hi)) hi = PATTERN_UNBOUNDED;
            } else hi = lo;
            if (peek(pp) != '}') { pattern_fail(pp, "expected } in row pattern quantifier"); return 0; }
            pp->i++;
            if (hi < lo) { pattern_fail(pp, "invalid row pattern quantifier"); return 0; }
        } else break;
        q = new_node(pp, N_QUANT);
        if (!q) return 0;
        NODE(pp, q)->min = lo;
        NODE(pp, q)->max = hi;
        append_child(pp, q, x);
        if (pp->i < pp->n && pp->s[pp->i] == '?') {
            pp->i++;
            NODE(pp, q)->greedy = 0;
        }
        x = q;
    }
    return x;
}

static size_t sequence(pparse_t *pp, size_t depth)
{
    size_t seq;
    int ch;
    seq = new_node(pp, N_SEQ);
    while (pp->status == DB_OK) {
        ch = peek(pp);
        if (!ch || ch == ')' || ch == '|' || ch == ',' ||
            (ch == '-' && pp->i + 1 < pp->n && pp->s[pp->i + 1] == '}')) break;
        append_child(pp, seq, term(pp, depth));
    }
    return seq;
}

static size_t alternation(pparse_t *pp, size_t depth)
{
    size_t first, alt;
    first = sequence(pp, depth);
    if (peek(pp) != '|') return first;
    alt = new_node(pp, N_ALT);
    append_child(pp, alt, first);
    while (pp->status == DB_OK && peek(pp) == '|') {
        pp->i++;
        append_child(pp, alt, sequence(pp, depth));
    }
    return alt;
}

static size_t emit(pparse_t *pp, int op, size_t a, size_t b)
{
    if (pp->status != DB_OK) return 0;
    if (pp->count == PATTERN_MAX_CODE) { pattern_fail(pp, "row pattern too large"); return 0; }
    if (pp->count == pp->capacity) {
        pattern_ins_t *grown;
        size_t capacity;
        capacity = pp->capacity ? pp->capacity * 2 : 32;
        grown = (pattern_ins_t *)db_alloc(pp->db, capacity * sizeof(*grown));
        if (!grown) { pp->status = db_alloc_error(pp->db); return 0; }
        if (pp->count) memcpy(grown, pp->code, pp->count * sizeof(*grown));
        db_free(pp->db, pp->code);
        pp->code = grown;
        pp->capacity = capacity;
    }
    pp->code[pp->count].op = op;
    pp->code[pp->count].a = a;
    pp->code[pp->count].b = b;
    return pp->count++;
}

static void compile(pparse_t *pp, size_t k, size_t depth)
{
    pnode_t *x;
    size_t child, i, split, chain, at, loop, body, exit_pc, r;
    if (!k || pp->status != DB_OK) return;
    if (depth > 512) { pattern_fail(pp, "row pattern too complex"); return; }
    x = NODE(pp, k);
    switch (x->kind) {
    case N_VAR: emit(pp, P_VAR, x->var, (size_t)pp->excluding); return;
    case N_START: emit(pp, P_START, 0, 0); return;
    case N_END: emit(pp, P_END, 0, 0); return;
    case N_SEQ:
        for (child = x->first; child; child = NODE(pp, child)->next) compile(pp, child, depth + 1);
        return;
    case N_EXCLUDE:
        pp->excluding++;
        compile(pp, x->first, depth + 1);
        pp->excluding--;
        return;
    case N_ALT:
        /* Each alternative but the last: try it, else the rest. The jumps
         * to the end are chained through their spare field until known. */
        chain = 0;
        for (child = x->first; child && pp->status == DB_OK; child = NODE(pp, child)->next) {
            if (!NODE(pp, child)->next) { compile(pp, child, depth + 1); break; }
            split = emit(pp, P_SPLIT, pp->count + 1, 0);
            compile(pp, child, depth + 1);
            at = emit(pp, P_JMP, 0, chain);
            if (pp->status != DB_OK) return;
            chain = at + 1;
            pp->code[split].b = pp->count;
        }
        while (chain && pp->status == DB_OK) {
            at = chain - 1;
            chain = pp->code[at].b;
            pp->code[at].a = pp->count;
            pp->code[at].b = 0;
        }
        return;
    case N_QUANT:
        for (i = 0; i < x->min && pp->status == DB_OK; i++) compile(pp, x->first, depth + 1);
        if (x->max == PATTERN_UNBOUNDED) {
            if (pp->registers == PATTERN_MAX_REGISTERS) { pattern_fail(pp, "row pattern too complex"); return; }
            r = pp->registers++;
            loop = emit(pp, P_SPLIT, 0, 0);
            body = pp->count;
            emit(pp, P_MARK, r, 0);
            compile(pp, x->first, depth + 1);
            emit(pp, P_PROGRESS, r, 0);
            emit(pp, P_JMP, loop, 0);
            exit_pc = pp->count;
            if (pp->status != DB_OK) return;
            pp->code[loop].a = x->greedy ? body : exit_pc;
            pp->code[loop].b = x->greedy ? exit_pc : body;
            return;
        }
        /* Each optional copy is tried only after the one before matched;
         * declining any of them leaves the quantifier. */
        chain = 0;
        for (i = x->min; i < x->max && pp->status == DB_OK; i++) {
            at = emit(pp, P_SPLIT, chain, 0);
            if (pp->status != DB_OK) return;
            chain = at + 1;
            compile(pp, x->first, depth + 1);
        }
        exit_pc = pp->count;
        while (chain && pp->status == DB_OK) {
            at = chain - 1;
            chain = pp->code[at].a;
            pp->code[at].a = x->greedy ? at + 1 : exit_pc;
            pp->code[at].b = x->greedy ? exit_pc : at + 1;
        }
        return;
    default:
        pattern_fail(pp, "invalid row pattern");
    }
}

db_status_t db_pattern_parse(db_t *db, const char *text, size_t size, db_match_t *m, size_t *error_at)
{
    pparse_t pp;
    size_t root;
    struct db_pattern *out;
    memset(&pp, 0, sizeof(pp));
    pp.db = db;
    pp.m = m;
    pp.s = text;
    pp.n = size;
    pp.pool = (pnode_t *)db_alloc(db, PATTERN_MAX_NODES * sizeof(*pp.pool));
    if (!pp.pool) return db_alloc_error(db);
    root = alternation(&pp, 0);
    if (pp.status == DB_OK && peek(&pp)) pattern_fail(&pp, "unexpected character in row pattern");
    if (pp.status == DB_OK && !m->var_count) pattern_fail(&pp, "a row pattern needs a variable");
    compile(&pp, root, 0);
    emit(&pp, P_MATCH, 0, 0);
    *error_at = pp.i;
    db_free(db, pp.pool);
    if (pp.status != DB_OK) { db_free(db, pp.code); return pp.status; }
    out = (struct db_pattern *)db_alloc(db, sizeof(*out));
    if (!out) { db_free(db, pp.code); return db_alloc_error(db); }
    out->code = pp.code;
    out->count = pp.count;
    out->registers = pp.registers;
    out->excludes = pp.excludes;
    m->pattern = out;
    return DB_OK;
}

void db_pattern_free(db_t *db, struct db_pattern *pattern)
{
    if (!pattern) return;
    db_free(db, pattern->code);
    db_free(db, pattern);
}

int db_pattern_excludes(const struct db_pattern *pattern)
{
    return pattern->excludes;
}

void db_match_destroy(db_t *db, db_match_t *m)
{
    if (!m) return;
    if (m->ctx) {
        db_free(db, m->ctx->stack);
        m->ctx->stack = NULL;
        m->ctx->table = NULL;
        db_finalize(m->ctx);
        m->ctx = NULL;
    }
    db_table_destroy(db, m->input_table);
    m->input_table = NULL;
    db_pattern_free(db, m->pattern);
    m->pattern = NULL;
}

/* ---- Evaluation of pattern references ---- */

#define CLASS(st, pos) ((st)->classes[(pos) - (st)->start] & 0x7f)

static size_t visible_end(const db_match_state_t *st, int final)
{
    /* One past the last mapped row a reference may see. */
    if (final || st->current + 1 > st->end) return st->end;
    return st->current + 1;
}

/* The row a reference names, or DB_NONE when there is none. */
static size_t locate(const db_match_state_t *st, const db_pattern_ref_t *ref)
{
    size_t lo, hi, pos, seen;
    long target;
    lo = st->start;
    hi = visible_end(st, ref->final);
    pos = DB_NONE;
    seen = 0;
    if (ref->last) {
        while (hi > lo) {
            hi--;
            if (!(ref->mask & (1UL << CLASS(st, hi)))) continue;
            if (seen++ == ref->offset) { pos = hi; break; }
        }
    } else {
        for (; lo < hi; lo++) {
            if (!(ref->mask & (1UL << CLASS(st, lo)))) continue;
            if (seen++ == ref->offset) { pos = lo; break; }
        }
    }
    if (pos == DB_NONE || !ref->physical) return pos;
    target = (long)pos + ref->physical;
    if (target < 0 || (size_t)target >= st->count) return DB_NONE;
    return (size_t)target;
}

/* A condition that reads only the tested row and rows at fixed distances
 * from it does not depend on how earlier rows were mapped, so its result
 * for a variable and a row can be kept while a partition is matched. */
void db_match_locality(db_match_t *m)
{
    const db_instruction_t *ins;
    const db_pattern_ref_t *ref;
    unsigned long universal;
    size_t v, i;
    universal = (1UL << m->var_count) - 1;
    for (v = 0; v < m->var_count; v++) {
        m->local[v] = 1;
        for (i = 0; m->define[v] && i < ds_vec_size(&m->define[v]->code); i++) {
            ins = (const db_instruction_t *)ds_vec_at(&m->define[v]->code, i);
            if (ins->op == OP_MR_AGG) m->local[v] = 0;
            if (ins->op != OP_MR_COLUMN && ins->op != OP_MR_EXISTS && ins->op != OP_MR_CLASSIFIER) continue;
            ref = ins->value.u.pattern;
            if (!ref->last || ref->offset || ref->final || (ref->mask != universal && !(ref->mask & (1UL << v))))
                m->local[v] = 0;
        }
    }
}

/* A measure's output column: a column measure keeps the input column's
 * definition; other types take the widest parameters, as derived tables do. */
void db_match_column(const db_match_t *m, size_t measure, db_column_t *out)
{
    const db_program_t *program;
    const db_instruction_t *ins;
    program = m->measures[measure];
    memset(out, 0, sizeof(*out));
    ins = (const db_instruction_t *)ds_vec_at((ds_vec_t *)&program->code, 0);
    if (ds_vec_size((ds_vec_t *)&program->code) == 1 && ins->op == OP_MR_COLUMN)
        *out = *(const db_column_t *)ds_vec_at((ds_vec_t *)&m->input_table->columns, ins->value.u.pattern->column);
    else {
        out->type = (db_type_t)program->type;
        /* DECIMAL keeps each value's scale, as derived columns do. */
        if (out->type == DB_TIME || out->type == DB_TIMESTAMP) out->precision = 6;
        if (out->type == DB_INTERVAL_YM) out->precision = DB_QUALIFIER(DB_FIELD_YEAR, DB_FIELD_MONTH);
        if (out->type == DB_INTERVAL_DT) {
            out->precision = DB_QUALIFIER(DB_FIELD_DAY, DB_FIELD_SECOND);
            out->scale = 6;
        }
        if ((int)out->type == DB_NULL || (int)out->type == DB_UNKNOWN) out->type = DB_TEXT;
    }
    out->primary = out->not_null = out->has_default = out->clock_default = out->domain_default = 0;
    out->domain = NULL;
    db_value_clear(&out->default_value);
    out->name = m->measure_names[measure];
}

db_status_t db_match_type(db_stmt_t *s, const db_instruction_t *ins, int *out)
{
    (void)s;
    switch (ins->op) {
    case OP_MR_COLUMN: *out = ins->value.u.pattern->type; break;
    case OP_MR_EXISTS: *out = DB_BOOLEAN; break;
    case OP_MR_CLASSIFIER: *out = DB_TEXT; break;
    case OP_MR_MATCH_NUMBER: *out = DB_BIGINT; break;
    default: *out = ins->value.u.pattern->type; break;
    }
    return DB_OK;
}

typedef struct agg_state {
    db_value_t value;
    db_average_t average;
} agg_state_t;

static db_status_t aggregate(db_stmt_t *s, const db_pattern_ref_t *ref, db_value_t *out)
{
    db_match_state_t *st;
    db_aggregate_t agg;
    agg_state_t state;
    db_value_t value, *saved;
    size_t pos, end;
    unsigned long count;
    db_status_t status;
    st = s->match_state;
    memset(&agg, 0, sizeof(agg));
    agg.kind = ref->kind;
    agg.average_offset = offsetof(agg_state_t, average);
    memset(&state, 0, sizeof(state));
    db_value_clear(&state.value);
    count = 0;
    end = visible_end(st, ref->final);
    status = DB_OK;
    for (pos = st->start; pos < end && status == DB_OK; pos++) {
        if (!(ref->mask & (1UL << CLASS(st, pos)))) continue;
        if (!ref->argument) { count++; continue; }
        /* The argument uses its own stack: the caller's is in use. */
        saved = s->stack;
        s->stack = st->scratch;
        status = db_eval(s, ref->argument, st->rows[pos], &value);
        s->stack = saved;
        if (status != DB_OK || value.type == DB_NULL) continue;
        if (ref->kind == AGG_COUNT) { count++; continue; }
        if (ref->kind == AGG_MIN || ref->kind == AGG_MAX) {
            int cmp;
            cmp = state.value.type == DB_NULL ? 0 : db_compare_values(&value, &state.value);
            if (state.value.type == DB_NULL || (ref->kind == AGG_MIN ? cmp < 0 : cmp > 0)) state.value = value;
            continue;
        }
        status = db_fold_value(s, &agg, &state.value, value);
    }
    if (status != DB_OK) return status;
    if (ref->kind == AGG_COUNT) {
        if (count > (unsigned long)DB_INTEGER_MAX) return db_fail(s->db, DB_RANGE, 0, "COUNT exceeds INTEGER range");
        out->type = DB_INTEGER;
        out->u.basic.integer = (long)count;
        return DB_OK;
    }
    if (ref->kind == AGG_AVG && state.value.type == DB_INTERVAL)
        return db_pgi_scale(s->db, &state.value, (double)state.average.count, 1, 0, out);
    if (ref->kind == AGG_AVG) {
        (void)db_aggregate_result(s->db, AGG_AVG, &state.average, out);
        if (ref->argument && db_is_interval(ref->argument->type))
            db_interval_average(s->db, ref->argument->type, out);
        return DB_OK;
    }
    *out = state.value;
    return DB_OK;
}

db_status_t db_match_value(db_stmt_t *s, const db_instruction_t *ins, db_value_t *out)
{
    db_match_state_t *st;
    const db_pattern_ref_t *ref;
    size_t pos;
    st = s->match_state;
    ref = ins->value.u.pattern;
    db_value_clear(out);
    if (!st) return db_fail(s->db, DB_ERROR, ins->offset, "pattern reference outside a match");
    if (ins->op == OP_MR_MATCH_NUMBER) {
        *out = db_row_id_value(st->match_number);
        return DB_OK;
    }
    if (ins->op == OP_MR_AGG) return aggregate(s, ref, out);
    pos = locate(st, ref);
    if (ins->op == OP_MR_EXISTS) {
        out->type = DB_BOOLEAN;
        out->u.basic.integer = pos != DB_NONE;
        return DB_OK;
    }
    if (pos == DB_NONE) return DB_OK;
    if (ins->op == OP_MR_CLASSIFIER) {
        const char *name;
        /* Rows outside the match have no variable. */
        if (pos < st->start || pos >= st->end) return DB_OK;
        name = st->match->var_names[CLASS(st, pos)];
        out->type = DB_TEXT;
        out->u.basic.text.data = name;
        out->u.basic.text.size = strlen(name);
        return DB_OK;
    }
    *out = st->rows[pos][ref->column];
    return DB_OK;
}

/* ---- Matching ---- */

typedef struct matcher {
    db_stmt_t *ctx;
    db_match_t *m;
    db_match_state_t *st;
    size_t *stack;
    size_t depth, capacity;
    size_t *registers;
    unsigned long steps;
    unsigned char *known;          /* Local conditions: 0 unknown, 1 false, 2 true. */
} matcher_t;

static db_status_t holds(matcher_t *mt, size_t var, size_t pos, int excluded, int *yes)
{
    db_value_t value;
    db_status_t status;
    db_match_state_t *st;
    st = mt->st;
    st->classes[pos - st->start] = (unsigned char)(var | (excluded ? 0x80 : 0));
    st->end = pos + 1;
    st->current = pos;
    *yes = 1;
    if (!mt->m->define[var]) return DB_OK;
    if (mt->known && mt->known[var * st->count + pos]) {
        *yes = mt->known[var * st->count + pos] == 2;
        return DB_OK;
    }
    status = db_eval(mt->ctx, mt->m->define[var], st->rows[pos], &value);
    if (status != DB_OK) return status;
    *yes = value.type == DB_BOOLEAN && value.u.basic.integer;
    if (mt->known && mt->m->local[var]) mt->known[var * st->count + pos] = (unsigned char)(*yes ? 2 : 1);
    return DB_OK;
}

static db_status_t push(matcher_t *mt, size_t pc, size_t pos)
{
    size_t need, regs;
    regs = mt->m->pattern->registers;
    need = mt->depth + 2 + regs;
    if (need > mt->capacity) {
        size_t capacity, *grown;
        capacity = mt->capacity ? mt->capacity * 2 : 256;
        while (capacity < need) capacity *= 2;
        grown = (size_t *)db_alloc(mt->ctx->db, capacity * sizeof(*grown));
        if (!grown) return db_alloc_error(mt->ctx->db);
        if (mt->depth) memcpy(grown, mt->stack, mt->depth * sizeof(*grown));
        db_free(mt->ctx->db, mt->stack);
        mt->stack = grown;
        mt->capacity = capacity;
    }
    if (regs) memcpy(mt->stack + mt->depth, mt->registers, regs * sizeof(size_t));
    mt->stack[mt->depth + regs] = pc;
    mt->stack[mt->depth + regs + 1] = pos;
    mt->depth = need;
    return DB_OK;
}

/* The preferred match starting at start: *end is one past its last row,
 * or DB_NONE when there is none. */
static db_status_t find_match(matcher_t *mt, size_t start, size_t *end)
{
    const struct db_pattern *pat;
    const pattern_ins_t *ins;
    size_t pc, pos, regs;
    int yes;
    db_status_t status;
    pat = mt->m->pattern;
    regs = pat->registers;
    mt->depth = 0;
    pc = 0;
    pos = start;
    *end = DB_NONE;
    mt->st->start = start;
    mt->st->end = start;
    for (;;) {
        if (++mt->steps > PATTERN_STEP_LIMIT)
            return db_fail(mt->ctx->db, DB_LIMIT, 0, "row pattern matching exceeded its step limit");
        if ((mt->steps & 4095) == 0 && DB_INTERRUPTED(mt->ctx->db)) return DB_CANCELLED;
        ins = &pat->code[pc];
        switch (ins->op) {
        case P_VAR:
            if (pos < mt->st->count) {
                status = holds(mt, ins->a, pos, (int)ins->b, &yes);
                if (status != DB_OK) return status;
                if (yes) { pos++; pc++; continue; }
            }
            break;
        case P_SPLIT:
            status = push(mt, ins->b, pos);
            if (status != DB_OK) return status;
            pc = ins->a;
            continue;
        case P_JMP: pc = ins->a; continue;
        case P_START: if (pos == 0) { pc++; continue; } break;
        case P_END: if (pos == mt->st->count) { pc++; continue; } break;
        case P_MARK: mt->registers[ins->a] = pos; pc++; continue;
        case P_PROGRESS: if (pos != mt->registers[ins->a]) { pc++; continue; } break;
        default:
            *end = pos;
            mt->st->end = pos;
            return DB_OK;
        }
        /* Backtrack to the most recent choice point. */
        if (!mt->depth) return DB_OK;
        mt->depth -= 2 + regs;
        if (regs) memcpy(mt->registers, mt->stack + mt->depth, regs * sizeof(size_t));
        pc = mt->stack[mt->depth + regs];
        pos = mt->stack[mt->depth + regs + 1];
    }
}

/* ---- Output ---- */

static db_status_t emit_row(db_stmt_t *s, db_derived_t *d, matcher_t *mt, size_t row_pos, int measured)
{
    db_match_t *m;
    db_table_t *t;
    db_row_slot_t slot;
    db_value_t value, *in;
    size_t i, k, width;
    db_status_t status;
    m = d->match;
    t = d->table;
    width = ds_vec_size(&t->columns);
    if (t->last_id == DB_ROW_ID_MAX) return db_fail(s->db, DB_LIMIT, 0, "too many derived rows");
    slot.id = ++t->last_id;
    slot.stored = (db_value_t *)db_calloc(s->db, width, sizeof(*slot.stored));
    if (!slot.stored) return db_alloc_error(s->db);
    if (ds_vec_push(&t->rows, &slot) != DS_OK) { db_free(s->db, slot.stored); return db_alloc_error(s->db); }
    in = row_pos != DB_NONE ? mt->st->rows[row_pos] : NULL;
    for (i = 0; i < m->output_count; i++) {
        k = m->output[i];
        db_value_clear(&value);
        if (k >= DB_NONE - DB_MAX_COLUMNS) {
            if (measured) {
                status = db_eval(mt->ctx, m->measures[DB_NONE - k], in ? in : mt->st->rows[0], &value);
                if (status != DB_OK) return status;
            }
        } else if (in) value = in[k];
        /* As derived tables do: TEXT is copied, other cells widen in place. */
        if (db_is_string(value.type)) {
            status = db_copy_cell(s->db, (db_column_t *)ds_vec_at(&t->columns, i), &value, &slot.stored[i]);
            if (status != DB_OK) return status;
        } else {
            db_widen(&value, ((db_column_t *)ds_vec_at(&t->columns, i))->type);
            slot.stored[i] = value;
        }
    }
    return DB_OK;
}

static int same_partition(const db_match_t *m, db_value_t **a, db_value_t **b)
{
    size_t i;
    const db_value_t *x, *y;
    for (i = 0; i < m->partition_count; i++) {
        x = &(*a)[m->partition[i]];
        y = &(*b)[m->partition[i]];
        if ((x->type == DB_NULL) != (y->type == DB_NULL)) return 0;
        if (db_compare_values(x, y)) return 0;
    }
    return 1;
}

static int compare_rows(const void *a, const void *b, void *user)
{
    const db_match_t *m;
    const db_value_t *x, *y;
    size_t i, column;
    int cmp, descending, nulls_first;
    m = (const db_match_t *)user;
    for (i = 0; i < m->partition_count + m->order_count; i++) {
        if (i < m->partition_count) {
            column = m->partition[i];
            descending = 0;
            nulls_first = 1;
        } else {
            column = m->order[i - m->partition_count].column;
            descending = m->order[i - m->partition_count].descending;
            nulls_first = m->order[i - m->partition_count].nulls_first;
        }
        x = &(*(db_value_t *const *)a)[column];
        y = &(*(db_value_t *const *)b)[column];
        if (x->type == DB_NULL || y->type == DB_NULL) {
            if (x->type == y->type) continue;
            return (x->type == DB_NULL) == nulls_first ? -1 : 1;
        }
        cmp = db_compare_values(x, y);
        if (cmp) return descending ? -cmp : cmp;
    }
    return 0;
}

static db_status_t skip_target(matcher_t *mt, size_t start, size_t end, size_t *next)
{
    db_match_t *m;
    size_t pos, found;
    m = mt->m;
    if (m->skip == SKIP_PAST_LAST) { *next = end > start ? end : start + 1; return DB_OK; }
    if (m->skip == SKIP_NEXT_ROW) { *next = start + 1; return DB_OK; }
    found = DB_NONE;
    for (pos = start; pos < end; pos++) {
        if (!(m->skip_mask & (1UL << CLASS(mt->st, pos)))) continue;
        found = pos;
        if (m->skip == SKIP_TO_FIRST) break;
    }
    if (found == DB_NONE)
        return db_fail(mt->ctx->db, DB_STATE, 0, "AFTER MATCH SKIP names a variable the match did not use");
    if (found == start)
        return db_fail(mt->ctx->db, DB_STATE, 0, "AFTER MATCH SKIP would start the next match where this one started");
    *next = found;
    return DB_OK;
}

static db_status_t match_partition(db_stmt_t *s, db_derived_t *d, matcher_t *mt)
{
    db_match_state_t *st;
    db_match_t *m;
    size_t start, end, next, pos;
    db_status_t status;
    st = mt->st;
    m = mt->m;
    st->match_number = 0;
    next = 0;
    for (start = 0; start < st->count; start = next) {
        mt->steps = 0;
        status = find_match(mt, start, &end);
        if (status != DB_OK) return status;
        if (end == DB_NONE) {
            /* No match here: the row is unmatched. WITH UNMATCHED ROWS
             * skips past each match, so no earlier match covers it. */
            if (m->rows == MATCH_ALL_UNMATCHED) {
                st->start = st->end = start;
                status = emit_row(s, d, mt, start, 0);
                if (status != DB_OK) return status;
            }
            next = start + 1;
            continue;
        }
        st->match_number++;
        st->start = start;
        st->end = end;
        if (m->rows == MATCH_ONE_ROW) {
            st->current = end > start ? end - 1 : start;
            status = emit_row(s, d, mt, end > start ? end - 1 : start, 1);
        } else if (end == start) {
            if (m->rows == MATCH_ALL_OMIT_EMPTY) status = DB_OK;
            else {
                st->current = start;
                status = emit_row(s, d, mt, start, 1);
            }
        } else {
            status = DB_OK;
            for (pos = start; pos < end && status == DB_OK; pos++) {
                if (st->classes[pos - start] & 0x80) continue;
                st->current = pos;
                status = emit_row(s, d, mt, pos, 1);
            }
        }
        if (status != DB_OK) return status;
        status = skip_target(mt, start, end, &next);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

db_status_t db_match_materialize(db_stmt_t *s, db_derived_t *d)
{
    db_match_t *m;
    db_match_state_t st;
    matcher_t mt;
    ds_vec_t rows;
    db_value_t **list, **scratch, *row, value;
    const db_batch_t *batch;
    size_t i, j, width, count, first;
    db_status_t status;
    m = d->match;
    width = ds_vec_size(&m->input_table->columns);
    ds_vec_init(&rows, sizeof(db_value_t *), &s->db->context);
    memset(&mt, 0, sizeof(mt));
    memset(&st, 0, sizeof(st));
    list = scratch = NULL;
    status = db_execute_at(d->query, &s->clock_value);
    while (status == DB_OK && (status = db_next(d->query, &batch)) == DB_ROW) {
        status = DB_OK;
        for (i = 0; i < batch->row_count && status == DB_OK; i++) {
            if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
            row = (db_value_t *)db_calloc(s->db, width, sizeof(*row));
            if (!row || ds_vec_push(&rows, &row) != DS_OK) {
                db_free(s->db, row);
                status = db_alloc_error(s->db);
                break;
            }
            for (j = 0; j < width && status == DB_OK; j++) {
                status = db_vector_cell(s->db, &batch->columns[j], i, &value);
                if (status != DB_OK) break;
                if (db_is_string(value.type))
                    status = db_copy_cell(s->db, (db_column_t *)ds_vec_at(&m->input_table->columns, j), &value, &row[j]);
                else {
                    db_widen(&value, ((db_column_t *)ds_vec_at(&m->input_table->columns, j))->type);
                    row[j] = value;
                }
            }
        }
    }
    db_reset(d->query);
    if (status == DB_DONE) status = DB_OK;
    count = ds_vec_size(&rows);
    if (status == DB_OK && count) {
        list = (db_value_t **)ds_vec_data(&rows);
        scratch = (db_value_t **)db_alloc(s->db, count * sizeof(*scratch));
        st.classes = (unsigned char *)db_alloc(s->db, count);
        mt.registers = (size_t *)db_calloc(s->db, m->pattern->registers + 1, sizeof(size_t));
        st.scratch = (db_value_t *)db_calloc(s->db, m->ctx->nodes + 1, sizeof(db_value_t));
        if (!scratch || !st.classes || !mt.registers || !st.scratch) status = db_alloc_error(s->db);
        else if (m->partition_count + m->order_count)
            ds_merge_sort(list, count, sizeof(*list), compare_rows, m, scratch);
    }
    mt.ctx = m->ctx;
    mt.m = m;
    mt.st = &st;
    st.match = m;
    m->ctx->match_state = &st;
    m->ctx->clock_value = s->clock_value;
    if (status == DB_OK && count) {
        mt.known = (unsigned char *)db_alloc(s->db, count * m->var_count);
        if (!mt.known) status = db_alloc_error(s->db);
    }
    for (first = 0; status == DB_OK && first < count; first += st.count) {
        st.rows = list + first;
        for (st.count = 1; first + st.count < count && same_partition(m, list + first, list + first + st.count);
             st.count++) {}
        memset(mt.known, 0, st.count * m->var_count);
        status = match_partition(s, d, &mt);
    }
    db_free(s->db, mt.known);
    m->ctx->match_state = NULL;
    for (i = 0; i < count; i++) db_row_destroy(s->db, *(db_value_t **)ds_vec_at(&rows, i), width);
    ds_vec_destroy(&rows);
    db_free(s->db, scratch);
    db_free(s->db, st.classes);
    db_free(s->db, st.scratch);
    db_free(s->db, mt.registers);
    db_free(s->db, mt.stack);
    if (status != DB_OK) return status;
    d->ready = 1;
    return DB_OK;
}
