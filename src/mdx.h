/* Cubes over star schemas (cube.c) and the MDX that reads them (mdx.c,
 * mdx_eval.c). A cube names a fact table, its dimensions (a dimension
 * table joined on a key, or columns of the fact itself), their
 * hierarchies' levels and the measures, all as SQL expressions; MDX
 * reads it by SQL the engine runs with the session's privileges. */
#ifndef DB_MDX_H
#define DB_MDX_H

#include "internal.h"

#define MDX_MAX_HIERARCHIES 64     /* Measures included. */
#define MDX_MAX_LEVELS 16          /* A hierarchy's levels below its All member. */
#define MDX_MAX_KEYS 8             /* Columns of a dimension's join key. */
#define MDX_MAX_AXES 16
#define MDX_MAX_NAME 127           /* Bytes of a cube, dimension, level or measure name. */

/* ---- Memory: chunks of DSA arenas, freed together -------------------- */

typedef struct mdx_chunk {
    struct mdx_chunk *next;
    ds_arena_t arena;
} mdx_chunk_t;

typedef struct mdx_pool {
    db_t *db;
    mdx_chunk_t *chunks;
    size_t bytes;
} mdx_pool_t;

void mdx_pool_init(mdx_pool_t *p, db_t *db);
void *mdx_alloc(mdx_pool_t *p, size_t size);   /* Zeroed; NULL and the error set when out of memory. */
char *mdx_copy(mdx_pool_t *p, const char *text, size_t size);
void mdx_pool_free(mdx_pool_t *p);

/* ---- Tokens, for cube DDL (SQL's quoting) and MDX (brackets) ---------- */

enum {
    MT_END, MT_NAME, MT_QUOTED, MT_KEY, MT_NUMBER, MT_STRING, MT_LPAREN, MT_RPAREN, MT_LBRACE, MT_RBRACE,
    MT_LBRACKET, MT_RBRACKET, MT_COMMA, MT_DOT, MT_COLON, MT_SEMI, MT_PLUS, MT_MINUS, MT_STAR, MT_SLASH,
    MT_EQ, MT_NE, MT_LT, MT_GT, MT_LE, MT_GE, MT_CONCAT, MT_OP, MT_PARAM
};

typedef struct mdx_lex {
    db_t *db;
    mdx_pool_t *pool;
    const char *text;
    size_t size;
    size_t at;                     /* The next byte to read. */
    size_t base;                   /* Added to offsets in errors. */
    int sql;                       /* SQL's quoting: "name", no [name]. */
    int token;
    size_t start, end;             /* The token's bytes. */
    char *value;                   /* Names, keys, strings: unescaped; numbers: as written. */
    size_t length;
    int spaced;                    /* Space or a comment came before it. */
    db_status_t status;
} mdx_lex_t;

void mdx_lex_init(mdx_lex_t *l, db_t *db, mdx_pool_t *pool, const char *text, size_t size, int sql);
int mdx_next(mdx_lex_t *l);
int mdx_word(const mdx_lex_t *l, const char *word);
int mdx_take(mdx_lex_t *l, const char *word);
db_status_t mdx_syntax(mdx_lex_t *l, const char *message);
int mdx_same(const char *a, size_t an, const char *b, size_t bn);   /* ASCII case-insensitive. */

/* ---- Cube definitions (cube.c) -------------------------------------- */

/* A level's TYPE: what Ytd, Qtd, Mtd and Wtd look for. */
enum {
    MDX_LEVEL_REGULAR, MDX_LEVEL_YEARS, MDX_LEVEL_HALF_YEARS, MDX_LEVEL_QUARTERS, MDX_LEVEL_MONTHS,
    MDX_LEVEL_WEEKS, MDX_LEVEL_DAYS, MDX_LEVEL_HOURS, MDX_LEVEL_MINUTES, MDX_LEVEL_SECONDS
};
extern const char *const mdx_level_types[];

typedef struct mdx_level_def {
    char *name;
    char *key;                     /* SQL expressions over the dimension's relation. */
    char *caption;                 /* NULL: the key's text. */
    char *order;                   /* NULL: the key. */
    int type;                      /* MDX_LEVEL_*. */
} mdx_level_def_t;

typedef struct mdx_hier_def {
    char *name;
    size_t level_count;
    mdx_level_def_t levels[MDX_MAX_LEVELS];
} mdx_hier_def_t;

typedef struct mdx_dim_def {
    char *name;
    char *table;                   /* The dimension's relation as SQL; NULL: the fact's own columns. */
    size_t key_count;
    char *fact_keys[MDX_MAX_KEYS]; /* Quoted column names. */
    char *dim_keys[MDX_MAX_KEYS];
    size_t hier_count;
    mdx_hier_def_t *hiers;
} mdx_dim_def_t;

enum { MDX_ROLLUP_NONE, MDX_ROLLUP_SUM, MDX_ROLLUP_MIN, MDX_ROLLUP_MAX };

typedef struct mdx_measure_def {
    char *name;
    char *expr;                    /* An aggregate over the fact's columns. */
    int rollup;                    /* How values of disjoint cells combine. */
    char *argument;                /* x of SUM(x), MIN, MAX, AVG, COUNT; 1 for COUNT(*); else NULL. */
} mdx_measure_def_t;

typedef struct mdx_calc_def {
    char *name;
    char *formula;                 /* MDX, as CALCULATED MEASURE gave it. */
    long solve_order;
} mdx_calc_def_t;

/* AGGREGATE name (dimension[.hierarchy].level, ...): the facts grouped by
 * those levels (and the coarser ones of their hierarchies), the measures
 * that roll up beside them, kept as the incremental materialized view
 * "cube$name" that MDX reads in the fact table's place when it can. */
typedef struct mdx_agg_def {
    char *name;
    size_t count;
    char *dims[MDX_MAX_HIERARCHIES], *hiers[MDX_MAX_HIERARCHIES], *levels[MDX_MAX_HIERARCHIES];
    /* By a query's hierarchy number (1 the first dimension's first): the
     * levels kept, 0 none. */
    unsigned char depth[MDX_MAX_HIERARCHIES];
} mdx_agg_def_t;

typedef struct mdx_cube_def {
    char *name;
    char *fact;                    /* The fact relation as SQL. */
    size_t dim_count, measure_count, calc_count, agg_count;
    mdx_dim_def_t *dims;
    mdx_measure_def_t *measures;
    mdx_calc_def_t *calcs;         /* Calculated measures every query of the cube has. */
    mdx_agg_def_t *aggs;
    char *text;                    /* CREATE CUBE as it is kept. */
} mdx_cube_def_t;

/* The name of an aggregate's view: cube$aggregate, in public. */
void mdx_aggregate_view(const mdx_cube_def_t *c, const mdx_agg_def_t *a, char *out, size_t size);
/* Its query: "mdx$h<N>l<L>" for each level kept, "mdx$n" the facts,
 * "mdx$m<i>" each measure that rolls up, grouped by the levels. */
void mdx_aggregate_query(const mdx_cube_def_t *c, const mdx_agg_def_t *a, db_sql_text_t *b);

/* CREATE CUBE's text from after CUBE: into def (pool). if_not_exists set. */
db_status_t mdx_cube_parse(db_t *db, mdx_pool_t *pool, const char *text, size_t size, size_t base,
                           mdx_cube_def_t **out, int *if_not_exists);
/* The cube named so (ASCII case-insensitively), or DB_NOT_FOUND. */
db_status_t mdx_cube_load(db_t *db, mdx_pool_t *pool, const char *name, size_t length, mdx_cube_def_t **out);
/* SQL that names the identifier, quoted. */
void mdx_put_name(db_sql_text_t *b, const char *name);

/* ---- MDX syntax (mdx.c) ----------------------------------------------- */

enum {
    MN_NUMBER, MN_STRING, MN_NULL, MN_BOOL, MN_ID, MN_CALL, MN_UNARY, MN_BINARY, MN_SET, MN_TUPLE, MN_CASE,
    MN_MISSING                     /* An argument left out: Descendants(m, , LEAVES). */
};

typedef struct mdx_seg {
    const char *name;              /* Unescaped. */
    size_t length;
    int quoted;                    /* [name]: never a function's name. */
    int key;                       /* &[key]. */
} mdx_seg_t;

typedef struct mdx_node {
    int kind;
    int op;                        /* MN_UNARY, MN_BINARY: MT_*, or MDX_OP_* below. */
    size_t at;                     /* Its offset in the text. */
    const char *text;              /* MN_NUMBER as written, MN_STRING, MN_CALL's name. */
    size_t length;
    double number;
    long integer;
    int integral;                  /* MN_NUMBER: an integer that fits a long. */
    int boolean;
    mdx_seg_t *segs;               /* MN_ID. */
    size_t seg_count;
    struct mdx_node **args;        /* MN_CALL: a method's object first; MN_CASE: operand, when, then, ..., else. */
    size_t arg_count;
    int fn;                        /* MN_CALL: MDX_F_*. */
    int method;                    /* MN_CALL written as object.Name or object.Name(...). */
    int case_operand, case_else;   /* MN_CASE. */
} mdx_node_t;

enum { MDX_OP_AND = 100, MDX_OP_OR, MDX_OP_XOR, MDX_OP_NOT, MDX_OP_IS };

/* Functions, methods and properties MDX reads. */
enum {
    MDX_F_MEMBERS, MDX_F_ALLMEMBERS, MDX_F_CHILDREN, MDX_F_PARENT, MDX_F_CURRENTMEMBER, MDX_F_DEFAULTMEMBER,
    MDX_F_FIRSTCHILD, MDX_F_LASTCHILD, MDX_F_FIRSTSIBLING, MDX_F_LASTSIBLING, MDX_F_SIBLINGS,
    MDX_F_PREVMEMBER, MDX_F_NEXTMEMBER, MDX_F_LAG, MDX_F_LEAD, MDX_F_ANCESTOR, MDX_F_ANCESTORS, MDX_F_ASCENDANTS,
    MDX_F_DESCENDANTS, MDX_F_COUSIN, MDX_F_PARALLELPERIOD, MDX_F_OPENINGPERIOD, MDX_F_CLOSINGPERIOD,
    MDX_F_PERIODSTODATE, MDX_F_LASTPERIODS, MDX_F_LEVEL, MDX_F_LEVELS, MDX_F_HIERARCHY, MDX_F_DIMENSION,
    MDX_F_NAME, MDX_F_CAPTION, MDX_F_UNIQUENAME, MDX_F_ORDINAL, MDX_F_VALUE, MDX_F_MEMBERVALUE, MDX_F_KEY,
    MDX_F_PROPERTIES, MDX_F_ITEM, MDX_F_COUNT, MDX_F_CROSSJOIN, MDX_F_NONEMPTYCROSSJOIN, MDX_F_UNION,
    MDX_F_EXCEPT, MDX_F_INTERSECT, MDX_F_DISTINCT, MDX_F_HIERARCHIZE, MDX_F_ORDER, MDX_F_TOPCOUNT,
    MDX_F_BOTTOMCOUNT, MDX_F_TOPSUM, MDX_F_BOTTOMSUM, MDX_F_TOPPERCENT, MDX_F_BOTTOMPERCENT, MDX_F_FILTER,
    MDX_F_HEAD, MDX_F_TAIL, MDX_F_SUBSET, MDX_F_NONEMPTY, MDX_F_GENERATE, MDX_F_EXTRACT,
    MDX_F_DRILLDOWNLEVEL, MDX_F_DRILLDOWNMEMBER, MDX_F_ADDCALCULATEDMEMBERS, MDX_F_STRIPCALCULATEDMEMBERS,
    MDX_F_STRTOSET, MDX_F_STRTOMEMBER, MDX_F_STRTOTUPLE, MDX_F_STRTOVALUE, MDX_F_SETTOSTR, MDX_F_TUPLETOSTR,
    MDX_F_SUM, MDX_F_AVG, MDX_F_MIN, MDX_F_MAX, MDX_F_MEDIAN, MDX_F_AGGREGATE, MDX_F_VAR, MDX_F_VARP,
    MDX_F_STDEV, MDX_F_STDEVP, MDX_F_RANK, MDX_F_IIF, MDX_F_ISEMPTY, MDX_F_COALESCEEMPTY, MDX_F_ISLEAF,
    MDX_F_ISANCESTOR, MDX_F_ISSIBLING, MDX_F_ISGENERATION, MDX_F_ABS, MDX_F_ROUND, MDX_F_INT, MDX_F_SQRT,
    MDX_F_POWER, MDX_F_EXP, MDX_F_LN, MDX_F_LEN, MDX_F_LEFT, MDX_F_RIGHT, MDX_F_MID, MDX_F_UCASE,
    MDX_F_LCASE, MDX_F_TRIM, MDX_F_INSTR, MDX_F_CSTR, MDX_F_CDBL, MDX_F_CINT, MDX_F_YTD,
    MDX_F_CURRENT, MDX_F_CURRENTORDINAL, MDX_F_DATAMEMBER, MDX_F_QTD, MDX_F_MTD, MDX_F_WTD,
    MDX_F_CORRELATION, MDX_F_COVARIANCE, MDX_F_COVARIANCEN, MDX_F_LINREGINTERCEPT, MDX_F_LINREGSLOPE,
    MDX_F_LINREGR2, MDX_F_LINREGVARIANCE, MDX_F_LINREGPOINT, MDX_F_DISTINCTCOUNT, MDX_F_DRILLDOWNLEVELTOP,
    MDX_F_DRILLDOWNLEVELBOTTOM, MDX_F_DRILLDOWNMEMBERTOP, MDX_F_DRILLDOWNMEMBERBOTTOM, MDX_F_DRILLUPLEVEL,
    MDX_F_DRILLUPMEMBER, MDX_F_TOGGLEDRILLSTATE, MDX_F_EXISTS, MDX_F_UNORDER, MDX_F_VALIDMEASURE, MDX_F_USERNAME,
    MDX_F_ERROR, MDX_F_LINKMEMBER, MDX_F_LEAVES, MDX_F_ROOT,
    MDX_F_NAMED_CHILD               /* object.[name] after a function: the child named so. */
};

/* A function's name and arguments (mdx.c). */
typedef struct mdx_function {
    const char *name;
    int fn;
    unsigned char min, max;        /* Arguments, a method's object included. */
    unsigned char property;        /* Callable as object.Name without parentheses. */
} mdx_function_t;
const mdx_function_t *mdx_function(const char *name, size_t length);

typedef struct mdx_with {
    int set;                       /* WITH SET (else MEMBER). */
    mdx_seg_t *segs;               /* Its name as written. */
    size_t seg_count;
    mdx_node_t *formula;
    long solve_order;
    size_t at;
} mdx_with_t;

typedef struct mdx_axis {
    mdx_node_t *set;
    int non_empty;
    size_t at;
} mdx_axis_t;

typedef struct mdx_query {
    mdx_pool_t pool;               /* Everything the query holds. */
    char *text;
    mdx_cube_def_t *cube;
    mdx_with_t *withs;
    size_t with_count;
    mdx_axis_t axes[MDX_MAX_AXES];
    size_t axis_count;
    mdx_node_t *slicer;
    int explain;                   /* EXPLAIN: the SQL it runs, not its cells. */
    int drillthrough;              /* DRILLTHROUGH: the fact rows under its one cell. */
    long max_rows;                 /* DRILLTHROUGH MAXROWS; 0 none. */
    mdx_node_t **returns;          /* DRILLTHROUGH RETURN: levels and measures. */
    size_t return_count;
    size_t cube_withs;             /* withs[0..cube_withs): the cube's CALCULATED MEASUREs. */
    struct mdx_query *sub;         /* FROM (SELECT ...): the subselect whose axes are the cube's space. */
} mdx_query_t;

/* Parse text as an MDX query against the cube it names. */
db_status_t mdx_parse_query(db_t *db, const char *text, size_t size, mdx_query_t **out);
/* An expression, a set or a tuple's text as StrToSet and its kind read it. */
db_status_t mdx_parse_expression(db_t *db, mdx_pool_t *pool, const char *text, size_t size, mdx_node_t **out);
void mdx_query_free(db_t *db, mdx_query_t *q);

/* ---- Evaluation (mdx_eval.c) ------------------------------------------ */

/* Run the query: its rows into the statement's result set. */
db_status_t mdx_run(db_stmt_t *s, mdx_query_t *q);

#endif
