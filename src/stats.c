/* pg_stat_statements: each statement text an application prepared (not
 * the engine's own), its executions, the time db_execute and db_next spent
 * on it (milliseconds, the clock's), and the rows it returned or changed.
 * At most STATS_MAX texts; a new one past that replaces the least run. The
 * setting track_statements turns it off. */
#include "internal.h"

#include <string.h>

#define STATS_MAX 5000

static unsigned long text_hash(const char *text, size_t size)
{
    unsigned long h;
    size_t i;
    h = 2166136261UL;
    for (i = 0; i < size; i++) {
        h ^= (unsigned char)text[i];
        h = (h * 16777619UL) & 0xFFFFFFFFUL;
    }
    return h;
}

/* The index: open addressing over entry numbers + 1 (0 empty). */
static int reindex(db_t *db, size_t slots)
{
    size_t *index, i, k;
    index = (size_t *)db_calloc(db, slots, sizeof(*index));
    if (!index) return 0;
    for (i = 0; i < db->query_stats_count; i++) {
        k = db->query_stats[i].hash & (slots - 1);
        while (index[k]) k = (k + 1) & (slots - 1);
        index[k] = i + 1;
    }
    db_free(db, db->query_stats_index);
    db->query_stats_index = index;
    db->query_stats_slots = slots;
    return 1;
}

db_query_stats_t *db_query_stats_entry(db_t *db, const char *text, size_t size)
{
    db_query_stats_t *e;
    unsigned long hash;
    size_t k, i;
    hash = text_hash(text, size);
    if (db->query_stats_slots) {
        for (k = hash & (db->query_stats_slots - 1); db->query_stats_index[k];
             k = (k + 1) & (db->query_stats_slots - 1)) {
            e = &db->query_stats[db->query_stats_index[k] - 1];
            if (e->hash == hash && e->size == size && !memcmp(e->query, text, size)) return e;
        }
    }
    if (db->query_stats_count == STATS_MAX) {
        /* Full: the least run gives up its place. */
        size_t least;
        least = 0;
        for (i = 1; i < db->query_stats_count; i++)
            if (db->query_stats[i].calls < db->query_stats[least].calls) least = i;
        db_free(db, db->query_stats[least].query);
        db->query_stats[least] = db->query_stats[--db->query_stats_count];
        db->query_stats_generation++;
        if (!reindex(db, db->query_stats_slots)) return NULL;
    }
    if (db->query_stats_count == db->query_stats_capacity) {
        size_t capacity;
        db_query_stats_t *grown;
        capacity = db->query_stats_capacity ? db->query_stats_capacity * 2 : 64;
        grown = (db_query_stats_t *)db_alloc(db, capacity * sizeof(*grown));
        if (!grown) return NULL;
        if (db->query_stats_count) memcpy(grown, db->query_stats, db->query_stats_count * sizeof(*grown));
        db_free(db, db->query_stats);
        db->query_stats = grown;
        db->query_stats_capacity = capacity;
    }
    e = &db->query_stats[db->query_stats_count];
    memset(e, 0, sizeof(*e));
    e->query = db_copy(db, text, size);
    if (!e->query) return NULL;
    e->size = size;
    e->hash = hash;
    e->userid = db_pg_role_oid(db_current_user(db));
    db->query_stats_count++;
    if (db->query_stats_count * 2 > db->query_stats_slots) {
        if (!reindex(db, db->query_stats_slots ? db->query_stats_slots * 2 : 128)) {
            db_free(db, e->query);
            db->query_stats_count--;
            return NULL;
        }
    } else {
        k = hash & (db->query_stats_slots - 1);
        while (db->query_stats_index[k]) k = (k + 1) & (db->query_stats_slots - 1);
        db->query_stats_index[k] = db->query_stats_count;
    }
    return e;
}

void db_query_stats_reset(db_t *db)
{
    size_t i;
    for (i = 0; i < db->query_stats_count; i++) db_free(db, db->query_stats[i].query);
    db->query_stats_count = 0;
    if (db->query_stats_index) memset(db->query_stats_index, 0, db->query_stats_slots * sizeof(size_t));
    db->query_stats_generation++;
}

void db_query_stats_free(db_t *db)
{
    db_query_stats_reset(db);
    db_free(db, db->query_stats);
    db_free(db, db->query_stats_index);
    db->query_stats = NULL;
    db->query_stats_index = NULL;
    db->query_stats_capacity = db->query_stats_slots = 0;
}
