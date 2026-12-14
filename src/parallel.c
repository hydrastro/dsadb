/* Parallel scans: a resident table's WHERE decided by worker threads.
 *
 * Before a scan of a whole resident table in slot order (a SELECT's
 * rows, or the single pass of an aggregate), when the table holds at
 * least min_parallel_rows slots and max_parallel_workers_per_gather is
 * not 0, the WHERE is decided for every slot by that many POSIX threads
 * and the statement's own thread, each over its share of the slots: a
 * mark per slot, 1 passes, 0 does not, 2 for the statement's thread to
 * decide as before. The scan then reads the marks in slot order, so the
 * rows come out in the same order, and aggregates add them up in the same
 * order, as without workers: results are the same bit for bit.
 *
 * Workers run only what db_fast_pure allows (db_fast_decide): the fast
 * filters' comparisons, ranges, NULL tests, LIKE shapes, IN lists and
 * INTEGER arithmetic over the row, literals and parameters. They allocate
 * nothing, change nothing and run no subquery; anything else is marked
 * for the statement's thread. The marks hold while the table's rows do
 * (its slots, their count and its write serial) and within one top-level
 * statement (its parameters' values). A worker that cannot start leaves
 * its share to the statement's thread. */
#include "internal.h"

#include <pthread.h>
#include <string.h>
#include <unistd.h>

#define PARALLEL_MAX_WORKERS 64

typedef struct worker {
    db_stmt_t *s;
    db_program_t *p;
    const db_row_slot_t *slots;
    unsigned char *marks;
    size_t lo, hi;
} worker_t;

static void decide(const worker_t *w)
{
    size_t i;
    const db_value_t *row;
    int pass;
    for (i = w->lo; i < w->hi; i++) {
        row = w->slots[i].stored;
        if (!row) {
            w->marks[i] = 0;
            continue;
        }
        /* An evicted row: the statement's own thread brings it back. */
        if (db_row_is_handle(row)) {
            w->marks[i] = 2;
            continue;
        }
        pass = db_fast_decide(w->s, w->p, row);
        w->marks[i] = (unsigned char)(pass < 0 ? 2 : pass);
    }
}

static void *run(void *argument)
{
    decide((const worker_t *)argument);
    return NULL;
}

void db_parallel_release(db_stmt_t *s)
{
    if (!s->parallel_marks) return;
    db_free(s->db, s->parallel_marks);
    s->parallel_marks = NULL;
    s->parallel_total = 0;
    s->parallel_slots = NULL;
}

int db_parallel_valid(const db_stmt_t *s, const db_table_t *t, const db_row_slot_t *slots, size_t total)
{
    return s->parallel_marks && s->parallel_slots == (const void *)slots && s->parallel_total == total &&
           s->parallel_serial == t->write_serial && s->parallel_statement == s->db->statement_serial;
}

void db_parallel_filter(db_stmt_t *s, const db_table_t *t, const db_row_slot_t *slots, size_t total)
{
    worker_t work[PARALLEL_MAX_WORKERS + 1];
    pthread_t threads[PARALLEL_MAX_WORKERS];
    int started[PARALLEL_MAX_WORKERS];
    long workers;
    size_t share, i, n;
    if (!s->predicate || s->profile || db_parallel_valid(s, t, slots, total)) return;
    workers = s->db->settings[DB_SETTING_PARALLEL_WORKERS];
    if (workers <= 0 || total < (size_t)s->db->settings[DB_SETTING_PARALLEL_MIN_ROWS] || total < 2) return;
    if (workers > PARALLEL_MAX_WORKERS) workers = PARALLEL_MAX_WORKERS;
#ifdef _SC_NPROCESSORS_ONLN
    {
        /* No more threads than processors: this one works too. */
        long cpus;
        cpus = sysconf(_SC_NPROCESSORS_ONLN);
        if (cpus > 0 && workers > cpus - 1) workers = cpus - 1;
        if (workers <= 0) return;
    }
#endif
    if (!db_fast_pure(s->predicate)) return;
    db_parallel_release(s);
    s->parallel_marks = (unsigned char *)db_alloc(s->db, total);
    if (!s->parallel_marks) {
        /* Without the memory the scan runs as it would have. */
        db_clear_error(s->db);
        return;
    }
    n = (size_t)workers + 1;
    share = (total + n - 1) / n;
    for (i = 0; i < n; i++) {
        work[i].s = s;
        work[i].p = s->predicate;
        work[i].slots = slots;
        work[i].marks = s->parallel_marks;
        work[i].lo = i * share < total ? i * share : total;
        work[i].hi = (i + 1) * share < total ? (i + 1) * share : total;
    }
    /* Workers take the first shares; this thread the last, then any whose
     * worker did not start. */
    for (i = 0; i + 1 < n; i++)
        started[i] = pthread_create(&threads[i], NULL, run, &work[i]) == 0;
    decide(&work[n - 1]);
    for (i = 0; i + 1 < n; i++) {
        if (started[i]) (void)pthread_join(threads[i], NULL);
        else decide(&work[i]);
        s->parallel_launched += started[i];
    }
    s->parallel_slots = slots;
    s->parallel_total = total;
    s->parallel_serial = t->write_serial;
    s->parallel_statement = s->db->statement_serial;
}

/* A whole-table scan about to start: its marks, made now when the scan
 * may use them (the table large enough, workers allowed, a WHERE they can
 * decide). 1 when the scan reads marks instead of testing rows. */
int db_parallel_scan(db_stmt_t *s, const db_table_t *t, const db_row_slot_t *slots, size_t total)
{
    if (s->db->settings[DB_SETTING_PARALLEL_WORKERS] <= 0 || !s->predicate) return 0;
    if (!db_parallel_valid(s, t, slots, total)) db_parallel_filter(s, t, slots, total);
    return db_parallel_valid(s, t, slots, total);
}
