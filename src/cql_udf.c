/* CQL's user-defined functions: the Java of a function's body made into
 * an SQL/PSM block (an SQL function holds it, see cql.c), and the
 * functions and aggregates CQL made, read back from the SQL functions
 * that hold them.
 *
 * The Java is the part UDFs use: statements (blocks, if, while, do, for
 * and for-each, break, continue, return, throw, local variables,
 * assignments and their compound forms, ++ and --), expressions (Java's
 * operators and literals, casts, the ternary), the methods of String, the
 * boxed numbers, BigDecimal, BigInteger, List, Set, Map, Map.Entry,
 * TupleValue and UDTValue, Math's and the boxed types' static methods,
 * and udfContext's factories. Java's types become SQL's: an int's
 * division goes toward zero and a String + a number concatenates, as in
 * Java; where Java's int would wrap around, SQL stops with an error.
 *
 * What the translation does not know is refused when the function is
 * made, as Cassandra refuses Java that does not compile:
 * "Java source compilation failed:\nLine 2: ...". */
#include "internal.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

enum { J_END, J_NAME, J_NUMBER, J_STRING, J_CHAR, J_OP };

typedef struct {
    int kind, line;
    size_t at, len;
} jtok_t;

/* A Java value's type: its kind ('i' an int, short or byte; 'l' a long;
 * 'f' a float; 'd' a double; 'D' a BigDecimal; 'I' a BigInteger; 'z' a
 * boolean; 's' a String; 'u' a UUID; 't' a Date; 'a' a LocalDate; 'h' a
 * time; 'b' a ByteBuffer; 'r' a Duration; 'L' a List; 'S' a Set; 'M' a
 * Map; 'E' a Map.Entry; 'T' a TupleValue; 'U' a UDTValue; 'n' null; 'x'
 * nothing) and its CQL type. */
typedef struct {
    char kind;
    char cql[DB_CQL_TYPE_SIZE];
} jtype_t;

typedef struct {
    char name[64];                 /* Java's name */
    char sql[72];                  /* the SQL variable's, quoted */
    jtype_t type;
    size_t scope;
    int loop;                      /* 1 a for-each's (the loop's own, not assigned), 2 a parameter */
    int gone;                      /* out of scope: its name taken, its SQL name kept */
} jvar_t;

typedef struct {
    int label;
    char *update;                  /* a for's update, run before ITERATE */
    int broken, continued;         /* a break or continue of it was seen */
} jloop_t;

typedef struct {
    db_sql_text_t sql;
    jtype_t type;
    int mutates;                   /* the variable its value is of, +1; 0 for none */
    int mutated;                   /* a setter, add or put made it: the variable's new value */
} jexpr_t;

typedef struct {
    db_t *db;
    const char *src;
    size_t n;
    jtok_t *tok;
    size_t count, at;
    db_sql_text_t decl, out;
    jvar_t *vars;
    size_t nvars, room, scope;
    jtype_t returns;
    db_cql_describe_t describe;
    void *user;
    jloop_t loops[32];
    size_t depth;
    int labels, hidden;
    int completes;                 /* the statement just read can complete normally (Java's 14.22) */
    int failed;
    char *message;
    size_t message_room;
    const char *display;           /* ks.name[types], as a failure names the function */
} jt_t;

/* ---- tokens ------------------------------------------------------------------ */

static int jfail(jt_t *t, const char *what)
{
    if (!t->failed) {
        char text[300];
        int line;
        line = t->at < t->count ? t->tok[t->at].line : t->count ? t->tok[t->count - 1].line : 1;
        sprintf(text, "Java source compilation failed:\nLine %d: %.240s", line, what);
        if (t->message_room) {
            strncpy(t->message, text, t->message_room - 1);
            t->message[t->message_room - 1] = '\0';
        }
    }
    t->failed = 1;
    return 0;
}

static int jlex(jt_t *t)
{
    size_t i, room;
    int line;
    room = 64;
    t->tok = (jtok_t *)db_alloc(t->db, room * sizeof(jtok_t));
    if (!t->tok) return 0;
    t->count = 0;
    line = 1;
    i = 0;
    for (;;) {
        jtok_t k;
        unsigned char ch;
        while (i < t->n) {
            if (t->src[i] == '\n') line++;
            if (isspace((unsigned char)t->src[i])) i++;
            else if (t->src[i] == '/' && i + 1 < t->n && t->src[i + 1] == '/') {
                while (i < t->n && t->src[i] != '\n') i++;
            } else if (t->src[i] == '/' && i + 1 < t->n && t->src[i + 1] == '*') {
                i += 2;
                while (i + 1 < t->n && !(t->src[i] == '*' && t->src[i + 1] == '/')) {
                    if (t->src[i] == '\n') line++;
                    i++;
                }
                i = i + 1 < t->n ? i + 2 : t->n;
            } else break;
        }
        if (t->count + 1 >= room) {
            jtok_t *grown;
            grown = (jtok_t *)db_alloc(t->db, room * 2 * sizeof(jtok_t));
            if (!grown) return 0;
            memcpy(grown, t->tok, t->count * sizeof(jtok_t));
            db_free(t->db, t->tok);
            t->tok = grown;
            room *= 2;
        }
        k.at = i;
        k.line = line;
        if (i >= t->n) {
            k.kind = J_END;
            k.len = 0;
            t->tok[t->count++] = k;
            return 1;
        }
        ch = (unsigned char)t->src[i];
        if (isalpha(ch) || ch == '_' || ch == '$' || ch >= 0x80) {
            k.kind = J_NAME;
            while (i < t->n && (isalnum((unsigned char)t->src[i]) || t->src[i] == '_' || t->src[i] == '$' ||
                                (unsigned char)t->src[i] >= 0x80)) i++;
        } else if (isdigit(ch) || (ch == '.' && i + 1 < t->n && isdigit((unsigned char)t->src[i + 1]))) {
            k.kind = J_NUMBER;
            if (ch == '0' && i + 1 < t->n && (t->src[i + 1] == 'x' || t->src[i + 1] == 'X')) {
                i += 2;
                while (i < t->n && (isxdigit((unsigned char)t->src[i]) || t->src[i] == '_')) i++;
            } else {
                while (i < t->n && (isdigit((unsigned char)t->src[i]) || t->src[i] == '.' || t->src[i] == '_')) i++;
                if (i < t->n && (t->src[i] == 'e' || t->src[i] == 'E')) {
                    i++;
                    if (i < t->n && (t->src[i] == '+' || t->src[i] == '-')) i++;
                    while (i < t->n && isdigit((unsigned char)t->src[i])) i++;
                }
            }
            if (i < t->n && strchr("lLfFdD", t->src[i])) i++;
        } else if (ch == '"' || ch == '\'') {
            k.kind = ch == '"' ? J_STRING : J_CHAR;
            for (i++; i < t->n && t->src[i] != (char)ch; i++)
                if (t->src[i] == '\\') i++;
                else if (t->src[i] == '\n') {
                    t->at = t->count;
                    return jfail(t, "unclosed string literal");
                }
            if (i >= t->n) {
                t->at = t->count;
                return jfail(t, "unclosed string literal");
            }
            i++;
        } else {
            static const char *const ops[] = {
                "==", "!=", "<=", ">=", "&&", "||", "++", "--", "+=", "-=", "*=", "/=", "%=", "->", "::"
            };
            size_t o;
            k.kind = J_OP;
            for (o = 0; o < sizeof(ops) / sizeof(ops[0]); o++)
                if (i + 1 < t->n && t->src[i] == ops[o][0] && t->src[i + 1] == ops[o][1]) break;
            i += o < sizeof(ops) / sizeof(ops[0]) ? 2 : 1;
        }
        k.len = i - k.at;
        t->tok[t->count++] = k;
    }
}

static const jtok_t *jcur(const jt_t *t)
{
    return &t->tok[t->at < t->count ? t->at : t->count - 1];
}

static int jis(const jt_t *t, size_t at, const char *text)
{
    const jtok_t *k;
    if (at >= t->count) return 0;
    k = &t->tok[at];
    return k->kind != J_END && k->kind != J_STRING && k->kind != J_CHAR && k->len == strlen(text) &&
           !memcmp(t->src + k->at, text, k->len);
}

static int jpeek(const jt_t *t, const char *text)
{
    return jis(t, t->at, text);
}

static int jtake(jt_t *t, const char *text)
{
    if (!jpeek(t, text)) return 0;
    t->at++;
    return 1;
}

static int jexpect(jt_t *t, const char *text)
{
    char what[80];
    if (jtake(t, text)) return 1;
    sprintf(what, "'%s' expected", text);
    return jfail(t, what);
}

static int jname(jt_t *t, char *out)
{
    const jtok_t *k;
    k = jcur(t);
    if (k->kind != J_NAME || k->len >= 64) return jfail(t, "<identifier> expected");
    memcpy(out, t->src + k->at, k->len);
    out[k->len] = '\0';
    t->at++;
    return 1;
}

/* ---- types --------------------------------------------------------------------- */

/* The SQL type of a CQL type, its kind as Java sees it; describe is
 * cql.c's (tuples and user types spelled out in full). */
static char cql_kind(jt_t *t, const char *cql, char *sql, char *full)
{
    char kind;
    kind = (char)t->describe(t->user, cql, sql, full);
    return kind;
}

static int jtype_of(jt_t *t, const char *cql, jtype_t *out)
{
    char sql[DB_CQL_TYPE_SIZE], full[DB_CQL_TYPE_SIZE * 2];
    out->kind = cql_kind(t, cql, sql, full);
    if (strlen(cql) >= sizeof(out->cql)) return 0;
    strcpy(out->cql, cql);
    return out->kind != 0;
}

static void jtype_set(jtype_t *out, char kind, const char *cql)
{
    out->kind = kind;
    if (cql && strlen(cql) < sizeof(out->cql)) strcpy(out->cql, cql);
    else out->cql[0] = '\0';
}

static const char *kind_cql(char kind)
{
    switch (kind) {
    case 'i': return "int";
    case 'l': return "bigint";
    case 'f': return "float";
    case 'd': return "double";
    case 'D': return "decimal";
    case 'I': return "varint";
    case 'z': return "boolean";
    case 's': return "text";
    case 'u': return "uuid";
    case 't': return "timestamp";
    case 'a': return "date";
    case 'h': return "time";
    case 'b': return "blob";
    case 'r': return "duration";
    default: return NULL;
    }
}

/* The SQL type of a Java type (for a DECLARE and a CAST). */
static int jsql(jt_t *t, const jtype_t *type, char *out)
{
    char full[DB_CQL_TYPE_SIZE * 2];
    switch (type->kind) {
    case 'i': strcpy(out, !strcmp(type->cql, "smallint") || !strcmp(type->cql, "tinyint") ? "SMALLINT" : "INTEGER");
        return 1;
    case 'l': strcpy(out, "BIGINT"); return 1;
    case 'f': strcpy(out, "REAL"); return 1;
    case 'd': strcpy(out, "DOUBLE PRECISION"); return 1;
    case 'D': strcpy(out, "DECIMAL(38, 18)"); return 1;
    case 'I': strcpy(out, "DECIMAL(38, 0)"); return 1;
    case 'z': strcpy(out, "BOOLEAN"); return 1;
    case 's': strcpy(out, "TEXT"); return 1;
    case 'u': strcpy(out, "VARCHAR(36)"); return 1;
    case 't': strcpy(out, "TIMESTAMP(3) WITH TIME ZONE"); return 1;
    case 'a': strcpy(out, "DATE"); return 1;
    case 'h': strcpy(out, "TIME(6)"); return 1;
    case 'b': strcpy(out, "BLOB"); return 1;
    case 'r': strcpy(out, "TEXT"); return 1;
    case 'M': case 'T': case 'U': strcpy(out, "TEXT"); return 1;
    case 'L': case 'S':
        if (type->cql[0] && cql_kind(t, type->cql, out, full)) return 1;
        return jfail(t, "a collection of an unknown element type: give its type arguments");
    default:
        return jfail(t, "a value of no type SQL has");
    }
}

/* Java's name of a type, read at the cursor: a primitive, a boxed type,
 * String, a collection with its type arguments, TupleValue, UDTValue and
 * the rest; 0 (the cursor kept) when none is there. A collection's CQL
 * type is made of its arguments'. */
static int jtype_read(jt_t *t, jtype_t *out)
{
    static const struct {
        const char *java;
        char kind;
        const char *cql;
    } names[] = {
        {"int", 'i', "int"}, {"Integer", 'i', "int"}, {"short", 'i', "smallint"}, {"Short", 'i', "smallint"},
        {"byte", 'i', "tinyint"}, {"Byte", 'i', "tinyint"}, {"long", 'l', "bigint"}, {"Long", 'l', "bigint"},
        {"float", 'f', "float"}, {"Float", 'f', "float"}, {"double", 'd', "double"}, {"Double", 'd', "double"},
        {"boolean", 'z', "boolean"}, {"Boolean", 'z', "boolean"}, {"char", 's', "text"},
        {"Character", 's', "text"}, {"String", 's', "text"}, {"CharSequence", 's', "text"},
        {"BigDecimal", 'D', "decimal"}, {"BigInteger", 'I', "varint"}, {"UUID", 'u', "uuid"},
        {"Date", 't', "timestamp"}, {"Instant", 't', "timestamp"}, {"LocalDate", 'a', "date"},
        {"ByteBuffer", 'b', "blob"}, {"Duration", 'r', "duration"}, {"InetAddress", 's', "inet"},
        {"TupleValue", 'T', ""}, {"UDTValue", 'U', ""}, {"var", 'x', ""}
    };
    size_t mark, i;
    char name[64];
    mark = t->at;
    if (jcur(t)->kind != J_NAME) return 0;
    /* java.util.List, java.math.BigDecimal, com.datastax...: the last part. */
    for (;;) {
        if (!jname(t, name)) {
            t->failed = 0;
            t->at = mark;
            return 0;
        }
        if (!(jpeek(t, ".") && t->at + 1 < t->count && t->tok[t->at + 1].kind == J_NAME &&
              islower((unsigned char)name[0]) && strcmp(name, "udfContext")))
            break;
        t->at++;
    }
    if (!strcmp(name, "Map") && jpeek(t, ".") && jis(t, t->at + 1, "Entry")) {
        t->at += 2;
        strcpy(name, "Map.Entry");
    }
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(names[i].java, name)) {
            jtype_set(out, names[i].kind, names[i].cql);
            return 1;
        }
    if (!strcmp(name, "List") || !strcmp(name, "ArrayList") || !strcmp(name, "LinkedList") ||
        !strcmp(name, "Collection") || !strcmp(name, "Iterable") || !strcmp(name, "Set") ||
        !strcmp(name, "HashSet") || !strcmp(name, "TreeSet") || !strcmp(name, "LinkedHashSet") ||
        !strcmp(name, "SortedSet") || !strcmp(name, "Map") || !strcmp(name, "HashMap") ||
        !strcmp(name, "TreeMap") || !strcmp(name, "LinkedHashMap") || !strcmp(name, "SortedMap") ||
        !strcmp(name, "Map.Entry")) {
        char kind;
        jtype_t args[2];
        size_t n;
        kind = name[0] == 'M' ? (name[3] == '.' ? 'E' : 'M') : strstr(name, "Map") ? 'M' :
               strstr(name, "Set") ? 'S' : 'L';
        n = 0;
        if (jtake(t, "<")) {
            if (!jpeek(t, ">")) {
                for (;;) {
                    if (n == 2 || !jtype_read(t, &args[n])) {
                        if (!t->failed) jfail(t, "a type argument expected");
                        return 0;
                    }
                    n++;
                    if (!jtake(t, ",")) break;
                }
            }
            if (!jexpect(t, ">")) return 0;
        }
        out->kind = kind;
        out->cql[0] = '\0';
        /* Scalars' types are short: the elements of collections here. */
        if ((kind == 'L' || kind == 'S') && n == 1 && kind_cql(args[0].kind))
            sprintf(out->cql, "%s<%.20s>", kind == 'L' ? "list" : "set", args[0].cql);
        else if ((kind == 'M' || kind == 'E') && n == 2 && kind_cql(args[0].kind) && kind_cql(args[1].kind))
            sprintf(out->cql, "map<%.20s, %.20s>", args[0].cql, args[1].cql);
        return 1;
    }
    t->at = mark;
    return 0;
}

/* ---- variables -------------------------------------------------------------------- */

static jvar_t *jfind(jt_t *t, const char *name)
{
    size_t i;
    for (i = t->nvars; i-- > 0;)
        if (!t->vars[i].gone && !strcmp(t->vars[i].name, name)) return &t->vars[i];
    return NULL;
}

/* The variables of scopes deeper than t's: gone. */
static void scope_end(jt_t *t)
{
    size_t i;
    for (i = 0; i < t->nvars; i++)
        if (t->vars[i].scope > t->scope) t->vars[i].gone = 1;
}

static void put_quoted(db_sql_text_t *b, const char *name)
{
    db_sql_quoted(b, name, '"');
}

/* A variable: its DECLARE among the block's first, an SQL name of its own
 * when another one had the name. */
static jvar_t *jdeclare(jt_t *t, const char *name, const jtype_t *type, int loop)
{
    jvar_t *v;
    char sql[DB_CQL_TYPE_SIZE];
    size_t i, uses;
    if (jfind(t, name) && jfind(t, name)->scope >= 1 && jfind(t, name)->scope <= t->scope && !loop) {
        char what[120];
        sprintf(what, "variable %.60s is already defined", name);
        jfail(t, what);
        return NULL;
    }
    if (type->kind != 'E' && !jsql(t, type, sql)) return NULL;
    if (t->nvars == t->room) {
        jvar_t *grown;
        size_t room;
        room = t->room ? t->room * 2 : 16;
        grown = (jvar_t *)db_alloc(t->db, room * sizeof(jvar_t));
        if (!grown) {
            t->failed = 1;
            return NULL;
        }
        if (t->nvars) memcpy(grown, t->vars, t->nvars * sizeof(jvar_t));
        db_free(t->db, t->vars);
        t->vars = grown;
        t->room = room;
    }
    v = &t->vars[t->nvars++];
    strcpy(v->name, name);
    v->type = *type;
    v->scope = t->scope;
    v->loop = loop;
    v->gone = 0;
    for (uses = 0, i = 0; i + 1 < t->nvars; i++)
        if (!strcmp(t->vars[i].name, name)) uses++;
    if (uses) sprintf(v->sql, "\"%.50s#%lu\"", name, (unsigned long)uses + 1);
    else {
        db_sql_text_t q;
        memset(&q, 0, sizeof(q));
        q.db = t->db;
        put_quoted(&q, name);
        if (q.failed || q.size >= sizeof(v->sql)) {
            db_free(t->db, q.data);
            jfail(t, "a name too long");
            return NULL;
        }
        memcpy(v->sql, q.data, q.size);
        v->sql[q.size] = '\0';
        db_free(t->db, q.data);
    }
    if (!loop && type->kind != 'E') {
        db_sql_put(&t->decl, "DECLARE ");
        db_sql_put(&t->decl, v->sql);
        db_sql_put(&t->decl, " ");
        db_sql_put(&t->decl, sql);
        db_sql_put(&t->decl, "; ");
    }
    return v;
}

/* ---- expressions ----------------------------------------------------------------- */

static void jexpr_init(jt_t *t, jexpr_t *e)
{
    memset(e, 0, sizeof(*e));
    e->sql.db = t->db;
    e->type.kind = 'x';
}

static void jexpr_free(jexpr_t *e)
{
    db_free(e->sql.db, e->sql.data);
    e->sql.data = NULL;
    e->sql.size = e->sql.capacity = 0;
}

static const char *jtext(const jexpr_t *e)
{
    return e->sql.data ? e->sql.data : "";
}

static int numeric_kind(char k)
{
    return k == 'i' || k == 'l' || k == 'f' || k == 'd' || k == 'D' || k == 'I';
}

static int integral_kind(char k)
{
    return k == 'i' || k == 'l' || k == 'I';
}

/* The wider of two numbers' kinds, as Java promotes them (BigDecimal and
 * BigInteger above all). */
static char promote(char a, char b)
{
    static const char order[] = "ilfdID";
    const char *pa, *pb;
    if (a == 'D' || b == 'D' || ((a == 'I' || b == 'I') && (a == 'f' || a == 'd' || b == 'f' || b == 'd')))
        return 'D';
    pa = strchr(order, a);
    pb = strchr(order, b);
    return pa && pb ? (pa > pb ? a : b) : a;
}

static void jexpr_move(jexpr_t *to, jexpr_t *from)
{
    jexpr_free(to);
    *to = *from;
    memset(&from->sql, 0, sizeof(from->sql));
    from->sql.db = to->sql.db;
}

/* e as a value of type to: a CAST, Java's narrowing toward zero; null
 * fits any type, a collection made empty takes its type. */
static int jconvert(jt_t *t, jexpr_t *e, const jtype_t *to)
{
    char sql[DB_CQL_TYPE_SIZE];
    db_sql_text_t b;
    if (e->type.kind == 'n' || to->kind == 'x') return 1;
    if (e->type.kind == to->kind) {
        if (strchr("LSMTUE", to->kind)) {
            if (!e->type.cql[0]) strcpy(e->type.cql, to->cql);
            return 1;
        }
        if (to->kind != 'i' || !strcmp(e->type.cql, to->cql) || !strcmp(to->cql, "int")) return 1;
    }
    if (strchr("LSMTUE", to->kind) || strchr("LSMTUE", e->type.kind)) return jfail(t, "incompatible types");
    if (!jsql(t, to, sql)) return 0;
    memset(&b, 0, sizeof(b));
    b.db = t->db;
    if (to->kind == 's' && e->type.kind == 'z') {
        db_sql_put(&b, "CASE WHEN ");
        db_sql_put(&b, jtext(e));
        db_sql_put(&b, " THEN 'true' WHEN NOT ");
        db_sql_put(&b, jtext(e));
        db_sql_put(&b, " THEN 'false' END");
    } else {
        int toward_zero;
        toward_zero = integral_kind(to->kind) && !integral_kind(e->type.kind) && numeric_kind(e->type.kind);
        db_sql_put(&b, "CAST(");
        if (toward_zero) db_sql_put(&b, "TRUNC(");
        db_sql_put(&b, jtext(e));
        if (toward_zero) db_sql_put(&b, ")");
        db_sql_put(&b, " AS ");
        db_sql_put(&b, sql);
        db_sql_put(&b, ")");
    }
    if (b.failed) {
        db_free(t->db, b.data);
        t->failed = 1;
        return 0;
    }
    db_free(t->db, e->sql.data);
    e->sql = b;
    e->type = *to;
    return 1;
}

/* Text of a value, as Java's string conversion writes it: null as
 * "null", a boolean as "true" or "false". */
static void as_text(jt_t *t, jexpr_t *e)
{
    db_sql_text_t b;
    memset(&b, 0, sizeof(b));
    b.db = t->db;
    db_sql_put(&b, "COALESCE(");
    if (e->type.kind == 'z') {
        db_sql_put(&b, "CASE WHEN ");
        db_sql_put(&b, jtext(e));
        db_sql_put(&b, " THEN 'true' WHEN NOT ");
        db_sql_put(&b, jtext(e));
        db_sql_put(&b, " THEN 'false' END");
    } else if (e->type.kind == 's') db_sql_put(&b, jtext(e));
    else {
        db_sql_put(&b, "CAST(");
        db_sql_put(&b, jtext(e));
        db_sql_put(&b, " AS TEXT)");
    }
    db_sql_put(&b, ", 'null')");
    db_free(t->db, e->sql.data);
    e->sql = b;
    jtype_set(&e->type, 's', "text");
}

static int expression(jt_t *t, jexpr_t *out);
static int unary(jt_t *t, jexpr_t *out);

/* left op right: Java's arithmetic, comparisons and logic as SQL's. */
static int binary(jt_t *t, jexpr_t *left, const char *op, jexpr_t *right)
{
    db_sql_text_t b;
    char kind;
    memset(&b, 0, sizeof(b));
    b.db = t->db;
    if (!strcmp(op, "&&") || !strcmp(op, "||")) {
        db_sql_put(&b, "(");
        db_sql_put(&b, jtext(left));
        db_sql_put(&b, op[0] == '&' ? " AND " : " OR ");
        db_sql_put(&b, jtext(right));
        db_sql_put(&b, ")");
        kind = 'z';
    } else if ((!strcmp(op, "==") || !strcmp(op, "!=")) && (left->type.kind == 'n' || right->type.kind == 'n')) {
        db_sql_put(&b, "(");
        db_sql_put(&b, left->type.kind == 'n' ? jtext(right) : jtext(left));
        db_sql_put(&b, op[0] == '=' ? " IS NULL)" : " IS NOT NULL)");
        kind = 'z';
    } else if (!strcmp(op, "+") && (left->type.kind == 's' || right->type.kind == 's')) {
        as_text(t, left);
        as_text(t, right);
        db_sql_put(&b, "(");
        db_sql_put(&b, jtext(left));
        db_sql_put(&b, " || ");
        db_sql_put(&b, jtext(right));
        db_sql_put(&b, ")");
        kind = 's';
    } else {
        int compare;
        compare = !strcmp(op, "==") || !strcmp(op, "!=") || !strcmp(op, "<") || !strcmp(op, ">") ||
                  !strcmp(op, "<=") || !strcmp(op, ">=");
        if (numeric_kind(left->type.kind) && numeric_kind(right->type.kind)) {
            jtype_t wide;
            kind = promote(left->type.kind, right->type.kind);
            jtype_set(&wide, kind, kind_cql(kind));
            if (left->type.kind != kind && !jconvert(t, left, &wide)) return 0;
            if (right->type.kind != kind && !jconvert(t, right, &wide)) return 0;
            if (!strcmp(op, "/") && kind == 'I') {
                db_sql_put(&b, "CAST(TRUNC(");
                db_sql_put(&b, jtext(left));
                db_sql_put(&b, " / ");
                db_sql_put(&b, jtext(right));
                db_sql_put(&b, ") AS DECIMAL(38, 0))");
                db_free(t->db, left->sql.data);
                left->sql = b;
                jtype_set(&left->type, kind, kind_cql(kind));
                jexpr_free(right);
                return 1;
            }
        } else if (compare && (left->type.kind == right->type.kind || left->type.kind == 'x' ||
                               right->type.kind == 'x')) kind = left->type.kind;
        else if (!compare) return jfail(t, "bad operand types for a binary operator");
        else kind = left->type.kind;
        db_sql_put(&b, "(");
        db_sql_put(&b, jtext(left));
        db_sql_put(&b, " ");
        db_sql_put(&b, !strcmp(op, "==") ? "=" : !strcmp(op, "!=") ? "<>" : op);
        db_sql_put(&b, " ");
        db_sql_put(&b, jtext(right));
        db_sql_put(&b, ")");
        if (compare) kind = 'z';
    }
    if (b.failed) {
        db_free(t->db, b.data);
        t->failed = 1;
        return 0;
    }
    db_free(t->db, left->sql.data);
    left->sql = b;
    jtype_set(&left->type, kind, kind_cql(kind) ? kind_cql(kind) : left->type.cql);
    jexpr_free(right);
    return 1;
}

/* The arguments of a call, at most room; how many. */
static int call_args(jt_t *t, jexpr_t *args, size_t room, size_t *count)
{
    *count = 0;
    if (!jexpect(t, "(")) return 0;
    if (jtake(t, ")")) return 1;
    for (;;) {
        if (*count == room) return jfail(t, "too many arguments");
        jexpr_init(t, &args[*count]);
        if (!expression(t, &args[*count])) {
            jexpr_free(&args[*count]);
            return 0;
        }
        (*count)++;
        if (!jtake(t, ",")) break;
    }
    return jexpect(t, ")");
}

static void args_free(jexpr_t *args, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) jexpr_free(&args[i]);
}

/* Builds out from a pattern: %0 .. %3 are the arguments' SQL, %r the
 * receiver's. */
static int jform(jt_t *t, jexpr_t *out, const char *pattern, jexpr_t *receiver, jexpr_t *args, char kind,
                 const char *cql)
{
    db_sql_text_t b;
    const char *p;
    memset(&b, 0, sizeof(b));
    b.db = t->db;
    for (p = pattern; *p; p++) {
        if (*p == '%' && p[1] == 'r') {
            db_sql_put(&b, receiver ? jtext(receiver) : "");
            p++;
        } else if (*p == '%' && p[1] >= '0' && p[1] <= '3') {
            db_sql_put(&b, jtext(&args[p[1] - '0']));
            p++;
        } else db_sql_add(&b, p, 1);
    }
    if (b.failed) {
        db_free(t->db, b.data);
        t->failed = 1;
        return 0;
    }
    db_free(t->db, out->sql.data);
    out->sql = b;
    jtype_set(&out->type, kind, cql ? cql : kind_cql(kind));
    return 1;
}

/* The CQL type of a collection's element ('e'), key or value. */
static int part_of(jt_t *t, const jtype_t *c, char which, jtype_t *out)
{
    db_cql_type_t p;
    char part[DB_CQL_TYPE_SIZE];
    size_t k;
    if (!c->cql[0] || !db_cql_type_parse(c->cql, strlen(c->cql), &p) || !p.kind)
        return jfail(t, "a collection of an unknown element type: give its type arguments");
    k = which == 'v' && p.kind == 'm' ? 1 : 0;
    if (p.size[k] >= sizeof(part)) return jfail(t, "a type too long");
    memcpy(part, p.part[k], p.size[k]);
    part[p.size[k]] = '\0';
    while (part[0] == ' ') memmove(part, part + 1, strlen(part));
    if (!jtype_of(t, part, out)) return jfail(t, "a collection of a type SQL has not");
    return 1;
}

/* A tuple's or user type's spelling and its parts. */
static int composite_of(jt_t *t, const jtype_t *c, char *full, db_cql_type_t *p)
{
    char sql[DB_CQL_TYPE_SIZE];
    if (!c->cql[0] || !cql_kind(t, c->cql, sql, full) || !db_cql_type_parse(full, strlen(full), p) ||
        (p->kind != 't' && p->kind != 'u'))
        return jfail(t, "a tuple or user type of an unknown type");
    return 1;
}

/* A field of a user type by name, or an element of a tuple by its index:
 * its index and CQL type. */
static int field_of(jt_t *t, const jtype_t *c, jexpr_t *key, size_t *index, char *type, char *full)
{
    db_cql_type_t p;
    size_t i, first;
    if (!composite_of(t, c, full, &p)) return 0;
    first = p.kind == 'u' ? 1 : 0;
    if (key->type.kind == 's' && p.kind == 'u') {
        const char *name;
        size_t n;
        name = jtext(key);
        n = strlen(name);
        if (n < 2 || name[0] != '\'') return jfail(t, "a user type's field is named by a literal");
        for (i = first; i < p.count; i++) {
            const char *space;
            space = (const char *)memchr(p.part[i], ' ', p.size[i]);
            while (space && space == p.part[i]) space = (const char *)memchr(space + 1, ' ', p.size[i] - 1);
            if (space && (size_t)(space - p.part[i]) == n - 2 && !memcmp(p.part[i], name + 1, n - 2)) {
                *index = i - first;
                memcpy(type, space + 1, p.size[i] - (size_t)(space - p.part[i]) - 1);
                type[p.size[i] - (size_t)(space - p.part[i]) - 1] = '\0';
                return 1;
            }
        }
        return jfail(t, "no such field");
    }
    if (key->type.kind == 'i') {
        long k;
        char *end;
        k = strtol(jtext(key), &end, 10);
        if (*end || k < 0 || (size_t)k + first >= p.count) return jfail(t, "a tuple's element is a literal index");
        *index = (size_t)k;
        i = (size_t)k + first;
        if (p.kind == 'u') {
            const char *space;
            space = (const char *)memchr(p.part[i], ' ', p.size[i]);
            if (!space) return jfail(t, "a user type's field");
            memcpy(type, space + 1, p.size[i] - (size_t)(space - p.part[i]) - 1);
            type[p.size[i] - (size_t)(space - p.part[i]) - 1] = '\0';
        } else {
            memcpy(type, p.part[i], p.size[i]);
            type[p.size[i]] = '\0';
        }
        while (type[0] == ' ') memmove(type, type + 1, strlen(type));
        return 1;
    }
    return jfail(t, "a field is named by a literal");
}

/* receiver.name(args): String's, the numbers', the collections', the
 * tuples' and user types' methods. */
static int method(jt_t *t, jexpr_t *out, const char *name)
{
    jexpr_t args[4];
    size_t count;
    char k;
    int ok, was;
    was = out->mutates;
    if (!call_args(t, args, 4, &count)) return 0;
    k = out->type.kind;
    ok = -1;
    out->mutated = 0;
#define IS(n, c) (!strcmp(name, n) && count == (c))
    if (k == 's') {
        if (IS("length", 0)) ok = jform(t, out, "CHAR_LENGTH(%r)", out, args, 'i', NULL);
        else if (IS("isEmpty", 0)) ok = jform(t, out, "(CHAR_LENGTH(%r) = 0)", out, args, 'z', NULL);
        else if (IS("toUpperCase", 0)) ok = jform(t, out, "UPPER(%r)", out, args, 's', NULL);
        else if (IS("toLowerCase", 0)) ok = jform(t, out, "LOWER(%r)", out, args, 's', NULL);
        else if (IS("trim", 0) || IS("strip", 0)) ok = jform(t, out, "TRIM(%r)", out, args, 's', NULL);
        else if (IS("substring", 1)) ok = jform(t, out, "SUBSTRING(%r FROM (%0) + 1)", out, args, 's', NULL);
        else if (IS("substring", 2))
            ok = jform(t, out, "SUBSTRING(%r FROM (%0) + 1 FOR (%1) - (%0))", out, args, 's', NULL);
        else if (IS("charAt", 1)) ok = jform(t, out, "SUBSTRING(%r FROM (%0) + 1 FOR 1)", out, args, 's', NULL);
        else if (IS("indexOf", 1)) ok = jform(t, out, "(POSITION(%0 IN %r) - 1)", out, args, 'i', NULL);
        else if (IS("contains", 1)) ok = jform(t, out, "(POSITION(%0 IN %r) > 0)", out, args, 'z', NULL);
        else if (IS("startsWith", 1))
            ok = jform(t, out, "(SUBSTRING(%r FROM 1 FOR CHAR_LENGTH(%0)) = %0)", out, args, 'z', NULL);
        else if (IS("endsWith", 1))
            ok = jform(t, out, "(CHAR_LENGTH(%r) >= CHAR_LENGTH(%0) AND SUBSTRING(%r FROM CHAR_LENGTH(%r) - "
                       "CHAR_LENGTH(%0) + 1) = %0)", out, args, 'z', NULL);
        else if (IS("equals", 1)) ok = jform(t, out, "(%r = %0)", out, args, 'z', NULL);
        else if (IS("equalsIgnoreCase", 1)) ok = jform(t, out, "(LOWER(%r) = LOWER(%0))", out, args, 'z', NULL);
        else if (IS("compareTo", 1))
            ok = jform(t, out, "(CASE WHEN %r < %0 THEN -1 WHEN %r > %0 THEN 1 ELSE 0 END)", out, args, 'i', NULL);
        else if (IS("concat", 1)) ok = jform(t, out, "(%r || %0)", out, args, 's', NULL);
        else if (IS("replace", 2)) ok = jform(t, out, "REPLACE(%r, %0, %1)", out, args, 's', NULL);
        else if (IS("repeat", 1)) ok = jform(t, out, "REPEAT(%r, %0)", out, args, 's', NULL);
        else if (IS("toString", 0) || IS("intern", 0)) ok = 1;
    } else if (numeric_kind(k) || k == 'z') {
        static const struct { const char *name; char kind; } values[] = {
            {"intValue", 'i'}, {"shortValue", 'i'}, {"byteValue", 'i'}, {"longValue", 'l'}, {"floatValue", 'f'},
            {"doubleValue", 'd'}, {"booleanValue", 'z'}
        };
        size_t v;
        for (v = 0; v < sizeof(values) / sizeof(values[0]); v++)
            if (IS(values[v].name, 0)) {
                jtype_t to;
                jtype_set(&to, values[v].kind, kind_cql(values[v].kind));
                ok = jconvert(t, out, &to);
            }
        if (ok < 0) {
            if (IS("toString", 0)) {
                as_text(t, out);
                ok = 1;
            } else if (IS("equals", 1)) ok = jform(t, out, "(%r = %0)", out, args, 'z', NULL);
            else if (IS("compareTo", 1))
                ok = jform(t, out, "(CASE WHEN %r < %0 THEN -1 WHEN %r > %0 THEN 1 ELSE 0 END)", out, args, 'i',
                           NULL);
            else if (k == 'D' || k == 'I') {
                const char *cast;
                cast = k == 'D' ? "DECIMAL(38, 18)" : "DECIMAL(38, 0)";
                if (count == 1 && !numeric_kind(args[0].type.kind)) ok = jfail(t, "a BigDecimal's argument");
                else if (IS("add", 1)) ok = jform(t, out, "(%r + %0)", out, args, k, NULL);
                else if (IS("subtract", 1)) ok = jform(t, out, "(%r - %0)", out, args, k, NULL);
                else if (IS("multiply", 1)) ok = jform(t, out, "(%r * %0)", out, args, k, NULL);
                else if (IS("divide", 1))
                    ok = jform(t, out, k == 'D' ? "CAST(%r / %0 AS DECIMAL(38, 18))" :
                               "CAST(TRUNC(%r / %0) AS DECIMAL(38, 0))", out, args, k, NULL);
                else if (IS("remainder", 1) || IS("mod", 1)) ok = jform(t, out, "MOD(%r, %0)", out, args, k, NULL);
                else if (IS("negate", 0)) ok = jform(t, out, "(- %r)", out, args, k, NULL);
                else if (IS("abs", 0)) ok = jform(t, out, "ABS(%r)", out, args, k, NULL);
                else if (IS("pow", 1))
                    ok = jform(t, out, k == 'D' ? "POWER(%r, %0)" : "CAST(POWER(%r, %0) AS DECIMAL(38, 0))", out, args,
                               k, NULL);
                else if (IS("signum", 0)) ok = jform(t, out, "CAST(SIGN(%r) AS INTEGER)", out, args, 'i', NULL);
                (void)cast;
            }
        }
    } else if (k == 'L' || k == 'S' || k == 'M') {
        jtype_t part;
        if (IS("size", 0)) ok = jform(t, out, k == 'M' ? "COALESCE(cql_collection_count(%r), 0)" :
                                      "COALESCE(CARDINALITY(%r), 0)", out, args, 'i', NULL);
        else if (IS("isEmpty", 0))
            ok = jform(t, out, k == 'M' ? "(COALESCE(cql_collection_count(%r), 0) = 0)" :
                       "(COALESCE(CARDINALITY(%r), 0) = 0)", out, args, 'z', NULL);
        else if (k == 'L' && IS("get", 1)) {
            ok = part_of(t, &out->type, 'e', &part) && jform(t, out, "(%r)[(%0) + 1]", out, args, part.kind, part.cql);
        } else if ((k == 'L' || k == 'S') && IS("contains", 1)) {
            t->hidden++;
            ok = jform(t, out, "EXISTS (SELECT 1 FROM UNNEST(%r) AS \"#c\"(\"#e\") WHERE \"#e\" = %0)", out, args,
                       'z', NULL);
        } else if ((k == 'L' || k == 'S') && IS("add", 1)) {
            char sql[DB_CQL_TYPE_SIZE];
            ok = part_of(t, &out->type, 'e', &part) && jconvert(t, &args[0], &part) && jsql(t, &part, sql);
            if (ok) {
                db_sql_text_t b;
                memset(&b, 0, sizeof(b));
                b.db = t->db;
                db_sql_put(&b, "cql_add(");
                db_sql_put(&b, jtext(out));
                db_sql_put(&b, k == 'L' ? ", ARRAY[" : ", MULTISET[");
                db_sql_put(&b, jtext(&args[0]));
                db_sql_put(&b, k == 'L' ? "], 'a')" : "], 's')");
                db_free(t->db, out->sql.data);
                out->sql = b;
                out->mutated = 1;
            }
        } else if (k == 'M' && (IS("get", 1) || IS("getOrDefault", 2) || IS("containsKey", 1) || IS("put", 2) ||
                                IS("remove", 1))) {
            jtype_t key, value;
            char sql[DB_CQL_TYPE_SIZE];
            ok = part_of(t, &out->type, 'e', &key) && part_of(t, &out->type, 'v', &value) &&
                 jconvert(t, &args[0], &key) && jsql(t, &value, sql);
            if (ok && (IS("get", 1) || IS("getOrDefault", 2) || IS("containsKey", 1))) {
                db_sql_text_t b;
                memset(&b, 0, sizeof(b));
                b.db = t->db;
                if (IS("getOrDefault", 2)) db_sql_put(&b, "COALESCE(");
                /* containsKey: the key's value is there (a map holds no
                 * null). */
                db_sql_put(&b, "cql_json_field(CAST(NULL AS ");
                db_sql_put(&b, sql);
                db_sql_put(&b, "), ");
                db_sql_put(&b, jtext(out));
                db_sql_put(&b, ", ");
                as_text(t, &args[0]);
                db_sql_put(&b, jtext(&args[0]));
                db_sql_put(&b, ", ");
                db_sql_text_literal(&b, value.cql, strlen(value.cql));
                db_sql_put(&b, ", 0)");
                if (IS("getOrDefault", 2)) {
                    db_sql_put(&b, ", ");
                    db_sql_put(&b, jtext(&args[1]));
                    db_sql_put(&b, ")");
                }
                if (IS("containsKey", 1)) {
                    db_sql_text_t c;
                    memset(&c, 0, sizeof(c));
                    c.db = t->db;
                    db_sql_put(&c, "(");
                    db_sql_add(&c, b.data ? b.data : "", b.size);
                    db_sql_put(&c, " IS NOT NULL)");
                    db_free(t->db, b.data);
                    b = c;
                    jtype_set(&value, 'z', "boolean");
                }
                db_free(t->db, out->sql.data);
                out->sql = b;
                out->type = value;
            } else if (ok) {
                /* put and remove: a null value takes the key out. */
                db_sql_text_t b;
                memset(&b, 0, sizeof(b));
                b.db = t->db;
                if (IS("put", 2) && !jconvert(t, &args[1], &value)) ok = 0;
                db_sql_put(&b, "cql_map_put(");
                db_sql_put(&b, jtext(out));
                db_sql_put(&b, ", ");
                db_sql_put(&b, jtext(&args[0]));
                db_sql_put(&b, ", ");
                db_sql_put(&b, IS("put", 2) ? jtext(&args[1]) : "NULL");
                db_sql_put(&b, numeric_kind(key.kind) ? ", TRUE)" : ", FALSE)");
                db_free(t->db, out->sql.data);
                out->sql = b;
                out->mutated = 1;
            }
        } else if (k == 'M' && (IS("keySet", 0) || IS("values", 0))) {
            jtype_t key, value;
            char made[DB_CQL_TYPE_SIZE + 8], sql[DB_CQL_TYPE_SIZE];
            jtype_t result;
            ok = part_of(t, &out->type, 'e', &key) && part_of(t, &out->type, 'v', &value);
            if (ok) {
                db_sql_text_t b;
                sprintf(made, IS("keySet", 0) ? "set<%.180s>" : "list<%.180s>", IS("keySet", 0) ? key.cql : value.cql);
                jtype_set(&result, IS("keySet", 0) ? 'S' : 'L', made);
                ok = jsql(t, &result, sql);
                memset(&b, 0, sizeof(b));
                b.db = t->db;
                db_sql_put(&b, "cql_map_part(");
                db_sql_put(&b, jtext(out));
                db_sql_put(&b, IS("keySet", 0) ? ", 1, " : ", 2, ");
                db_sql_text_literal(&b, out->type.cql, strlen(out->type.cql));
                db_sql_put(&b, ", CAST(NULL AS ");
                db_sql_put(&b, sql);
                db_sql_put(&b, "))");
                db_free(t->db, out->sql.data);
                out->sql = b;
                out->type = result;
            }
        } else if (k == 'M' && IS("entrySet", 0)) ok = 1;
        else if (IS("clear", 0)) {
            ok = jform(t, out, "NULL", out, args, k, out->type.cql);
            out->mutated = 1;
        }
    } else if (k == 'T' || k == 'U') {
        size_t index;
        char type[DB_CQL_TYPE_SIZE], full[DB_CQL_TYPE_SIZE * 2];
        if (!strncmp(name, "get", 3) && count >= 1 && count <= 2 && strcmp(name, "getType")) {
            jtype_t part;
            char sql[DB_CQL_TYPE_SIZE], number[24];
            ok = field_of(t, &out->type, &args[0], &index, type, full) && jtype_of(t, type, &part) &&
                 jsql(t, &part, sql);
            if (ok) {
                db_sql_text_t b;
                memset(&b, 0, sizeof(b));
                b.db = t->db;
                db_sql_put(&b, "cql_part(CAST(NULL AS ");
                db_sql_put(&b, sql);
                db_sql_put(&b, "), ");
                db_sql_put(&b, jtext(out));
                db_sql_put(&b, ", ");
                db_sql_text_literal(&b, full, strlen(full));
                sprintf(number, ", %lu)", (unsigned long)index);
                db_sql_put(&b, number);
                db_free(t->db, out->sql.data);
                out->sql = b;
                out->type = part;
            }
        } else if (!strncmp(name, "set", 3) && count == 2) {
            jtype_t part;
            char number[24];
            ok = field_of(t, &out->type, &args[0], &index, type, full) && jtype_of(t, type, &part) &&
                 jconvert(t, &args[1], &part);
            if (ok) {
                db_sql_text_t b;
                memset(&b, 0, sizeof(b));
                b.db = t->db;
                db_sql_put(&b, "cql_part_set(");
                db_sql_put(&b, jtext(out));
                db_sql_put(&b, ", ");
                db_sql_text_literal(&b, full, strlen(full));
                sprintf(number, ", %lu, ", (unsigned long)index);
                db_sql_put(&b, number);
                db_sql_put(&b, jtext(&args[1]));
                db_sql_put(&b, ")");
                db_free(t->db, out->sql.data);
                out->sql = b;
                out->mutated = 1;
            }
        } else if (IS("isNull", 1)) {
            ok = field_of(t, &out->type, &args[0], &index, type, full);
            if (ok) {
                char number[24];
                db_sql_text_t b;
                memset(&b, 0, sizeof(b));
                b.db = t->db;
                db_sql_put(&b, "(cql_part(CAST(NULL AS TEXT), ");
                db_sql_put(&b, jtext(out));
                db_sql_put(&b, ", ");
                db_sql_text_literal(&b, full, strlen(full));
                sprintf(number, ", %lu) IS NULL)", (unsigned long)index);
                db_sql_put(&b, number);
                db_free(t->db, out->sql.data);
                out->sql = b;
                jtype_set(&out->type, 'z', "boolean");
            }
        }
    } else if (k == 'E') {
        jtype_t part;
        if (IS("getKey", 0) || IS("getValue", 0)) {
            ok = part_of(t, &out->type, name[3] == 'K' ? 'e' : 'v', &part);
            if (ok) {
                db_sql_text_t b;
                size_t n;
                memset(&b, 0, sizeof(b));
                b.db = t->db;
                n = out->sql.size;
                /* "e" is the entry: "e#k" and "e#v" its loop's columns. */
                db_sql_add(&b, jtext(out), n > 0 ? n - 1 : 0);
                db_sql_put(&b, name[3] == 'K' ? "#k\"" : "#v\"");
                db_free(t->db, out->sql.data);
                out->sql = b;
                out->type = part;
            }
        }
    } else if (k == 't') {
        if (IS("getTime", 0))
            ok = jform(t, out, "CAST(EXTRACT(EPOCH FROM %r) * 1000 AS BIGINT)", out, args, 'l', NULL);
    } else if (k == 'u') {
        if (IS("toString", 0)) ok = jform(t, out, "CAST(%r AS TEXT)", out, args, 's', NULL);
        else if (IS("equals", 1)) ok = jform(t, out, "(%r = %0)", out, args, 'z', NULL);
    }
#undef IS
    args_free(args, count);
    /* A setter's, add's or put's value is the variable's new one. */
    out->mutates = out->mutated ? was : 0;
    if (ok < 0) {
        char what[120];
        sprintf(what, "cannot find symbol: method %.60s", name);
        return jfail(t, what);
    }
    return ok;
}

/* Class.name(args) and Class.NAME: Math's, the boxed types', String's,
 * Objects' and udfContext's. */
static int static_member(jt_t *t, jexpr_t *out, const char *cls, const char *name)
{
    jexpr_t args[4];
    size_t count;
    int ok;
    if (!jpeek(t, "(")) {
        if (!strcmp(cls, "Math") && !strcmp(name, "PI")) return jform(t, out, "PI()", NULL, NULL, 'd', NULL);
        if (!strcmp(cls, "Math") && !strcmp(name, "E")) return jform(t, out, "EXP(1)", NULL, NULL, 'd', NULL);
        if (!strcmp(cls, "Integer") && !strcmp(name, "MAX_VALUE")) return jform(t, out, "2147483647", NULL, NULL,
                                                                                 'i', NULL);
        if (!strcmp(cls, "Integer") && !strcmp(name, "MIN_VALUE")) return jform(t, out, "(-2147483647 - 1)", NULL,
                                                                                 NULL, 'i', NULL);
        if (!strcmp(cls, "Long") && !strcmp(name, "MAX_VALUE"))
            return jform(t, out, "CAST(9223372036854775807 AS BIGINT)", NULL, NULL, 'l', NULL);
        if (!strcmp(cls, "Long") && !strcmp(name, "MIN_VALUE"))
            return jform(t, out, "(CAST(-9223372036854775807 AS BIGINT) - 1)", NULL, NULL, 'l', NULL);
        if (!strcmp(cls, "Boolean") && (!strcmp(name, "TRUE") || !strcmp(name, "FALSE")))
            return jform(t, out, name[0] == 'T' ? "TRUE" : "FALSE", NULL, NULL, 'z', NULL);
        if (!strcmp(cls, "BigDecimal") && (!strcmp(name, "ZERO") || !strcmp(name, "ONE") || !strcmp(name, "TEN")))
            return jform(t, out, name[1] == 'E' ? "CAST(0 AS DECIMAL(38, 18))" : name[1] == 'N' ?
                         "CAST(1 AS DECIMAL(38, 18))" : "CAST(10 AS DECIMAL(38, 18))", NULL, NULL, 'D', NULL);
        if (!strcmp(cls, "BigInteger") && (!strcmp(name, "ZERO") || !strcmp(name, "ONE") || !strcmp(name, "TEN")))
            return jform(t, out, name[1] == 'E' ? "CAST(0 AS DECIMAL(38, 0))" : name[1] == 'N' ?
                         "CAST(1 AS DECIMAL(38, 0))" : "CAST(10 AS DECIMAL(38, 0))", NULL, NULL, 'I', NULL);
        return jfail(t, "cannot find symbol");
    }
    if (!call_args(t, args, 4, &count)) return 0;
    ok = -1;
#define IS(c, n, k) (!strcmp(cls, c) && !strcmp(name, n) && count == (k))
    if (!strcmp(cls, "Math")) {
        static const struct { const char *name; size_t args; const char *sql; } math[] = {
            {"sqrt", 1, "SQRT(%0)"}, {"cbrt", 1, "CBRT(%0)"}, {"pow", 2, "POWER(%0, %1)"},
            {"exp", 1, "EXP(%0)"}, {"log", 1, "LN(%0)"}, {"log10", 1, "LOG10(%0)"}, {"floor", 1, "FLOOR(%0)"},
            {"ceil", 1, "CEIL(%0)"}, {"sin", 1, "SIN(%0)"}, {"cos", 1, "COS(%0)"}, {"tan", 1, "TAN(%0)"},
            {"asin", 1, "ASIN(%0)"}, {"acos", 1, "ACOS(%0)"}, {"atan", 1, "ATAN(%0)"},
            {"atan2", 2, "ATAN2(%0, %1)"}, {"hypot", 2, "SQRT((%0) * (%0) + (%1) * (%1))"},
            {"toRadians", 1, "((%0) * PI() / 180)"}, {"toDegrees", 1, "((%0) * 180 / PI())"},
            {"signum", 1, "CAST(SIGN(%0) AS DOUBLE PRECISION)"}
        };
        size_t m;
        for (m = 0; m < sizeof(math) / sizeof(math[0]); m++)
            if (!strcmp(name, math[m].name) && count == math[m].args) {
                jtype_t d;
                size_t a;
                jtype_set(&d, 'd', "double");
                ok = 1;
                for (a = 0; a < count && ok; a++) ok = jconvert(t, &args[a], &d);
                if (ok) ok = jform(t, out, math[m].sql, NULL, args, 'd', NULL);
            }
        if (ok < 0 && (IS("Math", "abs", 1) || IS("Math", "negateExact", 1)))
            ok = jform(t, out, name[0] == 'a' ? "ABS(%0)" : "(- %0)", NULL, args, args[0].type.kind, NULL);
        else if (ok < 0 && (IS("Math", "max", 2) || IS("Math", "min", 2) || IS("Math", "addExact", 2) ||
                            IS("Math", "subtractExact", 2) || IS("Math", "multiplyExact", 2))) {
            char kind;
            jtype_t wide;
            kind = promote(args[0].type.kind, args[1].type.kind);
            jtype_set(&wide, kind, kind_cql(kind));
            ok = jconvert(t, &args[0], &wide) && jconvert(t, &args[1], &wide) &&
                 jform(t, out, !strcmp(name, "max") ? "GREATEST(%0, %1)" : !strcmp(name, "min") ? "LEAST(%0, %1)" :
                       name[0] == 'a' ? "(%0 + %1)" : name[0] == 's' ? "(%0 - %1)" : "(%0 * %1)", NULL, args, kind,
                       NULL);
        } else if (ok < 0 && IS("Math", "round", 1)) {
            /* floor(x + 0.5): a float's an int, a double's a long. */
            ok = jform(t, out, args[0].type.kind == 'f' ? "CAST(FLOOR(CAST(%0 AS DOUBLE PRECISION) + 0.5) AS INTEGER)" :
                       "CAST(FLOOR(CAST(%0 AS DOUBLE PRECISION) + 0.5) AS BIGINT)", NULL, args,
                       args[0].type.kind == 'f' ? 'i' : 'l', NULL);
        } else if (ok < 0 && IS("Math", "random", 0))
            ok = jform(t, out, "RANDOM()", NULL, args, 'd', NULL);
    } else if (!strcmp(cls, "Integer") || !strcmp(cls, "Long") || !strcmp(cls, "Short") || !strcmp(cls, "Byte") ||
               !strcmp(cls, "Double") || !strcmp(cls, "Float") || !strcmp(cls, "Boolean")) {
        char kind;
        jtype_t to;
        kind = cls[0] == 'I' || cls[0] == 'S' || (cls[0] == 'B' && cls[1] == 'y') ? 'i' : cls[0] == 'L' ? 'l' :
               cls[0] == 'D' ? 'd' : cls[0] == 'F' ? 'f' : 'z';
        jtype_set(&to, kind, kind_cql(kind));
        if (count == 1 && (!strcmp(name, "valueOf") || !strncmp(name, "parse", 5))) {
            if (args[0].type.kind == 's' && kind == 'z')
                ok = jform(t, out, "(LOWER(%0) = 'true')", NULL, args, 'z', NULL);
            else ok = jconvert(t, &args[0], &to) && jform(t, out, "%0", NULL, args, kind, NULL);
        } else if (count == 1 && !strcmp(name, "toString")) {
            as_text(t, &args[0]);
            ok = jform(t, out, "%0", NULL, args, 's', NULL);
        } else if (count == 2 && (!strcmp(name, "max") || !strcmp(name, "min") || !strcmp(name, "sum")))
            ok = jconvert(t, &args[0], &to) && jconvert(t, &args[1], &to) &&
                 jform(t, out, name[1] == 'a' ? "GREATEST(%0, %1)" : name[1] == 'i' ? "LEAST(%0, %1)" : "(%0 + %1)",
                       NULL, args, kind, NULL);
        else if (count == 2 && !strcmp(name, "compare"))
            ok = jform(t, out, "(CASE WHEN %0 < %1 THEN -1 WHEN %0 > %1 THEN 1 ELSE 0 END)", NULL, args, 'i', NULL);
        else if (count == 1 && kind == 'd' && !strcmp(name, "isNaN")) ok = jform(t, out, "FALSE", NULL, args, 'z',
                                                                                 NULL);
    } else if (IS("String", "valueOf", 1)) {
        as_text(t, &args[0]);
        ok = jform(t, out, "%0", NULL, args, 's', NULL);
    } else if (IS("Objects", "equals", 2)) {
        ok = jform(t, out, "(%0 IS NOT DISTINCT FROM %1)", NULL, args, 'z', NULL);
    } else if (IS("Objects", "isNull", 1) || IS("Objects", "nonNull", 1)) {
        ok = jform(t, out, name[0] == 'i' ? "(%0 IS NULL)" : "(%0 IS NOT NULL)", NULL, args, 'z', NULL);
    } else if (!strcmp(cls, "udfContext")) {
        /* The factories of tuples and user types: values of all nulls. */
        const char *of;
        char kind, made_type[DB_CQL_TYPE_SIZE];
        of = NULL;
        kind = 0;
        if (count == 0 && (!strcmp(name, "newReturnTupleValue") || !strcmp(name, "newReturnUDTValue"))) {
            of = t->returns.cql;
            kind = t->returns.kind;
        } else if (count == 1 && (!strcmp(name, "newArgTupleValue") || !strcmp(name, "newArgUDTValue"))) {
            size_t i, k;
            const char *arg;
            arg = jtext(&args[0]);
            for (k = 0, i = 0; i < t->nvars; i++) {
                if (t->vars[i].scope) continue;
                if ((args[0].type.kind == 's' && strlen(arg) == strlen(t->vars[i].name) + 2 &&
                     !memcmp(arg + 1, t->vars[i].name, strlen(t->vars[i].name))) ||
                    (args[0].type.kind == 'i' && strtol(arg, NULL, 10) == (long)k)) {
                    of = t->vars[i].type.cql;
                    kind = t->vars[i].type.kind;
                    break;
                }
                k++;
            }
        } else if (count == 1 && (!strcmp(name, "newTupleValue") || !strcmp(name, "newUDTValue")) &&
                   args[0].type.kind == 's') {
            const char *arg;
            jtype_t type;
            arg = jtext(&args[0]);
            if (strlen(arg) >= 2 && strlen(arg) - 2 < sizeof(made_type)) {
                memcpy(made_type, arg + 1, strlen(arg) - 2);
                made_type[strlen(arg) - 2] = '\0';
                if (jtype_of(t, made_type, &type)) {
                    of = made_type;
                    kind = type.kind;
                }
            }
        }
        if (of && (kind == 'T' || kind == 'U')) {
            char sql[DB_CQL_TYPE_SIZE], full[DB_CQL_TYPE_SIZE * 2];
            db_sql_text_t b;
            jtype_t made;
            cql_kind(t, of, sql, full);
            memset(&b, 0, sizeof(b));
            b.db = t->db;
            db_sql_put(&b, "cql_compose(");
            db_sql_text_literal(&b, full, strlen(full));
            db_sql_put(&b, ")");
            jtype_set(&made, kind, of);
            db_free(t->db, out->sql.data);
            out->sql = b;
            out->type = made;
            ok = 1;
        } else ok = jfail(t, "udfContext makes tuples and user types of the function's arguments and result");
    }
#undef IS
    args_free(args, count);
    if (ok < 0) {
        char what[160];
        sprintf(what, "cannot find symbol: method %.40s.%.60s", cls, name);
        return jfail(t, what);
    }
    return ok;
}

/* A Java literal as SQL's: an int, a long (L), a float (f), a double, a
 * String, a char (a one-character String). */
static int literal(jt_t *t, jexpr_t *out)
{
    const jtok_t *k;
    char text[80];
    size_t i, n;
    k = jcur(t);
    if (k->kind == J_NUMBER) {
        char suffix;
        int real;
        if (k->len >= sizeof(text)) return jfail(t, "a number too long");
        for (n = 0, i = 0; i < k->len; i++) if (t->src[k->at + i] != '_') text[n++] = t->src[k->at + i];
        text[n] = '\0';
        suffix = n ? text[n - 1] : 0;
        if (strchr("lLfFdD", suffix) && !(text[0] == '0' && (text[1] == 'x' || text[1] == 'X') &&
                                           (suffix == 'd' || suffix == 'D' || suffix == 'f' || suffix == 'F')))
            text[--n] = '\0';
        else suffix = 0;
        if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
            sprintf(text, "%lu", strtoul(text + 2, NULL, 16));
            real = 0;
        } else real = strchr(text, '.') || strchr(text, 'e') || strchr(text, 'E');
        t->at++;
        if (suffix == 'f' || suffix == 'F' || suffix == 'd' || suffix == 'D' || real) {
            char kind;
            kind = suffix == 'f' || suffix == 'F' ? 'f' : 'd';
            db_sql_put(&out->sql, "CAST(");
            db_sql_put(&out->sql, text);
            db_sql_put(&out->sql, kind == 'f' ? " AS REAL)" : " AS DOUBLE PRECISION)");
            jtype_set(&out->type, kind, kind_cql(kind));
        } else if (suffix == 'l' || suffix == 'L') {
            db_sql_put(&out->sql, "CAST(");
            db_sql_put(&out->sql, text);
            db_sql_put(&out->sql, " AS BIGINT)");
            jtype_set(&out->type, 'l', "bigint");
        } else {
            db_sql_put(&out->sql, text);
            jtype_set(&out->type, 'i', "int");
        }
        return 1;
    }
    /* "..." and 'x': Java's escapes, SQL's quotes. */
    db_sql_put(&out->sql, "'");
    for (i = k->at + 1; i + 1 < k->at + k->len; i++) {
        char ch;
        ch = t->src[i];
        if (ch == '\\' && i + 2 < k->at + k->len) {
            i++;
            switch (t->src[i]) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case '0': ch = '\0'; break;
            case 'u': {
                unsigned long c;
                char hex[5], utf[4];
                size_t len;
                if (i + 4 >= k->at + k->len) return jfail(t, "illegal unicode escape");
                memcpy(hex, t->src + i + 1, 4);
                hex[4] = '\0';
                c = strtoul(hex, NULL, 16);
                i += 4;
                if (c < 0x80) {
                    utf[0] = (char)c;
                    len = 1;
                } else if (c < 0x800) {
                    utf[0] = (char)(0xC0 | (c >> 6));
                    utf[1] = (char)(0x80 | (c & 0x3F));
                    len = 2;
                } else {
                    utf[0] = (char)(0xE0 | (c >> 12));
                    utf[1] = (char)(0x80 | ((c >> 6) & 0x3F));
                    utf[2] = (char)(0x80 | (c & 0x3F));
                    len = 3;
                }
                db_sql_add(&out->sql, utf, len);
                continue;
            }
            default: ch = t->src[i];
            }
        }
        if (ch == '\'') db_sql_put(&out->sql, "''");
        else db_sql_add(&out->sql, &ch, 1);
    }
    db_sql_put(&out->sql, "'");
    jtype_set(&out->type, 's', "text");
    t->at++;
    return 1;
}

/* A primary and its calls: a literal, a variable, (expr), a new, a class's
 * member, then .method(args) of the value. */
static int postfix(jt_t *t, jexpr_t *out)
{
    const jtok_t *k;
    k = jcur(t);
    if (k->kind == J_NUMBER || k->kind == J_STRING || k->kind == J_CHAR) {
        if (!literal(t, out)) return 0;
    } else if (jtake(t, "(")) {
        jexpr_t inner;
        jexpr_init(t, &inner);
        if (!expression(t, &inner) || !jexpect(t, ")")) {
            jexpr_free(&inner);
            return 0;
        }
        db_sql_put(&out->sql, "(");
        db_sql_put(&out->sql, jtext(&inner));
        db_sql_put(&out->sql, ")");
        out->type = inner.type;
        jexpr_free(&inner);
    } else if (jpeek(t, "true") || jpeek(t, "false")) {
        db_sql_put(&out->sql, jpeek(t, "true") ? "TRUE" : "FALSE");
        jtype_set(&out->type, 'z', "boolean");
        t->at++;
    } else if (jtake(t, "null")) {
        db_sql_put(&out->sql, "NULL");
        jtype_set(&out->type, 'n', "");
    } else if (jtake(t, "new")) {
        jtype_t type;
        jexpr_t args[2];
        size_t count;
        if (!jtype_read(t, &type)) return t->failed ? 0 : jfail(t, "a class this function cannot make");
        if (!call_args(t, args, 2, &count)) return 0;
        if ((type.kind == 'L' || type.kind == 'S' || type.kind == 'M') && !count) {
            db_sql_put(&out->sql, "NULL");
            out->type = type;
        } else if ((type.kind == 'D' || type.kind == 'I' || numeric_kind(type.kind)) && count == 1) {
            jtype_set(&type, type.kind, kind_cql(type.kind));
            if (!jconvert(t, &args[0], &type)) {
                args_free(args, count);
                return 0;
            }
            db_sql_put(&out->sql, jtext(&args[0]));
            out->type = type;
        } else if (type.kind == 's' && count <= 1) {
            db_sql_put(&out->sql, count ? jtext(&args[0]) : "''");
            out->type = type;
        } else {
            args_free(args, count);
            return jfail(t, "a class this function cannot make");
        }
        args_free(args, count);
    } else if (k->kind == J_NAME) {
        char name[64];
        jvar_t *v;
        if (!jname(t, name)) return 0;
        v = jfind(t, name);
        if (v) {
            db_sql_put(&out->sql, v->sql);
            out->type = v->type;
            out->mutates = (int)(v - t->vars) + 1;
        } else if (jpeek(t, ".")) {
            char member[64];
            /* A class's member: java.lang.Math.max, Math.max. */
            while (jpeek(t, ".") && islower((unsigned char)name[0]) && strcmp(name, "udfContext")) {
                t->at++;
                if (!jname(t, name)) return 0;
            }
            if (!jexpect(t, ".") || !jname(t, member)) return 0;
            if (!static_member(t, out, name, member)) return 0;
        } else {
            char what[100];
            sprintf(what, "cannot find symbol: variable %.60s", name);
            return jfail(t, what);
        }
    } else return jfail(t, "illegal start of expression");
    while (jpeek(t, ".")) {
        char name[64];
        t->at++;
        if (!jname(t, name)) return 0;
        if (!jpeek(t, "(")) return jfail(t, "a field of a value: call its method");
        if (!method(t, out, name)) return 0;
    }
    return 1;
}

/* - + ! (casts) of a postfix. */
static int unary(jt_t *t, jexpr_t *out)
{
    if (jpeek(t, "-") || jpeek(t, "+") || jpeek(t, "!")) {
        int minus, not;
        jexpr_t inner;
        minus = jpeek(t, "-");
        not = jpeek(t, "!");
        t->at++;
        jexpr_init(t, &inner);
        if (!unary(t, &inner)) {
            jexpr_free(&inner);
            return 0;
        }
        if (not) {
            db_sql_put(&out->sql, "(NOT ");
            db_sql_put(&out->sql, jtext(&inner));
            db_sql_put(&out->sql, ")");
            jtype_set(&out->type, 'z', "boolean");
        } else {
            if (!numeric_kind(inner.type.kind)) {
                jexpr_free(&inner);
                return jfail(t, "bad operand type for a unary operator");
            }
            db_sql_put(&out->sql, minus ? "(- " : "(");
            db_sql_put(&out->sql, jtext(&inner));
            db_sql_put(&out->sql, ")");
            out->type = inner.type;
        }
        jexpr_free(&inner);
        return 1;
    }
    if (jpeek(t, "(")) {
        /* (int) x, (double) x, (String) x: a cast. */
        size_t mark;
        jtype_t type;
        mark = t->at;
        t->at++;
        if (jtype_read(t, &type) && jtake(t, ")") && type.kind != 'x' && !jpeek(t, ")") && !jpeek(t, "+") &&
            !jpeek(t, "-") && !jpeek(t, "*") && !jpeek(t, "/") && !jpeek(t, ";") && !jpeek(t, ",")) {
            jexpr_t inner;
            jexpr_init(t, &inner);
            if (!unary(t, &inner)) {
                jexpr_free(&inner);
                return 0;
            }
            if (type.kind == 'T' || type.kind == 'U' || type.kind == 'L' || type.kind == 'S' || type.kind == 'M') {
                if (!type.cql[0]) type = inner.type;
            } else if (!jconvert(t, &inner, &type)) {
                jexpr_free(&inner);
                return 0;
            }
            jexpr_move(out, &inner);
            return 1;
        }
        if (t->failed) return 0;
        t->at = mark;
    }
    return postfix(t, out);
}

typedef struct {
    const char *op;
    int level;
} jop_t;

static int binary_level(const jt_t *t, const char **op)
{
    static const jop_t ops[] = {
        {"||", 1}, {"&&", 2}, {"==", 3}, {"!=", 3}, {"<", 4}, {">", 4}, {"<=", 4}, {">=", 4}, {"+", 5}, {"-", 5},
        {"*", 6}, {"/", 6}, {"%", 6}
    };
    size_t i;
    for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
        if (jpeek(t, ops[i].op)) {
            *op = ops[i].op;
            return ops[i].level;
        }
    return 0;
}

/* Binary operators by precedence climbing, then ?: . */
static int climb(jt_t *t, jexpr_t *out, int min)
{
    const char *op;
    int level;
    if (!unary(t, out)) return 0;
    while ((level = binary_level(t, &op)) != 0 && level >= min) {
        jexpr_t right;
        t->at++;
        jexpr_init(t, &right);
        if (!climb(t, &right, level + 1)) {
            jexpr_free(&right);
            return 0;
        }
        if (!binary(t, out, op, &right)) {
            jexpr_free(&right);
            return 0;
        }
        out->mutates = out->mutated = 0;
    }
    return 1;
}

static int expression(jt_t *t, jexpr_t *out)
{
    if (!climb(t, out, 1)) return 0;
    if (jtake(t, "?")) {
        jexpr_t yes, no;
        db_sql_text_t b;
        jexpr_init(t, &yes);
        jexpr_init(t, &no);
        if (!expression(t, &yes) || !jexpect(t, ":") || !expression(t, &no)) {
            jexpr_free(&yes);
            jexpr_free(&no);
            return 0;
        }
        if (numeric_kind(yes.type.kind) && numeric_kind(no.type.kind) && yes.type.kind != no.type.kind) {
            jtype_t wide;
            jtype_set(&wide, promote(yes.type.kind, no.type.kind), kind_cql(promote(yes.type.kind, no.type.kind)));
            if (!jconvert(t, &yes, &wide) || !jconvert(t, &no, &wide)) {
                jexpr_free(&yes);
                jexpr_free(&no);
                return 0;
            }
        }
        memset(&b, 0, sizeof(b));
        b.db = t->db;
        db_sql_put(&b, "(CASE WHEN ");
        db_sql_put(&b, jtext(out));
        db_sql_put(&b, " THEN ");
        db_sql_put(&b, jtext(&yes));
        db_sql_put(&b, " ELSE ");
        db_sql_put(&b, jtext(&no));
        db_sql_put(&b, " END)");
        db_free(t->db, out->sql.data);
        out->sql = b;
        out->type = yes.type.kind == 'n' ? no.type : yes.type;
        out->mutates = 0;
        jexpr_free(&yes);
        jexpr_free(&no);
    }
    return !t->failed;
}

/* ---- statements -------------------------------------------------------------------- */

static int statement(jt_t *t);

static void emit(jt_t *t, const char *text)
{
    db_sql_put(&t->out, text);
}

/* SET v = e; v's type kept. */
static int assign(jt_t *t, jvar_t *v, jexpr_t *e)
{
    if (v->loop == 1) return jfail(t, "a for-each variable is not assigned here");
    if (v->type.kind == 'x') {
        /* var x = ...: the initializer's type. */
        char sql[DB_CQL_TYPE_SIZE];
        if (e->type.kind == 'n' || e->type.kind == 'x') return jfail(t, "cannot infer type for local variable");
        v->type = e->type;
        if (!jsql(t, &v->type, sql)) return 0;
        db_sql_put(&t->decl, "DECLARE ");
        db_sql_put(&t->decl, v->sql);
        db_sql_put(&t->decl, " ");
        db_sql_put(&t->decl, sql);
        db_sql_put(&t->decl, "; ");
    } else if ((v->type.kind == 'T' || v->type.kind == 'U' || v->type.kind == 'L' || v->type.kind == 'S' ||
                v->type.kind == 'M') && !v->type.cql[0]) strcpy(v->type.cql, e->type.cql);
    if (!jconvert(t, e, &v->type)) return 0;
    emit(t, "SET ");
    emit(t, v->sql);
    emit(t, " = ");
    emit(t, jtext(e));
    emit(t, "; ");
    return 1;
}

/* x = e, x += e, x++, ++x and the calls that change a variable. */
static int simple_statement(jt_t *t)
{
    jexpr_t e;
    if ((jpeek(t, "++") || jpeek(t, "--")) && t->at + 1 < t->count && t->tok[t->at + 1].kind == J_NAME) {
        char name[64];
        int up;
        jvar_t *v;
        up = jpeek(t, "++");
        t->at++;
        if (!jname(t, name)) return 0;
        v = jfind(t, name);
        if (!v || !numeric_kind(v->type.kind)) return jfail(t, "bad operand type for ++ or --");
        emit(t, "SET ");
        emit(t, v->sql);
        emit(t, " = ");
        emit(t, v->sql);
        emit(t, up ? " + 1; " : " - 1; ");
        return 1;
    }
    if (jcur(t)->kind == J_NAME && t->at + 1 < t->count &&
        (jis(t, t->at + 1, "=") || jis(t, t->at + 1, "+=") || jis(t, t->at + 1, "-=") || jis(t, t->at + 1, "*=") ||
         jis(t, t->at + 1, "/=") || jis(t, t->at + 1, "%=") || jis(t, t->at + 1, "++") || jis(t, t->at + 1, "--"))) {
        char name[64], op[3];
        jvar_t *v;
        const jtok_t *k;
        if (!jname(t, name)) return 0;
        v = jfind(t, name);
        if (!v) {
            char what[100];
            sprintf(what, "cannot find symbol: variable %.60s", name);
            return jfail(t, what);
        }
        k = jcur(t);
        memcpy(op, t->src + k->at, k->len);
        op[k->len] = '\0';
        t->at++;
        jexpr_init(t, &e);
        if (!strcmp(op, "++") || !strcmp(op, "--")) {
            db_sql_put(&e.sql, "1");
            jtype_set(&e.type, 'i', "int");
            strcpy(op, op[0] == '+' ? "+=" : "-=");
        } else if (!expression(t, &e)) {
            jexpr_free(&e);
            return 0;
        }
        if (strcmp(op, "=")) {
            /* x op= e: x = (T) (x op e). */
            jexpr_t current;
            char bare[2];
            jexpr_init(t, &current);
            db_sql_put(&current.sql, v->sql);
            current.type = v->type;
            bare[0] = op[0];
            bare[1] = '\0';
            if (!binary(t, &current, bare, &e)) {
                jexpr_free(&current);
                return 0;
            }
            jexpr_move(&e, &current);
        }
        if (!assign(t, v, &e)) {
            jexpr_free(&e);
            return 0;
        }
        jexpr_free(&e);
        return 1;
    }
    /* A call: what it changes is its receiver variable. */
    jexpr_init(t, &e);
    if (!expression(t, &e)) {
        jexpr_free(&e);
        return 0;
    }
    if (!e.mutated || e.mutates <= 0) {
        int changed;
        changed = e.mutated;
        jexpr_free(&e);
        return jfail(t, changed ? "only a variable's collections, tuples and user types change here" :
                     "not a statement");
    }
    if (!assign(t, &t->vars[e.mutates - 1], &e)) {
        jexpr_free(&e);
        return 0;
    }
    jexpr_free(&e);
    return 1;
}

/* Type name [= e] {, name [= e]}: variables, DECLAREd first. */
static int declaration(jt_t *t, const jtype_t *type)
{
    for (;;) {
        char name[64];
        jvar_t *v;
        if (!jname(t, name)) return 0;
        v = jdeclare(t, name, type, 0);
        if (!v) return 0;
        if (jtake(t, "=")) {
            jexpr_t e;
            jexpr_init(t, &e);
            if (!expression(t, &e) || !assign(t, v, &e)) {
                jexpr_free(&e);
                return 0;
            }
            jexpr_free(&e);
        } else if (type->kind == 'x') return jfail(t, "cannot infer type for local variable");
        if (!jtake(t, ",")) return 1;
    }
}

/* At a statement's start: a declaration's type, read, or none. */
static int declaration_start(jt_t *t, jtype_t *type)
{
    size_t mark;
    while (jtake(t, "final")) {}
    mark = t->at;
    if (!jtype_read(t, type)) {
        t->failed = 0;
        t->at = mark;
        return 0;
    }
    if (jcur(t)->kind == J_NAME && (jis(t, t->at + 1, "=") || jis(t, t->at + 1, ";") || jis(t, t->at + 1, ",") ||
                                    jis(t, t->at + 1, ":")))
        return 1;
    t->at = mark;
    return 0;
}

/* Statements up to a } or the end, as Java reads a block: one after a
 * statement that cannot complete normally (a return, a throw, a break, a
 * loop that does not end) is unreachable, which Java refuses. Whether the
 * last can complete is left in t->completes. */
static int statements(jt_t *t)
{
    int completes;
    completes = 1;
    while (!t->failed && !jpeek(t, "}") && jcur(t)->kind != J_END) {
        if (!completes && !jpeek(t, ";")) return jfail(t, "Unreachable code");
        if (!statement(t)) return 0;
        if (!t->completes) completes = 0;
    }
    t->completes = completes;
    return !t->failed;
}

static int block_body(jt_t *t)
{
    t->scope++;
    (void)statements(t);
    t->scope--;
    /* The block's variables go out of scope; their DECLAREs stay, and a
     * later variable of a name gets an SQL name of its own. */
    scope_end(t);
    return !t->failed && jexpect(t, "}");
}

/* A statement as a branch or loop body: one, or a block. */
static int body(jt_t *t)
{
    size_t start;
    start = t->out.size;
    if (!statement(t)) return 0;
    if (t->out.size == start) emit(t, "SET \"#nop\" = 0; ");
    return 1;
}

static int loop_begin(jt_t *t, char *label, const char *update)
{
    if (t->depth == sizeof(t->loops) / sizeof(t->loops[0])) return jfail(t, "loops nested too deep");
    t->labels++;
    sprintf(label, "\"#L%d\"", t->labels);
    t->loops[t->depth].label = t->labels;
    t->loops[t->depth].update = update ? db_copy(t->db, update, strlen(update)) : NULL;
    t->loops[t->depth].broken = t->loops[t->depth].continued = 0;
    t->depth++;
    return 1;
}

/* A condition that is the constant true, as ( true ) at the cursor: a
 * loop of it ends only by a break. */
static int constant_true(const jt_t *t)
{
    return jis(t, t->at, "(") && jis(t, t->at + 1, "true") && jis(t, t->at + 2, ")");
}

static void loop_end(jt_t *t)
{
    t->depth--;
    db_free(t->db, t->loops[t->depth].update);
}

static int condition(jt_t *t, jexpr_t *e)
{
    jexpr_init(t, e);
    if (!jexpect(t, "(") || !expression(t, e) || !jexpect(t, ")")) {
        jexpr_free(e);
        return 0;
    }
    return 1;
}

static int for_statement(jt_t *t)
{
    jtype_t type;
    char label[24];
    size_t mark;
    if (!jexpect(t, "(")) return 0;
    t->scope++;
    mark = t->at;
    if (declaration_start(t, &type) && jis(t, t->at + 1, ":")) {
        /* for (T x : collection): FOR over its elements in order. */
        char name[64], number[24];
        jexpr_t of;
        jvar_t *v;
        jtype_t element;
        if (!jname(t, name) || !jexpect(t, ":")) return 0;
        jexpr_init(t, &of);
        if (!expression(t, &of) || !jexpect(t, ")")) {
            jexpr_free(&of);
            return 0;
        }
        if (of.type.kind == 'E' || (of.type.kind != 'L' && of.type.kind != 'S' && of.type.kind != 'M')) {
            jexpr_free(&of);
            return jfail(t, "for-each loop over a list, a set, a map's keySet(), values() or entrySet()");
        }
        if (!loop_begin(t, label, NULL)) {
            jexpr_free(&of);
            return 0;
        }
        sprintf(number, "%d", t->labels);
        if (of.type.kind == 'M') {
            /* entrySet(): each key with its value. */
            jtype_t keys, values;
            char made[DB_CQL_TYPE_SIZE + 8], ksql[DB_CQL_TYPE_SIZE], vsql[DB_CQL_TYPE_SIZE];
            if (!part_of(t, &of.type, 'e', &keys) || !part_of(t, &of.type, 'v', &values)) {
                jexpr_free(&of);
                return 0;
            }
            sprintf(made, "set<%.180s>", keys.cql);
            jtype_set(&keys, 'S', made);
            sprintf(made, "list<%.180s>", values.cql);
            jtype_set(&values, 'L', made);
            if (!jsql(t, &keys, ksql) || !jsql(t, &values, vsql)) {
                jexpr_free(&of);
                return 0;
            }
            jtype_set(&element, 'E', of.type.cql);
            v = jdeclare(t, name, &element, 1);
            if (!v) {
                jexpr_free(&of);
                return 0;
            }
            emit(t, label);
            emit(t, ": FOR \"#r");
            emit(t, number);
            emit(t, "\" AS SELECT \"#k\" AS ");
            v->sql[strlen(v->sql) - 1] = '\0';
            emit(t, v->sql);
            emit(t, "#k\", \"#v\" AS ");
            emit(t, v->sql);
            emit(t, "#v\" FROM UNNEST(cql_map_part(");
            emit(t, jtext(&of));
            emit(t, ", 1, ");
            db_sql_text_literal(&t->out, of.type.cql, strlen(of.type.cql));
            emit(t, ", CAST(NULL AS ");
            emit(t, ksql);
            emit(t, ")), cql_map_part(");
            emit(t, jtext(&of));
            emit(t, ", 2, ");
            db_sql_text_literal(&t->out, of.type.cql, strlen(of.type.cql));
            emit(t, ", CAST(NULL AS ");
            emit(t, vsql);
            emit(t, "))) WITH ORDINALITY AS \"#t");
            emit(t, number);
            emit(t, "\"(\"#k\", \"#v\", \"#o\") ORDER BY \"#o\" DO ");
            strcat(v->sql, "\"");
        } else {
            if (!part_of(t, &of.type, 'e', &element)) {
                jexpr_free(&of);
                return 0;
            }
            v = jdeclare(t, name, &element, 1);
            if (!v) {
                jexpr_free(&of);
                return 0;
            }
            emit(t, label);
            emit(t, ": FOR \"#r");
            emit(t, number);
            emit(t, "\" AS SELECT \"#e\" AS ");
            emit(t, v->sql);
            emit(t, " FROM UNNEST(");
            emit(t, jtext(&of));
            emit(t, ") WITH ORDINALITY AS \"#t");
            emit(t, number);
            emit(t, "\"(\"#e\", \"#o\") ORDER BY \"#o\" DO ");
        }
        jexpr_free(&of);
        if (!body(t)) return 0;
        emit(t, "END FOR ");
        emit(t, label);
        emit(t, "; ");
        loop_end(t);
        t->completes = 1;
    } else {
        /* for (init; condition; update): a WHILE, the update before its
         * end and before each continue. */
        jexpr_t cond;
        db_sql_text_t saved, update;
        int forever;
        t->at = mark;
        if (!jpeek(t, ";")) {
            if (declaration_start(t, &type)) {
                if (!declaration(t, &type)) return 0;
            } else {
                for (;;) {
                    if (!simple_statement(t)) return 0;
                    if (!jtake(t, ",")) break;
                }
            }
        }
        if (!jexpect(t, ";")) return 0;
        jexpr_init(t, &cond);
        forever = jpeek(t, ";") || (jis(t, t->at, "true") && jis(t, t->at + 1, ";"));
        if (jpeek(t, ";")) db_sql_put(&cond.sql, "TRUE");
        else if (!expression(t, &cond)) {
            jexpr_free(&cond);
            return 0;
        }
        if (!jexpect(t, ";")) {
            jexpr_free(&cond);
            return 0;
        }
        /* The update, made apart. */
        saved = t->out;
        memset(&t->out, 0, sizeof(t->out));
        t->out.db = t->db;
        while (!jpeek(t, ")") && !t->failed) {
            if (!simple_statement(t)) break;
            if (!jtake(t, ",")) break;
        }
        update = t->out;
        t->out = saved;
        if (t->failed || !jexpect(t, ")") || !loop_begin(t, label, update.data ? update.data : "")) {
            db_free(t->db, update.data);
            jexpr_free(&cond);
            return 0;
        }
        db_free(t->db, update.data);
        emit(t, label);
        emit(t, ": WHILE ");
        emit(t, jtext(&cond));
        emit(t, " DO ");
        jexpr_free(&cond);
        if (!body(t)) return 0;
        emit(t, t->loops[t->depth - 1].update ? t->loops[t->depth - 1].update : "");
        emit(t, "END WHILE ");
        emit(t, label);
        emit(t, "; ");
        t->completes = !forever || t->loops[t->depth - 1].broken;
        loop_end(t);
    }
    t->scope--;
    scope_end(t);
    return 1;
}

static int statement(jt_t *t)
{
    jtype_t type;
    if (t->failed) return 0;
    /* Most statements can complete normally; those that cannot say so. */
    t->completes = 1;
    if (jtake(t, ";")) return 1;
    if (jtake(t, "{")) return block_body(t);
    if (jtake(t, "if")) {
        jexpr_t cond;
        int then;
        if (!condition(t, &cond)) return 0;
        emit(t, "IF ");
        emit(t, jtext(&cond));
        emit(t, " THEN ");
        jexpr_free(&cond);
        if (!body(t)) return 0;
        then = t->completes;
        t->completes = 1;
        if (jtake(t, "else")) {
            emit(t, "ELSE ");
            if (!body(t)) return 0;
            t->completes = then || t->completes;
        }
        emit(t, "END IF; ");
        return 1;
    }
    if (jtake(t, "while")) {
        jexpr_t cond;
        char label[24];
        int forever;
        forever = constant_true(t);
        if (!condition(t, &cond) || !loop_begin(t, label, NULL)) return 0;
        emit(t, label);
        emit(t, ": WHILE ");
        emit(t, jtext(&cond));
        emit(t, " DO ");
        jexpr_free(&cond);
        if (!body(t)) return 0;
        emit(t, "END WHILE ");
        emit(t, label);
        emit(t, "; ");
        t->completes = !forever || t->loops[t->depth - 1].broken;
        loop_end(t);
        return 1;
    }
    if (jtake(t, "do")) {
        jexpr_t cond;
        char label[24];
        int forever, completes;
        if (!loop_begin(t, label, NULL)) return 0;
        emit(t, label);
        emit(t, ": REPEAT ");
        if (!body(t) || !jexpect(t, "while")) return 0;
        completes = t->completes || t->loops[t->depth - 1].continued;
        forever = constant_true(t);
        if (!condition(t, &cond)) return 0;
        emit(t, "UNTIL NOT (");
        emit(t, jtext(&cond));
        emit(t, ") END REPEAT ");
        emit(t, label);
        emit(t, "; ");
        jexpr_free(&cond);
        t->completes = t->loops[t->depth - 1].broken || (completes && !forever);
        loop_end(t);
        return jexpect(t, ";");
    }
    if (jtake(t, "for")) return for_statement(t);
    if (jtake(t, "break") || jpeek(t, "continue")) {
        char label[24];
        int iterate;
        iterate = jtake(t, "continue");
        if (!t->depth) return jfail(t, iterate ? "continue outside of loop" : "break outside switch or loop");
        if (iterate) t->loops[t->depth - 1].continued = 1;
        else t->loops[t->depth - 1].broken = 1;
        t->completes = 0;
        sprintf(label, "\"#L%d\"", t->loops[t->depth - 1].label);
        if (iterate && t->loops[t->depth - 1].update) emit(t, t->loops[t->depth - 1].update);
        emit(t, iterate ? "ITERATE " : "LEAVE ");
        emit(t, label);
        emit(t, "; ");
        return jexpect(t, ";");
    }
    if (jtake(t, "return")) {
        jexpr_t e;
        jexpr_init(t, &e);
        if (jpeek(t, ";")) return jfail(t, "missing return value");
        if (!expression(t, &e) || !jconvert(t, &e, &t->returns)) {
            jexpr_free(&e);
            return 0;
        }
        emit(t, "RETURN ");
        emit(t, jtext(&e));
        emit(t, "; ");
        jexpr_free(&e);
        t->completes = 0;
        return jexpect(t, ";");
    }
    if (jtake(t, "throw")) {
        /* throw new SomeException("..."): Cassandra's failure, its text. */
        char name[64];
        jexpr_t args[2];
        size_t count;
        if (!jexpect(t, "new") || !jname(t, name)) return 0;
        while (jtake(t, ".")) if (!jname(t, name)) return 0;
        if (!call_args(t, args, 2, &count)) return 0;
        emit(t, "SIGNAL SQLSTATE '38000' SET MESSAGE_TEXT = ");
        {
            db_sql_text_t head;
            memset(&head, 0, sizeof(head));
            head.db = t->db;
            db_sql_put(&head, "execution of '");
            db_sql_put(&head, t->display ? t->display : "");
            db_sql_put(&head, "' failed: java.lang.");
            db_sql_put(&head, name);
            if (count) db_sql_put(&head, ": ");
            db_sql_text_literal(&t->out, head.data ? head.data : "", head.size);
            db_free(t->db, head.data);
        }
        if (count) {
            as_text(t, &args[0]);
            emit(t, " || ");
            emit(t, jtext(&args[0]));
        }
        emit(t, "; ");
        args_free(args, count);
        t->completes = 0;
        return jexpect(t, ";");
    }
    if (jpeek(t, "switch") || jpeek(t, "try") || jpeek(t, "synchronized") || jpeek(t, "class"))
        return jfail(t, "this statement is not supported in user-defined functions here");
    if (declaration_start(t, &type)) return declaration(t, &type) && jexpect(t, ";");
    if (t->failed) return 0;
    return simple_statement(t) && jexpect(t, ";");
}

/* ---- the translation ----------------------------------------------------------- */

/* The Java type a CQL type is in a UDF's source, as the Java compiler
 * names it: the boxed numbers, String, List<Integer>, TupleValue. */
static void java_name(const char *cql, char *out, size_t room)
{
    static const char *const names[][2] = {
        {"int", "Integer"}, {"bigint", "Long"}, {"counter", "Long"}, {"smallint", "Short"}, {"tinyint", "Byte"},
        {"float", "Float"}, {"double", "Double"}, {"decimal", "BigDecimal"}, {"varint", "BigInteger"},
        {"boolean", "Boolean"}, {"text", "String"}, {"varchar", "String"}, {"ascii", "String"},
        {"uuid", "UUID"}, {"timeuuid", "UUID"}, {"timestamp", "Date"}, {"date", "LocalDate"}, {"time", "Long"},
        {"blob", "ByteBuffer"}, {"duration", "Duration"}, {"inet", "InetAddress"}
    };
    char head[16];
    size_t i, n, depth;
    const char *open, *end, *p;
    out[0] = '\0';
    if (room < 32) return;
    while (*cql == ' ') cql++;
    open = strchr(cql, '<');
    n = open ? (size_t)(open - cql) : strlen(cql);
    while (n && cql[n - 1] == ' ') n--;
    if (n >= sizeof(head)) n = sizeof(head) - 1;
    memcpy(head, cql, n);
    head[n] = '\0';
    for (i = 0; head[i]; i++) head[i] = (char)tolower((unsigned char)head[i]);
    if (!open) {
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
            if (!strcmp(head, names[i][0])) {
                strcpy(out, names[i][1]);
                return;
            }
        strcpy(out, "UDTValue");
        return;
    }
    if (!strcmp(head, "frozen")) {
        char inner[DB_CQL_TYPE_SIZE];
        end = strrchr(open, '>');
        n = end ? (size_t)(end - open - 1) : 0;
        if (n >= sizeof(inner)) n = sizeof(inner) - 1;
        memcpy(inner, open + 1, n);
        inner[n] = '\0';
        java_name(inner, out, room);
        return;
    }
    if (!strcmp(head, "tuple")) {
        strcpy(out, "TupleValue");
        return;
    }
    if (strcmp(head, "list") && strcmp(head, "set") && strcmp(head, "map")) {
        strcpy(out, "Object");
        return;
    }
    strcpy(out, !strcmp(head, "list") ? "List<" : !strcmp(head, "set") ? "Set<" : "Map<");
    /* The parameters, split at the top level's commas. */
    p = open + 1;
    depth = 0;
    for (;;) {
        char part[DB_CQL_TYPE_SIZE], java[DB_CQL_TYPE_SIZE + 64];
        const char *q;
        for (q = p; *q && (depth || (*q != ',' && *q != '>')); q++) {
            if (*q == '<') depth++;
            else if (*q == '>') depth--;
        }
        n = (size_t)(q - p);
        if (n >= sizeof(part)) n = sizeof(part) - 1;
        memcpy(part, p, n);
        part[n] = '\0';
        java_name(part, java, sizeof(java));
        if (strlen(out) + strlen(java) + 3 < room) strcat(out, java);
        if (*q != ',') break;
        if (strlen(out) + 3 < room) strcat(out, ", ");
        p = q + 1;
    }
    if (strlen(out) + 2 < room) strcat(out, ">");
}

db_status_t db_cql_udf_translate(db_t *db, const char *display, const char *body, size_t n, size_t count,
                                 char *const *names, char *const *types, const char *returns,
                                 db_cql_describe_t describe, void *user, char **out, char *message, size_t room)
{
    jt_t t;
    size_t i;
    db_status_t status;
    memset(&t, 0, sizeof(t));
    t.db = db;
    t.display = display;
    t.src = body;
    t.n = n;
    t.describe = describe;
    t.user = user;
    t.message = message;
    t.message_room = room;
    t.decl.db = db;
    t.out.db = db;
    *out = NULL;
    if (room) message[0] = '\0';
    status = DB_OK;
    if (!jlex(&t)) status = t.failed ? DB_SYNTAX : db_alloc_error(db);
    if (status == DB_OK && !jtype_of(&t, returns, &t.returns)) {
        jfail(&t, "the return type is not one a Java function has here");
        status = DB_SYNTAX;
    }
    /* The arguments: the function's own SQL parameters. */
    for (i = 0; status == DB_OK && i < count; i++) {
        jtype_t type;
        jvar_t *v;
        if (!jtype_of(&t, types[i], &type)) {
            jfail(&t, "an argument of a type a Java function has not here");
            status = DB_SYNTAX;
            break;
        }
        v = jdeclare(&t, names[i], &type, 2);
        if (!v) status = t.failed ? DB_SYNTAX : db_alloc_error(db);
    }
    db_sql_put(&t.decl, "DECLARE \"#nop\" INTEGER; ");
    t.scope = 1;
    if (status == DB_OK && statements(&t) && jcur(&t)->kind != J_END) (void)jfail(&t, "Syntax error on token \"}\"");
    if (status == DB_OK && !t.failed && t.completes) {
        /* The body's end is reachable, without a value: Java's error. */
        char java[DB_CQL_TYPE_SIZE + 64], text[DB_CQL_TYPE_SIZE + 160];
        java_name(t.returns.cql, java, sizeof(java));
        sprintf(text, "Java source compilation failed:\nThis method must return a result of type %.300s", java);
        if (room) {
            strncpy(message, text, room - 1);
            message[room - 1] = '\0';
        }
        t.failed = 1;
    }
    /* SQL/PSM wants a RETURN in a function: one that is not reached. */
    emit(&t, "RETURN NULL; ");
    if (status == DB_OK && t.failed) status = DB_SYNTAX;
    if (status == DB_OK && (t.decl.failed || t.out.failed)) status = db_alloc_error(db);
    if (status == DB_OK) {
        db_sql_text_t b;
        memset(&b, 0, sizeof(b));
        b.db = db;
        db_sql_add(&b, t.decl.data ? t.decl.data : "", t.decl.size);
        db_sql_add(&b, t.out.data ? t.out.data : "", t.out.size);
        if (b.failed) status = db_alloc_error(db);
        else *out = b.data;
        if (status != DB_OK) db_free(db, b.data);
    }
    while (t.depth) loop_end(&t);
    db_free(db, t.decl.data);
    db_free(db, t.out.data);
    db_free(db, t.vars);
    db_free(db, t.tok);
    return status;
}

/* ---- the functions and aggregates CQL made ------------------------------------- */

/* A CQL function is an SQL function whose body starts with its CQL
 * definition as JSON in a comment: BEGIN ATOMIC /\*cql {...}*\/, its
 * strings' / and * escaped so the comment holds (db_cql_json_string).
 * Dumps keep it as they keep the body. */
#define CQL_MARK "/*cql {"

static const char *json_space(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

/* A JSON string at *p, unescaped into out (room bytes) or into an owned
 * copy (*owned); 0 when it is none or too long. */
/* A JSON string at *p into out (room) or a copy (owned): 1, 0 when it is
 * none, -1 when memory ran out. */
static int json_string(db_t *db, const char **p, char *out, size_t room, char **owned)
{
    const char *s;
    db_sql_text_t b;
    s = json_space(*p);
    if (*s != '"') return 0;
    memset(&b, 0, sizeof(b));
    b.db = db;
    for (s++; *s && *s != '"'; s++) {
        char ch;
        ch = *s;
        if (ch == '\\') {
            s++;
            switch (*s) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'u': {
                unsigned long c;
                char hex[5], utf[3];
                size_t len;
                if (!s[1] || !s[2] || !s[3] || !s[4]) {
                    db_free(db, b.data);
                    return 0;
                }
                memcpy(hex, s + 1, 4);
                hex[4] = '\0';
                c = strtoul(hex, NULL, 16);
                s += 4;
                if (c < 0x80) utf[0] = (char)c, len = 1;
                else if (c < 0x800) utf[0] = (char)(0xC0 | (c >> 6)), utf[1] = (char)(0x80 | (c & 0x3F)), len = 2;
                else {
                    utf[0] = (char)(0xE0 | (c >> 12));
                    utf[1] = (char)(0x80 | ((c >> 6) & 0x3F));
                    utf[2] = (char)(0x80 | (c & 0x3F));
                    len = 3;
                }
                db_sql_add(&b, utf, len);
                continue;
            }
            case '\0':
                db_free(db, b.data);
                return 0;
            default: ch = *s;
            }
        }
        db_sql_add(&b, &ch, 1);
    }
    if (*s != '"' || b.failed) {
        db_free(db, b.data);
        return b.failed ? -1 : 0;
    }
    *p = s + 1;
    if (owned) {
        *owned = b.data ? b.data : db_copy(db, "", 0);
        return *owned ? 1 : -1;
    }
    if (b.size >= room) {
        db_free(db, b.data);
        return 0;
    }
    memcpy(out, b.data ? b.data : "", b.size);
    out[b.size] = '\0';
    db_free(db, b.data);
    return 1;
}

/* The JSON of one function or aggregate: 1, 0 when the text holds none,
 * -1 when memory ran out. */
static int read_definition(db_t *db, const char *text, db_cql_udf_t *u)
{
    const char *p;
    int got;
    memset(u, 0, sizeof(*u));
    p = strstr(text, CQL_MARK);
    if (!p) return 0;
    p += strlen(CQL_MARK) - 1;
    p = json_space(p + 1);
    while (*p && *p != '}') {
        char key[24];
        if ((got = json_string(db, &p, key, sizeof(key), NULL)) <= 0) return got;
        p = json_space(p);
        if (*p != ':') return 0;
        p = json_space(p + 1);
        if (!strcmp(key, "names") || !strcmp(key, "types")) {
            size_t n;
            if (*p != '[') return 0;
            p = json_space(p + 1);
            n = 0;
            while (*p == '"') {
                if (n == DB_CQL_UDF_ARGS) return 0;
                got = json_string(db, &p, key[0] == 'n' ? u->names[n] : u->types[n],
                                  key[0] == 'n' ? sizeof(u->names[n]) : sizeof(u->types[n]), NULL);
                if (got <= 0) return got;
                n++;
                p = json_space(p);
                if (*p == ',') p = json_space(p + 1);
            }
            if (*p != ']') return 0;
            p++;
            if (key[0] == 't') u->count = n;
        } else if (!strcmp(key, "called")) {
            u->called = !strncmp(p, "true", 4);
            p += u->called ? 4 : 5;
        } else if (*p == 'n' && !strncmp(p, "null", 4)) p += 4;
        else {
            int ok;
            if (!strcmp(key, "kind")) {
                char kind[16];
                ok = json_string(db, &p, kind, sizeof(kind), NULL);
                u->aggregate = !strcmp(kind, "aggregate");
            } else if (!strcmp(key, "keyspace")) ok = json_string(db, &p, u->keyspace, sizeof(u->keyspace), NULL);
            else if (!strcmp(key, "name")) ok = json_string(db, &p, u->name, sizeof(u->name), NULL);
            else if (!strcmp(key, "returns")) ok = json_string(db, &p, u->returns, sizeof(u->returns), NULL);
            else if (!strcmp(key, "language")) ok = json_string(db, &p, u->language, sizeof(u->language), NULL);
            else if (!strcmp(key, "sfunc")) ok = json_string(db, &p, u->state_func, sizeof(u->state_func), NULL);
            else if (!strcmp(key, "stype")) ok = json_string(db, &p, u->state_type, sizeof(u->state_type), NULL);
            else if (!strcmp(key, "finalfunc")) ok = json_string(db, &p, u->final_func, sizeof(u->final_func), NULL);
            else if (!strcmp(key, "body")) ok = json_string(db, &p, NULL, 0, &u->body);
            else if (!strcmp(key, "initcond")) ok = json_string(db, &p, NULL, 0, &u->initcond);
            else {
                char *skip;
                ok = json_string(db, &p, NULL, 0, &skip);
                if (ok > 0) db_free(db, skip);
            }
            if (ok <= 0) return ok;
        }
        p = json_space(p);
        if (*p == ',') p = json_space(p + 1);
    }
    return u->name[0] != '\0';
}

static int compare_udfs(const void *a, const void *b)
{
    const db_cql_udf_t *x, *y;
    int order;
    size_t i;
    x = (const db_cql_udf_t *)a;
    y = (const db_cql_udf_t *)b;
    if ((order = strcmp(x->keyspace, y->keyspace)) != 0) return order;
    if ((order = strcmp(x->name, y->name)) != 0) return order;
    for (i = 0; i < x->count && i < y->count; i++)
        if ((order = strcmp(x->types[i], y->types[i])) != 0) return order;
    return x->count < y->count ? -1 : x->count > y->count;
}

void db_cql_udfs_free(db_t *db, db_cql_udf_t *list, size_t n)
{
    size_t i;
    for (i = 0; list && i < n; i++) {
        db_free(db, list[i].body);
        db_free(db, list[i].initcond);
    }
    db_free(db, list);
}

/* The functions and aggregates CQL made, sorted by keyspace, name and
 * argument types, into *out (owned, db_cql_udfs_free's) and *count; an
 * allocation's failure is the statement's (so a full budget is one). */
db_status_t db_cql_udfs(db_t *db, db_cql_udf_t **out, size_t *count)
{
    size_t cursor, n, room;
    const void *key;
    void *value;
    db_cql_udf_t *list;
    *out = NULL;
    *count = 0;
    list = NULL;
    n = room = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        db_cql_udf_t u;
        int got;
        t = *(db_table_t **)value;
        if (!db_is_function(t) || !strstr(t->view_text, CQL_MARK)) continue;
        got = read_definition(db, t->view_text, &u);
        if (got <= 0) {
            db_free(db, u.body);
            db_free(db, u.initcond);
            if (got < 0) {
                db_cql_udfs_free(db, list, n);
                return db_alloc_error(db);
            }
            continue;
        }
        if (strlen(t->name) >= sizeof(u.key)) {
            db_free(db, u.body);
            db_free(db, u.initcond);
            continue;
        }
        strcpy(u.key, t->name);
        if (n == room) {
            db_cql_udf_t *grown;
            room = room ? room * 2 : 8;
            grown = (db_cql_udf_t *)db_alloc(db, room * sizeof(db_cql_udf_t));
            if (!grown) {
                db_free(db, u.body);
                db_free(db, u.initcond);
                db_cql_udfs_free(db, list, n);
                return db_alloc_error(db);
            }
            if (n) memcpy(grown, list, n * sizeof(db_cql_udf_t));
            db_free(db, list);
            list = grown;
        }
        list[n++] = u;
    }
    if (n > 1) qsort(list, n, sizeof(db_cql_udf_t), compare_udfs);
    *out = list;
    *count = n;
    return DB_OK;
}

/* A string as a JSON string, each / written \/ and each * \u002a: no
 * comment starts or ends in it (SQL's comments nest). */
void db_cql_json_string(db_sql_text_t *b, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    db_sql_add(b, "\"", 1);
    for (i = 0; i < n; i++) {
        unsigned char ch;
        ch = (unsigned char)s[i];
        if (ch == '"' || ch == '\\' || ch == '/') {
            char pair[2];
            pair[0] = '\\';
            pair[1] = (char)ch;
            db_sql_add(b, pair, 2);
        } else if (ch == '\n') db_sql_add(b, "\\n", 2);
        else if (ch == '\t') db_sql_add(b, "\\t", 2);
        else if (ch == '\r') db_sql_add(b, "\\r", 2);
        else if (ch < 0x20 || ch == '*') {
            /* A * as \u002a too: no comment starts or ends in the text. */
            char escape[7];
            sprintf(escape, "\\u00%c%c", hex[ch >> 4], hex[ch & 15]);
            db_sql_add(b, escape, 6);
        } else db_sql_add(b, (const char *)&s[i], 1);
    }
    db_sql_add(b, "\"", 1);
}
