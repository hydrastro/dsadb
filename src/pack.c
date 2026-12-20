/* Compressed pages (pack.h): a live store's data file when it was made
 * with page compression.
 *
 * The inner store's blocks (DB_PACK_BLOCK bytes, four pages) 0 and 1 hold
 * the superblock's two slots; any other block is free, or holds records,
 * a part of the map, or a part of the map's directory:
 *   superblock  "DSPK", version (1), block size (4), map blocks (4),
 *               sequence (8 bytes), pages (8), the directory's first
 *               block (8), blocks (8), then a CRC-32 of the bytes before
 *               (at 48)
 *   record      the page's number (4), a CRC-32 of what follows (4), the
 *               page in LZ4's block format, or the page itself when it
 *               does not compress below RAW_LIMIT; at an offset that is a
 *               multiple of 8, never across blocks
 *   map block   MAP_ENTRIES entries of 8 bytes, a CRC-32, "DSPM"
 *   directory   DIR_ENTRIES map blocks' numbers, the next directory
 *               block's (0: the last), a CRC-32, "DSPD"
 * An entry is 0 for a page of zeros (nothing stored), else the record's
 * block << 24 | its offset / 8 << 13 | its length (0: the page itself).
 * Numbers are little-endian. Blocks of four pages hold seven or eight
 * records of a page that compresses to half.
 *
 * Free blocks are taken lowest first, and a sync cuts the free blocks at
 * the file's end off; when more than an eighth of the file is free (half
 * of a file of fewer than 32 blocks) it first moves the records of the
 * highest blocks down and syncs again: a rewrite (VACUUM) leaves it the
 * size of what it holds.
 *
 * Every record and map block goes to a block that no durable map names:
 * the block taking records is written once, when full or at a sync, and a
 * sync then starts a new one; blocks that a write or truncation leaves
 * unused become free only after the next sync has made a new map durable.
 * A sync writes the dirty map blocks and a new directory, syncs, writes the
 * next superblock slot and syncs again, so a crash anywhere leaves the
 * store as of one sync or the next. */
#include "pack.h"
#include "cipher.h"
#include "compress.h"

#define BLOCK DB_PACK_BLOCK
#define PAGE DB_PAGE_BYTES
#define MAP_ENTRIES ((BLOCK - 8) / 8)
#define DIR_ENTRIES ((BLOCK - 16) / 8)
#define RECORD_HEAD 8
#define RAW_LIMIT (PAGE - 512)
#define RAW_BYTES (RECORD_HEAD + PAGE)
#define META 0xFFFFu
#define ZIP_ROOM (PAGE + PAGE / 255 + 64)

typedef struct pack {
    ds_page_store_t inner;
    db_t *db;
    unsigned long pages;            /* Logical pages. */
    unsigned long *map;             /* An entry per page, map_cap of them. */
    size_t map_cap;
    unsigned long *dir;             /* Each map block's block (0: not written yet). */
    unsigned char *dirty;           /* Map blocks changed since the last sync. */
    size_t dir_cap;
    ds_vec_t chain;                 /* The durable directory's blocks. */
    unsigned short *live;           /* Record bytes per block; META for the map's. */
    size_t blocks, live_cap;        /* Blocks below the high-water mark. */
    ds_vec_t free, freeing;         /* Free blocks; blocks free after the next sync. */
    unsigned long tail;             /* The block taking records (0: none). */
    size_t tail_used;
    unsigned long cached;           /* The block io holds (0: none). */
    unsigned long sequence;         /* The durable superblock's. */
    int rewrite;                    /* A sync failed: the next one writes the whole map. */
    int changed;                    /* Writes or truncations since the last sync. */
    unsigned long limit;            /* While moving records down: take no block at or past it. */
    unsigned char *tail_buf, *zip;  /* A writer's, made at its first write. */
    /* A reader of a map of more than one block leaves it on disk and
     * reads a block of it at a time into maps; it takes no writes. */
    int reader, lazy;
    unsigned char *maps;
    size_t maps_block;              /* The map block maps holds, + 1 (0: none). */
    /* Blocks read: a sealed one opens in place, in the trailer's room. */
    unsigned char io[BLOCK + DB_CIPHER_TRAILER];
} pack_t;

static unsigned long get32(const unsigned char *p)
{
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
}

static void put32(unsigned char *p, unsigned long v)
{
    p[0] = (unsigned char)(v & 255);
    p[1] = (unsigned char)(v >> 8 & 255);
    p[2] = (unsigned char)(v >> 16 & 255);
    p[3] = (unsigned char)(v >> 24 & 255);
}

static unsigned long get64(const unsigned char *p)
{
    return get32(p) | ((get32(p + 4) << 16) << 16);
}

static void put64(unsigned char *p, unsigned long v)
{
    put32(p, v & 0xFFFFFFFFUL);
    put32(p + 4, (v >> 16) >> 16);
}

#define ENTRY_BLOCK(e) ((e) >> 24)
#define ENTRY_OFFSET(e) ((size_t)(((e) >> 13) & 2047UL) * 8)
#define ENTRY_LENGTH(e) ((size_t)((e) & 8191UL))
#define ENTRY(block, offset, length) \
    ((unsigned long)(block) << 24 | (unsigned long)((offset) / 8) << 13 | (unsigned long)(length))

/* The bytes a record takes in its block (8-byte aligned). */
static size_t record_bytes(unsigned long e)
{
    return ENTRY_LENGTH(e) ? ENTRY_LENGTH(e) : RAW_BYTES;
}

static size_t entry_bytes(unsigned long e)
{
    return (record_bytes(e) + 7) & ~(size_t)7;
}

static ds_status_t grow(pack_t *p, void **array, size_t *cap, size_t need, size_t width)
{
    size_t n;
    void *fresh;
    if (need <= *cap) return DS_OK;
    n = *cap ? *cap : 64;
    while (n < need) n *= 2;
    fresh = db_calloc(p->db, n, width);
    if (!fresh) return DS_ERR_ALLOC;
    if (*array) {
        memcpy(fresh, *array, *cap * width);
        db_free(p->db, *array);
    }
    *array = fresh;
    *cap = n;
    return DS_OK;
}

static ds_status_t grow_map(pack_t *p, unsigned long pages)
{
    size_t blocks, cap;
    ds_status_t rc;
    rc = grow(p, (void **)&p->map, &p->map_cap, (size_t)pages, sizeof(unsigned long));
    if (rc != DS_OK) return rc;
    blocks = ((size_t)pages + MAP_ENTRIES - 1) / MAP_ENTRIES;
    cap = p->dir_cap;
    rc = grow(p, (void **)&p->dir, &cap, blocks, sizeof(unsigned long));
    if (rc != DS_OK) return rc;
    return grow(p, (void **)&p->dirty, &p->dir_cap, blocks, 1);
}

/* A block to write: a free one, else the next past the high-water mark. */
static ds_status_t take_block(pack_t *p, unsigned long *out)
{
    ds_status_t rc;
    if (p->limit && (!ds_vec_size(&p->free) || *(unsigned long *)ds_vec_back(&p->free) >= p->limit))
        return DS_ERR_RANGE;
    if (ds_vec_size(&p->free)) {
        *out = *(unsigned long *)ds_vec_back(&p->free);
        ds_vec_pop(&p->free, NULL);
    } else {
        rc = grow(p, (void **)&p->live, &p->live_cap, p->blocks + 1, sizeof(unsigned short));
        if (rc != DS_OK) return rc;
        *out = (unsigned long)p->blocks++;
    }
    p->live[*out] = 0;
    if (p->cached == *out) p->cached = 0;
    return DS_OK;
}

static ds_status_t later_free(pack_t *p, unsigned long block)
{
    return ds_vec_push(&p->freeing, &block) == DS_OK ? DS_OK : DS_ERR_ALLOC;
}

/* A record no page uses any more. */
static ds_status_t release(pack_t *p, unsigned long e)
{
    unsigned long b;
    if (!e) return DS_OK;
    b = ENTRY_BLOCK(e);
    p->live[b] = (unsigned short)(p->live[b] - entry_bytes(e));
    return p->live[b] || b == p->tail ? DS_OK : later_free(p, b);
}

static void mark(pack_t *p, unsigned long page)
{
    p->dirty[page / MAP_ENTRIES] = 1;
}

static int zeros(const unsigned char *b)
{
    size_t i;
    for (i = 0; i < PAGE; i++)
        if (b[i]) return 0;
    return 1;
}

/* The block taking records written, and a new one to come. */
static ds_status_t seal_tail(pack_t *p)
{
    unsigned long old;
    ds_status_t rc;
    if (!p->tail) return DS_OK;
    rc = ds_page_store_write(&p->inner, p->tail, p->tail_buf);
    if (rc != DS_OK) return rc;
    old = p->tail;
    p->tail = 0;
    p->tail_used = 0;
    return p->live[old] ? DS_OK : later_free(p, old);
}

/* A writer's buffers: the block taking records, a compressed page. */
static ds_status_t writing(pack_t *p)
{
    if (p->tail_buf) return DS_OK;
    p->tail_buf = (unsigned char *)db_alloc(p->db, BLOCK + ZIP_ROOM);
    if (!p->tail_buf) return DS_ERR_ALLOC;
    p->zip = p->tail_buf + BLOCK;
    return DS_OK;
}

static ds_status_t pack_write(void *impl, unsigned long page, const void *buf)
{
    pack_t *p;
    unsigned long e;
    size_t n, room;
    ds_status_t rc;
    p = (pack_t *)impl;
    if (p->lazy) return DS_ERR_UNSUPPORTED;
    if (page > 0xFFFFFFFFUL) return DS_ERR_RANGE;
    rc = writing(p);
    if (rc != DS_OK) return rc;
    if (page >= p->pages) {
        rc = grow_map(p, page + 1);
        if (rc != DS_OK) return rc;
    }
    if (zeros((const unsigned char *)buf)) e = 0;
    else {
        const unsigned char *body;
        int raw;
        n = db_lz4_compress((const unsigned char *)buf, PAGE, p->zip);
        raw = n == 0 || n + RECORD_HEAD > RAW_LIMIT;
        body = raw ? (const unsigned char *)buf : p->zip;
        if (raw) n = PAGE;
        room = (n + RECORD_HEAD + 7) & ~(size_t)7;
        if (p->tail && p->tail_used + room > BLOCK) {
            rc = seal_tail(p);
            if (rc != DS_OK) return rc;
        }
        if (!p->tail) {
            rc = take_block(p, &p->tail);
            if (rc != DS_OK) return rc;
            memset(p->tail_buf, 0, BLOCK);
        }
        put32(p->tail_buf + p->tail_used, page);
        put32(p->tail_buf + p->tail_used + 4, db_crc32(0, body, n));
        memcpy(p->tail_buf + p->tail_used + RECORD_HEAD, body, n);
        e = ENTRY(p->tail, p->tail_used, raw ? 0 : n + RECORD_HEAD);
        p->tail_used += room;
        p->live[p->tail] = (unsigned short)(p->live[p->tail] + room);
    }
    if (page >= p->pages) p->pages = page + 1;
    p->changed = 1;
    rc = release(p, p->map[page]);
    p->map[page] = e;
    mark(p, page);
    return rc;
}

static int checked_block(const unsigned char *b, const char *magic);

/* A block of the inner store into buf (BLOCK + DB_CIPHER_TRAILER bytes). */
static ds_status_t read_block(pack_t *p, unsigned long block, unsigned char *buf)
{
    return db_cipher_read_into(&p->inner, block, buf);
}

/* A page's entry: the map's, or a lazy reader's map block from disk. */
static ds_status_t entry_of(pack_t *p, unsigned long page, unsigned long *e)
{
    size_t i;
    ds_status_t rc;
    *e = 0;
    if (page >= p->pages) return DS_OK;
    if (!p->lazy) {
        *e = p->map[page];
        return DS_OK;
    }
    i = (size_t)(page / MAP_ENTRIES);
    if (p->maps_block != i + 1) {
        p->maps_block = 0;
        if (p->dir[i] < 2 || p->dir[i] >= p->blocks) return DS_ERR_INVALID;
        rc = read_block(p, p->dir[i], p->maps);
        if (rc != DS_OK) return rc;
        if (!checked_block(p->maps, "DSPM")) return DS_ERR_INVALID;
        p->maps_block = i + 1;
    }
    *e = get64(p->maps + 8 * (page % MAP_ENTRIES));
    return DS_OK;
}

static ds_status_t pack_read(void *impl, unsigned long page, void *buf)
{
    pack_t *p;
    unsigned long e, b;
    size_t at, n;
    const unsigned char *src;
    ds_status_t rc;
    p = (pack_t *)impl;
    rc = entry_of(p, page, &e);
    if (rc != DS_OK) return rc;
    if (!e) {
        memset(buf, 0, PAGE);
        return DS_OK;
    }
    b = ENTRY_BLOCK(e);
    if (b < 2 || b >= p->blocks) return DS_ERR_INVALID;
    if (b == p->tail) src = p->tail_buf;
    else {
        if (b != p->cached) {
            p->cached = 0;
            rc = read_block(p, b, p->io);
            if (rc != DS_OK) return rc;
            p->cached = b;
        }
        src = p->io;
    }
    at = ENTRY_OFFSET(e);
    n = record_bytes(e);
    if (n <= RECORD_HEAD || at + n > BLOCK || get32(src + at) != (page & 0xFFFFFFFFUL) ||
        get32(src + at + 4) != db_crc32(0, src + at + RECORD_HEAD, n - RECORD_HEAD))
        return DS_ERR_INVALID;
    if (!ENTRY_LENGTH(e)) memcpy(buf, src + at + RECORD_HEAD, PAGE);
    else if (db_lz4_decompress(src + at + RECORD_HEAD, n - RECORD_HEAD, (unsigned char *)buf, PAGE) != PAGE)
        return DS_ERR_INVALID;
    return DS_OK;
}

static unsigned long pack_count(const void *impl)
{
    return ((const pack_t *)impl)->pages;
}

static ds_status_t pack_truncate(void *impl, unsigned long pages)
{
    pack_t *p;
    unsigned long page;
    size_t keep, i;
    ds_status_t rc;
    p = (pack_t *)impl;
    if (p->lazy) return DS_ERR_UNSUPPORTED;
    p->changed = 1;
    if (pages >= p->pages) {
        rc = grow_map(p, pages);
        if (rc != DS_OK) return rc;
        for (page = p->pages; page < pages; page++) mark(p, page);
        p->pages = pages;
        return DS_OK;
    }
    for (page = pages; page < p->pages; page++) {
        rc = release(p, p->map[page]);
        if (rc != DS_OK) return rc;
        p->map[page] = 0;
    }
    keep = ((size_t)pages + MAP_ENTRIES - 1) / MAP_ENTRIES;
    for (i = keep; i < ((size_t)p->pages + MAP_ENTRIES - 1) / MAP_ENTRIES; i++) {
        if (p->dir[i]) {
            rc = later_free(p, p->dir[i]);
            if (rc != DS_OK) return rc;
        }
        p->dir[i] = 0;
        p->dirty[i] = 0;
    }
    if (pages && pages % MAP_ENTRIES) mark(p, pages - 1);
    p->pages = pages;
    return DS_OK;
}

static ds_status_t write_map_block(pack_t *p, size_t i, unsigned long *at)
{
    unsigned char *b;
    size_t j, first;
    ds_status_t rc;
    rc = take_block(p, at);
    if (rc != DS_OK) return rc;
    p->live[*at] = META;
    b = p->io;
    p->cached = 0;
    memset(b, 0, BLOCK);
    first = i * MAP_ENTRIES;
    for (j = 0; j < MAP_ENTRIES && first + j < p->pages; j++) put64(b + 8 * j, p->map[first + j]);
    put32(b + BLOCK - 8, db_crc32(0, b, BLOCK - 8));
    memcpy(b + BLOCK - 4, "DSPM", 4);
    return ds_page_store_write(&p->inner, *at, b);
}

static void put_superblock(pack_t *p, unsigned char *b, unsigned long sequence, unsigned long first,
                           size_t map_blocks)
{
    memset(b, 0, BLOCK);
    memcpy(b, "DSPK", 4);
    put32(b + 4, 1);
    put32(b + 8, BLOCK);
    put32(b + 12, (unsigned long)map_blocks);
    put64(b + 16, sequence);
    put64(b + 24, p->pages);
    put64(b + 32, first);
    put64(b + 40, (unsigned long)p->blocks);
    put32(b + 48, db_crc32(0, b, 48));
}

static int descending(const void *a, const void *b)
{
    unsigned long x, y;
    x = *(const unsigned long *)a;
    y = *(const unsigned long *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

static ds_status_t sync_once(pack_t *p)
{
    ds_vec_t chain;
    unsigned long at, next, first;
    size_t map_blocks, links, i, j;
    unsigned char *b;
    ds_status_t rc;
    rc = seal_tail(p);
    if (rc != DS_OK) return rc;
    map_blocks = ((size_t)p->pages + MAP_ENTRIES - 1) / MAP_ENTRIES;
    for (i = 0; i < map_blocks; i++) {
        if (!p->dirty[i] && p->dir[i] && !p->rewrite) continue;
        rc = write_map_block(p, i, &at);
        if (rc != DS_OK) return rc;
        if (p->dir[i] && later_free(p, p->dir[i]) != DS_OK) return DS_ERR_ALLOC;
        p->dir[i] = at;
        p->dirty[i] = 0;
    }
    /* A new directory, written last block first so each names the next. */
    ds_vec_init(&chain, sizeof(unsigned long), &p->db->context);
    links = (map_blocks + DIR_ENTRIES - 1) / DIR_ENTRIES;
    next = 0;
    b = p->io;
    p->cached = 0;
    for (j = links; j-- > 0;) {
        rc = take_block(p, &at);
        if (rc == DS_OK && ds_vec_push(&chain, &at) != DS_OK) rc = DS_ERR_ALLOC;
        if (rc != DS_OK) break;
        p->live[at] = META;
        memset(b, 0, BLOCK);
        for (i = 0; i < DIR_ENTRIES && j * DIR_ENTRIES + i < map_blocks; i++)
            put64(b + 8 * i, p->dir[j * DIR_ENTRIES + i]);
        put64(b + BLOCK - 16, next);
        put32(b + BLOCK - 8, db_crc32(0, b, BLOCK - 8));
        memcpy(b + BLOCK - 4, "DSPD", 4);
        rc = ds_page_store_write(&p->inner, at, b);
        if (rc != DS_OK) break;
        next = at;
    }
    first = next;
    if (rc == DS_OK) rc = ds_page_store_sync(&p->inner);
    if (rc == DS_OK) {
        put_superblock(p, b, p->sequence + 1, first, map_blocks);
        rc = ds_page_store_write(&p->inner, (p->sequence + 1) % 2, b);
    }
    if (rc == DS_OK) rc = ds_page_store_sync(&p->inner);
    if (rc != DS_OK) {
        /* The old directory stays durable; the new one's blocks were
         * never named by a superblock. */
        for (i = 0; i < ds_vec_size(&chain); i++) (void)later_free(p, *(unsigned long *)ds_vec_at(&chain, i));
        ds_vec_destroy(&chain);
        p->rewrite = 1;
        return rc;
    }
    p->sequence++;
    p->rewrite = p->changed = 0;
    for (i = 0; i < ds_vec_size(&p->chain); i++)
        if (ds_vec_push(&p->freeing, ds_vec_at(&p->chain, i)) != DS_OK) rc = DS_ERR_ALLOC;
    ds_vec_destroy(&p->chain);
    p->chain = chain;
    /* What the old map named and the new one does not: free now. */
    for (i = 0; i < ds_vec_size(&p->freeing); i++) {
        at = *(unsigned long *)ds_vec_at(&p->freeing, i);
        p->live[at] = 0;
        if (ds_vec_push(&p->free, &at) != DS_OK) rc = DS_ERR_ALLOC;
    }
    ds_vec_clear(&p->freeing);
    /* The lowest free block is taken first. */
    if (ds_vec_size(&p->free) > 1)
        qsort(ds_vec_data(&p->free), ds_vec_size(&p->free), sizeof(unsigned long), descending);
    return rc;
}

/* The records of the blocks at or past high moved below it, as far as the
 * free blocks below it hold them: the map blocks there are written anew. */
static ds_status_t move_down(pack_t *p, unsigned long high)
{
    unsigned long page, e, b;
    size_t n, room, at, i, map_blocks;
    ds_status_t rc;
    rc = writing(p);
    if (rc != DS_OK) return rc;
    p->limit = high;
    map_blocks = ((size_t)p->pages + MAP_ENTRIES - 1) / MAP_ENTRIES;
    for (i = 0; i < map_blocks; i++)
        if (p->dir[i] >= high) p->dirty[i] = 1;
    for (page = 0; page < p->pages && rc == DS_OK; page++) {
        e = p->map[page];
        b = ENTRY_BLOCK(e);
        if (!e || b < high) continue;
        if (b != p->cached) {
            p->cached = 0;
            rc = read_block(p, b, p->io);
            if (rc != DS_OK) break;
            p->cached = b;
        }
        n = record_bytes(e);
        at = ENTRY_OFFSET(e);
        room = entry_bytes(e);
        if (at + n > BLOCK) { rc = DS_ERR_INVALID; break; }
        if (p->tail && p->tail_used + room > BLOCK) rc = seal_tail(p);
        if (rc == DS_OK && !p->tail) {
            rc = take_block(p, &p->tail);
            if (rc == DS_OK) memset(p->tail_buf, 0, BLOCK);
        }
        if (rc != DS_OK) break;
        memcpy(p->tail_buf + p->tail_used, p->io + at, n);
        e = ENTRY(p->tail, p->tail_used, ENTRY_LENGTH(e));
        p->tail_used += room;
        p->live[p->tail] = (unsigned short)(p->live[p->tail] + room);
        rc = release(p, p->map[page]);
        p->map[page] = e;
        mark(p, page);
    }
    p->limit = 0;
    p->changed = 1;
    /* Out of room below high: what moved stays moved. */
    return rc == DS_ERR_RANGE ? DS_OK : rc;
}

/* The free blocks at the end cut off the file. */
static ds_status_t trim(pack_t *p)
{
    unsigned long at;
    size_t high;
    high = p->blocks;
    while (high > 2 && !p->live[high - 1]) high--;
    if (high == p->blocks) return DS_OK;
    p->blocks = high;
    ds_vec_clear(&p->free);
    for (at = (unsigned long)p->blocks; at-- > 2;)
        if (!p->live[at] && ds_vec_push(&p->free, &at) != DS_OK) return DS_ERR_ALLOC;
    if (ds_page_store_truncate(&p->inner, (unsigned long)high) != DS_OK) return DS_OK;
    return ds_page_store_sync(&p->inner);
}

static ds_status_t pack_sync(void *impl)
{
    pack_t *p;
    size_t used;
    ds_status_t rc;
    p = (pack_t *)impl;
    if (p->lazy || (!p->changed && !p->rewrite)) return ds_page_store_sync(&p->inner);
    rc = sync_once(p);
    if (rc != DS_OK) return rc;
    /* Much of the file free (after a rewrite): the records move down and
     * a second sync makes that durable. Free blocks at the end are cut
     * off either way. A small file waits until half of it is free. */
    if (ds_vec_size(&p->free) > p->blocks / 8 + 16 || 2 * ds_vec_size(&p->free) > p->blocks) {
        used = p->blocks - ds_vec_size(&p->free);
        rc = move_down(p, (unsigned long)(used + used / 8 + 2));
        if (rc == DS_OK) rc = sync_once(p);
    }
    return rc == DS_OK ? trim(p) : rc;
}

static void pack_free(pack_t *p)
{
    db_t *db;
    db = p->db;
    db_free(db, p->tail_buf);
    db_free(db, p->maps);
    db_free(db, p->map);
    db_free(db, p->dir);
    db_free(db, p->dirty);
    db_free(db, p->live);
    ds_vec_destroy(&p->chain);
    ds_vec_destroy(&p->free);
    ds_vec_destroy(&p->freeing);
    db_free(db, p);
}

static void pack_close(void *impl)
{
    pack_t *p;
    p = (pack_t *)impl;
    ds_page_store_close(&p->inner);
    pack_free(p);
}

#define PACK_OPS(traits) \
    { "dsadb compressed pages", traits, pack_read, pack_write, pack_sync, pack_count, pack_truncate, pack_close }
static const ds_page_store_ops_t pack_ops[8] = {
    PACK_OPS(0), PACK_OPS(1), PACK_OPS(2), PACK_OPS(3), PACK_OPS(4), PACK_OPS(5), PACK_OPS(6), PACK_OPS(7)
};

/* A valid superblock in b: its sequence, or 0. */
static unsigned long superblock(const unsigned char *b)
{
    if (memcmp(b, "DSPK", 4) || get32(b + 4) != 1 || get32(b + 8) != BLOCK || get32(b + 48) != db_crc32(0, b, 48))
        return 0;
    return get64(b + 16);
}

static int checked_block(const unsigned char *b, const char *magic)
{
    return !memcmp(b + BLOCK - 4, magic, 4) && get32(b + BLOCK - 8) == db_crc32(0, b, BLOCK - 8);
}

int db_pack_detect(ds_page_store_t *inner)
{
    unsigned char b[BLOCK + DB_CIPHER_TRAILER];
    unsigned long slot;
    if (ds_page_store_count(inner) == 0) return 0;
    for (slot = 0; slot < 2 && slot < ds_page_store_count(inner); slot++) {
        if (db_cipher_read_into(inner, slot, b) != DS_OK) return -1;
        if (!memcmp(b, "DSPK", 4)) return 1;
    }
    return 0;
}

/* The durable map: the newest valid superblock's. */
static ds_status_t load(pack_t *p)
{
    unsigned char *b;
    unsigned long best, seq, slot, at, e, first, page;
    size_t map_blocks, i, j;
    ds_status_t rc;
    b = p->io;
    best = 0;
    first = 0;
    map_blocks = 0;
    for (slot = 0; slot < 2; slot++) {
        rc = read_block(p, slot, b);
        if (rc != DS_OK) return rc;
        seq = superblock(b);
        if (seq && seq > best && seq % 2 == slot) {
            best = seq;
            p->pages = get64(b + 24);
            first = get64(b + 32);
            map_blocks = (size_t)get32(b + 12);
            p->blocks = (size_t)get64(b + 40);
        }
    }
    if (!best) return DS_ERR_INVALID;
    p->sequence = best;
    if (p->blocks < 2 || map_blocks != ((size_t)p->pages + MAP_ENTRIES - 1) / MAP_ENTRIES)
        return DS_ERR_INVALID;
    /* A reader keeps a map of one block whole: no more than it would
     * take to hold one of a longer map's blocks. */
    p->lazy = p->reader && map_blocks > 1;
    rc = grow(p, (void **)&p->live, &p->live_cap, p->blocks, sizeof(unsigned short));
    if (rc == DS_OK && p->lazy) {
        size_t cap;
        cap = p->dir_cap;
        rc = grow(p, (void **)&p->dir, &cap, map_blocks, sizeof(unsigned long));
        if (rc == DS_OK) rc = grow(p, (void **)&p->dirty, &p->dir_cap, map_blocks, 1);
        if (rc == DS_OK && !(p->maps = (unsigned char *)db_alloc(p->db, BLOCK + DB_CIPHER_TRAILER)))
            rc = DS_ERR_ALLOC;
    } else if (rc == DS_OK) rc = grow_map(p, p->pages);
    if (rc != DS_OK) return rc;
    p->live[0] = p->live[1] = META;
    /* The directory's chain, then the map blocks it names. */
    at = first;
    for (i = 0; i < map_blocks; i += DIR_ENTRIES) {
        if (at < 2 || at >= p->blocks || p->live[at]) return DS_ERR_INVALID;
        rc = read_block(p, at, b);
        if (rc != DS_OK) return rc;
        if (!checked_block(b, "DSPD")) return DS_ERR_INVALID;
        p->live[at] = META;
        if (ds_vec_push(&p->chain, &at) != DS_OK) return DS_ERR_ALLOC;
        for (j = 0; j < DIR_ENTRIES && i + j < map_blocks; j++) p->dir[i + j] = get64(b + 8 * j);
        at = get64(b + BLOCK - 16);
    }
    /* A lazy reader reads map blocks as it needs them. */
    if (p->lazy) {
        p->cached = 0;
        return DS_OK;
    }
    for (i = 0; i < map_blocks; i++) {
        at = p->dir[i];
        if (at < 2 || at >= p->blocks || p->live[at]) return DS_ERR_INVALID;
        rc = read_block(p, at, b);
        if (rc != DS_OK) return rc;
        if (!checked_block(b, "DSPM")) return DS_ERR_INVALID;
        p->live[at] = META;
        for (j = 0; j < MAP_ENTRIES && i * MAP_ENTRIES + j < p->pages; j++)
            p->map[i * MAP_ENTRIES + j] = get64(b + 8 * j);
    }
    /* What each block's records take; the rest is free. */
    for (page = 0; page < p->pages; page++) {
        e = p->map[page];
        if (!e) continue;
        at = ENTRY_BLOCK(e);
        if (at < 2 || at >= p->blocks || p->live[at] == META ||
            (ENTRY_LENGTH(e) && ENTRY_LENGTH(e) <= RECORD_HEAD) || ENTRY_OFFSET(e) + record_bytes(e) > BLOCK ||
            p->live[at] + entry_bytes(e) > BLOCK)
            return DS_ERR_INVALID;
        p->live[at] = (unsigned short)(p->live[at] + entry_bytes(e));
    }
    for (at = p->blocks; at-- > 2;)
        if (!p->live[at] && ds_vec_push(&p->free, &at) != DS_OK) return DS_ERR_ALLOC;
    p->cached = 0;
    return DS_OK;
}

db_status_t db_pack_open(db_t *db, ds_page_store_t *store, ds_page_store_t *inner, int create, int reader)
{
    pack_t *p;
    ds_status_t rc;
    if (sizeof(unsigned long) < 8) return db_fail(db, DB_UNSUPPORTED, 0, "compressed pages need 64-bit unsigned long");
    if (inner->page_size != BLOCK) return db_fail(db, DB_ERROR, 0, "compressed pages need blocks of four pages");
    p = (pack_t *)db_calloc(db, 1, sizeof(*p));
    if (!p) return db_alloc_error(db);
    p->inner = *inner;
    p->db = db;
    ds_vec_init(&p->chain, sizeof(unsigned long), &db->context);
    ds_vec_init(&p->free, sizeof(unsigned long), &db->context);
    ds_vec_init(&p->freeing, sizeof(unsigned long), &db->context);
    p->reader = reader && !create;
    if (create) {
        /* Slot 1 holds sequence 1: an empty store, found by db_pack_detect. */
        p->blocks = 2;
        rc = grow(p, (void **)&p->live, &p->live_cap, 2, sizeof(unsigned short));
        if (rc == DS_OK) {
            p->live[0] = p->live[1] = META;
            put_superblock(p, p->io, 1, 0, 0);
            rc = ds_page_store_write(&p->inner, 1, p->io);
        }
        if (rc == DS_OK) rc = ds_page_store_sync(&p->inner);
        if (rc == DS_OK) p->sequence = 1;
    } else rc = load(p);
    if (rc != DS_OK) {
        pack_free(p);
        return rc == DS_ERR_INVALID ? db_fail(db, DB_CORRUPT, 0, "the compressed store's map is damaged")
                                    : db_store_error(db, rc);
    }
    store->ops = &pack_ops[inner->ops->traits & 7u];
    store->impl = p;
    store->page_size = PAGE;
    return DB_OK;
}

int db_pack_stats(const ds_page_store_t *store, db_pack_stats_t *out)
{
    pack_t *p;
    unsigned long page, e, b;
    size_t i;
    int ours;
    if (out) memset(out, 0, sizeof(*out));
    for (i = 0, ours = 0; store && i < 8; i++) ours |= store->ops == &pack_ops[i];
    if (!ours) return 0;
    /* A lazy reader reads its map again, a block at a time, into what it
     * holds for that: the counts change nothing a read depends on. */
    p = (pack_t *)store->impl;
    if (!out) return 1;
    out->pages = p->pages;
    out->blocks = (unsigned long)p->blocks;
    if (p->lazy) {
        /* Which blocks records use, in live (a lazy reader uses it for
         * nothing else once open): the chain's and map's are META. */
        for (b = 2; b < p->blocks; b++)
            if (p->live[b] != META) p->live[b] = 0;
        for (i = 0; i * MAP_ENTRIES < p->pages; i++)
            if (p->dir[i] >= 2 && p->dir[i] < p->blocks) p->live[p->dir[i]] = META;
    }
    for (page = 0; page < p->pages; page++) {
        if (entry_of(p, page, &e) != DS_OK) break;
        if (!e) continue;
        out->stored++;
        if (!ENTRY_LENGTH(e)) out->raw++;
        out->bytes += (double)entry_bytes(e);
        b = ENTRY_BLOCK(e);
        if (p->lazy && b >= 2 && b < p->blocks && p->live[b] != META) p->live[b] = 1;
    }
    if (!p->lazy) out->free = (unsigned long)ds_vec_size(&p->free);
    else
        for (b = 2; b < p->blocks; b++) out->free += !p->live[b];
    return 1;
}
