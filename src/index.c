#include "internal.h"

#include <stddef.h>
#include <stdio.h>

#include <dsa/algorithms/sort.h>
#include <dsa/structures/ab_tree.h>
#include <dsa/structures/aug_treap.h>
#include <dsa/structures/chromatic_tree.h>
#include <dsa/structures/order_statistic_tree.h>
#include <dsa/structures/rbst.h>
#include <dsa/structures/wb_tree.h>

/* Secondary indexes (CREATE INDEX). An index maps the hash of a row's key
 * cells to the newest slot with that hash; the slots of one hash form a
 * doubly linked chain through `next` and `prev`, indexed by slot, so a
 * row joins or leaves its chain in constant time. Keys with a NULL are not
 * indexed: equality never matches them. A lookup walks one chain and keeps
 * the slots whose cells equal the key, so a hash collision costs a
 * comparison, never a wrong row. The map holds hashes and slots only, never
 * pointers into rows, and is rebuilt from the rows when a table loads.
 *
 * Maintenance follows the UNIQUE maps: db_unique_reserve, _publish,
 * _insert, _remove, _repoint, _swap_empty and _restore call into here, so
 * every path that keeps those maps current keeps the indexes current. */

/* ---- Ordered views ------------------------------------------------------
 * A range on an index's first column (c < x, c >= x, BETWEEN), or ORDER BY
 * it under a row limit (or after such a range, which comes in its order),
 * reads rows from the index's ordered view: a pair per row of its values
 * of the index's first columns (keys of them, all by default, up to
 * DSADB_ORDER_KEYS_MAX) and its slot, sorted by those values in turn
 * (NULLs first), then slot. A range on a later column after
 * equalities on the ones before it, or ORDER BY it, reads the window of
 * pairs that agree on them; a bound names a prefix of the keys, and a probe
 * fills the rest with values below or above every value. The first
 * statement wanting it builds the view from the rows; from then on the
 * slot of every row the index links (inserted, updated, restored by undo)
 * is noted in `pending`; the next reader pairs those slots with the values
 * they then hold and takes them in. VACUUM, which renumbers rows, drops
 * the view. Removals need no note: a reader keeps a pair only while its
 * slot holds a row with that value, so a stale pair costs a comparison,
 * never a wrong row, and equal pairs are kept once. Too many stale pairs,
 * or a change of the table's layout, rebuild the view; one that cannot get
 * memory is dropped, to be built again when a statement wants it.
 *
 * The view's structure is the index's `order` (CREATE INDEX ... WITH
 * (order = '...'), or the setting index_order): a sorted array, into which
 * the noted pairs are sorted and merged (a pass over the whole view), or
 * one of DSA's trees that count their subtrees, which take each noted pair
 * in O(log n): an (a,b)-tree, a weight-balanced tree, a randomized BST, a
 * treap, an AVL tree or a chromatic tree. Readers see positions either
 * way: a tree's position is a rank (select and rank in O(log n); an
 * (a,b)-tree's cursor steps on in O(1)). Notes are taken in by readers,
 * never by writers, so a cursor's positions hold while its statement
 * writes, whatever the structure. `none` keeps no view: ranges and ORDER
 * BY read the table. */

#define ORDER_PENDING_FLOOR 1024

/* A pair: the first key's value and the slot, the other keys' values just
 * after (a view's pairs are PAIR_SIZE(keys) bytes). Strings own a copy of
 * their bytes. */
typedef struct order_pair {
    db_value_t value;
    size_t slot;
} order_pair_t;

#define PAIR_SIZE(keys) (sizeof(order_pair_t) + ((keys) - 1) * sizeof(db_value_t))

/* Room for a pair of the most keys. */
typedef struct order_room {
    order_pair_t pair;
    db_value_t more[DSADB_ORDER_KEYS_MAX];
} order_room_t;

/* An AVL tree's node: DSA's order-statistic tree is intrusive. Its pair's
 * other keys follow it. */
typedef struct avl_pair {
    ds_ost_node_t node;
    order_pair_t pair;
} avl_pair_t;

typedef struct avl_room {
    avl_pair_t node;
    db_value_t more[DSADB_ORDER_KEYS_MAX];
} avl_room_t;

/* A pair's other keys sit right after it, in a room or a node too. */
typedef char order_room_follows[offsetof(order_room_t, more) == sizeof(order_pair_t) ? 1 : -1];
typedef char avl_room_follows[offsetof(avl_room_t, more) == offsetof(avl_room_t, node.pair) + sizeof(order_pair_t)
                              ? 1 : -1];
typedef char order_keys_fit[DSADB_ORDER_KEYS_MAX >= 1 && DSADB_ORDER_KEYS_MAX <= 16 &&
                            DSADB_ORDER_KEYS >= 1 && DSADB_ORDER_KEYS <= DSADB_ORDER_KEYS_MAX ? 1 : -1];

/* A probe's keys past its prefix: below, or above, every value. */
#define PROBE_LOW ((db_type_t)200)
#define PROBE_HIGH ((db_type_t)201)

/* Key k of a pair. */
static db_value_t *pair_key(const order_pair_t *p, size_t k)
{
    return k ? (db_value_t *)(void *)((char *)(void *)(p + 1) + (k - 1) * sizeof(db_value_t)) : (db_value_t *)&p->value;
}

struct db_index_order {
    db_t *db;
    int kind;                      /* DB_ORDER_*: the array or a tree. */
    size_t keys;                   /* The index's columns a pair holds. */
    size_t pair_size;              /* PAIR_SIZE(keys). */
    ds_vec_t pairs;                /* The array: order_pair_t, ascending. */
    ds_vec_t pending;              /* size_t: slots linked since the last merge. */
    union {
        ds_ab_tree_t ab;
        ds_wb_tree_t wb;
        ds_rbst_t rbst;
        ds_aug_treap_t treap;
        ds_ost_t *avl;
        ds_chromatic_tree_t chromatic;
    } tree;
    int tree_ready;
    int adaptive;                  /* auto: the array becomes an (a,b)-tree under churn. */
    unsigned small_merges;         /* auto: merges in a row that took few pairs into many. */
    ds_ab_cursor_t cursor;         /* An (a,b)-tree's item at cursor_pos, while cursor_valid. */
    size_t cursor_pos;
    int cursor_valid;
    order_room_t peek;             /* db_index_cursor_peek's pair. */
    unsigned long version;
    unsigned long serial;          /* Changes whenever the view is rebuilt or merged. */
    db_row_holder_t held;          /* An evicted row a pair is checked against (evict.c). */
};

/* The pair at position i of n-byte pairs. */
static order_pair_t *pair_at(void *base, size_t i, size_t n)
{
    return (order_pair_t *)(void *)((char *)base + i * n);
}

/* n of o's pairs at base sorted: their positions merge-sorted, then the
 * pairs moved once along each cycle of the order (a pair's room the only
 * copy). Short of memory, sorted in place by swaps, which DSA's sort makes
 * a byte at a time. */
static void sort_pairs(struct db_index_order *o, void *base, size_t n);

static void free_pair_text(const struct db_index_order *o, const order_pair_t *p)
{
    size_t k;
    for (k = 0; k < o->keys; k++) {
        const db_value_t *v;
        v = pair_key(p, k);
        if (db_is_string(v->type)) db_free(o->db, (void *)v->u.basic.text.data);
    }
}

static void pairs_release(const struct db_index_order *o, ds_vec_t *pairs)
{
    size_t i;
    for (i = 0; i < ds_vec_size(pairs); i++) free_pair_text(o, (const order_pair_t *)ds_vec_at(pairs, i));
    ds_vec_clear(pairs);
}

/* The first keys of two pairs compared: a probe's key below or above
 * every value decides at once. */
static int compare_prefix(const order_pair_t *x, const order_pair_t *y, size_t keys)
{
    size_t k;
    for (k = 0; k < keys; k++) {
        const db_value_t *a, *b;
        int cmp;
        a = pair_key(x, k);
        b = pair_key(y, k);
        if (a->type == DB_INTEGER && b->type == DB_INTEGER) {
            if (a->u.basic.integer != b->u.basic.integer) return a->u.basic.integer < b->u.basic.integer ? -1 : 1;
            continue;
        }
        if (a->type == PROBE_LOW || a->type == PROBE_HIGH || b->type == PROBE_LOW || b->type == PROBE_HIGH) {
            int ra, rb;
            ra = a->type == PROBE_LOW ? -1 : a->type == PROBE_HIGH ? 1 : 0;
            rb = b->type == PROBE_LOW ? -1 : b->type == PROBE_HIGH ? 1 : 0;
            if (ra != rb) return ra < rb ? -1 : 1;
            continue;
        }
        cmp = db_compare_values(a, b);
        if (cmp) return cmp;
    }
    return 0;
}

static int compare_pairs(const order_pair_t *x, const order_pair_t *y, size_t keys)
{
    int cmp;
    cmp = compare_prefix(x, y, keys);
    if (cmp) return cmp;
    return x->slot < y->slot ? -1 : x->slot > y->slot;
}

static int compare_pairs_with(const void *a, const void *b, void *user)
{
    return compare_pairs((const order_pair_t *)a, (const order_pair_t *)b, ((struct db_index_order *)user)->keys);
}

static int compare_avl(ds_ost_node_t *a, ds_ost_node_t *b, void *user)
{
    return compare_pairs(&((avl_pair_t *)a)->pair, &((avl_pair_t *)b)->pair, ((struct db_index_order *)user)->keys);
}

/* ---- the trees ---- */

static int ab_free(void *item, void *user)
{
    free_pair_text((struct db_index_order *)user, (const order_pair_t *)item);
    return 0;
}

static bool const_free(const void *item, void *user)
{
    free_pair_text((struct db_index_order *)user, (const order_pair_t *)item);
    return true;
}

static bool treap_free(const void *key, void *value, void *user)
{
    (void)value;
    free_pair_text((struct db_index_order *)user, (const order_pair_t *)key);
    return true;
}

static bool chromatic_free(void *item, void *user)
{
    free_pair_text((struct db_index_order *)user, (const order_pair_t *)item);
    return true;
}

static void avl_free(ds_ost_node_t *node, void *user)
{
    free_pair_text((struct db_index_order *)user, &((avl_pair_t *)node)->pair);
    db_free(((struct db_index_order *)user)->db, node);
}

static ds_status_t tree_init(struct db_index_order *o, long spec)
{
    ds_status_t rc;
    int p0, p1;
    p0 = DB_MAP_PARAM(spec, 0);
    p1 = DB_MAP_PARAM(spec, 1);
    switch (o->kind) {
    case DB_ORDER_AB:
        rc = ds_ab_init(&o->tree.ab, p0 ? (size_t)p0 : 4, p1 ? (size_t)p1 : 8, o->pair_size, compare_pairs_with, o,
                        &o->db->context);
        break;
    case DB_ORDER_WB:
        rc = p0 || p1 ? ds_wb_tree_init(&o->tree.wb, o->pair_size, compare_pairs_with, o, p0 ? (size_t)p0 : 30, 10,
                                         p1 ? (size_t)p1 : 20, 10, &o->db->context) :
                        ds_wb_tree_init(&o->tree.wb, o->pair_size, compare_pairs_with, o, 0, 0, 0, 0, &o->db->context);
        break;
    case DB_ORDER_RBST:
        rc = ds_rbst_init(&o->tree.rbst, o->pair_size, compare_pairs_with, o, NULL, NULL, &o->db->context);
        break;
    case DB_ORDER_TREAP: {
        ds_aug_treap_config_t c;
        ds_aug_treap_config_init(&c);
        c.key_size = o->pair_size;
        c.value_size = 0;
        c.compare = compare_pairs_with;
        c.user = o;
        c.context = &o->db->context;
        rc = ds_aug_treap_init(&o->tree.treap, &c);
        break;
    }
    case DB_ORDER_AVL:
        rc = ds_ost_create_context(compare_avl, o, &o->db->context, &o->tree.avl);
        break;
    case DB_ORDER_CHROMATIC:
        rc = ds_chromatic_init(&o->tree.chromatic, o->pair_size, compare_pairs_with, o, &o->db->context);
        if (rc == DS_OK && p1 == 2) rc = ds_chromatic_set_inline_routers(&o->tree.chromatic, true);
        if (rc == DS_OK && p0 == 2) rc = ds_chromatic_set_deferred(&o->tree.chromatic, true);
        if (rc != DS_OK) ds_chromatic_destroy(&o->tree.chromatic);
        break;
    default:
        rc = DS_ERR_INVALID;
    }
    o->tree_ready = rc == DS_OK;
    return rc;
}

/* Frees the tree and the string copies its pairs own. */
static void tree_destroy(struct db_index_order *o)
{
    if (!o->tree_ready) return;
    switch (o->kind) {
    case DB_ORDER_AB:
        ds_ab_foreach(&o->tree.ab, ab_free, o);
        ds_ab_destroy(&o->tree.ab);
        break;
    case DB_ORDER_WB:
        ds_wb_tree_foreach(&o->tree.wb, const_free, o);
        ds_wb_tree_destroy(&o->tree.wb);
        break;
    case DB_ORDER_RBST:
        ds_rbst_foreach(&o->tree.rbst, const_free, o);
        ds_rbst_destroy(&o->tree.rbst);
        break;
    case DB_ORDER_TREAP:
        ds_aug_treap_visit(&o->tree.treap, treap_free, o);
        ds_aug_treap_destroy(&o->tree.treap);
        break;
    case DB_ORDER_AVL:
        ds_ost_destroy_with(o->tree.avl, avl_free, o);
        break;
    case DB_ORDER_CHROMATIC:
        ds_chromatic_foreach(&o->tree.chromatic, chromatic_free, o);
        ds_chromatic_destroy(&o->tree.chromatic);
        break;
    }
    o->tree_ready = 0;
}

static size_t tree_count(const struct db_index_order *o)
{
    switch (o->kind) {
    case DB_ORDER_AB: return ds_ab_size(&o->tree.ab);
    case DB_ORDER_WB: return ds_wb_tree_size(&o->tree.wb);
    case DB_ORDER_RBST: return ds_rbst_size(&o->tree.rbst);
    case DB_ORDER_TREAP: return ds_aug_treap_size(&o->tree.treap);
    case DB_ORDER_AVL: return ds_ost_size(o->tree.avl);
    case DB_ORDER_CHROMATIC: return ds_chromatic_size(&o->tree.chromatic);
    }
    return 0;
}

/* The pair into the tree, which then owns its string: 1 when it is in
 * (or was already: the copy is freed), 0 when memory is short. */
static int tree_add(struct db_index_order *o, const order_pair_t *pair)
{
    ds_status_t rc;
    switch (o->kind) {
    case DB_ORDER_AB: rc = ds_ab_insert(&o->tree.ab, pair); break;
    case DB_ORDER_WB: rc = ds_wb_tree_insert(&o->tree.wb, pair); break;
    case DB_ORDER_RBST: rc = ds_rbst_insert(&o->tree.rbst, pair); break;
    case DB_ORDER_TREAP: rc = ds_aug_treap_insert(&o->tree.treap, pair, NULL); break;
    case DB_ORDER_AVL: {
        avl_pair_t *n;
        n = (avl_pair_t *)db_alloc(o->db, offsetof(avl_pair_t, pair) + o->pair_size);
        if (!n) {
            rc = DS_ERR_ALLOC;
            break;
        }
        memset(n, 0, offsetof(avl_pair_t, pair));
        memcpy(&n->pair, pair, o->pair_size);
        rc = ds_ost_insert_ex(o->tree.avl, &n->node);
        if (rc != DS_OK) db_free(o->db, n);
        break;
    }
    case DB_ORDER_CHROMATIC: rc = ds_chromatic_insert(&o->tree.chromatic, pair); break;
    default: rc = DS_ERR_INVALID;
    }
    o->cursor_valid = 0;
    if (rc == DS_OK) return 1;
    free_pair_text(o, pair);
    return rc == DS_EXISTS;
}

/* The pair at position pos (a rank), copied; 0 past the end. */
static int tree_at(struct db_index_order *o, size_t pos, order_pair_t *out)
{
    const void *item;
    switch (o->kind) {
    case DB_ORDER_AB:
        /* Sequential reads step the cursor; any other position seeks. */
        if (o->cursor_valid && pos == o->cursor_pos + 1) {
            if (!ds_ab_cursor_next(&o->cursor)) o->cursor_valid = 0;
            else o->cursor_pos = pos;
        } else if (o->cursor_valid && pos + 1 == o->cursor_pos) {
            if (!ds_ab_cursor_prev(&o->cursor)) o->cursor_valid = 0;
            else o->cursor_pos = pos;
        } else if (!o->cursor_valid || pos != o->cursor_pos) o->cursor_valid = 0;
        if (!o->cursor_valid) {
            item = ds_ab_select(&o->tree.ab, pos);
            if (!item) return 0;
            ds_ab_cursor_seek(&o->tree.ab, item, &o->cursor);
            o->cursor_pos = pos;
            o->cursor_valid = 1;
        }
        item = ds_ab_cursor_item(&o->cursor);
        if (!item) {
            o->cursor_valid = 0;
            return 0;
        }
        memcpy(out, item, o->pair_size);
        return 1;
    case DB_ORDER_WB: return ds_wb_tree_select(&o->tree.wb, pos, out) == DS_OK;
    case DB_ORDER_RBST: return ds_rbst_select(&o->tree.rbst, pos, out) == DS_OK;
    case DB_ORDER_TREAP: {
        const void *key;
        void *value;
        if (ds_aug_treap_select(&o->tree.treap, pos, &key, &value) != DS_OK || !key) return 0;
        memcpy(out, key, o->pair_size);
        return 1;
    }
    case DB_ORDER_AVL: {
        ds_ost_node_t *n;
        if (ds_ost_select_ex(o->tree.avl, pos, &n) != DS_OK || !n) return 0;
        memcpy(out, &((const avl_pair_t *)n)->pair, o->pair_size);
        return 1;
    }
    case DB_ORDER_CHROMATIC:
        item = ds_chromatic_select(&o->tree.chromatic, pos);
        if (!item) return 0;
        memcpy(out, item, o->pair_size);
        return 1;
    }
    return 0;
}

/* How many pairs sort before the probe. */
static size_t tree_rank(struct db_index_order *o, const order_pair_t *probe)
{
    size_t r;
    switch (o->kind) {
    case DB_ORDER_AB: return ds_ab_rank(&o->tree.ab, probe, &r) == DS_OK ? r : 0;
    case DB_ORDER_WB: return ds_wb_tree_rank(&o->tree.wb, probe);
    case DB_ORDER_RBST: return ds_rbst_rank(&o->tree.rbst, probe);
    case DB_ORDER_TREAP: return ds_aug_treap_rank(&o->tree.treap, probe);
    case DB_ORDER_AVL: {
        avl_room_t key;
        memset(&key, 0, sizeof(key));
        memcpy(&key.node.pair, probe, o->pair_size);
        return ds_ost_rank_ex(o->tree.avl, &key.node.node, &r) == DS_OK ? r : 0;
    }
    case DB_ORDER_CHROMATIC: return ds_chromatic_rank(&o->tree.chromatic, probe);
    }
    return 0;
}

/* ---- the view, whichever structure holds it ---- */

static size_t view_count(const struct db_index_order *o)
{
    return o->kind == DB_ORDER_ARRAY ? ds_vec_size((ds_vec_t *)&o->pairs) : tree_count(o);
}

/* The pair at a position into out (room for a pair of o's keys). */
static int view_at(struct db_index_order *o, size_t pos, order_pair_t *out)
{
    if (o->kind != DB_ORDER_ARRAY) return tree_at(o, pos, out);
    if (pos >= DB_VSIZE(&o->pairs)) return 0;
    memcpy(out, pair_at(DB_VDATA(&o->pairs), pos, o->pair_size), o->pair_size);
    return 1;
}

/* The pair at a position, NULL past the end: the array's own, a tree's
 * copied into room. Good until the view next changes. */
static const order_pair_t *view_peek(struct db_index_order *o, size_t pos, order_room_t *room)
{
    if (o->kind != DB_ORDER_ARRAY) return tree_at(o, pos, &room->pair) ? &room->pair : NULL;
    return pos < DB_VSIZE(&o->pairs) ? pair_at(DB_VDATA(&o->pairs), pos, o->pair_size) : NULL;
}

static size_t view_rank(struct db_index_order *o, const order_pair_t *probe)
{
    size_t lo, hi, mid;
    void *base;
    if (o->kind != DB_ORDER_ARRAY) return tree_rank(o, probe);
    base = DB_VDATA(&o->pairs);
    lo = 0;
    hi = DB_VSIZE(&o->pairs);
    while (lo < hi) {
        const order_pair_t *p;
        mid = lo + (hi - lo) / 2;
        p = pair_at(base, mid, o->pair_size);
        /* Integers whose first keys differ: those decide the order. */
        if (p->value.type == DB_INTEGER && probe->value.type == DB_INTEGER &&
            p->value.u.basic.integer != probe->value.u.basic.integer) {
            if (p->value.u.basic.integer < probe->value.u.basic.integer) lo = mid + 1;
            else hi = mid;
        } else if (compare_pairs(p, probe, o->keys) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void order_drop(db_index_t *ix)
{
    struct db_index_order *o;
    o = ix->order;
    if (!o) return;
    db_row_holder_release(o->db, &o->held);
    pairs_release(o, &o->pairs);
    tree_destroy(o);
    ds_vec_destroy(&o->pairs);
    ds_vec_destroy(&o->pending);
    db_free(o->db, o);
    ix->order = NULL;
}

/* The pair for a row (its values of the index's first keys columns), the
 * strings copied; 0 when memory is short. */
static int make_pair(const struct db_index_order *o, const db_index_t *ix, const db_value_t *row, size_t slot,
                     order_pair_t *out)
{
    size_t k;
    out->slot = slot;
    for (k = 0; k < o->keys; k++) {
        const db_value_t *v;
        db_value_t *to;
        v = &row[ix->columns[k]];
        to = pair_key(out, k);
        *to = *v;
        if (db_is_string(v->type)) {
            char *copy;
            copy = (char *)db_alloc(o->db, v->u.basic.text.size + 1);
            if (!copy) {
                while (k--)
                    if (db_is_string(pair_key(out, k)->type))
                        db_free(o->db, (void *)pair_key(out, k)->u.basic.text.data);
                return 0;
            }
            if (v->u.basic.text.size) memcpy(copy, v->u.basic.text.data, v->u.basic.text.size);
            copy[v->u.basic.text.size] = '\0';
            to->u.basic.text.data = copy;
        }
    }
    return 1;
}

static void sort_pairs(struct db_index_order *o, void *base, size_t n)
{
    size_t *at, *tmp, *swap, width, lo, mid, hi, a, b, k, i, j;
    order_room_t held;
    if (n < 2) return;
    at = (size_t *)db_alloc(o->db, n * sizeof(size_t));
    tmp = (size_t *)db_alloc(o->db, n * sizeof(size_t));
    if (!at || !tmp) {
        db_free(o->db, at);
        db_free(o->db, tmp);
        db_clear_error(o->db);
        ds_intro_sort(base, n, o->pair_size, compare_pairs_with, o);
        return;
    }
    for (i = 0; i < n; i++) at[i] = i;
    for (width = 1; width < n; width *= 2) {
        for (lo = 0; lo < n; lo += 2 * width) {
            mid = n - lo > width ? lo + width : n;
            hi = n - mid > width ? mid + width : n;
            a = lo;
            b = mid;
            k = lo;
            while (a < mid && b < hi)
                tmp[k++] = compare_pairs(pair_at(base, at[b], o->pair_size), pair_at(base, at[a], o->pair_size),
                                         o->keys) < 0 ? at[b++] : at[a++];
            while (a < mid) tmp[k++] = at[a++];
            while (b < hi) tmp[k++] = at[b++];
        }
        swap = at;
        at = tmp;
        tmp = swap;
    }
    /* Position i takes the pair at at[i]: each cycle moved through one
     * held pair, at[j] = j marking the places done. */
    for (i = 0; i < n; i++) {
        if (at[i] == i) continue;
        memcpy(&held, pair_at(base, i, o->pair_size), o->pair_size);
        for (j = i; at[j] != i; j = k) {
            k = at[j];
            memcpy(pair_at(base, j, o->pair_size), pair_at(base, k, o->pair_size), o->pair_size);
            at[j] = j;
        }
        memcpy(pair_at(base, j, o->pair_size), &held, o->pair_size);
        at[j] = j;
    }
    db_free(o->db, at);
    db_free(o->db, tmp);
}

/* How many of an index's columns its view's pairs hold: its order spec's
 * keys, or DSADB_ORDER_KEYS, at most the index's columns. */
static size_t order_keys_of(const db_index_t *ix)
{
    size_t keys;
    keys = (size_t)DB_MAP_PARAM(ix->options.order, 2);
    if (!keys) keys = DSADB_ORDER_KEYS;
    if (keys > DSADB_ORDER_KEYS_MAX) keys = DSADB_ORDER_KEYS_MAX;
    return keys < ix->count ? keys : ix->count ? ix->count : 1;
}

size_t db_index_order_keys(const db_index_t *ix)
{
    return order_keys_of(ix);
}

/* A slot the index links a row to: noted for the next reader. Cannot
 * fail; a view that cannot take the note is dropped. */
static void order_note(db_index_t *ix, size_t slot)
{
    struct db_index_order *o;
    size_t limit;
    o = ix->order;
    if (!o) return;
    /* A tree takes notes one at a time: only the array has a merge to
     * save them up for. */
    limit = o->kind == DB_ORDER_ARRAY ? view_count(o) / 4 : view_count(o) + ORDER_PENDING_FLOOR;
    if (ds_vec_size(&o->pending) >= ORDER_PENDING_FLOOR && ds_vec_size(&o->pending) >= limit) {
        order_drop(ix);
        return;
    }
    if (ds_vec_push(&o->pending, &slot) != DS_OK) order_drop(ix);
}

static int compare_sizes(const void *a, const void *b)
{
    size_t x, y;
    x = *(const size_t *)a;
    y = *(const size_t *)b;
    return (x > y) - (x < y);
}

/* A chromatic tree with deferred rebalancing takes a burst of pairs
 * unbalanced; it is rebalanced once, after the burst, before any read. A
 * rebalancing short of memory leaves a valid tree, only a taller one. */
static void settle(struct db_index_order *o)
{
    if (o->kind == DB_ORDER_CHROMATIC && ds_chromatic_pending(&o->tree.chromatic))
        (void)ds_chromatic_rebalance(&o->tree.chromatic, (size_t)-1, NULL);
}

/* The sorted pairs (owning their strings) into the tree: all or none. */
static db_status_t tree_fill(db_t *db, struct db_index_order *o, long spec)
{
    void *pairs;
    size_t i, n;
    pairs = ds_vec_data(&o->pairs);
    n = ds_vec_size(&o->pairs);
    if (tree_init(o, spec) != DS_OK) return db_alloc_error(db);
    if (o->kind == DB_ORDER_AB) {
        /* Sorted and distinct (each slot once): built in O(n), its nodes
         * reserved first, so a failure leaves the tree empty and the
         * strings the array's. */
        if (ds_ab_build(&o->tree.ab, pairs, n) != DS_OK) {
            ds_ab_destroy(&o->tree.ab);
            o->tree_ready = 0;
            return db_alloc_error(db);
        }
        ds_vec_clear(&o->pairs);
    } else {
        for (i = 0; i < n; i++)
            if (!tree_add(o, pair_at(pairs, i, o->pair_size))) {
                /* The pairs from i on are still the array's (i's freed). */
                memmove(pairs, pair_at(pairs, i + 1, o->pair_size), (n - i - 1) * o->pair_size);
                (void)ds_vec_resize(&o->pairs, n - i - 1, NULL);
                return db_alloc_error(db);
            }
        ds_vec_clear(&o->pairs);
        settle(o);
    }
    (void)ds_vec_shrink_to_fit(&o->pairs);
    return DB_OK;
}

static db_status_t order_build(db_t *db, db_table_t *t, db_index_t *ix)
{
    struct db_index_order *o;
    order_room_t pair;
    const db_value_t *row;
    size_t i;
    int sorted;
    o = (struct db_index_order *)db_calloc(db, 1, sizeof(*o));
    if (!o) return db_alloc_error(db);
    o->db = db;
    o->kind = DB_MAP_KIND(ix->options.order);
    if (o->kind == DB_ORDER_AUTO) {
        o->kind = DB_ORDER_ARRAY;
        o->adaptive = 1;
    }
    o->version = t->version;
    o->serial = ++db->order_serial;
    o->keys = order_keys_of(ix);
    o->pair_size = PAIR_SIZE(o->keys);
    ds_vec_init(&o->pairs, o->pair_size, &db->context);
    ds_vec_init(&o->pending, sizeof(size_t), &db->context);
    ix->order = o;
    if (ds_vec_reserve(&o->pairs, ds_vec_size(&t->rows) - t->holes) != DS_OK) {
        order_drop(ix);
        return db_alloc_error(db);
    }
    sorted = 1;
    for (i = 0; i < ds_vec_size(&t->rows); i++) {
        row = db_row_peek(db, t, db_slot(t, i), &o->held);
        if (!row) continue;
        if (!make_pair(o, ix, row, i, &pair.pair)) { order_drop(ix); return db_alloc_error(db); }
        if (ds_vec_size(&o->pairs) &&
            compare_pairs((const order_pair_t *)ds_vec_back(&o->pairs), &pair.pair, o->keys) >= 0)
            sorted = 0;
        ds_vec_push(&o->pairs, &pair.pair);
    }
    if (!sorted) sort_pairs(o, ds_vec_data(&o->pairs), ds_vec_size(&o->pairs));
    if (o->kind != DB_ORDER_ARRAY && tree_fill(db, o, ix->options.order) != DB_OK) {
        order_drop(ix);
        return db->error.code;
    }
    return DB_OK;
}

/* auto: the array's merges cost a pass over the whole view each. Once
 * eight merges in a row took in at most a 32nd of a view of 4096 pairs or
 * more (writes keep coming between reads), the sorted pairs build an
 * (a,b)-tree in one pass (ds_ab_build), which takes each later write in
 * O(log n): the positions stay the same. Short of memory, it stays an
 * array. */
#define AUTO_FLOOR 4096
#define AUTO_MERGES 8

static void auto_merged(struct db_index_order *o, size_t taken)
{
    size_t n;
    n = ds_vec_size(&o->pairs);
    if (!o->adaptive || o->kind != DB_ORDER_ARRAY) return;
    if (n < AUTO_FLOOR || taken > n / 32) {
        o->small_merges = 0;
        return;
    }
    if (++o->small_merges < AUTO_MERGES) return;
    o->small_merges = 0;
    o->kind = DB_ORDER_AB;
    if (tree_init(o, DB_MAP_SPEC(DB_ORDER_AB, 16, 64, 0)) != DS_OK) {
        o->kind = DB_ORDER_ARRAY;
        return;
    }
    if (ds_ab_build(&o->tree.ab, ds_vec_data(&o->pairs), n) != DS_OK) {
        /* The pairs, and their strings, are still the array's. */
        ds_ab_destroy(&o->tree.ab);
        o->tree_ready = 0;
        o->kind = DB_ORDER_ARRAY;
        return;
    }
    ds_vec_clear(&o->pairs);
    (void)ds_vec_shrink_to_fit(&o->pairs);
    o->cursor_valid = 0;
}

/* Make the view current: build it, take in the pending pairs (each once,
 * with the values their slots hold now: merged into the array, inserted
 * into a tree), or rebuild it after a layout change or when stale pairs
 * outnumber half the rows. */
db_status_t db_index_order_ready(db_t *db, db_table_t *t, db_index_t *ix)
{
    struct db_index_order *o;
    ds_vec_t merged, fresh;
    order_pair_t *next, *last;
    order_room_t pair;
    void *a, *b;
    const db_value_t *row;
    size_t i, j, na, nb, live, *slots, slot, n;
    if (DB_MAP_KIND(ix->options.order) == DB_ORDER_NONE)
        return db_fail(db, DB_STATE, 0, "the index keeps no ordered view (order none)");
    o = ix->order;
    live = ds_vec_size(&t->rows) - t->holes;
    if (o && (o->version != t->version ||
              view_count(o) + ds_vec_size(&o->pending) > live + live / 2 + ORDER_PENDING_FLOOR)) {
        order_drop(ix);
        o = NULL;
    }
    if (!o) return order_build(db, t, ix);
    if (!ds_vec_size(&o->pending)) return DB_OK;
    /* The noted slots, each once, with the values they hold now. */
    slots = (size_t *)ds_vec_data(&o->pending);
    qsort(slots, ds_vec_size(&o->pending), sizeof(size_t), compare_sizes);
    n = o->pair_size;
    ds_vec_init(&fresh, n, &db->context);
    if (ds_vec_reserve(&fresh, ds_vec_size(&o->pending)) != DS_OK) {
        ds_vec_destroy(&fresh);
        order_drop(ix);
        return db_alloc_error(db);
    }
    for (i = 0; i < ds_vec_size(&o->pending); i++) {
        slot = slots[i];
        if ((i && slot == slots[i - 1]) || slot >= ds_vec_size(&t->rows)) continue;
        row = db_row_peek(db, t, db_slot(t, slot), &o->held);
        if (!row) continue;
        if (!make_pair(o, ix, row, slot, &pair.pair)) {
            pairs_release(o, &fresh);
            ds_vec_destroy(&fresh);
            order_drop(ix);
            return db_alloc_error(db);
        }
        ds_vec_push(&fresh, &pair.pair);
    }
    ds_vec_clear(&o->pending);
    nb = ds_vec_size(&fresh);
    b = ds_vec_data(&fresh);
    if (o->kind != DB_ORDER_ARRAY) {
        /* A tree takes each pair in O(log n): no pass over the view. */
        for (j = 0; j < nb; j++)
            if (!tree_add(o, pair_at(b, j, n))) {
                for (j++; j < nb; j++) free_pair_text(o, pair_at(b, j, n));
                ds_vec_destroy(&fresh);
                order_drop(ix);
                return db_alloc_error(db);
            }
        ds_vec_destroy(&fresh);
        settle(o);
        o->cursor_valid = 0;
        o->serial = ++db->order_serial;
        return DB_OK;
    }
    sort_pairs(o, b, nb);
    na = ds_vec_size(&o->pairs);
    a = ds_vec_data(&o->pairs);
    ds_vec_init(&merged, n, &db->context);
    if (ds_vec_reserve(&merged, na + nb) != DS_OK) {
        ds_vec_destroy(&merged);
        pairs_release(o, &fresh);
        ds_vec_destroy(&fresh);
        order_drop(ix);
        return db_alloc_error(db);
    }
    i = j = 0;
    last = NULL;
    while (i < na || j < nb) {
        if (j >= nb) next = pair_at(a, i++, n);
        else if (i >= na) next = pair_at(b, j++, n);
        else next = compare_pairs(pair_at(a, i, n), pair_at(b, j, n), o->keys) <= 0 ? pair_at(a, i++, n) :
                    pair_at(b, j++, n);
        if (last && !compare_pairs(last, next, o->keys)) {
            free_pair_text(o, next);
            continue;
        }
        ds_vec_push(&merged, next);
        last = (order_pair_t *)ds_vec_back(&merged);
    }
    ds_vec_destroy(&o->pairs);
    ds_vec_destroy(&fresh);
    o->pairs = merged;
    auto_merged(o, nb);
    o->serial = ++db->order_serial;
    return DB_OK;
}

size_t db_index_order_size(const db_index_t *ix)
{
    return ix->order ? view_count(ix->order) : 0;
}

/* The ordered view is current, nothing to merge: a reader may cut it
 * without paying for a build. */
int db_index_order_current(const db_table_t *t, const db_index_t *ix)
{
    return ix->order && ix->order->version == t->version && !ds_vec_size(&ix->order->pending);
}

/* A probe: the first count keys bounds' values (count at most o's keys),
 * the rest below every value, or (after) above it. */
static void make_probe(const struct db_index_order *o, const db_value_t *bounds, size_t count, int after,
                       order_pair_t *probe)
{
    size_t k;
    for (k = 0; k < o->keys; k++) {
        db_value_t *v;
        v = pair_key(probe, k);
        if (k < count) *v = bounds[k];
        else {
            memset(v, 0, sizeof(*v));
            v->type = after ? PROBE_HIGH : PROBE_LOW;
        }
    }
    probe->slot = after ? DB_NONE : 0;
}

/* The position of the first non-NULL value: NULLs sort first. */
size_t db_index_order_values(const db_index_t *ix)
{
    order_room_t probe, room;
    const order_pair_t *first;
    db_value_t null;
    if (!ix->order) return 0;
    /* Most columns hold no NULL: then none sorts before the first pair. */
    first = view_peek(ix->order, 0, &room);
    if (!first || pair_key(first, 0)->type != DB_NULL) return 0;
    db_value_clear(&null);
    make_probe(ix->order, &null, 1, 1, &probe.pair);
    return view_rank(ix->order, &probe.pair);
}

static db_index_t *kept_at(const db_table_t *t, size_t i);
static size_t kept_count(const db_table_t *t);

void db_index_drop_orders(db_table_t *t)
{
    db_index_t *ix;
    size_t i, n;
    n = kept_count(t);
    for (i = 0; i < n; i++) {
        ix = kept_at(t, i);
        order_drop(ix);
        db_text_drop(ix);
        db_json_drop(ix);
        db_spatial_drop(ix);
        db_period_drop(ix);
    }
}

/* Whether the pair still describes its slot's row. */
static int pair_current(const db_table_t *t, const db_index_t *ix, const order_pair_t *p)
{
    const db_value_t *row;
    size_t k;
    if (p->slot >= ds_vec_size((ds_vec_t *)&t->rows)) return 0;
    row = db_row_peek(ix->order->db, (db_table_t *)t, db_slot((db_table_t *)t, p->slot), &ix->order->held);
    if (!row) return 0;
    for (k = 0; k < ix->order->keys; k++) {
        const db_value_t *v, *cell;
        v = pair_key(p, k);
        cell = &row[ix->columns[k]];
        if (cell->type != v->type) return 0;
        if (v->type == DB_INTEGER) {
            if (cell->u.basic.integer != v->u.basic.integer) return 0;
        } else if (db_is_string(v->type) || db_is_wide(v->type) || v->type == DB_BOOLEAN) {
            /* A pair copies its row's cells as they are: a current one is
             * the same, bit for bit. */
            if (!db_cell_identical(cell, v)) return 0;
        } else if (db_compare_values(cell, v) != 0) return 0;
    }
    return 1;
}

/* The slot of the least (last: the greatest) current value between view
 * positions first and end; for the greatest, the least slot among equal
 * values, the row a scan meets first. DB_NONE when no value there is
 * current. */
size_t db_index_order_edge(const db_table_t *t, const db_index_t *ix, size_t first, size_t end, int last)
{
    order_room_t p, q;
    size_t i, found;
    if (!ix->order || first >= end) return DB_NONE;
    if (!last) {
        for (i = first; i < end; i++)
            if (view_at(ix->order, i, &p.pair) && pair_current(t, ix, &p.pair)) return p.pair.slot;
        return DB_NONE;
    }
    for (i = end; i > first && !(view_at(ix->order, i - 1, &p.pair) && pair_current(t, ix, &p.pair)); i--) {}
    if (i == first) return DB_NONE;
    /* Equal values sit together (by the later keys, then slot): the least
     * slot among them. */
    found = p.pair.slot;
    for (i--; i > first && view_at(ix->order, i - 1, &q.pair) && !db_compare_values(&q.pair.value, &p.pair.value); i--)
        if (q.pair.slot < found && pair_current(t, ix, &q.pair)) found = q.pair.slot;
    return found;
}

/* A cursor over positions first..end in ORDER BY order: the NULLs before
 * or after the values, the values ascending or descending. Descending, each
 * run of equal values reads up (by the later keys, then slot: a single
 * column's in slot order, as a stable sort of a scan would deliver it). */
void db_index_cursor_open(const db_index_t *ix, db_index_cursor_t *c, size_t first, size_t end,
                          int descending, int nulls_first)
{
    db_index_cursor_open_at(ix, c, first, db_index_order_values(ix), end, descending, nulls_first, 1);
}

/* The same for the column depth - 1 of a window whose pairs agree on the
 * ones before it: a run descending is the pairs equal in the first depth
 * keys (down[] holds depth, 0 ascending). */
void db_index_cursor_open_at(const db_index_t *ix, db_index_cursor_t *c, size_t first, size_t values, size_t end,
                             int descending, int nulls_first, int depth)
{
    descending = descending ? depth : 0;
    if (values < first) values = first;
    if (values > end) values = end;
    c->segs = c->seg = 0;
    if (nulls_first && first < values) {
        c->lo[c->segs] = first; c->hi[c->segs] = values; c->down[c->segs++] = 0;
    }
    if (values < end) {
        c->lo[c->segs] = values; c->hi[c->segs] = end; c->down[c->segs++] = descending;
    }
    if (!nulls_first && first < values) {
        c->lo[c->segs] = first; c->hi[c->segs] = values; c->down[c->segs++] = 0;
    }
    c->run = c->run_end = 0;
    c->serial = ix->order ? ix->order->serial : 0;
}

/* The next pair's position, consumed; 0 when the cursor is done. */
static int cursor_take(const db_index_t *ix, db_index_cursor_t *c, size_t *pos)
{
    order_room_t proom, qroom;
    const order_pair_t *p, *q;
    size_t start;
    while (c->seg < c->segs) {
        if (!c->down[c->seg]) {
            if (c->lo[c->seg] < c->hi[c->seg]) { *pos = c->lo[c->seg]++; return 1; }
        } else {
            if (c->run < c->run_end) { *pos = c->run++; return 1; }
            if (c->lo[c->seg] < c->hi[c->seg]) {
                /* The next run down: the pairs equal to the last one left. */
                c->run_end = c->hi[c->seg];
                start = c->run_end - 1;
                q = view_peek(ix->order, c->run_end - 1, &qroom);
                if (q)
                    while (start > c->lo[c->seg] && (p = view_peek(ix->order, start - 1, &proom)) != NULL &&
                           !compare_prefix(p, q, (size_t)c->down[c->seg]))
                        start--;
                c->run = start;
                c->hi[c->seg] = start;
                continue;
            }
        }
        c->seg++;
        c->run = c->run_end = 0;
    }
    return 0;
}

int db_index_cursor_next(const db_table_t *t, const db_index_t *ix, db_index_cursor_t *c, size_t *slot)
{
    order_room_t room;
    const order_pair_t *p;
    size_t pos;
    if (c->seg >= c->segs) return 0;
    if (!ix->order || ix->order->serial != c->serial) return -1;
    while (cursor_take(ix, c, &pos)) {
        p = view_peek(ix->order, pos, &room);
        if (!p || !pair_current(t, ix, p)) continue;
        *slot = p->slot;
        return 1;
    }
    return 0;
}

/* Integrity: once current, the view ascends and holds every row. */
static db_status_t order_check(db_t *db, db_table_t *t, db_index_t *ix)
{
    order_room_t probe, p, q;
    const db_value_t *row;
    size_t i, k, n, pos, at;
    if (DB_MAP_KIND(ix->options.order) == DB_ORDER_NONE) return DB_OK;
    if (db_index_order_ready(db, t, ix) != DB_OK) {
        db_clear_error(db);
        return DB_OK;
    }
    if (!ix->order) return DB_OK;
    n = view_count(ix->order);
    for (i = 0; i < n; i++) {
        if (!view_at(ix->order, i, &q.pair))
            return db_fail(db, DB_CORRUPT, 0, "an index's ordered view lost a position");
        if (i && compare_pairs(&p.pair, &q.pair, ix->order->keys) >= 0)
            return db_fail(db, DB_CORRUPT, 0, "an index's ordered values are out of order");
        p = q;
    }
    for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
        row = db_row_peek(db, t, db_slot(t, pos), &ix->order->held);
        if (!row) continue;
        for (k = 0; k < ix->order->keys; k++) *pair_key(&probe.pair, k) = row[ix->columns[k]];
        probe.pair.slot = pos;
        at = view_rank(ix->order, &probe.pair);
        if (at >= n || !view_at(ix->order, at, &q.pair) || compare_pairs(&q.pair, &probe.pair, ix->order->keys) != 0)
            return db_fail(db, DB_CORRUPT, 0, "an index's ordered values miss a row");
    }
    return DB_OK;
}

/* The value of the pair the cursor reads next, NULL at its end (_key: of
 * that key of the pair). */
const db_value_t *db_index_cursor_peek(const db_index_t *ix, const db_index_cursor_t *c)
{
    return db_index_cursor_peek_key(ix, c, 0);
}

const db_value_t *db_index_cursor_peek_key(const db_index_t *ix, const db_index_cursor_t *c, size_t key)
{
    db_index_cursor_t copy;
    size_t pos;
    if (!ix->order || ix->order->serial != c->serial || key >= ix->order->keys) return NULL;
    copy = *c;
    if (!cursor_take(ix, &copy, &pos) || !view_at(ix->order, pos, &ix->order->peek.pair)) return NULL;
    return pair_key(&ix->order->peek.pair, key);
}

/* Where a bound cuts the ascending values: for a lower bound, the first
 * pair inside it; for an upper bound, the first past it. A probe with the
 * bound's value and the least slot ranks at the first pair not below the
 * bound; with the greatest slot, past the pairs equal to it. */
size_t db_index_order_find(const db_index_t *ix, const db_value_t *bound, int open, int upper)
{
    return db_index_order_find_prefix(ix, bound, 1, open, upper);
}

/* The same for a bound on the first count keys: the probe's other keys
 * below every value (or above, past the pairs that agree with it). */
size_t db_index_order_find_prefix(const db_index_t *ix, const db_value_t *bounds, size_t count, int open, int upper)
{
    order_room_t probe;
    if (!ix->order) return 0;
    if (count > ix->order->keys) count = ix->order->keys;
    make_probe(ix->order, bounds, count, open != upper, &probe.pair);
    return view_rank(ix->order, &probe.pair);
}

db_status_t db_index_order_slots(db_t *db, const db_table_t *t, const db_index_t *ix, size_t first, size_t end,
                                 size_t **slots, size_t *capacity, size_t *count)
{
    order_room_t room;
    const order_pair_t *p;
    size_t i, n;
    if (!ix->order || first >= end) return DB_OK;
    /* Appended after the *count already there. */
    if (*count + (end - first) > *capacity) {
        size_t *bigger, room;
        room = *count + (end - first);
        if (room < 2 * *capacity) room = 2 * *capacity;
        bigger = (size_t *)db_alloc(db, room * sizeof(size_t));
        if (!bigger) return db_alloc_error(db);
        if (*count) memcpy(bigger, *slots, *count * sizeof(size_t));
        db_free(db, *slots);
        *slots = bigger;
        *capacity = room;
    }
    for (i = first, n = *count; i < end; i++) {
        /* A stale pair: its slot no longer holds a row of that value. */
        p = view_peek(ix->order, i, &room);
        if (!p || !pair_current(t, ix, p)) continue;
        (*slots)[n++] = p->slot;
    }
    *count = n;
    return DB_OK;
}

/* The view's state, for dsadb_indexes: the structure holding it now, how
 * many pairs it holds and waits to take in, its height (a tree's), and 0
 * when no statement built it yet. */
int db_index_order_state(const db_index_t *ix, size_t *pairs, size_t *pending, size_t *height, int *kind)
{
    const struct db_index_order *o;
    o = ix->order;
    *pairs = *pending = *height = 0;
    *kind = DB_ORDER_NONE;
    if (!o) return 0;
    *kind = o->kind;
    *pairs = view_count(o);
    *pending = ds_vec_size((ds_vec_t *)&o->pending);
    if (o->kind == DB_ORDER_AB) *height = ds_ab_height(&o->tree.ab);
    else if (o->kind == DB_ORDER_WB) *height = ds_wb_tree_height(&o->tree.wb);
    else if (o->kind == DB_ORDER_RBST) *height = ds_rbst_height(&o->tree.rbst);
    else if (o->kind == DB_ORDER_CHROMATIC) (void)ds_chromatic_height(&o->tree.chromatic, height);
    return 1;
}

static unsigned long mix(unsigned long h)
{
    h &= 0xFFFFFFFFUL;
    h ^= h >> 16;
    h = (h * 0x45d9f3bUL) & 0xFFFFFFFFUL;
    h ^= h >> 16;
    return h;
}

static unsigned long hash_key(const void *key, void *user)
{
    (void)user;
    return mix(*(const unsigned long *)key);
}

static bool hash_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return *(const unsigned long *)a == *(const unsigned long *)b;
}

static db_status_t chains_init(db_t *db, db_index_chains_t *c, long spec)
{
    c->next = c->prev = NULL;
    c->capacity = 0;
    if (db_map_init_spec(&c->heads, spec, sizeof(unsigned long), sizeof(size_t), hash_key, hash_equal, NULL,
                         &db->context) != DS_OK)
        return db_alloc_error(db);
    return DB_OK;
}

static void chains_destroy(db_t *db, db_index_chains_t *c)
{
    db_map_destroy(&c->heads);
    db_free(db, c->next);
    db_free(db, c->prev);
    c->next = c->prev = NULL;
    c->capacity = 0;
}

static db_index_t *index_at(const db_table_t *t, size_t i)
{
    return *(db_index_t **)ds_vec_at((ds_vec_t *)&t->indexes, i);
}

/* ---- companions of composite keys ---------------------------------------
 * A UNIQUE key of several columns finds whole keys in its map. For a
 * prefix of them (WHERE a = ? over PRIMARY KEY (a, b)) plan.c gives the
 * key a companion: an index of its columns, chains and an ordered view as
 * CREATE INDEX's, which the writes that keep the table's indexes keep too
 * (kept_at). It is none of the table's indexes: catalogs, dumps and
 * stores never see it, and when TRUNCATE, its undo or the key's removal
 * drops it, a statement that wants it again makes it again. */
static size_t kept_count(const db_table_t *t)
{
    size_t i, n;
    n = ds_vec_size(&t->indexes);
    for (i = 0; i < ds_vec_size(&t->uniques); i++)
        if ((*(const db_unique_t *const *)ds_vec_at((ds_vec_t *)&t->uniques, i))->companion) n++;
    return n;
}

/* The table's indexes, then its keys' companions. */
static db_index_t *kept_at(const db_table_t *t, size_t i)
{
    const db_unique_t *u;
    size_t k;
    if (i < ds_vec_size(&t->indexes)) return index_at(t, i);
    i -= ds_vec_size(&t->indexes);
    for (k = 0; k < ds_vec_size(&t->uniques); k++) {
        u = *(const db_unique_t *const *)ds_vec_at((ds_vec_t *)&t->uniques, k);
        if (u->companion && !i--) return u->companion;
    }
    return NULL;
}

int db_index_companions(const db_table_t *t)
{
    return kept_count(t) != ds_vec_size(&t->indexes);
}

db_status_t db_unique_companion(db_t *db, db_table_t *t, db_unique_t *u)
{
    db_index_t *ix;
    db_status_t status;
    if (u->companion) return DB_OK;
    if (u->count < 2 || u->overlaps || t->disk) return DB_OK;
    status = db_index_new(db, t, u->name, u->columns, u->count, NULL, &ix);
    if (status != DB_OK) return status;
    u->companion = ix;
    return DB_OK;
}

void db_unique_drop_companion(db_t *db, db_unique_t *u)
{
    if (!u->companion) return;
    db_index_free(db, u->companion);
    u->companion = NULL;
}

void db_unique_drop_companions(db_t *db, db_table_t *t)
{
    db_unique_t *u;
    size_t i;
    int dropped;
    dropped = 0;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        dropped |= u->companion != NULL;
        db_unique_drop_companion(db, u);
    }
    /* Statements planned to read one plan again (stale_reason). */
    if (dropped) t->version = ++db->layout_epoch;
}

/* 0 when the key has a NULL and the row is not indexed. */
static int row_hash(const db_index_t *ix, const db_value_t *row, unsigned long *out)
{
    db_value_t cells[DB_MAX_COLUMNS];
    size_t j;
    /* An index of expressions only (the columns it keeps are none): it
     * holds no rows. */
    if (!ix->count) return 0;
    for (j = 0; j < ix->count; j++) {
        cells[j] = row[ix->columns[j]];
        if (cells[j].type == DB_NULL) return 0;
    }
    *out = db_tuple_hash(cells, ix->count);
    return 1;
}

static db_status_t grow(db_t *db, db_index_chains_t *c, size_t slots)
{
    size_t capacity, *next, *prev;
    if (slots <= c->capacity) return DB_OK;
    capacity = c->capacity < DB_NONE / 3 ? c->capacity + c->capacity / 2 : slots;
    if (capacity < slots) capacity = slots;
    if (capacity < 16) capacity = 16;
    if (capacity > DB_NONE / sizeof(size_t)) return db_fail(db, DB_LIMIT, 0, "index too large");
    next = (size_t *)db_alloc(db, capacity * sizeof(size_t));
    prev = next ? (size_t *)db_alloc(db, capacity * sizeof(size_t)) : NULL;
    if (!next || !prev) {
        db_free(db, next);
        return db_alloc_error(db);
    }
    if (c->capacity) {
        memcpy(next, c->next, c->capacity * sizeof(size_t));
        memcpy(prev, c->prev, c->capacity * sizeof(size_t));
    }
    db_free(db, c->next);
    db_free(db, c->prev);
    c->next = next;
    c->prev = prev;
    c->capacity = capacity;
    return DB_OK;
}

/* Capacity reserved: neither the arrays nor the map allocate. */
static void link_slot(db_index_t *ix, unsigned long h, size_t pos)
{
    db_index_chains_t *c;
    size_t *head;
    bool inserted;
    c = &ix->chains;
    head = (size_t *)db_map_emplace(&c->heads, &h, &inserted);
    c->prev[pos] = DB_NONE;
    if (inserted) c->next[pos] = DB_NONE;
    else {
        c->next[pos] = *head;
        c->prev[*head] = pos;
    }
    *head = pos;
}

static void unlink_slot(db_index_t *ix, unsigned long h, size_t pos)
{
    db_index_chains_t *c;
    size_t *head;
    c = &ix->chains;
    if (c->prev[pos] != DB_NONE) c->next[c->prev[pos]] = c->next[pos];
    else if (c->next[pos] == DB_NONE) db_map_remove(&c->heads, &h, NULL);
    else {
        head = (size_t *)db_map_get(&c->heads, &h);
        if (head) *head = c->next[pos];
    }
    if (c->next[pos] != DB_NONE) c->prev[c->next[pos]] = c->prev[pos];
}

static const char *const methods[DB_METHODS] = {
    "btree", "hash", "gist", "gin", "brin", "spgist", "hnsw", "ivfflat", "rtree"
};

const char *db_index_method_name(int method)
{
    return method >= 0 && method < DB_METHODS ? methods[method] : "btree";
}

/* An index's structures when CREATE INDEX names none: the connection's
 * index_map, and its index_order, but no ordered view for USING hash. */
void db_index_default_options(const db_t *db, int method, db_index_options_t *out)
{
    out->map = db->settings[DB_SETTING_INDEX_MAP];
    out->order = method == DB_METHOD_HASH ? DB_MAP_SPEC(DB_ORDER_NONE, 0, 0, 0) : db->settings[DB_SETTING_INDEX_ORDER];
    out->method = method;
    out->metric = 0;
}

/* The WITH clause that makes these structures again (map and order where
 * they are not what the method builds by default), "" when none is. */
void db_index_with_text(const db_index_options_t *o, char *out, size_t room)
{
    char text[200], spec[96];
    long order;
    order = o->method == DB_METHOD_HASH ? DB_MAP_SPEC(DB_ORDER_NONE, 0, 0, 0) : 0;
    text[0] = '\0';
    if (o->map != 0) {
        db_map_spec_text(o->map, spec, sizeof(spec));
        sprintf(text, "WITH (map = '%s'", spec);
    }
    if (o->order != order) {
        db_order_spec_text(o->order, spec, sizeof(spec));
        sprintf(text + strlen(text), "%sorder = '%s'", text[0] ? ", " : "WITH (", spec);
    }
    if (text[0]) strcat(text, ")");
    if (!room) return;
    strncpy(out, text, room - 1);
    out[room - 1] = '\0';
}

/* Whether a store must keep the options: the built-in defaults are not. */
int db_index_options_tuned(const db_index_options_t *o)
{
    return o->map != 0 || o->order != 0 || o->method != 0 || o->metric != 0;
}

/* Whether stored options are ones CREATE INDEX could have made: each spec
 * reads back as itself, the map reserves its room. */
int db_index_options_valid(const db_index_options_t *o)
{
    char text[96];
    long again;
    if (o->method < 0 || o->method >= DB_METHODS || o->map < 0 || o->order < 0) return 0;
    if (o->metric < 0 || o->metric >= DB_VECTOR_METRICS ||
        (o->metric && o->method != DB_METHOD_HNSW && o->method != DB_METHOD_IVFFLAT)) return 0;
    if (DB_MAP_KIND(o->map) >= DB_MAP_KINDS || DB_MAP_KIND(o->order) >= DB_ORDER_KINDS) return 0;
    db_map_spec_text(o->map, text, sizeof(text));
    if (!db_map_spec_parse(text, strlen(text), &again) || again != o->map || !db_map_spec_reserves(o->map)) return 0;
    db_order_spec_text(o->order, text, sizeof(text));
    return db_order_spec_parse(text, strlen(text), &again) && again == o->order;
}

db_status_t db_index_new(db_t *db, db_table_t *t, const char *name, const size_t *columns, size_t count,
                         const db_index_options_t *options, db_index_t **out)
{
    db_index_t *ix;
    const db_value_t *row;
    db_row_holder_t held;
    unsigned long h;
    size_t pos;
    db_status_t status;
    *out = NULL;
    memset(&held, 0, sizeof(held));
    ix = (db_index_t *)db_calloc(db, 1, sizeof(*ix));
    if (!ix) return db_alloc_error(db);
    ix->count = count;
    memcpy(ix->columns, columns, count * sizeof(*columns));
    if (options) ix->options = *options;
    else db_index_default_options(db, DB_METHOD_BTREE, &ix->options);
    ix->name = db_copy(db, name, strlen(name));
    status = ix->name ? chains_init(db, &ix->chains, ix->options.map) : db_alloc_error(db);
    if (status != DB_OK) {
        db_free(db, ix->name);
        db_free(db, ix);
        return status;
    }
    status = grow(db, &ix->chains, ds_vec_size(&t->rows));
    if (status == DB_OK && db_map_reserve(&ix->chains.heads, ds_vec_size(&t->rows) - t->holes) != DS_OK)
        status = db_alloc_error(db);
    for (pos = 0; status == DB_OK && pos < ds_vec_size(&t->rows); pos++) {
        row = db_row_peek(db, t, db_slot(t, pos), &held);
        if (row && row_hash(ix, row, &h)) link_slot(ix, h, pos);
    }
    db_row_holder_release(db, &held);
    if (status == DB_OK) status = db_row_fault_check(db);
    if (status != DB_OK) {
        db_index_free(db, ix);
        return status;
    }
    *out = ix;
    return DB_OK;
}

void db_index_free(db_t *db, db_index_t *ix)
{
    if (!ix) return;
    order_drop(ix);
    db_text_drop(ix);
    db_json_drop(ix);
    db_spatial_drop(ix);
    db_period_drop(ix);
    db_hnsw_drop(ix);
    chains_destroy(db, &ix->chains);
    db_free(db, ix->name);
    db_free(db, ix);
}

void db_indexes_destroy(db_t *db, db_table_t *t)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) db_index_free(db, index_at(t, i));
    ds_vec_destroy(&t->indexes);
    db_index_build_free(db, t);
}

/* ---- builds while writes go on (CREATE INDEX CONCURRENTLY) --------------
 * The index starts empty, its chains with room for the rows there are;
 * the builder links them in order, a budget at a time, each as it then
 * is, while writes keep the rows it has passed and the rows inserted
 * since (db_index_build_t). Once it has passed them all, the index is
 * the one a build now would make, and writes keep it whole until CREATE
 * INDEX publishes it. */

static db_status_t build_reset(db_t *db, db_table_t *t, db_index_build_t *b)
{
    db_index_chains_t *c;
    db_status_t status;
    c = &b->index->chains;
    db_map_clear(&c->heads);
    status = grow(db, c, ds_vec_size(&t->rows));
    if (status == DB_OK && db_map_reserve(&c->heads, ds_vec_size(&t->rows) - t->holes) != DS_OK)
        status = db_alloc_error(db);
    b->next = 0;
    b->end = ds_vec_size(&t->rows);
    b->restart = status != DB_OK;
    return status;
}

db_status_t db_index_build_begin(db_t *db, db_table_t *t, const char *name, const size_t *columns,
                                 size_t count, const db_index_options_t *options)
{
    db_index_build_t *b;
    db_index_t *ix;
    db_status_t status;
    if (t->build) return db_fail_state(db, "55006", DB_BUSY, 0, "another index is being built on this table");
    b = (db_index_build_t *)db_calloc(db, 1, sizeof(*b));
    ix = b ? (db_index_t *)db_calloc(db, 1, sizeof(*ix)) : NULL;
    if (!ix) {
        db_free(db, b);
        return db_alloc_error(db);
    }
    ix->count = count;
    memcpy(ix->columns, columns, count * sizeof(*columns));
    if (options) ix->options = *options;
    else db_index_default_options(db, DB_METHOD_BTREE, &ix->options);
    ix->name = db_copy(db, name, strlen(name));
    status = ix->name ? chains_init(db, &ix->chains, ix->options.map) : db_alloc_error(db);
    if (status != DB_OK) {
        db_free(db, ix->name);
        db_free(db, ix);
        db_free(db, b);
        return status;
    }
    b->index = ix;
    status = build_reset(db, t, b);
    if (status != DB_OK) {
        db_index_free(db, ix);
        db_free(db, b);
        return status;
    }
    t->build = b;
    return DB_OK;
}

db_status_t db_index_build_rows(db_t *db, db_table_t *t, size_t budget, int *done)
{
    db_index_build_t *b;
    const db_value_t *row;
    db_row_holder_t held;
    unsigned long h;
    size_t stop;
    db_status_t status;
    *done = 0;
    b = t->build;
    if (!b) return db_fail(db, DB_NOT_FOUND, 0, "no index is being built on this table");
    if (b->failed)
        return db_fail_state(db, "55000", DB_STATE, 0, "the table's columns changed while the index was built");
    if (b->restart) {
        status = build_reset(db, t, b);
        if (status != DB_OK) return status;
    }
    /* Rows the build began with may have grown; the chains have room for
     * all of them, as inserts reserve it. */
    stop = b->end - b->next > budget ? b->next + budget : b->end;
    memset(&held, 0, sizeof(held));
    for (; b->next < stop; b->next++) {
        row = db_row_peek(db, t, db_slot(t, b->next), &held);
        if (row && row_hash(b->index, row, &h)) link_slot(b->index, h, b->next);
    }
    db_row_holder_release(db, &held);
    status = db_row_fault_check(db);
    if (status != DB_OK) return status;
    *done = b->next >= b->end;
    return DB_OK;
}

void db_index_build_free(db_t *db, db_table_t *t)
{
    if (!t->build) return;
    db_index_free(db, t->build->index);
    db_free(db, t->build);
    t->build = NULL;
}

/* The public face of the builds (db.h). */
void db_set_concurrent_builds(db_t *db, int on)
{
    if (db) db->concurrent_builds = on != 0;
}

static db_table_t *build_table(db_t *db, const char *table, const char *index)
{
    db_table_t **found;
    found = table ? (db_table_t **)ds_rh_map_get(&db->catalog, &table) : NULL;
    if (!found || !*found || !(*found)->build || (index && strcmp((*found)->build->index->name, index))) return NULL;
    return *found;
}

int db_index_build_of(db_stmt_t *stmt, char *table, size_t table_room, char *index, size_t index_room)
{
    const db_unique_def_t *def;
    db_table_t *t;
    if (!stmt || stmt->kind != ST_CREATE_INDEX || !(stmt->index_given & DB_INDEX_CONCURRENTLY) ||
        !ds_vec_size(&stmt->unique_defs) || !table_room || !index_room)
        return 0;
    def = (const db_unique_def_t *)ds_vec_at((ds_vec_t *)&stmt->unique_defs, 0);
    t = build_table(stmt->db, stmt->table_name, def->name);
    if (!t || t->build->failed || (!t->build->restart && t->build->next >= t->build->end) ||
        strlen(t->name) >= table_room || strlen(def->name) >= index_room)
        return 0;
    strcpy(table, t->name);
    strcpy(index, def->name);
    return 1;
}

db_status_t db_index_build_step(db_t *db, const char *table, const char *index, size_t budget, int *done)
{
    db_table_t *t;
    db_status_t status;
    *done = 0;
    db_clear_error(db);
    t = build_table(db, table, index);
    if (!t) {
        /* Gone (its table dropped): the statement says what remains. */
        *done = 1;
        return DB_OK;
    }
    status = db_index_build_rows(db, t, budget, done);
    if (status != DB_OK) {
        /* Its columns changed, or memory ran out: the statement, run
         * again, says which. */
        if (!t->build->failed) t->build->failed = 2;
        *done = 1;
        db_clear_error(db);
    }
    return DB_OK;
}

void db_index_build_cancel(db_t *db, const char *table, const char *index)
{
    db_table_t *t;
    t = build_table(db, table, index);
    if (t) db_index_build_free(db, t);
}

/* Room for `slots` row slots and `keys` more chains in every index. */
db_status_t db_index_reserve(db_t *db, db_table_t *t, size_t slots, size_t keys)
{
    db_index_t *ix;
    size_t i, n;
    db_status_t status;
    n = kept_count(t);
    for (i = 0; i < n; i++) {
        ix = kept_at(t, i);
        status = grow(db, &ix->chains, slots);
        if (status != DB_OK) return status;
        if (db_map_reserve(&ix->chains.heads, db_map_size(&ix->chains.heads) + keys) != DS_OK)
            return db_alloc_error(db);
    }
    if (t->build && !t->build->restart && !t->build->failed) {
        ix = t->build->index;
        status = grow(db, &ix->chains, slots);
        if (status != DB_OK) return status;
        if (db_map_reserve(&ix->chains.heads, db_map_size(&ix->chains.heads) + keys) != DS_OK)
            return db_alloc_error(db);
    }
    return DB_OK;
}

/* Whether a build in progress holds the row at pos (see db_index_build_t). */
static int build_holds(const db_index_build_t *b, size_t pos)
{
    return !b->restart && !b->failed && (pos < b->next || pos >= b->end) && pos < b->index->chains.capacity;
}

/* After db_index_reserve: cannot fail. */
void db_index_link(db_table_t *t, const db_value_t *row, size_t pos)
{
    db_index_t *ix;
    unsigned long h;
    size_t i, n;
    n = kept_count(t);
    for (i = 0; i < n; i++) {
        ix = kept_at(t, i);
        if (row_hash(ix, row, &h)) link_slot(ix, h, pos);
        if (ix->order) order_note(ix, pos);
        if (ix->text) db_text_note(ix, pos);
        if (ix->json) db_json_note(ix, pos);
        if (ix->space) db_spatial_note(ix, pos);
        if (ix->period) db_period_note(ix, pos);
        if (ix->vector) db_hnsw_note(ix, pos);
    }
    if (t->build && build_holds(t->build, pos) && row_hash(t->build->index, row, &h))
        link_slot(t->build->index, h, pos);
}

/* Without a reservation: on failure the row is in no index. */
db_status_t db_index_insert(db_t *db, db_table_t *t, const db_value_t *row, size_t pos)
{
    db_status_t status;
    status = db_index_reserve(db, t, pos + 1, 1);
    if (status != DB_OK) return status;
    db_index_link(t, row, pos);
    return DB_OK;
}

void db_index_unlink(db_table_t *t, const db_value_t *row, size_t pos)
{
    db_index_t *ix;
    unsigned long h;
    size_t i, n;
    n = kept_count(t);
    for (i = 0; i < n; i++) {
        ix = kept_at(t, i);
        if (pos < ix->chains.capacity && row_hash(ix, row, &h)) unlink_slot(ix, h, pos);
        if (ix->text) db_text_note(ix, pos);
        if (ix->json) db_json_note(ix, pos);
        if (ix->space) db_spatial_note(ix, pos);
        if (ix->period) db_period_note(ix, pos);
        if (ix->vector) db_hnsw_note(ix, pos);
    }
    if (t->build && build_holds(t->build, pos) && row_hash(t->build->index, row, &h))
        unlink_slot(t->build->index, h, pos);
}

/* Does an update from `other` to `row` leave index ix as it is? Its cells
 * the same, bit for bit: its chains, and whatever it built of them (an
 * ordered view, inverted texts or documents, an R-tree, an interval tree,
 * a graph), hold what they held. An index of expressions alone takes
 * every update. The answer reads only the two rows and the index's
 * columns, never the structures a note may drop (spatial_delta_limit),
 * so taking the old row out and putting the new one in ask the same. */
static int index_same(const db_index_t *ix, const db_value_t *row, const db_value_t *other)
{
    size_t j;
    if (!ix->count) return 0;
    for (j = 0; j < ix->count; j++)
        if (!db_cell_identical(&row[ix->columns[j]], &other[ix->columns[j]])) return 0;
    return 1;
}

/* db_index_unlink of an update's old row `row`, its new one `other`: the
 * indexes whose cells it keeps keep their entries (a build in progress
 * takes the whole of it). */
void db_index_unlink_changed(db_table_t *t, const db_value_t *row, const db_value_t *other, size_t pos)
{
    db_index_t *ix;
    unsigned long h;
    size_t i, n;
    if (t->build) {
        db_index_unlink(t, row, pos);
        return;
    }
    n = kept_count(t);
    for (i = 0; i < n; i++) {
        ix = kept_at(t, i);
        if (index_same(ix, row, other)) continue;
        if (pos < ix->chains.capacity && row_hash(ix, row, &h)) unlink_slot(ix, h, pos);
        if (ix->text) db_text_note(ix, pos);
        if (ix->json) db_json_note(ix, pos);
        if (ix->space) db_spatial_note(ix, pos);
        if (ix->period) db_period_note(ix, pos);
        if (ix->vector) db_hnsw_note(ix, pos);
    }
}

/* db_index_link of an update's new row `row`, its old one `other`. */
void db_index_link_changed(db_table_t *t, const db_value_t *row, const db_value_t *other, size_t pos)
{
    db_index_t *ix;
    unsigned long h;
    size_t i, n;
    if (t->build) {
        db_index_link(t, row, pos);
        return;
    }
    n = kept_count(t);
    for (i = 0; i < n; i++) {
        ix = kept_at(t, i);
        if (index_same(ix, row, other)) continue;
        if (row_hash(ix, row, &h)) link_slot(ix, h, pos);
        if (ix->order) order_note(ix, pos);
        if (ix->text) db_text_note(ix, pos);
        if (ix->json) db_json_note(ix, pos);
        if (ix->space) db_spatial_note(ix, pos);
        if (ix->period) db_period_note(ix, pos);
        if (ix->vector) db_hnsw_note(ix, pos);
    }
}

/* VACUUM moves a row from slot `from` down to `to`, in increasing order. */
void db_index_repoint(db_table_t *t, const db_value_t *row, size_t from, size_t to)
{
    db_index_t *ix;
    db_index_chains_t *c;
    unsigned long h;
    size_t i, n, *head;
    /* Rows renumbered: a build in progress starts over. */
    if (t->build && from != to) t->build->restart = 1;
    n = kept_count(t);
    for (i = 0; i < n; i++) {
        ix = kept_at(t, i);
        c = &ix->chains;
        /* Rows renumbered: the view is built again when next wanted; an
         * HNSW graph's nodes follow their rows. */
        if (from != to) {
            order_drop(ix);
            db_text_drop(ix);
            db_json_drop(ix);
            db_spatial_drop(ix);
            db_period_drop(ix);
            db_hnsw_repoint(ix, from, to);
        }
        if (from == to || !row_hash(ix, row, &h)) continue;
        c->next[to] = c->next[from];
        c->prev[to] = c->prev[from];
        if (c->prev[from] != DB_NONE) c->next[c->prev[from]] = to;
        else {
            head = (size_t *)db_map_get(&c->heads, &h);
            if (head) *head = to;
        }
        if (c->next[from] != DB_NONE) c->prev[c->next[from]] = to;
    }
}

/* TRUNCATE: empty chains go in; the old ones wait for commit or undo. */
db_status_t db_index_swap_empty(db_t *db, db_table_t *t, db_index_chains_t **old)
{
    db_index_chains_t *chains, swap;
    size_t i, n;
    db_status_t status;
    *old = NULL;
    /* TRUNCATE, or its undo: a build in progress starts over, and the
     * keys' companions go (made again when wanted). */
    if (t->build) t->build->restart = 1;
    db_unique_drop_companions(db, t);
    n = ds_vec_size(&t->indexes);
    if (!n) return DB_OK;
    chains = (db_index_chains_t *)db_calloc(db, n, sizeof(*chains));
    if (!chains) return db_alloc_error(db);
    for (i = 0; i < n; i++) {
        status = chains_init(db, &chains[i], index_at(t, i)->options.map);
        if (status != DB_OK) {
            while (i--) chains_destroy(db, &chains[i]);
            db_free(db, chains);
            return status;
        }
    }
    for (i = 0; i < n; i++) {
        swap = index_at(t, i)->chains;
        index_at(t, i)->chains = chains[i];
        chains[i] = swap;
        order_drop(index_at(t, i));
        db_text_drop(index_at(t, i));
        db_json_drop(index_at(t, i));
        db_spatial_drop(index_at(t, i));
        db_period_drop(index_at(t, i));
        db_hnsw_drop(index_at(t, i));
    }
    *old = chains;
    return DB_OK;
}

void db_index_restore(db_t *db, db_table_t *t, db_index_chains_t *old, size_t count, int keep_current)
{
    size_t i;
    if (t->build) t->build->restart = 1;
    db_unique_drop_companions(db, t);
    if (!old) return;
    for (i = 0; i < count && i < ds_vec_size(&t->indexes); i++) {
        order_drop(index_at(t, i));
        db_text_drop(index_at(t, i));
        db_json_drop(index_at(t, i));
        db_spatial_drop(index_at(t, i));
        db_period_drop(index_at(t, i));
        db_hnsw_drop(index_at(t, i));
    }
    for (i = 0; i < count; i++) {
        if (keep_current || i >= ds_vec_size(&t->indexes)) chains_destroy(db, &old[i]);
        else {
            chains_destroy(db, &index_at(t, i)->chains);
            index_at(t, i)->chains = old[i];
        }
    }
    db_free(db, old);
}

int db_index_uses(const db_table_t *t, size_t column)
{
    db_index_t *ix;
    size_t i, j;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = index_at(t, i);
        for (j = 0; j < ix->count; j++) if (ix->columns[j] == column) return 1;
    }
    return 0;
}

void db_index_shift(db_table_t *t, size_t column, int delta)
{
    db_index_t *ix;
    size_t i, j, n;
    n = kept_count(t);
    for (i = 0; i < n; i++) {
        ix = kept_at(t, i);
        for (j = 0; j < ix->count; j++) {
            if (delta < 0 && ix->columns[j] > column) ix->columns[j]--;
            else if (delta > 0 && ix->columns[j] >= column) ix->columns[j]++;
        }
    }
    /* The columns changed under a build in progress: it fails. */
    if (t->build) t->build->failed = 1;
}

/* The integrity check: every indexed row sits in the chain of its hash,
 * the links agree both ways, and the chains hold nothing else. */
db_status_t db_index_check(db_t *db, db_table_t *t)
{
    db_index_t *ix;
    db_index_chains_t *c;
    const db_value_t *row;
    unsigned long h, other;
    const void *key;
    void *value;
    db_row_holder_t held, before;
    size_t i, pos, live, chained, cursor, *head, at;
    memset(&held, 0, sizeof(held));
    memset(&before, 0, sizeof(before));
    for (i = 0; i < kept_count(t); i++) {
        ix = kept_at(t, i);
        c = &ix->chains;
        live = 0;
        for (pos = 0; pos < ds_vec_size(&t->rows); pos++) {
            row = db_row_peek(db, t, db_slot(t, pos), &held);
            if (!row || !row_hash(ix, row, &h)) continue;
            live++;
            if (pos >= c->capacity) return db_fail(db, DB_CORRUPT, 0, "index chains miss a row");
            if (c->prev[pos] == DB_NONE) {
                head = (size_t *)db_map_get(&c->heads, &h);
                if (!head || *head != pos) return db_fail(db, DB_CORRUPT, 0, "index chain head is wrong");
            } else if (c->prev[pos] >= ds_vec_size(&t->rows) || c->next[c->prev[pos]] != pos ||
                       !db_slot(t, c->prev[pos])->stored ||
                       !row_hash(ix, db_row_peek(db, t, db_slot(t, c->prev[pos]), &before), &other) ||
                       other != h) return db_fail(db, DB_CORRUPT, 0, "index chain link is wrong");
            if (c->next[pos] != DB_NONE && (c->next[pos] >= ds_vec_size(&t->rows) || c->prev[c->next[pos]] != pos))
                return db_fail(db, DB_CORRUPT, 0, "index chain link is wrong");
        }
        chained = 0;
        cursor = 0;
        while (db_map_next(&c->heads, &cursor, &key, &value)) {
            for (at = *(size_t *)value; at != DB_NONE && chained <= live; at = c->next[at]) chained++;
        }
        if (chained != live) return db_fail(db, DB_CORRUPT, 0, "index chains hold the wrong rows");
        if (ix->order && order_check(db, t, ix) != DB_OK) return db->error.code;
        if (ix->text && db_text_check(db, t, ix) != DB_OK) return db->error.code;
        if (ix->json && db_json_check(db, t, ix) != DB_OK) return db->error.code;
        if (ix->space && !db_spatial_valid(ix)) return db_fail(db, DB_CORRUPT, 0, "invalid spatial index");
        if (ix->period && !db_period_valid(ix)) return db_fail(db, DB_CORRUPT, 0, "invalid period index");
    }
    db_row_holder_release(db, &held);
    db_row_holder_release(db, &before);
    return db_row_fault_check(db);
}

/* An index name is unique in the database. */
db_index_t *db_index_named(db_t *db, const char *name, db_table_t **table, db_unique_t **unique)
{
    size_t cursor, i;
    const void *key;
    void *value;
    db_table_t *t;
    db_unique_t *u;
    cursor = 0;
    *table = NULL;
    *unique = NULL;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        t = *(db_table_t **)value;
        for (i = 0; i < ds_vec_size(&t->indexes); i++)
            if (!strcmp(index_at(t, i)->name, name)) { *table = t; return index_at(t, i); }
        for (i = 0; i < ds_vec_size(&t->uniques); i++) {
            u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
            if (u->index && !strcmp(u->name, name)) { *table = t; *unique = u; return NULL; }
        }
    }
    return NULL;
}

/* Values whose hash and equality agree with the stored cells: the same
 * type, exact numbers with exact numbers, DATE with TIMESTAMP, and no
 * DOUBLE against an exact number. */
int db_index_key_usable(const db_table_t *t, const size_t *columns, size_t count, const db_value_t *key)
{
    db_column_t *col;
    size_t j;
    int a, b;
    for (j = 0; j < count; j++) {
        if (key[j].type == DB_NULL) continue;
        /* The index holds values as they are: no other collation finds them. */
        if (db_collation_tag(&key[j])) return 0;
        col = (db_column_t *)ds_vec_at((ds_vec_t *)&t->columns, columns[j]);
        if (col->type == DB_TEXT && col->collation) return 0;
        a = col->type;
        b = key[j].type;
        if (a == b) continue;
        if ((a == DB_INTEGER || db_is_wide(a)) && (b == DB_INTEGER || db_is_wide(b))) continue;
        if ((a == DB_DATE || a == DB_TIMESTAMP) && (b == DB_DATE || b == DB_TIMESTAMP)) continue;
        return 0;
    }
    return 1;
}

/* Each row whose cells equal `key` (in index column order), newest
 * first, passed to visit until it returns other than DB_OK, which ends
 * the walk with that status. The row is valid only during the call. */
db_status_t db_index_each(db_t *db, const db_index_t *ix, const db_table_t *t, const db_value_t *key,
                          db_status_t (*visit)(void *user, const db_value_t *row), void *user)
{
    const db_index_chains_t *c;
    const size_t *head;
    const db_value_t *row;
    db_row_holder_t held;
    unsigned long h;
    size_t pos, j;
    db_status_t status;
    for (j = 0; j < ix->count; j++) if (key[j].type == DB_NULL) return DB_OK;
    memset(&held, 0, sizeof(held));
    c = &ix->chains;
    h = db_tuple_hash(key, ix->count);
    head = (const size_t *)db_map_get(&c->heads, &h);
    status = DB_OK;
    for (pos = head ? *head : DB_NONE; pos != DB_NONE && status == DB_OK; pos = c->next[pos]) {
        row = db_row_peek(db, (db_table_t *)t, db_slot((db_table_t *)t, pos), &held);
        if (!row) continue;
        /* One INTEGER, the usual key, directly; the rest as compared. */
        if (ix->count == 1 && key->type == DB_INTEGER && row[ix->columns[0]].type == DB_INTEGER)
            j = row[ix->columns[0]].u.basic.integer == key->u.basic.integer;
        else for (j = 0; j < ix->count && !db_compare_values(&row[ix->columns[j]], &key[j]); j++) {}
        if (j == ix->count) status = visit(user, row);
    }
    db_row_holder_release(db, &held);
    return status;
}

/* Slots whose cells equal `key` (in index column order), newest first;
 * returns how many there are, storing at most `capacity`. */
size_t db_index_find(db_t *db, const db_index_t *ix, const db_table_t *t, const db_value_t *key, size_t *slots,
                     size_t capacity)
{
    const db_index_chains_t *c;
    const size_t *head;
    const db_value_t *row;
    db_row_holder_t held;
    unsigned long h;
    size_t pos, j, n;
    memset(&held, 0, sizeof(held));
    for (j = 0; j < ix->count; j++) if (key[j].type == DB_NULL) return 0;
    c = &ix->chains;
    h = db_tuple_hash(key, ix->count);
    head = (const size_t *)db_map_get(&c->heads, &h);
    n = 0;
    for (pos = head ? *head : DB_NONE; pos != DB_NONE; pos = c->next[pos]) {
        row = db_row_peek(db, (db_table_t *)t, db_slot((db_table_t *)t, pos), &held);
        for (j = 0; j < ix->count && !db_compare_values(&row[ix->columns[j]], &key[j]); j++) {}
        if (j < ix->count) continue;
        if (n < capacity) slots[n] = pos;
        n++;
    }
    db_row_holder_release(db, &held);
    return n;
}
