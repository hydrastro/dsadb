/* NOTIFY and pg_notify: PostgreSQL's notifications, sent from SQL,
 * functions and triggers alike.
 *
 * A session's notifications wait for its transaction (or its statement,
 * outside one): a commit sends them, in the order they were made, after
 * those of earlier commits; a rollback drops them, ROLLBACK TO SAVEPOINT
 * those made after the savepoint, and a statement that fails (or waits,
 * to run again) those it made. One channel and payload are sent once per
 * transaction, as PostgreSQL does. Sent notifications wait in order for a
 * consumer, a server or the application (db_notify_consumer), to take
 * them; with none, NOTIFY checks its channel and payload and keeps
 * nothing, as PostgreSQL's does when nobody listens. */
#include "internal.h"

#include <stdio.h>
#include <string.h>

typedef struct notification {
    const void *owner;             /* The session: the handle's own is the handle. */
    long pid;                      /* Its pid, as PostgreSQL's NotificationResponse names the sender. */
    unsigned long serial;
    char *key;                     /* owner, channel and payload, for the transaction's set of them. */
    char *channel, *payload;       /* In one allocation with the key. */
} notification_t;

struct db_notify {
    ds_vec_t pending;              /* Made and not yet committed, every session's, oldest first. */
    ds_vec_t sent;                 /* Committed, for the consumer, oldest first. */
    size_t taken;                  /* sent's first not yet taken. */
    ds_rh_map_t seen;              /* pending's keys: a transaction's same channel and payload. */
    unsigned long serial;
    int consumer;
    notification_t last;           /* The one db_notification_take gave, kept until the next. */
};

static const void *owner_of(const db_t *db)
{
    return db->current_session ? (const void *)db->current_session : (const void *)db;
}

static struct db_notify *state(db_t *db)
{
    struct db_notify *n;
    ds_rh_map_config_t map;
    if (db->notify) return db->notify;
    n = (struct db_notify *)db_calloc(db, 1, sizeof(*n));
    if (!n) return NULL;
    ds_vec_init(&n->pending, sizeof(notification_t), &db->context);
    ds_vec_init(&n->sent, sizeof(notification_t), &db->context);
    ds_rh_map_config_init(&map);
    map.key_size = sizeof(char *);
    map.value_size = 1;
    map.hash = ds_rh_map_hash_cstr;
    map.equal = ds_rh_map_equal_cstr;
    map.context = &db->context;
    if (ds_rh_map_init(&n->seen, &map, 0) != DS_OK) {
        ds_vec_destroy(&n->pending);
        ds_vec_destroy(&n->sent);
        db_free(db, n);
        return NULL;
    }
    db->notify = n;
    return n;
}

static void release(db_t *db, notification_t *e)
{
    db_free(db, e->key);
    e->key = e->channel = e->payload = NULL;
}

void db_notify_consumer(db_t *db, int on)
{
    struct db_notify *n;
    if (!db) return;
    n = state(db);
    if (n) n->consumer = on != 0;
}

/* NOTIFY channel, 'payload' or pg_notify(channel, payload): checked, then
 * kept for the transaction if anyone takes notifications. */
db_status_t db_notify(db_t *db, const char *channel, size_t channel_size, const char *payload, size_t payload_size)
{
    struct db_notify *n;
    notification_t e;
    char head[48];
    size_t size;
    if (!channel_size) return db_fail_state(db, "22023", DB_RANGE, 0, "channel name cannot be empty");
    if (channel_size > 63) return db_fail_state(db, "22023", DB_RANGE, 0, "channel name too long");
    if (payload_size >= 8000) return db_fail_state(db, "22023", DB_RANGE, 0, "payload string too long");
    if (memchr(channel, '\0', channel_size) || memchr(payload, '\0', payload_size))
        return db_fail_state(db, "22021", DB_RANGE, 0, "a notification's text cannot hold a zero byte");
    if (db_is_standby(db) || db->reader_copy)
        return db_fail_state(db, "25006", DB_STATE, 0, "cannot execute NOTIFY during recovery");
    n = state(db);
    if (!n) return db_alloc_error(db);
    if (!n->consumer) return DB_OK;
    /* The key: the owner, the channel's length, the channel and payload. */
    sprintf(head, "%p:%lu:", owner_of(db), (unsigned long)channel_size);
    size = strlen(head) + channel_size + payload_size + 1;
    e.key = (char *)db_alloc(db, size + channel_size + 1 + payload_size + 1);
    if (!e.key) return db_alloc_error(db);
    strcpy(e.key, head);
    memcpy(e.key + strlen(head), channel, channel_size);
    memcpy(e.key + strlen(head) + channel_size, payload, payload_size);
    e.key[size - 1] = '\0';
    if (ds_rh_map_contains(&n->seen, &e.key)) {
        db_free(db, e.key);
        return DB_OK;
    }
    e.channel = e.key + size;
    memcpy(e.channel, channel, channel_size);
    e.channel[channel_size] = '\0';
    e.payload = e.channel + channel_size + 1;
    memcpy(e.payload, payload, payload_size);
    e.payload[payload_size] = '\0';
    e.owner = owner_of(db);
    e.pid = db_session_pid(db, db->current_session);
    e.serial = ++n->serial;
    if (ds_vec_push(&n->pending, &e) != DS_OK) {
        db_free(db, e.key);
        return db_alloc_error(db);
    }
    if (ds_rh_map_put(&n->seen, &e.key, "") != DS_OK) {
        ds_vec_pop(&n->pending, NULL);
        db_free(db, e.key);
        return db_alloc_error(db);
    }
    return DB_OK;
}

/* The running session's notifications made after serial: sent (moved to
 * sent, in order) or dropped. */
static void settle(db_t *db, unsigned long serial, int send)
{
    struct db_notify *n;
    const void *owner;
    size_t i, kept;
    n = db->notify;
    if (!n || !ds_vec_size(&n->pending)) return;
    owner = owner_of(db);
    kept = 0;
    for (i = 0; i < ds_vec_size(&n->pending); i++) {
        notification_t *e;
        e = (notification_t *)ds_vec_at(&n->pending, i);
        if (e->owner != owner || e->serial <= serial) {
            if (kept != i) *(notification_t *)ds_vec_at(&n->pending, kept) = *e;
            kept++;
            continue;
        }
        (void)ds_rh_map_remove(&n->seen, &e->key, NULL);
        /* Out of memory for sent: the notification is lost, as a full
         * queue would refuse it. */
        if (!send || ds_vec_push(&n->sent, e) != DS_OK) release(db, e);
    }
    ds_vec_resize(&n->pending, kept, NULL);
}

/* Whether the running session has notifications waiting for its
 * transaction (PREPARE TRANSACTION refuses them). */
int db_notify_waiting(db_t *db)
{
    struct db_notify *n;
    const void *owner;
    size_t i;
    n = db->notify;
    if (!n) return 0;
    owner = owner_of(db);
    for (i = 0; i < ds_vec_size(&n->pending); i++)
        if (((notification_t *)ds_vec_at(&n->pending, i))->owner == owner) return 1;
    return 0;
}

unsigned long db_notify_serial(const db_t *db)
{
    return db->notify ? db->notify->serial : 0;
}

/* The transaction ended: a commit sends its notifications. */
void db_notify_end_transaction(db_t *db, int committed)
{
    settle(db, 0, committed);
}

/* ROLLBACK TO SAVEPOINT, or a statement that failed or waits: what was
 * made after serial goes. */
void db_notify_undo(db_t *db, unsigned long serial)
{
    settle(db, serial, 0);
}

/* A statement outside a transaction (and outside the functions a
 * query's rows call) ended well: its notifications go. */
void db_notify_statement_end(db_t *db)
{
    if (!db->transaction && !db->function_depth) settle(db, 0, 1);
}

/* A query's rows ran out, or it failed or was reset before, outside a
 * transaction and any routine: what the functions its rows called made
 * goes (or, for a failure, is dropped). */
void db_notify_rows_done(db_t *db, int failed)
{
    if (!db->notify || !ds_vec_size(&db->notify->pending) || db->transaction || db->execute_depth ||
        db->function_depth)
        return;
    settle(db, 0, !failed);
}

/* A session closes: what it made and did not commit goes. */
void db_notify_forget(db_t *db, const void *owner)
{
    struct db_notify *n;
    size_t i, kept;
    n = db->notify;
    if (!n) return;
    kept = 0;
    for (i = 0; i < ds_vec_size(&n->pending); i++) {
        notification_t *e;
        e = (notification_t *)ds_vec_at(&n->pending, i);
        if (e->owner == owner) {
            (void)ds_rh_map_remove(&n->seen, &e->key, NULL);
            release(db, e);
            continue;
        }
        if (kept != i) *(notification_t *)ds_vec_at(&n->pending, kept) = *e;
        kept++;
    }
    ds_vec_resize(&n->pending, kept, NULL);
}

int db_notification_ready(const db_t *db)
{
    return db && db->notify && db->notify->taken < ds_vec_size(&db->notify->sent);
}

int db_notification_take(db_t *db, const char **channel, const char **payload, long *pid, const void **session)
{
    struct db_notify *n;
    notification_t *e;
    if (!db || !db->notify) return 0;
    n = db->notify;
    release(db, &n->last);
    if (n->taken == ds_vec_size(&n->sent)) {
        ds_vec_clear(&n->sent);
        n->taken = 0;
        return 0;
    }
    e = (notification_t *)ds_vec_at(&n->sent, n->taken++);
    n->last = *e;
    e->key = NULL;
    if (n->taken == ds_vec_size(&n->sent)) {
        ds_vec_clear(&n->sent);
        n->taken = 0;
    }
    if (channel) *channel = n->last.channel;
    if (payload) *payload = n->last.payload;
    if (pid) *pid = n->last.pid;
    if (session) *session = n->last.owner == (const void *)db ? NULL : n->last.owner;
    return 1;
}

void db_notify_close(db_t *db)
{
    struct db_notify *n;
    size_t i;
    n = db->notify;
    if (!n) return;
    for (i = 0; i < ds_vec_size(&n->pending); i++) release(db, (notification_t *)ds_vec_at(&n->pending, i));
    for (i = n->taken; i < ds_vec_size(&n->sent); i++) release(db, (notification_t *)ds_vec_at(&n->sent, i));
    release(db, &n->last);
    ds_vec_destroy(&n->pending);
    ds_vec_destroy(&n->sent);
    ds_rh_map_destroy(&n->seen);
    db_free(db, n);
    db->notify = NULL;
}
