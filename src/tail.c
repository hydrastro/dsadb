/* The changed slots of an indexed live table and the keys they own, in
 * two levels (tail.h).
 *
 * Level 0 is two hash maps: versions by 32-bit slot and owners by
 * encoded key. Level 1 is three B+ trees (DSA's paged B+ tree) on pages
 * of one private temporary file each: versions by slot, owners by key,
 * and the owners again under the complement of their keys, so that the
 * largest key at or below one is a forward walk too. A level-0 entry
 * shadows a level-1 one: a version with ID 0, or an owner of slot MAX,
 * removes it until the next move. A bitmap over slots says which have a
 * level-1 version, and a Bloom filter which keys may have a level-1
 * owner, so most lookups of unchanged rows never reach the pages.
 *
 * Moving level 0 writes its entries in key order into the trees and
 * empties the maps. It runs when level 0 outgrows its limit, between
 * changes; if it fails, level 0 keeps its entries (and still shadows
 * whatever reached the trees), so lookups stay right and a later move
 * tries again.
 *
 * A flush in the background (snapshot.c) freezes level 0: its maps and
 * codes stand still between a new level 0 and level 1 while a child
 * writes them as a run, and go once the run is the tail's
 * (db_tail_frozen_done), or come back into level 0 (db_tail_thaw). Level
 * 0 does not move to level 1 meanwhile (the frozen changes would shadow
 * newer ones). */
#include "tail.h"
#include "runs.h"
#include "cipher.h"

#include <dsa/structures/ab_tree.h>
#include <dsa/structures/paged_btree.h>
#include <dsa/structures/pager.h>
#include <dsa/structures/rh_map.h>

#include <stdlib.h>
#include <string.h>

#define LIVE_MAX 0xFFFFFFFFUL
#define TREE_PAGE 4096
#define LEVEL0_MIN 4096UL           /* Slots level 0 always keeps. */
#define SLOT_BYTES_AT_WORST 146UL    /* A level-0 slot at the lowest hash load. */
#define BLOOM_BITS_PER_KEY 16UL
#define BLOOM_MAX_BITS (1UL << 30)
#define BLOOM_PROBES 7
#define CODE_BYTES_AT_WORST 16UL     /* A level-0 code, its tree's nodes included. */

enum { TREE_VERSIONS, TREE_OWNERS, TREE_MIRROR, TREES };

typedef struct live_tree {
    ds_page_store_t store;
    ds_pager_t pager;
    ds_pbtree_t tree;
    db_keyring_t *keys;
    int store_open, pager_open;
} live_tree_t;

typedef struct live_level1 {
    live_tree_t trees[TREES];
    unsigned char *present;          /* bit per slot: a level-1 version */
    unsigned long present_bits;
    unsigned char *bloom;            /* level-1 owner keys */
    unsigned long bloom_bits, bloom_keys;
} live_level1_t;

struct db_tail {
    db_t *db;
    ds_rh_map_t versions;            /* 32-bit slot -> live_version_t */
    ds_rh_map_t owners;              /* encoded key -> 32-bit slot */
    unsigned long *ordered;          /* level 0's owned keys, sorted, on demand */
    size_t ordered_count;
    unsigned long edited;
    live_level1_t *level1;
    unsigned long moves;
    db_status_t failed;
    /* Codes (tail.h): a level-0 tree and, once they moved, a level-1 one
     * for each of code_sets posting columns. */
    size_t code_sets;
    ds_ab_tree_t *codes0;
    live_tree_t *codes1;
    unsigned long code0_count, codes_moved;
    int codes_dropped;
    /* Durable runs (runs.h), oldest first, and the table's place in each. */
    db_run_t **runs;
    size_t *run_tables, run_count, run_capacity;
    /* Level 0 frozen for a flush in the background, its versions with
     * edited set, its owned keys sorted on demand. */
    int frozen;
    ds_rh_map_t frozen_versions, frozen_owners;
    ds_ab_tree_t *frozen_codes;
    unsigned long frozen_edited, frozen_code_count;
    unsigned long *frozen_ordered;
    size_t frozen_ordered_count;
};

typedef struct owner_entry {
    unsigned long key;
    live_u32_t slot;
} owner_entry_t;

typedef struct version_entry {
    unsigned long slot;
    live_version_t version;
} version_entry_t;

static unsigned long slot_hash(const void *key, void *user)
{
    (void)user;
    return (unsigned long)*(const live_u32_t *)key;
}

static bool slot_equal(const void *a, const void *b, void *user)
{
    (void)user;
    return *(const live_u32_t *)a == *(const live_u32_t *)b;
}

static db_status_t tree_error(db_t *db, ds_status_t rc)
{
    if (rc == DS_ERR_ALLOC) return db_alloc_error(db);
    if (rc == DS_ERR_INVALID) return db_fail(db, DB_CORRUPT, 0, "invalid private tail page");
    return db_fail(db, DB_IO, 0, "private tail file I/O failed");
}

/* Level 0's maps, empty. */
static db_status_t level0_maps(db_t *db, ds_rh_map_t *versions, ds_rh_map_t *owners)
{
    ds_rh_map_config_t config;
    ds_rh_map_config_init(&config);
    config.context = &db->context;
    config.hash = slot_hash;
    config.equal = slot_equal;
    config.key_size = sizeof(live_u32_t);
    config.value_size = sizeof(live_version_t);
    if (ds_rh_map_init(versions, &config, 0) != DS_OK) return db_alloc_error(db);
    config.hash = ds_rh_map_hash_ulong;
    config.equal = ds_rh_map_equal_ulong;
    config.key_size = sizeof(unsigned long);
    config.value_size = sizeof(live_u32_t);
    if (ds_rh_map_init(owners, &config, 0) != DS_OK) {
        ds_rh_map_destroy(versions);
        return db_alloc_error(db);
    }
    return DB_OK;
}

db_status_t db_tail_open(db_t *db, db_tail_t **out)
{
    db_tail_t *t;
    *out = NULL;
    t = (db_tail_t *)db_calloc(db, 1, sizeof(*t));
    if (!t) return db_alloc_error(db);
    t->db = db;
    if (level0_maps(db, &t->versions, &t->owners) != DB_OK) {
        db_free(db, t);
        return db_alloc_error(db);
    }
    *out = t;
    return DB_OK;
}

static void tree_close(db_t *db, live_tree_t *x)
{
    if (x->pager_open) ds_pager_discard(&x->pager);
    if (x->store_open) ds_page_store_close(&x->store);
    db_keyring_free(db, x->keys);
    memset(x, 0, sizeof(*x));
}

static void level1_close(db_t *db, live_level1_t *l)
{
    int i;
    if (!l) return;
    for (i = 0; i < TREES; i++) tree_close(db, &l->trees[i]);
    db_free(db, l->present);
    db_free(db, l->bloom);
    db_free(db, l);
}

static void codes_close(db_tail_t *t)
{
    size_t i;
    for (i = 0; t->codes0 && i < t->code_sets; i++) ds_ab_destroy(&t->codes0[i]);
    for (i = 0; t->codes1 && i < t->code_sets; i++) tree_close(t->db, &t->codes1[i]);
    db_free(t->db, t->codes0);
    db_free(t->db, t->codes1);
    t->codes0 = NULL;
    t->codes1 = NULL;
    t->code0_count = 0;
}

static void frozen_drop(db_tail_t *t);

void db_tail_close(db_tail_t *t)
{
    size_t i;
    if (!t) return;
    frozen_drop(t);
    for (i = 0; i < t->run_count; i++) db_run_release(t->runs[i]);
    db_free(t->db, t->runs);
    db_free(t->db, t->run_tables);
    codes_close(t);
    ds_rh_map_destroy(&t->versions);
    ds_rh_map_destroy(&t->owners);
    db_free(t->db, t->ordered);
    level1_close(t->db, t->level1);
    db_free(t->db, t);
}

/* A tree's pager keeps frames pages: inner pages stay cached, and a split
 * through a few levels has the frames it pins. */
static db_status_t tree_open(db_t *db, live_tree_t *x, size_t frames, size_t value_size)
{
    db_status_t status;
    ds_status_t rc;
    status = db_private_store(db, TREE_PAGE, DB_MEMBER_TAIL, &x->store, &x->keys);
    if (status != DB_OK) return status;
    x->store_open = 1;
    rc = ds_pager_init(&x->pager, &x->store, frames, NULL, &db->context);
    if (rc != DS_OK) return tree_error(db, rc);
    x->pager_open = 1;
    rc = ds_pbtree_open(&x->tree, &x->pager, value_size);
    return rc == DS_OK ? DB_OK : tree_error(db, rc);
}

static db_status_t level1_open(db_tail_t *t)
{
    live_level1_t *l;
    db_status_t status;
    size_t frames;
    int i;
    if (t->level1) return DB_OK;
    l = (live_level1_t *)db_calloc(t->db, 1, sizeof(*l));
    if (!l) return db_alloc_error(t->db);
    /* A sixteenth of the memory budget across the three pagers. */
    frames = t->db->config.memory_limit / 16 / TREES / TREE_PAGE;
    if (frames < 16) frames = 16;
    if (frames > 4096) frames = 4096;
    status = DB_OK;
    for (i = 0; i < TREES && status == DB_OK; i++)
        status = tree_open(t->db, &l->trees[i], frames, i == TREE_VERSIONS ? sizeof(live_version_t) :
                                                                              sizeof(live_u32_t));
    if (status != DB_OK) {
        level1_close(t->db, l);
        return status;
    }
    t->level1 = l;
    return DB_OK;
}

static int present(const live_level1_t *l, unsigned long slot)
{
    return l && slot < l->present_bits && (l->present[slot / 8] >> (slot % 8)) & 1;
}

static void mark_present(live_level1_t *l, unsigned long slot, int on)
{
    if (on) l->present[slot / 8] |= (unsigned char)(1u << (slot % 8));
    else l->present[slot / 8] &= (unsigned char)~(1u << (slot % 8));
}

static unsigned long mix(unsigned long x)
{
    x ^= x >> 16;
    x *= 0x7FEB352DUL;
    x ^= x >> 15;
    x *= 0x846CA68BUL;
    x ^= x >> 16;
    return x;
}

static unsigned long bloom_bit(const live_level1_t *l, unsigned long key, int i)
{
    unsigned long a, b;
    a = mix(key);
    b = mix(key ^ 0x9E3779B9UL ^ (key >> 16 >> 16)) | 1UL;
    return (a + (unsigned long)i * b) & (l->bloom_bits - 1);
}

static int bloom_may(const live_level1_t *l, unsigned long key)
{
    unsigned long bit;
    int i;
    if (!l || !l->bloom_keys) return 0;
    for (i = 0; i < BLOOM_PROBES; i++) {
        bit = bloom_bit(l, key, i);
        if (!((l->bloom[bit / 8] >> (bit % 8)) & 1)) return 0;
    }
    return 1;
}

static void bloom_add(live_level1_t *l, unsigned long key)
{
    unsigned long bit;
    int i;
    for (i = 0; i < BLOOM_PROBES; i++) {
        bit = bloom_bit(l, key, i);
        l->bloom[bit / 8] |= (unsigned char)(1u << (bit % 8));
    }
    l->bloom_keys++;
}

/* A filter with room for keys more keys than the owners tree holds, built
 * again from the tree's keys. */
static db_status_t bloom_grow(db_tail_t *t, unsigned long keys)
{
    live_level1_t *l;
    ds_pbtree_iter_t it;
    unsigned char *bits;
    unsigned long want, size;
    ds_status_t rc;
    l = t->level1;
    if (l->bloom_bits && keys <= l->bloom_bits / 10 && l->bloom_keys <= l->bloom_bits / 10 - keys) return DB_OK;
    want = ds_pbtree_size(&l->trees[TREE_OWNERS].tree) + keys;
    want = want > BLOOM_MAX_BITS / BLOOM_BITS_PER_KEY ? BLOOM_MAX_BITS : want * BLOOM_BITS_PER_KEY;
    for (size = 1024; size < want; size *= 2) {}
    bits = (unsigned char *)db_calloc(t->db, size / 8, 1);
    if (!bits) return db_alloc_error(t->db);
    db_free(t->db, l->bloom);
    l->bloom = bits;
    l->bloom_bits = size;
    l->bloom_keys = 0;
    rc = ds_pbtree_iter_init(&it, &l->trees[TREE_OWNERS].tree, 0);
    while (rc == DS_OK && ds_pbtree_iter_valid(&it)) {
        bloom_add(l, it.key);
        rc = ds_pbtree_iter_next(&it);
    }
    ds_pbtree_iter_destroy(&it);
    if (rc != DS_OK) {
        /* Keep every key possible rather than miss one. */
        memset(l->bloom, 0xFF, size / 8);
        l->bloom_keys = 1;
        return tree_error(t->db, rc);
    }
    return DB_OK;
}

static db_status_t present_grow(db_tail_t *t, unsigned long slot)
{
    live_level1_t *l;
    unsigned char *bits;
    unsigned long bits_wanted, bytes;
    l = t->level1;
    if (slot < l->present_bits) return DB_OK;
    bits_wanted = slot + 1;
    if (bits_wanted < l->present_bits * 2) bits_wanted = l->present_bits * 2;
    if (bits_wanted < 65536) bits_wanted = 65536;
    bytes = (bits_wanted + 7) / 8;
    bits = (unsigned char *)db_calloc(t->db, bytes, 1);
    if (!bits) return db_alloc_error(t->db);
    if (l->present) memcpy(bits, l->present, (l->present_bits + 7) / 8);
    db_free(t->db, l->present);
    l->present = bits;
    l->present_bits = bytes * 8;
    return DB_OK;
}

void db_tail_fail(db_tail_t *t, db_status_t status)
{
    if (t && !t->failed) t->failed = status == DB_OK ? DB_STATE : status;
}

static db_status_t refused(db_tail_t *t)
{
    return db_fail(t->db, t->failed, 0, "the table's change tail was not restored; reopen the database");
}

/* The newest run's version of slot. */
static db_status_t run_version(db_tail_t *t, unsigned long slot, live_version_t *out)
{
    db_status_t status;
    size_t i;
    for (i = t->run_count; i-- > 0;) {
        status = db_run_get_version(t->runs[i], t->run_tables[i], slot, out);
        if (status != DB_DONE) return status;
    }
    return DB_DONE;
}

/* Whether level 0 or level 1 has a version of slot (a removal mark too). */
static int private_version(const db_tail_t *t, unsigned long slot)
{
    live_u32_t key;
    key = (live_u32_t)slot;
    return ds_rh_map_contains(&t->versions, &key) || present(t->level1, slot);
}

db_status_t db_tail_find(db_tail_t *t, unsigned long slot, live_version_t *out)
{
    const live_version_t *x;
    live_u32_t key;
    ds_status_t rc;
    if (t->failed) return refused(t);
    key = (live_u32_t)slot;
    x = (const live_version_t *)ds_rh_map_get(&t->versions, &key);
    if (!x && t->frozen) x = (const live_version_t *)ds_rh_map_get(&t->frozen_versions, &key);
    if (x) {
        if (!x->id) return DB_DONE;
        *out = *x;
        return DB_ROW;
    }
    if (present(t->level1, slot)) {
        rc = ds_pbtree_get(&t->level1->trees[TREE_VERSIONS].tree, slot, out);
        if (rc == DS_OK) return DB_ROW;
        if (rc == DS_NOT_FOUND) return db_fail(t->db, DB_CORRUPT, 0, "missing private tail version");
        return tree_error(t->db, rc);
    }
    return run_version(t, slot, out);
}

db_status_t db_tail_set(db_tail_t *t, unsigned long slot, const live_version_t *x, const live_version_t *prior)
{
    live_u32_t key;
    ds_status_t rc;
    if (t->failed) return refused(t);
    if (slot >= LIVE_MAX || !x->id) return db_fail(t->db, DB_CORRUPT, 0, "live version out of range");
    key = (live_u32_t)slot;
    /* edited counts the private levels' versions: a prior from a run is
     * not one of them. */
    if (prior && prior->edited && !private_version(t, slot)) prior = NULL;
    rc = ds_rh_map_put(&t->versions, &key, x);
    if (rc != DS_OK && rc != DS_EXISTS) return db_store_error(t->db, rc);
    if (prior && prior->edited) t->edited--;
    if (x->edited) t->edited++;
    return DB_OK;
}

db_status_t db_tail_remove(db_tail_t *t, unsigned long slot, const live_version_t *prior)
{
    live_version_t gone;
    live_u32_t key;
    ds_status_t rc;
    if (t->failed) return refused(t);
    key = (live_u32_t)slot;
    if (present(t->level1, slot) || (t->frozen && ds_rh_map_contains(&t->frozen_versions, &key))) {
        memset(&gone, 0, sizeof(gone));
        rc = ds_rh_map_put(&t->versions, &key, &gone);
        if (rc != DS_OK && rc != DS_EXISTS) return db_store_error(t->db, rc);
    } else (void)ds_rh_map_remove(&t->versions, &key, NULL);
    if (prior && prior->edited) t->edited--;
    return DB_OK;
}

/* DB_ROW when level 1 maps the key, with its slot. */
static db_status_t level1_owner(db_tail_t *t, unsigned long key, unsigned long *slot)
{
    live_u32_t value;
    ds_status_t rc;
    if (!bloom_may(t->level1, key)) return DB_DONE;
    rc = ds_pbtree_get(&t->level1->trees[TREE_OWNERS].tree, key, &value);
    if (rc == DS_NOT_FOUND) return DB_DONE;
    if (rc != DS_OK) return tree_error(t->db, rc);
    *slot = (unsigned long)value;
    return DB_ROW;
}

db_status_t db_tail_owner(db_tail_t *t, unsigned long key, unsigned long *slot)
{
    const live_u32_t *value;
    db_status_t status;
    size_t i;
    if (t->failed) return refused(t);
    value = (const live_u32_t *)ds_rh_map_get(&t->owners, &key);
    if (!value && t->frozen) value = (const live_u32_t *)ds_rh_map_get(&t->frozen_owners, &key);
    if (value) {
        if ((unsigned long)*value == LIVE_MAX) return DB_DONE;
        *slot = (unsigned long)*value;
        return DB_ROW;
    }
    status = level1_owner(t, key, slot);
    /* A run's owner may be stale: callers check the slot's version. */
    for (i = t->run_count; status == DB_DONE && i-- > 0;)
        status = db_run_get_owner(t->runs[i], t->run_tables[i], key, slot);
    return status;
}

/* Whether a run may map key. */
static int runs_may_own(const db_tail_t *t, unsigned long key)
{
    size_t i;
    for (i = 0; i < t->run_count; i++)
        if (db_run_may_owner(t->runs[i], t->run_tables[i], key)) return 1;
    return 0;
}

static void forget_order(db_tail_t *t)
{
    db_free(t->db, t->ordered);
    t->ordered = NULL;
    t->ordered_count = 0;
}

db_status_t db_tail_own(db_tail_t *t, unsigned long key, unsigned long slot)
{
    live_u32_t value;
    ds_status_t rc;
    if (t->failed) return refused(t);
    if (slot >= LIVE_MAX) return db_fail(t->db, DB_CORRUPT, 0, "live slot out of range");
    value = (live_u32_t)slot;
    forget_order(t);
    rc = ds_rh_map_put(&t->owners, &key, &value);
    return rc == DS_OK || rc == DS_EXISTS ? DB_OK : db_store_error(t->db, rc);
}

db_status_t db_tail_disown(db_tail_t *t, unsigned long key, unsigned long slot)
{
    unsigned long owner;
    live_u32_t gone;
    db_status_t status;
    ds_status_t rc;
    status = db_tail_owner(t, key, &owner);
    if (status != DB_ROW) return status == DB_DONE ? DB_OK : status;
    if (owner != slot) return DB_OK;
    forget_order(t);
    /* Level 1 or a run may map the key (the filters cannot tell): a
     * removal mark, harmless if they do not, spares reading their pages.
     * The frozen level does when it has the key. */
    if (!bloom_may(t->level1, key) && !runs_may_own(t, key) &&
        !(t->frozen && ds_rh_map_contains(&t->frozen_owners, &key))) {
        (void)ds_rh_map_remove(&t->owners, &key, NULL);
        return DB_OK;
    }
    gone = (live_u32_t)LIVE_MAX;
    rc = ds_rh_map_put(&t->owners, &key, &gone);
    return rc == DS_OK || rc == DS_EXISTS ? DB_OK : db_store_error(t->db, rc);
}

static int compare_keys(const void *a, const void *b)
{
    unsigned long x, y;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return (x > y) - (x < y);
}

static db_status_t level0_order(db_tail_t *t)
{
    const void *k;
    void *v;
    size_t i, n;
    if (t->ordered) return DB_OK;
    n = ds_rh_map_size(&t->owners);
    if (!n) return DB_OK;
    if (n > DB_NONE / sizeof(unsigned long)) return db_fail(t->db, DB_LIMIT, 0, "too many live keys");
    t->ordered = (unsigned long *)db_alloc(t->db, n * sizeof(unsigned long));
    if (!t->ordered) return db_alloc_error(t->db);
    i = 0;
    t->ordered_count = 0;
    while (ds_rh_map_next(&t->owners, &i, &k, &v))
        if ((unsigned long)*(const live_u32_t *)v != LIVE_MAX)
            t->ordered[t->ordered_count++] = *(const unsigned long *)k;
    qsort(t->ordered, t->ordered_count, sizeof(unsigned long), compare_keys);
    return DB_OK;
}

/* Level 1's nearest key that level 0 does not shadow. */
static db_status_t level1_nearest(db_tail_t *t, unsigned long key, int reverse, unsigned long *found,
                                  unsigned long *slot)
{
    ds_pbtree_iter_t it;
    ds_status_t rc;
    db_status_t status;
    unsigned long k;
    if (!t->level1 || !ds_pbtree_size(&t->level1->trees[TREE_OWNERS].tree)) return DB_DONE;
    rc = ds_pbtree_iter_init(&it, &t->level1->trees[reverse ? TREE_MIRROR : TREE_OWNERS].tree,
                             reverse ? ~key : key);
    status = DB_DONE;
    while (rc == DS_OK && ds_pbtree_iter_valid(&it)) {
        k = reverse ? ~it.key : it.key;
        if (!ds_rh_map_contains(&t->owners, &k) && !(t->frozen && ds_rh_map_contains(&t->frozen_owners, &k))) {
            live_u32_t value;
            memcpy(&value, it.value, sizeof(value));
            *found = k;
            *slot = (unsigned long)value;
            status = DB_ROW;
            break;
        }
        if (DB_INTERRUPTED(t->db)) { status = DB_CANCELLED; break; }
        rc = ds_pbtree_iter_next(&it);
    }
    ds_pbtree_iter_destroy(&it);
    if (rc != DS_OK) return tree_error(t->db, rc);
    return status;
}

static db_status_t private_nearest(db_tail_t *t, unsigned long key, int reverse, unsigned long *found,
                                   unsigned long *slot);

/* With runs: the nearest key any level maps, its owner the newest
 * level's, kept only if that slot's newest version holds the key (an
 * older run's owner can be stale); else the search goes past it. */
db_status_t db_tail_nearest(db_tail_t *t, unsigned long key, int reverse, unsigned long *found,
                            unsigned long *slot)
{
    live_version_t x;
    db_status_t status;
    unsigned long best, k, s;
    size_t i;
    int have;
    if (t->failed) return refused(t);
    if (!t->run_count) return private_nearest(t, key, reverse, found, slot);
    for (;;) {
        have = 0;
        best = 0;
        status = private_nearest(t, key, reverse, &k, &s);
        if (status == DB_ROW) { best = k; have = 1; }
        else if (status != DB_DONE) return status;
        for (i = 0; i < t->run_count; i++) {
            status = db_run_near_owner(t->runs[i], t->run_tables[i], key, reverse, &k, &s);
            if (status == DB_ROW && (!have || (reverse ? k > best : k < best))) { best = k; have = 1; }
            else if (status != DB_ROW && status != DB_DONE) return status;
        }
        if (!have) return DB_DONE;
        status = db_tail_owner(t, best, &s);
        if (status == DB_ROW) {
            status = db_tail_find(t, s, &x);
            if (status == DB_ROW && x.page != (live_u32_t)LIVE_MAX && x.key == best) {
                *found = best;
                *slot = s;
                return DB_ROW;
            }
            if (status != DB_ROW && status != DB_DONE) return status;
        } else if (status != DB_DONE) return status;
        if (reverse ? !best : best == (unsigned long)-1) return DB_DONE;
        key = reverse ? best - 1 : best + 1;
        if (DB_INTERRUPTED(t->db)) return DB_CANCELLED;
    }
}

/* The frozen level's owned keys, sorted. */
static db_status_t frozen_order(db_tail_t *t)
{
    const void *k;
    void *v;
    size_t i, n;
    if (t->frozen_ordered || !t->frozen) return DB_OK;
    n = ds_rh_map_size(&t->frozen_owners);
    if (!n) return DB_OK;
    if (n > DB_NONE / sizeof(unsigned long)) return db_fail(t->db, DB_LIMIT, 0, "too many live keys");
    t->frozen_ordered = (unsigned long *)db_alloc(t->db, n * sizeof(unsigned long));
    if (!t->frozen_ordered) return db_alloc_error(t->db);
    i = 0;
    t->frozen_ordered_count = 0;
    while (ds_rh_map_next(&t->frozen_owners, &i, &k, &v))
        if ((unsigned long)*(const live_u32_t *)v != LIVE_MAX)
            t->frozen_ordered[t->frozen_ordered_count++] = *(const unsigned long *)k;
    qsort(t->frozen_ordered, t->frozen_ordered_count, sizeof(unsigned long), compare_keys);
    return DB_OK;
}

/* The frozen level's nearest key that level 0 does not shadow. */
static db_status_t frozen_nearest(db_tail_t *t, unsigned long key, int reverse, unsigned long *found,
                                  unsigned long *slot)
{
    const live_u32_t *value;
    db_status_t status;
    size_t lo, hi, mid;
    status = frozen_order(t);
    if (status != DB_OK || !t->frozen_ordered_count) return status == DB_OK ? DB_DONE : status;
    lo = 0;
    hi = t->frozen_ordered_count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (t->frozen_ordered[mid] < key || (reverse && t->frozen_ordered[mid] == key)) lo = mid + 1;
        else hi = mid;
    }
    for (;;) {
        unsigned long k;
        if (reverse) {
            if (!lo) return DB_DONE;
            k = t->frozen_ordered[--lo];
        } else {
            if (lo >= t->frozen_ordered_count) return DB_DONE;
            k = t->frozen_ordered[lo++];
        }
        if (ds_rh_map_contains(&t->owners, &k)) continue;
        value = (const live_u32_t *)ds_rh_map_get(&t->frozen_owners, &k);
        if (!value || (unsigned long)*value == LIVE_MAX) return db_fail(t->db, DB_CORRUPT, 0, "missing live key");
        *found = k;
        *slot = (unsigned long)*value;
        return DB_ROW;
    }
}

static db_status_t private_nearest(db_tail_t *t, unsigned long key, int reverse, unsigned long *found,
                                   unsigned long *slot)
{
    db_status_t status, deep;
    unsigned long deep_key, deep_slot;
    size_t lo, hi, mid;
    int near;
    deep_key = deep_slot = 0;
    status = level0_order(t);
    if (status != DB_OK) return status;
    near = 0;
    lo = 0;
    hi = t->ordered_count;
    while (lo < hi) {
        mid = lo + (hi - lo) / 2;
        if (t->ordered[mid] < key || (reverse && t->ordered[mid] == key)) lo = mid + 1;
        else hi = mid;
    }
    if (reverse) {
        if (lo) { lo--; near = 1; }
    } else near = lo < t->ordered_count;
    if (near) {
        const live_u32_t *value;
        *found = t->ordered[lo];
        value = (const live_u32_t *)ds_rh_map_get(&t->owners, found);
        if (!value || (unsigned long)*value == LIVE_MAX) return db_fail(t->db, DB_CORRUPT, 0, "missing live key");
        *slot = (unsigned long)*value;
    }
    if (t->frozen) {
        deep = frozen_nearest(t, key, reverse, &deep_key, &deep_slot);
        if (deep != DB_ROW && deep != DB_DONE) return deep;
        if (deep == DB_ROW && (!near || (reverse ? deep_key > *found : deep_key < *found))) {
            *found = deep_key;
            *slot = deep_slot;
            near = 1;
        }
    }
    deep = level1_nearest(t, key, reverse, &deep_key, &deep_slot);
    if (deep != DB_ROW && deep != DB_DONE) return deep;
    if (deep == DB_ROW && (!near || (reverse ? deep_key > *found : deep_key < *found))) {
        *found = deep_key;
        *slot = deep_slot;
        near = 1;
    }
    return near ? DB_ROW : DB_DONE;
}

unsigned long db_tail_private_count(const db_tail_t *t)
{
    unsigned long n;
    n = db_tail_fresh_count(t);
    if (t->frozen) n += (unsigned long)ds_rh_map_size(&t->frozen_versions);
    return n;
}

unsigned long db_tail_fresh_count(const db_tail_t *t)
{
    unsigned long n;
    n = (unsigned long)ds_rh_map_size(&t->versions);
    if (t->level1) n += ds_pbtree_size(&t->level1->trees[TREE_VERSIONS].tree);
    return n;
}

/* A slot in several levels counts in each: at least the slots. */
unsigned long db_tail_count(const db_tail_t *t)
{
    unsigned long n;
    size_t i;
    n = db_tail_private_count(t);
    for (i = 0; i < t->run_count; i++) n += db_run_versions(t->runs[i], t->run_tables[i]);
    return n;
}

unsigned long db_tail_edited(const db_tail_t *t)
{
    unsigned long n;
    size_t i;
    n = t->edited + (t->frozen ? t->frozen_edited : 0);
    for (i = 0; i < t->run_count; i++) n += db_run_edited(t->runs[i], t->run_tables[i]);
    return n;
}

int db_tail_spilled(const db_tail_t *t)
{
    return t->run_count || (t->level1 != NULL && (ds_pbtree_size(&t->level1->trees[TREE_VERSIONS].tree) ||
                                                  ds_pbtree_size(&t->level1->trees[TREE_OWNERS].tree)));
}

size_t db_tail_slots(const db_tail_t *t, unsigned long *slots)
{
    const void *k;
    void *v;
    size_t i, n;
    i = n = 0;
    while (ds_rh_map_next(&t->versions, &i, &k, &v))
        if (((const live_version_t *)v)->id) slots[n++] = (unsigned long)*(const live_u32_t *)k;
    i = 0;
    while (t->frozen && ds_rh_map_next(&t->frozen_versions, &i, &k, &v))
        if (((const live_version_t *)v)->id && !ds_rh_map_contains(&t->versions, k))
            slots[n++] = (unsigned long)*(const live_u32_t *)k;
    return n;
}

static int compare_versions(const void *a, const void *b)
{
    unsigned long x, y;
    x = ((const version_entry_t *)a)->slot;
    y = ((const version_entry_t *)b)->slot;
    return (x > y) - (x < y);
}

static int compare_owners(const void *a, const void *b)
{
    unsigned long x, y;
    x = ((const owner_entry_t *)a)->key;
    y = ((const owner_entry_t *)b)->key;
    return (x > y) - (x < y);
}

/* Level 0 moves in runs of this many entries, each sorted: a move needs
 * that much memory, however large level 0 has grown. */
#define MOVE_RUN 8192

static db_status_t move_versions(db_tail_t *t)
{
    live_level1_t *l;
    version_entry_t *list;
    const void *k;
    void *v;
    size_t i, n;
    ds_status_t rc;
    db_status_t status;
    live_u32_t key;
    l = t->level1;
    if (!ds_rh_map_size(&t->versions)) return DB_OK;
    list = (version_entry_t *)db_alloc(t->db, MOVE_RUN * sizeof(*list));
    if (!list) return db_alloc_error(t->db);
    status = DB_OK;
    while (status == DB_OK && ds_rh_map_size(&t->versions)) {
        /* A run of entries, sorted; on the pages, they leave level 0. */
        i = n = 0;
        while (n < MOVE_RUN && ds_rh_map_next(&t->versions, &i, &k, &v)) {
            list[n].slot = (unsigned long)*(const live_u32_t *)k;
            list[n].version = *(const live_version_t *)v;
            n++;
        }
        qsort(list, n, sizeof(*list), compare_versions);
        status = present_grow(t, list[n - 1].slot);
        for (i = 0; i < n && status == DB_OK; i++) {
            rc = DS_OK;
            if (!list[i].version.id) {
                if (present(l, list[i].slot)) {
                    rc = ds_pbtree_remove(&l->trees[TREE_VERSIONS].tree, list[i].slot);
                    if (rc == DS_OK || rc == DS_NOT_FOUND) mark_present(l, list[i].slot, 0);
                }
            } else {
                rc = ds_pbtree_put(&l->trees[TREE_VERSIONS].tree, list[i].slot, &list[i].version);
                if (rc == DS_OK || rc == DS_EXISTS) mark_present(l, list[i].slot, 1);
            }
            if (rc != DS_OK && rc != DS_EXISTS && rc != DS_NOT_FOUND) status = tree_error(t->db, rc);
        }
        /* Those that reached the pages leave level 0: a failure keeps the
         * rest there, still shadowing whatever got through. */
        for (n = i, i = 0; i < n; i++) {
            if (status != DB_OK && i == n - 1) break;
            key = (live_u32_t)list[i].slot;
            (void)ds_rh_map_remove(&t->versions, &key, NULL);
        }
    }
    db_free(t->db, list);
    return status;
}

static db_status_t move_owners(db_tail_t *t)
{
    live_level1_t *l;
    owner_entry_t *list;
    const void *k;
    void *v;
    size_t i, n;
    ds_status_t rc;
    db_status_t status;
    unsigned long slot;
    l = t->level1;
    n = ds_rh_map_size(&t->owners);
    if (!n) return DB_OK;
    status = bloom_grow(t, (unsigned long)n);
    if (status != DB_OK) return status;
    list = (owner_entry_t *)db_alloc(t->db, MOVE_RUN * sizeof(*list));
    if (!list) return db_alloc_error(t->db);
    while (status == DB_OK && ds_rh_map_size(&t->owners)) {
        i = n = 0;
        while (n < MOVE_RUN && ds_rh_map_next(&t->owners, &i, &k, &v)) {
            list[n].key = *(const unsigned long *)k;
            list[n].slot = *(const live_u32_t *)v;
            n++;
        }
        qsort(list, n, sizeof(*list), compare_owners);
        for (i = 0; i < n && status == DB_OK; i++) {
            if ((unsigned long)list[i].slot == LIVE_MAX) {
                status = level1_owner(t, list[i].key, &slot);
                if (status != DB_ROW) {
                    if (status == DB_DONE) status = DB_OK;
                    continue;
                }
                status = DB_OK;
                rc = ds_pbtree_remove(&l->trees[TREE_OWNERS].tree, list[i].key);
                if (rc == DS_OK || rc == DS_NOT_FOUND)
                    rc = ds_pbtree_remove(&l->trees[TREE_MIRROR].tree, ~list[i].key);
            } else {
                rc = ds_pbtree_put(&l->trees[TREE_OWNERS].tree, list[i].key, &list[i].slot);
                if (rc == DS_OK || rc == DS_EXISTS) {
                    bloom_add(l, list[i].key);
                    rc = ds_pbtree_put(&l->trees[TREE_MIRROR].tree, ~list[i].key, &list[i].slot);
                }
            }
            if (rc != DS_OK && rc != DS_EXISTS && rc != DS_NOT_FOUND) status = tree_error(t->db, rc);
        }
        for (n = i, i = 0; i < n; i++) {
            if (status != DB_OK && i == n - 1) break;
            (void)ds_rh_map_remove(&t->owners, &list[i].key, NULL);
        }
        forget_order(t);
    }
    db_free(t->db, list);
    return status;
}

/* ---- codes ------------------------------------------------------------ */

static int compare_words(const void *a, const void *b, void *user)
{
    unsigned long x, y;
    (void)user;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return (x > y) - (x < y);
}

static void codes_drop(db_tail_t *t)
{
    codes_close(t);
    t->codes_dropped = 1;
}

db_status_t db_tail_codes(db_tail_t *t, size_t sets)
{
    db_status_t saved;
    size_t i;
    if (t->code_sets || t->codes_dropped || !sets) return DB_OK;
    saved = t->db->allocation_error;
    t->code_sets = sets;
    t->codes0 = (ds_ab_tree_t *)db_calloc(t->db, sets, sizeof(*t->codes0));
    for (i = 0; t->codes0 && i < sets; i++)
        if (ds_ab_init(&t->codes0[i], 16, 64, sizeof(unsigned long), compare_words, NULL, &t->db->context) !=
            DS_OK) {
            while (i) ds_ab_destroy(&t->codes0[--i]);
            db_free(t->db, t->codes0);
            t->codes0 = NULL;
        }
    if (!t->codes0) {
        codes_drop(t);
        t->db->allocation_error = saved;
    }
    return DB_OK;
}

void db_tail_drop_codes(db_tail_t *t)
{
    if (t && t->code_sets && !t->codes_dropped) codes_drop(t);
}

int db_tail_coded(const db_tail_t *t)
{
    return t && t->codes0 && !t->codes_dropped && !t->failed;
}

int db_tail_codes_dropped(const db_tail_t *t)
{
    return t && t->codes_dropped;
}

void db_tail_code(db_tail_t *t, size_t set, unsigned long word)
{
    db_status_t saved;
    ds_status_t rc;
    if (!db_tail_coded(t) || set >= t->code_sets) return;
    saved = t->db->allocation_error;
    rc = ds_ab_insert(&t->codes0[set], &word);
    if (rc == DS_OK) t->code0_count++;
    else if (rc != DS_EXISTS) {
        codes_drop(t);
        t->db->allocation_error = saved;
    }
}

db_status_t db_tail_code_slots(db_tail_t *t, size_t set, unsigned long lo, unsigned long hi, unsigned long **slots,
                               size_t *count, size_t *capacity)
{
    ds_ab_cursor_t cursor;
    ds_pbtree_iter_t it;
    const unsigned long *item;
    unsigned long word, *bigger;
    ds_status_t rc;
    int level;
    if (!db_tail_coded(t) || set >= t->code_sets) return DB_OK;
    for (level = -1; level < 2; level++) {
        if (level == -1 && (!t->frozen || !t->frozen_codes)) continue;
        if (level == 1 && (!t->codes1 || !ds_pbtree_size(&t->codes1[set].tree))) break;
        rc = DS_OK;
        if (level == -1) ds_ab_cursor_seek(&t->frozen_codes[set], &lo, &cursor);
        else if (level == 0) ds_ab_cursor_seek(&t->codes0[set], &lo, &cursor);
        else rc = ds_pbtree_iter_init(&it, &t->codes1[set].tree, lo);
        for (;;) {
            if (level <= 0) {
                item = (const unsigned long *)ds_ab_cursor_item(&cursor);
                if (!item || *item > hi) break;
                word = *item;
            } else {
                if (rc != DS_OK || !ds_pbtree_iter_valid(&it) || it.key > hi) break;
                word = it.key;
            }
            if (*count == *capacity) {
                size_t room;
                room = *capacity ? 2 * *capacity : 64;
                bigger = (unsigned long *)db_alloc(t->db, room * sizeof(unsigned long));
                if (!bigger) {
                    if (level == 1) ds_pbtree_iter_destroy(&it);
                    return db_alloc_error(t->db);
                }
                if (*count) memcpy(bigger, *slots, *count * sizeof(unsigned long));
                db_free(t->db, *slots);
                *slots = bigger;
                *capacity = room;
            }
            (*slots)[(*count)++] = word & LIVE_MAX;
            if (level <= 0) ds_ab_cursor_next(&cursor);
            else rc = ds_pbtree_iter_next(&it);
        }
        if (level == 1) {
            ds_pbtree_iter_destroy(&it);
            if (rc != DS_OK) return tree_error(t->db, rc);
        }
    }
    for (level = 0; (size_t)level < t->run_count; level++) {
        db_status_t status;
        status = db_run_code_slots(t->runs[level], t->run_tables[level], set, lo, hi, slots, count, capacity);
        if (status != DB_OK) return status;
    }
    return DB_OK;
}

/* Level 0's codes onto the pages: in order, each tree emptied once its
 * words are there. Failing, the codes are given up, not the change. */
static void move_codes(db_tail_t *t)
{
    ds_ab_cursor_t cursor;
    const unsigned long *item;
    unsigned char none;
    db_status_t saved;
    size_t i, frames;
    ds_status_t rc;
    saved = t->db->allocation_error;
    if (!t->codes1) {
        t->codes1 = (live_tree_t *)db_calloc(t->db, t->code_sets, sizeof(*t->codes1));
        frames = t->db->config.memory_limit / 32 / t->code_sets / TREE_PAGE;
        if (frames < 16) frames = 16;
        if (frames > 1024) frames = 1024;
        for (i = 0; t->codes1 && i < t->code_sets; i++)
            if (tree_open(t->db, &t->codes1[i], frames, 1) != DB_OK) break;
        if (!t->codes1 || i < t->code_sets) {
            db_clear_error(t->db);
            t->db->allocation_error = saved;
            codes_drop(t);
            return;
        }
    }
    none = 0;
    for (i = 0; i < t->code_sets; i++) {
        ds_ab_cursor_first(&t->codes0[i], &cursor);
        while ((item = (const unsigned long *)ds_ab_cursor_item(&cursor)) != NULL) {
            rc = ds_pbtree_put(&t->codes1[i].tree, *item, &none);
            if (rc != DS_OK && rc != DS_EXISTS) {
                t->db->allocation_error = saved;
                codes_drop(t);
                return;
            }
            ds_ab_cursor_next(&cursor);
        }
        ds_ab_clear(&t->codes0[i]);
    }
    t->code0_count = 0;
    t->codes_moved++;
}

/* Level 0's codes past their share of the memory budget (half of it
 * when half). */
static int codes_due(const db_tail_t *t, int half)
{
    unsigned long most;
    most = (unsigned long)(t->db->config.memory_limit / 16 / CODE_BYTES_AT_WORST);
    if (half) most /= 2;
    return db_tail_coded(t) && t->code0_count > LEVEL0_MIN / (half ? 2 : 1) && t->code0_count > most;
}

static int slots_due(const db_tail_t *t, unsigned long limit, int half)
{
    if (!limit) limit = (unsigned long)(t->db->config.memory_limit / 4 / SLOT_BYTES_AT_WORST);
    if (limit < LEVEL0_MIN) limit = LEVEL0_MIN;
    if (half) limit /= 2;
    return ds_rh_map_size(&t->versions) > limit || ds_rh_map_size(&t->owners) > limit;
}

int db_tail_settle_due(const db_tail_t *t, unsigned long limit, int half)
{
    return !t->failed && (codes_due(t, half) || slots_due(t, limit, half));
}

db_status_t db_tail_settle(db_tail_t *t, unsigned long limit)
{
    db_status_t status;
    if (t->failed) return refused(t);
    /* Frozen, level 0 stays (the flush's end lets it move). */
    if (t->frozen) return DB_OK;
    if (codes_due(t, 0)) move_codes(t);
    if (!slots_due(t, limit, 0)) return DB_OK;
    status = level1_open(t);
    if (status == DB_OK) status = move_versions(t);
    if (status == DB_OK) status = move_owners(t);
    if (status == DB_OK) t->moves++;
    return status;
}

int db_tail_on_pages(const db_tail_t *t)
{
    size_t i;
    if (t->level1) return 1;
    for (i = 0; t->codes1 && i < t->code_sets; i++)
        if (ds_page_store_count(&t->codes1[i].store)) return 1;
    return 0;
}

void db_tail_stats(const db_tail_t *t, db_live_tail_stats_t *out)
{
    const void *k;
    void *v;
    size_t i;
    int j;
    i = 0;
    while (ds_rh_map_next(&t->versions, &i, &k, &v))
        out->memory_slots += ((const live_version_t *)v)->id != 0;
    i = 0;
    while (t->frozen && ds_rh_map_next(&t->frozen_versions, &i, &k, &v))
        out->memory_slots += ((const live_version_t *)v)->id != 0 && !ds_rh_map_contains(&t->versions, k);
    out->moves += t->moves;
    if (db_tail_coded(t)) {
        out->codes += t->code0_count + (t->frozen ? t->frozen_code_count : 0);
        for (i = 0; t->codes1 && i < t->code_sets; i++) {
            out->codes += ds_pbtree_size(&t->codes1[i].tree);
            out->pages += ds_page_store_count(&t->codes1[i].store);
        }
    } else if (t->codes_dropped) out->codes_dropped++;
    for (i = 0; i < t->run_count; i++) out->run_slots += db_run_versions(t->runs[i], t->run_tables[i]);
    if (!t->level1) return;
    out->page_slots += ds_pbtree_size(&t->level1->trees[TREE_VERSIONS].tree);
    out->page_keys += ds_pbtree_size(&t->level1->trees[TREE_OWNERS].tree);
    for (j = 0; j < TREES; j++) out->pages += ds_page_store_count(&t->level1->trees[j].store);
}

/* ---- durable runs ------------------------------------------------------ */

db_status_t db_tail_add_run(db_tail_t *t, struct db_run *run, size_t table)
{
    size_t sets;
    if (t->run_count == t->run_capacity) {
        size_t n;
        db_run_t **runs;
        size_t *tables;
        n = t->run_capacity ? t->run_capacity * 2 : 8;
        runs = (db_run_t **)db_alloc(t->db, n * sizeof(*runs));
        tables = (size_t *)db_alloc(t->db, n * sizeof(*tables));
        if (!runs || !tables) {
            db_free(t->db, runs);
            db_free(t->db, tables);
            return db_alloc_error(t->db);
        }
        if (t->run_count) {
            memcpy(runs, t->runs, t->run_count * sizeof(*runs));
            memcpy(tables, t->run_tables, t->run_count * sizeof(*tables));
        }
        db_free(t->db, t->runs);
        db_free(t->db, t->run_tables);
        t->runs = runs;
        t->run_tables = tables;
        t->run_capacity = n;
    }
    db_run_hold(run);
    t->runs[t->run_count] = run;
    t->run_tables[t->run_count] = table;
    t->run_count++;
    /* The codes stay whole only if the run has the table's. */
    sets = db_run_code_sets(run, table);
    if (!db_run_coded(run, table)) codes_drop(t);
    else if (sets) {
        (void)db_tail_codes(t, sets);
        if (t->code_sets != sets) codes_drop(t);
    }
    return DB_OK;
}

void db_tail_drop_runs(db_tail_t *t)
{
    size_t i;
    for (i = 0; i < t->run_count; i++) db_run_release(t->runs[i]);
    t->run_count = 0;
}

size_t db_tail_run_count(const db_tail_t *t)
{
    return t->run_count;
}

size_t db_tail_code_set_count(const db_tail_t *t)
{
    return t->code_sets;
}

db_status_t db_tail_export(db_tail_t *t, struct db_run_writer *w)
{
    ds_pbtree_iter_t it;
    live_version_t x;
    live_u32_t value;
    ds_status_t rc;
    db_status_t status;
    size_t i;
    if (t->failed) return refused(t);
    /* A frozen level that no run took (its flush given up) back in level
     * 0 first; then everything onto the pages: level 0's removals take
     * effect there, and the trees give each kind in order. */
    status = db_tail_thaw(t);
    if (status == DB_OK) status = level1_open(t);
    if (status == DB_OK) status = move_versions(t);
    if (status == DB_OK) status = move_owners(t);
    if (status != DB_OK) return status;
    if (db_tail_coded(t) && t->code0_count) move_codes(t);
    db_run_owners_hint(w, ds_pbtree_size(&t->level1->trees[TREE_OWNERS].tree));
    rc = ds_pbtree_iter_init(&it, &t->level1->trees[TREE_VERSIONS].tree, 0);
    while (rc == DS_OK && status == DB_OK && ds_pbtree_iter_valid(&it)) {
        memcpy(&x, it.value, sizeof(x));
        status = db_run_version(w, it.key, &x);
        if (status == DB_OK) rc = ds_pbtree_iter_next(&it);
    }
    ds_pbtree_iter_destroy(&it);
    if (rc != DS_OK) return tree_error(t->db, rc);
    if (status != DB_OK) return status;
    rc = ds_pbtree_iter_init(&it, &t->level1->trees[TREE_OWNERS].tree, 0);
    while (rc == DS_OK && status == DB_OK && ds_pbtree_iter_valid(&it)) {
        memcpy(&value, it.value, sizeof(value));
        status = db_run_owner(w, it.key, (unsigned long)value);
        if (status == DB_OK) rc = ds_pbtree_iter_next(&it);
    }
    ds_pbtree_iter_destroy(&it);
    if (rc != DS_OK) return tree_error(t->db, rc);
    for (i = 0; status == DB_OK && db_tail_coded(t) && t->codes1 && i < t->code_sets; i++) {
        rc = ds_pbtree_iter_init(&it, &t->codes1[i].tree, 0);
        while (rc == DS_OK && status == DB_OK && ds_pbtree_iter_valid(&it)) {
            status = db_run_code(w, i, it.key);
            if (status == DB_OK) rc = ds_pbtree_iter_next(&it);
        }
        ds_pbtree_iter_destroy(&it);
        if (rc != DS_OK) return tree_error(t->db, rc);
    }
    return status;
}

/* ---- a flush in the background ---------------------------------------- */

/* The code trees of a level 0, empty. */
static ds_ab_tree_t *codes_new(db_tail_t *t)
{
    ds_ab_tree_t *codes;
    size_t i;
    codes = (ds_ab_tree_t *)db_calloc(t->db, t->code_sets, sizeof(*codes));
    for (i = 0; codes && i < t->code_sets; i++)
        if (ds_ab_init(&codes[i], 16, 64, sizeof(unsigned long), compare_words, NULL, &t->db->context) != DS_OK) {
            while (i) ds_ab_destroy(&codes[--i]);
            db_free(t->db, codes);
            codes = NULL;
        }
    return codes;
}

static void frozen_drop(db_tail_t *t)
{
    size_t i;
    if (!t->frozen) return;
    ds_rh_map_destroy(&t->frozen_versions);
    ds_rh_map_destroy(&t->frozen_owners);
    for (i = 0; t->frozen_codes && i < t->code_sets; i++) ds_ab_destroy(&t->frozen_codes[i]);
    db_free(t->db, t->frozen_codes);
    db_free(t->db, t->frozen_ordered);
    t->frozen_codes = NULL;
    t->frozen_ordered = NULL;
    t->frozen_ordered_count = 0;
    t->frozen_edited = t->frozen_code_count = 0;
    t->frozen = 0;
}

db_status_t db_tail_freeze(db_tail_t *t)
{
    ds_rh_map_t versions, owners;
    ds_ab_tree_t *codes;
    db_status_t status;
    if (t->failed) return refused(t);
    if (t->frozen) return db_fail(t->db, DB_STATE, 0, "the tail is frozen already");
    if (db_tail_on_pages(t)) return db_fail(t->db, DB_STATE, 0, "a tail on its pages does not freeze");
    status = level0_maps(t->db, &versions, &owners);
    if (status != DB_OK) return status;
    codes = NULL;
    if (t->codes0 && !t->codes_dropped) {
        codes = codes_new(t);
        if (!codes) {
            ds_rh_map_destroy(&versions);
            ds_rh_map_destroy(&owners);
            return db_alloc_error(t->db);
        }
    }
    t->frozen_versions = t->versions;
    t->frozen_owners = t->owners;
    t->versions = versions;
    t->owners = owners;
    t->frozen_codes = t->codes0;
    t->frozen_code_count = t->code0_count;
    t->codes0 = codes;
    t->code0_count = 0;
    t->frozen_edited = t->edited;
    t->edited = 0;
    t->frozen_ordered = t->ordered;
    t->frozen_ordered_count = t->ordered_count;
    t->ordered = NULL;
    t->ordered_count = 0;
    t->frozen = 1;
    return DB_OK;
}

int db_tail_frozen(const db_tail_t *t)
{
    return t && t->frozen;
}

db_status_t db_tail_frozen_done(db_tail_t *t, struct db_run *run, size_t table)
{
    db_status_t status;
    if (!t->frozen) return DB_OK;
    /* Not taken, the frozen changes stay: the run has them too. */
    status = db_tail_add_run(t, run, table);
    if (status == DB_OK) frozen_drop(t);
    return status;
}

db_status_t db_tail_thaw(db_tail_t *t)
{
    ds_ab_cursor_t cursor;
    const unsigned long *item;
    const void *k;
    void *v;
    size_t i;
    ds_status_t rc;
    if (!t->frozen) return DB_OK;
    if (t->failed) return refused(t);
    /* Room for them all first: refused, nothing changes and they stay
     * frozen (lookups read them there as well). */
    rc = ds_rh_map_reserve(&t->versions, ds_rh_map_size(&t->versions) + ds_rh_map_size(&t->frozen_versions));
    if (rc == DS_OK)
        rc = ds_rh_map_reserve(&t->owners, ds_rh_map_size(&t->owners) + ds_rh_map_size(&t->frozen_owners));
    if (rc != DS_OK) return db_store_error(t->db, rc);
    /* What level 0 has not changed since comes back to it. */
    i = 0;
    while (ds_rh_map_next(&t->frozen_versions, &i, &k, &v)) {
        if (ds_rh_map_contains(&t->versions, k)) continue;
        if (ds_rh_map_put(&t->versions, k, v) == DS_OK && ((const live_version_t *)v)->edited) t->edited++;
    }
    i = 0;
    while (ds_rh_map_next(&t->frozen_owners, &i, &k, &v))
        if (!ds_rh_map_contains(&t->owners, k)) (void)ds_rh_map_put(&t->owners, k, v);
    forget_order(t);
    for (i = 0; t->frozen_codes && db_tail_coded(t) && i < t->code_sets; i++) {
        ds_ab_cursor_first(&t->frozen_codes[i], &cursor);
        while ((item = (const unsigned long *)ds_ab_cursor_item(&cursor)) != NULL) {
            rc = ds_ab_insert(&t->codes0[i], item);
            if (rc == DS_OK) t->code0_count++;
            else if (rc != DS_EXISTS) {
                /* Without them all, none. */
                codes_drop(t);
                break;
            }
            ds_ab_cursor_next(&cursor);
        }
    }
    frozen_drop(t);
    return DB_OK;
}

void db_tail_clear_private(db_tail_t *t)
{
    size_t i;
    frozen_drop(t);
    level1_close(t->db, t->level1);
    t->level1 = NULL;
    ds_rh_map_clear(&t->versions);
    ds_rh_map_clear(&t->owners);
    forget_order(t);
    t->edited = 0;
    for (i = 0; t->codes1 && i < t->code_sets; i++) tree_close(t->db, &t->codes1[i]);
    db_free(t->db, t->codes1);
    t->codes1 = NULL;
    for (i = 0; t->codes0 && i < t->code_sets; i++) ds_ab_clear(&t->codes0[i]);
    t->code0_count = 0;
}
