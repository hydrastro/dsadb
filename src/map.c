/* Hash maps whose structure a spec chooses: one of DSA's seven backends
 * (internal.h has the spec's grammar), dispatched by kind. The engine's
 * maps all go through here, so every role (UNIQUE keys, secondary
 * indexes, hash joins, GROUP BY, DISTINCT) can take any backend its
 * guarantees allow, with that backend's own tuning. */
#include "internal.h"

#include <ctype.h>
#include <stdio.h>
#include <dsa/structures/map_iface.h>

static const char *const kinds[DB_MAP_KINDS] = {
    "swiss", "robin_hood", "cuckoo", "open", "coalesced", "linear", "extendible"
};

/* Each kind's parameters: their names, and the words a value may be (a
 * number otherwise, within lo..hi, in tenths when `tenths`). */
typedef struct param {
    const char *name;
    const char *const *words;       /* NULL: a number */
    int lo, hi, tenths;
} param_t;

/* A family of specs: maps or ordered views. */
typedef struct family {
    const char *const *kinds;
    int count;
    const param_t (*params)[3];
} family_t;

static const char *const probes[] = {"linear", "quadratic", "double", NULL};
static const char *const disciplines[] = {"fcfs", "lcfs", "robin_hood", NULL};
static const char *const insertions[] = {"late", "early", NULL};
static const char *const splits[] = {"load", "overflow", NULL};
static const char *const switches[] = {"off", "on", NULL};
static const char *const routers[] = {"pointer", "inline", NULL};

static const param_t map_params[DB_MAP_KINDS][3] = {
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}},
    {{"ways", NULL, 2, 4, 0}, {"slots", NULL, 1, 8, 0}, {"stash", NULL, 0, 120, 0}},
    {{"probe", probes, 0, 0, 0}, {"discipline", disciplines, 0, 0, 0}, {NULL, NULL, 0, 0, 0}},
    {{"insertion", insertions, 0, 0, 0}, {"address", NULL, 1, 100, 0}, {NULL, NULL, 0, 0, 0}},
    {{"split", splits, 0, 0, 0}, {"bucket", NULL, 1, 120, 0}, {"load", NULL, 1, 100, 0}},
    {{"bucket", NULL, 1, 120, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}}
};

static const char *const order_kinds[DB_ORDER_KINDS] = {
    "auto", "array", "ab", "weight_balanced", "randomized", "treap", "avl", "chromatic", "none"
};

/* Every ordered view's third parameter: how many of its index's columns
 * its pairs hold (index.c). */
#define KEYS {"keys", NULL, 1, DSADB_ORDER_KEYS_MAX, 0}

static const param_t order_params[DB_ORDER_KINDS][3] = {
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, KEYS},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, KEYS},
    {{"a", NULL, 2, 60, 0}, {"b", NULL, 3, 120, 0}, KEYS},
    {{"delta", NULL, 11, 127, 1}, {"gamma", NULL, 10, 126, 1}, KEYS},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, KEYS},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, KEYS},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, KEYS},
    {{"deferred", switches, 0, 0, 0}, {"routers", routers, 0, 0, 0}, KEYS},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}}
};

#undef KEYS

/* The schedulers concurrency_control chooses (concurrency.c), and the
 * ways deadlock_policy keeps waiting transactions from deadlocking. */
static const char *const scheduler_kinds[DB_CC_KINDS] = {"pessimistic", "optimistic", "adaptive"};
static const param_t scheduler_params[DB_CC_KINDS][3] = {
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}},
    {{"hot", NULL, 1, 120, 0}, {"window", NULL, 1, 120, 0}, {NULL, NULL, 0, 0, 0}}
};
static const char *const deadlock_kinds[DB_DEADLOCK_KINDS] = {"detect", "no_wait", "wait_die", "wound_wait"};
static const param_t deadlock_params[DB_DEADLOCK_KINDS][3] = {
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}},
    {{NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}, {NULL, NULL, 0, 0, 0}}
};

static const family_t maps = {kinds, DB_MAP_KINDS, map_params};
static const family_t orders = {order_kinds, DB_ORDER_KINDS, order_params};
static const family_t schedulers = {scheduler_kinds, DB_CC_KINDS, scheduler_params};
static const family_t deadlocks = {deadlock_kinds, DB_DEADLOCK_KINDS, deadlock_params};

const char *db_map_kind_name(int kind)
{
    return kind >= 0 && kind < DB_MAP_KINDS ? kinds[kind] : "?";
}

const char *db_order_kind_name(int kind)
{
    return kind >= 0 && kind < DB_ORDER_KINDS ? order_kinds[kind] : "?";
}

static int same(const char *a, size_t n, const char *word)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!word[i] || tolower((unsigned char)a[i]) != word[i]) return 0;
    return !word[n];
}

/* A word at text[*at...]: letters, digits, _, - and a decimal point. */
static size_t word_at(const char *text, size_t size, size_t *at)
{
    size_t start;
    while (*at < size && isspace((unsigned char)text[*at])) (*at)++;
    start = *at;
    while (*at < size && (isalnum((unsigned char)text[*at]) || text[*at] == '_' || text[*at] == '-' ||
                          text[*at] == '.'))
        (*at)++;
    return *at - start;
}

static void skip_space(const char *text, size_t size, size_t *at)
{
    while (*at < size && isspace((unsigned char)text[*at])) (*at)++;
}

/* A number of a parameter: digits, in tenths with one decimal digit. */
static int number_at(const char *text, size_t n, int tenths, long *out)
{
    size_t k;
    long v;
    int point, decimals;
    v = 0;
    point = decimals = 0;
    for (k = 0; k < n; k++) {
        if (text[k] == '.' && tenths && !point) {
            point = 1;
            continue;
        }
        if (!isdigit((unsigned char)text[k]) || v > 100000 || (point && ++decimals > 1)) return 0;
        v = v * 10 + (text[k] - '0');
    }
    if (tenths && !decimals) v *= 10;
    *out = v;
    return n > 0;
}

static int spec_parse(const family_t *f, const char *text, size_t size, long *out)
{
    size_t at, n, start;
    int kind, value[3], i, j;
    at = 0;
    n = word_at(text, size, &at);
    start = at - n;
    kind = -1;
    for (i = 0; i < f->count; i++)
        if (same(text + start, n, f->kinds[i])) kind = i;
    if (f == &maps && kind < 0 && same(text + start, n, "rh")) kind = DB_MAP_ROBIN_HOOD;
    if (f == &maps && kind < 0 && same(text + start, n, "linear_hash")) kind = DB_MAP_LINEAR;
    if (f == &orders && kind < 0 && (same(text + start, n, "wb") || same(text + start, n, "weight"))) kind = DB_ORDER_WB;
    if (f == &orders && kind < 0 && same(text + start, n, "rbst")) kind = DB_ORDER_RBST;
    if (f == &orders && kind < 0 && same(text + start, n, "sorted")) kind = DB_ORDER_ARRAY;
    if (kind < 0) return 0;
    value[0] = value[1] = value[2] = 0;
    skip_space(text, size, &at);
    if (at < size && text[at] == '(') {
        at++;
        for (;;) {
            skip_space(text, size, &at);
            if (at < size && text[at] == ')') break;
            n = word_at(text, size, &at);
            start = at - n;
            for (i = 0; i < 3 && !(f->params[kind][i].name && same(text + start, n, f->params[kind][i].name)); i++) {}
            if (i == 3 || !n) return 0;
            skip_space(text, size, &at);
            if (at >= size || text[at] != '=') return 0;
            at++;
            n = word_at(text, size, &at);
            start = at - n;
            if (!n) return 0;
            if (f->params[kind][i].words) {
                for (j = 0; f->params[kind][i].words[j] && !same(text + start, n, f->params[kind][i].words[j]); j++) {}
                if (!f->params[kind][i].words[j]) return 0;
                value[i] = j + 1;
            } else {
                long v;
                if (!number_at(text + start, n, f->params[kind][i].tenths, &v) || v < f->params[kind][i].lo ||
                    v > f->params[kind][i].hi)
                    return 0;
                /* A stash of 0 is a value of its own: stored plus one. */
                value[i] = f == &maps && kind == DB_MAP_CUCKOO && i == 2 ? (int)v + 1 : (int)v;
            }
            skip_space(text, size, &at);
            if (at < size && text[at] == ',') {
                at++;
                continue;
            }
            if (at < size && text[at] == ')') break;
            return 0;
        }
        at++;
    }
    skip_space(text, size, &at);
    if (at != size) return 0;
    if (f == &orders && kind == DB_ORDER_AB) {
        /* (a, b)-trees need 2 <= a and 2a - 1 <= b. */
        int a, b;
        a = value[0] ? value[0] : 4;
        b = value[1] ? value[1] : 8;
        if (2 * a - 1 > b) return 0;
    }
    if (f == &orders && kind == DB_ORDER_WB) {
        /* Weight balance needs 1 < delta and 1 <= gamma < delta. */
        int delta, gamma;
        delta = value[0] ? value[0] : 30;
        gamma = value[1] ? value[1] : 20;
        if (delta <= 10 || gamma < 10 || gamma >= delta) return 0;
    }
    *out = DB_MAP_SPEC(kind, value[0], value[1], value[2]);
    return 1;
}

static void spec_text(const family_t *f, long spec, char *out, size_t room)
{
    char text[160];
    int kind, i, v, any;
    kind = DB_MAP_KIND(spec);
    if (kind >= f->count) kind = 0;
    strcpy(text, f->kinds[kind]);
    any = 0;
    for (i = 0; i < 3; i++) {
        v = DB_MAP_PARAM(spec, i);
        if (!v || !f->params[kind][i].name) continue;
        strcat(text, any ? "," : "(");
        any = 1;
        strcat(text, f->params[kind][i].name);
        strcat(text, "=");
        if (f->params[kind][i].words) strcat(text, f->params[kind][i].words[v - 1]);
        else if (f->params[kind][i].tenths) sprintf(text + strlen(text), "%d.%d", v / 10, v % 10);
        else sprintf(text + strlen(text), "%d", f == &maps && kind == DB_MAP_CUCKOO && i == 2 ? v - 1 : v);
    }
    if (any) strcat(text, ")");
    if (!room) return;
    strncpy(out, text, room - 1);
    out[room - 1] = '\0';
}

int db_map_spec_parse(const char *text, size_t size, long *out)
{
    return spec_parse(&maps, text, size, out);
}

void db_map_spec_text(long spec, char *out, size_t room)
{
    spec_text(&maps, spec, out, room);
}

int db_order_spec_parse(const char *text, size_t size, long *out)
{
    return spec_parse(&orders, text, size, out);
}

void db_order_spec_text(long spec, char *out, size_t room)
{
    spec_text(&orders, spec, out, room);
}

int db_scheduler_spec_parse(const char *text, size_t size, long *out)
{
    return spec_parse(&schedulers, text, size, out);
}

void db_scheduler_spec_text(long spec, char *out, size_t room)
{
    spec_text(&schedulers, spec, out, room);
}

int db_deadlock_spec_parse(const char *text, size_t size, long *out)
{
    return spec_parse(&deadlocks, text, size, out);
}

void db_deadlock_spec_text(long spec, char *out, size_t room)
{
    spec_text(&deadlocks, spec, out, room);
}

/* The choices, for dsadb_structures: kind i of a family (0 maps, 1
 * orders, 2 schedulers, 3 deadlock policies), its name and its
 * parameters' text; 0 past the last. */
int db_spec_choice(int family, int i, const char **name, char *parameters, size_t room)
{
    const family_t *f;
    int k, w;
    char text[200];
    f = family == 3 ? &deadlocks : family == 2 ? &schedulers : family ? &orders : &maps;
    if (i < 0 || i >= f->count) return 0;
    *name = f->kinds[i];
    text[0] = '\0';
    for (k = 0; k < 3; k++) {
        const param_t *pm;
        pm = &f->params[i][k];
        if (!pm->name) continue;
        if (text[0]) strcat(text, ", ");
        strcat(text, pm->name);
        strcat(text, "=");
        if (pm->words)
            for (w = 0; pm->words[w]; w++) {
                if (w) strcat(text, "|");
                strcat(text, pm->words[w]);
            }
        else if (pm->tenths) sprintf(text + strlen(text), "%d.%d..%d.%d", pm->lo / 10, pm->lo % 10, pm->hi / 10,
                                     pm->hi % 10);
        else sprintf(text + strlen(text), "%d..%d", pm->lo, pm->hi);
    }
    strncpy(parameters, text, room - 1);
    parameters[room - 1] = '\0';
    return 1;
}

int db_map_spec_reserves(long spec)
{
    int kind;
    kind = DB_MAP_KIND(spec);
    /* Cuckoo hashing's room is a likelihood, not a promise: a key that
     * finds neither a chain of displacements nor a stash slot doubles the
     * table, which takes memory. */
    return kind == DB_MAP_SWISS || kind == DB_MAP_ROBIN_HOOD || kind == DB_MAP_OPEN;
}

ds_status_t db_map_init_spec(db_map_t *m, long spec, size_t key_size, size_t value_size, db_map_hash_fn hash,
                             db_map_equal_fn equal, void *user, ds_context_t *context)
{
    int p0, p1, p2;
    memset(m, 0, sizeof(*m));
    m->kind = DB_MAP_KIND(spec);
    m->spec = m->kind < DB_MAP_KINDS ? spec : 0;
    m->equal = equal;
    m->user = user;
    m->hash = hash;
    m->key_size = key_size;
    m->value_size = value_size;
    m->context = context;
    p0 = DB_MAP_PARAM(spec, 0);
    p1 = DB_MAP_PARAM(spec, 1);
    p2 = DB_MAP_PARAM(spec, 2);
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: {
        ds_rh_map_config_t c;
        ds_rh_map_config_init(&c);
        c.key_size = key_size; c.value_size = value_size; c.hash = hash; c.equal = equal; c.user = user;
        c.context = context;
        return ds_rh_map_init(&m->u.rh, &c, 0);
    }
    case DB_MAP_CUCKOO: {
        ds_cuckoo_map_config_t c;
        ds_cuckoo_map_config_init(&c);
        c.key_size = key_size; c.value_size = value_size; c.hash = hash; c.equal = equal; c.user = user;
        c.context = context;
        if (p0) c.ways = (unsigned int)p0;
        if (p1) c.slots = (unsigned int)p1;
        if (p2) c.stash = (size_t)(p2 - 1);
        return ds_cuckoo_map_init(&m->u.cuckoo, &c, 0);
    }
    case DB_MAP_OPEN: {
        ds_open_map_config_t c;
        ds_open_map_config_init(&c);
        c.key_size = key_size; c.value_size = value_size; c.hash = hash; c.equal = equal; c.user = user;
        c.context = context;
        if (p0 == 1) c.probe = ds_open_map_linear_probe();
        else if (p0 == 2) c.probe = ds_open_map_quadratic_probe();
        else if (p0 == 3) c.probe = ds_open_map_double_probe();
        if (p1 == 1) c.discipline = DS_OPEN_MAP_FCFS;
        else if (p1 == 2) c.discipline = DS_OPEN_MAP_LCFS;
        else if (p1 == 3) c.discipline = DS_OPEN_MAP_ROBIN_HOOD;
        return ds_open_map_init(&m->u.open, &c, 0);
    }
    case DB_MAP_COALESCED: {
        ds_coalesced_map_config_t c;
        ds_coalesced_map_config_init(&c);
        c.key_size = key_size; c.value_size = value_size; c.hash = hash; c.equal = equal; c.user = user;
        c.context = context;
        if (p0 == 1) c.policy = DS_COALESCED_LISCH;
        else if (p0 == 2) c.policy = DS_COALESCED_EISCH;
        if (p1) c.address_percent = (unsigned int)p1;
        return ds_coalesced_map_init(&m->u.coalesced, &c, 0);
    }
    case DB_MAP_LINEAR: {
        ds_linear_hash_map_config_t c;
        ds_linear_hash_map_config_init(&c);
        c.key_size = key_size; c.value_size = value_size; c.hash = hash; c.equal = equal; c.user = user;
        c.context = context;
        if (p0 == 1) c.split = DS_LINEAR_HASH_LOAD;
        else if (p0 == 2) c.split = DS_LINEAR_HASH_OVERFLOW;
        if (p1) c.bucket_capacity = (size_t)p1;
        if (p2) c.max_load = p2 / 100.0;
        /* Merging waits for the load to fall below a third of the split
         * load at most (DSA asks for less than half). */
        if (c.min_load >= c.max_load / 2) c.min_load = c.max_load / 3;
        return ds_linear_hash_map_init(&m->u.linear, &c);
    }
    case DB_MAP_EXTENDIBLE: {
        ds_extendible_hash_config_t c;
        ds_extendible_hash_config_init(&c);
        c.key_size = key_size; c.value_size = value_size; c.hash = hash; c.equal = equal; c.user = user;
        c.context = context;
        if (p0) c.bucket_capacity = (size_t)p0;
        return ds_extendible_hash_init(&m->u.extendible, &c);
    }
    default: {
        ds_swiss_map_config_t c;
        m->kind = DB_MAP_SWISS;
        ds_swiss_map_config_init(&c);
        c.key_size = key_size; c.value_size = value_size; c.hash = hash; c.equal = equal; c.user = user;
        c.context = context;
        return ds_swiss_map_init(&m->u.swiss, &c, 0);
    }
    }
}

void db_map_destroy(db_map_t *m)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: ds_rh_map_destroy(&m->u.rh); break;
    case DB_MAP_CUCKOO: ds_cuckoo_map_destroy(&m->u.cuckoo); break;
    case DB_MAP_OPEN: ds_open_map_destroy(&m->u.open); break;
    case DB_MAP_COALESCED: ds_coalesced_map_destroy(&m->u.coalesced); break;
    case DB_MAP_LINEAR: ds_linear_hash_map_destroy(&m->u.linear); break;
    case DB_MAP_EXTENDIBLE: ds_extendible_hash_destroy(&m->u.extendible); break;
    default: ds_swiss_map_destroy(&m->u.swiss); break;
    }
}

/* Cuckoo hashing cannot store more keys with one full hash than its
 * buckets and stash hold, nor extendible hashing more than a bucket's
 * capacity, at any size; the engine's hashes are 32 bits wide. A map
 * whose insertion fails moves its entries to a Swiss table, which takes
 * any number, and the insertion is tried there; 0 when that fails too
 * (memory is short), the map unchanged. */
static int degrade(db_map_t *m)
{
    ds_swiss_map_t swiss;
    ds_swiss_map_config_t c;
    size_t cursor;
    const void *key;
    void *value;
    if (m->kind != DB_MAP_CUCKOO && m->kind != DB_MAP_EXTENDIBLE) return 0;
    ds_swiss_map_config_init(&c);
    c.key_size = m->key_size; c.value_size = m->value_size; c.hash = m->hash; c.equal = m->equal; c.user = m->user;
    c.context = m->context;
    if (ds_swiss_map_init(&swiss, &c, 0) != DS_OK) return 0;
    if (ds_swiss_map_reserve(&swiss, db_map_size(m) + 1) != DS_OK) {
        ds_swiss_map_destroy(&swiss);
        return 0;
    }
    cursor = 0;
    while (db_map_next(m, &cursor, &key, &value))
        if (ds_swiss_map_insert(&swiss, key, value) != DS_OK) {
            ds_swiss_map_destroy(&swiss);
            return 0;
        }
    db_map_destroy(m);
    m->u.swiss = swiss;
    m->kind = DB_MAP_SWISS;
    return 1;
}

static ds_status_t put_once(db_map_t *m, const void *key, const void *value)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: return ds_rh_map_put(&m->u.rh, key, value);
    case DB_MAP_CUCKOO: return ds_cuckoo_map_put(&m->u.cuckoo, key, value);
    case DB_MAP_OPEN: return ds_open_map_put(&m->u.open, key, value);
    case DB_MAP_COALESCED: return ds_coalesced_map_put(&m->u.coalesced, key, value);
    case DB_MAP_LINEAR: return ds_linear_hash_map_put(&m->u.linear, key, value);
    case DB_MAP_EXTENDIBLE: return ds_extendible_hash_put(&m->u.extendible, key, value);
    default: return ds_swiss_map_put(&m->u.swiss, key, value);
    }
}

ds_status_t db_map_put(db_map_t *m, const void *key, const void *value)
{
    ds_status_t rc;
    rc = put_once(m, key, value);
    if (rc != DS_OK && rc != DS_EXISTS && degrade(m)) rc = put_once(m, key, value);
    return rc;
}

static ds_status_t insert_once(db_map_t *m, const void *key, const void *value)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: return ds_rh_map_insert(&m->u.rh, key, value);
    case DB_MAP_CUCKOO: return ds_cuckoo_map_insert(&m->u.cuckoo, key, value);
    case DB_MAP_OPEN: return ds_open_map_insert(&m->u.open, key, value);
    case DB_MAP_COALESCED: return ds_coalesced_map_insert(&m->u.coalesced, key, value);
    case DB_MAP_LINEAR: return ds_linear_hash_map_insert(&m->u.linear, key, value);
    case DB_MAP_EXTENDIBLE: return ds_extendible_hash_insert(&m->u.extendible, key, value);
    default: return ds_swiss_map_insert(&m->u.swiss, key, value);
    }
}

ds_status_t db_map_insert(db_map_t *m, const void *key, const void *value)
{
    ds_status_t rc;
    rc = insert_once(m, key, value);
    if (rc != DS_OK && rc != DS_EXISTS && degrade(m)) rc = insert_once(m, key, value);
    return rc;
}

static void *emplace_once(db_map_t *m, const void *key, bool *inserted)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: return ds_rh_map_emplace(&m->u.rh, key, inserted);
    case DB_MAP_CUCKOO: return ds_cuckoo_map_emplace(&m->u.cuckoo, key, inserted);
    case DB_MAP_OPEN: return ds_open_map_emplace(&m->u.open, key, inserted);
    case DB_MAP_COALESCED: return ds_coalesced_map_emplace(&m->u.coalesced, key, inserted);
    case DB_MAP_LINEAR: return ds_linear_hash_map_emplace(&m->u.linear, key, inserted);
    case DB_MAP_EXTENDIBLE: return ds_extendible_hash_emplace(&m->u.extendible, key, inserted);
    default: return ds_swiss_map_emplace(&m->u.swiss, key, inserted);
    }
}

void *db_map_emplace(db_map_t *m, const void *key, bool *inserted)
{
    void *slot;
    slot = emplace_once(m, key, inserted);
    if (!slot && degrade(m)) slot = emplace_once(m, key, inserted);
    return slot;
}

void *db_map_get(const db_map_t *m, const void *key)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: return ds_rh_map_get(&m->u.rh, key);
    case DB_MAP_CUCKOO: return ds_cuckoo_map_get(&m->u.cuckoo, key);
    case DB_MAP_OPEN: return ds_open_map_get(&m->u.open, key);
    case DB_MAP_COALESCED: return ds_coalesced_map_get(&m->u.coalesced, key);
    case DB_MAP_LINEAR: return ds_linear_hash_map_get(&m->u.linear, key);
    case DB_MAP_EXTENDIBLE: return ds_extendible_hash_get(&m->u.extendible, key);
    default: return ds_swiss_map_get(&m->u.swiss, key);
    }
}

bool db_map_contains(const db_map_t *m, const void *key)
{
    return db_map_get(m, key) != NULL;
}

ds_status_t db_map_remove(db_map_t *m, const void *key, void *out)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: return ds_rh_map_remove(&m->u.rh, key, out);
    case DB_MAP_CUCKOO: return ds_cuckoo_map_remove(&m->u.cuckoo, key, out);
    case DB_MAP_OPEN: return ds_open_map_remove(&m->u.open, key, out);
    case DB_MAP_COALESCED: return ds_coalesced_map_remove(&m->u.coalesced, key, out);
    case DB_MAP_LINEAR: return ds_linear_hash_map_remove(&m->u.linear, key, out);
    case DB_MAP_EXTENDIBLE: return ds_extendible_hash_remove(&m->u.extendible, key, out);
    default: return ds_swiss_map_remove(&m->u.swiss, key, out);
    }
}

void db_map_clear(db_map_t *m)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: ds_rh_map_clear(&m->u.rh); break;
    case DB_MAP_CUCKOO: ds_cuckoo_map_clear(&m->u.cuckoo); break;
    case DB_MAP_OPEN: ds_open_map_clear(&m->u.open); break;
    case DB_MAP_COALESCED: ds_coalesced_map_clear(&m->u.coalesced); break;
    case DB_MAP_LINEAR: ds_linear_hash_map_clear(&m->u.linear); break;
    case DB_MAP_EXTENDIBLE: ds_extendible_hash_clear(&m->u.extendible); break;
    default: ds_swiss_map_clear(&m->u.swiss); break;
    }
}

/* Linear and extendible hashing grow a bucket at a time and have no room
 * to promise: nothing to do (their roles take a failed insertion). */
ds_status_t db_map_reserve(db_map_t *m, size_t count)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: return ds_rh_map_reserve(&m->u.rh, count);
    case DB_MAP_CUCKOO: return ds_cuckoo_map_reserve(&m->u.cuckoo, count);
    case DB_MAP_OPEN: return ds_open_map_reserve(&m->u.open, count);
    case DB_MAP_COALESCED: case DB_MAP_LINEAR: case DB_MAP_EXTENDIBLE: return DS_OK;
    default: return ds_swiss_map_reserve(&m->u.swiss, count);
    }
}

void db_map_compact(db_map_t *m)
{
    if (m->kind == DB_MAP_SWISS) ds_swiss_map_compact(&m->u.swiss);
    else if (m->kind == DB_MAP_OPEN) ds_open_map_compact(&m->u.open);
}

size_t db_map_size(const db_map_t *m)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: return ds_rh_map_size(&m->u.rh);
    case DB_MAP_CUCKOO: return ds_cuckoo_map_size(&m->u.cuckoo);
    case DB_MAP_OPEN: return ds_open_map_size(&m->u.open);
    case DB_MAP_COALESCED: return ds_coalesced_map_size(&m->u.coalesced);
    case DB_MAP_LINEAR: return ds_linear_hash_map_size(&m->u.linear);
    case DB_MAP_EXTENDIBLE: return ds_extendible_hash_size(&m->u.extendible);
    default: return ds_swiss_map_size(&m->u.swiss);
    }
}

/* Linear and extendible hashing's cursors are two numbers: DSA's map
 * interface packs them into one, as it does for its own adapters. */
bool db_map_next(const db_map_t *m, size_t *cursor, const void **key, void **value)
{
    switch (m->kind) {
    case DB_MAP_ROBIN_HOOD: return ds_rh_map_next(&m->u.rh, cursor, key, value);
    case DB_MAP_CUCKOO: return ds_cuckoo_map_next(&m->u.cuckoo, cursor, key, value);
    case DB_MAP_OPEN: return ds_open_map_next(&m->u.open, cursor, key, value);
    case DB_MAP_COALESCED: return ds_coalesced_map_next(&m->u.coalesced, cursor, key, value);
    case DB_MAP_LINEAR: return ds_map_linear_hash_ops()->next(&m->u.linear, cursor, key, value);
    case DB_MAP_EXTENDIBLE: return ds_map_extendible_ops()->next(&m->u.extendible, cursor, key, value);
    default: return ds_swiss_map_next(&m->u.swiss, cursor, key, value);
    }
}
