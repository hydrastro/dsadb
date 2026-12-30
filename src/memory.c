#include "internal.h"

/* A union preserves C89 scalar/pointer alignment for every returned block. */
typedef union db_allocation {
    struct { size_t bytes; } info;
    long double align_number;
    void *align_pointer;
    void (*align_function)(void);
} db_allocation_t;

static void *default_allocate(size_t bytes, void *user)
{
    (void)user;
    return malloc(bytes);
}

static void default_release(void *pointer, void *user)
{
    (void)user;
    free(pointer);
}

/* Whether a configuration brings an allocator of its own (one a test
 * watches, say). */
int db_config_own_allocator(const db_config_t *config)
{
    return config && config->allocate && config->allocate != default_allocate;
}

void db_config_init_sized(db_config_t *config, size_t size)
{
    db_config_t full;
    if (config == NULL) return;
    memset(&full, 0, sizeof(full));
    full.memory_limit = 16UL * 1024UL * 1024UL;
    full.max_sql_bytes = 65536;
    full.max_expression_nodes = 1024;
    full.max_expression_depth = 64;
    full.batch_rows = 128;
    full.paged_secondary = -1;
    full.allocate = default_allocate;
    full.release = default_release;
    /* Only the fields the caller's struct has (db.h). */
    if (size < DB_CONFIG_SIZE_1_0) size = DB_CONFIG_SIZE_1_0;
    if (size > sizeof(full)) size = sizeof(full);
    memcpy(config, &full, size);
}

/* The symbol programs built before db_config_t grew call. */
void (db_config_init)(db_config_t *config)
{
    db_config_init_sized(config, DB_CONFIG_SIZE_1_0);
}

/* A caller's config of size bytes as the whole struct: the fields it
 * lacks take their defaults. NULL stays NULL (the defaults). */
const db_config_t *db_config_complete(const db_config_t *config, size_t size, db_config_t *full)
{
    if (config == NULL || size >= sizeof(*full)) return config;
    if (size < DB_CONFIG_SIZE_1_0) size = DB_CONFIG_SIZE_1_0;
    db_config_init_sized(full, sizeof(*full));
    memcpy(full, config, size);
    return full;
}

void db_clear_error(db_t *db)
{
    if (db->error.code != DB_OK) memset(&db->error, 0, sizeof(db->error));
    if (db->error.sqlstate[0] != '0') memcpy(db->error.sqlstate, "00000", 6);
    db->allocation_error = DB_NOMEM;
}

db_status_t db_fail(db_t *db, db_status_t code, size_t offset, const char *text)
{
    db->error.code = code;
    db->error.offset = offset;
    {
        /* Bounded by hand (the text may be the message itself). */
        size_t n;
        n = strlen(text);
        if (n > sizeof(db->error.message) - 1) n = sizeof(db->error.message) - 1;
        memmove(db->error.message, text, n);
        db->error.message[n] = '\0';
        /* No fields after it (db_violation's) but those set after. */
        if (n + 1 < sizeof(db->error.message)) db->error.message[n + 1] = '\0';
    }
    db_classify_error(&db->error);
    return code;
}

/* An error inside an SQL-invoked function's body: its offsets are in the
 * body's text, so point at the call and name the function instead. */
void db_function_error(db_t *db, const char *name, size_t offset)
{
    db_prefix_error(db, "function", name, offset);
}

void db_prefix_error(db_t *db, const char *kind, const char *name, size_t offset)
{
    char message[sizeof(db->error.message)], routine[64];
    size_t n, i;
    if (db->error.code == DB_NOMEM || db->error.code == DB_OK) return;
    /* A CQL function's failure is named as Cassandra names it already. */
    if (!strncmp(db->error.message, "execution of '", 14)) return;
    /* An overload is named as its routine. */
    n = db_routine_name_length(name);
    if (n < strlen(name) && n < sizeof(routine)) {
        memcpy(routine, name, n);
        routine[n] = '\0';
        name = routine;
    }
    strcpy(message, kind);
    strcat(message, " ");
    /* A recursive trigger names itself once. */
    if (strlen(name) < 80) {
        size_t n0;
        n0 = strlen(message);
        strcpy(message + n0, name);
        strcat(message, ": ");
        if (!strncmp(db->error.message, message, strlen(message))) return;
        message[n0] = '\0';
    }
    for (n = strlen(message), i = 0; name[i] && n < 80; i++) message[n++] = name[i];
    message[n++] = ':';
    message[n++] = ' ';
    for (i = 0; db->error.message[i] && n < sizeof(message) - 1; i++) message[n++] = db->error.message[i];
    message[n] = '\0';
    db_error_retext(db, message);
    db->error.offset = offset;
}

db_status_t db_alloc_error(db_t *db)
{
    return db_fail(db, db->allocation_error, 0,
        db->allocation_error == DB_LIMIT ? "memory budget exceeded" :
                                         "allocation failed");
}

/* Blocks of the default allocator up to 512 bytes, header included,
 * round up to a 16-byte class; released ones wait in the class's list
 * (linked through the header) until the cache holds a megabyte. */
#define BLOCK_CLASS(total) (((total) + 15) / 16 - 1)

void db_flush_block_cache(db_t *db)
{
    db_allocation_t *block;
    size_t k;
    for (k = 0; k < DB_BLOCK_CLASSES; k++) {
        while (db->block_cache[k]) {
            block = (db_allocation_t *)db->block_cache[k];
            db->block_cache[k] = block->align_pointer;
            db->config.release(block, db->config.allocator_user);
        }
    }
    db->block_cache_bytes = 0;
}

/* The bytes allocations may still take: none past the limit, but for the
 * reserve a ROLLBACK may use. */
size_t db_memory_room(const db_t *db)
{
    size_t limit;
    limit = db->config.memory_limit;
    if (db->memory_reserve) limit = limit > DB_NONE - DB_MEMORY_RESERVE ? DB_NONE : limit + DB_MEMORY_RESERVE;
    return db->used >= limit ? 0 : limit - db->used;
}

void *db_alloc(db_t *db, size_t size)
{
    db_allocation_t *block;
    size_t total;
    if (size > DB_NONE - sizeof(*block)) {
        db->allocation_error = DB_LIMIT;
        return NULL;
    }
    total = size + sizeof(*block);
    if (total <= DB_BLOCK_CLASSES * 16 && db->config.allocate == default_allocate) {
        size_t k;
        k = BLOCK_CLASS(total);
        total = (k + 1) * 16;
        block = (db_allocation_t *)db->block_cache[k];
        if (block && total <= db_memory_room(db)) {
            db->block_cache[k] = block->align_pointer;
            db->block_cache_bytes -= total;
            block->info.bytes = total;
            db->used += total;
            if (db->used > db->peak) db->peak = db->used;
            if (db->used > db->cache_peak) db->cache_peak = db->used;
            return block + 1;
        }
    }
    /* Decoded page blocks are a cache: the query's own memory comes first. */
    if (total > db_memory_room(db) && db->block_bytes) db_release_blocks(db, total);
    if (total > db_memory_room(db) && db->mirrors) db_release_mirrors(db);
    if (total > db_memory_room(db)) {
        db->allocation_error = DB_LIMIT;
        return NULL;
    }
    block = (db_allocation_t *)db->config.allocate(total, db->config.allocator_user);
    if (block == NULL) {
        db->allocation_error = DB_NOMEM;
        return NULL;
    }
    block->info.bytes = total;
    db->used += total;
    if (db->used > db->peak) db->peak = db->used;
    if (db->used > db->cache_peak) db->cache_peak = db->used;
    return block + 1;
}

void db_free(db_t *db, void *pointer)
{
    db_allocation_t *block;
    size_t bytes;
    if (pointer == NULL) return;
    block = (db_allocation_t *)pointer - 1;
    bytes = block->info.bytes;
    db->used -= bytes;
    if (bytes <= DB_BLOCK_CLASSES * 16 && !(bytes & 15) && db->config.allocate == default_allocate &&
        db->block_cache_bytes + bytes <= DB_BLOCK_CACHE_LIMIT) {
        size_t k;
        k = BLOCK_CLASS(bytes);
        block->align_pointer = db->block_cache[k];
        db->block_cache[k] = block;
        db->block_cache_bytes += bytes;
        return;
    }
    db->config.release(block, db->config.allocator_user);
}

void *db_calloc(db_t *db, size_t count, size_t size)
{
    void *pointer;
    if (size != 0 && count > DB_NONE / size) {
        db->allocation_error = DB_LIMIT;
        return NULL;
    }
    pointer = db_alloc(db, count * size);
    if (pointer != NULL) memset(pointer, 0, count * size);
    return pointer;
}

char *db_copy(db_t *db, const char *text, size_t size)
{
    char *copy;
    if (size == DB_NONE) {
        db->allocation_error = DB_LIMIT;
        return NULL;
    }
    copy = (char *)db_alloc(db, size + 1);
    if (copy != NULL) {
        if (size != 0) memcpy(copy, text, size);
        copy[size] = '\0';
    }
    return copy;
}

static void *context_alloc(size_t size, void *user)
{
    return db_alloc((db_t *)user, size);
}

static void *context_calloc(size_t count, size_t size, void *user)
{
    return db_calloc((db_t *)user, count, size);
}

static void context_free(void *pointer, void *user)
{
    db_free((db_t *)user, pointer);
}

static void *context_realloc(void *pointer, size_t size, void *user)
{
    db_t *db;
    db_allocation_t *old;
    void *next;
    size_t old_size, total, old_total;
    db = (db_t *)user;
    if (pointer == NULL) return db_alloc(db, size);
    old = (db_allocation_t *)pointer - 1;
    old_size = old->info.bytes - sizeof(*old);
    total = size + sizeof(*old);
    old_total = old->info.bytes;
    /* A large block of the default allocator grows with realloc, which
     * can extend or remap it without copying. The budget still admits it
     * only as if both copies existed, as the copying path below does. */
    if (db->config.allocate == default_allocate && old_total > DB_BLOCK_CLASSES * 16 && size >= old_size &&
        total > size) {
        db_allocation_t *grown;
        if (total > db_memory_room(db) && db->block_bytes) db_release_blocks(db, total);
        if (total > db_memory_room(db) && db->mirrors) db_release_mirrors(db);
        if (total > db_memory_room(db)) {
            db->allocation_error = DB_LIMIT;
            return NULL;
        }
        grown = (db_allocation_t *)realloc(old, total);
        if (grown == NULL) {
            db->allocation_error = DB_NOMEM;
            return NULL;
        }
        grown->info.bytes = total;
        db->used += total - old_total;
        if (db->used + old_total > db->peak) db->peak = db->used + old_total;
        if (db->used + old_total > db->cache_peak) db->cache_peak = db->used + old_total;
        return grown + 1;
    }
    /* Charge peak overlap too: a growth cannot temporarily exceed budget. */
    next = db_alloc(db, size);
    if (next == NULL) return NULL;
    memcpy(next, pointer, size < old_size ? size : old_size);
    db_free(db, pointer);
    return next;
}

void db_memory_init(db_t *db)
{
    ds_context_init(&db->context);
    db->context.alloc = context_alloc;
    db->context.calloc = context_calloc;
    db->context.realloc = context_realloc;
    db->context.free = context_free;
    db->context.user = db;
    db->context.flags = DS_CONTEXT_NO_LAST_ERROR;
    ds_context_set_resource(&db->context, DS_RESOURCE_HEAP | DS_RESOURCE_BOUNDED);
}

static void *arena_alloc(db_stmt_t *stmt, db_chunk_t **head, size_t size)
{
    db_chunk_t *chunk;
    void *pointer;
    size_t capacity;
    /* An empty array (a query of no columns) is a place too. */
    if (!size) size = 1;
    chunk = *head;
    pointer = NULL;
    if (chunk != NULL)
        pointer = ds_arena_alloc_aligned(&chunk->arena, size, chunk->arena.alignment);
    if (pointer == NULL) {
        if (size > DB_NONE - 256) {
            stmt->db->allocation_error = DB_LIMIT;
            return NULL;
        }
        capacity = size + 256;
        if (capacity < 4096) capacity = 4096;
        chunk = (db_chunk_t *)db_calloc(stmt->db, 1, sizeof(*chunk));
        if (chunk == NULL) return NULL;
        if (ds_arena_create(&chunk->arena, capacity, &stmt->db->context) != DS_OK) {
            db_free(stmt->db, chunk);
            return NULL;
        }
        chunk->next = *head;
        *head = chunk;
        pointer = ds_arena_alloc_aligned(&chunk->arena, size, chunk->arena.alignment);
    }
    if (pointer != NULL) memset(pointer, 0, size);
    return pointer;
}

/* Reuse one expression arena when the operator has retained all live text. */
void db_rewind_text(db_stmt_t *s)
{
    db_chunk_t *head, *next;
    head = s->text_chunks;
    while (head && head->next) {
        next = head->next;
        ds_arena_destroy(&head->arena, &s->db->context);
        db_free(s->db, head);
        head = next;
    }
    s->text_chunks = head;
    if (head) ds_arena_reset(&head->arena);
}

void db_free_text(db_t *db, db_text_block_t **owner)
{
    db_text_block_t *block;
    while (*owner) {
        block = *owner;
        *owner = block->next;
        db_free(db, block);
    }
}

db_status_t db_hold_text(db_t *db, db_value_t *cells, size_t width, db_text_block_t **owner)
{
    db_text_block_t *block;
    char *dest;
    size_t i, n, size;
    size = 0;
    for (i = 0; i < width; i++) {
        if (!db_is_string(cells[i].type)) continue;
        n = cells[i].u.basic.text.size;
        if (n > DB_NONE - sizeof(*block) - size)
            return db_fail(db, DB_LIMIT, 0, "sort record too large");
        size += n;
    }
    dest = NULL;
    if (size) {
        block = (db_text_block_t *)db_alloc(db, sizeof(*block) + size);
        if (!block) return db_alloc_error(db);
        block->next = *owner;
        block->size = size;
        *owner = block;
        dest = (char *)(block + 1);
    }
    for (i = 0; i < width; i++) {
        if (!db_is_string(cells[i].type)) continue;
        n = cells[i].u.basic.text.size;
        if (n) {
            memcpy(dest, cells[i].u.basic.text.data, n);
            cells[i].u.basic.text.data = dest;
            dest += n;
        } else cells[i].u.basic.text.data = "";
    }
    return DB_OK;
}

db_status_t db_hold_run_text(db_stmt_t *s, db_value_t *cells, size_t width)
{
    return db_hold_text_bump(s->db, cells, width, &s->run_text, &s->run_cursor, &s->run_room, &s->run_text_bytes);
}

db_status_t db_hold_text_bump(db_t *db, db_value_t *cells, size_t width, db_text_block_t **owner,
                              char **cursor, size_t *room, size_t *bytes)
{
    db_text_block_t *block;
    char *dest;
    size_t i, n, size, chunk, strings;
    size = strings = 0;
    for (i = 0; i < width; i++) {
        if (!db_is_string(cells[i].type)) continue;
        strings++;
        n = cells[i].u.basic.text.size;
        if (n > DB_NONE - sizeof(*block) - size)
            return db_fail(db, DB_LIMIT, 0, "sort record too large");
        size += n;
    }
    if (!strings) return DB_OK;
    if (size > *room) {
        chunk = size > 4096 ? size : 4096;
        block = (db_text_block_t *)db_alloc(db, sizeof(*block) + chunk);
        if (!block) return db_alloc_error(db);
        block->next = *owner;
        block->size = chunk;
        *owner = block;
        *cursor = (char *)(block + 1);
        *room = chunk;
        if (bytes) *bytes += chunk;
    }
    dest = *cursor;
    *cursor += size;
    *room -= size;
    for (i = 0; i < width; i++) {
        if (!db_is_string(cells[i].type)) continue;
        n = cells[i].u.basic.text.size;
        if (n) {
            memcpy(dest, cells[i].u.basic.text.data, n);
            cells[i].u.basic.text.data = dest;
            dest += n;
        } else cells[i].u.basic.text.data = "";
    }
    return DB_OK;
}

void *db_text_alloc(db_stmt_t *s, size_t size)
{
    return arena_alloc(s,&s->text_chunks,size);
}

void *db_arena_alloc(db_stmt_t *s, size_t size)
{
    return arena_alloc(s,&s->chunks,size);
}

char *db_arena_copy(db_stmt_t *stmt, const char *text, size_t size)
{
    char *copy;
    if (size == DB_NONE) {
        stmt->db->allocation_error = DB_LIMIT;
        return NULL;
    }
    copy = (char *)db_arena_alloc(stmt, size + 1);
    if (copy != NULL && size != 0) memcpy(copy, text, size);
    return copy;
}

void (db_value_clear)(db_value_t *value)
{
    memset(value, 0, sizeof(*value));
}

void db_value_release(db_t *db, db_value_t *value)
{
    if (db_is_string(value->type)) db_free(db, (void *)value->u.basic.text.data);
    db_value_clear(value);
}
