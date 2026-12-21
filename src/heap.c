/* The heap: rows that left memory (evict.c), on slotted pages that DSA's
 * pager caches. This is the buffer pool.
 *
 * Each evicted row is one record in a page of a temporary file, unlinked
 * as soon as it is open. The pager keeps up to buffer_pool_size bytes of
 * those pages in frames, with pin counts and dirty pages written back when
 * their frame is reused, and a replacement policy chooses the frame to
 * reuse (buffer_replacement: DSA's lru, fifo, clock or sieve). The file is
 * a cache and is never synced: the database is the live store (or memory),
 * so a crash loses only the file.
 *
 * Page layout (DSADB_HEAP_PAGE_BYTES, 8192 by default):
 *   0   u16 slots in the directory
 *   2   u16 free start (the end of the directory)
 *   4   u16 free end (the first record byte)
 *   6   u16 live bytes (records and their directory entries)
 *   8   u8  kind: 1 slotted page, 2 a large record's first page
 *   12  u32 a large record's length
 *   16  the directory, a u16 offset and a u16 length per slot (length 0:
 *       a free slot), then free space, then the records up to the end.
 * A record too large for an empty page takes a run of fresh pages: the
 * first page's header and its bytes from 16 on, then whole pages.
 *
 * A record's id is its page times 4096 plus its slot (4095 for a large
 * record), which evict.c folds into a row handle. Pages with room again
 * after deletions wait on a stack for the next records; a page every
 * record left is reused whole. */
#include "internal.h"
#include "cipher.h"

#include <dsa/structures/pager.h>
#include <dsa/structures/posix_store.h>
#include <dsa/structures/replacement.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef DSADB_HEAP_PAGE_BYTES
#define DSADB_HEAP_PAGE_BYTES 8192
#endif
#if DSADB_HEAP_PAGE_BYTES < 1024 || DSADB_HEAP_PAGE_BYTES > 32768
#error "DSADB_HEAP_PAGE_BYTES must be between 1024 and 32768"
#endif

#define PAGE DSADB_HEAP_PAGE_BYTES
#define HEADER 16
#define SLOT_BYTES 4
#define SLOT_LIMIT 4095UL                /* Slots per page; 4095 marks a large record. */
#define LARGE_SLOT 4095UL
#define KIND_SLOTTED 1
#define KIND_LARGE 2
#define ROOM_REUSE (PAGE / 4)            /* Room that puts a page back on the stack. */

struct db_heap {
    ds_page_store_t store;
    ds_pager_t pager;
    int store_open, pager_open;
    const ds_replacement_ops_t *policy;
    size_t frames;
    ds_vec_t room;                       /* unsigned short per page: bytes free after compaction */
    ds_vec_t reuse;                      /* unsigned long pages with room again */
    ds_vec_t empty;                      /* unsigned long pages no record uses */
    unsigned long fill;                  /* The page taking records, or 0 for none. */
    unsigned char *scratch;              /* One page, to compact. */
    db_heap_stats_t stats;
    db_keyring_t *keys;                  /* An encrypted store's heap: a key for this file alone. */
};

static unsigned get16(const unsigned char *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}

static void put16(unsigned char *p, unsigned n)
{
    p[0] = (unsigned char)(n & 255);
    p[1] = (unsigned char)(n >> 8 & 255);
}

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 |
           (unsigned long)p[3] << 24;
}

static void put32(unsigned char *p, unsigned long n)
{
    p[0] = (unsigned char)(n & 255);
    p[1] = (unsigned char)(n >> 8 & 255);
    p[2] = (unsigned char)(n >> 16 & 255);
    p[3] = (unsigned char)(n >> 24 & 255);
}

static db_status_t heap_error(db_t *db, ds_status_t rc)
{
    if (rc == DS_ERR_ALLOC) return db_alloc_error(db);
    return db_fail(db, DB_IO, 0, "buffer pool: heap file I/O failed");
}

static const ds_replacement_ops_t *db_heap_policy(int policy)
{
    switch (policy) {
    case DB_REPLACEMENT_FIFO: return ds_replacement_fifo();
    case DB_REPLACEMENT_CLOCK: return ds_replacement_clock();
    case DB_REPLACEMENT_SIEVE: return ds_replacement_sieve();
    default: return ds_replacement_lru();
    }
}

size_t db_heap_page_bytes(void)
{
    return PAGE;
}

/* A file nobody else can open: O_TMPFILE where the system has it,
 * otherwise created and unlinked at once. */
static int temp_file(const char *directory)
{
    char path[4096];
    int fd;
    unsigned long n;
    if (!directory || !*directory) directory = getenv("TMPDIR");
    if (!directory || !*directory) directory = "/tmp";
    if (strlen(directory) > sizeof(path) - 64) return -1;
#ifdef O_TMPFILE
    fd = open(directory, O_TMPFILE | O_RDWR, 0600);
    if (fd >= 0) return fd;
#endif
    for (n = 0; n < 100; n++) {
        sprintf(path, "%s/dsadb-heap-%lu-%lu", directory, (unsigned long)getpid(), n);
        fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            (void)unlink(path);
            return fd;
        }
        if (errno != EEXIST) return -1;
    }
    return -1;
}

/* A page store on a private temporary file, unlinked once open, sealed
 * under a key of its own (*keys, else NULL) when the database is
 * encrypted. Close the store, then free the key. */
db_status_t db_private_store(db_t *db, size_t page_size, unsigned member, ds_page_store_t *store,
                             db_keyring_t **keys)
{
    ds_page_store_t inner;
    ds_status_t rc;
    db_status_t status;
    int fd;
    *keys = NULL;
    fd = temp_file(db->temp_directory);
    if (fd < 0) return db_fail(db, DB_IO, 0, "cannot create a private temporary file");
    if (!db_store_keys(db)) {
        rc = ds_page_store_posix_fd(store, fd, page_size, &db->context);
        if (rc == DS_OK) return DB_OK;
        close(fd);
        return rc == DS_ERR_ALLOC ? db_alloc_error(db) : db_fail(db, DB_IO, 0, "private temporary file I/O failed");
    }
    *keys = db_keyring_ephemeral(db);
    if (!*keys) { close(fd); return db->error.code; }
    rc = ds_page_store_posix_fd(&inner, fd, page_size + DB_CIPHER_TRAILER, &db->context);
    if (rc != DS_OK) {
        close(fd);
        status = rc == DS_ERR_ALLOC ? db_alloc_error(db) : db_fail(db, DB_IO, 0, "private temporary file I/O failed");
    } else {
        status = db_cipher_store(db, store, &inner, *keys, member);
        if (status != DB_OK) ds_page_store_close(&inner);
    }
    if (status != DB_OK) {
        db_keyring_free(db, *keys);
        *keys = NULL;
    }
    return status;
}

static db_status_t pager_start(db_t *db, db_heap_t *h)
{
    ds_status_t rc;
    rc = ds_pager_init_policy(&h->pager, &h->store, h->frames, NULL, h->policy, &db->context);
    if (rc != DS_OK) return heap_error(db, rc);
    h->pager_open = 1;
    return DB_OK;
}

db_status_t db_heap_open(db_t *db, const char *directory, size_t bytes, int policy, db_heap_t **out)
{
    db_heap_t *h;
    db_status_t status;
    ds_status_t rc;
    int fd;
    *out = NULL;
    h = (db_heap_t *)db_calloc(db, 1, sizeof(*h));
    if (!h) return db_alloc_error(db);
    h->frames = bytes / PAGE;
    if (h->frames < 8) h->frames = 8;
    h->policy = db_heap_policy(policy);
    ds_vec_init(&h->room, sizeof(unsigned short), &db->context);
    ds_vec_init(&h->reuse, sizeof(unsigned long), &db->context);
    ds_vec_init(&h->empty, sizeof(unsigned long), &db->context);
    h->scratch = (unsigned char *)db_alloc(db, PAGE);
    if (!h->scratch) { status = db_alloc_error(db); goto failed; }
    fd = temp_file(directory);
    if (fd < 0) { status = db_fail(db, DB_IO, 0, "buffer pool: cannot create the heap file"); goto failed; }
    /* An encrypted store's rows leave sealed too, under a key that dies
     * with the file. */
    if (db_store_keys(db)) {
        ds_page_store_t inner;
        h->keys = db_keyring_ephemeral(db);
        if (!h->keys) { close(fd); status = db->error.code; goto failed; }
        rc = ds_page_store_posix_fd(&inner, fd, PAGE + DB_CIPHER_TRAILER, &db->context);
        if (rc != DS_OK) {
            close(fd);
            status = heap_error(db, rc);
            goto failed;
        }
        status = db_cipher_store(db, &h->store, &inner, h->keys, DB_MEMBER_HEAP);
        if (status != DB_OK) { ds_page_store_close(&inner); goto failed; }
    } else {
        rc = ds_page_store_posix_fd(&h->store, fd, PAGE, &db->context);
        if (rc != DS_OK) {
            close(fd);
            status = heap_error(db, rc);
            goto failed;
        }
    }
    h->store_open = 1;
    /* Page 0 is never a record's: ids of 0 stay free. */
    status = pager_start(db, h);
    if (status == DB_OK) {
        unsigned long page;
        void *data;
        rc = ds_pager_new(&h->pager, &page, &data);
        if (rc == DS_OK) rc = ds_pager_unpin(&h->pager, page);
        if (rc != DS_OK) status = heap_error(db, rc);
        else if (ds_vec_resize(&h->room, 1, NULL) != DS_OK) status = db_alloc_error(db);
    }
    if (status != DB_OK) goto failed;
    *out = h;
    return DB_OK;
failed:
    db_heap_close(db, h);
    return status;
}

void db_heap_close(db_t *db, db_heap_t *h)
{
    if (!h) return;
    if (h->pager_open) ds_pager_discard(&h->pager);
    if (h->store_open) ds_page_store_close(&h->store);
    db_keyring_free(db, h->keys);
    ds_vec_destroy(&h->room);
    ds_vec_destroy(&h->reuse);
    ds_vec_destroy(&h->empty);
    db_free(db, h->scratch);
    db_free(db, h);
}

/* Another replacement policy: the dirty pages written, the frames rebuilt. */
db_status_t db_heap_set_policy(db_t *db, db_heap_t *h, int policy)
{
    ds_status_t rc;
    if (h->policy == db_heap_policy(policy)) return DB_OK;
    rc = ds_pager_close(&h->pager);
    if (rc != DS_OK) return heap_error(db, rc);
    h->pager_open = 0;
    h->policy = db_heap_policy(policy);
    return pager_start(db, h);
}

void db_heap_stats(const db_heap_t *h, db_heap_stats_t *out)
{
    *out = h->stats;
    out->hits = h->pager.hits;
    out->reads = h->pager.misses;
    out->writes = h->pager.writes;
    out->frames = h->frames;
    out->page_bytes = PAGE;
    out->pages = ds_pager_page_count(&h->pager);
    out->policy = h->policy->name;
}

void db_heap_counts(const db_heap_t *h, unsigned long *hits, unsigned long *reads)
{
    *hits = h->pager.hits;
    *reads = h->pager.misses;
}

static unsigned short *room_at(db_heap_t *h, unsigned long page)
{
    return (unsigned short *)ds_vec_at(&h->room, (size_t)page);
}

/* Free bytes of a slotted page once compacted, counting a new slot. */
static size_t page_room(const unsigned char *p)
{
    size_t used;
    used = HEADER + get16(p + 6);
    return used + SLOT_BYTES >= PAGE ? 0 : PAGE - used - SLOT_BYTES;
}

static void format_page(unsigned char *p)
{
    memset(p, 0, PAGE);
    put16(p + 2, HEADER);
    put16(p + 4, PAGE);
    p[8] = KIND_SLOTTED;
}

/* Records packed against the end again, slots kept. */
static void compact(db_heap_t *h, unsigned char *p)
{
    unsigned slots, i, end, off, len;
    slots = get16(p);
    memcpy(h->scratch, p, PAGE);
    end = PAGE;
    for (i = 0; i < slots; i++) {
        len = get16(h->scratch + HEADER + i * SLOT_BYTES + 2);
        if (!len) continue;
        off = get16(h->scratch + HEADER + i * SLOT_BYTES);
        end -= len;
        memcpy(p + end, h->scratch + off, len);
        put16(p + HEADER + i * SLOT_BYTES, end);
    }
    put16(p + 4, end);
}

static db_status_t note_room(db_t *db, db_heap_t *h, unsigned long page, size_t room)
{
    unsigned short *r;
    size_t before;
    r = room_at(h, page);
    before = *r;
    *r = (unsigned short)(room > 65535 ? 65535 : room);
    if (page != h->fill && before < ROOM_REUSE && room >= ROOM_REUSE &&
        ds_vec_push(&h->reuse, &page) != DS_OK)
        return db_alloc_error(db);
    return DB_OK;
}

/* A fresh page: an empty one again, or a new one at the end. */
static db_status_t take_page(db_t *db, db_heap_t *h, unsigned long *page, unsigned char **data)
{
    ds_status_t rc;
    void *p;
    if (ds_vec_size(&h->empty)) {
        *page = *(unsigned long *)ds_vec_at(&h->empty, ds_vec_size(&h->empty) - 1);
        (void)ds_vec_resize(&h->empty, ds_vec_size(&h->empty) - 1, NULL);
        rc = ds_pager_get(&h->pager, *page, &p);
    } else {
        if (ds_vec_reserve(&h->room, ds_vec_size(&h->room) + 1) != DS_OK) return db_alloc_error(db);
        rc = ds_pager_new(&h->pager, page, &p);
        if (rc == DS_OK) (void)ds_vec_resize(&h->room, (size_t)*page + 1, NULL);
    }
    if (rc != DS_OK) return heap_error(db, rc);
    *data = (unsigned char *)p;
    format_page(*data);
    *room_at(h, *page) = (unsigned short)page_room(*data);
    return DB_OK;
}

/* A large record: a run of pages taken at the end of the file. */
static db_status_t put_large(db_t *db, db_heap_t *h, const unsigned char *bytes, size_t size,
                             unsigned long *id)
{
    unsigned long first, page;
    size_t done, n;
    ds_status_t rc;
    void *p;
    unsigned char *data;
    first = 0;
    for (done = 0; done < size || !first;) {
        if (ds_vec_reserve(&h->room, ds_vec_size(&h->room) + 1) != DS_OK) return db_alloc_error(db);
        rc = ds_pager_new(&h->pager, &page, &p);
        if (rc != DS_OK) return heap_error(db, rc);
        (void)ds_vec_resize(&h->room, (size_t)page + 1, NULL);
        *room_at(h, page) = 0;
        data = (unsigned char *)p;
        if (!first) {
            first = page;
            data[8] = KIND_LARGE;
            put32(data + 12, (unsigned long)size);
            n = size < PAGE - HEADER ? size : PAGE - HEADER;
            memcpy(data + HEADER, bytes, n);
        } else {
            n = size - done < PAGE ? size - done : PAGE;
            memcpy(data, bytes + done, n);
        }
        done += n;
        rc = ds_pager_mark_dirty(&h->pager, page);
        if (rc == DS_OK) rc = ds_pager_unpin(&h->pager, page);
        if (rc != DS_OK) return heap_error(db, rc);
    }
    *id = first * (SLOT_LIMIT + 1) + LARGE_SLOT;
    h->stats.records++;
    h->stats.record_bytes += size;
    return DB_OK;
}

db_status_t db_heap_put(db_t *db, db_heap_t *h, const unsigned char *bytes, size_t size, unsigned long *id)
{
    unsigned long page;
    unsigned char *p;
    unsigned slots, i, slot;
    size_t room, need;
    ds_status_t rc;
    db_status_t status;
    void *data;
    if (size > 65535 || size + HEADER + SLOT_BYTES > PAGE) return put_large(db, h, bytes, size, id);
    if (!size) return db_fail(db, DB_ERROR, 0, "buffer pool: empty record");
    need = size;
    /* The page being filled, else one with room again, else a fresh one. */
    page = h->fill;
    p = NULL;
    while (!p) {
        if (page && *room_at(h, page) >= need) {
            rc = ds_pager_get(&h->pager, page, &data);
            if (rc != DS_OK) return heap_error(db, rc);
            p = (unsigned char *)data;
            if (p[8] != KIND_SLOTTED || get16(p) >= SLOT_LIMIT || page_room(p) < need) {
                (void)ds_pager_unpin(&h->pager, page);
                *room_at(h, page) = 0;
                p = NULL;
            }
        }
        if (p) break;
        if (ds_vec_size(&h->reuse)) {
            page = *(unsigned long *)ds_vec_at(&h->reuse, ds_vec_size(&h->reuse) - 1);
            (void)ds_vec_resize(&h->reuse, ds_vec_size(&h->reuse) - 1, NULL);
            continue;
        }
        status = take_page(db, h, &page, &p);
        if (status != DB_OK) return status;
    }
    if (h->fill != page) {
        /* The page given up keeps its room for later records. */
        if (h->fill && *room_at(h, h->fill) >= ROOM_REUSE && ds_vec_push(&h->reuse, &h->fill) != DS_OK) {
            (void)ds_pager_unpin(&h->pager, page);
            return db_alloc_error(db);
        }
        h->fill = page;
    }
    slots = get16(p);
    /* A free slot, or a new one. */
    for (slot = slots, i = 0; i < slots; i++)
        if (!get16(p + HEADER + i * SLOT_BYTES + 2)) { slot = i; break; }
    if (get16(p + 4) < get16(p + 2) + size + (slot == slots ? SLOT_BYTES : 0)) compact(h, p);
    if (slot == slots) {
        put16(p, slots + 1);
        put16(p + 2, HEADER + (slots + 1) * SLOT_BYTES);
    }
    put16(p + 4, get16(p + 4) - (unsigned)size);
    memcpy(p + get16(p + 4), bytes, size);
    put16(p + HEADER + slot * SLOT_BYTES, get16(p + 4));
    put16(p + HEADER + slot * SLOT_BYTES + 2, (unsigned)size);
    put16(p + 6, get16(p + 6) + (unsigned)size + (slot == slots ? SLOT_BYTES : 0));
    room = page_room(p);
    *room_at(h, page) = (unsigned short)room;
    rc = ds_pager_mark_dirty(&h->pager, page);
    if (rc == DS_OK) rc = ds_pager_unpin(&h->pager, page);
    if (rc != DS_OK) return heap_error(db, rc);
    *id = page * (SLOT_LIMIT + 1) + slot;
    h->stats.records++;
    h->stats.record_bytes += size;
    return DB_OK;
}

/* The record's bytes into out (cleared first). */
db_status_t db_heap_get(db_t *db, db_heap_t *h, unsigned long id, ds_vec_t *out)
{
    unsigned long page, slot, size;
    unsigned char *p;
    size_t done, n;
    ds_status_t rc;
    void *data;
    page = id / (SLOT_LIMIT + 1);
    slot = id % (SLOT_LIMIT + 1);
    ds_vec_clear(out);
    if (!page || page >= ds_pager_page_count(&h->pager))
        return db_fail(db, DB_CORRUPT, 0, "buffer pool: invalid record id");
    rc = ds_pager_get(&h->pager, page, &data);
    if (rc != DS_OK) return heap_error(db, rc);
    p = (unsigned char *)data;
    if (slot == LARGE_SLOT) {
        if (p[8] != KIND_LARGE) {
            (void)ds_pager_unpin(&h->pager, page);
            return db_fail(db, DB_CORRUPT, 0, "buffer pool: invalid large record");
        }
        size = get32(p + 12);
        n = size < PAGE - HEADER ? size : PAGE - HEADER;
        if (ds_vec_reserve(out, (size_t)size) != DS_OK || ds_vec_append(out, p + HEADER, n) != DS_OK) {
            (void)ds_pager_unpin(&h->pager, page);
            return db_alloc_error(db);
        }
        rc = ds_pager_unpin(&h->pager, page);
        for (done = n; rc == DS_OK && done < size; done += n) {
            page++;
            rc = ds_pager_get(&h->pager, page, &data);
            if (rc != DS_OK) break;
            n = size - done < PAGE ? size - done : PAGE;
            (void)ds_vec_append(out, data, n);
            rc = ds_pager_unpin(&h->pager, page);
        }
        return rc == DS_OK ? DB_OK : heap_error(db, rc);
    }
    if (p[8] != KIND_SLOTTED || slot >= get16(p) || !get16(p + HEADER + slot * SLOT_BYTES + 2)) {
        (void)ds_pager_unpin(&h->pager, page);
        return db_fail(db, DB_CORRUPT, 0, "buffer pool: invalid record id");
    }
    n = get16(p + HEADER + slot * SLOT_BYTES + 2);
    if (ds_vec_append(out, p + get16(p + HEADER + slot * SLOT_BYTES), n) != DS_OK) {
        (void)ds_pager_unpin(&h->pager, page);
        return db_alloc_error(db);
    }
    rc = ds_pager_unpin(&h->pager, page);
    return rc == DS_OK ? DB_OK : heap_error(db, rc);
}

db_status_t db_heap_free(db_t *db, db_heap_t *h, unsigned long id)
{
    unsigned long page, slot, size, k, pages;
    unsigned char *p;
    unsigned len;
    ds_status_t rc;
    db_status_t status;
    void *data;
    page = id / (SLOT_LIMIT + 1);
    slot = id % (SLOT_LIMIT + 1);
    if (!page || page >= ds_pager_page_count(&h->pager))
        return db_fail(db, DB_CORRUPT, 0, "buffer pool: invalid record id");
    rc = ds_pager_get(&h->pager, page, &data);
    if (rc != DS_OK) return heap_error(db, rc);
    p = (unsigned char *)data;
    if (slot == LARGE_SLOT) {
        size = p[8] == KIND_LARGE ? get32(p + 12) : 0;
        if (!size) {
            (void)ds_pager_unpin(&h->pager, page);
            return db_fail(db, DB_CORRUPT, 0, "buffer pool: invalid large record");
        }
        p[8] = 0;
        rc = ds_pager_mark_dirty(&h->pager, page);
        if (rc == DS_OK) rc = ds_pager_unpin(&h->pager, page);
        if (rc != DS_OK) return heap_error(db, rc);
        pages = size <= PAGE - HEADER ? 1 : 2 + (size - (PAGE - HEADER) - 1) / PAGE;
        if (ds_vec_reserve(&h->empty, ds_vec_size(&h->empty) + pages) != DS_OK) return db_alloc_error(db);
        for (k = 0; k < pages; k++) {
            unsigned long q;
            q = page + k;
            (void)ds_vec_push(&h->empty, &q);
        }
        h->stats.records--;
        h->stats.record_bytes -= size;
        return DB_OK;
    }
    if (p[8] != KIND_SLOTTED || slot >= get16(p) || !(len = get16(p + HEADER + slot * SLOT_BYTES + 2))) {
        (void)ds_pager_unpin(&h->pager, page);
        return db_fail(db, DB_CORRUPT, 0, "buffer pool: invalid record id");
    }
    put16(p + HEADER + slot * SLOT_BYTES, 0);
    put16(p + HEADER + slot * SLOT_BYTES + 2, 0);
    put16(p + 6, get16(p + 6) - len);
    /* Trailing free slots leave the directory. */
    while (get16(p) && !get16(p + HEADER + (get16(p) - 1) * SLOT_BYTES + 2)) {
        put16(p, get16(p) - 1);
        put16(p + 2, HEADER + get16(p) * SLOT_BYTES);
        put16(p + 6, get16(p + 6) - SLOT_BYTES);
    }
    h->stats.records--;
    h->stats.record_bytes -= len;
    status = DB_OK;
    if (!get16(p) && page != h->fill) {
        *room_at(h, page) = 0;
        if (ds_vec_push(&h->empty, &page) != DS_OK) status = db_alloc_error(db);
    } else status = note_room(db, h, page, page_room(p));
    rc = ds_pager_mark_dirty(&h->pager, page);
    if (rc == DS_OK) rc = ds_pager_unpin(&h->pager, page);
    if (rc != DS_OK) return heap_error(db, rc);
    return status;
}
