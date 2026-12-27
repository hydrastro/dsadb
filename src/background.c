#define _POSIX_C_SOURCE 200809L
/* Background compactions: the writer goes on while the store is rewritten.
 *
 * A compaction rewrites a live store as an image of its rows. The writer
 * doing it keeps every write waiting meanwhile (a million rows: most of a
 * second here). In the background the writer forks instead: the child has
 * a copy-on-write snapshot of the database as it was, writes its image into
 * the store's next generation of files (live.c), tells the writer through a
 * pipe, and exits; the writer goes on committing to the store it has.
 *
 * The image numbers each table's slots afresh: the rows live at the fork
 * from 0, in slot order; the slots made since go after them, in order
 * (db_slot_map_t). Once the child is done, after each commit the writer
 * copies a slice of the segments it committed since the fork into the new
 * generation, after the image, their slots renumbered so: at most half the
 * time since its last slice (and 5 ms), at least two segments. Caught up at
 * a moment between transactions it adds a segment of the compaction's own
 * serial and publishes the generation with one rename (live.c): the only
 * time the writer waits, a few syncs long.
 *
 * Its rows in memory keep their slots, holes and all. Each table keeps the
 * map instead (store_slots): the commits after write their slots as the
 * store numbers them, two-phase commit's replay of a kept segment maps them
 * back, and the next background compaction's copy maps the store's slots to
 * the table's (select) and those to its own image's. A VACUUM packs the
 * slots, and they are the store's again; past as many holes as live rows the
 * next compaction is such a VACUUM.
 *
 * A segment that cannot be renumbered (a schema change, a truncation), an
 * explicit VACUUM, a child that fails or dies give the compaction up: its
 * files go and the store stays as it is; a later one starts over. A close
 * waits for the child and finishes. Only a resident store's writer whose
 * changes no one else follows (no replica, archive or slots: they would
 * need the renumbering too) compacts this way; the others as before. The
 * child shares the memory the writer does not change; what the writer
 * changes while it runs, the kernel copies. */
#include "snapshot.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#define REPORT_MAGIC "DSBG"
#define SLICE_SECONDS 0.005

/* The child's word to the writer: its status, the new generation's
 * instance, and what failed. */
typedef struct report {
    char magic[4];
    int status;
    char instance[17];
    char message[200];
} report_t;

typedef struct background {
    pid_t pid;
    int fd;                         /* The pipe from the child, until read. */
    unsigned long generation;
    unsigned long page, offset;     /* The store's end at the fork. */
    unsigned long ddl;              /* The schema's serial then (db->ddl_serial). */
    double started, sliced;
    report_t report;
    ds_vec_t sent;                  /* What the child sent: its word, then the maps. */
    size_t renumbered;              /* Where in it the renumbering for those that follow begins, */
    unsigned long renumbered_count; /* and the tables it holds. */
    int sent_ready, reported;
    db_live_next_t next;
    db_translation_t *translation;
    db_paged_shadow_t *shadow;      /* A paged writer's: the copied commits replayed as copied. */
    db_slot_map_t *maps;
    size_t map_count;
    int manual;                     /* A VACUUM waits for it (db_vacuum_concurrently): counted as one. */
} background_t;

static background_t *state_of(const db_t *db)
{
    return db && db->paged ? (background_t *)db->paged->background : NULL;
}

int db_background_running(const db_t *db)
{
    return state_of(db) != NULL;
}

int db_background_holds_log(const db_t *db)
{
    const background_t *b;
    b = state_of(db);
    return b && !b->translation && db_live_paged_writer(db);
}

/* Tests stop the writer at a step (DSADB_TEST_BACKGROUND_KILL): 1 just
 * forked, 2 the child's image read, 3 a slice copied, 4 the marker
 * written (the publication's own steps: DSADB_TEST_COMPACTION_KILL). */
static void crash_point(int point)
{
    const char *at;
    at = getenv("DSADB_TEST_BACKGROUND_KILL");
    if (at && atoi(at) == point) _exit(86);
}

static unsigned popcount8(unsigned b)
{
    b = b - ((b >> 1) & 0x55U);
    b = (b & 0x33U) + ((b >> 2) & 0x33U);
    return (b + (b >> 4)) & 0x0FU;
}

int db_slot_map_renumber(const db_slot_map_t *map, unsigned long slot, unsigned long *out)
{
    unsigned long i, n;
    if (slot >= map->slots) {
        *out = map->live + (slot - map->slots);
        return 1;
    }
    if (!(map->bits[slot >> 3] & (1U << (slot & 7)))) return 0;
    n = map->ranks[slot >> 9];
    for (i = (slot >> 9) << 9; i + 8 <= slot; i += 8) n += popcount8(map->bits[i >> 3]);
    for (; i < slot; i++) n += (map->bits[i >> 3] >> (i & 7)) & 1U;
    *out = n;
    return 1;
}

int db_slot_map_select(const db_slot_map_t *map, unsigned long slot, unsigned long *out)
{
    unsigned long lo, hi, mid, n, i, c;
    if (slot >= map->live) {
        *out = map->slots + (slot - map->live);
        return 1;
    }
    /* The last stripe with at most slot live slots before it holds it. */
    lo = 0;
    hi = map->slots / 512 + 1;
    while (hi - lo > 1) {
        mid = lo + (hi - lo) / 2;
        if (map->ranks[mid] <= slot) lo = mid;
        else hi = mid;
    }
    n = map->ranks[lo];
    for (i = lo << 9; i + 8 <= map->slots; i += 8) {
        c = popcount8(map->bits[i >> 3]);
        if (n + c > slot) break;
        n += c;
    }
    for (; i < map->slots; i++) {
        if (!((map->bits[i >> 3] >> (i & 7)) & 1U)) continue;
        if (n == slot) {
            *out = i;
            return 1;
        }
        n++;
    }
    return 0;
}

/* A slot of the store now, the table's own after select, then the image's;
 * an insert's first slot is one the table made since the fork. */
int db_translation_slot(const db_slot_map_t *to, const db_table_t *table, unsigned long slot, int first,
                        unsigned long *out)
{
    unsigned long own;
    own = slot;
    if (table->store_slots && !db_slot_map_select(table->store_slots, slot, &own)) return 0;
    if (first && own < to->slots) return 0;
    return db_slot_map_renumber(to, own, out);
}

const db_slot_map_t *db_slot_map_find(const db_slot_map_t *maps, size_t count, const char *name)
{
    size_t k;
    for (k = 0; k < count; k++)
        if (!strcmp(maps[k].name, name)) return maps + k;
    return NULL;
}

static int mapped_table(const db_table_t *t)
{
    return !t->temporary && !t->view_text && !t->sequence;
}

static void free_map_array(db_t *db, db_slot_map_t *maps, size_t count)
{
    size_t k;
    for (k = 0; k < count; k++) {
        db_free(db, maps[k].bits);
        db_free(db, maps[k].ranks);
    }
    db_free(db, maps);
}

static void free_maps(db_t *db, background_t *b)
{
    free_map_array(db, b->maps, b->map_count);
    b->maps = NULL;
    b->map_count = 0;
}

void db_store_maps_drop(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    if (!db->paged || !db->paged->store_maps) return;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) (*(db_table_t **)value)->store_slots = NULL;
    free_map_array(db, db->paged->store_maps, db->paged->store_map_count);
    db->paged->store_maps = NULL;
    db->paged->store_map_count = 0;
}

void db_store_maps_free(db_t *db)
{
    if (!db->paged || !db->paged->store_maps) return;
    free_map_array(db, db->paged->store_maps, db->paged->store_map_count);
    db->paged->store_maps = NULL;
    db->paged->store_map_count = 0;
}

db_status_t db_segment_to_memory(db_t *db, unsigned char *bytes, size_t size)
{
    ds_vec_t slots;
    db_status_t status;
    size_t i;
    if (!db->paged || !db->paged->store_maps) return DB_OK;
    ds_vec_init(&slots, sizeof(db_segment_slot_t), &db->context);
    status = db_segment_slots(db, bytes, size, &slots);
    for (i = 0; status == DB_OK && i < ds_vec_size(&slots); i++) {
        db_segment_slot_t *x;
        unsigned char *p;
        unsigned long slot, own;
        x = (db_segment_slot_t *)ds_vec_at(&slots, i);
        if (!x->table->store_slots) continue;
        p = bytes + x->offset;
        slot = (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
               ((unsigned long)p[3] << 24);
        if (!db_slot_map_select(x->table->store_slots, slot, &own))
            status = db_fail(db, DB_CORRUPT, 0, "a kept segment's slot is not the store's");
        else {
            p[0] = (unsigned char)own;
            p[1] = (unsigned char)(own >> 8);
            p[2] = (unsigned char)(own >> 16);
            p[3] = (unsigned char)(own >> 24);
        }
    }
    ds_vec_destroy(&slots);
    return status;
}

/* Each table's live slots now, as the child's image will have them. */
static db_status_t build_maps(db_t *db, background_t *b)
{
    size_t cursor, n, k, i, slots;
    const void *key;
    void *value;
    unsigned long live;
    db_row_slot_t *rows;
    db_slot_map_t *m;
    n = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) n += mapped_table(*(db_table_t **)value);
    b->maps = (db_slot_map_t *)db_calloc(db, n ? n : 1, sizeof(db_slot_map_t));
    if (!b->maps) return db_alloc_error(db);
    k = 0;
    cursor = 0;
    while (k < n && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (!mapped_table(t)) continue;
        m = b->maps + k++;
        b->map_count = k;
        if (strlen(t->name) >= sizeof(m->name)) return db_fail(db, DB_LIMIT, 0, "a table name too long to map");
        strcpy(m->name, t->name);
        slots = ds_vec_size(&t->rows);
        if (slots > 0xFFFFFFFFUL) return db_fail(db, DB_LIMIT, 0, "a table with too many slots to map");
        m->slots = (unsigned long)slots;
        m->bits = (unsigned char *)db_calloc(db, slots / 8 + 1, 1);
        m->ranks = (unsigned long *)db_alloc(db, (slots / 512 + 1) * sizeof(unsigned long));
        if (!m->bits || !m->ranks) return db_alloc_error(db);
        rows = (db_row_slot_t *)ds_vec_data(&t->rows);
        live = 0;
        for (i = 0; i < slots; i++) {
            if (!(i & 511)) m->ranks[i >> 9] = live;
            if (rows[i].stored) {
                m->bits[i >> 3] |= (unsigned char)(1U << (i & 7));
                live++;
            }
        }
        if (!(slots & 511)) m->ranks[slots >> 9] = live;
        m->live = live;
    }
    return DB_OK;
}

/* A paged writer's tables, their slots now, with bits the image's scan
 * sets for the live ones (snapshot.c's write_paged_rows). */
static db_status_t paged_maps(db_t *db, background_t *b)
{
    size_t cursor, n, k;
    const void *key;
    void *value;
    db_slot_map_t *m;
    n = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) n += mapped_table(*(db_table_t **)value);
    b->maps = (db_slot_map_t *)db_calloc(db, n ? n : 1, sizeof(db_slot_map_t));
    if (!b->maps) return db_alloc_error(db);
    k = 0;
    cursor = 0;
    while (k < n && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        unsigned long slots;
        t = *(db_table_t **)value;
        if (!mapped_table(t)) continue;
        if (!t->disk) return db_fail(db, DB_STATE, 0, "a paged writer's table without pages");
        m = b->maps + k++;
        b->map_count = k;
        if (strlen(t->name) >= sizeof(m->name)) return db_fail(db, DB_LIMIT, 0, "a table name too long to map");
        strcpy(m->name, t->name);
        slots = db_disk_slots(t);
        m->slots = slots;
        m->bits = (unsigned char *)db_calloc(db, slots / 8 + 1, 1);
        if (!m->bits) return db_alloc_error(db);
    }
    return DB_OK;
}

static void write_all(int fd, const void *bytes, size_t size)
{
    const char *p;
    ssize_t n;
    p = (const char *)bytes;
    while (size) {
        n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        p += n;
        size -= (size_t)n;
    }
}

static void put_u32(unsigned char *p, unsigned long n)
{
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
    p[2] = (unsigned char)(n >> 16);
    p[3] = (unsigned char)(n >> 24);
}

static unsigned long get_u32(const unsigned char *p)
{
    return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) |
           ((unsigned long)p[3] << 24);
}

static void send_renumbered(db_t *db, int fd, const background_t *b);

/* The maps after the child's word: their number, then each one's name (64
 * bytes), slots, live slots and bits. Then what those following the
 * store's changes need (renumbered, below). */
static void send_maps(db_t *db, int fd, const background_t *b)
{
    unsigned char head[72];
    size_t k;
    put_u32(head, (unsigned long)b->map_count);
    write_all(fd, head, 4);
    for (k = 0; k < b->map_count; k++) {
        const db_slot_map_t *m;
        m = b->maps + k;
        memset(head, 0, sizeof(head));
        memcpy(head, m->name, sizeof(m->name));
        put_u32(head + 64, m->slots);
        put_u32(head + 68, m->live);
        write_all(fd, head, sizeof(head));
        write_all(fd, m->bits, (size_t)(m->slots / 8 + 1));
    }
    send_renumbered(db, fd, b);
}

/* The maps as the child sent them, their ranks counted again. */
static db_status_t take_maps(db_t *db, background_t *b)
{
    const unsigned char *p, *end;
    unsigned long count, k, i, live;
    db_slot_map_t *m;
    p = (const unsigned char *)ds_vec_data(&b->sent) + sizeof(report_t);
    end = (const unsigned char *)ds_vec_data(&b->sent) + ds_vec_size(&b->sent);
    if (end - p < 4) return db_fail(db, DB_CORRUPT, 0, "a background compaction's child sent no maps");
    count = get_u32(p);
    p += 4;
    b->maps = (db_slot_map_t *)db_calloc(db, count ? count : 1, sizeof(db_slot_map_t));
    if (!b->maps) return db_alloc_error(db);
    for (k = 0; k < count; k++) {
        size_t bytes;
        if (end - p < 72) return db_fail(db, DB_CORRUPT, 0, "a background compaction's maps ended early");
        m = b->maps + k;
        b->map_count = (size_t)k + 1;
        memcpy(m->name, p, sizeof(m->name));
        m->name[sizeof(m->name) - 1] = '\0';
        m->slots = get_u32(p + 64);
        m->live = get_u32(p + 68);
        p += 72;
        bytes = (size_t)(m->slots / 8 + 1);
        if ((size_t)(end - p) < bytes) return db_fail(db, DB_CORRUPT, 0, "a background compaction's maps ended early");
        m->bits = (unsigned char *)db_alloc(db, bytes);
        m->ranks = (unsigned long *)db_alloc(db, (size_t)(m->slots / 512 + 1) * sizeof(unsigned long));
        if (!m->bits || !m->ranks) return db_alloc_error(db);
        memcpy(m->bits, p, bytes);
        p += bytes;
        live = 0;
        for (i = 0; i < m->slots; i += 8) {
            if (!(i & 511)) m->ranks[i >> 9] = live;
            live += popcount8(m->bits[i >> 3] & (i + 8 <= m->slots ? 0xFFU : (1U << (m->slots - i)) - 1U));
        }
        if (!(m->slots & 511)) m->ranks[m->slots >> 9] = live;
        if (live != m->live) return db_fail(db, DB_CORRUPT, 0, "a background compaction's map does not add up");
    }
    /* The rest is the renumbering for those that follow (as sent). */
    b->renumbered = (size_t)(p - (const unsigned char *)ds_vec_data(&b->sent));
    b->renumbered_count = count;
    for (k = 0; k < count; k++) {
        size_t bytes;
        if (end - p < 68) return db_fail(db, DB_CORRUPT, 0, "a background compaction's renumbering ended early");
        bytes = (size_t)(get_u32(p + 64) / 8 + 1);
        p += 68;
        if ((size_t)(end - p) < bytes)
            return db_fail(db, DB_CORRUPT, 0, "a background compaction's renumbering ended early");
        p += bytes;
    }
    if (p != end) return db_fail(db, DB_CORRUPT, 0, "a background compaction's child sent more than its maps");
    return DB_OK;
}

/* Those that follow the store's changes (a server's engine copies) number
 * the slots as the store does: for each table, its slots in the store at
 * the fork, and which of them the image keeps (the live ones). The slots
 * the store made since are kept, after them. The switch sends them on
 * (a record 'R', db_stream_renumber). */
static void send_renumbered(db_t *db, int fd, const background_t *b)
{
    unsigned char head[68], *keep;
    unsigned long n, q, o;
    size_t k;
    for (k = 0; k < b->map_count; k++) {
        const db_slot_map_t *m, *store;
        const char *name;
        db_table_t **found;
        m = b->maps + k;
        name = m->name;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
        store = found ? (*found)->store_slots : NULL;
        n = store ? store->live + (m->slots - store->slots) : m->slots;
        keep = (unsigned char *)db_calloc(db, n / 8 + 1, 1);
        if (!keep) _exit(1);
        for (o = q = 0; o < m->slots; o++) {
            if (store && o < store->slots && !(store->bits[o >> 3] & (1U << (o & 7)))) continue;
            if (m->bits[o >> 3] & (1U << (o & 7))) keep[q >> 3] |= (unsigned char)(1U << (q & 7));
            q++;
        }
        memset(head, 0, sizeof(head));
        memcpy(head, m->name, sizeof(m->name));
        put_u32(head + 64, n);
        write_all(fd, head, sizeof(head));
        write_all(fd, keep, (size_t)(n / 8 + 1));
        db_free(db, keep);
    }
}

static void sleep_ms(long ms)
{
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

/* The child: the image of the database as the fork left it, into the next
 * generation's pages, synced; then its word, and out. It never touches
 * the store's own files (the writer's), never unlocks, and never returns. */
static void child(db_t *db, int fd, pid_t parent)
{
    report_t r;
    background_t maps;
    db_live_next_t next;
    char name[DB_LIVE_NAME_BYTES];
    const char *test;
    db_status_t status;
    (void)signal(SIGINT, SIG_DFL);
    (void)signal(SIGTERM, SIG_DFL);
    (void)signal(SIGHUP, SIG_DFL);
    (void)signal(SIGPIPE, SIG_DFL);
#ifdef __linux__
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
    if (getppid() != parent) _exit(1);
    memset(&r, 0, sizeof(r));
    memcpy(r.magic, REPORT_MAGIC, 4);
    /* Tests: a child that dies, fails or takes its time. */
    test = getenv("DSADB_TEST_BACKGROUND_CHILD");
    if (test && !strcmp(test, "die")) _exit(1);
    if (test && !strncmp(test, "delay:", 6)) sleep_ms(atol(test + 6));
    status = DB_OK;
    if (test && !strcmp(test, "fail")) status = db_fail(db, DB_IO, 0, "the test's child failed");
    memset(&maps, 0, sizeof(maps));
    if (db_live_paged_writer(db)) {
        /* A paged writer's image and index; its scan notes the live slots. */
        if (status == DB_OK) status = paged_maps(db, &maps);
        if (status == DB_OK)
            status = db_live_background_paged_image(db, &next, r.instance, maps.maps, maps.map_count);
    } else {
        if (status == DB_OK) status = db_live_next_create(db, &next);
        if (status == DB_OK) {
            db_live_generation_name(DB_INSTANCE_NAME, next.generation, name);
            if (!db_store_instance_new(db_live_directory(db), name, r.instance))
                status = db_fail(db, DB_IO, 0, "cannot write the next generation's instance");
        }
        if (status == DB_OK) status = db_delta_compact_background(db, &next.data, NULL, NULL, 0);
        if (status == DB_OK && ds_page_store_sync(&next.data) != DS_OK)
            status = db_fail(db, DB_IO, 0, "cannot sync the next generation's pages");
        /* Each table's slots as the image numbers them, for the writer's copy. */
        if (status == DB_OK) status = build_maps(db, &maps);
    }
    r.status = (int)status;
    if (status != DB_OK) {
        strncpy(r.message, db_last_error(db)->message, sizeof(r.message) - 1);
        r.message[sizeof(r.message) - 1] = '\0';
    }
    write_all(fd, &r, sizeof(r));
    if (status == DB_OK) send_maps(db, fd, &maps);
    _exit(status == DB_OK ? 0 : 1);
}

static int too_many_holes(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    unsigned long holes, live;
    holes = live = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (!mapped_table(t)) continue;
        holes += (unsigned long)t->holes;
        live += (unsigned long)(ds_vec_size(&t->rows) - t->holes);
    }
    return holes > live + 65536UL;
}

/* A paged writer's tables, each with its live index (the image needs
 * one) and a tail it can flush to a run (the child must not read the
 * private pages the writer goes on changing). */
static int paged_ready(db_t *db)
{
    if (!db->writer || !db->live_index || !db_live_paged_writer(db)) return 0;
    if (db->paged && db->paged->runs_blocked) return 0;
    return 1;
}

int db_background_allowed(db_t *db)
{
    if (!db || !db->settings[DB_SETTING_COMPACTION_BACKGROUND]) return 0;
    if (db_live_resident(db) ? db->read_store != NULL : !paged_ready(db)) return 0;
    /* Those that follow the store's changes get its renumbering with them
     * (a record 'R'): an archive, the history kept for replication slots,
     * and a change stream whose consumer follows it (replicas and engine
     * copies do: db_set_stream_renumbering). */
    if (db->stream_capture && db->stream_fn && !(db->paged && db->paged->stream_renumbering)) return 0;
    if (db->standby || db->applying || db->uncertain) return 0;
    if (db->transaction || db->parked || db->readers || db_prepared_count(db)) return 0;
    /* Evicted rows are in a file the writer goes on changing. */
    if (db->heap) return 0;
    /* Slots kept for holes cost memory: past as many as the live rows, a
     * VACUUM packs them. */
    if (too_many_holes(db)) return 0;
    return db_live_wal(db) != NULL;
}

db_status_t db_background_start(db_t *db)
{
    background_t *b;
    db_status_t status;
    double began;
    int fds[2];
    pid_t pid, parent;
    if (!db_background_allowed(db)) return db_fail(db, DB_STATE, 0, "a background compaction cannot start now");
    if (!db_paged_state_of(db)) return db_alloc_error(db);
    began = db_wall_seconds();
    /* Expired rows go first, as VACUUM's do; then every commit is durable,
     * so what the child sees is on disk. */
    db->compacting = 1;
    status = db_write_times_purge(db);
    db->compacting = 0;
    if (status == DB_OK) status = db_sync(db);
    /* A flush in the background first: the child's tails are the run's. */
    db_paged_flush_finish(db);
    /* A paged writer's tails, in memory, are the child's as the fork left
     * them; tails on their private pages, which the writer goes on
     * changing, go to a run first (runs do not change). */
    if (status == DB_OK && db_live_paged_writer(db) && !db_paged_tails_in_memory(db)) {
        status = db_paged_runs_flush(db, 1, 0);
        if (status == DB_OK && !db_paged_tails_empty(db))
            status = db_fail(db, DB_STATE, 0, "a paged writer's changes could not go to a run");
    }
    if (status != DB_OK) return status;
    if (db_background_running(db) || !db_background_allowed(db)) return db_fail(db, DB_STATE, 0, "busy");
    b = (background_t *)db_calloc(db, 1, sizeof(*b));
    if (!b) return db_alloc_error(db);
    b->pid = -1;
    b->fd = -1;
    b->next.data_fd = -1;
    ds_vec_init(&b->sent, 1, &db->context);
    b->sent_ready = 1;
    status = db_live_stream_end(db, &b->page, &b->offset);
    if (status == DB_OK && pipe(fds) != 0) status = db_fail(db, DB_IO, 0, "cannot make a background compaction's pipe");
    if (status != DB_OK) {
        ds_vec_destroy(&b->sent);
        db_free(db, b);
        return status;
    }
    (void)fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    b->generation = db_live_generation(db) + 1;
    b->ddl = db->ddl_serial;
    parent = getpid();
    pid = fork();
    if (pid == 0) {
        (void)close(fds[0]);
        child(db, fds[1], parent);
    }
    (void)close(fds[1]);
    if (pid < 0) {
        (void)close(fds[0]);
        ds_vec_destroy(&b->sent);
        db_free(db, b);
        return db_fail(db, DB_IO, 0, "cannot fork a background compaction");
    }
    (void)fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    b->pid = pid;
    b->fd = fds[0];
    b->started = b->sliced = db_wall_seconds();
    db->paged->background = b;
    db->paged->background_started++;
    db->paged->background_start_ms = (b->started - began) * 1000.0;
    /* Every commit looks in (db_maybe_compact). */
    db->compact_check = 0;
    crash_point(1);
    return DB_OK;
}

static void reap(background_t *b)
{
    int status;
    pid_t got;
    if (b->pid <= 0) return;
    do { got = waitpid(b->pid, &status, 0); } while (got < 0 && errno == EINTR);
    b->pid = -1;
}

/* What the child sends, to the end: 1 once the pipe closed (or failed), 0
 * while the child still works; -1 without memory. */
static int read_sent(background_t *b, int wait)
{
    unsigned char chunk[65536];
    ssize_t n;
    if (b->reported) return 1;
    if (wait) (void)fcntl(b->fd, F_SETFL, fcntl(b->fd, F_GETFL) & ~O_NONBLOCK);
    for (;;) {
        n = read(b->fd, chunk, sizeof(chunk));
        if (n > 0) {
            if (ds_vec_append(&b->sent, chunk, (size_t)n) != DS_OK) return -1;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        break;
    }
    b->reported = 1;
    (void)close(b->fd);
    b->fd = -1;
    if (ds_vec_size(&b->sent) >= sizeof(report_t)) memcpy(&b->report, ds_vec_data(&b->sent), sizeof(report_t));
    return 1;
}

static void drop(db_t *db, background_t *b)
{
    if (b->fd >= 0) (void)close(b->fd);
    b->fd = -1;
    reap(b);
    db_translation_end(b->translation);
    b->translation = NULL;
    db_paged_shadow_free(b->shadow);
    b->shadow = NULL;
    free_maps(db, b);
    if (b->sent_ready) ds_vec_destroy(&b->sent);
    db->paged->background = NULL;
    db_free(db, b);
}

void db_background_abandon(db_t *db, const char *why)
{
    background_t *b;
    b = state_of(db);
    if (!b) return;
    /* The child gone first: then nothing makes its files again. */
    if (b->pid > 0 && !b->reported) (void)kill(b->pid, SIGKILL);
    reap(b);
    if (b->next.open) db_live_next_discard(db, &b->next);
    else if (db->live) {
        /* The child's files, whatever it made of them. */
        b->next.generation = b->generation;
        db_live_next_discard(db, &b->next);
    }
    db->paged->background_abandoned++;
    strncpy(db->paged->background_why, why ? why : "", sizeof(db->paged->background_why) - 1);
    db->paged->background_why[sizeof(db->paged->background_why) - 1] = '\0';
    drop(db, b);
    /* Another after as many changes again. */
    db->compact_check = db->logged_changes + 65536UL;
}

/* The switch: the marker, the generation published, the store's map. */
/* The record 'R' for those that follow the store's changes: the number
 * of tables, then the child's renumbering of each (send_renumbered). */
static void tee_renumbering(db_t *db, background_t *b)
{
    ds_vec_t *tee;
    unsigned char count[4];
    if (!db->stream_capture || !(tee = db_stream_tee(db))) return;
    put_u32(count, (unsigned long)b->renumbered_count);
    if (ds_vec_append(tee, count, 4) != DS_OK ||
        ds_vec_append(tee, (const unsigned char *)ds_vec_data(&b->sent) + b->renumbered,
                      ds_vec_size(&b->sent) - b->renumbered) != DS_OK)
        ds_vec_clear(tee);
}

static void finish(db_t *db, background_t *b)
{
    db_paged_state_t *p;
    double began;
    size_t k;
    db_status_t status;
    p = db->paged;
    began = db_wall_seconds();
    status = db_translation_mark(b->translation, db->stream_serial + 1);
    if (status == DB_OK) crash_point(4);
    /* A paged writer still has the old generation's index open: its files
     * go once the switch closed it (db_live_retire). */
    b->next.remove_later = db_live_paged_writer(db) ? 2 : 1;
    if (status == DB_OK && db_live_paged_writer(db)) {
        /* The shadow's tables handed over (else the tables rebased on the
         * image and the commits since replayed): the serial comes back as
         * the marker's. */
        status = db_live_background_paged_switch(db, &b->next, b->report.instance, b->shadow);
        if (status == DB_OK) {
            /* The switch brought the serial to the marker's: the record
             * 'R' is that serial's for those that follow. */
            tee_renumbering(db, b);
            db->stream_serial--;
            (void)db_stream_written(db, 'R');
            db_stream_synced(db);
            db->compact_check = 65536UL;
            db_stat_vacuumed(db, !b->manual);
            p->background_finished++;
            p->background_segments = db_translation_segments(b->translation);
            /* The copied segments and the marker, unless the shadow took them. */
            p->background_replayed = db_paged_shadow_installed(b->shadow) ? 0 : p->background_segments + 1;
            p->background_last_ms = (db_wall_seconds() - b->started) * 1000.0;
            p->background_stall_ms = (db_wall_seconds() - began) * 1000.0;
            /* The writer's compactions (live_view_stats), its own time in
             * this one: the start and the switch. */
            p->online_compactions++;
            p->online_compaction_last_ms = p->background_start_ms + p->background_stall_ms;
            p->online_compaction_ms += p->online_compaction_last_ms;
            drop(db, b);
            return;
        }
    } else if (status == DB_OK) status = db_live_next_publish(db, &b->next, b->report.instance);
    if (status != DB_OK) {
        if (db->uncertain) {
            /* It may be published: its files stay; the handle is done. */
            if (b->next.open) ds_page_store_close(&b->next.data);
            b->next.open = 0;
            drop(db, b);
            return;
        }
        db_background_abandon(db, db_last_error(db)->message);
        return;
    }
    /* The tables keep their slots; the store numbers them as the image
     * did. The map the store had goes. */
    db_store_maps_drop(db);
    p->store_maps = b->maps;
    p->store_map_count = b->map_count;
    b->maps = NULL;
    b->map_count = 0;
    for (k = 0; k < p->store_map_count; k++) {
        const char *name;
        db_table_t **found;
        name = p->store_maps[k].name;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
        if (found) (*found)->store_slots = &p->store_maps[k];
    }
    /* The compaction's place in the history. Those that follow the store's
     * changes get its renumbering with it (a record 'R'). */
    tee_renumbering(db, b);
    (void)db_stream_written(db, 'R');
    db_stream_synced(db);
    db->sync_owed = 0;
    db->logged_changes = db_translation_changes(b->translation);
    db->compact_check = 65536UL;
    db_stat_vacuumed(db, !b->manual);
    p->background_finished++;
    p->background_segments = db_translation_segments(b->translation);
    p->background_last_ms = (db_wall_seconds() - b->started) * 1000.0;
    p->background_stall_ms = (db_wall_seconds() - began) * 1000.0;
    drop(db, b);
}

void db_background_poll(db_t *db, int closing)
{
    background_t *b;
    db_status_t status;
    double now, deadline, slice;
    int done;
    b = state_of(db);
    if (!b) return;
    /* The copy reads the commits with the tables' columns as they are: a
     * schema change since (or one undone) ends it before it reads any. */
    if (db->ddl_serial != b->ddl) {
        db_background_abandon(db, "a schema change came while it ran");
        return;
    }
    if (!b->translation) {
        int got;
        got = read_sent(b, closing);
        if (!got) return;
        if (got < 0) {
            db_background_abandon(db, "out of memory for what the compaction's child sent");
            return;
        }
        if (ds_vec_size(&b->sent) < sizeof(report_t) || memcmp(b->report.magic, REPORT_MAGIC, 4)) {
            db_background_abandon(db, "the compaction's child ended without its image");
            return;
        }
        if (b->report.status != DB_OK) {
            b->report.message[sizeof(b->report.message) - 1] = '\0';
            db_background_abandon(db, b->report.message[0] ? b->report.message : "the compaction's child failed");
            return;
        }
        reap(b);
        crash_point(2);
        status = take_maps(db, b);
        if (status == DB_OK) status = db_live_next_attach(db, &b->next, b->generation);
        if (status == DB_OK)
            status = db_translation_begin(db, &b->next.data, b->page, b->offset, b->maps, b->map_count,
                                          &b->translation);
        if (status != DB_OK) {
            db_background_abandon(db, db_last_error(db)->message);
            return;
        }
        if (db_live_paged_writer(db)) {
            /* The copied commits replayed as they are copied, so that the
             * switch need not; without the shadow, it replays them. */
            db_error_t saved;
            db_status_t allocation;
            saved = db->error;
            allocation = db->allocation_error;
            if (db_paged_shadow_begin(db, &b->next, b->report.instance, &b->shadow) == DB_OK)
                db_translation_shadow(b->translation, b->shadow);
            else {
                db->error = saved;
                db->allocation_error = allocation;
            }
        }
    }
    now = db_wall_seconds();
    deadline = 0;
    if (!closing) {
        slice = (now - b->sliced) / 2;
        if (slice > SLICE_SECONDS) slice = SLICE_SECONDS;
        deadline = now + slice;
    }
    status = db_translation_step(b->translation, deadline, &done);
    b->sliced = db_wall_seconds();
    if (status == DB_DONE) {
        db_background_abandon(db, "a schema change or a truncation came while it ran");
        return;
    }
    if (status != DB_OK) {
        db_background_abandon(db, db_last_error(db)->message);
        return;
    }
    crash_point(3);
    /* The rows in memory do not move: open transactions, parked ones and
     * cursors go on as they are. A kept prepared segment numbers its
     * slots as the store does now: the switch waits for it. */
    if (!done || (!closing && db_prepared_count(db))) return;
    finish(db, b);
}

void db_background_close(db_t *db)
{
    db_error_t saved;
    if (!db_background_running(db)) return;
    saved = db->error;
    if (db->uncertain) db_background_abandon(db, "the store's state is uncertain");
    else db_background_poll(db, 1);
    if (db_background_running(db)) db_background_abandon(db, "the database closed");
    db->error = saved;
}

/* VACUUM in a server whose statements wait (db_control): the store
 * compacts in the background, as VACUUM (BACKGROUND) does, the statement
 * waiting. 1 when one runs (started now, or running already); 0 to compact
 * the ordinary way. */
int db_vacuum_concurrently(db_t *db)
{
    if (!db || !db->live || db->transaction) return 0;
    if (!db_background_running(db)) {
        if (!db_background_allowed(db)) return 0;
        if (db_background_start(db) != DB_OK) {
            db_clear_error(db);
            return 0;
        }
        if (!db_background_running(db)) return 0;
    }
    state_of(db)->manual = 1;
    return 1;
}

int db_vacuum_waits(const db_stmt_t *stmt)
{
    return stmt && stmt->kind == ST_VACUUM && (stmt->vacuum_indexed & DB_VACUUM_WAITING) != 0;
}

void db_vacuum_resume(db_stmt_t *stmt, int finished)
{
    int flag;
    if (!stmt || stmt->kind != ST_VACUUM) return;
    flag = finished > 0 ? DB_VACUUM_FINISHED : finished < 0 ? DB_VACUUM_CANCELLED : DB_VACUUM_GIVEN_UP;
    stmt->vacuum_indexed = (stmt->vacuum_indexed & (3 | DB_VACUUM_FULL)) | flag;
}

int db_vacuum_resumes(const db_stmt_t *stmt)
{
    return stmt && stmt->kind == ST_VACUUM &&
           (stmt->vacuum_indexed & (DB_VACUUM_FINISHED | DB_VACUUM_GIVEN_UP | DB_VACUUM_CANCELLED)) != 0;
}

void db_compaction_poll(db_t *db)
{
    db_error_t saved;
    if (!db || !db_background_running(db) || db->transaction) return;
    saved = db->error;
    db_background_poll(db, 0);
    db->error = saved;
}

db_status_t db_vacuum_background(db_t *db)
{
    if (!db) return DB_ERROR;
    db_clear_error(db);
    if (db_check_usable(db) != DB_OK) return db->error.code;
    if (db->transaction) return db_fail(db, DB_STATE, 0, "vacuum requires a committed database");
    if (db_background_running(db)) return DB_OK;
    if (!db->live || !db_background_allowed(db)) return db_vacuum(db);
    return db_background_start(db);
}

int db_slots_packed(db_t *db)
{
    size_t cursor;
    const void *key;
    void *value;
    if (!db) return 0;
    if (db->paged && db->paged->store_maps) return 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (mapped_table(t) && t->holes) return 0;
    }
    return 1;
}

void db_set_stream_renumbering(db_t *db, int on)
{
    if (!db || (!db->paged && !on) || !db_paged_state_of(db)) return;
    db->paged->stream_renumbering = on != 0;
    /* The stream's consumer cannot follow the one running (the server: a
     * base backup began). */
    if (!on && db_background_running(db) && db->stream_fn)
        db_background_abandon(db, "a base backup began, or the change stream stopped following renumberings");
}

/* Each table a renumbering names, its slots, and the bits of those kept:
 * checked in a first pass, packed in a second (apply). A table named twice
 * is refused, as one on pages: a resident store's VACUUM packs those. */
db_status_t db_renumber_rows(db_t *db, const unsigned char *bytes, size_t size, int apply)
{
    const unsigned char *p, *end, *other;
    unsigned long count, k, j, n;
    char name[64];
    const char *key;
    db_table_t **found;
    size_t bits;
    int pass;
    for (pass = 0; pass < (apply ? 2 : 1); pass++) {
        p = bytes;
        end = bytes + size;
        if (!bytes || size < 4) return db_fail(db, DB_CORRUPT, 0, "invalid renumbering record");
        count = get_u32(p);
        p += 4;
        for (k = 0; k < count; k++) {
            if (end - p < 68) return db_fail(db, DB_CORRUPT, 0, "invalid renumbering record");
            memcpy(name, p, sizeof(name));
            name[sizeof(name) - 1] = '\0';
            n = get_u32(p + 64);
            p += 68;
            bits = (size_t)(n / 8 + 1);
            if ((size_t)(end - p) < bits) return db_fail(db, DB_CORRUPT, 0, "invalid renumbering record");
            key = name;
            found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
            if (!found || ds_vec_size(&(*found)->rows) < n)
                return db_fail(db, DB_CORRUPT, 0, "a renumbering names a table this database does not have so");
            if ((*found)->disk)
                return db_fail(db, DB_STATE, 0, "a renumbering of a table on pages: open the store resident first");
            if (pass == 0) {
                if (db_table_drops_rows(*found, p, n))
                    return db_fail(db, DB_CORRUPT, 0, "a renumbering drops a slot this database holds a row in");
                for (other = bytes + 4, j = 0; j < k; j++) {
                    if (!strncmp((const char *)other, name, sizeof(name) - 1))
                        return db_fail(db, DB_CORRUPT, 0, "a renumbering names a table twice");
                    other += 68 + get_u32(other + 64) / 8 + 1;
                }
            } else (void)db_table_keep_slots(db, *found, p, n);
            p += bits;
        }
        if (p != end) return db_fail(db, DB_CORRUPT, 0, "invalid renumbering record");
    }
    return DB_OK;
}

db_status_t db_stream_renumber(db_t *db, const unsigned char *bytes, size_t size)
{
    return db_renumber_rows(db, bytes, size, 1);
}

db_status_t db_store_maps_settle(db_t *db)
{
    size_t k;
    if (!db->paged || !db->paged->store_maps) return DB_OK;
    for (k = 0; k < db->paged->store_map_count; k++) {
        db_slot_map_t *m;
        db_table_t **found;
        const char *name;
        m = &db->paged->store_maps[k];
        name = m->name;
        found = (db_table_t **)ds_rh_map_get(&db->catalog, &name);
        /* A table truncated or made again since numbers its slots as its
         * store does. */
        if (!found || (*found)->store_slots != m) continue;
        if (!db_table_keep_slots(db, *found, m->bits, m->slots)) {
            db->uncertain = 1;
            return db_fail(db, DB_CORRUPT, 0, "a table's rows are not where its store's map has them");
        }
    }
    db_store_maps_drop(db);
    return DB_OK;
}

int db_compaction_stats(const db_t *db, db_compaction_stats_t *out)
{
    const background_t *b;
    if (!db || !out) return 0;
    memset(out, 0, sizeof(*out));
    if (!db->live) return 0;
    if (!db->paged) return 1;
    out->started = db->paged->background_started;
    out->finished = db->paged->background_finished;
    out->abandoned = db->paged->background_abandoned;
    out->segments = db->paged->background_segments;
    out->start_ms = db->paged->background_start_ms;
    out->last_ms = db->paged->background_last_ms;
    out->stall_ms = db->paged->background_stall_ms;
    out->replayed = db->paged->background_replayed;
    memcpy(out->abandoned_why, db->paged->background_why, sizeof(out->abandoned_why));
    b = state_of(db);
    if (b) out->running = b->translation ? 2 : 1;
    return 1;
}
