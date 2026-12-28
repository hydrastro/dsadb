#include "internal.h"
#include <stdio.h>

/* Roles and privileges (SQL:2023 4.41, 12). Three hidden tables hold them,
 * so transactions, the journal, the live log, snapshots and the paged
 * reader keep them like any table; their keys begin with '.', which no
 * name a statement writes can reach:
 *   ".roles"   (name, creator)
 *   ".members" (role, grantee, grantor, admin)       role authorizations
 *   ".grants"  (grantee, grantor, kind, object, col, privilege, grantable)
 *   ".logins"  (role, verifier, can_login, valid_until)  CREATE and ALTER
 *              ROLE's PASSWORD (a SCRAM-SHA-256 verifier, login.c), LOGIN
 *              and VALID UNTIL; the owner's password too
 * A cache of the first three answers every check; auth_serial invalidates it.
 *
 * The database owner, dsadb (SYSTEM_USER), holds every privilege, as a
 * superuser would; other users have what they own and what is granted to
 * them, to PUBLIC, or to their current role and the roles it contains.
 * The owner of a schema owns its objects, and the database owner owns
 * public. A stored definition (view, function, trigger) uses its owner's
 * privileges, not its caller's. */

#define OWNER "dsadb"
#define HIDDEN_ROLES "\".roles\""
#define HIDDEN_MEMBERS "\".members\""
#define HIDDEN_GRANTS "\".grants\""
#define HIDDEN_LOGINS "\".logins\""
#define HIDDEN_DEFAULTS "\".default_grants\""

static const char *const privilege_names[PRIV_COUNT] = {
    "SELECT", "INSERT", "UPDATE", "DELETE", "REFERENCES", "TRIGGER", "USAGE", "EXECUTE", "CREATE"
};

typedef struct auth_role { char *name, *creator; } auth_role_t;
typedef struct auth_member { char *role, *grantee, *grantor; int admin; } auth_member_t;
typedef struct auth_grant {
    char *grantee, *grantor, *object, *column;
    char kind;
    int privilege, grantable;
} auth_grant_t;

/* ALTER DEFAULT PRIVILEGES: what a creator's new objects of kind (in
 * schema, "s.", or any with NULL) give grantee. */
typedef struct auth_default {
    char *creator, *schema, *grantee;
    char kind;
    int privilege, grantable;
} auth_default_t;

struct db_auth_cache {
    unsigned long serial;
    ds_vec_t roles, members, grants, defaults;
};

const char *db_privilege_name(int privilege)
{
    int i;
    for (i = 0; i < PRIV_COUNT; i++) if (privilege == 1 << i) return privilege_names[i];
    return "";
}

static int privilege_of(const char *name)
{
    int i;
    for (i = 0; i < PRIV_COUNT; i++) if (!strcmp(name, privilege_names[i])) return 1 << i;
    return 0;
}

const char *db_current_user(const db_t *db)
{
    return db->session_user ? db->session_user : OWNER;
}

int db_is_owner_user(const char *user)
{
    return !strcmp(user, OWNER);
}

int db_session_is_superuser(db_t *db)
{
    return db && db_is_owner_user(db_current_user(db));
}

/* ---- the cache --------------------------------------------------------- */

static void free_strings(db_t *db, ds_vec_t *v, size_t width)
{
    size_t i, j;
    for (i = 0; i < ds_vec_size(v); i++)
        for (j = 0; j < width; j++) db_free(db, ((char **)ds_vec_at(v, i))[j]);
    ds_vec_clear(v);
}

static void clear_cache(db_t *db, struct db_auth_cache *c)
{
    free_strings(db, &c->roles, 2);
    free_strings(db, &c->members, 3);
    free_strings(db, &c->grants, 4);
    free_strings(db, &c->defaults, 3);
}

void db_auth_destroy(db_t *db)
{
    if (!db->auth) return;
    clear_cache(db, db->auth);
    ds_vec_destroy(&db->auth->roles);
    ds_vec_destroy(&db->auth->members);
    ds_vec_destroy(&db->auth->grants);
    ds_vec_destroy(&db->auth->defaults);
    db_free(db, db->auth);
    db->auth = NULL;
}

void db_auth_changed(db_t *db)
{
    db->auth_serial++;
    if (!db->auth_serial) db->auth_serial = 1;
}

static int hidden_exists(db_t *db, const char *key)
{
    return ds_rh_map_contains(&db->catalog, &key);
}

static char *text_of(db_t *db, const db_vector_t *v, size_t r, db_status_t *status)
{
    char *copy;
    if (!v->valid[r]) return NULL;
    copy = db_copy(db, v->texts[r].data, v->texts[r].size);
    if (!copy) *status = db_alloc_error(db);
    return copy;
}

/* Run SQL of this file's own: hidden names are reachable, and nothing is
 * checked. Each row of a query goes to row(). */
static db_status_t internal(db_t *db, const char *sql, db_status_t (*row)(db_t *, const db_batch_t *, size_t, void *),
                            void *user)
{
    db_stmt_t *s;
    const db_batch_t *batch;
    db_status_t status;
    size_t r;
    int saved;
    saved = db->internal_auth;
    db->internal_auth = 1;
    status = db_prepare(db, sql, &s);
    if (status == DB_OK) {
        status = db_execute(s);
        while (status == DB_OK && row && (status = db_next(s, &batch)) == DB_ROW)
            for (r = 0; r < batch->row_count && status == DB_ROW; r++) {
                status = row(db, batch, r, user);
                if (status == DB_OK) status = DB_ROW;
            }
        if (status == DB_DONE || status == DB_ROW) status = DB_OK;
        db_finalize(s);
    }
    db->internal_auth = saved;
    return status;
}

static db_status_t role_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    auth_role_t role;
    db_status_t status;
    status = DB_OK;
    role.name = text_of(db, &b->columns[0], r, &status);
    role.creator = text_of(db, &b->columns[1], r, &status);
    if (status == DB_OK && ds_vec_push(&((struct db_auth_cache *)user)->roles, &role) != DS_OK)
        status = db_alloc_error(db);
    if (status != DB_OK) { db_free(db, role.name); db_free(db, role.creator); }
    return status;
}

static db_status_t member_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    auth_member_t m;
    db_status_t status;
    status = DB_OK;
    m.role = text_of(db, &b->columns[0], r, &status);
    m.grantee = text_of(db, &b->columns[1], r, &status);
    m.grantor = text_of(db, &b->columns[2], r, &status);
    m.admin = b->columns[3].valid[r] && b->columns[3].integers[r];
    if (status == DB_OK && ds_vec_push(&((struct db_auth_cache *)user)->members, &m) != DS_OK)
        status = db_alloc_error(db);
    if (status != DB_OK) { db_free(db, m.role); db_free(db, m.grantee); db_free(db, m.grantor); }
    return status;
}

static db_status_t grant_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    auth_grant_t g;
    char *kind, *privilege;
    db_status_t status;
    status = DB_OK;
    g.grantee = text_of(db, &b->columns[0], r, &status);
    g.grantor = text_of(db, &b->columns[1], r, &status);
    kind = text_of(db, &b->columns[2], r, &status);
    g.object = text_of(db, &b->columns[3], r, &status);
    g.column = text_of(db, &b->columns[4], r, &status);
    privilege = text_of(db, &b->columns[5], r, &status);
    g.kind = kind ? kind[0] : 'T';
    g.privilege = privilege ? privilege_of(privilege) : 0;
    g.grantable = b->columns[6].valid[r] && b->columns[6].integers[r];
    db_free(db, kind);
    db_free(db, privilege);
    if (status == DB_OK && ds_vec_push(&((struct db_auth_cache *)user)->grants, &g) != DS_OK)
        status = db_alloc_error(db);
    if (status != DB_OK) {
        db_free(db, g.grantee); db_free(db, g.grantor); db_free(db, g.object); db_free(db, g.column);
    }
    return status;
}

static db_status_t default_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    auth_default_t d;
    char *kind, *privilege;
    db_status_t status;
    status = DB_OK;
    d.creator = text_of(db, &b->columns[0], r, &status);
    d.schema = text_of(db, &b->columns[1], r, &status);
    kind = text_of(db, &b->columns[2], r, &status);
    d.grantee = text_of(db, &b->columns[3], r, &status);
    privilege = text_of(db, &b->columns[4], r, &status);
    d.kind = kind ? kind[0] : 'T';
    d.privilege = privilege ? privilege_of(privilege) : 0;
    d.grantable = b->columns[5].valid[r] && b->columns[5].integers[r];
    db_free(db, kind);
    db_free(db, privilege);
    if (status == DB_OK && ds_vec_push(&((struct db_auth_cache *)user)->defaults, &d) != DS_OK)
        status = db_alloc_error(db);
    if (status != DB_OK) { db_free(db, d.creator); db_free(db, d.schema); db_free(db, d.grantee); }
    return status;
}

/* PostgreSQL's predefined roles: they always exist (GRANT pg_monitor TO
 * a monitoring role), cannot be dropped, and pg_monitor contains the
 * three after it. pg_read_all_data reads every table, pg_write_all_data
 * writes them; the others answer PostgreSQL's checks (pg_stat_activity's
 * queries for pg_read_all_stats, pg_signal_backend's signals). */
static const char *const predefined[] = {
    "pg_database_owner", "pg_read_all_data", "pg_write_all_data", "pg_monitor", "pg_read_all_settings",
    "pg_read_all_stats", "pg_stat_scan_tables", "pg_read_server_files", "pg_write_server_files",
    "pg_execute_server_program", "pg_signal_backend", "pg_checkpoint", "pg_use_reserved_connections",
    "pg_create_subscription", NULL
};

int db_role_predefined(const char *name)
{
    size_t i;
    for (i = 0; predefined[i]; i++)
        if (!strcmp(predefined[i], name)) return 1;
    return 0;
}

static db_status_t add_predefined(db_t *db, struct db_auth_cache *c)
{
    static const char *const monitor[] = { "pg_read_all_settings", "pg_read_all_stats", "pg_stat_scan_tables" };
    size_t i, k;
    for (i = 0; predefined[i]; i++) {
        auth_role_t role;
        for (k = 0; k < ds_vec_size(&c->roles); k++)
            if (!strcmp(((auth_role_t *)ds_vec_at(&c->roles, k))->name, predefined[i])) break;
        if (k < ds_vec_size(&c->roles)) continue;
        role.name = db_copy(db, predefined[i], strlen(predefined[i]));
        role.creator = db_copy(db, "_SYSTEM", 7);
        if (!role.name || !role.creator || ds_vec_push(&c->roles, &role) != DS_OK) {
            db_free(db, role.name);
            db_free(db, role.creator);
            return db_alloc_error(db);
        }
    }
    for (i = 0; i < 3; i++) {
        auth_member_t m;
        m.role = db_copy(db, monitor[i], strlen(monitor[i]));
        m.grantee = db_copy(db, "pg_monitor", 10);
        m.grantor = db_copy(db, "_SYSTEM", 7);
        m.admin = 0;
        if (!m.role || !m.grantee || !m.grantor || ds_vec_push(&c->members, &m) != DS_OK) {
            db_free(db, m.role);
            db_free(db, m.grantee);
            db_free(db, m.grantor);
            return db_alloc_error(db);
        }
    }
    return DB_OK;
}

/* The roles, role authorizations and privileges as they now are. */
static db_status_t load(db_t *db, struct db_auth_cache **out)
{
    struct db_auth_cache *c;
    db_status_t status;
    if (!db->auth_serial) db->auth_serial = 1;
    if (!db->auth) {
        c = (struct db_auth_cache *)db_calloc(db, 1, sizeof(*c));
        if (!c) return db_alloc_error(db);
        ds_vec_init(&c->roles, sizeof(auth_role_t), &db->context);
        ds_vec_init(&c->members, sizeof(auth_member_t), &db->context);
        ds_vec_init(&c->grants, sizeof(auth_grant_t), &db->context);
        ds_vec_init(&c->defaults, sizeof(auth_default_t), &db->context);
        db->auth = c;
    }
    c = db->auth;
    *out = c;
    if (c->serial == db->auth_serial) return DB_OK;
    clear_cache(db, c);
    status = DB_OK;
    if (hidden_exists(db, ".roles"))
        status = internal(db, "SELECT name, creator FROM " HIDDEN_ROLES, role_row, c);
    if (status == DB_OK && hidden_exists(db, ".members"))
        status = internal(db, "SELECT role, grantee, grantor, admin FROM " HIDDEN_MEMBERS, member_row, c);
    if (status == DB_OK && hidden_exists(db, ".grants"))
        status = internal(db, "SELECT grantee, grantor, kind, object, col, privilege, grantable FROM "
                          HIDDEN_GRANTS, grant_row, c);
    if (status == DB_OK && hidden_exists(db, ".default_grants"))
        status = internal(db, "SELECT creator, schema_key, kind, grantee, privilege, grantable FROM "
                          HIDDEN_DEFAULTS, default_row, c);
    if (status == DB_OK) status = add_predefined(db, c);
    if (status != DB_OK) { clear_cache(db, c); return status; }
    c->serial = db->auth_serial;
    return DB_OK;
}

/* ---- who holds what ---------------------------------------------------- */

#define MAX_IDS 64

typedef struct ids {
    const char *id[MAX_IDS];
    size_t count;
} ids_t;

static int has_id(const ids_t *ids, const char *id)
{
    size_t i;
    for (i = 0; i < ids->count; i++) if (!strcmp(ids->id[i], id)) return 1;
    return 0;
}

static void add_id(ids_t *ids, const char *id)
{
    if (id && ids->count < MAX_IDS && !has_id(ids, id)) ids->id[ids->count++] = id;
}

static const auth_role_t *find_role(const struct db_auth_cache *c, const char *name)
{
    size_t i;
    for (i = 0; i < ds_vec_size(&c->roles); i++) {
        const auth_role_t *r;
        r = (const auth_role_t *)ds_vec_at((ds_vec_t *)&c->roles, i);
        if (!strcmp(r->name, name)) return r;
    }
    return NULL;
}

/* Roles a role contains: those granted to it, and theirs (4.41.3). */
static void contained(const struct db_auth_cache *c, ids_t *ids, size_t from)
{
    size_t i, j;
    for (i = from; i < ids->count; i++)
        for (j = 0; j < ds_vec_size(&c->members); j++) {
            const auth_member_t *m;
            m = (const auth_member_t *)ds_vec_at((ds_vec_t *)&c->members, j);
            if (!strcmp(m->grantee, ids->id[i])) add_id(ids, m->role);
        }
}

/* The session's authorization identifiers: its user, PUBLIC, its role and
 * the roles that role contains. */
static void session_ids(db_t *db, const struct db_auth_cache *c, ids_t *ids)
{
    size_t start;
    ids->count = 0;
    add_id(ids, db_current_user(db));
    add_id(ids, "PUBLIC");
    start = ids->count;
    if (db->session_role && find_role(c, db->session_role)) {
        add_id(ids, db->session_role);
        contained(c, ids, start);
    }
}

/* An authorization identifier's applicable ones (4.41.4): itself, PUBLIC,
 * the roles granted to either and the roles they contain. A definition's
 * owner and a grantor hold their privileges through these. */
static void applicable_ids(const struct db_auth_cache *c, const char *id, ids_t *ids)
{
    ids->count = 0;
    add_id(ids, id);
    add_id(ids, "PUBLIC");
    contained(c, ids, 0);
}

/* Whether name is the session's user, PUBLIC, or a role the session's
 * role or user holds (a policy's TO list, src/policy.c). */
int db_session_holds(db_t *db, const char *name)
{
    struct db_auth_cache *c;
    ids_t ids;
    if (!strcmp(name, "PUBLIC") || !strcmp(name, db_current_user(db))) return 1;
    if (load(db, &c) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    session_ids(db, c, &ids);
    if (has_id(&ids, name)) return 1;
    applicable_ids(c, db_current_user(db), &ids);
    return has_id(&ids, name);
}

static const char *owner_of(db_t *db, const char *key);
static int holds(db_t *db, const struct db_auth_cache *c, const ids_t *ids, const char *object,
                 const char *column, int privilege, int grantable);

/* One privilege of a list (PostgreSQL's has_*_privilege, pg_has_role):
 * its name upper-cased into word, WITH GRANT (or ADMIN) OPTION noted; the
 * text after it. NULL at the end. */
static const char *privilege_word(const char *p, char word[24], int *option)
{
    size_t n;
    while (*p == ' ' || *p == ',') p++;
    if (!*p) return NULL;
    for (n = 0; *p && *p != ' ' && *p != ','; p++)
        if (n + 1 < 24) word[n++] = (char)(*p >= 'a' && *p <= 'z' ? *p - 32 : *p);
    word[n] = '\0';
    *option = 0;
    while (*p == ' ') p++;
    if ((p[0] | 32) == 'w' && (p[1] | 32) == 'i' && (p[2] | 32) == 't' && (p[3] | 32) == 'h' && p[4] == ' ') {
        *option = 1;
        for (p += 5; *p && *p != ','; p++) continue;
    }
    return p;
}

int db_auth_user_holds(db_t *db, const char *user, const char *object, int schema, const char *privileges)
{
    static const struct { const char *name; int privilege; } names[] = {
        {"SELECT", PRIV_SELECT}, {"INSERT", PRIV_INSERT}, {"UPDATE", PRIV_UPDATE}, {"DELETE", PRIV_DELETE},
        {"REFERENCES", PRIV_REFERENCES}, {"TRIGGER", PRIV_TRIGGER}, {"USAGE", PRIV_USAGE},
        {"EXECUTE", PRIV_EXECUTE}, {"TRUNCATE", 0}, {"MAINTAIN", 0}, {"CREATE", PRIV_CREATE}
    };
    struct db_auth_cache *c;
    const char *p;
    char word[24];
    ids_t ids;
    size_t i;
    int option, any;
    if (load(db, &c) != DB_OK) return -1;
    applicable_ids(c, user ? user : db_current_user(db), &ids);
    any = 0;
    for (p = privilege_word(privileges, word, &option); p; p = privilege_word(p, word, &option)) {
        for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(names[i].name, word); i++) continue;
        if (i == sizeof(names) / sizeof(names[0])) return -1;
        /* The owner's alone: TRUNCATE, MAINTAIN. A schema's CREATE and
         * USAGE: its owner's and a grant's, and public's USAGE for all. */
        if (!names[i].privilege || (names[i].privilege == PRIV_CREATE && !schema))
            any |= has_id(&ids, OWNER) || has_id(&ids, owner_of(db, object));
        else if (schema && !strcmp(object, "public.") && !option && names[i].privilege == PRIV_USAGE) any = 1;
        /* A table's own privilege: a column's grant is not one (PostgreSQL's
         * has_table_privilege; has_column_privilege asks for those). */
        else any |= holds(db, c, &ids, object, schema ? NULL : "", names[i].privilege, option);
    }
    return any;
}

int db_auth_user_role(db_t *db, const char *user, const char *role, const char *privileges)
{
    struct db_auth_cache *c;
    const char *p, *who;
    char word[24];
    ids_t ids;
    size_t j;
    int option, any;
    if (load(db, &c) != DB_OK) return -1;
    who = user ? user : db_current_user(db);
    applicable_ids(c, who, &ids);
    any = 0;
    for (p = privilege_word(privileges, word, &option); p; p = privilege_word(p, word, &option)) {
        if (strcmp(word, "MEMBER") && strcmp(word, "USAGE") && strcmp(word, "SET")) return -1;
        /* The database's owner is a member of every role, as a superuser. */
        if (has_id(&ids, OWNER)) { any = 1; continue; }
        if (!option) { any |= has_id(&ids, role); continue; }
        for (j = 0; j < ds_vec_size(&c->members); j++) {
            const auth_member_t *m;
            m = (const auth_member_t *)ds_vec_at(&c->members, j);
            if (m->admin && !strcmp(m->role, role) && has_id(&ids, m->grantee)) any = 1;
        }
    }
    return any;
}

/* A role's name by its oid (db_pg_role_oid), or NULL. */
const char *db_auth_role_by_oid(db_t *db, long oid)
{
    struct db_auth_cache *c;
    size_t i;
    if (oid == db_pg_role_oid(OWNER)) return OWNER;
    if (load(db, &c) != DB_OK) return NULL;
    for (i = 0; i < ds_vec_size(&c->roles); i++) {
        const auth_role_t *r;
        r = (const auth_role_t *)ds_vec_at(&c->roles, i);
        if (db_pg_role_oid(r->name) == oid) return r->name;
    }
    return NULL;
}

/* The owner of the schema of key: the database owner for public and for
 * MODULE's temporary tables. */
static const char *owner_of(db_t *db, const char *key)
{
    char name[66];
    const char *k;
    db_table_t **found;
    size_t n;
    n = key ? db_schema_length(key) : 0;
    if (!n || n > 63) return OWNER;
    memcpy(name, key, n);
    name[n] = '.';
    name[n + 1] = '\0';
    k = name;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
    return found && db_is_schema(*found) ? (*found)->view_text + 7 : OWNER;
}

const char *db_schema_owner(db_t *db, const char *key)
{
    return owner_of(db, key);
}

/* The owner of the schema named name (NULL: public). */
static const char *schema_owner(db_t *db, const char *name)
{
    char key[66];
    const char *k;
    db_table_t **found;
    size_t n;
    if (!name) return OWNER;
    n = strlen(name);
    if (n > 63) return OWNER;
    memcpy(key, name, n);
    key[n] = '.';
    key[n + 1] = '\0';
    k = key;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &k);
    return found && db_is_schema(*found) ? (*found)->view_text + 7 : OWNER;
}

/* Whether ids hold privilege on object and column. A column privilege
 * comes from the column's grant or the object's. With column NULL, any
 * column's grant will do, as using a table needs SELECT on some column
 * (12.1); granting it WITH GRANT OPTION needs the object's own (grantable). */
/* A predefined role the identifiers hold, or that is granted to the
 * session's user (PostgreSQL's inheritance: no SET ROLE needed). */
static int holds_predefined(db_t *db, const struct db_auth_cache *c, const ids_t *ids, const char *role)
{
    ids_t user;
    if (has_id(ids, role)) return 1;
    applicable_ids(c, db_current_user(db), &user);
    return has_id(&user, role);
}

static int holds(db_t *db, const struct db_auth_cache *c, const ids_t *ids, const char *object,
                 const char *column, int privilege, int grantable)
{
    size_t i;
    if (has_id(ids, OWNER) || has_id(ids, owner_of(db, object))) return 1;
    /* PostgreSQL's pg_read_all_data and pg_write_all_data. */
    if (!grantable && (privilege == PRIV_SELECT || privilege == PRIV_USAGE) &&
        holds_predefined(db, c, ids, "pg_read_all_data"))
        return 1;
    if (!grantable &&
        (privilege == PRIV_INSERT || privilege == PRIV_UPDATE || privilege == PRIV_DELETE || privilege == PRIV_USAGE) &&
        holds_predefined(db, c, ids, "pg_write_all_data"))
        return 1;
    for (i = 0; i < ds_vec_size(&c->grants); i++) {
        const auth_grant_t *g;
        g = (const auth_grant_t *)ds_vec_at((ds_vec_t *)&c->grants, i);
        if (g->privilege != privilege || strcmp(g->object, object) || !has_id(ids, g->grantee)) continue;
        if (grantable && !g->grantable) continue;
        if (!g->column || (column ? !strcmp(g->column, column) : !grantable)) return 1;
    }
    return 0;
}

static db_status_t denied(db_t *db, const char *object, const char *column, int privilege, const char *who)
{
    char message[300];
    if (column)
        sprintf(message, "permission denied: %.40s lacks %s on column %.63s of %.63s", who,
                db_privilege_name(privilege), column, db_bare_name(object));
    else
        sprintf(message, "permission denied: %.40s lacks %s on %.63s", who, db_privilege_name(privilege),
                db_bare_name(object));
    return db_fail(db, DB_DENIED, 0, message);
}

/* ---- statements' needs ---------------------------------------------- */

static const char *arena_copy(db_stmt_t *s, const char *text)
{
    return text ? db_arena_copy(s, text, strlen(text)) : NULL;
}

static int same_text(const char *a, const char *b)
{
    return a == b || (a && b && !strcmp(a, b));
}

/* Executing s needs privilege on object (and column); inside a stored
 * definition, its owner does. */
void db_require(db_stmt_t *s, const char *object, const char *column, int privilege)
{
    db_requirement_t *r;
    db_t *db;
    const char *schema;
    int definer;
    db = s->db;
    if (db->internal_auth || !object || object[0] == '.' || s->auth_failed) return;
    definer = db->scope_set;
    schema = definer ? db->scope_schema : NULL;
    for (r = s->requirements; r; r = r->next)
        if (r->privilege == privilege && r->definer == definer && !strcmp(r->object, object) &&
            same_text(r->column, column) && same_text(r->definer_schema, schema)) return;
    r = (db_requirement_t *)db_arena_alloc(s, sizeof(*r));
    if (!r) { s->auth_failed = 1; return; }
    r->object = arena_copy(s, object);
    r->column = arena_copy(s, column);
    r->definer_schema = arena_copy(s, schema);
    r->privilege = privilege;
    r->definer = definer;
    if (!r->object || (column && !r->column) || (schema && !r->definer_schema)) { s->auth_failed = 1; return; }
    r->next = s->requirements;
    s->requirements = r;
}

/* The same, for a definer named by the schema of key. */
void db_require_as(db_stmt_t *s, const char *object, const char *column, int privilege, const char *key)
{
    db_t *db;
    db_scope_t scope;
    db = s->db;
    db_scope_enter(db, &scope, key);
    db_require(s, object, column, privilege);
    db_scope_leave(db, &scope);
}

typedef struct checker {
    struct db_auth_cache *cache;
    ids_t session;
    int loaded, owner;
} checker_t;

static db_status_t check_one(db_t *db, checker_t *k, const db_requirement_t *r)
{
    db_table_t **found;
    const char *key, *owner;
    ids_t definer;
    const ids_t *ids;
    db_status_t status;
    key = r->object;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    /* A temporary table is its session's; a missing object fails elsewhere. */
    if (!found || (*found)->temporary) return DB_OK;
    owner = r->definer ? schema_owner(db, r->definer_schema) : NULL;
    if (owner ? db_is_owner_user(owner) : k->owner) return DB_OK;
    if (!k->loaded) {
        status = load(db, &k->cache);
        if (status != DB_OK) return status;
        session_ids(db, k->cache, &k->session);
        k->loaded = 1;
    }
    if (owner) {
        applicable_ids(k->cache, owner, &definer);
        ids = &definer;
    } else ids = &k->session;
    if (holds(db, k->cache, ids, r->object, r->column, r->privilege, 0)) return DB_OK;
    return denied(db, r->object, r->column, r->privilege, owner ? owner : db_current_user(db));
}

static db_status_t check_set(db_t *db, checker_t *k, db_set_t *set, int depth);

static db_status_t check_statement(db_t *db, checker_t *k, db_stmt_t *s, int depth)
{
    const db_requirement_t *r;
    db_derived_t *d;
    db_status_t status;
    if (!s || depth > 64) return DB_OK;
    /* A nested statement that could not record a requirement is no
     * better checked than the statement itself. */
    if (s->auth_failed) return db_alloc_error(db);
    for (r = s->requirements; r; r = r->next) {
        status = check_one(db, k, r);
        if (status != DB_OK) return status;
    }
    for (d = s->sources; d; d = d->next) {
        status = check_statement(db, k, d->query, depth + 1);
        if (status != DB_OK) return status;
    }
    status = check_statement(db, k, s->insert_source, depth + 1);
    if (status == DB_OK && s->compound) status = check_set(db, k, s->compound, depth + 1);
    return status;
}

static db_status_t check_set(db_t *db, checker_t *k, db_set_t *set, int depth)
{
    db_status_t status;
    if (!set || depth > 64) return DB_OK;
    status = check_statement(db, k, set->input, depth + 1);
    if (status == DB_OK) status = check_set(db, k, set->left, depth + 1);
    if (status == DB_OK) status = check_set(db, k, set->right, depth + 1);
    return status;
}

static int set_incomplete(const db_set_t *set, int depth);

/* Whether s or a statement inside it could not record a requirement. */
static int incomplete(const db_stmt_t *s, int depth)
{
    const db_derived_t *d;
    if (!s || depth > 64) return 0;
    if (s->auth_failed) return 1;
    for (d = s->sources; d; d = d->next)
        if (incomplete(d->query, depth + 1)) return 1;
    return incomplete(s->insert_source, depth + 1) || set_incomplete(s->compound, depth + 1);
}

static int set_incomplete(const db_set_t *set, int depth)
{
    if (!set || depth > 64) return 0;
    return incomplete(set->input, depth + 1) || set_incomplete(set->left, depth + 1) ||
           set_incomplete(set->right, depth + 1);
}

/* After compiling: a requirement that could not be recorded fails the
 * statement now, as the allocation failure it is, rather than every run. */
db_status_t db_requirements_recorded(db_stmt_t *s)
{
    return incomplete(s, 0) ? db_alloc_error(s->db) : DB_OK;
}

/* Before a statement runs: every privilege it needs is held. A statement
 * that passed keeps passing until auth_serial changes. */
db_status_t db_check_privileges(db_stmt_t *s)
{
    checker_t k;
    db_t *db;
    db_status_t status;
    db = s->db;
    if (db->internal_auth) return DB_OK;
    if (!db->auth_serial) db->auth_serial = 1;
    if (s->auth_checked == db->auth_serial) return DB_OK;
    if (s->auth_failed) return db_alloc_error(db);
    memset(&k, 0, sizeof(k));
    k.owner = db_is_owner_user(db_current_user(db));
    status = check_statement(db, &k, s, 0);
    if (status == DB_OK) s->auth_checked = db->auth_serial;
    return status;
}

/* Whether the session may create, change or drop objects of key's schema:
 * it owns the schema, through its user or an enabled role. */
db_status_t db_check_owner(db_t *db, const char *key)
{
    struct db_auth_cache *c;
    ids_t ids;
    const char *owner;
    db_status_t status;
    char message[200];
    if (db->internal_auth || db_is_owner_user(db_current_user(db))) return DB_OK;
    owner = owner_of(db, key);
    if (!strcmp(owner, db_current_user(db))) return DB_OK;
    status = load(db, &c);
    if (status != DB_OK) return status;
    session_ids(db, c, &ids);
    if (has_id(&ids, owner) && strcmp(owner, "PUBLIC")) return DB_OK;
    sprintf(message, "permission denied: %.40s does not own schema %.63s", db_current_user(db),
            db_schema_length(key) ? "" : "public");
    if (db_schema_length(key)) {
        size_t n;
        n = db_schema_length(key);
        sprintf(message, "permission denied: %.40s does not own schema %.*s", db_current_user(db),
                (int)(n > 63 ? 63 : n), key);
    }
    return db_fail(db, DB_DENIED, 0, message);
}

/* SET ROLE r (19.3): r must be a role applicable to the session's user:
 * granted to it or to PUBLIC, or contained in such a role. */
db_status_t db_check_role(db_t *db, const char *role)
{
    struct db_auth_cache *c;
    ids_t ids;
    db_status_t status;
    status = load(db, &c);
    if (status != DB_OK) return status;
    if (!find_role(c, role)) return db_fail(db, DB_DENIED, 0, "invalid role specification: no such role");
    if (db_is_owner_user(db_current_user(db))) return DB_OK;
    applicable_ids(c, db_current_user(db), &ids);
    if (has_id(&ids, role)) return DB_OK;
    return db_fail(db, DB_DENIED, 0, "invalid role specification: the role is not granted to the user");
}

/* ---- changing them ---------------------------------------------------- */

/* Append text as an SQL string literal. */
static void literal(char *out, const char *text)
{
    char *p;
    if (!text) { strcat(out, "NULL"); return; }
    p = out + strlen(out);
    *p++ = '\'';
    for (; *text; text++) {
        if (*text == '\'') *p++ = '\'';
        *p++ = *text;
    }
    *p++ = '\'';
    *p = '\0';
}

static db_status_t ensure_tables(db_t *db)
{
    db_status_t status;
    status = DB_OK;
    if (!hidden_exists(db, ".roles"))
        status = internal(db, "CREATE TABLE " HIDDEN_ROLES " (name VARCHAR(63) PRIMARY KEY, creator VARCHAR(63))",
                          NULL, NULL);
    if (status == DB_OK && !hidden_exists(db, ".members"))
        status = internal(db, "CREATE TABLE " HIDDEN_MEMBERS " (role VARCHAR(63), grantee VARCHAR(63), "
                          "grantor VARCHAR(63), admin BOOLEAN)", NULL, NULL);
    if (status == DB_OK && !hidden_exists(db, ".grants"))
        status = internal(db, "CREATE TABLE " HIDDEN_GRANTS " (grantee VARCHAR(63), grantor VARCHAR(63), "
                          "kind VARCHAR(1), object VARCHAR(63), col VARCHAR(63), privilege VARCHAR(10), "
                          "grantable BOOLEAN)", NULL, NULL);
    return status;
}

/* One statement over the hidden tables, its text made by sprintf. */
static db_status_t change(db_t *db, const char *sql)
{
    db_status_t status;
    status = internal(db, sql, NULL, NULL);
    db_auth_changed(db);
    return status;
}

/* ---- logins (login.c checks them) ------------------------------------- */

typedef struct login_found {
    int found, can_login;
    char *verifier, *valid_until;
} login_found_t;

static db_status_t login_row(db_t *db, const db_batch_t *b, size_t r, void *user)
{
    login_found_t *f;
    db_status_t status;
    f = (login_found_t *)user;
    status = DB_OK;
    f->found = 1;
    f->verifier = text_of(db, &b->columns[0], r, &status);
    f->can_login = b->columns[1].valid[r] && b->columns[1].integers[r] != 0;
    f->valid_until = text_of(db, &b->columns[2], r, &status);
    return status;
}

int db_login_row(db_t *db, const char *role, char **verifier, int *can_login, char **valid_until)
{
    char sql[300];
    login_found_t f;
    *verifier = *valid_until = NULL;
    *can_login = 0;
    if (!role || strlen(role) > 63 || !hidden_exists(db, ".logins")) return 0;
    memset(&f, 0, sizeof(f));
    strcpy(sql, "SELECT verifier, can_login, valid_until FROM " HIDDEN_LOGINS " WHERE role = ");
    literal(sql, role);
    if (internal(db, sql, login_row, &f) != DB_OK) {
        db_free(db, f.verifier);
        db_free(db, f.valid_until);
        return -1;
    }
    *verifier = f.verifier;
    *valid_until = f.valid_until;
    *can_login = f.can_login;
    return f.found;
}

size_t db_role_count(db_t *db)
{
    struct db_auth_cache *c;
    if (load(db, &c) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    return ds_vec_size(&c->roles);
}

/* The i-th role (db_role_count first; valid until the roles change). */
const char *db_role_name(db_t *db, size_t i)
{
    return ((auth_role_t *)ds_vec_at(&db->auth->roles, i))->name;
}

db_status_t db_role_members_each(db_t *db, db_status_t (*row)(db_t *, const char *, const char *, const char *, int,
                                                              void *), void *user)
{
    struct db_auth_cache *c;
    db_status_t status;
    size_t i;
    if (!hidden_exists(db, ".members")) return DB_OK;
    status = load(db, &c);
    for (i = 0; status == DB_OK && i < ds_vec_size(&c->members); i++) {
        const auth_member_t *m;
        m = (const auth_member_t *)ds_vec_at(&c->members, i);
        if (!strcmp(m->grantor, "_SYSTEM")) continue;
        status = row(db, m->role, m->grantee, m->grantor, m->admin, user);
    }
    return status;
}

int db_role_exists(db_t *db, const char *name)
{
    struct db_auth_cache *c;
    if (!name) return 0;
    if (load(db, &c) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    return find_role(c, name) != NULL;
}

/* PASSWORD, LOGIN or NOLOGIN, VALID UNTIL of CREATE (created) or ALTER
 * ROLE name. Only the database owner sets them, but for a role's own
 * PASSWORD; CREATE USER's LOGIN is implied. */
static db_status_t apply_login(db_t *db, const db_grant_stmt_t *g, const char *name, int created)
{
    char sql[1024], verifier[256], valid[80], *old_verifier, *old_valid;
    const char *user;
    int found, can_login, first;
    db_status_t status;
    if (!(created && g->user) && !g->login && !g->password_given && !g->valid_given) return DB_OK;
    user = db_current_user(db);
    if (!db_is_owner_user(user) && (g->login || g->valid_given || (g->password_given && strcmp(user, name))))
        return db_fail_state(db, "42501", DB_DENIED, 0,
                             "permission denied: only the database owner sets another role's login");
    if (g->valid_given && g->valid_until && strlen(g->valid_until) > 60)
        return db_fail(db, DB_CONSTRAINT, 0, "VALID UNTIL is too long");
    if (g->valid_given && g->valid_until) {
        status = db_valid_until(db, g->valid_until, valid, sizeof(valid));
        if (status != DB_OK) return status;
    }
    if (!hidden_exists(db, ".logins")) {
        status = internal(db, "CREATE TABLE " HIDDEN_LOGINS " (role VARCHAR(63) PRIMARY KEY, verifier VARCHAR(255), "
                          "can_login BOOLEAN, valid_until VARCHAR(64))", NULL, NULL);
        if (status != DB_OK) return status;
    }
    found = db_login_row(db, name, &old_verifier, &can_login, &old_valid);
    db_free(db, old_verifier);
    db_free(db, old_valid);
    if (found < 0) return db->error.code != DB_OK ? db->error.code : DB_ERROR;
    verifier[0] = '\0';
    if (g->password_given && g->password) {
        status = db_password_verifier(db, g->password, verifier, sizeof(verifier));
        if (status != DB_OK) return status;
    }
    if (!found) {
        can_login = g->login ? g->login == 1 : created && g->user;
        if (db_is_owner_user(name)) can_login = 1;
        strcpy(sql, "INSERT INTO " HIDDEN_LOGINS " VALUES (");
        literal(sql, name);
        strcat(sql, ", ");
        literal(sql, verifier[0] ? verifier : NULL);
        strcat(sql, can_login ? ", TRUE, " : ", FALSE, ");
        literal(sql, g->valid_given && g->valid_until ? valid : NULL);
        strcat(sql, ")");
    } else {
        first = 1;
        strcpy(sql, "UPDATE " HIDDEN_LOGINS " SET ");
        if (g->password_given) {
            strcat(sql, "verifier = ");
            literal(sql, verifier[0] ? verifier : NULL);
            first = 0;
        }
        if (g->login && !db_is_owner_user(name)) {
            strcat(sql, first ? "can_login = " : ", can_login = ");
            strcat(sql, g->login == 1 ? "TRUE" : "FALSE");
            first = 0;
        }
        if (g->valid_given) {
            strcat(sql, first ? "valid_until = " : ", valid_until = ");
            literal(sql, g->valid_until ? valid : NULL);
            first = 0;
        }
        if (first) return DB_OK;
        strcat(sql, " WHERE role = ");
        literal(sql, name);
    }
    status = internal(db, sql, NULL, NULL);
    memset(sql, 0, sizeof(sql));
    memset(verifier, 0, sizeof(verifier));
    return status;
}

db_status_t db_session_login(db_t *db, const char *user)
{
    char *copy, *login;
    char *verifier, *valid_until;
    int can_login, found;
    if (!db || !user || !*user || strlen(user) > 63) return DB_ERROR;
    db_clear_error(db);
    if (db->transaction) return db_fail(db, DB_STATE, 0, "a login comes before any transaction");
    if (!db_is_owner_user(user)) {
        if (!db_role_exists(db, user)) {
            char message[120];
            sprintf(message, "role \"%.60s\" does not exist", user);
            return db_fail_state(db, "28000", DB_NOT_FOUND, 0, message);
        }
        found = db_login_row(db, user, &verifier, &can_login, &valid_until);
        db_free(db, verifier);
        db_free(db, valid_until);
        if (found < 0) return db->error.code != DB_OK ? db->error.code : DB_ERROR;
        if (found && !can_login) {
            char message[120];
            sprintf(message, "role \"%.60s\" is not permitted to log in", user);
            return db_fail_state(db, "28000", DB_DENIED, 0, message);
        }
    }
    login = db_copy(db, user, strlen(user));
    copy = db_is_owner_user(user) ? NULL : db_copy(db, user, strlen(user));
    if (!login || (!copy && !db_is_owner_user(user))) {
        db_free(db, login);
        db_free(db, copy);
        return db_alloc_error(db);
    }
    /* Names resolve again only when the user or role they resolve for
     * changes: a login as the user the session already has (a server's
     * connection as the owner, say) leaves every statement as it is. */
    if (db->session_role || (db->session_user ? !copy || strcmp(db->session_user, copy) : copy != NULL))
        db->resolution_serial++;
    db_free(db, db->login_user);
    db->login_user = login;
    db_free(db, db->session_user);
    db->session_user = copy;
    db_free(db, db->session_role);
    db->session_role = NULL;
    db_auth_changed(db);
    return DB_OK;
}

static const char *grantor_of(db_t *db, int granted_by, db_status_t *status)
{
    if (granted_by == 2) {
        if (!db->session_role) {
            *status = db_fail(db, DB_DENIED, 0, "invalid grantor: no current role");
            return NULL;
        }
        return db->session_role;
    }
    return db_current_user(db);
}


static int reserved_name(const char *name)
{
    /* As PostgreSQL's: pg_ names are its predefined roles' (42939). */
    return !strcmp(name, "PUBLIC") || !strcmp(name, "public") || db_is_owner_user(name) ||
           !strcmp(name, "_SYSTEM") || !strcmp(name, "NONE") || !strcmp(name, "none") || !strncmp(name, "pg_", 3);
}

static db_status_t create_role(db_stmt_t *s, struct db_auth_cache *c)
{
    db_t *db;
    char sql[400];
    const char *name, *creator;
    db_status_t status;
    db = s->db;
    name = s->grant->names[0];
    if (reserved_name(name)) return db_fail(db, DB_CONSTRAINT, 0, "a role cannot have that name");
    if (find_role(c, name)) {
        if (s->grant->if_exists) return DB_OK;
        return db_fail(db, DB_CONSTRAINT, 0, "role already exists");
    }
    status = DB_OK;
    creator = grantor_of(db, s->grant->granted_by, &status);
    if (status != DB_OK) return status;
    strcpy(sql, "INSERT INTO " HIDDEN_ROLES " VALUES (");
    literal(sql, name);
    strcat(sql, ", ");
    literal(sql, creator);
    strcat(sql, ")");
    status = change(db, sql);
    if (status != DB_OK) return status;
    /* The creator holds the role WITH ADMIN OPTION (12.4). */
    strcpy(sql, "INSERT INTO " HIDDEN_MEMBERS " VALUES (");
    literal(sql, name);
    strcat(sql, ", ");
    literal(sql, creator);
    strcat(sql, ", '_SYSTEM', TRUE)");
    status = change(db, sql);
    if (status == DB_OK) status = apply_login(db, s->grant, name, 1);
    return status;
}

/* Whether ids may grant role: the database owner, or a holder of it WITH
 * ADMIN OPTION. */
static int administers(const struct db_auth_cache *c, const ids_t *ids, const char *role)
{
    size_t i;
    if (has_id(ids, OWNER)) return 1;
    for (i = 0; i < ds_vec_size(&c->members); i++) {
        const auth_member_t *m;
        m = (const auth_member_t *)ds_vec_at((ds_vec_t *)&c->members, i);
        if (m->admin && !strcmp(m->role, role) && has_id(ids, m->grantee)) return 1;
    }
    return 0;
}

static db_status_t abandoned(db_t *db, int cascade);

static db_status_t drop_role(db_stmt_t *s, struct db_auth_cache *c)
{
    db_t *db;
    char sql[400];
    const char *name;
    ids_t ids;
    size_t cursor;
    const void *key;
    void *value;
    db_status_t status;
    db = s->db;
    name = s->grant->names[0];
    if (!find_role(c, name)) return s->grant->if_exists ? DB_OK : db_fail(db, DB_NOT_FOUND, 0, "unknown role");
    if (db_role_predefined(name))
        return db_fail_state(db, "42939", DB_DENIED, 0, "a predefined role cannot be dropped");
    session_ids(db, c, &ids);
    if (!administers(c, &ids, name))
        return db_fail(db, DB_DENIED, 0, "permission denied: dropping a role needs its ADMIN OPTION");
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (db_is_schema(t) && !strcmp(t->view_text + 7, name))
            return db_fail(db, DB_CONSTRAINT, 0, "the role owns a schema");
    }
    strcpy(sql, "DELETE FROM " HIDDEN_ROLES " WHERE name = ");
    literal(sql, name);
    status = change(db, sql);
    if (status == DB_OK) {
        strcpy(sql, "DELETE FROM " HIDDEN_MEMBERS " WHERE role = ");
        literal(sql, name);
        strcat(sql, " OR grantee = ");
        literal(sql, name);
        strcat(sql, " OR grantor = ");
        literal(sql, name);
        status = change(db, sql);
    }
    if (status == DB_OK) {
        strcpy(sql, "DELETE FROM " HIDDEN_GRANTS " WHERE grantee = ");
        literal(sql, name);
        strcat(sql, " OR grantor = ");
        literal(sql, name);
        status = change(db, sql);
    }
    if (status == DB_OK && hidden_exists(db, ".logins")) {
        strcpy(sql, "DELETE FROM " HIDDEN_LOGINS " WHERE role = ");
        literal(sql, name);
        status = change(db, sql);
    }
    if (status == DB_OK && hidden_exists(db, ".default_grants")) {
        strcpy(sql, "DELETE FROM " HIDDEN_DEFAULTS " WHERE creator = ");
        literal(sql, name);
        strcat(sql, " OR grantee = ");
        literal(sql, name);
        status = change(db, sql);
    }
    /* What the role granted rests on nothing now. */
    if (status == DB_OK) status = abandoned(db, 1);
    if (status == DB_OK && db->session_role && !strcmp(db->session_role, name)) {
        db_free(db, db->session_role);
        db->session_role = NULL;
        db->resolution_serial++;
    }
    return status;
}

/* Whether granting role to grantee would make a role contain itself. */
static int cycle(const struct db_auth_cache *c, const char *role, const char *grantee)
{
    ids_t ids;
    ids.count = 0;
    add_id(&ids, role);
    contained(c, &ids, 0);
    return has_id(&ids, grantee);
}

/* The identifiers whose privileges a grant by grantor draws on: the
 * session's, or with GRANTED BY CURRENT_ROLE the role's applicable ones.
 * They point into the cache: a reload calls for them again. */
static void grant_ids(db_t *db, const struct db_auth_cache *c, const db_grant_stmt_t *g, const char *grantor,
                      ids_t *ids)
{
    if (g->granted_by == 2) applicable_ids(c, grantor, ids);
    else session_ids(db, c, ids);
}

static db_status_t grant_roles(db_stmt_t *s, struct db_auth_cache *c)
{
    db_grant_stmt_t *g;
    db_t *db;
    char sql[600];
    const char *grantor;
    ids_t ids;
    size_t i, j, k;
    db_status_t status;
    db = s->db;
    g = s->grant;
    status = DB_OK;
    grantor = grantor_of(db, g->granted_by, &status);
    if (status != DB_OK) return status;
    grant_ids(db, c, g, grantor, &ids);
    for (i = 0; i < g->name_count; i++) {
        if (!find_role(c, g->names[i])) return db_fail(db, DB_NOT_FOUND, 0, "unknown role");
        if (!administers(c, &ids, g->names[i]))
            return db_fail(db, DB_DENIED, 0, "permission denied: granting a role needs its ADMIN OPTION");
    }
    for (i = 0; i < g->name_count && status == DB_OK; i++)
        for (j = 0; j < g->grantee_count && status == DB_OK; j++) {
            const auth_member_t *existing;
            if (cycle(c, g->names[i], g->grantees[j]))
                return db_fail(db, DB_CONSTRAINT, 0, "invalid grant operation: a role cannot contain itself");
            existing = NULL;
            for (k = 0; k < ds_vec_size(&c->members); k++) {
                const auth_member_t *m;
                m = (const auth_member_t *)ds_vec_at(&c->members, k);
                if (!strcmp(m->role, g->names[i]) && !strcmp(m->grantee, g->grantees[j]) &&
                    !strcmp(m->grantor, grantor)) existing = m;
            }
            if (existing && (existing->admin || !g->option)) continue;
            if (existing) {
                strcpy(sql, "UPDATE " HIDDEN_MEMBERS " SET admin = TRUE WHERE role = ");
                literal(sql, g->names[i]);
                strcat(sql, " AND grantee = ");
                literal(sql, g->grantees[j]);
                strcat(sql, " AND grantor = ");
                literal(sql, grantor);
            } else {
                strcpy(sql, "INSERT INTO " HIDDEN_MEMBERS " VALUES (");
                literal(sql, g->names[i]);
                strcat(sql, ", ");
                literal(sql, g->grantees[j]);
                strcat(sql, ", ");
                literal(sql, grantor);
                strcat(sql, g->option ? ", TRUE)" : ", FALSE)");
            }
            status = change(db, sql);
            if (status == DB_OK) status = load(db, &c);
        }
    return status;
}

/* Privileges a kind of object has. */
static int applicable(char kind)
{
    switch (kind) {
    case 'T': return PRIV_SELECT | PRIV_INSERT | PRIV_UPDATE | PRIV_DELETE | PRIV_REFERENCES | PRIV_TRIGGER;
    case 'S': case 'D': return PRIV_USAGE;
    case 'F': return PRIV_EXECUTE;
    case 'N': return PRIV_USAGE | PRIV_CREATE;
    default: return 0;
    }
}

static int column_privilege(int privilege)
{
    return privilege == PRIV_SELECT || privilege == PRIV_INSERT || privilege == PRIV_UPDATE ||
           privilege == PRIV_REFERENCES;
}

static db_status_t grant_one(db_t *db, struct db_auth_cache *c, const db_grant_stmt_t *g, const char *grantee,
                             const char *grantor, int privilege, const char *column)
{
    char sql[800];
    size_t i;
    const auth_grant_t *existing;
    existing = NULL;
    for (i = 0; i < ds_vec_size(&c->grants); i++) {
        const auth_grant_t *e;
        e = (const auth_grant_t *)ds_vec_at(&c->grants, i);
        if (e->privilege == privilege && !strcmp(e->object, g->object) && !strcmp(e->grantee, grantee) &&
            !strcmp(e->grantor, grantor) && same_text(e->column, column)) existing = e;
    }
    if (existing && (existing->grantable || !g->option)) return DB_OK;
    if (existing) {
        strcpy(sql, "UPDATE " HIDDEN_GRANTS " SET grantable = TRUE WHERE grantee = ");
        literal(sql, grantee);
        strcat(sql, " AND grantor = ");
        literal(sql, grantor);
        strcat(sql, " AND object = ");
        literal(sql, g->object);
        strcat(sql, " AND privilege = ");
        literal(sql, db_privilege_name(privilege));
        strcat(sql, column ? " AND col = " : " AND col IS NULL");
        if (column) literal(sql, column);
    } else {
        char kind[2];
        kind[0] = g->kind;
        kind[1] = '\0';
        strcpy(sql, "INSERT INTO " HIDDEN_GRANTS " VALUES (");
        literal(sql, grantee);
        strcat(sql, ", ");
        literal(sql, grantor);
        strcat(sql, ", ");
        literal(sql, kind);
        strcat(sql, ", ");
        literal(sql, g->object);
        strcat(sql, ", ");
        literal(sql, column);
        strcat(sql, ", ");
        literal(sql, db_privilege_name(privilege));
        strcat(sql, g->option ? ", TRUE)" : ", FALSE)");
    }
    return change(db, sql);
}

static db_status_t check_columns(db_t *db, const db_grant_stmt_t *g, size_t i)
{
    db_table_t **found;
    const char *key;
    size_t j, k;
    key = g->object;
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    for (j = 0; found && j < g->column_counts[i]; j++) {
        for (k = 0; k < ds_vec_size(&(*found)->columns); k++)
            if (!strcmp(((db_column_t *)ds_vec_at(&(*found)->columns, k))->name, g->columns[i][j])) break;
        if (k == ds_vec_size(&(*found)->columns)) return db_fail(db, DB_NOT_FOUND, 0, "unknown column");
    }
    return DB_OK;
}

static db_status_t grant_privileges(db_stmt_t *s, struct db_auth_cache *c)
{
    db_grant_stmt_t *g;
    db_t *db;
    const char *grantor;
    ids_t ids;
    size_t i, j, k;
    int privilege, any;
    db_status_t status;
    db = s->db;
    g = s->grant;
    status = DB_OK;
    grantor = grantor_of(db, g->granted_by, &status);
    if (status != DB_OK) return status;
    grant_ids(db, c, g, grantor, &ids);
    any = 0;
    for (i = 0; i < g->count && status == DB_OK; i++) {
        privilege = g->privileges[i];
        if (!(applicable(g->kind) & privilege))
            return db_fail(db, DB_CONSTRAINT, 0, "invalid grant operation: the privilege does not apply to the object");
        if (g->column_counts[i] && !column_privilege(privilege))
            return db_fail(db, DB_CONSTRAINT, 0, "invalid grant operation: the privilege has no columns");
        status = check_columns(db, g, i);
        if (status != DB_OK) return status;
        for (k = 0; k < g->column_counts[i]; k++)
            if (!holds(db, c, &ids, g->object, g->columns[i][k], privilege, 1))
                return denied(db, g->object, g->columns[i][k], privilege, grantor);
        if (!g->column_counts[i] && !holds(db, c, &ids, g->object, NULL, privilege, 1)) {
            /* ALL PRIVILEGES grants those the grantor may grant. */
            if (g->all) continue;
            return denied(db, g->object, NULL, privilege, grantor);
        }
        any = 1;
    }
    if (!any) return denied(db, g->object, NULL, g->count ? g->privileges[0] : PRIV_SELECT, grantor);
    for (i = 0; i < g->count && status == DB_OK; i++) {
        privilege = g->privileges[i];
        if (!g->column_counts[i] && !holds(db, c, &ids, g->object, NULL, privilege, 1)) continue;
        for (j = 0; j < g->grantee_count && status == DB_OK; j++) {
            if (!g->column_counts[i]) status = grant_one(db, c, g, g->grantees[j], grantor, privilege, NULL);
            for (k = 0; k < g->column_counts[i] && status == DB_OK; k++)
                status = grant_one(db, c, g, g->grantees[j], grantor, privilege, g->columns[i][k]);
            if (status == DB_OK) status = load(db, &c);
            if (status == DB_OK) grant_ids(db, c, g, grantor, &ids);
        }
    }
    return status;
}

/* Whether a grant of privilege on object and column covers what g grants
 * with its grant option: the same column, or the object itself. */
static int covers(const auth_grant_t *holder, const auth_grant_t *g)
{
    return holder->grantable && holder->privilege == g->privilege && !strcmp(holder->object, g->object) &&
           (!holder->column || (g->column && !strcmp(holder->column, g->column)));
}

/* Which grants still rest on the object's owner (12.7): a grant is
 * supported when its grantor owns the object, is the database owner, or
 * holds the privilege WITH GRANT OPTION through a supported grant to one
 * of its applicable identifiers. A cycle of grants supports nothing. The
 * same for role authorizations, which rest on ADMIN OPTION. */
static db_status_t supported(db_t *db, struct db_auth_cache *c, unsigned char **grants, unsigned char **members)
{
    ids_t ids;
    size_t i, j;
    int grew;
    *grants = (unsigned char *)db_calloc(db, ds_vec_size(&c->grants) + 1, 1);
    *members = (unsigned char *)db_calloc(db, ds_vec_size(&c->members) + 1, 1);
    if (!*grants || !*members) {
        db_free(db, *grants);
        db_free(db, *members);
        return db_alloc_error(db);
    }
    do {
        grew = 0;
        for (i = 0; i < ds_vec_size(&c->grants); i++) {
            auth_grant_t *g;
            if ((*grants)[i]) continue;
            g = (auth_grant_t *)ds_vec_at(&c->grants, i);
            applicable_ids(c, g->grantor, &ids);
            if (has_id(&ids, OWNER) || has_id(&ids, owner_of(db, g->object))) (*grants)[i] = 1;
            for (j = 0; j < ds_vec_size(&c->grants) && !(*grants)[i]; j++) {
                auth_grant_t *h;
                h = (auth_grant_t *)ds_vec_at(&c->grants, j);
                if ((*grants)[j] && covers(h, g) && has_id(&ids, h->grantee)) (*grants)[i] = 1;
            }
            grew |= (*grants)[i];
        }
        for (i = 0; i < ds_vec_size(&c->members); i++) {
            auth_member_t *m;
            if ((*members)[i]) continue;
            m = (auth_member_t *)ds_vec_at(&c->members, i);
            applicable_ids(c, m->grantor, &ids);
            if (!strcmp(m->grantor, "_SYSTEM") || has_id(&ids, OWNER)) (*members)[i] = 1;
            for (j = 0; j < ds_vec_size(&c->members) && !(*members)[i]; j++) {
                auth_member_t *h;
                h = (auth_member_t *)ds_vec_at(&c->members, j);
                if ((*members)[j] && h->admin && !strcmp(h->role, m->role) && has_id(&ids, h->grantee))
                    (*members)[i] = 1;
            }
            grew |= (*members)[i];
        }
    } while (grew);
    return DB_OK;
}

/* After a revocation: grants and role authorizations left unsupported
 * are abandoned. RESTRICT refuses to leave any; CASCADE revokes them. */
static db_status_t abandoned(db_t *db, int cascade)
{
    struct db_auth_cache *c;
    unsigned char *grants = NULL, *members = NULL;
    char sql[800];
    size_t i;
    db_status_t status;
    status = load(db, &c);
    if (status == DB_OK) status = supported(db, c, &grants, &members);
    if (status != DB_OK) return status;
    for (i = 0; i < ds_vec_size(&c->grants) && status == DB_OK; i++) {
        auth_grant_t *g;
        if (grants[i]) continue;
        if (!cascade) {
            status = db_fail(db, DB_CONSTRAINT, 0, "dependent privileges exist; use REVOKE ... CASCADE");
            break;
        }
        g = (auth_grant_t *)ds_vec_at(&c->grants, i);
        strcpy(sql, "DELETE FROM " HIDDEN_GRANTS " WHERE grantee = ");
        literal(sql, g->grantee);
        strcat(sql, " AND grantor = ");
        literal(sql, g->grantor);
        strcat(sql, " AND object = ");
        literal(sql, g->object);
        strcat(sql, " AND privilege = ");
        literal(sql, db_privilege_name(g->privilege));
        strcat(sql, g->column ? " AND col = " : " AND col IS NULL");
        if (g->column) literal(sql, g->column);
        status = internal(db, sql, NULL, NULL);
    }
    for (i = 0; i < ds_vec_size(&c->members) && status == DB_OK; i++) {
        auth_member_t *m;
        if (members[i]) continue;
        if (!cascade) {
            status = db_fail(db, DB_CONSTRAINT, 0, "dependent role authorizations exist; use REVOKE ... CASCADE");
            break;
        }
        m = (auth_member_t *)ds_vec_at(&c->members, i);
        strcpy(sql, "DELETE FROM " HIDDEN_MEMBERS " WHERE role = ");
        literal(sql, m->role);
        strcat(sql, " AND grantee = ");
        literal(sql, m->grantee);
        strcat(sql, " AND grantor = ");
        literal(sql, m->grantor);
        status = internal(db, sql, NULL, NULL);
    }
    db_free(db, grants);
    db_free(db, members);
    db_auth_changed(db);
    return status;
}

static db_status_t revoke(db_stmt_t *s)
{
    db_grant_stmt_t *g;
    db_t *db;
    char sql[1000];
    const char *grantor;
    size_t i, j, k;
    db_status_t status;
    db = s->db;
    g = s->grant;
    status = DB_OK;
    grantor = grantor_of(db, g->granted_by, &status);
    if (status != DB_OK) return status;
    for (i = 0; i < (g->roles ? g->name_count : g->count) && status == DB_OK; i++)
        for (j = 0; j < g->grantee_count && status == DB_OK; j++) {
            if (g->roles) {
                strcpy(sql, g->option ? "UPDATE " HIDDEN_MEMBERS " SET admin = FALSE WHERE role = " :
                       "DELETE FROM " HIDDEN_MEMBERS " WHERE role = ");
                literal(sql, g->names[i]);
                strcat(sql, " AND grantee = ");
                literal(sql, g->grantees[j]);
                strcat(sql, " AND grantor = ");
                literal(sql, grantor);
                status = change(db, sql);
                continue;
            }
            if (!(applicable(g->kind) & g->privileges[i])) {
                if (g->all) continue;
                return db_fail(db, DB_CONSTRAINT, 0, "invalid grant operation: the privilege does not apply to the object");
            }
            for (k = 0; k < (g->column_counts[i] ? g->column_counts[i] : 1) && status == DB_OK; k++) {
                strcpy(sql, g->option ? "UPDATE " HIDDEN_GRANTS " SET grantable = FALSE WHERE grantee = " :
                       "DELETE FROM " HIDDEN_GRANTS " WHERE grantee = ");
                literal(sql, g->grantees[j]);
                strcat(sql, " AND grantor = ");
                literal(sql, grantor);
                strcat(sql, " AND object = ");
                literal(sql, g->object);
                strcat(sql, " AND privilege = ");
                literal(sql, db_privilege_name(g->privileges[i]));
                /* The object's privilege goes with its columns'. */
                if (g->column_counts[i]) {
                    strcat(sql, " AND col = ");
                    literal(sql, g->columns[i][k]);
                }
                status = change(db, sql);
            }
        }
    if (status == DB_OK) status = abandoned(db, g->cascade);
    return status;
}

/* Whether the catalog entry t is an object ON ALL ... IN SCHEMA names:
 * of the statement's kind, in one of its schemas (public's keys have no
 * schema), and not an overload's second entry (name#2: the routine's
 * grants cover its overloads). */
static int in_schemas(const db_grant_stmt_t *g, const db_table_t *t)
{
    size_t i, n, size;
    if (t->temporary || t->name[0] == '.' || t->info || db_history_name(t->name) || db_is_schema(t) ||
        db_is_trigger(t) || db_is_assertion(t) || db_is_module(t) || db_is_domain(t))
        return 0;
    if (g->kind == 'T' && (t->sequence || db_is_function(t))) return 0;
    if (g->kind == 'S' && !t->sequence) return 0;
    if (g->kind == 'F') {
        if (!db_is_function(t)) return 0;
        if (g->routines == 1 && db_is_procedure(t)) return 0;
        if (g->routines == 2 && !db_is_procedure(t)) return 0;
        size = strlen(t->name);
        while (size && t->name[size - 1] >= '0' && t->name[size - 1] <= '9') size--;
        if (size > 1 && size < strlen(t->name) && t->name[size - 1] == '#') return 0;
    }
    n = db_schema_length(t->name);
    for (i = 0; i < g->schema_count; i++) {
        if (!strcmp(g->schemas[i], "public.") ? !n : n + 1 == strlen(g->schemas[i]) &&
            !strncmp(t->name, g->schemas[i], n + 1))
            return 1;
    }
    return 0;
}

static int compare_keys(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* GRANT or REVOKE ... ON ALL ... IN SCHEMA: the statement for each such
 * object there now, in the order of their names; all or nothing. */
static db_status_t each_in_schemas(db_stmt_t *s, struct db_auth_cache *c)
{
    db_grant_stmt_t *g;
    db_t *db;
    char **keys, *saved;
    const void *key;
    void *value;
    size_t cursor, count, n, i;
    db_status_t status;
    db = s->db;
    g = s->grant;
    count = 0;
    cursor = 0;
    while (ds_rh_map_next(&db->catalog, &cursor, &key, &value))
        if (in_schemas(g, *(db_table_t **)value)) count++;
    if (!count) return DB_OK;
    /* The keys first: a grant may create the table that keeps them. */
    keys = (char **)db_calloc(db, count, sizeof(char *));
    if (!keys) return db_alloc_error(db);
    status = DB_OK;
    n = 0;
    cursor = 0;
    while (status == DB_OK && n < count && ds_rh_map_next(&db->catalog, &cursor, &key, &value)) {
        db_table_t *t;
        t = *(db_table_t **)value;
        if (!in_schemas(g, t)) continue;
        keys[n] = db_copy(db, t->name, strlen(t->name));
        if (!keys[n++]) status = db_alloc_error(db);
    }
    if (status == DB_OK) qsort(keys, n, sizeof(char *), compare_keys);
    saved = g->object;
    for (i = 0; i < n && status == DB_OK; i++) {
        g->object = keys[i];
        status = g->action == AUTH_GRANT ? grant_privileges(s, c) : revoke(s);
        if (status == DB_OK) status = load(db, &c);
    }
    g->object = saved;
    for (i = 0; i < n; i++) db_free(db, keys[i]);
    db_free(db, keys);
    return status;
}

/* ALTER DEFAULT PRIVILEGES: for each role (the session's user when none
 * is named), which the session must be or hold (the database owner may
 * name any), and each schema or none, the defaults GRANT adds and REVOKE
 * takes away (GRANT OPTION FOR: their grant option). */
static db_status_t alter_defaults(db_stmt_t *s, struct db_auth_cache *c)
{
    db_grant_stmt_t *g;
    db_t *db;
    char sql[1000];
    const char *creator;
    ids_t ids;
    size_t r, k, i, j, roles, schemas;
    db_status_t status;
    db = s->db;
    g = s->grant;
    status = DB_OK;
    if (!hidden_exists(db, ".default_grants"))
        status = internal(db, "CREATE TABLE " HIDDEN_DEFAULTS " (creator VARCHAR(63), schema_key VARCHAR(64), "
                          "kind VARCHAR(1), grantee VARCHAR(63), privilege VARCHAR(10), grantable BOOLEAN)",
                          NULL, NULL);
    if (status != DB_OK) return status;
    session_ids(db, c, &ids);
    roles = g->name_count ? g->name_count : 1;
    schemas = g->schema_count ? g->schema_count : 1;
    for (i = 0; i < g->count; i++)
        if (!(applicable(g->kind) & g->privileges[i]) && !g->all)
            return db_fail(db, DB_CONSTRAINT, 0, "invalid grant operation: the privilege does not apply to the object");
    for (r = 0; r < roles && status == DB_OK; r++) {
        creator = g->name_count ? g->names[r] : db_current_user(db);
        if (!db_is_owner_user(db_current_user(db)) && !has_id(&ids, creator))
            return db_fail(db, DB_DENIED, 0, "permission denied: default privileges are set for oneself or a role "
                           "one holds");
        for (k = 0; k < schemas && status == DB_OK; k++)
            for (i = 0; i < g->count && status == DB_OK; i++) {
                if (!(applicable(g->kind) & g->privileges[i])) continue;
                for (j = 0; j < g->grantee_count && status == DB_OK; j++) {
                    char kind[2];
                    const auth_default_t *existing;
                    size_t e;
                    existing = NULL;
                    for (e = 0; e < ds_vec_size(&c->defaults); e++) {
                        const auth_default_t *d;
                        d = (const auth_default_t *)ds_vec_at(&c->defaults, e);
                        if (d->kind == g->kind && d->privilege == g->privileges[i] && !strcmp(d->creator, creator) &&
                            !strcmp(d->grantee, g->grantees[j]) &&
                            same_text(d->schema, g->schema_count ? g->schemas[k] : NULL)) existing = d;
                    }
                    kind[0] = g->kind;
                    kind[1] = '\0';
                    if (g->action == AUTH_GRANT) {
                        if (existing && (existing->grantable || !g->option)) continue;
                        if (existing) strcpy(sql, "UPDATE " HIDDEN_DEFAULTS " SET grantable = TRUE WHERE creator = ");
                        else {
                            strcpy(sql, "INSERT INTO " HIDDEN_DEFAULTS " VALUES (");
                            literal(sql, creator);
                            strcat(sql, ", ");
                            literal(sql, g->schema_count ? g->schemas[k] : NULL);
                            strcat(sql, ", ");
                            literal(sql, kind);
                            strcat(sql, ", ");
                            literal(sql, g->grantees[j]);
                            strcat(sql, ", ");
                            literal(sql, db_privilege_name(g->privileges[i]));
                            strcat(sql, g->option ? ", TRUE)" : ", FALSE)");
                            status = change(db, sql);
                            if (status == DB_OK) status = load(db, &c);
                            continue;
                        }
                    } else {
                        if (!existing) continue;
                        strcpy(sql, g->option ? "UPDATE " HIDDEN_DEFAULTS " SET grantable = FALSE WHERE creator = " :
                               "DELETE FROM " HIDDEN_DEFAULTS " WHERE creator = ");
                    }
                    literal(sql, creator);
                    strcat(sql, g->schema_count ? " AND schema_key = " : " AND schema_key IS NULL");
                    if (g->schema_count) literal(sql, g->schemas[k]);
                    strcat(sql, " AND kind = ");
                    literal(sql, kind);
                    strcat(sql, " AND grantee = ");
                    literal(sql, g->grantees[j]);
                    strcat(sql, " AND privilege = ");
                    literal(sql, db_privilege_name(g->privileges[i]));
                    status = change(db, sql);
                    if (status == DB_OK) status = load(db, &c);
                }
            }
    }
    return status;
}

int db_auth_defaults_present(db_t *db)
{
    return hidden_exists(db, ".default_grants");
}

db_status_t db_auth_each_default(db_t *db, db_auth_default_row_t row, void *user)
{
    struct db_auth_cache *c;
    size_t i;
    db_status_t status;
    if (!hidden_exists(db, ".default_grants")) return DB_OK;
    status = load(db, &c);
    for (i = 0; status == DB_OK && i < ds_vec_size(&c->defaults); i++) {
        const auth_default_t *d;
        d = (const auth_default_t *)ds_vec_at(&c->defaults, i);
        status = row(db, user, d->creator, d->schema, d->kind, d->grantee, db_privilege_name(d->privilege),
                     d->grantable);
    }
    return status;
}

/* After key, of kind ('T', 'S', 'F', 'D' or 'N'), was created: the
 * default privileges its creator (the session's user or role) set for
 * such objects, everywhere or in its schema, granted by the creator. */
db_status_t db_auth_defaults_apply(db_t *db, const char *key, char kind)
{
    struct db_auth_cache *c;
    db_grant_stmt_t g;
    char schema[70];
    size_t i, n;
    db_status_t status;
    if (!hidden_exists(db, ".default_grants")) return DB_OK;
    status = load(db, &c);
    if (status != DB_OK || !ds_vec_size(&c->defaults)) return status;
    n = db_schema_length(key);
    if (kind == 'N' || n > 63) schema[0] = '\0';
    else if (!n) strcpy(schema, "public.");
    else {
        memcpy(schema, key, n + 1);
        schema[n + 1] = '\0';
    }
    status = ensure_tables(db);
    memset(&g, 0, sizeof(g));
    g.kind = kind;
    g.object = (char *)key;
    for (i = 0; status == DB_OK && i < ds_vec_size(&c->defaults); i++) {
        const auth_default_t *d;
        char *grantee, *creator;
        int privilege;
        d = (const auth_default_t *)ds_vec_at(&c->defaults, i);
        if (d->kind != kind || (d->schema && strcmp(d->schema, schema))) continue;
        if (strcmp(d->creator, db_current_user(db)) && (!db->session_role || strcmp(d->creator, db->session_role)))
            continue;
        g.option = d->grantable;
        /* grant_one reloads the cache: the entry's text first. */
        grantee = db_copy(db, d->grantee, strlen(d->grantee));
        creator = db_copy(db, d->creator, strlen(d->creator));
        privilege = d->privilege;
        if (!grantee || !creator) status = db_alloc_error(db);
        if (status == DB_OK) status = grant_one(db, c, &g, grantee, creator, privilege, NULL);
        db_free(db, grantee);
        db_free(db, creator);
        if (status == DB_OK) status = load(db, &c);
    }
    return status;
}

/* GRANT, REVOKE, CREATE ROLE and DROP ROLE: all or nothing, in the
 * transaction or in one of their own. */
db_status_t db_authorization(db_stmt_t *s)
{
    struct db_auth_cache *c = NULL;
    db_t *db;
    size_t mark;
    int implicit;
    db_status_t status;
    db = s->db;
    if (db->read_only || (!db->transaction && (db->next_access_mode ? db->next_access_mode == 1 : db->session_read_only)))
        return db_fail(db, DB_STATE, 0, "cannot write in a READ ONLY transaction");
    mark = ds_vec_size(&db->journal);
    implicit = !db->transaction;
    if (implicit) {
        db->transaction = 1;
        db->pinned = db->doomed = 0;
    }
    status = ensure_tables(db);
    if (status == DB_OK) status = load(db, &c);
    if (status == DB_OK) {
        switch (s->grant->action) {
        case AUTH_CREATE_ROLE: status = create_role(s, c); break;
        case AUTH_DROP_ROLE: status = drop_role(s, c); break;
        case AUTH_CHECK_ROLE: {
            /* ALTER ROLE: CURRENT_USER and SESSION_USER are the user,
             * CURRENT_ROLE the role; the owner is a role here. */
            const char *name;
            name = s->grant->names[0];
            if (s->grant->current == 2) name = db->session_role;
            else if (s->grant->current) name = db_current_user(db);
            if (!name) status = db_fail(s->db, DB_NOT_FOUND, 0, "no current role");
            else if (find_role(c, name) || db_is_owner_user(name)) status = apply_login(db, s->grant, name, 0);
            else status = s->grant->if_exists ? DB_OK : db_fail(s->db, DB_NOT_FOUND, 0, "unknown role");
            break;
        }
        case AUTH_GRANT:
            status = s->grant->defaults ? alter_defaults(s, c) : s->grant->roles ? grant_roles(s, c) :
                     s->grant->schema_count ? each_in_schemas(s, c) : grant_privileges(s, c);
            break;
        default:
            status = s->grant->defaults ? alter_defaults(s, c) : s->grant->schema_count ? each_in_schemas(s, c) :
                     revoke(s);
            break;
        }
    }
    if (implicit) {
        db->transaction = 0;
        if (status == DB_OK) status = db_finish_transaction(db);
    }
    if (status != DB_OK) db_undo_to(db, mark);
    db_auth_changed(db);
    return status;
}

/* ---- objects that go away ----------------------------------------------- */

int db_auth_present(db_t *db)
{
    return hidden_exists(db, ".grants");
}

/* DROP removes an object's privileges; DROP COLUMN a column's; renaming
 * carries them along. new_name NULL drops. */
db_status_t db_auth_rename(db_t *db, const char *object, const char *column, const char *new_name)
{
    char sql[600];
    if (!hidden_exists(db, ".grants") || db->internal_auth) return DB_OK;
    if (new_name) {
        strcpy(sql, column ? "UPDATE " HIDDEN_GRANTS " SET col = " : "UPDATE " HIDDEN_GRANTS " SET object = ");
        literal(sql, new_name);
        strcat(sql, " WHERE object = ");
    } else strcpy(sql, "DELETE FROM " HIDDEN_GRANTS " WHERE object = ");
    literal(sql, object);
    if (column) {
        strcat(sql, " AND col = ");
        literal(sql, column);
    }
    return change(db, sql);
}

/* ---- information_schema ------------------------------------------------- */

/* Rows of the privilege views (5.x of SQL:2023 Part 11): each grant the
 * session may see, that is made to or by one of its identifiers. */
db_status_t db_auth_each_grant(db_t *db, db_auth_grant_row_t row, void *user)
{
    struct db_auth_cache *c;
    ids_t ids;
    size_t i;
    db_status_t status;
    int all;
    status = load(db, &c);
    if (status != DB_OK) return status;
    session_ids(db, c, &ids);
    all = db_is_owner_user(db_current_user(db));
    for (i = 0; i < ds_vec_size(&c->grants) && status == DB_OK; i++) {
        const auth_grant_t *g;
        g = (const auth_grant_t *)ds_vec_at(&c->grants, i);
        if (!all && !has_id(&ids, g->grantee) && !has_id(&ids, g->grantor)) continue;
        status = row(db, user, g->grantor, g->grantee, g->kind, g->object, g->column,
                     db_privilege_name(g->privilege), g->grantable);
    }
    return status;
}

/* Whether information_schema shows the session the object keyed key:
 * all of them to the database owner, to others what they own or hold a
 * privilege on, and their temporary tables. */
int db_auth_visible(db_t *db, const db_table_t *t)
{
    struct db_auth_cache *c;
    ids_t ids;
    size_t i;
    if (db_is_owner_user(db_current_user(db)) || t->temporary) return 1;
    if (load(db, &c) != DB_OK) {
        db_clear_error(db);
        return 0;
    }
    session_ids(db, c, &ids);
    if (has_id(&ids, owner_of(db, t->name))) return 1;
    for (i = 0; i < ds_vec_size(&c->grants); i++) {
        auth_grant_t *g;
        g = (auth_grant_t *)ds_vec_at(&c->grants, i);
        if (!strcmp(g->object, t->name) && has_id(&ids, g->grantee)) return 1;
    }
    return 0;
}

/* Rows of the role views: kind 0 applicable roles, 1 enabled roles, 2
 * administrable role authorizations. */
db_status_t db_auth_each_role(db_t *db, int kind, db_auth_role_row_t row, void *user)
{
    struct db_auth_cache *c;
    ids_t ids;
    size_t i;
    db_status_t status;
    status = load(db, &c);
    if (status != DB_OK) return status;
    if (kind == 1) {
        session_ids(db, c, &ids);
        for (i = 2; i < ids.count && status == DB_OK; i++) status = row(db, user, NULL, ids.id[i], 0);
        return status;
    }
    applicable_ids(c, db_current_user(db), &ids);
    for (i = 0; i < ds_vec_size(&c->members) && status == DB_OK; i++) {
        const auth_member_t *m;
        m = (const auth_member_t *)ds_vec_at(&c->members, i);
        if (!has_id(&ids, m->grantee) || (kind == 2 && !m->admin)) continue;
        status = row(db, user, m->grantee, m->role, m->admin);
    }
    return status;
}
