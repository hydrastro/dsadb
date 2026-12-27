/* Engine threads (--engine-threads N): reads answered on more than one
 * core. Included by server.c, whose connections and replies it uses.
 *
 * Each engine thread owns a copy of the database (reader.c): opened from
 * a snapshot of the primary when the server starts, then kept current by
 * the primary's change records, which this thread hands over as the log
 * is synced. The engine's state is never shared: a thread touches only
 * its own copy, and what crosses between threads (records, jobs, their
 * replies) goes through the pool's lock.
 *
 * A statement goes to an engine thread when it can answer as the primary
 * would: a single SELECT (or WITH, VALUES, TABLE) from a simple query, or
 * an unnamed portal's Bind [Describe] Execute before a Sync, with the
 * Parse of the unnamed statement before them when it came in the same
 * read, outside a transaction block, from a session without temporary
 * objects, when every commit the primary made has been handed to the
 * copies. The job carries
 * the session's state (reader.c) and the serial the copy must have
 * applied before it runs: every commit acknowledged before the statement
 * came. Its connection reads nothing more until the job is done; then its
 * reply (or its cancellation) goes out in order. A job the copy refuses,
 * or one that fails, runs on the primary as if it had never left: errors
 * are always the primary's.
 *
 * Writes go too (--engine-writes, on by default): an INSERT, UPDATE,
 * DELETE or MERGE outside a block runs on a copy in a transaction the
 * copy never commits, which hands back the rows it changed (a write set,
 * writeset.c) with its reply. At the end of the round, before the sync,
 * the server's engine applies the set in the client's session and commits
 * it, unless one of its rows or keys moved on meanwhile or the schema
 * changed: then the statement's messages, left unread while the job ran,
 * are read again and run on the primary, waits and errors its own. A
 * statement whose sets keep missing stays on the primary (measured again
 * now and then), as a quick one does.
 *
 * A READ COMMITTED transaction block's reads and writes go too, its
 * transaction the primary's. Each statement carries what the block changed
 * so far (the client's block set), which the copy replays before running
 * it, so that it reads the block's own writes; the copy hands back the
 * whole set again, and the primary applies the entries past those it has
 * in the client's open transaction, which parks between statements as any
 * does. While the open transaction's journal holds just the set's entries
 * the block's statements may go; a statement run on the primary that
 * changes the journal (or a savepoint, a cursor) keeps the rest there. */

#define ENGINE_STATEMENTS 256       /* Statements an engine keeps prepared. */
#define ENGINE_COSTS 4096           /* Statements whose time on an engine the server keeps. */
#define ENGINE_REMEASURE 64         /* One run in this many of a quick statement measures it again. */
#define ENGINE_MISSES 2             /* A write whose sets missed this often in a row stays (measured again). */
#define ENGINE_BLOCK_MAX (16UL * 1024UL * 1024UL) /* A block's set past this stays on the primary. */
#define ENGINE_ALONE_US 2000.0      /* Shorter, on a server nothing else keeps busy: run there. */
#define ENGINE_RANGE_FIRST 64       /* A sequence's first values shared with the copies. */
#define ENGINE_RANGE_MOST 4096      /* The most it takes at once, doubling. */
#define ENGINE_BUCKETS 512
#define ENGINE_MAX 64

enum { JOB_QUERY = 1, JOB_BIND };
enum { JOB_WAITING, JOB_DONE, JOB_PRIMARY, JOB_CANCELLED };

typedef struct engine_record {
    struct engine_record *next;
    db_stream_record_t r;           /* Its bytes the record's own. */
    int pending;                    /* Engines yet to apply it. */
    double handed_us;               /* When the copies got it (now_us). */
} engine_record_t;

typedef struct engine_job {
    struct engine_job *next;
    client_t *client;               /* NULL once its connection closed. */
    int kind, outcome;
    unsigned long serial;           /* The copy applies this much first. */
    char *sql;                      /* The statement to prepare (a Parse's with ? for $n). */
    unsigned char *state;           /* The session's state (db_session_state_save). */
    size_t state_size;
    /* JOB_BIND: the Parse before them (none: NULL), the Bind, Describe
     * (none: NULL) and Execute messages, and the statement's $n of each ?,
     * and the types Parse declared (0: the statement's own). */
    unsigned char *parse, *bind, *describe, *execute;
    size_t parse_size, bind_size, describe_size, execute_size;
    int *occurrence;
    int occurrences, params;
    unsigned long *oids;
    buffer_t out;                   /* The reply's messages. */
    volatile int cancel;            /* Set by the server's thread. */
    unsigned long key;              /* Its statement's (its shape's) hash, for the costs. */
    double took;                    /* Microseconds the engine took to run it and write its reply. */
    /* When it was handed over, when a copy first had its serial, when it
     * was done (now_us; EPROF_WAIT and the others). */
    double submitted_us, caught_up_us, done_us;
    /* A write: the rows it changed (malloc's; none when it changed none),
     * the bytes of its messages the connection left unread, and the
     * schema's serial and the store's generation when it went: another
     * either way and the set does not apply. */
    int write;
    unsigned char *changes;
    size_t changes_size, span;
    unsigned long schema, generation;
    /* A transaction block's statement: what the block changed before it
     * (the client's block set, a copy; NULL for none yet) and how many
     * journal entries that is. */
    int block;
    unsigned char *block_set;
    size_t block_set_size, block_entries, block_rows;
    /* The sequences whose values its copy ran out of, or nearly (has:
     * the copy holds their range), and the engine that ran it. */
    struct { char *name; int has; } *wanted;
    int wanted_count, engine;
} engine_job_t;

/* A sequence's range for a copy to take (db_reader_range), before its
 * next job. */
typedef struct engine_take {
    struct engine_take *next;
    char *name;
    db_sequence_range_t *range;
} engine_take_t;

/* What a statement takes on an engine, smoothed: one that takes less than
 * engine_min_us runs on the server's own engine, which answers it sooner
 * than a hand-over would, and is measured again now and then. */
typedef struct engine_cost {
    unsigned long key;              /* 0: none. */
    double us;
    unsigned local;                 /* Runs on the server's own engine since the last measure. */
    unsigned misses;                /* A write's sets that did not apply in a row. */
} engine_cost_t;

typedef struct engine_cached {
    struct engine_cached *next;
    char *sql;
    db_stmt_t *stmt;
    unsigned long used;
} engine_cached_t;

typedef struct engine {
    pthread_t thread;
    struct engines *pool;
    db_t *db;
    db_session_t *session;
    unsigned long applied;          /* The copy's serial. */
    int index, alive;
    engine_job_t *job;              /* The job it runs, for its progress handler. */
    engine_cached_t *cache[ENGINE_BUCKETS];
    size_t cached;
    unsigned long tick;
    client_t shapes;                /* Its simple queries' shapes (shape_statement). */
    shape_t shape;
    server_t view;                  /* What shape_statement reads: the copy as db, the options. */
    engine_take_t *takes;           /* Sequences' ranges for its copy to take (the pool's lock). */
} engine_t;

typedef struct engines {
    pthread_mutex_t lock;
    pthread_cond_t work, loaded;
    engine_record_t *records, **records_tail;
    engine_job_t *queue, **queue_tail;
    engine_job_t *done, **done_tail;
    engine_job_t *deferred;         /* Back to the primary, waiting for the database (the loop's own). */
    unsigned long handed;           /* The last record handed to the copies. */
    unsigned long start_serial;
    int count, alive, loaded_count, failed_count, stop;
    int wake[2];                    /* A byte when a job is done: the loop wakes. */
    engine_t *engines;
    const db_config_t *config;
    char snapshot[1100];
    unsigned char home[DB_SESSION_STATE_MAX];
    size_t home_size;
    unsigned long jobs, primaries;  /* Jobs done there, and run on the primary instead. */
    unsigned long parses;           /* Of the jobs done there, those that took their Parse. */
    long min_us;                    /* engine_min_us. */
    engine_cost_t costs[ENGINE_COSTS];
    /* What they measure (EPROF_*, under the lock), and the newest serial a
     * copy has applied; reads that would have gone but stayed because a
     * commit waited for its sync (engine_unsynced, this thread's). */
    wait_hist_t profile[EPROF_COUNT];
    unsigned long applied_any, unsynced;
    /* Writes (the loop's own): on or off; those applied and those run
     * again on the primary; and the jobs whose sets wait for the round's
     * end, or for the database a transaction holds. */
    int writes_on;
    unsigned long writes_applied, writes_rerun;
    engine_job_t *applying, **applying_tail;
    /* The lock of the sequences' ranges the primary and the copies share,
     * and the times the primary gave a range more values or a copy. */
    pthread_mutex_t ranges;
    db_range_lock_t range_lock;
    unsigned long ranges_given;
    /* Jobs handed to the engines and those back (the loop's own);
     * whether more than one connection has work now (engines_round); the
     * connection that ran a statement last, when, and when another did. */
    unsigned long submitted, collected;
    int busy;
    const void *last_client;
    double last_us, other_us;
} engines_t;

static void engine_free_job(engine_job_t *job)
{
    if (!job) return;
    free(job->sql);
    free(job->state);
    free(job->parse);
    free(job->bind);
    free(job->describe);
    free(job->execute);
    free(job->occurrence);
    free(job->oids);
    free(job->out.data);
    free(job->changes);
    free(job->block_set);
    while (job->wanted_count > 0) free(job->wanted[--job->wanted_count].name);
    free(job->wanted);
    free(job);
}

/* Records every copy applied leave (the pool's lock held). */
static void engine_records_prune(engines_t *pool)
{
    while (pool->records && pool->records->pending <= 0) {
        engine_record_t *r;
        r = pool->records;
        pool->records = r->next;
        if (!pool->records) pool->records_tail = &pool->records;
        free((void *)r->r.bytes);
        free(r);
    }
}

/* ---- an engine's statements ------------------------------------------- */

static unsigned long engine_hash(const char *sql)
{
    unsigned long h;
    h = 2166136261UL;
    while (*sql) h = (h ^ (unsigned char)*sql++) * 16777619UL;
    return h;
}

/* The prepared statement of sql (kept, reset), or NULL: the primary's. */
static db_stmt_t *engine_statement(engine_t *e, const char *sql)
{
    engine_cached_t *c, **at;
    unsigned long h;
    h = engine_hash(sql) % ENGINE_BUCKETS;
    for (c = e->cache[h]; c; c = c->next)
        if (!strcmp(c->sql, sql)) break;
    if (c && db_stale(c->stmt)) {
        db_finalize(c->stmt);
        c->stmt = NULL;
        if (db_prepare(e->db, sql, &c->stmt) != DB_OK) c->stmt = NULL;
    }
    if (c) {
        c->used = ++e->tick;
        return c->stmt;
    }
    if (e->cached >= ENGINE_STATEMENTS) {
        /* The least recently used goes. */
        engine_cached_t *victim, **victim_at;
        size_t k;
        victim = NULL;
        victim_at = NULL;
        for (k = 0; k < ENGINE_BUCKETS; k++)
            for (at = &e->cache[k]; *at; at = &(*at)->next)
                if (!victim || (*at)->used < victim->used) {
                    victim = *at;
                    victim_at = at;
                }
        if (victim) {
            *victim_at = victim->next;
            db_finalize(victim->stmt);
            free(victim->sql);
            free(victim);
            e->cached--;
        }
    }
    c = (engine_cached_t *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->sql = copy_text(sql, strlen(sql));
    if (!c->sql) {
        free(c);
        return NULL;
    }
    /* A statement that does not prepare is kept too: the next time it
     * goes to the primary without trying. */
    if (db_prepare(e->db, sql, &c->stmt) != DB_OK) c->stmt = NULL;
    c->used = ++e->tick;
    c->next = e->cache[h];
    e->cache[h] = c;
    e->cached++;
    return c->stmt;
}

static void engine_cache_free(engine_t *e)
{
    size_t k;
    for (k = 0; k < ENGINE_BUCKETS; k++)
        while (e->cache[k]) {
            engine_cached_t *c;
            c = e->cache[k];
            e->cache[k] = c->next;
            db_finalize(c->stmt);
            free(c->sql);
            free(c);
        }
    e->cached = 0;
    shapes_free(&e->shapes);
    free(e->shape.text);
    e->shape.text = NULL;
}

/* The job's cancel, every 4096 steps of its statement. */
static int engine_progress(void *user)
{
    engine_t *e;
    e = (engine_t *)user;
    return e->job && e->job->cancel;
}

/* A Bind's parameters on stmt and its result formats: 0 when the primary
 * should read it (it reports what is wrong). */
static int engine_bind(engine_job_t *job, db_stmt_t *stmt, short **formats, int *format_count)
{
    const unsigned char *body, *format_at;
    size_t size, i;
    int count, values, k, results;
    const unsigned char *data_few[16], **data;
    long lengths_few[16], *lengths;
    int ok;
    body = job->bind;
    size = job->bind_size;
    i = strlen((const char *)body) + 1;
    if (i >= size) return 0;
    i += strlen((const char *)body + i) + 1;
    if (i + 2 > size) return 0;
    count = get_int16(body + i);
    i += 2;
    if (count < 0 || i + 2 * (size_t)count + 2 > size) return 0;
    format_at = body + i;
    i += 2 * (size_t)count;
    values = get_int16(body + i);
    i += 2;
    if (values != job->params) return 0;
    data = data_few;
    lengths = lengths_few;
    if (values > 16) {
        data = (const unsigned char **)calloc((size_t)values, sizeof(*data));
        lengths = (long *)calloc((size_t)values, sizeof(*lengths));
    }
    ok = data && lengths;
    for (k = 0; ok && k < values; k++) {
        if (i + 4 > size) {
            ok = 0;
            break;
        }
        lengths[k] = get_int32_signed(body + i);
        i += 4;
        data[k] = body + i;
        if (lengths[k] > 0) {
            if (i + (size_t)lengths[k] > size) {
                ok = 0;
                break;
            }
            i += (size_t)lengths[k];
        }
    }
    for (k = 0; ok && k < job->occurrences; k++) {
        int number, format;
        unsigned long oid;
        number = job->occurrence[k];
        if (number < 1 || number > values) {
            ok = 0;
            break;
        }
        format = count == 0 ? 0 : count == 1 ? get_int16(format_at) : get_int16(format_at + 2 * (number - 1));
        oid = job->oids[number - 1];
        if (!oid) oid = parameter_oid(stmt, job->occurrence, job->occurrences, number);
        ok = bind_one(stmt, (size_t)k + 1, oid, format, data[number - 1], lengths[number - 1]) == DB_OK;
    }
    if (data != data_few) {
        free((void *)data);
        free(lengths);
    }
    if (!ok || i + 2 > size) return 0;
    results = get_int16(body + i);
    i += 2;
    if (results < 0 || i + 2 * (size_t)results > size) return 0;
    *format_count = results;
    *formats = NULL;
    if (results) {
        *formats = (short *)malloc((size_t)results * sizeof(short));
        if (!*formats) return 0;
        for (k = 0; k < results; k++) (*formats)[k] = (short)get_int16(body + i + 2 * (size_t)k);
    }
    return 1;
}

/* A sequence the job's copy wants values of (db_reader_ranges_wanted). */
static void engine_wants(void *user, const char *name, int has)
{
    engine_job_t *job;
    void *grown;
    char *copy;
    job = (engine_job_t *)user;
    if (job->wanted_count >= 16) return;
    copy = copy_text(name, strlen(name));
    grown = realloc(job->wanted, ((size_t)job->wanted_count + 1) * sizeof(*job->wanted));
    if (grown) job->wanted = grown;
    if (!copy || !grown) {
        free(copy);
        return;
    }
    job->wanted[job->wanted_count].name = copy;
    job->wanted[job->wanted_count++].has = has;
}

/* Ranges the copy takes (outside the pool's lock). */
static void engine_take(engine_t *e, engine_take_t *list)
{
    while (list) {
        engine_take_t *t;
        t = list;
        list = t->next;
        (void)db_reader_range(e->db, t->name, t->range);
        free(t->name);
        free(t);
    }
}

static void engines_range_lock(void *user)
{
    pthread_mutex_lock((pthread_mutex_t *)user);
}

static void engines_range_unlock(void *user)
{
    pthread_mutex_unlock((pthread_mutex_t *)user);
}

/* Microseconds of a clock that only goes forward. */
static double engine_clock(void)
{
    return now_us();
}

/* A job on its engine: its reply in job->out (JOB_DONE), or JOB_PRIMARY
 * or JOB_CANCELLED with none. */
static void engine_run(engine_t *e, engine_job_t *job)
{
    client_t reply;
    db_stmt_t *stmt;
    db_status_t status;
    const db_batch_t *batch;
    shape_entry_t *shaped;
    short *formats;
    int format_count, ok;
    unsigned long rows;
    unsigned char *widths;
    job->outcome = JOB_PRIMARY;
    if (job->cancel) {
        job->outcome = JOB_CANCELLED;
        return;
    }
    if (db_session_state_load(e->db, job->state, job->state_size) != DB_OK) return;
    shaped = NULL;
    stmt = NULL;
    if (job->kind == JOB_QUERY && e->view.options.shapes)
        stmt = shape_statement(&e->view, &e->shapes, job->sql, &shaped, &e->shape);
    if (stmt && db_stale(stmt)) {
        /* Prepared before a change of the schema: the text, from now on. */
        shape_drop(shaped);
        shaped = NULL;
        stmt = NULL;
    }
    if (!stmt) stmt = engine_statement(e, job->sql);
    if (!stmt) return;
    memset(&reply, 0, sizeof(reply));
    formats = NULL;
    format_count = 0;
    widths = NULL;
    rows = 0;
    ok = 1;
    job->took = engine_clock();
    if (job->kind == JOB_BIND) {
        if (db_describes_late(stmt) || !engine_bind(job, stmt, &formats, &format_count)) {
            db_reset(stmt);
            free(formats);
            return;
        }
        if (job->parse) simple_message(&reply, '1');
        simple_message(&reply, '2');
    }
    /* A write runs in a transaction the copy never commits; a block's
     * statement there too, after what the block changed before it. */
    if (job->write && db_reader_write_begin(e->db) != DB_OK) {
        db_reset(stmt);
        free(formats);
        free(reply.held.data);
        return;
    }
    if (job->block_set && db_writeset_replay(e->db, job->block_set, job->block_set_size) != DB_OK) {
        db_reader_write_end(e->db);
        db_reset(stmt);
        free(formats);
        free(reply.held.data);
        return;
    }
    status = db_execute(stmt);
    if (status != DB_OK) ok = 0;
    if (ok && job->kind == JOB_BIND) {
        size_t columns;
        int k, binary;
        columns = db_column_count(stmt);
        if (job->describe) {
            if (columns) row_description(&reply, stmt, formats, format_count);
            else simple_message(&reply, 'n');
        }
        for (k = binary = 0; k < format_count; k++) binary |= formats[k] == 1;
        if (columns && binary) {
            widths = (unsigned char *)malloc(columns);
            if (!widths) ok = 0;
            else integer_widths(stmt, widths, columns);
        }
        while (ok && columns && (status = db_next(stmt, &batch)) == DB_ROW) {
            size_t r;
            for (r = 0; r < batch->row_count && ok; r++)
                ok = data_row(&reply, batch, r, formats, format_count, widths);
            rows += (unsigned long)batch->row_count;
        }
        if (ok && columns && status != DB_DONE) ok = 0;
        if (ok) complete_tag(&reply, stmt, job->sql, rows);
    } else if (ok) {
        do {
            if (!db_column_count(stmt)) continue;
            row_description(&reply, stmt, NULL, 0);
            while ((status = db_next(stmt, &batch)) == DB_ROW) {
                size_t r;
                for (r = 0; r < batch->row_count; r++) data_row(&reply, batch, r, NULL, 0, NULL);
                rows += (unsigned long)batch->row_count;
            }
            if (status != DB_DONE) {
                ok = 0;
                break;
            }
        } while (db_next_result(stmt) == DB_OK);
        if (ok) complete_tag(&reply, stmt, job->sql, rows);
    }
    if (!ok && status == DB_CANCELLED && job->cancel) job->outcome = JOB_CANCELLED;
    db_reset(stmt);
    free(formats);
    free(widths);
    if (job->write) {
        /* What it changed goes to the primary (a block's whole set again,
         * when the statement changed anything); the copy's own goes. The
         * sequences it ran out of values of, or nearly, go with the job. */
        if (ok && !reply.held.failed &&
            (db_transaction_changes(e->db) != job->block_entries || db_transaction_rows(e->db) != job->block_rows) &&
            db_reader_write_capture(e->db, &job->changes, &job->changes_size) != DB_OK)
            ok = 0;
        /* A write the primary runs instead draws there: these go back. */
        if (!ok || reply.held.failed) db_reader_write_undraw(e->db);
        (void)db_reader_ranges_wanted(e->db, engine_wants, job);
        db_reader_write_end(e->db);
    }
    if (!ok || reply.held.failed) {
        free(reply.held.data);
        return;
    }
    job->out = reply.held;
    job->outcome = JOB_DONE;
    job->took = engine_clock() - job->took;
}

static void *engine_main(void *argument)
{
    engine_t *e;
    engines_t *pool;
    db_status_t status;
    e = (engine_t *)argument;
    pool = e->pool;
    /* Its copy: the primary's snapshot, the handle's own settings as the
     * primary's, then a session of its own for the jobs. */
    status = db_open_snapshot(pool->config, pool->snapshot, &e->db);
    if (status == DB_OK) status = db_reader_copy_begin(e->db, pool->start_serial);
    if (status == DB_OK) status = db_session_state_load(e->db, pool->home, pool->home_size);
    if (status == DB_OK) status = db_session_new(e->db, &e->session);
    if (status == DB_OK) status = db_session_use(e->db, e->session);
    if (status == DB_OK) db_set_progress_handler(e->db, 4096, engine_progress, e);
    e->view.db = e->db;
    pthread_mutex_lock(&pool->lock);
    if (status == DB_OK) {
        e->alive = 1;
        e->applied = pool->start_serial;
        pool->loaded_count++;
        pool->alive++;
    } else {
        if (e->db) {
            fprintf(stderr, "dsadb: engine thread %d: %s\n", e->index, db_last_error(e->db)->message);
            db_close(e->db);
            e->db = NULL;
        } else fprintf(stderr, "dsadb: engine thread %d cannot open its copy (%s)\n", e->index,
                       db_status_name(status));
        pool->failed_count++;
    }
    pthread_cond_broadcast(&pool->loaded);
    while (e->alive && !pool->stop) {
        engine_record_t *r;
        engine_job_t *job;
        for (r = pool->records; r && r->r.serial <= e->applied; r = r->next) continue;
        if (r) {
            /* The primary's next change first. */
            double began, now;
            began = engine_clock();
            pthread_mutex_unlock(&pool->lock);
            status = db_stream_apply(e->db, &r->r);
            pthread_mutex_lock(&pool->lock);
            if (status != DB_OK) {
                fprintf(stderr, "dsadb: engine thread %d stops: applying serial %lu: %s\n", e->index, r->r.serial,
                        db_last_error(e->db)->message);
                break;
            }
            now = engine_clock();
            hist_add(&pool->profile[EPROF_COPY_LAG], now - r->handed_us);
            hist_add(&pool->profile[EPROF_APPLY], now - began);
            if (r->r.serial > pool->applied_any) {
                /* Jobs waiting for this serial could run from now. */
                pool->applied_any = r->r.serial;
                for (job = pool->queue; job; job = job->next)
                    if (!job->caught_up_us && job->serial <= pool->applied_any) job->caught_up_us = now;
            }
            r->pending--;
            e->applied = r->r.serial;
            engine_records_prune(pool);
            continue;
        }
        if (e->takes) {
            /* Sequences' ranges for its next writes. */
            engine_take_t *takes;
            takes = e->takes;
            e->takes = NULL;
            pthread_mutex_unlock(&pool->lock);
            engine_take(e, takes);
            pthread_mutex_lock(&pool->lock);
            continue;
        }
        job = pool->queue;
        if (job && job->serial <= e->applied) {
            double now;
            pool->queue = job->next;
            if (!pool->queue) pool->queue_tail = &pool->queue;
            now = engine_clock();
            if (!job->caught_up_us) job->caught_up_us = now;
            hist_add(&pool->profile[EPROF_WAIT], now - job->submitted_us);
            hist_add(&pool->profile[EPROF_CATCH_UP], job->caught_up_us - job->submitted_us);
            e->job = job;
            job->engine = (int)(e - pool->engines);
            pthread_mutex_unlock(&pool->lock);
            engine_run(e, job);
            pthread_mutex_lock(&pool->lock);
            job->done_us = engine_clock();
            if (job->outcome == JOB_DONE) hist_add(&pool->profile[EPROF_RUN], job->took);
            e->job = NULL;
            job->next = NULL;
            *pool->done_tail = job;
            pool->done_tail = &job->next;
            if (pool->wake[1] >= 0 && write(pool->wake[1], "e", 1) < 0) {}
            continue;
        }
        pthread_cond_wait(&pool->work, &pool->lock);
    }
    if (e->alive) {
        /* It stops: the records it would have applied are let go. */
        engine_record_t *r;
        for (r = pool->records; r; r = r->next)
            if (r->r.serial > e->applied) r->pending--;
        engine_records_prune(pool);
        e->alive = 0;
        pool->alive--;
        /* Jobs waiting with no engine left: the loop sends them back. */
        if (!pool->alive && pool->wake[1] >= 0 && write(pool->wake[1], "e", 1) < 0) {}
    }
    pthread_mutex_unlock(&pool->lock);
    if (e->db) {
        engine_cache_free(e);
        (void)db_session_use(e->db, NULL);
        if (e->session) (void)db_session_free(e->db, e->session);
        e->session = NULL;
        db_close(e->db);
        e->db = NULL;
    }
    return NULL;
}

/* ---- the server's side ------------------------------------------------ */

/* The engine threads start from a snapshot of the database: 1 when they
 * run (or none was asked for), 0 when the server cannot start. */
static int engines_start(server_t *s)
{
    engines_t *pool;
    int count, k;
    long cores;
    count = s->options.engine_threads;
    if (!count) return 1;
    if (count < 0) {
        /* auto: one per core but the server's own and its I/O threads'. */
        cores = sysconf(_SC_NPROCESSORS_ONLN);
        count = (int)(cores - 1 - (s->io_count > 0 ? s->io_count : 0));
        if (count < 1) {
            fputs("dsadb: --engine-threads auto: one core only; the server answers alone\n", stderr);
            return 1;
        }
    }
    if (count > ENGINE_MAX) count = ENGINE_MAX;
    if (!s->options.directory || s->replica || s->failover) {
        fprintf(stderr, "dsadb: --engine-threads needs a primary's live database (--database, no %s)\n",
                s->replica ? "--replica-of" : s->failover ? "failover" : "in-memory database");
        return 0;
    }
#ifndef SERVER_EPOLL
    fputs("dsadb: --engine-threads needs epoll; the server answers alone\n", stderr);
    return 1;
#else
    if (s->epfd < 0) {
        fputs("dsadb: --engine-threads needs epoll; the server answers alone\n", stderr);
        return 1;
    }
#endif
    pool = (engines_t *)calloc(1, sizeof(*pool));
    if (!pool) return 0;
    pool->engines = (engine_t *)calloc((size_t)count, sizeof(engine_t));
    if (!pool->engines || pipe(pool->wake) != 0) {
        free(pool->engines);
        free(pool);
        return 0;
    }
    (void)fcntl(pool->wake[0], F_SETFL, fcntl(pool->wake[0], F_GETFL) | O_NONBLOCK);
    (void)fcntl(pool->wake[1], F_SETFL, fcntl(pool->wake[1], F_GETFL) | O_NONBLOCK);
    (void)fcntl(pool->wake[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pool->wake[1], F_SETFD, FD_CLOEXEC);
    pthread_mutex_init(&pool->lock, NULL);
    pthread_mutex_init(&pool->ranges, NULL);
    pool->range_lock.lock = engines_range_lock;
    pool->range_lock.unlock = engines_range_unlock;
    pool->range_lock.user = &pool->ranges;
    pthread_cond_init(&pool->work, NULL);
    pthread_cond_init(&pool->loaded, NULL);
    pool->records_tail = &pool->records;
    pool->queue_tail = &pool->queue;
    pool->done_tail = &pool->done;
    pool->config = s->options.engine_config;
    pool->count = count;
    pool->min_us = s->options.engine_min_us;
    pool->writes_on = s->options.engine_writes && db_writes_offloadable(s->db);
    pool->applying_tail = &pool->applying;
    /* The snapshot the copies open, and the handle's own session's state.
     * A snapshot numbers the rows from 0: the change records the copies
     * apply number them as the store does, so its deleted rows' slots go
     * first (VACUUM). */
    sprintf(pool->snapshot, "%.1000s/dsadb.engines", s->options.directory);
    (void)db_session_use(s->db, NULL);
    if ((!db_slots_packed(s->db) && db_vacuum(s->db) != DB_OK) ||
        db_session_state_save(s->db, pool->home, sizeof(pool->home), &pool->home_size) != DB_OK ||
        db_save_snapshot(s->db, pool->snapshot) != DB_OK) {
        fprintf(stderr, "dsadb: --engine-threads: cannot save the copies' snapshot: %s\n",
                db_last_error(s->db)->message);
        close(pool->wake[0]);
        close(pool->wake[1]);
        free(pool->engines);
        free(pool);
        return 0;
    }
    pool->start_serial = pool->handed = pool->applied_any = db_stream_serial(s->db);
    for (k = 0; k < count; k++) {
        engine_t *e;
        e = &pool->engines[k];
        e->pool = pool;
        e->index = k + 1;
        e->view.options = s->options;
        if (pthread_create(&e->thread, NULL, engine_main, e) != 0) {
            pool->count = k;
            break;
        }
    }
    pthread_mutex_lock(&pool->lock);
    while (pool->loaded_count + pool->failed_count < pool->count) pthread_cond_wait(&pool->loaded, &pool->lock);
    pthread_mutex_unlock(&pool->lock);
    (void)unlink(pool->snapshot);
    {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = &pool->wake[0];
        if (epoll_ctl(s->epfd, EPOLL_CTL_ADD, pool->wake[0], &ev) != 0) pool->alive = 0;
    }
    s->engines = pool;
    if (s->options.verbose || !pool->alive)
        fprintf(stderr, "dsadb: %d engine thread%s answer%s reads (from serial %lu)\n", pool->alive,
                pool->alive == 1 ? "" : "s", pool->alive == 1 ? "s" : "", pool->start_serial);
    return 1;
}

/* A change record for the copies (on_change_record's). */
static void engines_feed(server_t *s, const db_stream_record_t *r)
{
    engines_t *pool;
    engine_record_t *copy;
    pool = s->engines;
    if (!pool) return;
    pthread_mutex_lock(&pool->lock);
    pool->handed = r->serial;
    if (!pool->alive) {
        pthread_mutex_unlock(&pool->lock);
        return;
    }
    copy = (engine_record_t *)calloc(1, sizeof(*copy));
    if (copy) {
        copy->r = *r;
        copy->r.bytes = NULL;
        if (r->size) {
            unsigned char *bytes;
            bytes = (unsigned char *)malloc(r->size);
            if (bytes) memcpy(bytes, r->bytes, r->size);
            copy->r.bytes = bytes;
            if (!bytes) {
                free(copy);
                copy = NULL;
            }
        }
    }
    if (copy) {
        copy->pending = pool->alive;
        copy->handed_us = now_us();
        *pool->records_tail = copy;
        pool->records_tail = &copy->next;
        pthread_cond_broadcast(&pool->work);
    } else {
        /* A record the copies cannot have: they stop; the primary answers. */
        fputs("dsadb: out of memory handing a change to the engine threads: they stop\n", stderr);
        pool->stop = 1;
        pthread_cond_broadcast(&pool->work);
    }
    pthread_mutex_unlock(&pool->lock);
}

/* A simple query's statement for the costs: its text with its numbers
 * and quoted strings left out (its literals aside, as its shape), read
 * once and nothing allocated. Never 0. */
static unsigned long engines_key(const char *sql, size_t n)
{
    unsigned long h;
    size_t i;
    h = 2166136261UL;
    for (i = 0; i < n; i++) {
        unsigned char ch;
        ch = (unsigned char)sql[i];
        if (ch == '\'') {
            for (i++; i < n && !(sql[i] == '\'' && (i + 1 >= n || sql[i + 1] != '\'')); i++)
                if (sql[i] == '\'') i++;
            ch = '?';
        } else if (ch >= '0' && ch <= '9' && !(i && (isalnum((unsigned char)sql[i - 1]) || sql[i - 1] == '_'))) {
            while (i + 1 < n && (isdigit((unsigned char)sql[i + 1]) || sql[i + 1] == '.')) i++;
            ch = '?';
        } else ch = (unsigned char)tolower(ch);
        h = (h ^ ch) * 16777619UL;
    }
    return h ? h : 1;
}

/* The statement of key goes to an engine: it takes long enough there, or
 * has not been measured, or is measured again. */
/* Whether connection who, running a statement now, is alone: no other
 * ran one in the last ENGINE_ALONE_US, none has work this round, and no
 * engine runs a job. */
static int engines_alone(engines_t *pool, const void *who)
{
    double now;
    now = now_us();
    if (pool->last_client != who) {
        pool->other_us = pool->last_us;
        pool->last_client = who;
    }
    pool->last_us = now;
    return !pool->busy && pool->submitted == pool->collected && now - pool->other_us > ENGINE_ALONE_US;
}

static int engines_route(engines_t *pool, unsigned long key, int counted, const void *who)
{
    size_t probe;
    int alone;
    alone = engines_alone(pool, who);
    for (probe = 0; probe < 8; probe++) {
        engine_cost_t *c;
        c = &pool->costs[(key + probe) % ENGINE_COSTS];
        if (!c->key) return 1;
        if (c->key == key) {
            /* A write whose rows kept moving on stays, as a quick one. */
            if (c->misses < ENGINE_MISSES && (pool->min_us <= 0 || c->us >= (double)pool->min_us)) {
                /* Alone on a server nothing else keeps busy, a statement
                 * short of a few milliseconds runs there: the hand-off
                 * would only add to it, and none waits behind it long. */
                if (pool->min_us <= 0 || !alone || c->us >= ENGINE_ALONE_US) return 1;
                if (counted && ++c->local >= ENGINE_REMEASURE) {
                    c->local = 0;
                    return 1;
                }
                return 0;
            }
            /* A run kept here counts toward the next measure (a Parse's
             * does not: its Bind's will). */
            if (counted && ++c->local >= ENGINE_REMEASURE) {
                c->local = 0;
                return 1;
            }
            return 0;
        }
    }
    return 1;
}

/* A write of key whose set applied (missed 0), or did not (1). */
static void engines_missed(engines_t *pool, unsigned long key, int missed)
{
    size_t probe;
    for (probe = 0; probe < 8; probe++) {
        engine_cost_t *c;
        c = &pool->costs[(key + probe) % ENGINE_COSTS];
        if (c->key == key) {
            if (!missed) c->misses = 0;
            else if (++c->misses >= ENGINE_MISSES) c->local = 0;
            return;
        }
        if (!c->key) break;
    }
}

static void engines_note(engines_t *pool, unsigned long key, double us)
{
    size_t probe;
    engine_cost_t *c;
    for (probe = 0; probe < 8; probe++) {
        c = &pool->costs[(key + probe) % ENGINE_COSTS];
        if (c->key == key) {
            c->us = c->us * 0.7 + us * 0.3;
            return;
        }
        if (!c->key) break;
    }
    if (probe == 8) c = &pool->costs[key % ENGINE_COSTS];
    c->key = key;
    c->us = us;
    c->local = 0;
    c->misses = 0;
}

/* The connection's statement can go to an engine (its session in use):
 * 1 a read, 2 a write, either with 4 in a transaction block. */
#define ENGINE_READ 1
#define ENGINE_WRITE 2
#define ENGINE_BLOCK 4
static int engines_eligible(server_t *s, client_t *c, char words[3][32])
{
    engines_t *pool;
    int write, block, how;
    pool = s->engines;
    if (!pool || pool->stop || !pool->alive) return 0;
    if (c->failed || c->copy || c->replication || c->cql || c->cancel_pending || c->resume || c->rerun ||
        c->building || c->engines_skip || c->implicit_block || s->owner)
        return 0;
    write = !strcmp(words[0], "insert") || !strcmp(words[0], "update") || !strcmp(words[0], "delete") ||
            !strcmp(words[0], "merge");
    if (write && !pool->writes_on) return 0;
    if (!write && strcmp(words[0], "select") && strcmp(words[0], "with") && strcmp(words[0], "values") &&
        strcmp(words[0], "table"))
        return 0;
    /* A block's statements go with the writes, while its journal holds
     * just what the copies ran. */
    block = c->in_transaction || db_in_transaction(s->db);
    if (block) {
        how = db_block_offloadable(s->db);
        if (!pool->writes_on || !how || (write && how != 3) || db_transaction_changes(s->db) != c->block_entries ||
            db_transaction_rows(s->db) != c->block_rows || c->block_set_size > ENGINE_BLOCK_MAX ||
            (c->block_entries && c->block_generation != db_store_generation(s->db)))
            return 0;
    }
    if (db_session_made_temporaries(s->db) || db_session_serializable(s->db)) return 0;
    /* A commit acknowledged before its sync (synchronous_commit off) is
     * not yet on the copies, nor one this connection's replies still wait
     * for: the statement stays, to read them (counted: the callers have
     * routed it by its cost first). A commit no one was told of yet, the
     * copies may lack, as a reader elsewhere would not see it before its
     * sync. */
    if (pool->handed < s->lazy_serial || c->disk_wait > s->sync_done) {
        pool->unsynced++;
        return 0;
    }
    return (write ? ENGINE_WRITE : ENGINE_READ) | (block ? ENGINE_BLOCK : 0);
}

/* A write's job, or a block's statement's (kind: engines_eligible's), its
 * messages' span left unread: 0 when memory ran out. */
static int engines_writing(client_t *c, engine_job_t *job, int kind, size_t span)
{
    job->write = 1;
    job->span = span;
    if (kind & ENGINE_BLOCK) {
        job->block = 1;
        job->block_entries = c->block_entries;
        job->block_rows = c->block_rows;
        if (c->block_set) {
            job->block_set = (unsigned char *)malloc(c->block_set_size);
            if (!job->block_set) return 0;
            memcpy(job->block_set, c->block_set, c->block_set_size);
            job->block_set_size = c->block_set_size;
        }
    }
    c->consumed -= span;
    return 1;
}

/* A write's text the copies leave to the primary: ROW_ID() names the
 * slots' identifiers, which only the primary assigns. */
static int engines_row_ids(const char *sql)
{
    const char *p;
    size_t k;
    for (p = sql; *p; p++) {
        for (k = 0; k < 6 && p[k] && tolower((unsigned char)p[k]) == "row_id"[k]; k++) continue;
        if (k == 6) return 1;
    }
    return 0;
}

static engine_job_t *engines_job(server_t *s, client_t *c, int kind, const char *sql)
{
    engine_job_t *job;
    unsigned char state[DB_SESSION_STATE_MAX];
    size_t size;
    if (db_session_state_save(s->db, state, sizeof(state), &size) != DB_OK) return NULL;
    job = (engine_job_t *)calloc(1, sizeof(*job));
    if (!job) return NULL;
    job->client = c;
    job->kind = kind;
    job->serial = s->engines->handed;
    job->schema = db_schema_serial(s->db);
    job->generation = db_store_generation(s->db);
    job->sql = copy_text(sql, strlen(sql));
    job->state = (unsigned char *)malloc(size);
    if (!job->sql || !job->state) {
        engine_free_job(job);
        return NULL;
    }
    memcpy(job->state, state, size);
    job->state_size = size;
    return job;
}

static void engines_submit(server_t *s, client_t *c, engine_job_t *job)
{
    engines_t *pool;
    pool = s->engines;
    c->engine_job = job;
    pool->submitted++;
    pthread_mutex_lock(&pool->lock);
    job->submitted_us = now_us();
    if (pool->applied_any >= job->serial) job->caught_up_us = job->submitted_us;
    *pool->queue_tail = job;
    pool->queue_tail = &job->next;
    pthread_cond_signal(&pool->work);
    pthread_mutex_unlock(&pool->lock);
}

/* A simple query's one statement to an engine (span: its message's
 * bytes, read): 1 when it went. A write's message is left unread. */
static int engines_take_query(server_t *s, client_t *c, const char *sql, size_t span)
{
    char words[3][32];
    engine_job_t *job;
    unsigned long key;
    size_t n;
    int kind;
    if (!s->engines) return 0;
    n = strlen(sql);
    if (!one_statement(sql, n)) return 0;
    pgtext_first_words(sql, n, words);
    key = engines_key(sql, n);
    if (!engines_route(s->engines, key, 1, c)) return 0;
    kind = engines_eligible(s, c, words);
    if (!kind || ((kind & (ENGINE_WRITE | ENGINE_BLOCK)) && engines_row_ids(sql))) return 0;
    job = engines_job(s, c, JOB_QUERY, sql);
    if (!job) return 0;
    job->key = key;
    if ((kind & (ENGINE_WRITE | ENGINE_BLOCK)) && !engines_writing(c, job, kind, span)) {
        engine_free_job(job);
        return 0;
    }
    engines_submit(s, c, job);
    return 1;
}

/* The next whole message after at in the connection's input: its type
 * and body, 0 when it is not all there. */
static int engines_peek(client_t *c, size_t at, int *type, const unsigned char **body, size_t *size)
{
    size_t length;
    if (c->in.used < at + 5) return 0;
    length = get_int32(c->in.data + at + 1);
    if (length < 4 || length > MAX_MESSAGE || c->in.used < at + 1 + length) return 0;
    *type = c->in.data[at];
    *body = c->in.data + at + 5;
    *size = length - 4;
    return 1;
}

/* After a Bind (at at): [a Describe of the unnamed portal] and its
 * Execute (all rows), then Sync, all read. 1 with the two found and at
 * past them, at the Sync (left for the loop). */
static int engines_rest(client_t *c, size_t *at, const unsigned char **describe, size_t *describe_size,
                        const unsigned char **execute, size_t *execute_size)
{
    const unsigned char *next;
    size_t next_size, k;
    int type;
    k = *at;
    *describe = NULL;
    *describe_size = 0;
    if (!engines_peek(c, k, &type, &next, &next_size)) return 0;
    if (type == 'D') {
        if (next_size != 2 || next[0] != 'P' || next[1] != '\0') return 0;
        *describe = next;
        *describe_size = next_size;
        k += 1 + 4 + next_size;
        if (!engines_peek(c, k, &type, &next, &next_size)) return 0;
    }
    if (type != 'E' || next_size != 5 || next[0] != '\0' || get_int32_signed(next + 1) != 0) return 0;
    *execute = next;
    *execute_size = next_size;
    k += 1 + 4 + next_size;
    if (!engines_peek(c, k, &type, &next, &next_size) || type != 'S') return 0;
    *at = k;
    return 1;
}

/* A copy of a message's n bytes: 0 when memory ran out. */
static int engines_copy(unsigned char **to, size_t *size, const unsigned char *p, size_t n)
{
    *to = (unsigned char *)malloc(n ? n : 1);
    if (!*to) return 0;
    memcpy(*to, p, n);
    *size = n;
    return 1;
}

/* The key of a statement's costs: its whole text as Parse gave it. */
static unsigned long engines_text_key(const char *text, size_t n)
{
    unsigned long key;
    key = shape_hash(text, n);
    return key ? key : 1;
}

/* The job of a Bind of st (its costs' key), with the Parse before it (or
 * NULL) and the Describe (or NULL) and Execute after it: NULL when memory
 * ran out. */
static engine_job_t *engines_bind_job(server_t *s, client_t *c, statement_t *st, unsigned long key,
                                      const unsigned char *parse, size_t parse_size, const unsigned char *bind,
                                      size_t bind_size, const unsigned char *describe, size_t describe_size,
                                      const unsigned char *execute, size_t execute_size)
{
    engine_job_t *job;
    int k, ok;
    job = engines_job(s, c, JOB_BIND, st->sql);
    if (!job) return NULL;
    job->key = key;
    ok = engines_copy(&job->bind, &job->bind_size, bind, bind_size) &&
         engines_copy(&job->execute, &job->execute_size, execute, execute_size) &&
         (!parse || engines_copy(&job->parse, &job->parse_size, parse, parse_size)) &&
         (!describe || engines_copy(&job->describe, &job->describe_size, describe, describe_size));
    job->occurrence = (int *)malloc(((size_t)st->occurrences + 1) * sizeof(int));
    job->oids = (unsigned long *)malloc(((size_t)st->params + 1) * sizeof(unsigned long));
    if (!ok || !job->occurrence || !job->oids) {
        engine_free_job(job);
        return NULL;
    }
    for (k = 0; k < st->occurrences; k++) job->occurrence[k] = st->occurrence[k];
    job->occurrences = st->occurrences;
    job->params = st->params;
    /* The types Parse left out, the engine's statement tells. */
    for (k = 0; k < st->params; k++) job->oids[k] = st->oids ? st->oids[k] : 0;
    return job;
}

/* A Bind of the unnamed portal followed by [Describe of it] and its
 * Execute (all rows), then Sync, all read: the three to an engine, the
 * Sync left for the loop. 1 when they went (consumed). */
static int engines_take_bind(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    const unsigned char *describe, *execute;
    size_t describe_size, execute_size, at, begin;
    statement_t *st;
    engine_job_t *job;
    unsigned long key;
    int kind;
    if (!s->engines || body[0] != '\0' || size < 2) return 0;
    st = find_statement(c, (const char *)body + 1);
    if (!st || (!st->stmt && !st->deferred) || st->busy || st->notify) return 0;
    key = st->key ? st->key : engines_text_key(st->text, strlen(st->text));
    if (!engines_route(s->engines, key, 1, c)) return 0;
    begin = c->consumed - (size + 5);
    at = c->consumed;
    if (!engines_rest(c, &at, &describe, &describe_size, &execute, &execute_size)) return 0;
    kind = engines_eligible(s, c, st->words);
    if (!kind || ((kind & (ENGINE_WRITE | ENGINE_BLOCK)) && engines_row_ids(st->sql))) return 0;
    job = engines_bind_job(s, c, st, key, NULL, 0, body, size, describe, describe_size, execute, execute_size);
    if (!job) return 0;
    /* The unnamed portal is this Bind's, as on the primary; the Describe
     * and Execute are read (a write's are left unread, its Bind too). */
    c->consumed = at;
    if ((kind & (ENGINE_WRITE | ENGINE_BLOCK)) && !engines_writing(c, job, kind, at - begin)) {
        /* No memory for its block: the Bind runs on the primary. */
        c->consumed = begin + (size + 5);
        engine_free_job(job);
        return 0;
    }
    drop_portal(c, "");
    st->executions++;
    if (st->text) activity_start(s, c, 'E', st->text, strlen(st->text));
    engines_submit(s, c, job);
    return 1;
}

/* A Parse of the unnamed statement, then its Bind to the unnamed portal,
 * [Describe] and Execute as above, then Sync, all read: the four to an
 * engine, which prepares the statement on its copy (from those it keeps
 * when the text came before). The server's engine does not: here the
 * statement is kept as Parse gave it, deferred, and prepared when the
 * connection uses it again (statement_ready). 1 when they went. */
static int engines_take_parse(server_t *s, client_t *c, const unsigned char *body, size_t size)
{
    const unsigned char *bind, *describe, *execute;
    size_t bind_size, describe_size, execute_size, at, i, n, end, next;
    const char *query;
    char words[3][32];
    statement_t *st;
    engine_job_t *job;
    unsigned long key;
    int type, count, k, eligible;
    size_t begin;
    if (!s->engines || size < 4 || body[0] != '\0') return 0;
    begin = c->consumed - (size + 5);
    query = (const char *)body + 1;
    n = strlen(query);
    i = n + 2;
    if (i + 2 > size) return 0;
    count = get_int16(body + i);
    i += 2;
    if (count < 0 || i + 4 * (size_t)count > size) return 0;
    /* A quick statement stays, first of all: its Bind counts the run. */
    key = engines_text_key(query, n);
    if (!engines_route(s->engines, key, 0, c)) return 0;
    at = c->consumed;
    if (!engines_peek(c, at, &type, &bind, &bind_size) || type != 'B' || bind_size < 2 || bind[0] != '\0' ||
        bind[1] != '\0')
        return 0;
    at += 1 + 4 + bind_size;
    if (!engines_rest(c, &at, &describe, &describe_size, &execute, &execute_size)) return 0;
    pgtext_first_words(query, n, words);
    eligible = engines_eligible(s, c, words);
    if (!eligible || ((eligible & (ENGINE_WRITE | ENGINE_BLOCK)) && engines_row_ids(query))) return 0;
    next = statement_end(query, n, 0, &end);
    if (next < n && pgtext_skip_space(query, n, next) != n) return 0;
    st = (statement_t *)calloc(1, sizeof(*st));
    if (!st) return 0;
    st->name = copy_text("", 0);
    st->sql = rewrite_parameters(query, end, &st->occurrence, &st->occurrences, &st->params);
    st->text = copy_text(query, end);
    if (count > st->params) st->params = count;
    if (st->params) {
        st->oids = (unsigned long *)calloc((size_t)st->params, sizeof(unsigned long));
        for (k = 0; st->oids && k < count; k++) st->oids[k] = get_int32(body + i + 4 * (size_t)k);
    }
    job = NULL;
    if (st->name && st->sql && st->text && (!st->params || st->oids))
        job = engines_bind_job(s, c, st, key, body, size, bind, bind_size, describe, describe_size, execute,
                               execute_size);
    if (!job) {
        free_statement(s, st);
        return 0;
    }
    pgtext_first_words(st->sql, strlen(st->sql), st->words);
    st->end_kind = plain_end(st->sql);
    st->prepared_at = now_seconds();
    st->key = key;
    st->deferred = 1;
    drop_statement(s, c, "");
    st->next = c->statements;
    c->statements = st;
    drop_portal(c, "");
    c->consumed = at;
    if ((eligible & (ENGINE_WRITE | ENGINE_BLOCK)) && !engines_writing(c, job, eligible, at - begin)) {
        /* Its Parse runs on the primary after all: the statement goes. */
        c->consumed = begin + (size + 5);
        c->statements = st->next;
        free_statement(s, st);
        engine_free_job(job);
        return 0;
    }
    st->executions++;
    activity_start(s, c, 'E', st->text, strlen(st->text));
    engines_submit(s, c, job);
    return 1;
}

/* The connection's messages read on now, in this round: a write's Sync
 * (or what follows it) waits for no other round, which would come only
 * when epoll next woke. */
static void engines_read_on(server_t *s, client_t *c)
{
    int budget;
    budget = ROUND_MESSAGES;
    s->running = c;
    if (!c->closing && !handle_messages(s, c, &budget)) c->closing = 2;
    s->running = NULL;
    if (budget == 0) s->woken = 1;
    visit_client(s, c);
}

/* A write the copies could not apply: its messages, left unread, are read
 * again by the primary, the engines skipped until its query or Sync ends. */
static void engines_rerun(server_t *s, client_t *c, engine_job_t *job)
{
    s->engines->writes_rerun++;
    engines_missed(s->engines, job->key, 1);
    c->engine_job = NULL;
    c->engines_skip = 1;
    engines_read_on(s, c);
}

/* The sequences a job's copy wanted values of: their ranges given more
 * when a quarter or less is left (logged), and, for a copy without one,
 * taken by every copy before its next job. */
static void engines_grant(server_t *s, engine_job_t *job)
{
    engines_t *pool;
    int w, k;
    pool = s->engines;
    for (w = 0; w < job->wanted_count; w++) {
        const char *name;
        name = job->wanted[w].name;
        if (job->wanted[w].has) {
            if (db_sequence_range(s->db, name, ENGINE_RANGE_FIRST, ENGINE_RANGE_MOST, &pool->range_lock, NULL) ==
                DB_OK)
                pool->ranges_given++;
            continue;
        }
        for (k = 0; k < pool->count; k++) {
            engine_take_t *t;
            db_sequence_range_t *range;
            if (!pool->engines[k].alive) continue;
            /* A sequence gone, or cycling: its statements stay here. */
            if (db_sequence_range(s->db, name, ENGINE_RANGE_FIRST, ENGINE_RANGE_MOST, &pool->range_lock, &range) !=
                DB_OK)
                break;
            t = (engine_take_t *)calloc(1, sizeof(*t));
            if (t) t->name = copy_text(name, strlen(name));
            if (!t || !t->name) {
                if (t) free(t);
                db_sequence_range_release(range);
                break;
            }
            t->range = range;
            pool->ranges_given++;
            pthread_mutex_lock(&pool->lock);
            t->next = pool->engines[k].takes;
            pool->engines[k].takes = t;
            pthread_cond_broadcast(&pool->work);
            pthread_mutex_unlock(&pool->lock);
        }
    }
    while (job->wanted_count > 0) free(job->wanted[--job->wanted_count].name);
}

/* A round's start: whether another connection than the one running has
 * work (input), for engines_route. */
static void engines_round(server_t *s)
{
    client_t *c;
    int ready;
    if (!s->engines) return;
    ready = 0;
    for (c = s->visit; c && ready < 2; c = c->visit_next)
        if (!c->closing && c->consumed < c->in.used) ready++;
    s->engines->busy = ready >= 2;
}

/* The writes' sets, at the round's end: each applied in its client's
 * session and committed (the round's sync is its own), or its statement
 * run on the primary. One whose client waits for the database another
 * transaction holds waits with it. */
static void engines_apply(server_t *s)
{
    engines_t *pool;
    engine_job_t *list, *job;
    pool = s->engines;
    if (!pool || !pool->applying) return;
    list = pool->applying;
    pool->applying = NULL;
    pool->applying_tail = &pool->applying;
    while ((job = list) != NULL) {
        client_t *c;
        int applied;
        list = job->next;
        job->next = NULL;
        c = job->client;
        if (!c || c->closing) {
            if (c) c->engine_job = NULL;
            engine_free_job(job);
            continue;
        }
        if ((s->owner && s->owner != c) || !use_session(s, c)) {
            *pool->applying_tail = job;
            pool->applying_tail = &job->next;
            continue;
        }
        applied = 0;
        s->running = c;
        if (job->schema != db_schema_serial(s->db) || job->generation != db_store_generation(s->db)) {}
        else if (!job->block) {
            if (db_writeset_apply(s->db, job->changes, job->changes_size, &applied) != DB_OK) applied = 0;
        } else if (db_in_transaction(s->db) && db_transaction_changes(s->db) == job->block_entries &&
                   db_transaction_rows(s->db) == job->block_rows && c->block_entries == job->block_entries) {
            size_t *firsts, count;
            if (db_writeset_apply_open(s->db, job->changes, job->changes_size, job->block_entries, c->block_firsts,
                                       &firsts, &count, &applied) != DB_OK)
                applied = 0;
            if (applied) {
                /* The block's set is the copy's, and its slots the primary's. */
                if (!c->block_entries) c->block_generation = job->generation;
                free(c->block_set);
                free(c->block_firsts);
                c->block_set = job->changes;
                c->block_set_size = job->changes_size;
                c->block_entries = count;
                c->block_rows = db_transaction_rows(s->db);
                c->block_firsts = firsts;
                job->changes = NULL;
            }
        }
        s->running = NULL;
        if (!applied) {
            engines_rerun(s, c, job);
            engine_free_job(job);
            continue;
        }
        pool->writes_applied++;
        engines_missed(pool, job->key, 0);
        engines_note(pool, job->key, job->took);
        c->engine_job = NULL;
        c->cancel_pending = 0;
        c->consumed += job->span;
        put_bytes(&c->held, job->out.data, job->out.used);
        if (job->kind == JOB_QUERY) {
            if (job->block) ready_block(c);
            else ready_idle(c);
        }
        /* An open block may now hold the database (too large to park). */
        if (job->block) settle_owner(s, c);
        sync_note(s, c);
        /* Its commit's reply waits for the commit's sync (a block's
         * statement commits nothing, and read only what was synced). */
        if (!job->block) disk_note(s, c, 1);
        activity_end(s, c, job->kind == JOB_QUERY ? 'Q' : 'E');
        profile_end(s, c, 1, 1);
        engine_free_job(job);
        /* A Bind's Sync, and a pipeline's next messages, are read now. */
        engines_read_on(s, c);
    }
}

/* The engines' finished jobs: their replies go out in order, or they run
 * on the primary; the connections read on. A write's set waits for the
 * round's end (engines_apply). */
static void engines_collect(server_t *s)
{
    engines_t *pool;
    engine_job_t *list, *job;
    char drain[64];
    pool = s->engines;
    /* Nothing came back since the last look (the wake pipe tells), and
     * nothing waits for the database. */
    if (!pool || (!s->engines_woken && !pool->deferred)) return;
    s->engines_woken = 0;
    while (read(pool->wake[0], drain, sizeof(drain)) > 0) continue;
    pthread_mutex_lock(&pool->lock);
    list = pool->done;
    pool->done = NULL;
    pool->done_tail = &pool->done;
    if (!pool->alive && pool->queue) {
        /* No engine left: the jobs waiting go back to the primary. */
        for (job = pool->queue; job; job = job->next) job->outcome = JOB_PRIMARY;
        *pool->queue_tail = list;
        list = pool->queue;
        pool->queue = NULL;
        pool->queue_tail = &pool->queue;
    }
    pthread_mutex_unlock(&pool->lock);
    for (job = list; job; job = job->next) pool->collected++;
    /* Those that waited for the database come first, in their order. */
    if (pool->deferred) {
        engine_job_t **tail;
        for (tail = &pool->deferred; *tail; tail = &(*tail)->next) continue;
        *tail = list;
        list = pool->deferred;
        pool->deferred = NULL;
    }
    while ((job = list) != NULL) {
        client_t *c;
        list = job->next;
        job->next = NULL;
        /* Sequences its copy ran short of: values for the copies. */
        if (job->wanted_count) engines_grant(s, job);
        c = job->client;
        if (!c || c->closing) {
            if (c) c->engine_job = NULL;
            engine_free_job(job);
            continue;
        }
        if (job->write) {
            if (job->outcome == JOB_DONE && job->changes) {
                /* Its rows, applied at the round's end. */
                *pool->applying_tail = job;
                pool->applying_tail = &job->next;
                continue;
            }
            if (job->outcome == JOB_PRIMARY) {
                engines_rerun(s, c, job);
                engine_free_job(job);
                continue;
            }
            /* Done with nothing changed, or cancelled: its messages read. */
            c->consumed += job->span;
        }
        if (job->outcome == JOB_PRIMARY) {
            /* The primary answers, as if it had all along: once the
             * database is free for this connection. */
            if ((s->owner && s->owner != c) || !use_session(s, c)) {
                engine_job_t **tail;
                for (tail = &pool->deferred; *tail; tail = &(*tail)->next) continue;
                *tail = job;
                continue;
            }
            pool->primaries++;
            c->engine_job = NULL;
            s->running = c;
            c->rerun = 1;
            c->started_us = now_us();
            if (job->kind == JOB_QUERY) {
                if (!run_sql_text_from(s, c, job->sql, 0)) ready(s, c);
            } else {
                if (job->parse) parse_message(s, c, job->parse, job->parse_size);
                if (!c->skipping) bind_message(s, c, job->bind, job->bind_size);
                if (!c->skipping && job->describe) describe_message(s, c, job->describe, job->describe_size);
                if (!c->skipping) execute_message(s, c, job->execute, job->execute_size);
            }
            c->busy = 0;
            s->running = NULL;
        } else {
            /* Its reply, or its cancellation: outside a transaction block,
             * as it ran (no database needed). */
            c->engine_job = NULL;
            c->cancel_pending = 0;
            if (job->outcome == JOB_DONE) {
                pool->jobs++;
                if (job->parse) pool->parses++;
                engines_note(pool, job->key, job->took);
                if (s->profile) hist_add(&s->profile->hist[PROF_ENGINE_REPLY], now_us() - job->done_us);
                put_bytes(&c->held, job->out.data, job->out.used);
            } else {
                send_error_fields(c, "ERROR", "57014", "canceling statement due to user request", 0);
                /* A block's statement that fails fails its block. */
                if (job->block) c->failed = 1;
            }
            if (job->kind == JOB_QUERY && job->block && !c->failed) ready_block(c);
            else if (job->kind == JOB_QUERY && job->block) {
                size_t at;
                at = begin(&c->held, 'Z');
                put_byte(&c->held, 'E');
                finish(&c->held, at);
            } else if (job->kind == JOB_QUERY) ready_idle(c);
            else if (job->outcome != JOB_DONE) c->skipping = 1;
        }
        c->rerun = 0;
        activity_end(s, c, job->kind == JOB_QUERY ? 'Q' : 'E');
        profile_end(s, c, 0, job->outcome != JOB_PRIMARY);
        /* A copy read only what syncs made durable: its reply waits for
         * none but those its connection's earlier replies wait for. */
        if (!disk_holds(s, c) && !sync_holds(s, c)) release_held(c);
        visit_client(s, c);
        engine_free_job(job);
    }
}

/* The engine threads that answer (SHOW engine_threads). */
static int engines_alive(server_t *s)
{
    int alive;
    if (!s->engines) return 0;
    pthread_mutex_lock(&s->engines->lock);
    alive = s->engines->alive;
    pthread_mutex_unlock(&s->engines->lock);
    return alive;
}

/* Writes go to the engines (SHOW engine_writes). */
static int engines_writes(server_t *s)
{
    return s->engines && s->engines->writes_on;
}

/* The statements the engines answered (ENGINE_ANSWERED), those they sent
 * back (ENGINE_SENT_BACK), or their Parses (ENGINE_PARSES). */
static unsigned long engines_count(server_t *s, int which)
{
    if (!s->engines) return 0;
    return which == ENGINE_PARSES ? s->engines->parses : which == ENGINE_SENT_BACK ? s->engines->primaries :
           which == ENGINE_UNSYNCED ? s->engines->unsynced : which == ENGINE_WRITES_APPLIED ?
           s->engines->writes_applied : which == ENGINE_WRITES_RERUN ? s->engines->writes_rerun :
           which == ENGINE_RANGES ? s->engines->ranges_given : s->engines->jobs;
}

/* What the engine threads measured (EPROF_*): none without them. */
static void engines_profile(server_t *s, int which, wait_hist_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s->engines || which < 0 || which >= EPROF_COUNT) return;
    pthread_mutex_lock(&s->engines->lock);
    *out = s->engines->profile[which];
    pthread_mutex_unlock(&s->engines->lock);
}

static void engines_profile_reset(server_t *s)
{
    if (!s->engines) return;
    pthread_mutex_lock(&s->engines->lock);
    memset(s->engines->profile, 0, sizeof(s->engines->profile));
    s->engines->unsynced = 0;
    pthread_mutex_unlock(&s->engines->lock);
}

/* pg_cancel_backend or a CancelRequest for a connection whose job runs. */
static void engines_cancel(client_t *c)
{
    if (c->engine_job) c->engine_job->cancel = 1;
}

/* A connection that closes while its job runs: the job is let go. */
static void engines_forget(client_t *c)
{
    if (!c->engine_job) return;
    c->engine_job->client = NULL;
    c->engine_job->cancel = 1;
    c->engine_job = NULL;
}

static void engines_stop(server_t *s)
{
    engines_t *pool;
    engine_job_t *job;
    int k;
    pool = s->engines;
    if (!pool) return;
    pthread_mutex_lock(&pool->lock);
    pool->stop = 1;
    for (job = pool->queue; job; job = job->next) job->cancel = 1;
    pthread_cond_broadcast(&pool->work);
    pthread_mutex_unlock(&pool->lock);
    for (k = 0; k < pool->count; k++) pthread_join(pool->engines[k].thread, NULL);
    /* The copies are gone: the ranges they did not take, and the values
     * the primary's ranges did not hand out, go back. */
    for (k = 0; k < pool->count; k++)
        while (pool->engines[k].takes) {
            engine_take_t *t;
            t = pool->engines[k].takes;
            pool->engines[k].takes = t->next;
            db_sequence_range_release(t->range);
            free(t->name);
            free(t);
        }
    db_sequence_ranges_return(s->db);
    while ((job = pool->queue) != NULL) {
        pool->queue = job->next;
        if (job->client) job->client->engine_job = NULL;
        engine_free_job(job);
    }
    while ((job = pool->done) != NULL) {
        pool->done = job->next;
        if (job->client) job->client->engine_job = NULL;
        engine_free_job(job);
    }
    while ((job = pool->deferred) != NULL) {
        pool->deferred = job->next;
        if (job->client) job->client->engine_job = NULL;
        engine_free_job(job);
    }
    while ((job = pool->applying) != NULL) {
        pool->applying = job->next;
        if (job->client) job->client->engine_job = NULL;
        engine_free_job(job);
    }
    pool->records_tail = &pool->records;
    while (pool->records) {
        engine_record_t *r;
        r = pool->records;
        pool->records = r->next;
        free((void *)r->r.bytes);
        free(r);
    }
    if (s->epfd >= 0) (void)epoll_ctl(s->epfd, EPOLL_CTL_DEL, pool->wake[0], NULL);
    close(pool->wake[0]);
    close(pool->wake[1]);
    pthread_mutex_destroy(&pool->lock);
    pthread_mutex_destroy(&pool->ranges);
    pthread_cond_destroy(&pool->work);
    pthread_cond_destroy(&pool->loaded);
    free(pool->engines);
    free(pool);
    s->engines = NULL;
}
