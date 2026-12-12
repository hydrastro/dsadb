#include "internal.h"

/* An INTEGER primary key's row positions. Keys mostly arrive in runs:
 * numbered by the table, loaded in order, or counted up by the
 * application. A run is an array of positions read by subtraction, so
 * appending and probing touch memory in order; a key no run takes goes to
 * a Robin Hood map, whose every probe lands somewhere new. A key is held
 * once: by its run's slot, or by the map (a run's empty slot may cover a
 * key the map holds). Runs only grow until the map is cleared, so a key
 * put back after a delete needs no allocation. */

/* A key a run can hold: 0 to 2^31 - 1, with C89's 32-bit unsigned long. */
static int run_key(const db_key_t *key, unsigned long *out)
{
    const unsigned char *b;
    b = key->bytes;
    if ((b[3] & 128) || b[4] || b[5] || b[6] || b[7]) return 0;
    *out = (unsigned long)b[0] | ((unsigned long)b[1] << 8) | ((unsigned long)b[2] << 16) |
           ((unsigned long)b[3] << 24);
    return 1;
}

ds_status_t db_keymap_init(db_keymap_t *m, db_t *db)
{
    ds_rh_map_config_t config;
    memset(m, 0, sizeof(*m));
    m->db = db;
    db_key_config(db, &config);
    return ds_rh_map_init(&m->map, &config, 0);
}

void db_keymap_destroy(db_keymap_t *m)
{
    size_t r;
    for (r = 0; r < DB_KEY_RUNS; r++) {
        db_free(m->db, m->runs[r].slots);
        m->runs[r].slots = NULL;
        m->runs[r].count = m->runs[r].capacity = 0;
    }
    m->run_count = m->size = 0;
    ds_rh_map_destroy(&m->map);
}

/* Empty, keeping the memory: nothing to allocate afterwards. */
void db_keymap_clear(db_keymap_t *m)
{
    size_t r;
    for (r = 0; r < DB_KEY_RUNS; r++) m->runs[r].count = 0;
    m->run_count = m->size = 0;
    ds_rh_map_clear(&m->map);
}

/* The run whose slots cover k, or DB_NONE. Runs do not overlap. */
static size_t covering(const db_keymap_t *m, unsigned long k)
{
    size_t r;
    for (r = 0; r < m->run_count; r++)
        if (k - m->runs[r].first < m->runs[r].count) return r;
    return DB_NONE;
}

size_t *db_keymap_get(const db_keymap_t *m, const db_key_t *key)
{
    unsigned long k;
    size_t r, *slot;
    if (m->run_count && run_key(key, &k)) {
        r = covering(m, k);
        if (r != DB_NONE) {
            slot = &m->runs[r].slots[k - m->runs[r].first];
            if (*slot != DB_NONE) return slot;
        }
    }
    return ds_rh_map_size(&m->map) ? (size_t *)ds_rh_map_get(&m->map, key) : NULL;
}

int db_keymap_contains(const db_keymap_t *m, const db_key_t *key)
{
    return db_keymap_get(m, key) != NULL;
}

/* Room in run r for slots up to and including k's. */
static int run_room(db_keymap_t *m, db_key_run_t *run, unsigned long k)
{
    size_t needed, capacity, *grown;
    needed = (size_t)(k - run->first) + 1;
    if (needed <= run->capacity) return 1;
    capacity = run->capacity ? run->capacity : 64;
    while (capacity < needed) {
        if (capacity > DB_NONE / (4 * sizeof(size_t))) return 0;
        capacity *= 2;
    }
    grown = (size_t *)db_alloc(m->db, capacity * sizeof(size_t));
    if (!grown) return 0;
    if (run->count) memcpy(grown, run->slots, run->count * sizeof(size_t));
    db_free(m->db, run->slots);
    run->slots = grown;
    run->capacity = capacity;
    return 1;
}

/* The run k extends: k lies past its end by less than DB_KEY_GAP, and no
 * other run starts in between. */
static size_t extending(const db_keymap_t *m, unsigned long k)
{
    size_t r, other;
    unsigned long end;
    for (r = 0; r < m->run_count; r++) {
        end = m->runs[r].first + (unsigned long)m->runs[r].count;
        if (k < end || k - end >= DB_KEY_GAP) continue;
        for (other = 0; other < m->run_count; other++)
            if (other != r && m->runs[other].first >= end && m->runs[other].first <= k) break;
        if (other == m->run_count) return r;
    }
    return DB_NONE;
}

/* The slot of key: found (*inserted false), or new (*inserted true, its
 * position for the caller to set). NULL when memory runs out. */
size_t *db_keymap_emplace(db_keymap_t *m, const db_key_t *key, bool *inserted)
{
    db_key_run_t *run;
    unsigned long k;
    size_t r, i, *slot;
    *inserted = false;
    if (run_key(key, &k)) {
        r = covering(m, k);
        if (r == DB_NONE) r = extending(m, k);
        if (r != DB_NONE || m->run_count < DB_KEY_RUNS) {
            /* Held already, perhaps by the map, under a run's empty slot. */
            if (r != DB_NONE && k - m->runs[r].first < m->runs[r].count &&
                m->runs[r].slots[k - m->runs[r].first] != DB_NONE)
                return &m->runs[r].slots[k - m->runs[r].first];
            if (ds_rh_map_size(&m->map) && (slot = (size_t *)ds_rh_map_get(&m->map, key)) != NULL) return slot;
            if (r == DB_NONE) {
                /* A new run starts at k, with an array it may have had. */
                run = &m->runs[m->run_count];
                run->first = k;
                run->count = 0;
                if (!run_room(m, run, k)) return NULL;
                m->run_count++;
            } else {
                run = &m->runs[r];
                if (!run_room(m, run, k)) return NULL;
            }
            for (i = run->count; i < (size_t)(k - run->first); i++) run->slots[i] = DB_NONE;
            if ((size_t)(k - run->first) >= run->count) run->count = (size_t)(k - run->first) + 1;
            *inserted = true;
            m->size++;
            slot = &run->slots[k - run->first];
            *slot = 0;
            return slot;
        }
    }
    slot = (size_t *)ds_rh_map_emplace(&m->map, key, inserted);
    if (slot && *inserted) m->size++;
    return slot;
}

ds_status_t db_keymap_insert(db_keymap_t *m, const db_key_t *key, size_t position)
{
    size_t *slot;
    bool inserted;
    slot = db_keymap_emplace(m, key, &inserted);
    if (!slot) return DS_ERR_ALLOC;
    if (!inserted) return DS_EXISTS;
    *slot = position;
    return DS_OK;
}

/* Put back a key held before, as undo does: into the run slot covering
 * it, else into the map, which kept the capacity it had then. Never a new
 * or longer run, so nothing is allocated. */
ds_status_t db_keymap_restore(db_keymap_t *m, const db_key_t *key, size_t position)
{
    unsigned long k;
    size_t r, *slot;
    ds_status_t status;
    if (m->run_count && run_key(key, &k)) {
        r = covering(m, k);
        if (r != DB_NONE) {
            slot = &m->runs[r].slots[k - m->runs[r].first];
            if (*slot != DB_NONE) return DS_EXISTS;
            if (ds_rh_map_size(&m->map) && ds_rh_map_contains(&m->map, key)) return DS_EXISTS;
            *slot = position;
            m->size++;
            return DS_OK;
        }
    }
    status = ds_rh_map_insert(&m->map, key, &position);
    if (status == DS_OK) m->size++;
    return status;
}

ds_status_t db_keymap_remove(db_keymap_t *m, const db_key_t *key, size_t *out)
{
    unsigned long k;
    size_t r, *slot;
    ds_status_t status;
    if (m->run_count && run_key(key, &k)) {
        r = covering(m, k);
        if (r != DB_NONE) {
            slot = &m->runs[r].slots[k - m->runs[r].first];
            if (*slot != DB_NONE) {
                if (out) *out = *slot;
                *slot = DB_NONE;
                m->size--;
                return DS_OK;
            }
        }
    }
    if (!ds_rh_map_size(&m->map)) return DS_NOT_FOUND;
    status = ds_rh_map_remove(&m->map, key, out);
    if (status == DS_OK) m->size--;
    return status;
}

size_t db_keymap_size(const db_keymap_t *m)
{
    return m->size;
}

/* The map's share of a reservation for extra new keys: none while runs
 * take every key, all of them once the map takes some. */
ds_rh_map_t *db_keymap_map(db_keymap_t *m, size_t extra, size_t *needed)
{
    *needed = m->run_count && !ds_rh_map_size(&m->map) ? 0 : ds_rh_map_size(&m->map) + extra;
    return &m->map;
}
