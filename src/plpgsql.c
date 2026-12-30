/* PostgreSQL's PL/pgSQL, read as SQL/PSM: the body of a function, a
 * procedure or a DO block is translated, statement by statement, into the
 * BEGIN ... END that SQL/PSM routines run (sql.c, routine.c).
 *
 *   x := e, x = e            SET x = e
 *   IF ... ELSIF ... END IF  IF ... ELSEIF ... END IF
 *   LOOP, WHILE c LOOP       label: LOOP, label: WHILE c DO, each labelled
 *   FOR i IN a .. b [BY s]   a block of i, its bound and step, and a WHILE
 *   FOR r IN query LOOP      FOR r AS query DO (a list of targets: SET)
 *   FOREACH x IN ARRAY a     FOR over UNNEST (a), x SET from each element
 *   EXIT, CONTINUE [WHEN c]  LEAVE, ITERATE (an integer FOR steps first)
 *   SELECT ... INTO t        SET (t) = (the query's first row), NULLs for
 *                            none; STRICT refuses none (P0002) and more
 *                            than one (P0003)
 *   FOUND                    a count the last SELECT INTO, PERFORM, FETCH
 *                            or change of rows (ROW_COUNT) left
 *   PERFORM q                SET a count = (SELECT COUNT(*) FROM (SELECT q))
 *   RAISE EXCEPTION 'f', ... SIGNAL SQLSTATE 'P0001' (or the condition's,
 *                            USING ERRCODE's) with format('f', ...)'s text;
 *                            other levels do nothing; RAISE; is RESIGNAL
 *   EXCEPTION WHEN c THEN    an EXIT HANDLER of the block, SQLERRM and
 *                            SQLSTATE read by GET DIAGNOSTICS
 *   RETURN e                 RETURN e (a procedure's RETURN leaves it)
 *   EXECUTE e                EXECUTE IMMEDIATE e
 *
 * What has no counterpart there (record variables but a FOR loop's, %TYPE,
 * RETURN NEXT and QUERY, EXECUTE ... INTO or USING, RETURNING ... INTO,
 * cursor arguments) is refused with 0A000, a syntax error with 42601, at
 * its offset in the body. */
#include "internal.h"

#include <stdio.h>
#include <string.h>

enum { P_END, P_WORD, P_QUOTED, P_STRING, P_NUMBER, P_PARAM, P_PUNCT, P_OP };

typedef struct ptoken {
    int kind;
    size_t start, end;
} ptoken_t;

/* A loop or a labelled block around the statements being read. */
typedef struct ploop {
    char user[64];                 /* Its PL/pgSQL label, or "". */
    char leave[80];                /* The SQL/PSM label EXIT leaves. */
    char again[80];                /* The loop's label CONTINUE iterates. */
    char step[200];                /* An integer FOR's step, which CONTINUE takes first. */
    int block;                     /* A block: EXIT only. */
} ploop_t;

typedef struct pl {
    db_t *db;
    const char *src;
    size_t size;
    ptoken_t *tok;
    size_t count, at, tok_room;
    char *out;
    size_t used, room;
    int nomem, failed;
    const char *const *params;
    size_t nparams;
    char vars[64][64];             /* Declared names, lowercased unless quoted. */
    int record[64];                /* ... that are record variables (1), or of a row type (2): */
    const db_table_t *rowtype[64]; /* ... whose columns "r.c" are its fields. */
    size_t nvars;
    /* A record that SELECT * INTO or RETURNING * INTO fills from one
     * table: its name and that table, whose row type it takes. */
    char bound[16][64];
    const db_table_t *bound_table[16];
    size_t nbound;
    char aliases[16][64];          /* name ALIAS FOR $n. */
    size_t alias_of[16], naliases;
    ploop_t loops[48];
    size_t nloops;
    unsigned serial;
    int kind, found, handler, fetch, raises, performs, is_void;
    int setof;                     /* RETURNS SETOF or TABLE: RETURN NEXT and RETURN QUERY give its rows. */
    db_plpgsql_trigger_t *trigger; /* A trigger function's: its table and TG_ values. */
    char top[80];                  /* The outermost block's label. */
    const char *state;
    char why[200];
    size_t where;
} pl_t;

/* ---- tokens ------------------------------------------------------------------------ */

static int ident_start(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 128;
}

static int ident_char(int c)
{
    return ident_start(c) || (c >= '0' && c <= '9') || c == '$';
}

static int digit(int c)
{
    return c >= '0' && c <= '9';
}

static int op_char(int c)
{
    return c && strchr("+-*/<>=~!@#%^&|`?", c) != NULL;
}

static void fail_at(pl_t *pl, size_t offset, const char *state, const char *why)
{
    if (pl->failed) return;
    pl->failed = 1;
    pl->state = state;
    strncpy(pl->why, why, sizeof(pl->why) - 1);
    pl->why[sizeof(pl->why) - 1] = '\0';
    pl->where = offset;
}

static void fail(pl_t *pl, size_t k, const char *state, const char *why)
{
    fail_at(pl, k < pl->count ? pl->tok[k].start : pl->size, state, why);
}

static void syntax(pl_t *pl, size_t k)
{
    char why[120];
    size_t n;
    if (k >= pl->count || pl->tok[k].kind == P_END) {
        fail(pl, k, "42601", "syntax error at end of input");
        return;
    }
    n = pl->tok[k].end - pl->tok[k].start;
    if (n > 60) n = 60;
    sprintf(why, "syntax error at or near \"%.*s\"", (int)n, pl->src + pl->tok[k].start);
    fail(pl, k, "42601", why);
}

static void unsupported(pl_t *pl, size_t k, const char *why)
{
    fail(pl, k, "0A000", why);
}

static int push_token(pl_t *pl, int kind, size_t start, size_t end)
{
    if (pl->count == pl->tok_room) {
        ptoken_t *grown;
        size_t room;
        room = pl->tok_room ? pl->tok_room * 2 : 256;
        grown = (ptoken_t *)db_alloc(pl->db, room * sizeof(*grown));
        if (!grown) { pl->nomem = 1; return 0; }
        if (pl->count) memcpy(grown, pl->tok, pl->count * sizeof(*grown));
        db_free(pl->db, pl->tok);
        pl->tok = grown;
        pl->tok_room = room;
    }
    pl->tok[pl->count].kind = kind;
    pl->tok[pl->count].start = start;
    pl->tok[pl->count].end = end;
    pl->count++;
    return 1;
}

/* PostgreSQL's lexical rules, enough to find statements, keywords and
 * strings: comments nest, strings are '...', E'...' and $tag$...$tag$. */
static int tokenize(pl_t *pl)
{
    const char *s;
    size_t i, n, start;
    int kind, c;
    s = pl->src;
    n = pl->size;
    i = 0;
    for (;;) {
        for (;;) {
            while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r' || s[i] == '\f' ||
                             s[i] == '\v'))
                i++;
            if (i + 1 < n && s[i] == '-' && s[i + 1] == '-') {
                while (i < n && s[i] != '\n') i++;
                continue;
            }
            if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
                size_t depth;
                depth = 1;
                start = i;
                i += 2;
                while (i < n && depth) {
                    if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') { depth++; i += 2; }
                    else if (i + 1 < n && s[i] == '*' && s[i + 1] == '/') { depth--; i += 2; }
                    else i++;
                }
                if (depth) { fail_at(pl, start, "42601", "unterminated /* comment"); return 0; }
                continue;
            }
            break;
        }
        start = i;
        if (i >= n) return push_token(pl, P_END, n, n);
        c = (unsigned char)s[i];
        if (c == '\'' || ((c == 'E' || c == 'e' || c == 'B' || c == 'b' || c == 'X' || c == 'x' || c == 'N' ||
                           c == 'n') && i + 1 < n && s[i + 1] == '\'')) {
            int backslash;
            backslash = c == 'E' || c == 'e';
            if (c != '\'') i++;
            i++;
            for (;;) {
                if (i >= n) { fail_at(pl, start, "42601", "unterminated quoted string"); return 0; }
                if (backslash && s[i] == '\\' && i + 1 < n) { i += 2; continue; }
                if (s[i] == '\'') {
                    if (i + 1 < n && s[i + 1] == '\'') { i += 2; continue; }
                    i++;
                    break;
                }
                i++;
            }
            kind = P_STRING;
        } else if (c == '$' && i + 1 < n && digit((unsigned char)s[i + 1])) {
            i++;
            while (i < n && digit((unsigned char)s[i])) i++;
            kind = P_PARAM;
        } else if (c == '$') {
            /* $tag$ ... $tag$ */
            size_t t, k, tag;
            t = i + 1;
            while (t < n && s[t] != '$' && ident_char((unsigned char)s[t])) t++;
            if (t >= n || s[t] != '$') { fail_at(pl, start, "42601", "syntax error at or near \"$\""); return 0; }
            tag = t - i + 1;
            for (k = t + 1; k + tag <= n && memcmp(s + k, s + i, tag); k++) {}
            if (k + tag > n) { fail_at(pl, start, "42601", "unterminated dollar-quoted string"); return 0; }
            i = k + tag;
            kind = P_STRING;
        } else if (c == '"') {
            i++;
            for (;;) {
                if (i >= n) { fail_at(pl, start, "42601", "unterminated quoted identifier"); return 0; }
                if (s[i] == '"') {
                    if (i + 1 < n && s[i + 1] == '"') { i += 2; continue; }
                    i++;
                    break;
                }
                i++;
            }
            kind = P_QUOTED;
        } else if (ident_start(c)) {
            while (i < n && ident_char((unsigned char)s[i])) i++;
            kind = P_WORD;
        } else if (digit(c) || (c == '.' && i + 1 < n && digit((unsigned char)s[i + 1]))) {
            while (i < n && digit((unsigned char)s[i])) i++;
            if (i < n && s[i] == '.' && !(i + 1 < n && s[i + 1] == '.')) {
                i++;
                while (i < n && digit((unsigned char)s[i])) i++;
            }
            if (i + 1 < n && (s[i] == 'e' || s[i] == 'E') &&
                (digit((unsigned char)s[i + 1]) ||
                 ((s[i + 1] == '+' || s[i + 1] == '-') && i + 2 < n && digit((unsigned char)s[i + 2])))) {
                i += 2;
                while (i < n && digit((unsigned char)s[i])) i++;
            }
            kind = P_NUMBER;
        } else if (c == ':' && i + 1 < n && (s[i + 1] == '=' || s[i + 1] == ':')) {
            i += 2;
            kind = P_OP;
        } else if (c == '.' && i + 1 < n && s[i + 1] == '.') {
            i += 2;
            kind = P_OP;
        } else if (op_char(c)) {
            size_t k;
            int special;
            while (i < n && op_char((unsigned char)s[i]) && !(s[i] == '-' && i + 1 < n && s[i + 1] == '-') &&
                   !(s[i] == '/' && i + 1 < n && s[i + 1] == '*'))
                i++;
            /* PostgreSQL's rule: + or - ends an operator only beside one of ~!@#%^&|`? */
            special = 0;
            for (k = start; k < i; k++) if (strchr("~!@#%^&|`?", s[k])) special = 1;
            while (!special && i - start > 1 && (s[i - 1] == '+' || s[i - 1] == '-')) i--;
            kind = P_OP;
        } else {
            i++;
            kind = P_PUNCT;
        }
        if (!push_token(pl, kind, start, i)) return 0;
    }
}

static int is(const pl_t *pl, size_t k, const char *word)
{
    size_t i, n;
    const char *t;
    if (k >= pl->count || pl->tok[k].kind != P_WORD) return 0;
    n = pl->tok[k].end - pl->tok[k].start;
    t = pl->src + pl->tok[k].start;
    for (i = 0; i < n; i++)
        if (!word[i] || (t[i] >= 'A' && t[i] <= 'Z' ? t[i] + 'a' - 'A' : t[i]) != word[i]) return 0;
    return !word[n];
}

static int punct(const pl_t *pl, size_t k, int c)
{
    return k < pl->count && (pl->tok[k].kind == P_PUNCT || pl->tok[k].kind == P_OP) &&
           pl->tok[k].end - pl->tok[k].start == 1 && pl->src[pl->tok[k].start] == c;
}

static int op(const pl_t *pl, size_t k, const char *text)
{
    size_t n;
    n = strlen(text);
    return k < pl->count && pl->tok[k].kind == P_OP && pl->tok[k].end - pl->tok[k].start == n &&
           !memcmp(pl->src + pl->tok[k].start, text, n);
}

static int name_token(const pl_t *pl, size_t k)
{
    return k < pl->count && (pl->tok[k].kind == P_WORD || pl->tok[k].kind == P_QUOTED);
}

/* A name token as compared: a word lowercased, a quoted one unquoted. */
static void name_of(const pl_t *pl, size_t k, char *out, size_t room)
{
    const char *t;
    size_t n, i, j;
    t = pl->src + pl->tok[k].start;
    n = pl->tok[k].end - pl->tok[k].start;
    j = 0;
    if (pl->tok[k].kind == P_QUOTED) {
        for (i = 1; i + 1 < n && j + 1 < room; i++) {
            out[j++] = t[i];
            if (t[i] == '"') i++;
        }
    } else
        for (i = 0; i < n && j + 1 < room; i++) out[j++] = (char)(t[i] >= 'A' && t[i] <= 'Z' ? t[i] + 'a' - 'A' : t[i]);
    out[j] = '\0';
}

/* ---- output ------------------------------------------------------------------------ */

static void put_n(pl_t *pl, const char *text, size_t n)
{
    if (pl->nomem) return;
    if (pl->used + n + 1 > pl->room) {
        char *grown;
        size_t room;
        room = pl->room ? pl->room : 1024;
        while (room < pl->used + n + 1) room *= 2;
        grown = (char *)db_alloc(pl->db, room);
        if (!grown) { pl->nomem = 1; return; }
        if (pl->used) memcpy(grown, pl->out, pl->used);
        db_free(pl->db, pl->out);
        pl->out = grown;
        pl->room = room;
    }
    memcpy(pl->out + pl->used, text, n);
    pl->used += n;
    pl->out[pl->used] = '\0';
}

static void put(pl_t *pl, const char *text)
{
    put_n(pl, text, strlen(text));
}

static void put_span(pl_t *pl, size_t from, size_t to);

static void put_name(pl_t *pl, const char *side, const char *name)
{
    put(pl, "\"");
    put(pl, side);
    put(pl, ".");
    for (; *name; name++) put_n(pl, *name == '"' ? "\"\"" : name, 1 + (*name == '"'));
    put(pl, "\"");
}

/* n bytes of a name in double quotes, quotes doubled. */
static void put_quoted(pl_t *pl, const char *name, size_t n)
{
    size_t i;
    put(pl, "\"");
    for (i = 0; i < n; i++) put_n(pl, name[i] == '"' ? "\"\"" : name + i, 1 + (name[i] == '"'));
    put(pl, "\"");
}

/* A catalog key (name or schema.name) as a quoted, qualified name. */
static void put_key(pl_t *pl, const char *key)
{
    const char *dot;
    dot = strchr(key, '.');
    if (dot) {
        put_quoted(pl, key, (size_t)(dot - key));
        put(pl, ".");
        key = dot + 1;
    }
    put_quoted(pl, key, strlen(key));
}

/* Whether a row type's fields are a composite type's (CREATE TYPE AS),
 * not a table's. */
static int composite_rowtype(const pl_t *pl, const db_table_t *t)
{
    db_table_t **entry;
    const char *key;
    key = t->name;
    entry = (db_table_t **)ds_rh_map_get(&pl->db->catalog, &key);
    return entry && db_is_composite(*entry);
}

/* Whether a row type is a table's that CAST names (a view's is not). */
static int table_rowtype(pl_t *pl, const db_table_t *t)
{
    return db_composite_shape(pl->db, t->name) == t;
}

static size_t table_width(const db_table_t *t);
static const char *table_column(const db_table_t *t, size_t i);

/* The fields "r.c" of a variable r of a row type, a list. */
static void put_targets_of(pl_t *pl, const char *name, const db_table_t *t)
{
    size_t i;
    for (i = 0; i < table_width(t); i++) {
        if (i) put(pl, ", ");
        put_name(pl, name, table_column(t, i));
    }
}

static void put_literal(pl_t *pl, const char *text)
{
    put(pl, "'");
    for (; *text; text++) put_n(pl, *text == '\'' ? "''" : text, 1 + (*text == '\''));
    put(pl, "'");
}

/* A trigger's row, as ROW of its columns' parameters, every one read. */
static void put_row(pl_t *pl, int side)
{
    db_plpgsql_trigger_t *t;
    size_t i;
    t = pl->trigger;
    if (!t->columns) {
        put(pl, "ROW(NULL)");
        return;
    }
    put(pl, "ROW(");
    for (i = 0; i < t->count; i++) {
        if (i) put(pl, ", ");
        put_name(pl, side ? "new" : "old", t->columns[i]);
        t->used[side][i / 8] |= (unsigned char)(1 << (i % 8));
    }
    put(pl, ")");
}

/* NEW.* or OLD.*: its columns' parameters, one after another. */
static void put_columns(pl_t *pl, int side)
{
    db_plpgsql_trigger_t *t;
    size_t i;
    t = pl->trigger;
    if (!t->columns) {
        put(pl, "NULL");
        return;
    }
    for (i = 0; i < t->count; i++) {
        if (i) put(pl, ", ");
        put_name(pl, side ? "new" : "old", t->columns[i]);
        t->used[side][i / 8] |= (unsigned char)(1 << (i % 8));
    }
}

static void put_key(pl_t *pl, const char *key);

/* to_jsonb(NEW) and OLD's, a JSONB object of the row's columns, and
 * to_json(NEW) and row_to_json(NEW), a JSON one in their order, of the
 * table's row type as row_to_json writes it; NULL where the trigger has
 * no such row. A column an expression index keeps is none of them. */
static int put_row_json(pl_t *pl, size_t k)
{
    db_plpgsql_trigger_t *t;
    db_table_t **entry;
    char key[140];
    const char *name;
    size_t i;
    int side, jsonb, first;
    if (!(is(pl, k, "to_jsonb") || is(pl, k, "to_json") || is(pl, k, "row_to_json")) || !punct(pl, k + 1, '(') ||
        !(is(pl, k + 2, "new") || is(pl, k + 2, "old")) || !punct(pl, k + 3, ')'))
        return 0;
    t = pl->trigger;
    side = is(pl, k + 2, "new");
    jsonb = is(pl, k, "to_jsonb");
    if (!t->columns || !t->count || (t->level && !strcmp(t->level, "STATEMENT"))) {
        put(pl, jsonb ? "CAST(NULL AS JSONB)" : "CAST(NULL AS TEXT)");
        return 1;
    }
    put(pl, side ? "CASE WHEN \"tg_op\" <> 'DELETE' THEN " : "CASE WHEN \"tg_op\" <> 'INSERT' THEN ");
    /* A base table's row type names the json object's members. */
    key[0] = '\0';
    if (t->schema && strcmp(t->schema, "public") && strlen(t->schema) < 64 && strlen(t->table) < 64)
        sprintf(key, "%.63s.%.63s", t->schema, t->table);
    else if (strlen(t->table) < 64) sprintf(key, "%.63s", t->table);
    name = key;
    entry = key[0] ? (db_table_t **)ds_rh_map_get(&pl->db->catalog, &name) : NULL;
    if (!jsonb && entry && db_composite_shape(pl->db, key) == *entry) {
        put(pl, "row_to_json(CAST(ROW(");
        for (i = 0, first = 1; i < t->count; i++) {
            if (t->columns[i][0] == '.') continue;
            if (!first) put(pl, ", ");
            first = 0;
            put_name(pl, side ? "new" : "old", t->columns[i]);
            t->used[side][i / 8] |= (unsigned char)(1 << (i % 8));
        }
        put(pl, ") AS ");
        put_key(pl, key);
        put(pl, ")) END");
        return 1;
    }
    put(pl, jsonb ? "jsonb_build_object(" : "JSON_OBJECT(");
    for (i = 0, first = 1; i < t->count; i++) {
        if (t->columns[i][0] == '.') continue;
        if (!first) put(pl, ", ");
        first = 0;
        put_literal(pl, t->columns[i]);
        put(pl, jsonb ? ", " : " VALUE ");
        put_name(pl, side ? "new" : "old", t->columns[i]);
        t->used[side][i / 8] |= (unsigned char)(1 << (i % 8));
    }
    put(pl, jsonb ? ") END" : " NULL ON NULL) END");
    return 1;
}

/* In a trigger function: NEW.c, OLD.c, NEW.*, NEW, OLD, the rows as JSON,
 * TG_ARGV[i], TG_ARGV and the other TG_ names; the tokens they take, 0
 * for any other token. */
static size_t put_trigger_token(pl_t *pl, size_t k, size_t to)
{
    db_plpgsql_trigger_t *t;
    char name[64];
    size_t i;
    t = pl->trigger;
    if (k + 3 < to && put_row_json(pl, k)) return 4;
    if (is(pl, k, "new") || is(pl, k, "old")) {
        int side;
        side = is(pl, k, "new");
        if (!punct(pl, k + 1, '.')) {
            put_row(pl, side);
            return 1;
        }
        if (k + 2 < to && (pl->tok[k + 2].kind == P_OP || pl->tok[k + 2].kind == P_PUNCT) &&
            pl->tok[k + 2].end == pl->tok[k + 2].start + 1 && pl->src[pl->tok[k + 2].start] == '*') {
            put_columns(pl, side);
            return 3;
        }
        if (k + 2 >= to || !name_token(pl, k + 2)) {
            syntax(pl, k + 2);
            return 1;
        }
        name_of(pl, k + 2, name, sizeof(name));
        if (t->columns) {
            for (i = 0; i < t->count && strcmp(t->columns[i], name); i++) {}
            if (i == t->count) {
                char why[160];
                sprintf(why, "record \"%s\" has no field \"%.60s\"", side ? "new" : "old", name);
                fail(pl, k + 2, "42703", why);
                return 3;
            }
            t->used[side][i / 8] |= (unsigned char)(1 << (i % 8));
        }
        put_name(pl, side ? "new" : "old", name);
        return 3;
    }
    if (is(pl, k, "tg_argv")) {
        size_t close, depth;
        if (!punct(pl, k + 1, '[')) {
            /* The whole array. */
            if (!t->nargs) put(pl, "CAST(ARRAY[] AS TEXT ARRAY)");
            else {
                put(pl, "ARRAY[");
                for (i = 0; i < t->nargs; i++) {
                    if (i) put(pl, ", ");
                    put_literal(pl, t->argv[i]);
                }
                put(pl, "]");
            }
            return 1;
        }
        for (close = k + 1, depth = 0; close < to; close++) {
            if (punct(pl, close, '[')) depth++;
            else if (punct(pl, close, ']') && !--depth) break;
        }
        if (close >= to) { syntax(pl, close); return 1; }
        /* Counted from 0; NULL outside the arguments. */
        put(pl, "CAST(CASE (");
        put_span(pl, k + 2, close);
        put(pl, ")");
        for (i = 0; i < t->nargs; i++) {
            char n[40];
            sprintf(n, " WHEN %lu THEN ", (unsigned long)i);
            put(pl, n);
            put_literal(pl, t->argv[i]);
        }
        put(pl, t->nargs ? " END AS TEXT)" : " WHEN 0 THEN NULL END AS TEXT)");
        return close - k + 1;
    }
    if (is(pl, k, "tg_op")) {
        put(pl, "\"tg_op\"");
        return 1;
    }
    if (is(pl, k, "tg_nargs")) {
        char n[24];
        sprintf(n, "%lu", (unsigned long)t->nargs);
        put(pl, n);
        return 1;
    }
    if (is(pl, k, "tg_name") || is(pl, k, "tg_when") || is(pl, k, "tg_level") || is(pl, k, "tg_table_name") ||
        is(pl, k, "tg_relname") || is(pl, k, "tg_table_schema")) {
        const char *value;
        value = is(pl, k, "tg_name") ? t->name : is(pl, k, "tg_when") ? t->when : is(pl, k, "tg_level") ? t->level :
                is(pl, k, "tg_table_schema") ? t->schema : t->table;
        put_literal(pl, value ? value : "");
        return 1;
    }
    return 0;
}

static const db_table_t *var_rowtype(const pl_t *pl, size_t k);
static size_t table_width(const db_table_t *t);
static const char *table_column(const db_table_t *t, size_t i);

/* A variable of a row type: r.c its field "r.c", r.* its fields, r
 * alone their ROW; the tokens it takes. */
static size_t put_rowtype_token(pl_t *pl, size_t k, size_t to, const db_table_t *t)
{
    char name[64], field[64];
    size_t i;
    name_of(pl, k, name, sizeof(name));
    if (punct(pl, k + 1, '.') && k + 2 < to && op(pl, k + 2, "*")) {
        for (i = 0; i < table_width(t); i++) {
            if (i) put(pl, ", ");
            put_name(pl, name, table_column(t, i));
        }
        return 3;
    }
    if (punct(pl, k + 1, '.') && k + 2 < to && name_token(pl, k + 2)) {
        name_of(pl, k + 2, field, sizeof(field));
        for (i = 0; i < table_width(t) && strcmp(table_column(t, i), field); i++) {}
        if (i == table_width(t)) {
            char why[160];
            sprintf(why, "record \"%.60s\" has no field \"%.60s\"", name, field);
            fail(pl, k + 2, "42703", why);
            return 3;
        }
        put_name(pl, name, field);
        return 3;
    }
    {
        /* r alone: the ROW of its fields, of r's row type when CAST names
         * it (so (r).f reads a field, and its fields have their names). */
        int typed;
        typed = composite_rowtype(pl, t) || table_rowtype(pl, t);
        put(pl, typed ? "CAST(ROW(" : "ROW(");
        for (i = 0; i < table_width(t); i++) {
            if (i) put(pl, ", ");
            put_name(pl, name, table_column(t, i));
        }
        put(pl, ")");
        if (typed) {
            put(pl, " AS ");
            put_key(pl, t->name);
            put(pl, ")");
        }
    }
    return 1;
}

static size_t put_token(pl_t *pl, size_t k, size_t to)
{
    const ptoken_t *t;
    const db_table_t *rowtype;
    int dotted;
    t = &pl->tok[k];
    dotted = k > 0 && punct(pl, k - 1, '.');
    if (pl->kind == DB_PLPGSQL_TRIGGER && t->kind == P_WORD && !dotted) {
        size_t used;
        used = put_trigger_token(pl, k, to);
        if (used) return used;
    }
    if ((t->kind == P_WORD || t->kind == P_QUOTED) && !dotted && (rowtype = var_rowtype(pl, k)) != NULL)
        return put_rowtype_token(pl, k, to, rowtype);
    if (t->kind == P_PARAM) {
        unsigned long n;
        size_t i;
        n = 0;
        for (i = t->start + 1; i < t->end && n < 100000UL; i++) n = n * 10 + (unsigned long)(pl->src[i] - '0');
        if (!n || n > pl->nparams) {
            char why[80];
            sprintf(why, "there is no parameter $%lu", n);
            fail(pl, k, "42P02", why);
            return 1;
        }
        put(pl, pl->params[n - 1]);
        return 1;
    }
    if (t->kind == P_WORD && !dotted && !punct(pl, k + 1, '(') && !punct(pl, k + 1, '.')) {
        size_t i;
        char name[64];
        if (pl->found && is(pl, k, "found")) { put(pl, "(\"found rows\" > 0)"); return 1; }
        if (pl->handler && is(pl, k, "sqlerrm")) { put(pl, "\"sqlerrm\""); return 1; }
        if (pl->handler && is(pl, k, "sqlstate")) { put(pl, "\"sqlstate\""); return 1; }
        name_of(pl, k, name, sizeof(name));
        for (i = 0; i < pl->naliases; i++)
            if (!strcmp(pl->aliases[i], name)) { put(pl, pl->params[pl->alias_of[i]]); return 1; }
    }
    put_n(pl, pl->src + t->start, t->end - t->start);
    return 1;
}

/* Tokens from..to (exclusive) as written, the space and comments between
 * them kept, but for $n, aliases, FOUND and a handler's SQLERRM and
 * SQLSTATE. */
static void put_span(pl_t *pl, size_t from, size_t to)
{
    size_t k;
    for (k = from; k < to && !pl->failed;) {
        if (k > from) put_n(pl, pl->src + pl->tok[k - 1].end, pl->tok[k].start - pl->tok[k - 1].end);
        k += put_token(pl, k, to);
    }
}

/* ---- statements ---------------------------------------------------------------------- */

/* The first token from k at depth zero, outside CASE ... END, that is w1
 * or w2, a ';' or the end. */
static size_t scan_to(const pl_t *pl, size_t k, const char *w1, const char *w2)
{
    size_t depth, cases;
    depth = cases = 0;
    for (; k < pl->count && pl->tok[k].kind != P_END; k++) {
        if (punct(pl, k, '(') || punct(pl, k, '[')) depth++;
        else if (punct(pl, k, ')') || punct(pl, k, ']')) { if (depth) depth--; }
        else if (!depth) {
            if (punct(pl, k, ';')) return k;
            if (!cases && ((w1 && is(pl, k, w1)) || (w2 && is(pl, k, w2)))) return k;
            if (is(pl, k, "case")) cases++;
            else if (is(pl, k, "end") && cases) cases--;
        }
    }
    return k;
}

/* A word at depth zero between from and to, NULL-safe: its index or to. */
static size_t find_word(const pl_t *pl, size_t from, size_t to, const char *word)
{
    size_t depth;
    depth = 0;
    for (; from < to; from++) {
        if (punct(pl, from, '(') || punct(pl, from, '[')) depth++;
        else if (punct(pl, from, ')') || punct(pl, from, ']')) { if (depth) depth--; }
        else if (!depth && is(pl, from, word)) return from;
    }
    return to;
}

static void expect_word(pl_t *pl, const char *word)
{
    if (pl->failed) return;
    if (!is(pl, pl->at, word)) { syntax(pl, pl->at); return; }
    pl->at++;
}

static void expect_semi(pl_t *pl)
{
    if (pl->failed) return;
    if (!punct(pl, pl->at, ';')) { syntax(pl, pl->at); return; }
    pl->at++;
}

/* END word [label] ; */
static void expect_end(pl_t *pl, const char *word)
{
    expect_word(pl, "end");
    if (word) expect_word(pl, word);
    if (!pl->failed && name_token(pl, pl->at) && !punct(pl, pl->at, ';')) pl->at++;
    expect_semi(pl);
}

static int list_end(const pl_t *pl, size_t k)
{
    return is(pl, k, "end") || is(pl, k, "elsif") || is(pl, k, "elseif") || is(pl, k, "else") || is(pl, k, "when") ||
           is(pl, k, "exception") || k >= pl->count || pl->tok[k].kind == P_END;
}

static void statement(pl_t *pl);

static void statements(pl_t *pl)
{
    while (!pl->failed && !pl->nomem && !list_end(pl, pl->at)) {
        statement(pl);
        put(pl, "\n");
    }
}

static ploop_t *push_loop(pl_t *pl, const char *user, int block)
{
    ploop_t *l;
    if (pl->nloops == sizeof(pl->loops) / sizeof(pl->loops[0])) {
        fail(pl, pl->at, "54000", "blocks and loops nest too deeply");
        return NULL;
    }
    l = &pl->loops[pl->nloops++];
    memset(l, 0, sizeof(*l));
    strcpy(l->user, user);
    l->block = block;
    return l;
}

/* A label of the SQL/PSM text: the PL/pgSQL one quoted, else a new one. */
static void make_label(pl_t *pl, const char *user, const char *kind, char *out)
{
    if (user[0]) {
        size_t i, j;
        out[0] = '"';
        for (i = 0, j = 1; user[i] && j < 76; i++) {
            if (user[i] == '"') out[j++] = '"';
            out[j++] = user[i];
        }
        out[j++] = '"';
        out[j] = '\0';
    } else sprintf(out, "\"%s %u\"", kind, ++pl->serial);
}

static void declare_var(pl_t *pl, size_t k, int record)
{
    if (pl->nvars == sizeof(pl->vars) / sizeof(pl->vars[0])) return;
    name_of(pl, k, pl->vars[pl->nvars], sizeof(pl->vars[0]));
    pl->rowtype[pl->nvars] = NULL;
    pl->record[pl->nvars++] = record;
}

/* 2 of a row type, 1 a record variable, 0 a declared other, -1 not declared. */
static int var_kind(const pl_t *pl, size_t k)
{
    char name[64];
    size_t i;
    name_of(pl, k, name, sizeof(name));
    for (i = pl->nvars; i-- > 0;)
        if (!strcmp(pl->vars[i], name)) return pl->record[i];
    return -1;
}

/* The table of a variable of a row type at token k, or NULL. */
static const db_table_t *var_rowtype(const pl_t *pl, size_t k)
{
    char name[64];
    size_t i;
    if (!name_token(pl, k)) return NULL;
    name_of(pl, k, name, sizeof(name));
    for (i = pl->nvars; i-- > 0;)
        if (!strcmp(pl->vars[i], name)) return pl->record[i] == 2 ? pl->rowtype[i] : NULL;
    return NULL;
}

/* A row type's fields: a composite type's, or a table's visible columns. */
static size_t table_width(const db_table_t *t)
{
    return db_field_count(t);
}

static const db_column_t *table_field(const db_table_t *t, size_t i)
{
    const db_column_t *c;
    size_t at;
    at = 0;
    do c = db_field_next(t, &at);
    while (c && i--);
    return c;
}

static const char *table_column(const db_table_t *t, size_t i)
{
    return table_field(t, i)->name;
}

/* The table or view [schema.]name at token k names (the default schema
 * first; a schema only when qualified), NULL for none; *end the token
 * after the name. */
static const db_table_t *table_named(pl_t *pl, size_t k, size_t *end, int qualified)
{
    char schema[64], name[64], key[140];
    const char *keys[2], *at;
    db_table_t **found;
    size_t i;
    *end = k;
    if (!name_token(pl, k)) return NULL;
    schema[0] = '\0';
    name_of(pl, k, name, sizeof(name));
    *end = k + 1;
    if (qualified && punct(pl, k + 1, '.') && name_token(pl, k + 2)) {
        strcpy(schema, name);
        name_of(pl, k + 2, name, sizeof(name));
        *end = k + 3;
    }
    keys[0] = keys[1] = NULL;
    if (schema[0]) {
        sprintf(key, "%s.%s", schema, name);
        keys[0] = key;
    } else {
        at = db_name_schema(pl->db);
        if (at && strlen(at) < 64) {
            sprintf(key, "%s.%s", at, name);
            keys[0] = key;
        }
        keys[1] = name;
    }
    for (i = 0; i < 2; i++) {
        if (!keys[i]) continue;
        found = (db_table_t **)ds_rh_map_get(&pl->db->catalog, &keys[i]);
        if (found && qualified == 2 && db_is_composite(*found)) return db_composite_shape(pl->db, (*found)->name);
        if (found && !(*found)->sequence && !db_is_function(*found) && !db_is_trigger(*found) &&
            !db_is_domain(*found) && !db_is_assertion(*found) && !db_is_schema(*found) && !db_is_module(*found))
            return *found;
    }
    return NULL;
}

static const db_table_t *find_table(pl_t *pl, size_t k, size_t *end)
{
    return table_named(pl, k, end, 1);
}

/* A column's type as a declaration writes it: its domain's base type, a
 * composite type's name. */
static void put_column_type(pl_t *pl, const db_column_t *column)
{
    db_sql_text_t b;
    db_column_t base;
    base = *column;
    if (base.type != DB_RECORD) base.domain = NULL;
    memset(&b, 0, sizeof(b));
    b.db = pl->db;
    db_sql_column_type(&b, &base);
    if (b.failed) pl->nomem = 1;
    else put_n(pl, b.data, b.size);
    db_free(pl->db, b.data);
}

/* A variable of a row type: its fields "r.c" declared, one a column. A
 * composite type's variable also has "r.", of the type: the whole value
 * its default (the tokens from to to, if any) or an assignment computes
 * once (routine.c fills it as PL/pgSQL does), the fields then its. */
static void declare_rowtype(pl_t *pl, size_t k, const db_table_t *t, size_t from, size_t to)
{
    char name[64];
    size_t i;
    int composite;
    declare_var(pl, k, 2);
    if (pl->nvars && pl->record[pl->nvars - 1] == 2) pl->rowtype[pl->nvars - 1] = t;
    name_of(pl, k, name, sizeof(name));
    composite = composite_rowtype(pl, t);
    if (composite) {
        put(pl, "DECLARE ");
        put_name(pl, name, "");
        put(pl, " ");
        put_key(pl, t->name);
        if (from < to) {
            put(pl, " DEFAULT (");
            put_span(pl, from, to);
            put(pl, ")");
        }
        put(pl, ";\n");
    }
    for (i = 0; i < table_width(t); i++) {
        put(pl, "DECLARE ");
        put_name(pl, name, table_column(t, i));
        put(pl, " ");
        put_column_type(pl, table_field(t, i));
        if (composite && from < to) {
            put(pl, " DEFAULT (");
            put_name(pl, name, "");
            put(pl, ").");
            put_quoted(pl, table_column(t, i), strlen(table_column(t, i)));
        }
        put(pl, ";\n");
    }
}

/* Targets [from, to) spans: a variable of a row type stands for its
 * fields. Their number, and the i-th of them. */
static size_t target_count(const pl_t *pl, size_t (*targets)[2], size_t n)
{
    const db_table_t *t;
    size_t i, count;
    for (i = count = 0; i < n; i++) {
        t = targets[i][1] == targets[i][0] + 1 ? var_rowtype(pl, targets[i][0]) : NULL;
        count += t ? table_width(t) : 1;
    }
    return count;
}

static void put_target(pl_t *pl, size_t (*targets)[2], size_t n, size_t i)
{
    const db_table_t *t;
    char name[64];
    size_t j;
    for (j = 0; j < n; j++) {
        t = targets[j][1] == targets[j][0] + 1 ? var_rowtype(pl, targets[j][0]) : NULL;
        if (t && i < table_width(t)) {
            name_of(pl, targets[j][0], name, sizeof(name));
            put_name(pl, name, table_column(t, i));
            return;
        }
        if (!t && !i) {
            put_span(pl, targets[j][0], targets[j][1]);
            return;
        }
        i -= t ? table_width(t) : 1;
    }
}

static void put_targets(pl_t *pl, size_t (*targets)[2], size_t n)
{
    size_t i, count;
    count = target_count(pl, targets, n);
    for (i = 0; i < count; i++) {
        if (i) put(pl, ", ");
        put_target(pl, targets, n, i);
    }
}

/* A target list at token k (name[.name], ...): its spans; the token
 * after it, or k on a syntax error (failed). */
static size_t read_targets(pl_t *pl, size_t k, size_t (*targets)[2], size_t room, size_t *n)
{
    size_t end;
    *n = 0;
    for (;;) {
        if (!name_token(pl, k) || *n == room) { syntax(pl, k); return k; }
        end = k + 1;
        while (punct(pl, end, '.') && name_token(pl, end + 1)) end += 2;
        targets[*n][0] = k;
        targets[(*n)++][1] = end;
        k = end;
        if (!punct(pl, k, ',')) return k;
        k++;
    }
}

/* name [CONSTANT] type [COLLATE c] [NOT NULL] [{DEFAULT | := | =} e];
 * name ALIAS FOR $n; name [NO] [SCROLL] CURSOR FOR query; ... */
static void declarations(pl_t *pl)
{
    size_t cursors[32][3], ncursors, k, i, name, type, semi;
    ncursors = 0;
    while (!pl->failed && !pl->nomem && !is(pl, pl->at, "begin") && pl->tok[pl->at].kind != P_END) {
        name = pl->at;
        if (!name_token(pl, name)) { syntax(pl, name); return; }
        k = name + 1;
        if (is(pl, k, "alias")) {
            k++;
            if (!is(pl, k, "for")) { syntax(pl, k); return; }
            k++;
            if (pl->tok[k].kind != P_PARAM || pl->naliases == 16) {
                unsupported(pl, k, "ALIAS FOR names a $n");
                return;
            }
            name_of(pl, name, pl->aliases[pl->naliases], sizeof(pl->aliases[0]));
            pl->alias_of[pl->naliases] = 0;
            for (i = pl->tok[k].start + 1; i < pl->tok[k].end; i++)
                pl->alias_of[pl->naliases] = pl->alias_of[pl->naliases] * 10 + (size_t)(pl->src[i] - '0');
            if (!pl->alias_of[pl->naliases] || pl->alias_of[pl->naliases] > pl->nparams) {
                fail(pl, k, "42P02", "ALIAS FOR names no parameter");
                return;
            }
            pl->alias_of[pl->naliases++]--;
            pl->at = k + 1;
            expect_semi(pl);
            continue;
        }
        if (is(pl, k, "no")) k++;
        if (is(pl, k, "scroll")) k++;
        if (is(pl, k, "cursor")) {
            k++;
            if (punct(pl, k, '(')) { unsupported(pl, k, "cursor arguments are not supported yet"); return; }
            if (!is(pl, k, "for") && !is(pl, k, "is")) { syntax(pl, k); return; }
            semi = scan_to(pl, k + 1, NULL, NULL);
            if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
            if (ncursors == 32) { unsupported(pl, name, "too many cursors"); return; }
            cursors[ncursors][0] = name;
            cursors[ncursors][1] = k + 1;
            cursors[ncursors++][2] = semi;
            declare_var(pl, name, 0);
            pl->at = semi + 1;
            continue;
        }
        if (is(pl, k, "constant")) k++;
        type = k;
        while (k < pl->count && pl->tok[k].kind != P_END && !punct(pl, k, ';') && !is(pl, k, "default") &&
               !op(pl, k, ":=") && !op(pl, k, "=") && !(is(pl, k, "not") && is(pl, k + 1, "null")) &&
               !is(pl, k, "collate"))
            k++;
        if (k == type) { syntax(pl, k); return; }
        for (i = type; i < k && !punct(pl, i, '%'); i++) {}
        if (i < k && is(pl, i + 1, "rowtype") && i + 2 == k) {
            /* t%ROWTYPE: the table's columns, as the fields "r.c". */
            const db_table_t *t;
            size_t end;
            t = find_table(pl, type, &end);
            if (!t || end != i) {
                fail(pl, type, "42P01", "%ROWTYPE names no table");
                return;
            }
            if (!punct(pl, k, ';')) { unsupported(pl, k, "a row type variable takes no default"); return; }
            declare_rowtype(pl, name, t, 0, 0);
            pl->at = k;
            expect_semi(pl);
            continue;
        }
        if (i < k && is(pl, i + 1, "type") && i + 2 == k) {
            /* t.c%TYPE: the column's type. */
            const db_table_t *t;
            const db_column_t *column;
            size_t end, c;
            char field[64];
            t = NULL;
            end = type;
            if (i == type + 3 || i == type + 5) t = table_named(pl, type, &end, i == type + 5);
            if (!t || !punct(pl, end, '.') || end + 2 != i) {
                unsupported(pl, type, "%TYPE names a table's column here");
                return;
            }
            name_of(pl, end + 1, field, sizeof(field));
            for (c = 0; c < table_width(t) && strcmp(table_column(t, c), field); c++) {}
            if (c == table_width(t)) {
                fail(pl, end + 1, "42703", "%TYPE names no column of the table");
                return;
            }
            column = table_field(t, c);
            declare_var(pl, name, 0);
            put(pl, "DECLARE ");
            put_span(pl, name, name + 1);
            put(pl, " ");
            put_column_type(pl, column);
            if (is(pl, k, "not") && is(pl, k + 1, "null")) k += 2;
            if (is(pl, k, "default") || op(pl, k, ":=") || op(pl, k, "=")) {
                semi = scan_to(pl, k + 1, NULL, NULL);
                put(pl, " DEFAULT ");
                put_span(pl, k + 1, semi);
                k = semi;
            }
            pl->at = k;
            expect_semi(pl);
            put(pl, ";\n");
            continue;
        }
        if (i < k) { unsupported(pl, i, "%TYPE and %ROWTYPE name a table here"); return; }
        {
            /* A composite type, or a table's row type: its fields "r.c". */
            const db_table_t *t;
            size_t end;
            t = table_named(pl, type, &end, 2);
            if (t && end == k) {
                /* A composite type's variable takes a default, as the
                 * value's fields. */
                semi = k;
                if ((is(pl, k, "default") || op(pl, k, ":=") || op(pl, k, "=")) && composite_rowtype(pl, t))
                    semi = scan_to(pl, k + 1, NULL, NULL);
                if (!punct(pl, semi, ';')) { unsupported(pl, k, "a row type variable takes no default"); return; }
                declare_rowtype(pl, name, t, semi > k ? k + 1 : 0, semi > k ? semi : 0);
                pl->at = semi;
                expect_semi(pl);
                continue;
            }
        }
        if (k == type + 1 && is(pl, type, "record")) {
            /* A record filled from one table's rows only takes its row type. */
            char rname[64];
            size_t b;
            name_of(pl, name, rname, sizeof(rname));
            for (b = 0; b < pl->nbound && strcmp(pl->bound[b], rname); b++) {}
            semi = scan_to(pl, k, NULL, NULL);
            if (semi != k) { unsupported(pl, k, "a record variable takes no default"); return; }
            if (b < pl->nbound && pl->bound_table[b]) declare_rowtype(pl, name, pl->bound_table[b], 0, 0);
            else {
                /* Any other: SQL/PSM's record here, the columns of the
                 * first row the function compiles for it (routine.c). */
                declare_var(pl, name, 1);
                put(pl, "DECLARE ");
                put_span(pl, name, name + 1);
                put(pl, " RECORD;\n");
            }
            pl->at = semi;
            expect_semi(pl);
            continue;
        }
        declare_var(pl, name, 0);
        put(pl, "DECLARE ");
        put_span(pl, name, name + 1);
        put(pl, " ");
        put_span(pl, type, k);
        if (is(pl, k, "collate")) {
            put(pl, " COLLATE ");
            put_span(pl, k + 1, k + 2);
            k += 2;
        }
        if (is(pl, k, "not") && is(pl, k + 1, "null")) k += 2;
        if (is(pl, k, "default") || op(pl, k, ":=") || op(pl, k, "=")) {
            semi = scan_to(pl, k + 1, NULL, NULL);
            put(pl, " DEFAULT ");
            put_span(pl, k + 1, semi);
            k = semi;
        }
        pl->at = k;
        expect_semi(pl);
        put(pl, ";\n");
    }
    for (i = 0; i < ncursors && !pl->failed; i++) {
        put(pl, "DECLARE ");
        put_span(pl, cursors[i][0], cursors[i][0] + 1);
        put(pl, " CURSOR FOR ");
        put_span(pl, cursors[i][1], cursors[i][2]);
        put(pl, ";\n");
    }
}

/* PostgreSQL's condition names: their SQLSTATEs, NULL for one not here. */
static const char *condition_code(const char *name)
{
    static const char *const codes[][2] = {
        {"unique_violation", "23505"}, {"foreign_key_violation", "23503"}, {"not_null_violation", "23502"},
        {"check_violation", "23514"}, {"exclusion_violation", "23P01"}, {"restrict_violation", "23001"},
        {"integrity_constraint_violation", "23000"}, {"division_by_zero", "22012"},
        {"numeric_value_out_of_range", "22003"}, {"invalid_text_representation", "22P02"},
        {"string_data_right_truncation", "22001"}, {"datetime_field_overflow", "22008"},
        {"invalid_datetime_format", "22007"}, {"data_exception", "22000"}, {"null_value_not_allowed", "22004"},
        {"invalid_parameter_value", "22023"}, {"raise_exception", "P0001"}, {"no_data_found", "P0002"},
        {"too_many_rows", "P0003"}, {"assert_failure", "P0004"}, {"undefined_table", "42P01"},
        {"undefined_column", "42703"}, {"undefined_function", "42883"}, {"duplicate_table", "42P07"},
        {"duplicate_object", "42710"}, {"syntax_error", "42601"}, {"insufficient_privilege", "42501"},
        {"serialization_failure", "40001"}, {"deadlock_detected", "40P01"}, {"lock_not_available", "55P03"},
        {"query_canceled", "57014"}, {"feature_not_supported", "0A000"}, {"invalid_cursor_state", "24000"},
        {"cardinality_violation", "21000"}, {"case_not_found", "20000"}, {"no_data", "02000"}};
    size_t i;
    for (i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
        if (!strcmp(codes[i][0], name)) return codes[i][1];
    return NULL;
}

/* A string token's text, without its quotes, into out (short ones only). */
static int string_text(const pl_t *pl, size_t k, char *out, size_t room)
{
    const char *t;
    size_t n, i, j;
    if (k >= pl->count || pl->tok[k].kind != P_STRING) return 0;
    t = pl->src + pl->tok[k].start;
    n = pl->tok[k].end - pl->tok[k].start;
    if (t[0] != '\'') return 0;
    for (i = 1, j = 0; i + 1 < n && j + 1 < room; i++) {
        out[j++] = t[i];
        if (t[i] == '\'') i++;
    }
    out[j] = '\0';
    return 1;
}

/* An SQLSTATE: five digits and capital letters. */
static int sqlstate_text(const char *text)
{
    size_t i;
    for (i = 0; i < 5; i++)
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'A' && text[i] <= 'Z'))) return 0;
    return !text[5];
}

static void put_signal(pl_t *pl, const char *code)
{
    put(pl, " SIGNAL SQLSTATE '");
    put(pl, code);
    put(pl, "' SET MESSAGE_TEXT = \"raise text\";");
}

/* The format string of RAISE with each % as format's %s (%% stays). */
static void put_format(pl_t *pl, size_t k)
{
    const char *t;
    size_t n, i;
    t = pl->src + pl->tok[k].start;
    n = pl->tok[k].end - pl->tok[k].start;
    for (i = 0; i < n; i++) {
        if (t[i] != '%') { put_n(pl, t + i, 1); continue; }
        if (i + 1 < n && t[i + 1] == '%') { put(pl, "%%"); i++; continue; }
        put(pl, "%s");
    }
}

/* RAISE [level] 'format' [, e ...] | condition | SQLSTATE 'xxxxx' [USING
 * option = e, ...]; */
static void raise_statement(pl_t *pl)
{
    size_t k, fmt, message, message_end, semi, args[32][2], nargs, i;
    char code[64], text[64];
    int level;
    k = ++pl->at;
    if (punct(pl, k, ';')) {
        pl->at++;
        put(pl, "RESIGNAL;");
        return;
    }
    level = 1;
    if (is(pl, k, "debug") || is(pl, k, "log") || is(pl, k, "info") || is(pl, k, "notice") || is(pl, k, "warning")) {
        level = 0;
        k++;
    } else if (is(pl, k, "exception")) k++;
    strcpy(code, "P0001");
    fmt = message = message_end = DB_NONE;
    nargs = 0;
    text[0] = '\0';
    if (pl->tok[k].kind == P_STRING) {
        fmt = k++;
        while (punct(pl, k, ',')) {
            size_t end;
            end = k + 1;
            {
                size_t depth;
                depth = 0;
                while (end < pl->count && pl->tok[end].kind != P_END) {
                    if (punct(pl, end, '(') || punct(pl, end, '[')) depth++;
                    else if (punct(pl, end, ')') || punct(pl, end, ']')) { if (depth) depth--; }
                    else if (!depth && (punct(pl, end, ',') || punct(pl, end, ';') || is(pl, end, "using"))) break;
                    end++;
                }
            }
            if (end == k + 1 || nargs == 32) { syntax(pl, end); return; }
            args[nargs][0] = k + 1;
            args[nargs++][1] = end;
            k = end;
        }
    } else if (is(pl, k, "sqlstate")) {
        if (!string_text(pl, k + 1, code, sizeof(code)) || !sqlstate_text(code)) { syntax(pl, k + 1); return; }
        strcpy(text, code);
        k += 2;
    } else if (pl->tok[k].kind == P_WORD && !is(pl, k, "using")) {
        const char *found;
        name_of(pl, k, text, sizeof(text));
        found = condition_code(text);
        if (!found) { fail(pl, k, "42704", "unrecognized exception condition"); return; }
        strcpy(code, found);
        k++;
    }
    if (is(pl, k, "using")) {
        k++;
        while (!pl->failed) {
            char option[32];
            size_t end;
            if (pl->tok[k].kind != P_WORD || !op(pl, k + 1, "=")) {
                if (!(pl->tok[k].kind == P_WORD && op(pl, k + 1, ":="))) { syntax(pl, k); return; }
            }
            name_of(pl, k, option, sizeof(option));
            end = k + 2;
            {
                size_t depth;
                depth = 0;
                while (end < pl->count && pl->tok[end].kind != P_END) {
                    if (punct(pl, end, '(') || punct(pl, end, '[')) depth++;
                    else if (punct(pl, end, ')') || punct(pl, end, ']')) { if (depth) depth--; }
                    else if (!depth && (punct(pl, end, ',') || punct(pl, end, ';'))) break;
                    end++;
                }
            }
            if (end == k + 2) { syntax(pl, end); return; }
            if (!strcmp(option, "message")) {
                message = k + 2;
                message_end = end;
            } else if (!strcmp(option, "errcode")) {
                char value[64];
                const char *found;
                if (!string_text(pl, k + 2, value, sizeof(value)) || end != k + 3) {
                    unsupported(pl, k + 2, "ERRCODE takes a string here");
                    return;
                }
                found = sqlstate_text(value) ? value : condition_code(value);
                if (!found) { fail(pl, k + 2, "42704", "unrecognized exception condition"); return; }
                strcpy(code, found);
                if (!text[0] && fmt == DB_NONE && message == DB_NONE) strcpy(text, value);
            }
            /* DETAIL, HINT and the others say nothing here. */
            k = end;
            if (!punct(pl, k, ',')) break;
            k++;
        }
    }
    semi = k;
    if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
    pl->at = semi + 1;
    if (!level) return;
    put(pl, "SET \"raise text\" = ");
    if (message != DB_NONE) {
        put(pl, "CAST((");
        put_span(pl, message, message_end);
        put(pl, ") AS TEXT)");
    } else if (fmt != DB_NONE) {
        put(pl, "format(");
        put_format(pl, fmt);
        for (i = 0; i < nargs; i++) {
            put(pl, ", COALESCE(CAST((");
            put_span(pl, args[i][0], args[i][1]);
            put(pl, ") AS TEXT), '<NULL>')");
        }
        put(pl, ")");
    } else {
        put(pl, "'");
        put(pl, text[0] ? text : code);
        put(pl, "'");
    }
    put(pl, ";");
    put_signal(pl, code);
}

/* ASSERT c [, message]; */
static void assert_statement(pl_t *pl)
{
    size_t k, comma, semi;
    k = ++pl->at;
    semi = scan_to(pl, k, NULL, NULL);
    if (!punct(pl, semi, ';') || semi == k) { syntax(pl, semi); return; }
    comma = k;
    {
        size_t depth;
        depth = 0;
        for (; comma < semi; comma++) {
            if (punct(pl, comma, '(') || punct(pl, comma, '[')) depth++;
            else if (punct(pl, comma, ')') || punct(pl, comma, ']')) { if (depth) depth--; }
            else if (!depth && punct(pl, comma, ',')) break;
        }
    }
    put(pl, "IF NOT COALESCE((");
    put_span(pl, k, comma);
    put(pl, "), FALSE) THEN SET \"raise text\" = ");
    if (comma < semi) {
        put(pl, "COALESCE(CAST((");
        put_span(pl, comma + 1, semi);
        put(pl, ") AS TEXT), 'assertion failed')");
    } else put(pl, "'assertion failed'");
    put(pl, ";");
    put_signal(pl, "P0004");
    put(pl, " END IF;");
    pl->at = semi + 1;
}

static void if_statement(pl_t *pl)
{
    size_t then;
    pl->at++;
    then = scan_to(pl, pl->at, "then", NULL);
    if (!is(pl, then, "then") || then == pl->at) { syntax(pl, then); return; }
    put(pl, "IF ");
    put_span(pl, pl->at, then);
    put(pl, " THEN\n");
    pl->at = then + 1;
    statements(pl);
    while (!pl->failed && (is(pl, pl->at, "elsif") || is(pl, pl->at, "elseif"))) {
        pl->at++;
        then = scan_to(pl, pl->at, "then", NULL);
        if (!is(pl, then, "then") || then == pl->at) { syntax(pl, then); return; }
        put(pl, "ELSEIF ");
        put_span(pl, pl->at, then);
        put(pl, " THEN\n");
        pl->at = then + 1;
        statements(pl);
    }
    if (!pl->failed && is(pl, pl->at, "else")) {
        pl->at++;
        put(pl, "ELSE\n");
        statements(pl);
    }
    expect_word(pl, "end");
    expect_word(pl, "if");
    expect_semi(pl);
    put(pl, "END IF;");
}

static void case_statement(pl_t *pl)
{
    size_t then, when;
    pl->at++;
    put(pl, "CASE");
    if (!is(pl, pl->at, "when")) {
        when = scan_to(pl, pl->at, "when", NULL);
        if (!is(pl, when, "when")) { syntax(pl, when); return; }
        put(pl, " ");
        put_span(pl, pl->at, when);
        pl->at = when;
    }
    while (!pl->failed && is(pl, pl->at, "when")) {
        pl->at++;
        then = scan_to(pl, pl->at, "then", NULL);
        if (!is(pl, then, "then") || then == pl->at) { syntax(pl, then); return; }
        put(pl, "\nWHEN ");
        put_span(pl, pl->at, then);
        put(pl, " THEN\n");
        pl->at = then + 1;
        statements(pl);
    }
    if (!pl->failed && is(pl, pl->at, "else")) {
        pl->at++;
        put(pl, "ELSE\n");
        statements(pl);
    }
    expect_word(pl, "end");
    expect_word(pl, "case");
    expect_semi(pl);
    put(pl, "END CASE;");
}

/* [<<label>>] LOOP ... END LOOP; [<<label>>] WHILE c LOOP ... END LOOP; */
static void loop_statement(pl_t *pl, const char *user)
{
    ploop_t *l;
    char label[80];
    size_t loop;
    int is_while;
    is_while = is(pl, pl->at, "while");
    make_label(pl, user, "loop", label);
    l = push_loop(pl, user, 0);
    if (!l) return;
    strcpy(l->leave, label);
    strcpy(l->again, label);
    put(pl, label);
    pl->at++;
    if (is_while) {
        loop = scan_to(pl, pl->at, "loop", NULL);
        if (!is(pl, loop, "loop") || loop == pl->at) { syntax(pl, loop); return; }
        put(pl, ": WHILE ");
        put_span(pl, pl->at, loop);
        put(pl, " DO\n");
        pl->at = loop + 1;
    } else put(pl, ": LOOP\n");
    statements(pl);
    expect_end(pl, "loop");
    put(pl, is_while ? "END WHILE " : "END LOOP ");
    put(pl, label);
    put(pl, ";");
    pl->nloops--;
}

/* FOR target, ... IN [REVERSE] a .. b [BY s] | query LOOP ... END LOOP; */
static void for_statement(pl_t *pl, const char *user)
{
    ploop_t *l;
    char label[80], again[80], stem[32];
    size_t in, k, loop, dots, by, targets[16], ntargets, i, spans[16][2], width;
    int reverse, change;
    pl->at++;
    in = scan_to(pl, pl->at, "in", NULL);
    if (!is(pl, in, "in")) { syntax(pl, in); return; }
    ntargets = 0;
    for (k = pl->at; k < in; k += 2) {
        if (!name_token(pl, k) || ntargets == 16) { syntax(pl, k); return; }
        targets[ntargets++] = k;
        if (k + 1 < in && !punct(pl, k + 1, ',')) { syntax(pl, k + 1); return; }
    }
    if (!ntargets) { syntax(pl, in); return; }
    k = in + 1;
    reverse = is(pl, k, "reverse");
    if (reverse) k++;
    loop = scan_to(pl, k, "loop", NULL);
    if (!is(pl, loop, "loop") || loop == k) { syntax(pl, loop); return; }
    for (dots = k; dots < loop && !op(pl, dots, ".."); dots++) {}
    make_label(pl, user, "for", label);
    l = push_loop(pl, user, 0);
    if (!l) return;
    if (dots < loop) {
        /* An integer loop: a block declares the variable, its last value
         * and its step, each read once. */
        if (ntargets != 1) { syntax(pl, targets[1]); return; }
        sprintf(stem, "for %u", ++pl->serial);
        sprintf(again, "\"%s again\"", stem);
        by = find_word(pl, dots + 1, loop, "by");
        if (dots == k || by == dots + 1 || by + 1 == loop) { syntax(pl, by); return; }
        strcpy(l->leave, label);
        strcpy(l->again, again);
        put(pl, label);
        put(pl, ": BEGIN\nDECLARE ");
        put_span(pl, targets[0], targets[0] + 1);
        put(pl, " INTEGER DEFAULT (");
        put_span(pl, k, dots);
        put(pl, ");\nDECLARE \"");
        put(pl, stem);
        put(pl, " to\" INTEGER DEFAULT (");
        put_span(pl, dots + 1, by);
        put(pl, ");\nDECLARE \"");
        put(pl, stem);
        put(pl, " by\" INTEGER DEFAULT (");
        if (by < loop) put_span(pl, by + 1, loop);
        else put(pl, "1");
        put(pl, ");\n");
        put(pl, again);
        put(pl, ": WHILE ");
        put_span(pl, targets[0], targets[0] + 1);
        put(pl, reverse ? " >= \"" : " <= \"");
        put(pl, stem);
        put(pl, " to\" DO\n");
        if (pl->tok[targets[0]].end - pl->tok[targets[0]].start + strlen(stem) * 2 + 40 > sizeof(l->step)) {
            unsupported(pl, targets[0], "a loop variable's name is too long");
            return;
        }
        sprintf(l->step, "SET %.*s = %.*s %c \"%s by\"; ", (int)(pl->tok[targets[0]].end - pl->tok[targets[0]].start),
                pl->src + pl->tok[targets[0]].start, (int)(pl->tok[targets[0]].end - pl->tok[targets[0]].start),
                pl->src + pl->tok[targets[0]].start, reverse ? '-' : '+', stem);
        pl->at = loop + 1;
        statements(pl);
        put(pl, l->step);
        put(pl, "\nEND WHILE ");
        put(pl, again);
        put(pl, ";\nEND ");
        put(pl, label);
        put(pl, ";");
        expect_end(pl, "loop");
        pl->nloops--;
        return;
    }
    if (reverse) { syntax(pl, in + 1); return; }
    if (is(pl, k, "execute")) { unsupported(pl, k, "FOR ... IN EXECUTE is not supported yet"); return; }
    /* A change's RETURNING rows: the change made whole first, a WITH
     * query's rows (WITH c AS (INSERT ... RETURNING ...) SELECT * FROM c). */
    change = is(pl, k, "insert") || is(pl, k, "update") || is(pl, k, "delete") || is(pl, k, "merge");
    if (!change && !is(pl, k, "select") && !is(pl, k, "with") && !is(pl, k, "values") && !punct(pl, k, '(')) {
        unsupported(pl, k, "FOR over a cursor is not supported yet");
        return;
    }
    strcpy(l->leave, label);
    strcpy(l->again, label);
    put(pl, label);
    for (i = 0; i < ntargets; i++) {
        spans[i][0] = targets[i];
        spans[i][1] = targets[i] + 1;
    }
    width = target_count(pl, spans, ntargets);
    if (ntargets == 1 && var_kind(pl, targets[0]) == 1) {
        /* A record: the loop's own row, read as r.column. */
        sprintf(stem, "for %u", ++pl->serial);
        put(pl, ": FOR ");
        put_span(pl, targets[0], targets[0] + 1);
        put(pl, " AS ");
        if (change) {
            put(pl, "WITH \"");
            put(pl, stem);
            put(pl, " change\" AS (");
        }
        put_span(pl, k, loop);
        if (change) {
            put(pl, ") SELECT * FROM \"");
            put(pl, stem);
            put(pl, " change\"");
        }
        put(pl, " DO\n");
    } else {
        sprintf(stem, "for %u", ++pl->serial);
        put(pl, ": FOR \"");
        put(pl, stem);
        put(pl, change ? " row\" AS WITH \"" : " row\" AS SELECT * FROM (");
        if (change) {
            put(pl, stem);
            put(pl, " query\" (");
        } else {
            put_span(pl, k, loop);
            put(pl, ") AS \"");
            put(pl, stem);
            put(pl, " query\" (");
        }
        for (i = 0; i < width; i++) {
            char column[48];
            sprintf(column, "%s\"%lu\"", i ? ", " : "", (unsigned long)i + 1);
            put(pl, column);
        }
        if (change) {
            put(pl, ") AS (");
            put_span(pl, k, loop);
            put(pl, ") SELECT * FROM \"");
            put(pl, stem);
            put(pl, " query\" DO\n");
        } else put(pl, ") DO\n");
        for (i = 0; i < width; i++) {
            char column[48];
            put(pl, "SET ");
            put_target(pl, spans, ntargets, i);
            put(pl, " = \"");
            put(pl, stem);
            sprintf(column, " row\".\"%lu\";\n", (unsigned long)i + 1);
            put(pl, column);
        }
    }
    pl->at = loop + 1;
    statements(pl);
    put(pl, "END FOR ");
    put(pl, label);
    put(pl, ";");
    expect_end(pl, "loop");
    pl->nloops--;
}

/* FOREACH x IN ARRAY a LOOP ... END LOOP; */
static void foreach_statement(pl_t *pl, const char *user)
{
    ploop_t *l;
    char label[80], stem[32];
    size_t target, k, loop;
    target = ++pl->at;
    if (!name_token(pl, target)) { syntax(pl, target); return; }
    k = target + 1;
    if (is(pl, k, "slice")) { unsupported(pl, k, "FOREACH ... SLICE is not supported yet"); return; }
    if (!is(pl, k, "in") || !is(pl, k + 1, "array")) { syntax(pl, k); return; }
    k += 2;
    loop = scan_to(pl, k, "loop", NULL);
    if (!is(pl, loop, "loop") || loop == k) { syntax(pl, loop); return; }
    make_label(pl, user, "foreach", label);
    sprintf(stem, "foreach %u", ++pl->serial);
    l = push_loop(pl, user, 0);
    if (!l) return;
    strcpy(l->leave, label);
    strcpy(l->again, label);
    put(pl, label);
    put(pl, ": FOR \"");
    put(pl, stem);
    put(pl, " row\" AS SELECT \"");
    put(pl, stem);
    put(pl, " u\".\"e\" FROM UNNEST(");
    put_span(pl, k, loop);
    put(pl, ") AS \"");
    put(pl, stem);
    put(pl, " u\" (\"e\") DO\nSET ");
    put_span(pl, target, target + 1);
    put(pl, " = \"");
    put(pl, stem);
    put(pl, " row\".\"e\";\n");
    pl->at = loop + 1;
    statements(pl);
    put(pl, "END FOR ");
    put(pl, label);
    put(pl, ";");
    expect_end(pl, "loop");
    pl->nloops--;
}

/* EXIT | CONTINUE [label] [WHEN c]; */
static void exit_statement(pl_t *pl)
{
    char user[64];
    size_t k, cond, semi, i;
    int again;
    again = is(pl, pl->at, "continue");
    k = pl->at + 1;
    user[0] = '\0';
    if (name_token(pl, k) && !is(pl, k, "when")) {
        name_of(pl, k, user, sizeof(user));
        k++;
    }
    cond = DB_NONE;
    if (is(pl, k, "when")) {
        cond = k + 1;
        k = scan_to(pl, cond, NULL, NULL);
        if (k == cond) { syntax(pl, k); return; }
    }
    semi = k;
    if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
    for (i = pl->nloops; i-- > 0;) {
        if (user[0] ? !strcmp(pl->loops[i].user, user) : !pl->loops[i].block) break;
    }
    if (i == DB_NONE) {
        fail(pl, pl->at, "42601",
             user[0] ? "there is no label attached to any block or loop enclosing this statement" :
             again ? "CONTINUE cannot be used outside a loop" :
             "EXIT cannot be used outside a loop, unless it has a label");
        return;
    }
    if (again && pl->loops[i].block) {
        fail(pl, pl->at, "42601", "block label cannot be used in CONTINUE");
        return;
    }
    if (cond != DB_NONE) {
        put(pl, "IF ");
        put_span(pl, cond, semi);
        put(pl, " THEN ");
    }
    if (again) {
        put(pl, pl->loops[i].step);
        put(pl, "ITERATE ");
        put(pl, pl->loops[i].again);
    } else {
        put(pl, "LEAVE ");
        put(pl, pl->loops[i].leave);
    }
    put(pl, ";");
    if (cond != DB_NONE) put(pl, " END IF;");
    pl->at = semi + 1;
}

static void return_statement(pl_t *pl)
{
    size_t k, semi;
    k = ++pl->at;
    if (is(pl, k, "next") || is(pl, k, "query")) {
        /* A row, or a query's rows, of the function's result; a variable
         * of a row type returns its fields. */
        const db_table_t *t;
        int next;
        next = is(pl, k, "next");
        if (!pl->setof) {
            fail(pl, k, "42804", next ? "cannot use RETURN NEXT in a non-SETOF function" :
                                       "cannot use RETURN QUERY in a non-SETOF function");
            return;
        }
        semi = scan_to(pl, k + 1, NULL, NULL);
        if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
        if (!next && semi == k + 1) { syntax(pl, semi); return; }
        if (!next && is(pl, k + 1, "execute")) {
            /* RETURN QUERY EXECUTE string [USING values]: a dynamic query. */
            size_t end, using;
            end = scan_to(pl, k + 2, "using", NULL);
            if (end == k + 2) { syntax(pl, end); return; }
            using = end;
            if (is(pl, using, "using")) semi = scan_to(pl, using + 1, NULL, NULL);
            else semi = end;
            if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
            put(pl, "RETURN QUERY EXECUTE IMMEDIATE ");
            put_span(pl, k + 2, end);
            if (is(pl, using, "using")) {
                put(pl, " USING ");
                put_span(pl, using + 1, semi);
            }
            put(pl, ";");
            if (pl->found) put(pl, " GET DIAGNOSTICS \"found rows\" = ROW_COUNT;");
            pl->at = semi + 1;
            return;
        }
        put(pl, next ? "RETURN NEXT " : "RETURN QUERY ");
        t = next && semi == k + 2 ? var_rowtype(pl, k + 1) : NULL;
        if (t) {
            char name[64];
            size_t i;
            name_of(pl, k + 1, name, sizeof(name));
            for (i = 0; i < table_width(t); i++) {
                if (i) put(pl, ", ");
                put_name(pl, name, table_column(t, i));
            }
        } else put_span(pl, k + 1, semi);
        put(pl, ";");
        if (!next && pl->found) put(pl, " GET DIAGNOSTICS \"found rows\" = ROW_COUNT;");
        pl->at = semi + 1;
        return;
    }
    semi = scan_to(pl, k, NULL, NULL);
    if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
    if (pl->kind == DB_PLPGSQL_TRIGGER) {
        /* NEW, OLD or NULL: which row the change goes on with. */
        if (semi != k + 1 || !(is(pl, k, "new") || is(pl, k, "old") || is(pl, k, "null"))) {
            unsupported(pl, k, "a trigger function returns NEW, OLD or NULL here");
            return;
        }
        put(pl, is(pl, k, "new") ? "SET \"tg return\" = 1; " : is(pl, k, "old") ? "SET \"tg return\" = 2; " :
                "SET \"tg return\" = 0; ");
        put(pl, "LEAVE ");
        put(pl, pl->top);
        put(pl, ";");
        pl->at = semi + 1;
        return;
    }
    if (semi == k) {
        if (pl->setof) put(pl, "RETURN;");
        else if (pl->kind == DB_PLPGSQL_FUNCTION) put(pl, "RETURN NULL;");
        else {
            put(pl, "LEAVE ");
            put(pl, pl->top);
            put(pl, ";");
        }
    } else {
        if (pl->kind != DB_PLPGSQL_FUNCTION || pl->is_void) {
            fail(pl, k, "42804", "RETURN cannot have a parameter in a procedure or a function returning void");
            return;
        }
        if (pl->setof) {
            fail(pl, k, "42804", "RETURN cannot have a parameter in function returning set; use RETURN NEXT or "
                                 "RETURN QUERY");
            return;
        }
        put(pl, "RETURN ");
        put_span(pl, k, semi);
        put(pl, ";");
    }
    pl->at = semi + 1;
}

/* PERFORM q; */
static void perform_statement(pl_t *pl)
{
    size_t k, semi;
    k = ++pl->at;
    semi = scan_to(pl, k, NULL, NULL);
    if (!punct(pl, semi, ';') || semi == k) { syntax(pl, semi); return; }
    put(pl, "SET \"perform rows\" = (SELECT COUNT(*) FROM (SELECT ");
    put_span(pl, k, semi);
    put(pl, ") AS \"perform query\");");
    if (pl->found) put(pl, " SET \"found rows\" = \"perform rows\";");
    pl->at = semi + 1;
}

/* A record takes a row alone, as PostgreSQL has it. */
static int record_alone(pl_t *pl, size_t (*targets)[2], size_t n)
{
    size_t i;
    for (i = 0; n > 1 && i < n; i++)
        if (targets[i][1] == targets[i][0] + 1 && var_kind(pl, targets[i][0]) == 1) {
            fail(pl, targets[i][0], "42601", "record variable cannot be part of multiple-item INTO list");
            return 0;
        }
    return 1;
}

/* EXECUTE string [INTO [STRICT] targets] [USING values]; as SQL/PSM's
 * EXECUTE IMMEDIATE with dsadb's INTO and USING: STRICT wants one row. */
static void execute_statement(pl_t *pl)
{
    size_t k, end, into, using, semi;
    int strict;
    k = ++pl->at;
    end = scan_to(pl, k, "into", "using");
    if (end == k) { syntax(pl, end); return; }
    into = using = semi = end;
    strict = 0;
    if (is(pl, end, "into")) {
        strict = is(pl, end + 1, "strict");
        using = scan_to(pl, end + 1, "using", NULL);
        semi = using;
    }
    if (is(pl, using, "using")) semi = scan_to(pl, using + 1, NULL, NULL);
    if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
    put(pl, "EXECUTE IMMEDIATE ");
    put_span(pl, k, end);
    if (is(pl, into, "into")) {
        size_t targets[32][2], n, after;
        after = read_targets(pl, into + 1 + strict, targets, 32, &n);
        if (pl->failed || !record_alone(pl, targets, n)) return;
        if (after != using) { syntax(pl, after); return; }
        put(pl, " INTO ");
        put_targets(pl, targets, n);
    }
    if (is(pl, using, "using")) {
        put(pl, " USING ");
        put_span(pl, using + 1, semi);
    }
    put(pl, ";");
    if (strict)
        put(pl, " GET DIAGNOSTICS \"found rows\" = ROW_COUNT; IF \"found rows\" = 0 THEN SIGNAL SQLSTATE 'P0002' "
                "SET MESSAGE_TEXT = 'query returned no rows'; ELSEIF \"found rows\" > 1 THEN SIGNAL SQLSTATE 'P0003' "
                "SET MESSAGE_TEXT = 'query returned more than one row'; END IF;");
    else if (pl->found) put(pl, " GET DIAGNOSTICS \"found rows\" = ROW_COUNT;");
    pl->at = semi + 1;
}

/* GET [CURRENT | STACKED] DIAGNOSTICS v = item, ...; */
static void get_statement(pl_t *pl)
{
    size_t k, targets[16], items[16], n, i;
    int stacked, any;
    k = pl->at + 1;
    stacked = is(pl, k, "stacked");
    if (stacked || is(pl, k, "current")) k++;
    if (!is(pl, k, "diagnostics")) { syntax(pl, k); return; }
    k++;
    n = 0;
    for (;;) {
        if (!name_token(pl, k) || !(op(pl, k + 1, "=") || op(pl, k + 1, ":=")) || pl->tok[k + 2].kind != P_WORD ||
            n == 16) {
            syntax(pl, k);
            return;
        }
        targets[n] = k;
        items[n++] = k + 2;
        k += 3;
        if (!punct(pl, k, ',')) break;
        k++;
    }
    if (!punct(pl, k, ';')) { syntax(pl, k); return; }
    any = 0;
    for (i = 0; i < n; i++) {
        int known;
        known = stacked ? is(pl, items[i], "message_text") || is(pl, items[i], "returned_sqlstate") ||
                          is(pl, items[i], "column_name") || is(pl, items[i], "constraint_name") ||
                          is(pl, items[i], "table_name") || is(pl, items[i], "schema_name")
                        : is(pl, items[i], "row_count");
        if (!stacked && !known) { unsupported(pl, items[i], "this diagnostics item is not supported yet"); return; }
        if (!known) continue;
        put(pl, any ? ", " : stacked ? "GET DIAGNOSTICS CONDITION 1 " : "GET DIAGNOSTICS ");
        put_span(pl, targets[i], targets[i] + 1);
        put(pl, " = ");
        put_span(pl, items[i], items[i] + 1);
        any = 1;
    }
    if (any) put(pl, ";");
    for (i = 0; i < n; i++) {
        /* PG_EXCEPTION_DETAIL, HINT and CONTEXT: none here. */
        if (!stacked || is(pl, items[i], "message_text") || is(pl, items[i], "returned_sqlstate") ||
            is(pl, items[i], "column_name") || is(pl, items[i], "constraint_name") || is(pl, items[i], "table_name") ||
            is(pl, items[i], "schema_name"))
            continue;
        put(pl, " SET ");
        put_span(pl, targets[i], targets[i] + 1);
        put(pl, " = NULL;");
    }
    pl->at = k + 1;
}

/* OPEN c; FETCH [NEXT] [FROM | IN] c INTO targets; CLOSE c; */
static void cursor_statement(pl_t *pl)
{
    size_t k, semi;
    k = pl->at;
    semi = scan_to(pl, k, NULL, NULL);
    if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
    if (is(pl, k, "open")) {
        if (semi != k + 2 || !name_token(pl, k + 1)) {
            unsupported(pl, k + 2, "OPEN ... FOR is not supported yet");
            return;
        }
        put(pl, "OPEN ");
        put_span(pl, k + 1, semi);
    } else if (is(pl, k, "close")) {
        put(pl, "CLOSE ");
        put_span(pl, k + 1, semi);
    } else {
        size_t into;
        k++;
        if (is(pl, k, "next")) k++;
        else if (is(pl, k, "prior") || is(pl, k, "first") || is(pl, k, "last") || is(pl, k, "absolute") ||
                 is(pl, k, "relative") || is(pl, k, "forward") || is(pl, k, "backward")) {
            unsupported(pl, k, "FETCH reads NEXT only here");
            return;
        }
        if (is(pl, k, "from") || is(pl, k, "in")) k++;
        into = find_word(pl, k, semi, "into");
        if (into != k + 1 || !name_token(pl, k)) { syntax(pl, into); return; }
        if (pl->found) put(pl, "SET \"found rows\" = 1; ");
        put(pl, "FETCH NEXT FROM ");
        put_span(pl, k, k + 1);
        put(pl, " INTO ");
        put_span(pl, into + 1, semi);
    }
    put(pl, ";");
    pl->at = semi + 1;
}

/* SELECT ... INTO [STRICT] t, ... ...: the first row, or NULLs. One
 * target takes the first column; more take the columns in order, a
 * target past them NULL and a column past them unused (routine.c), as
 * PostgreSQL's. */
static void select_into(pl_t *pl, size_t k, size_t into, size_t semi)
{
    size_t t, targets[32][2], n, after;
    int strict, record, single;
    t = into + 1;
    strict = is(pl, t, "strict");
    if (strict) t++;
    after = read_targets(pl, t, targets, 32, &n);
    if (pl->failed || !record_alone(pl, targets, n)) return;
    record = n == 1 && targets[0][1] == targets[0][0] + 1 && var_kind(pl, targets[0][0]) == 1;
    single = !record && target_count(pl, targets, n) == 1 && !strict && !pl->found;
    put(pl, single ? "SET " : "SET (");
    if (strict || pl->found) put(pl, "\"found rows\", ");
    put_targets(pl, targets, n);
    put(pl, single ? " = (SELECT \"into\".\"1\"" :
        strict || pl->found ? ") = (SELECT COUNT(*) OVER (), \"into\".*" : ") = (SELECT \"into\".*");
    put(pl, " FROM (");
    put_span(pl, k, into);
    if (after < semi) {
        put(pl, " ");
        put_span(pl, after, semi);
    }
    put(pl, single ? ") AS \"into\" (\"1\") LIMIT 1);" : ") AS \"into\" LIMIT 1);");
    if (strict || pl->found) put(pl, " SET \"found rows\" = COALESCE(\"found rows\", 0);");
    if (strict) {
        put(pl, " IF \"found rows\" = 0 THEN SET \"raise text\" = 'query returned no rows';");
        put_signal(pl, "P0002");
        put(pl, " ELSEIF \"found rows\" > 1 THEN SET \"raise text\" = 'query returned more than one row';");
        put_signal(pl, "P0003");
        put(pl, " END IF;");
    }
}

/* Any other statement, as SQL; a query's INTO; the rows a change made
 * when FOUND is read. */
static void sql_statement(pl_t *pl)
{
    size_t k, semi, into;
    int change;
    k = pl->at;
    semi = scan_to(pl, k, NULL, NULL);
    if (!punct(pl, semi, ';')) { syntax(pl, semi); return; }
    if (semi == k) { pl->at = semi + 1; return; }
    if (is(pl, k, "select") || is(pl, k, "with")) {
        for (into = k; into < semi; into++) {
            into = find_word(pl, into, semi, "into");
            if (into == semi || !(is(pl, into - 1, "insert") || is(pl, into - 1, "merge"))) break;
        }
        if (into < semi) {
            select_into(pl, k, into, semi);
            pl->at = semi + 1;
            return;
        }
        if (is(pl, k, "select")) {
            fail(pl, k, "42601", "query has no destination for result data (use PERFORM to discard it)");
            return;
        }
    }
    change = is(pl, k, "insert") || is(pl, k, "update") || is(pl, k, "delete") || is(pl, k, "merge") ||
             (is(pl, k, "with") && (find_word(pl, k, semi, "insert") < semi ||
                                    find_word(pl, k, semi, "update") < semi ||
                                    find_word(pl, k, semi, "delete") < semi));
    if (change) {
        /* RETURNING ... INTO [STRICT] targets: SQL/PSM's form, the first
         * row or NULLs; STRICT wants one (more than one fails anyway). */
        size_t returning, into, after, targets[32][2], n;
        int strict;
        returning = find_word(pl, k, semi, "returning");
        into = returning < semi ? find_word(pl, returning, semi, "into") : semi;
        if (into < semi) {
            strict = is(pl, into + 1, "strict");
            after = read_targets(pl, into + 1 + strict, targets, 32, &n);
            if (pl->failed || !record_alone(pl, targets, n)) return;
            put_span(pl, k, into + 1);
            put(pl, " ");
            put_targets(pl, targets, n);
            if (after < semi) {
                put(pl, " ");
                put_span(pl, after, semi);
            }
            put(pl, ";");
            if (strict)
                put(pl, " GET DIAGNOSTICS \"found rows\" = ROW_COUNT; IF \"found rows\" = 0 THEN SIGNAL SQLSTATE "
                        "'P0002' SET MESSAGE_TEXT = 'query returned no rows'; END IF;");
            else if (pl->found) put(pl, " GET DIAGNOSTICS \"found rows\" = ROW_COUNT;");
            pl->at = semi + 1;
            return;
        }
    }
    put_span(pl, k, semi);
    put(pl, ";");
    if (change && pl->found) put(pl, " GET DIAGNOSTICS \"found rows\" = ROW_COUNT;");
    pl->at = semi + 1;
}

/* target := e;  target = e; */
static int assignment(pl_t *pl)
{
    size_t k, semi;
    k = pl->at;
    if (!name_token(pl, k)) return 0;
    k++;
    while (punct(pl, k, '.') && name_token(pl, k + 1)) k += 2;
    if (k > pl->at + 1 && (op(pl, k, ":=") || op(pl, k, "=")) && var_kind(pl, pl->at) == 1) {
        unsupported(pl, pl->at, "assigning a field of a record is not supported yet");
        return 1;
    }
    if (punct(pl, k, '[')) {
        size_t depth;
        for (depth = 0; k < pl->count && pl->tok[k].kind != P_END; k++) {
            if (punct(pl, k, '[')) depth++;
            else if (punct(pl, k, ']') && !--depth) break;
        }
        k++;
    }
    if (!op(pl, k, ":=") && !op(pl, k, "=")) return 0;
    semi = scan_to(pl, k + 1, NULL, NULL);
    if (!punct(pl, semi, ';') || semi == k + 1) { syntax(pl, semi); return 1; }
    if (k == pl->at + 1 && var_rowtype(pl, pl->at)) {
        /* r := value, r of a composite type: the value as the type, once,
         * then each field from it. */
        const db_table_t *t;
        char name[64];
        size_t i;
        t = var_rowtype(pl, pl->at);
        name_of(pl, pl->at, name, sizeof(name));
        if (!composite_rowtype(pl, t)) {
            /* Of a table's row type: the value as it, in a query. */
            if (!table_rowtype(pl, t)) {
                unsupported(pl, pl->at, "assigning a whole row of this row type is not supported");
                return 1;
            }
            put(pl, "SET (");
            put_targets_of(pl, name, t);
            put(pl, ") = (SELECT (\"into\".\"1\").* FROM (SELECT CAST((");
            put_span(pl, k + 1, semi);
            put(pl, ") AS ");
            put_key(pl, t->name);
            put(pl, ")) AS \"into\" (\"1\"));");
            pl->at = semi + 1;
            return 1;
        }
        put(pl, "SET ");
        put_name(pl, name, "");
        put(pl, " = (");
        put_span(pl, k + 1, semi);
        put(pl, "); SET (");
        put_targets_of(pl, name, t);
        put(pl, ") = (");
        for (i = 0; i < table_width(t); i++) {
            if (i) put(pl, ", ");
            put(pl, "(");
            put_name(pl, name, "");
            put(pl, ").");
            put_quoted(pl, table_column(t, i), strlen(table_column(t, i)));
        }
        put(pl, ");");
        pl->at = semi + 1;
        return 1;
    }
    put(pl, "SET ");
    put_span(pl, pl->at, k);
    put(pl, " = ");
    put_span(pl, k + 1, semi);
    put(pl, ";");
    pl->at = semi + 1;
    return 1;
}

static void block(pl_t *pl, const char *user, int top);

static void statement(pl_t *pl)
{
    size_t k;
    char user[64];
    k = pl->at;
    user[0] = '\0';
    if (op(pl, k, "<<") && name_token(pl, k + 1) && op(pl, k + 2, ">>")) {
        name_of(pl, k + 1, user, sizeof(user));
        pl->at = k += 3;
        if (!is(pl, k, "declare") && !is(pl, k, "begin") && !is(pl, k, "loop") && !is(pl, k, "while") &&
            !is(pl, k, "for") && !is(pl, k, "foreach")) {
            syntax(pl, k);
            return;
        }
    }
    if (is(pl, k, "declare") || is(pl, k, "begin")) block(pl, user, 0);
    else if (is(pl, k, "if")) if_statement(pl);
    else if (is(pl, k, "case")) case_statement(pl);
    else if (is(pl, k, "loop") || is(pl, k, "while")) loop_statement(pl, user);
    else if (is(pl, k, "for")) for_statement(pl, user);
    else if (is(pl, k, "foreach")) foreach_statement(pl, user);
    else if (is(pl, k, "exit") || is(pl, k, "continue")) exit_statement(pl);
    else if (is(pl, k, "return")) return_statement(pl);
    else if (is(pl, k, "raise")) raise_statement(pl);
    else if (is(pl, k, "assert")) assert_statement(pl);
    else if (is(pl, k, "perform")) perform_statement(pl);
    else if (is(pl, k, "execute")) execute_statement(pl);
    else if (is(pl, k, "get") && (is(pl, k + 1, "diagnostics") || is(pl, k + 1, "current") || is(pl, k + 1, "stacked")))
        get_statement(pl);
    else if (is(pl, k, "null") && punct(pl, k + 1, ';')) pl->at += 2;
    else if (is(pl, k, "open") || is(pl, k, "fetch") || is(pl, k, "close")) cursor_statement(pl);
    else if (is(pl, k, "move")) unsupported(pl, k, "MOVE is not supported yet");
    else if (!assignment(pl)) sql_statement(pl);
}

/* EXCEPTION WHEN c [OR c ...] THEN ...: an EXIT HANDLER each, reading
 * SQLERRM and SQLSTATE first. */
static void handlers(pl_t *pl)
{
    /* The block's own: a handler's declarations would clear the area. */
    put(pl, "DECLARE \"sqlerrm\" TEXT;\nDECLARE \"sqlstate\" TEXT;\n");
    while (!pl->failed && is(pl, pl->at, "when")) {
        pl->at++;
        put(pl, "DECLARE EXIT HANDLER FOR ");
        for (;;) {
            size_t k;
            k = pl->at;
            if (is(pl, k, "others")) {
                put(pl, "SQLEXCEPTION");
                pl->at++;
            } else if (is(pl, k, "sqlstate")) {
                char code[64];
                if (!string_text(pl, k + 1, code, sizeof(code)) || !sqlstate_text(code)) { syntax(pl, k + 1); return; }
                put(pl, "SQLSTATE '");
                put(pl, code);
                put(pl, "'");
                pl->at += 2;
            } else if (pl->tok[k].kind == P_WORD) {
                char name[64];
                const char *code;
                name_of(pl, k, name, sizeof(name));
                code = condition_code(name);
                if (!code) { fail(pl, k, "42704", "unrecognized exception condition"); return; }
                put(pl, "SQLSTATE '");
                put(pl, code);
                put(pl, "'");
                pl->at++;
            } else { syntax(pl, k); return; }
            if (!is(pl, pl->at, "or")) break;
            pl->at++;
            put(pl, ", ");
        }
        expect_word(pl, "then");
        put(pl, "\nBEGIN\nGET DIAGNOSTICS CONDITION 1 \"sqlerrm\" = MESSAGE_TEXT, \"sqlstate\" = RETURNED_SQLSTATE;\n");
        pl->handler++;
        statements(pl);
        pl->handler--;
        put(pl, "END;\n");
    }
}

/* Swap the text at [a, b) with [b, end): handlers before statements. */
static void rotate(pl_t *pl, size_t a, size_t b)
{
    char *copy;
    size_t first;
    if (pl->nomem || b <= a || b >= pl->used) return;
    first = b - a;
    copy = (char *)db_alloc(pl->db, first);
    if (!copy) { pl->nomem = 1; return; }
    memcpy(copy, pl->out + a, first);
    memmove(pl->out + a, pl->out + b, pl->used - b);
    memcpy(pl->out + pl->used - first, copy, first);
    db_free(pl->db, copy);
}

/* [DECLARE ...] BEGIN ... [EXCEPTION ...] END [label]; */
static void block(pl_t *pl, const char *user, int top)
{
    char label[80];
    size_t statements_at, handlers_at, vars;
    ploop_t *l;
    label[0] = '\0';
    if (user[0] || (top && pl->kind != DB_PLPGSQL_FUNCTION)) make_label(pl, top && !user[0] ? "body" : user, "", label);
    if (top) strcpy(pl->top, label);
    if (label[0]) {
        put(pl, label);
        put(pl, ": ");
    }
    put(pl, top && pl->kind == DB_PLPGSQL_DO ? "BEGIN NOT ATOMIC\n" : "BEGIN\n");
    vars = pl->nvars;
    if (top) {
        if (pl->found) put(pl, "DECLARE \"found rows\" INTEGER DEFAULT 0;\n");
        if (pl->raises) put(pl, "DECLARE \"raise text\" TEXT;\n");
        if (pl->performs) put(pl, "DECLARE \"perform rows\" INTEGER;\n");
    }
    l = NULL;
    if (user[0]) {
        l = push_loop(pl, user, 1);
        if (!l) return;
        strcpy(l->leave, label);
    }
    if (is(pl, pl->at, "declare")) {
        pl->at++;
        declarations(pl);
    }
    if (top && pl->fetch && pl->found) put(pl, "DECLARE CONTINUE HANDLER FOR NOT FOUND SET \"found rows\" = 0;\n");
    expect_word(pl, "begin");
    statements_at = pl->used;
    statements(pl);
    if (!pl->failed && is(pl, pl->at, "exception")) {
        pl->at++;
        handlers_at = pl->used;
        handlers(pl);
        rotate(pl, statements_at, handlers_at);
    }
    if (top && pl->is_void) put(pl, "RETURN NULL;\n");
    expect_word(pl, "end");
    if (!pl->failed && name_token(pl, pl->at) && !punct(pl, pl->at, ';')) pl->at++;
    if (top) {
        if (punct(pl, pl->at, ';')) pl->at++;
        if (!pl->failed && pl->tok[pl->at].kind != P_END) syntax(pl, pl->at);
    } else expect_semi(pl);
    put(pl, "END");
    if (label[0]) {
        put(pl, " ");
        put(pl, label);
    }
    if (!top) put(pl, ";");
    if (l) pl->nloops--;
    pl->nvars = vars;
}

/* Records SELECT * INTO and RETURNING * INTO fill with one table's rows
 * take its row type (declarations); two tables bind none. */
static void bind_record(pl_t *pl, size_t name, const db_table_t *t)
{
    char rname[64];
    size_t b;
    if (!t) return;
    name_of(pl, name, rname, sizeof(rname));
    for (b = 0; b < pl->nbound && strcmp(pl->bound[b], rname); b++) {}
    if (b < pl->nbound) {
        if (pl->bound_table[b] != t) pl->bound_table[b] = NULL;
        return;
    }
    if (pl->nbound == sizeof(pl->bound) / sizeof(pl->bound[0])) return;
    strcpy(pl->bound[pl->nbound], rname);
    pl->bound_table[pl->nbound++] = t;
}

static void bind_records(pl_t *pl)
{
    const db_table_t *t;
    size_t k, name, end, start;
    for (k = 1; k + 3 < pl->count; k++) {
        if (!op(pl, k, "*") || !is(pl, k + 1, "into")) continue;
        name = k + 2 + is(pl, k + 2, "strict");
        if (!name_token(pl, name) || punct(pl, name + 1, '.') || punct(pl, name + 1, ',')) continue;
        if (is(pl, k - 1, "select") && is(pl, name + 1, "from")) {
            /* SELECT * INTO r FROM t [[AS] alias] {WHERE | ORDER | LIMIT | OFFSET | FOR | ;} */
            t = find_table(pl, name + 2, &end);
            if (is(pl, end, "as")) end++;
            if (name_token(pl, end) && !is(pl, end, "where") && !is(pl, end, "order") && !is(pl, end, "limit") &&
                !is(pl, end, "offset") && !is(pl, end, "for"))
                end++;
            if (punct(pl, end, ';') || is(pl, end, "where") || is(pl, end, "order") || is(pl, end, "limit") ||
                is(pl, end, "offset") || is(pl, end, "for"))
                bind_record(pl, name, t);
        } else if (is(pl, k - 1, "returning")) {
            /* INSERT INTO t ..., UPDATE t ..., DELETE FROM t ... RETURNING * INTO r */
            for (start = k - 1; start > 0 && !punct(pl, start - 1, ';') && !is(pl, start - 1, "begin") &&
                 !is(pl, start - 1, "then") && !is(pl, start - 1, "else") && !is(pl, start - 1, "loop");
                 start--) {}
            t = NULL;
            if (is(pl, start, "insert") && is(pl, start + 1, "into")) t = find_table(pl, start + 2, &end);
            else if (is(pl, start, "update")) t = find_table(pl, start + 1, &end);
            else if (is(pl, start, "delete") && is(pl, start + 1, "from")) t = find_table(pl, start + 2, &end);
            bind_record(pl, name, t);
        }
    }
}

static db_status_t translate(db_t *db, const char *body, size_t size, const char *const *params, size_t count,
                             db_plpgsql_trigger_t *trigger, int kind, char **out)
{
    pl_t *pl;
    size_t k;
    char user[64];
    db_status_t status;
    *out = NULL;
    pl = (pl_t *)db_calloc(db, 1, sizeof(*pl));
    if (!pl) return db_alloc_error(db);
    pl->db = db;
    pl->src = body;
    pl->size = size;
    pl->params = params;
    pl->nparams = count;
    pl->trigger = trigger;
    pl->kind = kind & 3;
    pl->is_void = (kind & DB_PLPGSQL_VOID) != 0;
    pl->setof = (kind & DB_PLPGSQL_SETOF) != 0;
    if (tokenize(pl)) {
        for (k = 0; k < pl->count; k++) {
            int dotted;
            dotted = k && punct(pl, k - 1, '.');
            if (is(pl, k, "found") && !dotted) pl->found = 1;
            if (is(pl, k, "strict") && k && is(pl, k - 1, "into")) pl->found = 1;
            if (is(pl, k, "raise") || is(pl, k, "assert") || (is(pl, k, "strict") && k && is(pl, k - 1, "into")))
                pl->raises = 1;
            if (is(pl, k, "perform")) pl->performs = 1;
            if (is(pl, k, "fetch")) pl->fetch = 1;
        }
        bind_records(pl);
        user[0] = '\0';
        k = 0;
        if (op(pl, 0, "<<") && name_token(pl, 1) && op(pl, 2, ">>")) {
            name_of(pl, 1, user, sizeof(user));
            pl->at = k = 3;
        }
        if (!is(pl, k, "declare") && !is(pl, k, "begin")) syntax(pl, k);
        else block(pl, user, 1);
    }
    if (pl->nomem) status = db_alloc_error(db);
    else if (pl->failed)
        status = db_fail_state(db, pl->state, !strcmp(pl->state, "0A000") ? DB_UNSUPPORTED :
                               pl->state[0] == '4' && pl->state[1] == '2' ? DB_SYNTAX : DB_ERROR, pl->where, pl->why);
    else {
        status = DB_OK;
        *out = pl->out;
        pl->out = NULL;
    }
    db_free(db, pl->out);
    db_free(db, pl->tok);
    db_free(db, pl);
    return status;
}

db_status_t db_plpgsql_translate(db_t *db, const char *body, size_t size, const char *const *params, size_t count,
                                 int kind, char **out)
{
    return translate(db, body, size, params, count, NULL, kind, out);
}

db_status_t db_plpgsql_trigger(db_t *db, const char *body, size_t size, db_plpgsql_trigger_t *trigger, char **out)
{
    memset(trigger->used, 0, sizeof(trigger->used));
    return translate(db, body, size, NULL, 0, trigger, DB_PLPGSQL_TRIGGER, out);
}

/* The comment that keeps a trigger function's source: each \ is \\ and
 * each * is \+, so that no star in it can end or open a comment. */
char *db_plpgsql_mark(db_t *db, const char *source)
{
    size_t n, i, k, head;
    char *out;
    head = strlen(DB_PLPGSQL_MARK);
    for (n = i = 0; source[i]; i++) n += source[i] == '*' || source[i] == '\\' ? 2 : 1;
    out = (char *)db_alloc(db, head + n + 4);
    if (!out) return NULL;
    memcpy(out, DB_PLPGSQL_MARK, head);
    for (i = 0, k = head; source[i]; i++) {
        if (source[i] == '*') {
            out[k++] = '\\';
            out[k++] = '+';
        } else {
            if (source[i] == '\\') out[k++] = '\\';
            out[k++] = source[i];
        }
    }
    memcpy(out + k, " */", 4);
    return out;
}

int db_plpgsql_source(db_t *db, const char *text, char **out)
{
    const char *at, *end;
    char *copy;
    size_t k;
    *out = NULL;
    at = strstr(text, DB_PLPGSQL_MARK);
    if (!at) return 0;
    at += strlen(DB_PLPGSQL_MARK);
    end = strstr(at, "*/");
    if (!end) return 0;
    if (end > at && end[-1] == ' ') end--;
    copy = (char *)db_alloc(db, (size_t)(end - at) + 1);
    if (!copy) return -1;
    for (k = 0; at < end; at++) {
        if (*at == '\\' && at + 1 < end) {
            at++;
            copy[k++] = *at == '+' ? '*' : *at;
        } else copy[k++] = *at;
    }
    copy[k] = '\0';
    *out = copy;
    return 1;
}
