/* Included by snapshot.c. The writer deliberately shares the DSDL reader,
 * byte encoder, indexed cursor and sparse replay maps with crash recovery.
 * A statement publishes new bookmarks only after checking its entire set
 * of proposed rows. The WAL receives one segment per transaction. */
/* A changed slot's live version before the statement, if it had one. */
typedef struct paged_slot {
    unsigned long pos;
    live_version_t version;
    int present;
} paged_slot_t;

typedef struct paged_block {
    unsigned long part;
    int base, present;
    disk_range_t range;
} paged_block_t;

typedef struct paged_undo {
    db_kind_t kind;
    unsigned long last_id, logged, slots, crc;
    size_t holes, bytes, ranges, estimate, count, records;
    size_t rows;                     /* the rows its statements changed (count, or more once merged) */
    int had_tail;
    db_live_index_stats_t live;
    size_t table_no, block_count, previous;
    /* Only the prefix above this line goes to the private stack. */
    db_table_t *table;
    paged_slot_t *changes;
    size_t capacity;
    ds_vec_t blocks;
} paged_undo_t;

/* Commit cannot read a scratch file after publishing the WAL. Keep
 * totals for the archived prefix per table, reversing them on undo. */
typedef struct undo_table {
    db_table_t *table;
    unsigned long inserted, updated, deleted, changed;
} undo_table_t;

#define UNDO_PAGE 4096
#define UNDO_PAYLOAD (UNDO_PAGE - 4)
#define UNDO_HEADER offsetof(paged_undo_t, table)
#define UNDO_PER_PAGE (UNDO_PAGE / sizeof(paged_slot_t))

/* Private data has no crash recovery obligations. Its file is unlinked
 * before writing any user bytes. Append only after the current valid
 * prefix. Savepoints can shorten that prefix without performing I/O, even
 * after a short write or ENOSPC. Separate per-block checksums prevent a
 * damaged scratch file from becoming a valid, freshly checksummed WAL. */
static size_t pending_size(const db_paged_writer_t *w)
{
    return w->spilled + ds_vec_size(&w->bytes);
}

static size_t block_count(size_t size)
{
    return size ? 1 + (size - 1) / DB_PAGE_BYTES : 0;
}

static unsigned long partial_crc(db_paged_writer_t *w)
{
    size_t n, last;
    n = pending_size(w);
    last = n % DB_PAGE_BYTES;
    if (!last) return 0;
    if (w->fd >= 0) return *(unsigned long *)ds_vec_back(&w->checks);
    return db_crc32(0, (const unsigned char *)ds_vec_data(&w->bytes) + n - last, last);
}

/* The sealed private file in runs: each run's bytes, from its start to
 * the next run's, under a nonce of its own (ChaCha20 at the offset from
 * the run's start). Bytes go only at the end; a write below the furthest
 * offset any write reached (after a savepoint's rewind, or a failed
 * write) starts a new run, so no nonce ever seals two texts at one
 * offset, and no byte before the rewind is written again. */
typedef struct paged_seal {
    size_t at;
    unsigned char nonce[12];
} paged_seal_t;

static void discard_spill(db_paged_writer_t *w)
{
    if (w->fd >= 0) (void)close(w->fd);
    w->fd = -1;
    w->spilled = 0;
    w->sealed = 0;
    ds_vec_clear(&w->checks);
    if (ds_vec_size(&w->seals)) db_wipe(ds_vec_data(&w->seals), ds_vec_size(&w->seals) * sizeof(paged_seal_t));
    ds_vec_clear(&w->seals);
}

/* The run for bytes written at at: the last one, or a new one when the
 * file reached past at before. */
static db_status_t seal_run(db_t *db, db_paged_writer_t *w, size_t at)
{
    paged_seal_t run;
    while (ds_vec_size(&w->seals) && ((paged_seal_t *)ds_vec_back(&w->seals))->at >= at)
        ds_vec_pop(&w->seals, NULL);
    if (ds_vec_size(&w->seals) && at >= w->sealed) return DB_OK;
    run.at = at;
    if (!db_keyring_nonce(w->keys, run.nonce)) return db_fail(db, DB_IO, 0, "an encrypted store needs /dev/urandom");
    return ds_vec_push(&w->seals, &run) == DS_OK ? DB_OK : db_alloc_error(db);
}

/* n bytes read from at, opened run by run. */
static void seal_open(db_paged_writer_t *w, size_t at, unsigned char *p, size_t n)
{
    const paged_seal_t *run;
    size_t i, upto, part;
    i = ds_vec_size(&w->seals);
    while (i > 1 && ((const paged_seal_t *)ds_vec_at(&w->seals, i - 1))->at > at) i--;
    while (n && i > 0) {
        run = (const paged_seal_t *)ds_vec_at(&w->seals, i - 1);
        upto = i < ds_vec_size(&w->seals) ? ((const paged_seal_t *)ds_vec_at(&w->seals, i))->at : (size_t)-1;
        part = upto - at < n ? upto - at : n;
        db_keyring_stream(w->keys, run->nonce, (unsigned long)(at - run->at), p, part);
        at += part; p += part; n -= part;
        i++;
    }
}

static void pending_rewind(db_t *db, size_t size, unsigned long crc)
{
    db_paged_writer_t *w;
    w = db->writer;
    if (!size) {
        discard_spill(w);
        ds_vec_clear(&w->bytes);
        /* A large completed transaction must not permanently consume
         * capacity needed by the next statement on this connection. */
        if (ds_vec_capacity(&w->bytes) > DB_PAGE_BYTES) {
            ds_vec_destroy(&w->bytes);
            ds_vec_init(&w->bytes, 1, &db->context);
        }
        if (ds_vec_capacity(&w->checks) > 64) {
            ds_vec_destroy(&w->checks);
            ds_vec_init(&w->checks, sizeof(unsigned long), &db->context);
        }
        if (!ds_vec_size(&w->undo) && ds_vec_capacity(&w->undo) > 16) {
            ds_vec_destroy(&w->undo);
            ds_vec_init(&w->undo, sizeof(paged_undo_t), &db->context);
        }
    } else if (w->fd < 0) {
        (void)ds_vec_resize(&w->bytes, size, NULL);
    } else {
        ds_vec_clear(&w->bytes);
        w->spilled = size;
        (void)ds_vec_resize(&w->checks, block_count(size), NULL);
        if (size % DB_PAGE_BYTES) *(unsigned long *)ds_vec_back(&w->checks) = crc;
    }
}

static db_status_t spill_append(db_t *db, const unsigned char *p, size_t size)
{
    db_paged_writer_t *w;
    size_t at, n, done, part;
    unsigned long *crc;
    ssize_t written;
    w = db->writer;
    at = w->spilled;
    if (size > DB_NONE - at || (off_t)(at + size) < 0 || (size_t)(off_t)(at + size) != at + size)
        return db_fail(db, DB_LIMIT, 0, "private transaction exceeds temporary file size");
    if (ds_vec_resize(&w->checks, block_count(at + size), NULL) != DS_OK) return db_alloc_error(db);
    while (size) {
        part = at % DB_PAGE_BYTES;
        n = DB_PAGE_BYTES - part;
        if (n > size) n = size;
        {
            unsigned char sealed[DB_PAGE_BYTES];
            const unsigned char *out;
            out = p;
            if (w->keys) {
                paged_seal_t *run;
                db_status_t status;
                status = seal_run(db, w, at);
                if (status != DB_OK) return status;
                run = (paged_seal_t *)ds_vec_back(&w->seals);
                memcpy(sealed, p, n);
                db_keyring_stream(w->keys, run->nonce, (unsigned long)(at - run->at), sealed, n);
                /* Whatever happens next, these offsets are used. */
                if (at + n > w->sealed) w->sealed = at + n;
                out = sealed;
            }
            done = 0;
            while (done < n) {
                written = pwrite(w->fd, out + done, n - done, (off_t)(at + done));
                if (written < 0 && errno == EINTR) continue;
                if (written <= 0) {
                    db_wipe(sealed, sizeof(sealed));
                    return db_fail(db, DB_IO, 0, "cannot write private transaction file");
                }
                done += (size_t)written;
                w->spill_stats.bytes_written += (size_t)written;
                db->stat_temp_bytes += (double)written;
            }
            if (w->keys) db_wipe(sealed, n);
        }
        crc = (unsigned long *)ds_vec_at(&w->checks, at / DB_PAGE_BYTES);
        *crc = db_crc32(part ? *crc : 0, p, n);
        p += n; at += n; size -= n;
    }
    w->spilled = at;
    if (at > w->spill_stats.peak_bytes) w->spill_stats.peak_bytes = at;
    return DB_OK;
}

static db_status_t spill_start(db_t *db)
{
    static const char suffix[] = "/dsadb-txn-XXXXXX";
    db_paged_writer_t *w;
    const char *dir;
    char *path;
    size_t n;
    int rc;
    db_status_t status;
    w = db->writer;
    dir = db->temp_directory;
    if (!dir) dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    n = strlen(dir);
    if (n > DB_NONE - sizeof(suffix)) return db_fail(db, DB_LIMIT, 0, "temporary path too long");
    path = (char *)db_alloc(db, n + sizeof(suffix));
    if (!path) return db_alloc_error(db);
    memcpy(path, dir, n);
    memcpy(path + n, suffix, sizeof(suffix));
    w->fd = mkstemp(path);
    if (w->fd >= 0) {
        do { rc = unlink(path); } while (rc < 0 && errno == EINTR);
        if (rc < 0 || fcntl(w->fd, F_SETFD, FD_CLOEXEC) < 0) discard_spill(w);
    }
    db_free(db, path);
    if (w->fd < 0) return db_fail(db, DB_IO, 0, "cannot create private transaction file");
    w->spill_stats.files++;
    db_stat_temp_file(db, 0);
    status = spill_append(db, (const unsigned char *)ds_vec_data(&w->bytes), ds_vec_size(&w->bytes));
    /* Until migration succeeds the vector is the authoritative prefix. */
    if (status != DB_OK) { discard_spill(w); return status; }
    ds_vec_destroy(&w->bytes);
    ds_vec_init(&w->bytes, 1, &db->context);
    return DB_OK;
}

static db_status_t spill_flush(db_t *db)
{
    db_paged_writer_t *w;
    db_status_t status;
    w = db->writer;
    if (w->fd < 0 || !ds_vec_size(&w->bytes)) return DB_OK;
    status = spill_append(db, (const unsigned char *)ds_vec_data(&w->bytes), ds_vec_size(&w->bytes));
    if (status == DB_OK) ds_vec_clear(&w->bytes);
    return status;
}

static db_status_t pending_append(db_t *db, const unsigned char *p, size_t size)
{
    db_paged_writer_t *w;
    db_status_t status;
    w = db->writer;
    if (size > DB_NONE - pending_size(w)) return db_fail(db, DB_LIMIT, 0, "transaction size overflow");
    if ((w->fd >= 0 || pending_size(w) + size > w->spill_stats.memory_threshold) &&
        pending_size(w) + size > w->spill_stats.file_limit)
        return db_fail(db, DB_LIMIT, 0, "private transaction exceeds spill limit");
    if (w->fd < 0 && pending_size(w) + size > w->spill_stats.memory_threshold) {
        status = spill_start(db);
        if (status != DB_OK) return status;
    }
    if (w->fd >= 0 && size + ds_vec_size(&w->bytes) > DB_PAGE_BYTES) {
        status = spill_flush(db);
        if (status != DB_OK) return status;
        if (size >= DB_PAGE_BYTES) return spill_append(db, p, size);
    }
    return ds_vec_append(&w->bytes, p, size) == DS_OK ? DB_OK : db_alloc_error(db);
}

static ds_status_t spill_block(db_paged_writer_t *w, size_t at, unsigned char *out)
{
    size_t n, done;
    ssize_t got;
    n = w->spilled - at;
    if (n > DB_PAGE_BYTES) n = DB_PAGE_BYTES;
    done = 0;
    while (done < n) {
        got = pread(w->fd, out + done, n - done, (off_t)(at + done));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return DS_ERR_IO;
        done += (size_t)got;
        w->spill_stats.bytes_read += (size_t)got;
    }
    if (w->keys) seal_open(w, at, out, n);
    if (db_crc32(0, out, n) != *(unsigned long *)ds_vec_at(&w->checks, at / DB_PAGE_BYTES))
        return DS_ERR_INVALID;
    return DS_OK;
}

/* The segment count is virtual. A savepoint never patches the file. */
static ds_status_t pending_read(db_paged_writer_t *w, size_t pos, unsigned char *out, size_t size)
{
    unsigned char buf[DB_PAGE_BYTES];
    size_t part, n, copied;
    ds_status_t rc;
    if (pos > pending_size(w) || size > pending_size(w) - pos) return DS_ERR_INVALID;
    if (w->fd < 0) memcpy(out, (const unsigned char *)ds_vec_data(&w->bytes) + pos, size);
    else {
        copied = 0;
        while (copied < size) {
            part = (pos + copied) % DB_PAGE_BYTES;
            n = DB_PAGE_BYTES - part;
            if (n > size - copied) n = size - copied;
            rc = spill_block(w, pos + copied - part, buf);
            if (rc != DS_OK) return rc;
            memcpy(out + copied, buf + part, n);
            copied += n;
        }
    }
    if (!pos && size >= 4) put32(out, (unsigned long)w->records);
    return DS_OK;
}

static void pending_to_log(snapshot_stream_t *s)
{
    unsigned char buf[DB_PAGE_BYTES];
    db_paged_writer_t *w;
    ds_status_t rc;
    size_t at, n;
    w = s->db->writer;
    if (w->fd < 0) {
        write_u32(s, (unsigned long)w->records);
        write_bytes(s, (const unsigned char *)ds_vec_data(&w->bytes) + 4, pending_size(w) - 4);
        return;
    }
    for (at = 0; at < w->spilled && s->status == DB_OK; at += n) {
        n = w->spilled - at;
        if (n > DB_PAGE_BYTES) n = DB_PAGE_BYTES;
        rc = spill_block(w, at, buf);
        if (rc != DS_OK) { s->status = db_store_error(s->db, rc); return; }
        if (!at) put32(buf, (unsigned long)w->records);
        write_bytes(s, buf, n);
    }
}

db_status_t db_set_paged_write_memory(db_t *db, size_t limit)
{
    if (!db) return DB_ERROR;
    if (!db->writer) return db_fail(db, DB_STATE, 0, "requires a paged writer");
    if (db_paged_pending(db)) return db_fail(db, DB_STATE, 0, "cannot change memory threshold during writes");
    db->writer->spill_stats.memory_threshold = limit;
    return DB_OK;
}

db_status_t db_set_paged_spill_limit(db_t *db, size_t limit)
{
    if (!db) return DB_ERROR;
    if (!db->writer) return db_fail(db, DB_STATE, 0, "requires a paged writer");
    if (db_paged_pending(db)) return db_fail(db, DB_STATE, 0, "cannot change spill limit during writes");
    db->writer->spill_stats.file_limit = limit;
    return DB_OK;
}

int db_paged_spill_stats(const db_t *db, db_paged_spill_stats_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
        if (db && db->writer) {
            *out = db->writer->spill_stats;
            out->active_bytes = db->writer->spilled;
            out->undo_memory = db->writer->undo_memory;
            out->undo_pages = db->writer->undo_pages;
            out->undo_peak_pages = db->writer->undo_peak_pages;
        }
    }
    return db && db->writer;
}

static unsigned long staged_count(const void *impl)
{
    const db_paged_writer_t *w;
    size_t n;
    w = (const db_paged_writer_t *)impl;
    n = pending_size(w);
    if (!n) return ds_page_store_count(w->wal);
    return w->first + 1 + (n + w->prefix - 1) / PAYLOAD_BYTES;
}

static ds_status_t staged_read(void *impl, unsigned long number, void *out)
{
    db_paged_writer_t *w;
    unsigned char *p;
    size_t pos, prefix, n;
    ds_status_t rc;
    w = (db_paged_writer_t *)impl;
    if (!pending_size(w) || number < w->first)
        return ds_page_store_read(w->wal, number, out);
    p = (unsigned char *)out;
    memset(p, 0, DB_PAGE_BYTES);
    if (number >= staged_count(w)) return DS_OK;
    prefix = number == w->first ? w->prefix : 0;
    pos = (number - w->first) * PAYLOAD_BYTES + prefix - w->prefix;
    n = pending_size(w) - pos;
    if (n > PAYLOAD_BYTES - prefix) n = PAYLOAD_BYTES - prefix;
    memcpy(p, "DSDL", 4);
    put32(p + 4, prefix ? 2 : 1);
    put32(p + 8, number);
    put32(p + 12, prefix + n);
    if (prefix) memcpy(p + HEADER_BYTES, w->head + HEADER_BYTES, prefix);
    rc = pending_read(w, pos, p + HEADER_BYTES + prefix, n);
    if (rc != DS_OK) return rc;
    put32(p + CRC_OFFSET, db_crc32(0, p, CRC_OFFSET));
    return DS_OK;
}

static ds_status_t staged_write(void *impl, unsigned long number, const void *buf)
{
    (void)impl; (void)number; (void)buf;
    return DS_ERR_UNSUPPORTED;
}

static ds_status_t staged_sync(void *impl)
{
    (void)impl;
    return DS_OK;
}

static const ds_page_store_ops_t staged_ops = {
    "dsadb pending segment", 0, staged_read, staged_write, staged_sync, staged_count, NULL, NULL
};

int db_paged_write_stats(const db_t *db, db_paged_write_stats_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
        if (db && db->writer) {
            *out = db->writer->stats;
            out->pending_records = db_paged_pending(db);
            out->pending_bytes = pending_size(db->writer);
        }
    }
    return db && db->writer;
}

db_status_t db_paged_enable(db_t *db)
{
    db_paged_writer_t *w;
    const void *key;
    void *value;
    size_t cursor;
    db_table_t *table;
    if (db->paged_layout_changed)
        return db_fail(db, DB_UNSUPPORTED, 0,
                       "paged writes need a compacted row layout; run resident VACUUM (INDEXED)");
    /* An apparently unrelated write can fire a trigger, change a parent
     * key, feed a publication or be subject to a row policy, and a
     * deferrable key's rows wait in the resident maps. Fail closed for
     * catalogs requiring those resident services. */
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        table = *(db_table_t **)value;
        if (table->name[0] == '.' || ds_vec_size(&table->foreign_keys) ||
            db_is_trigger(table) || db_is_assertion(table) || db_has_deferrable(table))
            return db_fail(db, DB_STATE, 0, "this catalog requires a resident writer");
    }
    w = (db_paged_writer_t *)db_calloc(db, 1, sizeof(*w));
    if (!w) return db_alloc_error(db);
    ds_vec_init(&w->bytes, 1, &db->context);
    w->fd = -1;
    w->spill_stats.memory_threshold = db->config.memory_limit / 16;
    w->spill_stats.file_limit = DB_NONE;
    if (w->spill_stats.memory_threshold > 262144) w->spill_stats.memory_threshold = 262144;
    ds_vec_init(&w->checks, sizeof(unsigned long), &db->context);
    ds_vec_init(&w->seals, sizeof(paged_seal_t), &db->context);
    w->keys = db_store_keys(db);
    ds_vec_init(&w->undo, sizeof(paged_undo_t), &db->context);
    ds_vec_init(&w->undo_tables, sizeof(undo_table_t), &db->context);
    w->view.ops = &staged_ops;
    w->view.page_size = DB_PAGE_BYTES;
    w->view.impl = w;
    w->wal = db->read_store;
    db->read_store = &w->view;
    db->writer = w;
    return DB_OK;
}

static void free_metadata(db_t *db, paged_undo_t *old);

void db_paged_close(db_t *db)
{
    size_t i;
    if (!db->writer) return;
    discard_spill(db->writer);
    if (db->writer->undo_open) ds_page_store_close(&db->writer->undo_store);
    db_keyring_free(db, db->writer->undo_keys);
    ds_vec_destroy(&db->writer->checks);
    ds_vec_destroy(&db->writer->seals);
    for (i = 0; i < ds_vec_size(&db->writer->undo); i++)
        free_metadata(db, (paged_undo_t *)ds_vec_at(&db->writer->undo, i));
    ds_vec_destroy(&db->writer->undo);
    ds_vec_destroy(&db->writer->undo_tables);
    ds_vec_destroy(&db->writer->bytes);
    db_free(db, db->writer);
    db->writer = NULL;
}

int db_paged_allowed(const db_stmt_t *s)
{
    if (s->has_delta || s->lock_mode) return 0;
    if (s->kind == ST_MAINTENANCE && (s->set_count || s->reset_settings)) return 1;
    return s->kind == ST_SELECT || s->kind == ST_INSERT || s->kind == ST_UPDATE ||
           s->kind == ST_DELETE || (s->kind >= ST_BEGIN && s->kind <= ST_CHECKPOINT) || s->kind == ST_VACUUM ||
           s->kind == ST_SET_TRANSACTION || s->kind == ST_SET_ZONE || s->kind == ST_SET_SCHEMA;
}

/* A key's first column: an INTEGER, or one the base has typed postings
 * for; a composite key's must have postings (typed postings give them
 * to the columns that lead composite keys). */
static int paged_posting_column(db_table_t *t, size_t i, size_t count)
{
    if (!count || i >= ds_vec_size(&t->columns)) return 0;
    if (db_disk_secondary_column(t, i)) return 1;
    return count == 1 && ((db_column_t *)ds_vec_at(&t->columns, i))->type == DB_INTEGER;
}

/* The v2 base remains immutable. Reads merge the latest slot versions
 * or scan. A resident reopen rebuilds its own maps from the log. */
static int paged_secondary_write(db_stmt_t *s, db_table_t *t)
{
    size_t i;
    db_index_t *ix;
    db_unique_t *u;
    if (!ds_vec_size(&t->indexes) && !ds_vec_size(&t->uniques)) return 1;
    if (!s->db->settings[DB_SETTING_PAGED_SECONDARY] || !db_isnap_secondary(t->disk->index)) return 0;
    for (i = 0; i < ds_vec_size(&t->indexes); i++) {
        ix = *(db_index_t **)ds_vec_at(&t->indexes, i);
        if (!paged_posting_column(t, ix->columns[0], ix->count) ||
            (ix->options.method != DB_METHOD_BTREE && ix->options.method != DB_METHOD_HASH)) return 0;
    }
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(db_unique_t **)ds_vec_at(&t->uniques, i);
        if (s->upsert || s->skip_conflict || u->primary || u->overlaps || u->collated ||
            !paged_posting_column(t, u->columns[0], u->count)) return 0;
    }
    return 1;
}

db_status_t db_paged_validate(db_stmt_t *s)
{
    db_table_t *t;
    if (!db_paged_allowed(s)) return db_fail(s->db, DB_STATE, 0, "statement requires a resident writer");
    if (s->kind != ST_INSERT && s->kind != ST_UPDATE && s->kind != ST_DELETE) return DB_OK;
    t = s->table;
    /* The indexed store keeps an INTEGER's keys, and a BIGINT's in an
     * index with 64-bit keys or in a table a wide index holds
     * (snapshot.c indexed_table). */
    if (t && t->primary != DB_NONE && ((db_column_t *)ds_vec_at(&t->columns, t->primary))->type != DB_INTEGER &&
        !(wide_table(t) && db_disk_indexed(t)))
        return db_fail(s->db, DB_STATE, 0,
                       "paged writes need an INTEGER primary key, a BIGINT one in an index built with "
                       "paged_bigint_keys, or none; write this table with a resident writer");
    if (!db_disk_indexed(t) || t->identity || t->sequence || t->view_text || t->period_name ||
        db_versioned(t, NULL, NULL) || !paged_secondary_write(s, t) ||
        ds_vec_size(&t->foreign_keys) || s->triggers || s->portion_name ||
        (s->upsert && (s->conflict_unique || t->primary == DB_NONE)) ||
        s->auto_key || s->default_key || s->identity_fill || s->probe_query ||
        ds_vec_size(&s->joins) || s->left_derived || s->sources)
        return db_fail(s->db, DB_STATE, 0, "this write requires a resident table or an explicit key");
    return DB_OK;
}

static db_status_t staged_start(db_t *db)
{
    db_paged_writer_t *w;
    ds_status_t rc;
    unsigned long n;
    w = db->writer;
    w->first = ds_page_store_count(w->wal);
    w->prefix = 0;
    if (!w->first) return db_fail(db, DB_CORRUPT, 0, "missing indexed store");
    rc = ds_page_store_read(w->wal, w->first - 1, w->head);
    if (rc != DS_OK) return db_store_error(db, rc);
    n = get32(w->head + 12);
    if (!n || n > PAYLOAD_BYTES || memcmp(w->head, "DSDL", 4) ||
        (get32(w->head + 4) != 1 && get32(w->head + 4) != 2) ||
        get32(w->head + 8) != w->first - 1 ||
        get32(w->head + CRC_OFFSET) != db_crc32(0, w->head, CRC_OFFSET))
        return db_fail(db, DB_CORRUPT, 0, "invalid last live page");
    if (n + 64 <= PAYLOAD_BYTES) { w->first--; w->prefix = n; }
    return DB_OK;
}

/* Record only the affected slots and block summaries. Prior owners can be
 * restored without allocating. The DSA maps retain capacity after removal,
 * and we remove all new owners first, including those in a key swap. */
static db_status_t save_metadata(db_t *db, paged_undo_t *old, ds_vec_t *items)
{
    db_disk_table_t *d;
    db_edit_t *edit;
    paged_slot_t *slot;
    paged_block_t *b;
    unsigned long part;
    disk_range_t *range;
    db_status_t status;
    size_t i;
    int base;
    d = old->table->disk;
    old->slots = d->slots;
    old->estimate = d->estimate;
    old->ranges = ds_vec_size(&d->ranges);
    old->had_tail = d->tail != NULL;
    if (old->kind == ST_INSERT) return DB_OK;
    old->changes = (paged_slot_t *)db_calloc(db, old->count, sizeof(*slot));
    if (!old->changes) return db_alloc_error(db);
    old->capacity = old->count;
    for (i = 0; i < old->count; i++) {
        edit = (db_edit_t *)ds_vec_at(items, i);
        slot = old->changes + i;
        slot->pos = (unsigned long)edit->position;
        if (i && slot->pos <= old->changes[i-1].pos)
            return db_fail(db, DB_STATE, 0, "paged edits must follow physical order");
        if (d->tail) {
            status = db_tail_find(d->tail->rows, slot->pos, &slot->version);
            if (status != DB_ROW && status != DB_DONE) return status;
            slot->present = status == DB_ROW;
        }
        base = slot->pos < d->base_slots;
        part = base ? slot->pos / DISK_RANGE_ROWS : range_for_slot(d, slot->pos);
        if (part == DB_NONE) return db_fail(db, DB_CORRUPT, 0, "missing edited block");
        b = (paged_block_t *)ds_vec_back(&old->blocks);
        if (b && b->part == part && b->base == base) continue;
        if (!i && old->count == 1 && ds_vec_reserve(&old->blocks, 1) != DS_OK)
            return db_alloc_error(db);
        b = (paged_block_t *)ds_vec_emplace(&old->blocks);
        if (!b) return db_alloc_error(db);
        b->base = base; b->part = part;
        range = base ? (d->tail ? (disk_range_t *)ds_rh_map_get(&d->tail->blocks, &part) : NULL) :
                       (disk_range_t *)ds_vec_at(&d->ranges, part);
        b->present = range != NULL;
        if (range) b->range = *range;
        else memset(&b->range, 0, sizeof(b->range));
    }
    return DB_OK;
}

static void free_metadata(db_t *db, paged_undo_t *old)
{
    db_free(db, old->changes);
    old->changes = NULL;
    ds_vec_destroy(&old->blocks);
}

/* The archive is a stack of [slots, blocks, header] records. The
 * header's previous offset can point inside a page. A new batch always
 * starts on a fresh page so a failed append cannot damage that prefix.
 * Check each page on read, including for stores without encryption. */
typedef struct undo_io {
    unsigned char page[UNDO_PAGE];
    size_t number, used;
} undo_io_t;

static size_t undo_size(const paged_undo_t *old)
{
    return sizeof(*old) + old->capacity * sizeof(paged_slot_t) +
           ds_vec_capacity(&old->blocks) * sizeof(paged_block_t);
}

static db_status_t undo_flush(db_t *db, undo_io_t *io)
{
    ds_status_t rc;
    memset(io->page + io->used, 0, UNDO_PAYLOAD - io->used);
    put32(io->page + UNDO_PAYLOAD, db_crc32(0, io->page, UNDO_PAYLOAD));
    rc = ds_page_store_write(&db->writer->undo_store, (unsigned long)io->number, io->page);
    if (rc != DS_OK) return db_store_error(db, rc);
    io->number++;
    io->used = 0;
    return DB_OK;
}

static db_status_t undo_put(db_t *db, undo_io_t *io, const void *data, size_t bytes)
{
    size_t n;
    db_status_t status;
    const unsigned char *p;
    p = (const unsigned char *)data;
    while (bytes) {
        if (io->number >= U32_MAX_VALUE || io->number >= DB_NONE / UNDO_PAYLOAD)
            return db_fail(db, DB_LIMIT, 0, "private undo file too large");
        n = UNDO_PAYLOAD - io->used;
        if (bytes < n) n = bytes;
        memcpy(io->page + io->used, p, n);
        p += n;
        bytes -= n;
        io->used += n;
        if (io->used == UNDO_PAYLOAD) {
            status = undo_flush(db, io);
            if (status != DB_OK) return status;
        }
    }
    return DB_OK;
}

static db_status_t undo_get(db_t *db, undo_io_t *io, size_t offset, void *data, size_t bytes)
{
    ds_status_t rc;
    size_t page, at, n;
    unsigned char *p;
    p = (unsigned char *)data;
    while (bytes) {
        page = offset / UNDO_PAYLOAD;
        at = offset % UNDO_PAYLOAD;
        if (page != io->number) {
            rc = ds_page_store_read(&db->writer->undo_store, (unsigned long)page, io->page);
            if (rc != DS_OK) return db_store_error(db, rc);
            if (get32(io->page + UNDO_PAYLOAD) != db_crc32(0, io->page, UNDO_PAYLOAD))
                return db_fail(db, DB_CORRUPT, 0, "damaged private undo page");
            io->number = page;
        }
        n = UNDO_PAYLOAD - at;
        if (bytes < n) n = bytes;
        memcpy(p, io->page + at, n);
        p += n;
        offset += n;
        bytes -= n;
    }
    return DB_OK;
}

static void undo_account(db_paged_writer_t *w, const paged_undo_t *old, int reverse)
{
    undo_table_t *t;
    unsigned long rows;
    t = (undo_table_t *)ds_vec_at(&w->undo_tables, old->table_no);
    rows = (unsigned long)old->rows;
    if (reverse) rows = 0UL - rows;
    if (old->kind == ST_INSERT) t->inserted += rows;
    else if (old->kind == ST_UPDATE) t->updated += rows;
    else t->deleted += rows;
    if (reverse) t->changed -= old->count;
    else t->changed += old->count;
}

/* Archive the whole resident suffix, including one-row statements that
 * cannot coalesce. Keep it intact until every write has succeeded. */
static db_status_t undo_archive(db_t *db)
{
    db_paged_writer_t *w;
    paged_undo_t *old;
    undo_io_t io;
    undo_table_t *t;
    size_t i, k, end;
    db_status_t status;
    w = db->writer;
    if (!w->undo_open) {
        status = db_private_store(db, UNDO_PAGE, DB_MEMBER_UNDO, &w->undo_store, &w->undo_keys);
        if (status != DB_OK) return status;
        w->undo_open = 1;
    }
    io.number = w->undo_pages;
    io.used = 0;
    end = w->undo_end;
    for (i = 0; i < ds_vec_size(&w->undo); i++) {
        old = (paged_undo_t *)ds_vec_at(&w->undo, i);
        for (k = 0; k < ds_vec_size(&w->undo_tables); k++) {
            t = (undo_table_t *)ds_vec_at(&w->undo_tables, k);
            if (t->table == old->table) break;
        }
        if (k == ds_vec_size(&w->undo_tables)) {
            t = (undo_table_t *)ds_vec_emplace(&w->undo_tables);
            if (!t) return db_alloc_error(db);
            memset(t, 0, sizeof(*t));
            t->table = old->table;
        }
        old->table_no = k;
        old->previous = end;
        old->block_count = ds_vec_size(&old->blocks);
        if (old->changes) {
            status = undo_put(db, &io, old->changes, old->count * sizeof(paged_slot_t));
            if (status != DB_OK) return status;
        }
        status = undo_put(db, &io, ds_vec_data(&old->blocks), old->block_count * sizeof(paged_block_t));
        if (status == DB_OK) status = undo_put(db, &io, old, UNDO_HEADER);
        if (status != DB_OK) return status;
        end = io.number * UNDO_PAYLOAD + io.used;
    }
    if (io.used) {
        status = undo_flush(db, &io);
        if (status != DB_OK) return status;
    }
    w->undo_end = end;
    w->undo_pages = (unsigned long)io.number;
    if (w->undo_pages > w->undo_peak_pages) w->undo_peak_pages = w->undo_pages;
    for (i = 0; i < ds_vec_size(&w->undo); i++) {
        old = (paged_undo_t *)ds_vec_at(&w->undo, i);
        undo_account(w, old, 0);
        free_metadata(db, old);
    }
    w->undo_memory = 0;
    ds_vec_clear(&w->undo);
    return DB_OK;
}

static db_status_t undo_header(db_t *db, undo_io_t *io, paged_undo_t *old, size_t *slots, size_t *blocks)
{
    db_paged_writer_t *w;
    size_t at;
    db_status_t status;
    w = db->writer;
    if (w->undo_end < UNDO_HEADER) goto invalid;
    at = w->undo_end - UNDO_HEADER;
    memset(old, 0, sizeof(*old));
    status = undo_get(db, io, at, old, UNDO_HEADER);
    if (status != DB_OK) return status;
    if (old->table_no >= ds_vec_size(&w->undo_tables) || !old->count || !old->records ||
        old->records > w->records || old->block_count > at / sizeof(paged_block_t)) goto invalid;
    old->table = ((undo_table_t *)ds_vec_at(&w->undo_tables, old->table_no))->table;
    at -= old->block_count * sizeof(paged_block_t);
    *blocks = at;
    if (old->kind != ST_INSERT) {
        if (old->count > at / sizeof(paged_slot_t)) goto invalid;
        at -= old->count * sizeof(paged_slot_t);
    }
    if (old->previous > at || at - old->previous >= UNDO_PAYLOAD) goto invalid;
    *slots = at;
    return DB_OK;
invalid:
    return db_fail(db, DB_CORRUPT, 0, "invalid private undo record");
}


static int same_version(const live_version_t *a, const live_version_t *b)
{
    return a->key == b->key && a->page == b->page && a->offset == b->offset && a->id == b->id &&
           a->edited == b->edited;
}

static db_status_t restore_metadata(db_t *db, paged_undo_t *old, undo_io_t *io,
                                    size_t slot_offset, size_t block_offset)
{
    db_disk_table_t *d;
    live_overlay_t *tail;
    live_version_t x;
    db_status_t status;
    unsigned long pos;
    size_t i, j, n, run;
    paged_slot_t *slot, *slots, buffer[UNDO_PER_PAGE];
    paged_block_t *b, block;
    int pass, imaged;
    d = old->table->disk;
    tail = d->tail;
    if (!old->had_tail) {
        release_overlay(db, d);
        tail = NULL;
    }
    /* Undo cannot fail halfway quietly: a tail it could not restore
     * refuses every later use (db_tail_fail). The versions first, then
     * the keys they owned; a spilled record a page of before-images at
     * a time, level 0 moving to pages as it grows. */
    imaged = old->kind != ST_INSERT;
    run = io && imaged ? UNDO_PER_PAGE : old->count;
    for (pass = 0; pass < 2 && tail; pass++) {
        if (pass == 1 && (!imaged || old->table->primary == DB_NONE)) break;
        for (i = 0; i < old->count; i += run) {
            n = old->count - i < run ? old->count - i : run;
            slots = old->changes ? old->changes + i : NULL;
            if (io && imaged) {
                status = undo_get(db, io, slot_offset + i * sizeof(*slots), buffer, n * sizeof(*slots));
                if (status != DB_OK) return status;
                slots = buffer;
            }
            for (j = 0; j < n; j++) {
                slot = slots ? slots + j : NULL;
                pos = slot ? slot->pos : old->slots + i + j;
                if (pass == 1) {
                    unsigned long owner;
                    if (!slot->present || slot->version.page == (live_u32_t)U32_MAX_VALUE) continue;
                    /* Still its key's owner (a slot the statement did not reach). */
                    if (db_tail_owner(tail->rows, slot->version.key, &owner) == DB_ROW && owner == slot->pos)
                        continue;
                    status = db_tail_own(tail->rows, slot->version.key, slot->pos);
                    if (status != DB_OK) { db_tail_fail(tail->rows, status); return status; }
                    continue;
                }
                status = db_tail_find(tail->rows, pos, &x);
                if (status == DB_DONE) continue;
                /* A slot that still has its version (one the failed statement
                 * did not reach) needs nothing: no entry added, which memory
                 * could refuse when a statement ran out of it. */
                if (status == DB_ROW && slot && slot->present && same_version(&x, &slot->version)) continue;
                if (status == DB_ROW) {
                    status = DB_OK;
                    if (old->table->primary != DB_NONE && x.page != (live_u32_t)U32_MAX_VALUE)
                        status = db_tail_disown(tail->rows, x.key, pos);
                    if (status == DB_OK)
                        status = slot && slot->present ? db_tail_set(tail->rows, pos, &slot->version, &x) :
                                                         db_tail_remove(tail->rows, pos, &x);
                }
                if (status != DB_OK) { db_tail_fail(tail->rows, status); return status; }
            }
            flush_before_settle(db, tail->rows);
            status = db_tail_settle(tail->rows, (unsigned long)db->settings[DB_SETTING_PAGED_TAIL_ROWS]);
            if (status != DB_OK) { db_tail_fail(tail->rows, status); return status; }
        }
    }
    n = io ? old->block_count : ds_vec_size(&old->blocks);
    for (i = 0; i < n; i++) {
        if (io) {
            status = undo_get(db, io, block_offset + i * sizeof(block), &block, sizeof(block));
            if (status != DB_OK) return status;
            b = &block;
        } else b = (paged_block_t *)ds_vec_at(&old->blocks, i);
        if (!b->base) *(disk_range_t *)ds_vec_at(&d->ranges, b->part) = b->range;
        else if (tail && b->present) (void)ds_rh_map_put(&tail->blocks, &b->part, &b->range);
        else if (tail) (void)ds_rh_map_remove(&tail->blocks, &b->part, NULL);
    }
    (void)ds_vec_resize(&d->ranges, old->ranges, NULL);
    d->slots = old->slots;
    d->estimate = old->estimate;
    old->table->last_id = old->last_id;
    old->table->holes = old->holes;
    old->table->write_serial++;
    return DB_OK;
}

size_t db_paged_pending(const db_t *db)
{
    return db->writer->records;
}

/* A failed read during rollback means the connection's view is no
 * longer trustworthy. Fail even previously prepared statements until
 * close. No private bytes may become a committed segment. */
db_status_t db_paged_undo_check(db_t *db)
{
    if (db->writer->undo_error == DB_OK) return DB_OK;
    return db_fail(db, db->writer->undo_error, 0, "private undo failed, reopen the database");
}

static db_status_t paged_undo(db_t *db, size_t count);

/* An undo, a failed statement's included, may take the reserve a
 * ROLLBACK does: a statement that ran out of memory still comes undone. */
db_status_t db_paged_undo(db_t *db, size_t count)
{
    db_status_t status;
    db->memory_reserve++;
    status = paged_undo(db, count);
    db->memory_reserve--;
    return status;
}

static db_status_t paged_undo(db_t *db, size_t count)
{
    db_paged_writer_t *w;
    paged_undo_t old;
    db_status_t status;
    undo_io_t io;
    size_t slots, blocks;
    w = db->writer;
    if (w->undo_error != DB_OK) return db_paged_undo_check(db);
    io.number = DB_NONE;
    slots = blocks = 0;
    while (w->records > count) {
        if (ds_vec_size(&w->undo)) {
            ds_vec_pop(&w->undo, &old);
            w->undo_memory -= undo_size(&old);
            status = restore_metadata(db, &old, NULL, 0, 0);
            free_metadata(db, &old);
        } else {
            status = undo_header(db, &io, &old, &slots, &blocks);
            if (status == DB_OK) status = restore_metadata(db, &old, &io, slots, blocks);
            if (status == DB_OK) {
                undo_account(w, &old, 1);
                w->undo_end = old.previous;
                w->undo_pages = old.previous ? 1 + (old.previous - 1) / UNDO_PAYLOAD : 0;
                if (!w->undo_end) ds_vec_clear(&w->undo_tables);
            }
        }
        if (status != DB_OK) {
            w->undo_error = status;
            return db_paged_undo_check(db);
        }
        w->records -= old.records;
        db->logged_changes = old.logged;
        db_live_index_restore(db, &old.live);
        pending_rewind(db, old.bytes, old.crc);
    }
    return DB_OK;
}

db_status_t db_paged_commit(db_t *db)
{
    db_paged_writer_t *w;
    paged_undo_t *entry;
    undo_table_t *t;
    db_status_t status;
    size_t i, n;
    unsigned long changed;
    w = db->writer;
    if (w->undo_error != DB_OK) return db_paged_undo_check(db);
    n = db_paged_pending(db);
    if (!n) return DB_OK;
    status = db_live_append(db, NULL, 0); /* Stream the private segment in bounded blocks. */
    if (status != DB_OK) return status;
    /* No allocation or fallible index work after the WAL commit. */
    w->stats.commits++;
    w->stats.records += n;
    db_live_index_segment(db);
    changed = 0;
    for (i = 0; i < ds_vec_size(&w->undo_tables); i++) {
        t = (undo_table_t *)ds_vec_at(&w->undo_tables, i);
        changed += t->changed;
        w->stats.inserts += t->inserted;
        w->stats.updates += t->updated;
        w->stats.deletes += t->deleted;
        t->table->stat_inserted += t->inserted;
        t->table->stat_updated += t->updated;
        t->table->stat_deleted += t->deleted;
    }
    ds_vec_clear(&w->undo_tables);
    for (i = 0; i < ds_vec_size(&w->undo); i++) {
        entry = (paged_undo_t *)ds_vec_at(&w->undo, i);
        changed += entry->count;
        if (entry->kind == ST_INSERT) {
            w->stats.inserts += entry->count;
            entry->table->stat_inserted += entry->count;
        } else if (entry->kind == ST_UPDATE) {
            w->stats.updates += entry->rows;
            entry->table->stat_updated += entry->rows;
        } else {
            w->stats.deletes += entry->count;
            entry->table->stat_deleted += entry->count;
        }
        free_metadata(db, entry);
    }
    ds_vec_clear(&w->undo);
    w->records = 0;
    w->undo_memory = w->undo_end = 0;
    w->undo_pages = 0;
    pending_rewind(db, 0, 0);
    /* The tails' changes into a durable run once they pass paged_run_rows
     * (paged_runs); failing, they stay in the tails: the commit stands. */
    if (db->settings[DB_SETTING_PAGED_RUNS]) {
        db_error_t saved;
        saved = db->error;
        if (db_paged_runs_flush(db, 0, changed) != DB_OK && db->paged) db->paged->run_failures++;
        db->error = saved;
    }
    return DB_OK;
}

static db_status_t replay_pending(db_t *db, db_kind_t kind, size_t offset)
{
    snapshot_stream_t s;
    disk_location_t loc;
    ds_status_t rc;
    size_t end;
    memset(&s, 0, sizeof(s));
    s.db = db; s.magic = "DSDL";
    rc = ds_pager_init(&s.pager, db->read_store, 2, NULL, &db->context);
    if (rc != DS_OK) return db_store_error(db, rc);
    offset += db->writer->prefix;
    loc.page = db->writer->first + offset / PAYLOAD_BYTES;
    loc.offset = offset % PAYLOAD_BYTES;
    seek_location(&s, loc);
    if (s.status == DB_OK) {
        if (kind == ST_INSERT) read_insert(&s);
        else read_edits(&s, kind);
    }
    end = db->writer->prefix + pending_size(db->writer);
    if (s.status == DB_OK && (s.number - db->writer->first) * PAYLOAD_BYTES + s.position != end)
        corrupt(&s);
    finish_page(&s, 0);
    ds_pager_discard(&s.pager);
    return s.status;
}

/* The WAL still contains every statement. Consecutive appends to one
 * table can be undone from a single high-water mark, and repeated
 * changes to one slot need just its first before-image. Never merge
 * across an active savepoint or before the new statement succeeds. */
static int compare_blocks(const void *a, const void *b)
{
    const paged_block_t *x, *y;
    x = (const paged_block_t *)a;
    y = (const paged_block_t *)b;
    if (x->base != y->base) return x->base < y->base ? -1 : 1;
    return x->part < y->part ? -1 : x->part > y->part;
}

/* Two updates or deletes of one table as one record: each slot and block
 * keeps the earlier record's before-image, which is the state before
 * both, and the earlier record's counters and positions stand. 0 if it
 * cannot allocate the combined record, leaving them separate. */
static int merge_undo(db_t *db, paged_undo_t *prior, paged_undo_t *last)
{
    paged_slot_t *slots;
    paged_block_t *a, *b;
    ds_vec_t blocks;
    size_t i, j, n, na, nb;
    if (!prior->changes || !last->changes) return 0;
    slots = (paged_slot_t *)db_calloc(db, prior->count + last->count, sizeof(*slots));
    if (!slots) return 0;
    for (i = j = n = 0; i < prior->count || j < last->count; n++) {
        if (j == last->count || (i < prior->count && prior->changes[i].pos <= last->changes[j].pos)) {
            if (j < last->count && prior->changes[i].pos == last->changes[j].pos) j++;
            slots[n] = prior->changes[i++];
        } else slots[n] = last->changes[j++];
    }
    na = ds_vec_size(&prior->blocks);
    nb = ds_vec_size(&last->blocks);
    ds_vec_init(&blocks, sizeof(paged_block_t), &db->context);
    if (ds_vec_reserve(&blocks, na + nb) != DS_OK) {
        db_free(db, slots);
        return 0;
    }
    if (na > 1) qsort(ds_vec_data(&prior->blocks), na, sizeof(paged_block_t), compare_blocks);
    if (nb > 1) qsort(ds_vec_data(&last->blocks), nb, sizeof(paged_block_t), compare_blocks);
    for (i = j = 0; i < na || j < nb;) {
        a = i < na ? (paged_block_t *)ds_vec_at(&prior->blocks, i) : NULL;
        b = j < nb ? (paged_block_t *)ds_vec_at(&last->blocks, j) : NULL;
        if (a && (!b || compare_blocks(a, b) <= 0)) {
            if (b && !compare_blocks(a, b)) j++;
            (void)ds_vec_push(&blocks, a);
            i++;
        } else {
            (void)ds_vec_push(&blocks, b);
            j++;
        }
    }
    prior->capacity = prior->count + last->count;
    db_free(db, prior->changes);
    prior->changes = slots;
    prior->count = n;
    ds_vec_destroy(&prior->blocks);
    prior->blocks = blocks;
    return 1;
}

/* Merge the last undo record into the one before it while they are of
 * one table and kind, no savepoint and not floor (a statement still
 * running, which must stay apart) falls between them, and the earlier is
 * not much larger: many small statements then keep a few records, not
 * one each, and each before-image is copied a few times at most. */
static void coalesce_undo(db_t *db, size_t floor)
{
    db_paged_writer_t *w;
    db_savepoint_t *mark;
    paged_undo_t *prior, *last;
    size_t n, k, boundary, bytes;
    w = db->writer;
    for (n = ds_vec_size(&w->undo); n >= 2; n--) {
        prior = (paged_undo_t *)ds_vec_at(&w->undo, n-2);
        last = (paged_undo_t *)ds_vec_back(&w->undo);
        boundary = w->records - last->records;
        if (boundary == floor) return;
        for (k = ds_vec_size(&db->savepoints); k > 0; k--) {
            mark = (db_savepoint_t *)ds_vec_at(&db->savepoints, k-1);
            if (mark->change_count < boundary) break;
            if (mark->change_count == boundary) return;
        }
        if (prior->kind != last->kind || prior->table != last->table) return;
        bytes = undo_size(prior) + undo_size(last);
        if (last->kind == ST_INSERT) prior->count += last->count;
        else if (last->kind == ST_UPDATE && last->count == 1 && prior->count == 1 && last->changes &&
                 prior->changes && last->changes->pos == prior->changes->pos) {}
        else if (prior->count > 4 * last->count + 64 || !merge_undo(db, prior, last)) return;
        w->undo_memory = w->undo_memory - bytes + undo_size(prior);
        prior->rows += last->rows;
        prior->records += last->records;
        free_metadata(db, last);
        ds_vec_pop(&w->undo, NULL);
    }
}

/* A BIGINT key written paged must fit the store's 32 bits. */
static db_status_t paged_key(db_t *db, const db_table_t *table, const db_value_t *row)
{
    if (key_fits(table, row)) return DB_OK;
    return db_fail_state(db, "22003", DB_RANGE, 0,
                         "a BIGINT key outside the paged store's 32-bit keys: write it with a resident writer");
}

static db_status_t stage_rows(db_stmt_t *stmt, ds_vec_t *items, db_kind_t kind, int complete)
{
    db_t *db;
    db_paged_writer_t *w;
    db_table_t *table;
    snapshot_stream_t s;
    paged_undo_t old;
    db_edit_t *edit;
    db_status_t status;
    size_t i, n, count, offset;
    db = stmt->db;
    w = db->writer;
    table = stmt->table;
    count = ds_vec_size(items);
    if (!count) return DB_OK;
    for (i = 0; i < count && kind != ST_DELETE; i++) {
        status = paged_key(db, table, kind == ST_INSERT ? *(db_value_t **)ds_vec_at(items, i) :
                                                          ((db_edit_t *)ds_vec_at(items, i))->after);
        if (status != DB_OK) return status;
    }
    n = db_paged_pending(db);
    if (n >= U32_MAX_VALUE) return db_fail(db, DB_LIMIT, 0, "too many transaction records");
    if (!n) {
        status = staged_start(db);
        if (status != DB_OK) return status;
    }
    memset(&old, 0, sizeof(old));
    old.table = table;
    old.kind = kind;
    old.count = count;
    old.rows = count;
    old.records = 1;
    ds_vec_init(&old.blocks, sizeof(paged_block_t), &db->context);
    old.last_id = table->last_id;
    old.holes = table->holes;
    old.logged = db->logged_changes;
    old.bytes = pending_size(w);
    old.crc = partial_crc(w);
    db_live_index_stats(db, &old.live);
    memset(&s, 0, sizeof(s));
    s.db = db; s.private_output = 1;
    if (!n) write_u32(&s, 1);
    write_byte(&s, kind == ST_INSERT ? 2 : kind == ST_UPDATE ? 3 : 4);
    offset = pending_size(w);
    write_name(&s, table->name);
    if (kind == ST_INSERT) write_u32(&s, table->disk->slots);
    write_u32(&s, count);
    for (i = 0; i < count && s.status == DB_OK; i++) {
        if (kind == ST_INSERT) write_row(&s, table, *(db_value_t **)ds_vec_at(items, i));
        else {
            edit = (db_edit_t *)ds_vec_at(items, i);
            write_u32(&s, edit->position);
            if (kind == ST_UPDATE) write_row(&s, table, edit->after);
        }
    }
    status = s.status;
    if (status == DB_OK) status = spill_flush(db);
    if (status == DB_OK && staged_count(w) > U32_MAX_VALUE)
        status = db_fail(db, DB_LIMIT, 0, "transaction exceeds page address space");
    if (status == DB_OK) status = save_metadata(db, &old, items);
    if (status == DB_OK && ds_vec_push(&w->undo, &old) != DS_OK) status = db_alloc_error(db);
    if (status == DB_OK) {
        w->undo_memory += undo_size(&old);
        /* Allow for vector growth and a merge allocating its replacement
         * before the previous two records can be freed. */
        if ((db->transaction || !complete) && w->undo_memory > db->config.memory_limit / 32) {
            status = undo_archive(db);
            if (status != DB_OK) {
                ds_vec_pop(&w->undo, NULL);
                w->undo_memory -= undo_size(&old);
                if (!w->undo_end) ds_vec_clear(&w->undo_tables);
            }
        }
    }
    if (status != DB_OK) {
        pending_rewind(db, old.bytes, old.crc);
        free_metadata(db, &old);
        return status;
    }
    w->records++;
    status = replay_pending(db, kind, offset);
    if (status == DB_OK && complete && !db->transaction) status = db_finish_transaction(db);
    if (status != DB_OK) { db_paged_undo(db, n); return status; }
    if (complete) {
        if (db->transaction) coalesce_undo(db, 0);
        stmt->changes = count;
    }
    return DB_OK;
}

/* Each final value must have at most one owner in the statement.
 * Once that is true, values already held by these same slots are safe:
 * they can stay in place or move between them, including whole cycles.
 * New values still require positive validation against authoritative rows. */
typedef struct paged_unique_set {
    db_unique_t *key;
    db_map_t values;
} paged_unique_set_t;

/* A UNIQUE key's values in a row, gathered into key: 0 when the row is
 * exempt (one of them NULL, NULLs distinct). */
static int paged_unique_key(const db_unique_t *u, const db_value_t *row, db_value_t *key)
{
    size_t i;
    int null;
    null = 0;
    for (i = 0; i < u->count; i++) {
        key[i] = row[u->columns[i]];
        if (key[i].type == DB_NULL) null = 1;
    }
    return !null || u->nulls_not_distinct;
}

static int paged_key_changed(const db_unique_t *u, db_edit_t *edits, size_t n)
{
    size_t i, k;
    const db_value_t *a, *b;
    for (i = 0; i < n; i++)
        for (k = 0; k < u->count; k++) {
            a = edits[i].before + u->columns[k];
            b = edits[i].after + u->columns[k];
            if (a->type != b->type || (a->type != DB_NULL && db_compare_values(a, b))) return 1;
        }
    return 0;
}

static db_status_t paged_new_values(db_stmt_t *s, paged_unique_set_t *set, ds_vec_t *items,
                                    db_edit_t *edits)
{
    const db_value_t *row;
    db_value_t key[DB_MAX_COLUMNS];
    db_unique_t *u;
    size_t i, n;
    ds_status_t rc;
    u = set->key;
    n = ds_vec_size(items);
    for (i = 0; i < n; i++) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        row = edits ? edits[i].after : *(db_value_t **)ds_vec_at(items, i);
        if (!paged_unique_key(u, row, key)) continue;
        rc = db_map_insert(&set->values, key, NULL);
        if (rc == DS_EXISTS) return db_unique_violation(s->db, s->table, u, row);
        if (rc != DS_OK) return db_store_error(s->db, rc);
    }
    if (edits) for (i = 0; i < n; i++) {
        if (DB_INTERRUPTED(s->db)) return DB_CANCELLED;
        if (!paged_unique_key(u, edits[i].before, key)) continue;
        if (!db_map_contains(&set->values, key)) continue;
        rc = db_map_remove(&set->values, key, NULL);
        if (rc != DS_OK) return db_store_error(s->db, rc);
    }
    return DB_OK;
}

static int compare_posting_pairs(const void *lhs, const void *rhs)
{
    unsigned long a, b;
    a = ((const unsigned long *)lhs)[0];
    b = ((const unsigned long *)rhs)[0];
    return (a > b) - (a < b);
}

/* Whether an UPDATE edits the slot: its edits follow physical order. */
static int paged_edited(const db_edit_t *edits, size_t n, unsigned long slot)
{
    size_t low, high, mid;
    low = 0;
    high = n;
    while (low < high) {
        mid = low + (high - low) / 2;
        if ((unsigned long)edits[mid].position < slot) low = mid + 1;
        else high = mid;
    }
    return low < n && (unsigned long)edits[low].position == slot;
}

/* One set through its first column's postings (paged_unique_probes),
 * when the base has them and a cursor fits the budget: the latest
 * versions of the rows whose posting codes are the first values' (the
 * base's postings merged with the changed slots, pending writes among
 * them), each key compared exactly. *probed 0: the caller scans instead.
 * A NULL first value (NULLS NOT DISTINCT) has no posting: scan. */
static db_status_t paged_unique_probe(db_stmt_t *s, paged_unique_set_t *set, db_edit_t *edits, size_t n,
                                      int *probed)
{
    db_stmt_t reader;
    db_unique_t *u;
    const db_value_t *row, *value;
    db_value_t tuple[DB_MAX_COLUMNS];
    const void *key;
    void *payload;
    unsigned long *pairs;
    size_t cursor, count, k, column;
    db_status_t status, saved;
    long code;
    int exact, kind;
    *probed = 0;
    u = set->key;
    column = u->columns[0];
    kind = secondary_kind(s->table, column);
    count = db_map_size(&set->values);
    if (kind == POSTING_NONE || !count || !s->db->settings[DB_SETTING_PAGED_UNIQUE_PROBES]) return DB_OK;
    saved = s->db->allocation_error;
    pairs = (unsigned long *)db_alloc(s->db, count * 2 * sizeof(unsigned long));
    if (!pairs) {
        s->db->allocation_error = saved;
        return DB_OK;
    }
    cursor = k = 0;
    while (db_map_next(&set->values, &cursor, &key, &payload)) {
        value = (const db_value_t *)key;
        if (value->type == DB_NULL || posting_code(kind, value, 0, &code, &exact) != 1) {
            db_free(s->db, pairs);
            return DB_OK;
        }
        pairs[2 * k] = pairs[2 * k + 1] = code_key(code);
        k++;
    }
    qsort(pairs, k, 2 * sizeof(unsigned long), compare_posting_pairs);
    for (cursor = 0, count = 0; cursor < k; cursor++)
        if (!count || pairs[2 * cursor] != pairs[2 * count - 2]) {
            pairs[2 * count] = pairs[2 * count + 1] = pairs[2 * cursor];
            count++;
        }
    table_scan(&reader, s->db, s->table);
    reader.page_own = 1;
    for (k = 0; k < u->count; k++) reader.page_columns[u->columns[k]] = 1;
    reader.page_secondary_column = column;
    status = db_disk_seek_secondary_intervals(&reader, pairs, count);
    db_free(s->db, pairs);
    if (status != DB_OK || !reader.disk_scan) {
        db_disk_close(&reader);
        return status;
    }
    *probed = 1;
    while ((status = db_disk_next(&reader, &row)) == DB_ROW) {
        if (edits && paged_edited(edits, n, reader.disk_scan->slot - 1)) continue;
        if (paged_unique_key(u, row, tuple) && db_map_contains(&set->values, tuple)) {
            status = db_unique_violation(s->db, s->table, u, row);
            break;
        }
    }
    db_disk_close(&reader);
    db_add_page_stats(&s->page_stats, &reader.page_stats);
    return status == DB_DONE ? DB_OK : status;
}

/* Probe the other proposed sets in a single forward pass. Check the
 * latest versions, including pending writes. UPDATE edits follow
 * physical order. */
static db_status_t paged_unique_scan(db_stmt_t *s, paged_unique_set_t **sets, size_t count,
                                     db_edit_t *edits, size_t n)
{
    db_stmt_t reader;
    db_unique_t *u;
    const db_value_t *row;
    db_value_t key[DB_MAX_COLUMNS];
    db_status_t status;
    size_t i, j, k;
    table_scan(&reader, s->db, s->table);
    reader.page_own = 1;
    for (j = 0; j < count; j++)
        for (k = 0; k < sets[j]->key->count; k++) reader.page_columns[sets[j]->key->columns[k]] = 1;
    i = 0;
    while ((status = db_disk_next(&reader, &row)) == DB_ROW) {
        if (edits && i < n && edits[i].position == reader.disk_scan->slot - 1) { i++; continue; }
        for (j = 0; j < count; j++) {
            u = sets[j]->key;
            if (!paged_unique_key(u, row, key)) continue;
            if (db_map_contains(&sets[j]->values, key)) {
                status = db_unique_violation(s->db, s->table, u, row);
                break;
            }
        }
        if (status != DB_ROW) break;
    }
    db_disk_close(&reader);
    db_add_page_stats(&s->page_stats, &reader.page_stats);
    if (status != DB_DONE) return status;
    if (edits && i != n) return db_fail(s->db, DB_STATE, 0, "missing paged update slot");
    return DB_OK;
}

static db_status_t paged_unique_group(db_stmt_t *s, ds_vec_t *items, size_t first, size_t end)
{
    paged_unique_set_t sets[DB_MAX_UNIQUES];
    db_unique_t *u;
    db_edit_t *edits;
    db_status_t status;
    size_t i, count, n;
    edits = s->kind == ST_UPDATE ? (db_edit_t *)ds_vec_data(items) : NULL;
    n = ds_vec_size(items);
    count = 0;
    status = DB_OK;
    for (i = first; i < end; i++) {
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        u = *(db_unique_t **)ds_vec_at(&s->table->uniques, i);
        if (edits && !paged_key_changed(u, edits, n)) continue;
        status = db_tuple_map_db(s->db, &sets[count].values, &u->count, 0, DB_MAP_ROLE_OTHER);
        if (status != DB_OK) break;
        sets[count].key = u;
        status = paged_new_values(s, sets + count, items, edits);
        if (db_map_size(&sets[count].values)) count++;
        else db_map_destroy(&sets[count].values);
        if (status != DB_OK) break;
    }
    if (status == DB_OK && count) {
        /* Sets with postings read only the rows with their codes; the
         * others share one scan. */
        paged_unique_set_t *scanned[DB_MAX_UNIQUES];
        size_t left;
        int probed;
        left = 0;
        for (i = 0; i < count && status == DB_OK; i++) {
            status = paged_unique_probe(s, sets + i, edits, n, &probed);
            if (!probed) scanned[left++] = sets + i;
        }
        if (status == DB_OK && left) status = paged_unique_scan(s, scanned, left, edits, n);
    }
    while (count) db_map_destroy(&sets[--count].values);
    return status;
}

db_status_t db_paged_check_uniques(db_stmt_t *s, ds_vec_t *items)
{
    db_status_t status;
    size_t first, count, width, end;
    if (!ds_vec_size(items)) return DB_OK;
    count = ds_vec_size(&s->table->uniques);
    width = count > DB_MAX_UNIQUES ? DB_MAX_UNIQUES : count;
    first = 0;
    while (first < count) {
        end = width < count - first ? first + width : count;
        status = paged_unique_group(s, items, first, end);
        /* Combining checks is optional. Before any staging, retry a
         * smaller group on budget pressure down to one key at a time. */
        if (status == DB_LIMIT && s->db->allocation_error == DB_LIMIT && end - first > 1) {
            db_clear_error(s->db);
            width = (end - first) / 2;
            continue;
        }
        if (status != DB_OK) return status;
        first = end;
    }
    return DB_OK;
}

db_status_t db_paged_insert(db_stmt_t *s, ds_vec_t *pending)
{
    return stage_rows(s, pending, ST_INSERT, 1);
}

db_status_t db_paged_insert_part(db_stmt_t *s, ds_vec_t *pending)
{
    return stage_rows(s, pending, ST_INSERT, 0);
}

db_status_t db_paged_conflict(db_stmt_t *s, const db_value_t *row, int *found)
{
    db_status_t status;
    unsigned long v[6];
    *found = 0;
    status = paged_key(s->db, s->table, row);
    if (status != DB_OK) return status;
    db_isnap_probe(s->table->disk->index, 1);
    status = find_indexed_row(s->db, s->table, 1, indexed_key(s->table, row), 1, v);
    *found = status == DB_OK;
    return status == DB_DONE ? DB_OK : status;
}

/* Validate all final owners as a set. A key held by another affected
 * slot is available for a swap, a key outside the set is not. */
static db_status_t check_new_keys(db_stmt_t *s, db_change_t *change)
{
    ds_rh_map_t keys;
    db_edit_t *edits;
    size_t i, n, lo, hi, mid;
    unsigned long code, v[6];
    db_status_t status;
    ds_status_t rc;
    n = ds_vec_size(&change->items);
    edits = (db_edit_t *)ds_vec_data(&change->items);
    status = overlay_map(s->db, &keys, sizeof(unsigned long));
    if (status != DB_OK) return status;
    for (i = 0; i < n; i++) {
        status = paged_key(s->db, s->table, edits[i].after);
        if (status != DB_OK) break;
        code = indexed_key(s->table, edits[i].after);
        rc = ds_rh_map_insert(&keys, &code, &code);
        if (rc != DS_OK) {
            status = rc == DS_EXISTS ? db_primary_violation(s->db, s->table, &edits[i].after[s->table->primary]) :
                     db_store_error(s->db, rc);
            break;
        }
        db_isnap_probe(s->table->disk->index, 1);
        status = find_indexed_row(s->db, s->table, 1, code, 1, v);
        if (status == DB_DONE) { status = DB_OK; continue; }
        if (status != DB_OK) break;
        lo = 0; hi = n;
        while (lo < hi) {
            mid = lo + (hi - lo) / 2;
            if (edits[mid].position < v[3]) lo = mid + 1; else hi = mid;
        }
        if (lo == n || edits[lo].position != v[3]) {
            status = db_primary_violation(s->db, s->table, &edits[i].after[s->table->primary]);
            break;
        }
    }
    ds_rh_map_destroy(&keys);
    return status;
}

/* Unassigned strings are shared by the two images. Release changed
 * cells first, then the originals that came from the paged cursor. */
static void paged_free_edits(db_stmt_t *s, ds_vec_t *items)
{
    db_edit_t *edit;
    size_t i, c, width;
    width = ds_vec_size(&s->table->columns);
    for (i = 0; i < ds_vec_size(items); i++) {
        edit = (db_edit_t *)ds_vec_at(items, i);
        if (edit->after) {
            for (c = 0; c < width; c++)
                if (!db_is_string(edit->after[c].type) ||
                    edit->after[c].u.basic.text.data != edit->before[c].u.basic.text.data)
                    db_value_release(s->db, edit->after + c);
            db_free(s->db, edit->after);
        }
        db_row_destroy(s->db, edit->before, width);
    }
    ds_vec_clear(items);
}

/* Whether an UPDATE or DELETE may stage its rows a batch at a time
 * (paged_statement_rows): a DELETE, or an UPDATE that assigns no key,
 * no UNIQUE column and no column a generated one follows, so a batch's
 * checks are the statement's; without RETURNING, whose rows keep the
 * scan's order. */
static int paged_batchable(const db_stmt_t *s, const db_change_t *change)
{
    const db_table_t *t;
    const db_unique_t *u;
    size_t i, k;
    int any;
    t = s->table;
    if (!s->db->settings[DB_SETTING_PAGED_STATEMENT_ROWS] || s->returning) return 0;
    if (s->kind == ST_DELETE) return 1;
    if (s->kind != ST_UPDATE || ds_vec_size(&t->generated)) return 0;
    for (i = 0, any = 0; i < sizeof(change->assigned); i++) any |= change->assigned[i];
    if (!any) return 0;
#define ASSIGNED(c) (change->assigned[(c) / 8] & (1 << ((c) % 8)))
    if (t->primary != DB_NONE && ASSIGNED(t->primary)) return 0;
    for (i = 0; i < ds_vec_size(&t->uniques); i++) {
        u = *(const db_unique_t **)ds_vec_at((ds_vec_t *)&t->uniques, i);
        for (k = 0; k < u->count; k++)
            if (ASSIGNED(u->columns[k])) return 0;
    }
#undef ASSIGNED
    return 1;
}

static int compare_slot_values(const void *a, const void *b)
{
    unsigned long x, y;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return (x > y) - (x < y);
}

/* The scan's range holding a physical slot. */
static size_t paged_slot_range(db_disk_table_t *disk, unsigned long slot)
{
    size_t k;
    if (slot < disk->base_slots) return (size_t)(slot / DISK_RANGE_ROWS);
    k = range_for_slot(disk, slot);
    return k == DB_NONE ? disk_ranges(disk) : base_ranges(disk) + k;
}

/* The rows of count sorted slots read again, as edits: the ranges that
 * hold them scanned, each of their rows taken (an UPDATE's new image
 * computed). The statement has not changed them yet. */
static db_status_t paged_reread(db_stmt_t *s, const unsigned long *slots, size_t count, db_change_t *change)
{
    db_stmt_t reader;
    const db_value_t *row;
    db_disk_table_t *disk;
    db_edit_t *edit;
    db_status_t status;
    unsigned long slot;
    size_t k, last;
    disk = s->table->disk;
    table_scan(&reader, s->db, s->table);
    reader.page_own = 1;
    memset(reader.page_columns, 1, ds_vec_size(&s->table->columns));
    reader.scan_first = paged_slot_range(disk, slots[0]);
    last = paged_slot_range(disk, slots[count - 1]);
    if (reader.scan_first > disk_ranges(disk) || last >= disk_ranges(disk))
        return db_fail(s->db, DB_STATE, 0, "missing paged update slot");
    reader.scan_end = last + 1;
    k = 0;
    status = DB_OK;
    if (!disk_scan_start(&reader)) status = db_alloc_error(s->db);
    else {
        reader.disk_scan->wanted = slots;
        reader.disk_scan->wanted_count = count;
    }
    while (status == DB_OK && k < count && (status = db_disk_next(&reader, &row)) == DB_ROW) {
        slot = reader.disk_scan->slot - 1;
        if (slots[k] < slot) break;
        if (slots[k] != slot) continue;
        k++;
        edit = (db_edit_t *)ds_vec_emplace(&change->items);
        if (!edit) { status = db_alloc_error(s->db); break; }
        edit->position = slot;
        edit->before = reader.disk_scan->row;
        edit->after = NULL;
        reader.disk_scan->row = NULL;
        if (s->kind == ST_UPDATE) {
            s->left_id = reader.left_id;
            status = db_updated_row(s, edit, change->assigned);
            if (status != DB_OK) break;
        }
        status = DB_OK;
    }
    db_disk_close(&reader);
    db_add_page_stats(&s->page_stats, &reader.page_stats);
    if (status == DB_DONE || status == DB_ROW) status = DB_OK;
    if (status == DB_OK && k != count) return db_fail(s->db, DB_STATE, 0, "missing paged update slot");
    return status;
}

/* A DELETE stages slots, not rows. */
static db_status_t paged_slot_edits(db_stmt_t *s, const unsigned long *slots, size_t count, db_change_t *change)
{
    db_edit_t *edit;
    size_t k;
    if (ds_vec_reserve(&change->items, count) != DS_OK) return db_alloc_error(s->db);
    for (k = 0; k < count; k++) {
        edit = (db_edit_t *)ds_vec_emplace(&change->items);
        edit->position = slots[k];
        edit->before = edit->after = NULL;
    }
    return DB_OK;
}

/* Past paged_statement_rows rows, a batchable UPDATE or DELETE keeps only
 * their slots: it stages the rows it holds, then reads the others again
 * a batch at a time (a DELETE needs only the slots), staging each, so the
 * statement's rows need not fit in memory at once. Its batches are
 * undone together if one fails. */
static db_status_t paged_mutate_batched(db_stmt_t *s, db_change_t *change, ds_vec_t *slots, size_t mark)
{
    db_status_t status;
    size_t at, n, batch, staged, count;
    unsigned long *list;
    batch = (size_t)s->db->settings[DB_SETTING_PAGED_STATEMENT_ROWS];
    staged = ds_vec_size(&change->items);
    status = s->kind == ST_UPDATE ? db_paged_check_uniques(s, &change->items) : DB_OK;
    if (status == DB_OK) status = stage_rows(s, &change->items, s->kind, 0);
    paged_free_edits(s, &change->items);
    list = (unsigned long *)ds_vec_data(slots);
    n = ds_vec_size(slots);
    if (status == DB_OK && n > 1) qsort(list, n, sizeof(*list), compare_slot_values);
    for (at = 0; status == DB_OK && at < n; at += batch) {
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        count = n - at < batch ? n - at : batch;
        status = s->kind == ST_DELETE ? paged_slot_edits(s, list + at, count, change) :
                 paged_reread(s, list + at, count, change);
        if (status == DB_OK && s->kind == ST_UPDATE) status = db_paged_check_uniques(s, &change->items);
        if (status == DB_OK) {
            staged += ds_vec_size(&change->items);
            status = stage_rows(s, &change->items, s->kind, 0);
        }
        paged_free_edits(s, &change->items);
    }
    if (status == DB_OK && !s->db->transaction) status = db_finish_transaction(s->db);
    if (status != DB_OK) {
        db_paged_undo(s->db, mark);
        return status;
    }
    s->changes = staged;
    return DB_OK;
}

db_status_t db_paged_mutate(db_stmt_t *s)
{
    db_change_t change;
    db_edit_t *edit;
    db_status_t status;
    const db_value_t *row;
    size_t width, i, c, batch, mark;
    db_table_t *t;
    ds_vec_t slots;
    unsigned char wanted[DB_MAX_COLUMNS];
    int batchable, slots_only, images;
    t = s->table;
    width = ds_vec_size(&t->columns);
    memset(&change, 0, sizeof(change));
    change.table = t; change.kind = s->kind;
    ds_vec_init(&change.items, sizeof(*edit), &s->db->context);
    ds_vec_init(&slots, sizeof(unsigned long), &s->db->context);
    for (i = 0; i < ds_vec_size(&s->targets); i++) {
        c = ((db_target_t *)ds_vec_at(&s->targets, i))->column;
        change.assigned[c / 8] |= (unsigned char)(1 << (c % 8));
    }
    batchable = paged_batchable(s, &change);
    batch = (size_t)s->db->settings[DB_SETTING_PAGED_STATEMENT_ROWS];
    slots_only = 0;
    mark = db_paged_pending(s->db);
    /* An UPDATE writes whole rows. A DELETE logs slots: without RETURNING
     * it decodes only the columns its WHERE reads and keeps no rows. */
    images = s->kind != ST_DELETE || s->returning;
    memcpy(wanted, s->page_columns, width);
    if (images) memset(s->page_columns, 1, width);
    s->page_own = 1;
    while ((status = db_disk_next(s, &row)) == DB_ROW) {
        if (s->predicate) {
            status = db_test(s, s->predicate, row);
            if (status == DB_DONE) continue;
            if (status != DB_ROW) break;
        }
        if (slots_only) {
            unsigned long slot;
            slot = s->disk_scan->slot - 1;
            if (ds_vec_push(&slots, &slot) != DS_OK) { status = db_alloc_error(s->db); break; }
            continue;
        }
        edit = (db_edit_t *)ds_vec_emplace(&change.items);
        if (!edit) { status = db_alloc_error(s->db); break; }
        edit->position = s->disk_scan->slot - 1;
        edit->before = images ? s->disk_scan->row : NULL;
        edit->after = NULL;
        if (images) s->disk_scan->row = NULL;
        /* An exact cursor is exhausted once it handed over its only row. */
        if (s->kind == ST_UPDATE) {
            status = db_updated_row(s, edit, change.assigned);
            if (status != DB_OK) break;
        }
        if (s->returning) {
            status = db_return_row(s, s->kind == ST_UPDATE ? edit->after : edit->before);
            if (status != DB_OK) break;
        }
        if (s->disk_scan->direct) { status = DB_DONE; break; }
        if (batchable && ds_vec_size(&change.items) >= batch &&
            (s->db->settings[DB_SETTING_PAGED_STATEMENT_BATCHES] == STATEMENT_BATCHES_ALWAYS ||
             s->db->used >= s->db->config.memory_limit / 4)) {
            /* Past the rows it holds, the scan needs the WHERE's columns. */
            slots_only = 1;
            memcpy(s->page_columns, wanted, width);
        }
    }
    db_disk_close(s);
    if (status == DB_DONE) status = DB_OK;
    if (status == DB_OK && slots_only) {
        status = paged_mutate_batched(s, &change, &slots, mark);
        paged_free_edits(s, &change.items);
        ds_vec_destroy(&change.items);
        ds_vec_destroy(&slots);
        return status;
    }
    ds_vec_destroy(&slots);
    c = t->primary;
    if (status == DB_OK && s->kind == ST_UPDATE && c != DB_NONE &&
        ((change.assigned[c / 8] & (1 << (c % 8))) || ds_vec_size(&t->generated)))
        status = check_new_keys(s, &change);
    if (status == DB_OK && s->kind == ST_UPDATE)
        status = db_paged_check_uniques(s, &change.items);
    if (status == DB_OK) status = stage_rows(s, &change.items, s->kind, 1);
    paged_free_edits(s, &change.items);
    ds_vec_destroy(&change.items);
    return status;
}

/* Each probe sees earlier changes of this statement. In particular a
 * duplicate input key can update a row inserted by the previous input.
 * The scan owns the old image and must not cache a partially written
 * private page across a subsequent probe. */
static db_status_t paged_conflict_row(db_stmt_t *s, db_value_t *incoming,
                                      db_change_t *change, ds_vec_t *inserts)
{
    db_status_t status;
    db_disk_scan_t *scan;
    db_edit_t edit;
    db_table_t *t;
    const db_value_t *row;
    unsigned long target[6];
    int found;
    t = s->table;
    status = paged_key(s->db, t, incoming);
    if (status != DB_OK) return status;
    db_isnap_probe(t->disk->index, 1);
    status = find_indexed_row(s->db, t, 1, indexed_key(t, incoming), 1, target);
    if (status == DB_DONE) {
        if (t->last_id == DB_ROW_ID_MAX)
            return db_fail(s->db, DB_LIMIT, 0, "table row ID space exhausted");
        s->left_id = t->last_id + 1;
        if (s->returning) {
            status = db_return_row(s, incoming);
            if (status != DB_OK) return status;
        }
        ds_vec_clear(inserts);
        if (ds_vec_push(inserts, &incoming) != DS_OK) return db_alloc_error(s->db);
        return stage_rows(s, inserts, ST_INSERT, 0);
    }
    if (status != DB_OK) return status;
    scan = (db_disk_scan_t *)db_calloc(s->db, 1, sizeof(*scan));
    if (!scan) return db_alloc_error(s->db);
    scan->stream.db = s->db;
    scan->stream.magic = "DSDL";
    memcpy(scan->target, target, sizeof(target));
    s->disk_scan = scan;
    status = read_indexed_point(s, scan, &row);
    if (status != DB_ROW) return status;
    edit.position = target[3];
    edit.before = scan->row;
    status = db_upsert_image(s, change, &edit, incoming, 0);
    if (status != DB_OK) return status;
    if (indexed_key(t, edit.before) != indexed_key(t, edit.after)) {
        status = db_paged_conflict(s, edit.after, &found);
        if (status == DB_OK && found) status = db_primary_violation(s->db, t, &edit.after[t->primary]);
    }
    if (status == DB_OK && s->returning) status = db_return_row(s, edit.after);
    ds_vec_clear(&change->items);
    if (status == DB_OK && ds_vec_push(&change->items, &edit) != DS_OK)
        status = db_alloc_error(s->db);
    if (status == DB_OK) status = stage_rows(s, &change->items, ST_UPDATE, 0);
    db_row_destroy(s->db, edit.after, ds_vec_size(&t->columns));
    return status;
}

/* Stage in input order, publish once. Keep the first undo boundary
 * distinct from earlier statements until even RETURNING has succeeded. */
db_status_t db_paged_upsert(db_stmt_t *s, ds_vec_t *pending)
{
    db_change_t change;
    ds_vec_t inserts;
    db_status_t status;
    size_t i, mark, changed;
    memset(&change, 0, sizeof(change));
    change.table = s->table;
    change.kind = ST_UPDATE;
    ds_vec_init(&change.items, sizeof(db_edit_t), &s->db->context);
    ds_vec_init(&inserts, sizeof(db_value_t *), &s->db->context);
    mark = db_paged_pending(s->db);
    status = DB_OK;
    changed = 0;
    for (i = 0; i < ds_vec_size(pending); i++) {
        if (DB_INTERRUPTED(s->db)) { status = DB_CANCELLED; break; }
        status = paged_conflict_row(s, *(db_value_t **)ds_vec_at(pending, i), &change, &inserts);
        db_disk_close(s);
        if (status == DB_DONE) { status = DB_OK; continue; }
        if (status != DB_OK) break;
        if (++changed > 1) coalesce_undo(s->db, mark);
    }
    ds_vec_destroy(&inserts);
    ds_vec_destroy(&change.items);
    if (status == DB_OK && changed && !s->db->transaction) status = db_finish_transaction(s->db);
    if (status != DB_OK) db_paged_undo(s->db, mark);
    else {
        if (changed == 1 && s->db->transaction) coalesce_undo(s->db, 0);
        s->changes = changed;
    }
    return status;
}
