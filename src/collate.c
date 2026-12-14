#include "internal.h"
#include <stdio.h>

/* Collations (SQL:2023 F690). Five built in: UCS_BASIC, the default,
 * compares code points; NOCASE folds case; NOACCENT folds case and drops
 * accents; RTRIM ignores trailing spaces; UNICODE orders letters, then
 * accents, then case, lowercase first (string.c compares and hashes
 * under them). Other engines' names for the same comparisons are
 * accepted. CREATE COLLATION gives one of them a name of its own, from an
 * existing collation or from PostgreSQL's ICU locale; the names live in
 * the hidden table ".collations" with the collation they stand for. */

#define HIDDEN_COLLATIONS "\".collations\""

static const char *const canonical[DB_COLLATIONS] = { "UCS_BASIC", "NOCASE", "NOACCENT", "RTRIM", "UNICODE" };

static const struct { const char *name; int collation; } aliases[] = {
    { "ucs_basic", DB_COLLATE_DEFAULT }, { "c", DB_COLLATE_DEFAULT }, { "posix", DB_COLLATE_DEFAULT },
    { "binary", DB_COLLATE_DEFAULT }, { "default", DB_COLLATE_DEFAULT }, { "sql_text", DB_COLLATE_DEFAULT },
    { "utf8mb4_bin", DB_COLLATE_DEFAULT }, { "utf8_bin", DB_COLLATE_DEFAULT }, { "ucs_basic", DB_COLLATE_DEFAULT },
    { "nocase", DB_COLLATE_NOCASE }, { "case_insensitive", DB_COLLATE_NOCASE },
    { "unicode_ci", DB_COLLATE_NOCASE }, { "und-u-ks-level2", DB_COLLATE_NOCASE },
    { "utf8mb4_0900_as_ci", DB_COLLATE_NOCASE }, { "sql_latin1_general_cp1_ci_as", DB_COLLATE_NOCASE },
    { "latin1_general_ci_as", DB_COLLATE_NOCASE },
    { "noaccent", DB_COLLATE_NOACCENT }, { "unicode_ci_ai", DB_COLLATE_NOACCENT },
    { "und-u-ks-level1", DB_COLLATE_NOACCENT }, { "utf8mb4_0900_ai_ci", DB_COLLATE_NOACCENT },
    { "utf8mb4_general_ci", DB_COLLATE_NOACCENT }, { "utf8mb4_unicode_ci", DB_COLLATE_NOACCENT },
    { "utf8_general_ci", DB_COLLATE_NOACCENT }, { "sql_latin1_general_cp1_ci_ai", DB_COLLATE_NOACCENT },
    { "latin1_general_ci_ai", DB_COLLATE_NOACCENT },
    { "rtrim", DB_COLLATE_RTRIM },
    { "unicode", DB_COLLATE_UNICODE }, { "und", DB_COLLATE_UNICODE }, { "und-x-icu", DB_COLLATE_UNICODE },
    { "und-u-ks-level3", DB_COLLATE_UNICODE }
};

const char *db_collation_name(int collation)
{
    collation &= 0x7F;
    return collation >= 0 && collation < DB_COLLATIONS ? canonical[collation] : canonical[0];
}

static int lower_ascii_char(int c)
{
    return c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c;
}

static int same_name(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (lower_ascii_char((unsigned char)*a) != lower_ascii_char((unsigned char)*b)) return 0;
    return !*a && !*b;
}

static int ends_with(const char *name, size_t n, const char *suffix)
{
    size_t k;
    k = strlen(suffix);
    return n > k && same_name(name + n - k, suffix);
}

/* A built-in collation by any of its names, or -1. MySQL's names are
 * charset_language_suffix: _bin and _cs compare code points, _as_ci
 * folds case, any other _ci folds case and accents. */
int db_collation_builtin(const char *name)
{
    static const char *const charsets[] = {
        "utf8mb4_", "utf8mb3_", "utf8_", "latin1_", "latin2_", "ascii_", "ucs2_", "utf16_", "utf16le_",
        "utf32_", "cp1250_", "cp1251_", "cp1252_", "cp850_", "greek_", "hebrew_", "koi8r_", "big5_", "gbk_",
        "sjis_", "euckr_"
    };
    size_t i, n, k;
    for (i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++)
        if (same_name(name, aliases[i].name)) return aliases[i].collation;
    n = strlen(name);
    for (i = 0; i < sizeof(charsets) / sizeof(charsets[0]); i++) {
        k = strlen(charsets[i]);
        if (n <= k) continue;
        for (k = 0; charsets[i][k] && lower_ascii_char((unsigned char)name[k]) == charsets[i][k]; k++) {}
        if (charsets[i][k]) continue;
        if (ends_with(name, n, "_bin") || ends_with(name, n, "_cs")) return DB_COLLATE_DEFAULT;
        if (ends_with(name, n, "_as_ci")) return DB_COLLATE_NOCASE;
        if (ends_with(name, n, "_ci")) return DB_COLLATE_NOACCENT;
    }
    return -1;
}

static db_table_t *hidden(db_t *db)
{
    db_table_t **found;
    const char *key;
    key = ".collations";
    found = (db_table_t **)ds_rh_map_get(&db->catalog, &key);
    return found ? *found : NULL;
}

/* A collation CREATE COLLATION named, or -1. */
typedef struct {
    const char *name;
    int found;
} paged_lookup_t;

static db_status_t paged_row(db_t *db, const db_batch_t *batch, size_t r, void *user)
{
    paged_lookup_t *look;
    const db_vector_t *names, *values;
    (void)db;
    look = (paged_lookup_t *)user;
    names = &batch->columns[0];
    values = &batch->columns[1];
    if (names->valid[r] && values->valid[r] && names->texts[r].size == strlen(look->name) &&
        !memcmp(names->texts[r].data, look->name, strlen(look->name)))
        look->found = (int)values->integers[r];
    return DB_OK;
}

static int created(db_t *db, const char *name)
{
    db_table_t *t;
    db_row_slot_t *slot;
    size_t i;
    t = hidden(db);
    if (!t) return -1;
    if (t->disk) {
        /* A paged store reads its rows through a query. */
        paged_lookup_t look;
        db_error_t saved;
        look.name = name;
        look.found = -1;
        saved = db->error;
        if (db_sql_run(db, "SELECT name, collation FROM \".collations\"", 1, paged_row, &look) != DB_OK) look.found = -1;
        db->error = saved;
        return look.found;
    }
    for (i = 0; i < ds_vec_size(&t->rows); i++) {
        slot = db_slot(t, i);
        if (!slot->stored || slot->stored[0].type != DB_TEXT || slot->stored[1].type != DB_INTEGER) continue;
        if (slot->stored[0].u.basic.text.size == strlen(name) &&
            !memcmp(slot->stored[0].u.basic.text.data, name, strlen(name)))
            return (int)slot->stored[1].u.basic.integer;
    }
    return -1;
}

int db_collation_find(db_t *db, const char *name)
{
    int collation;
    collation = created(db, name);
    return collation >= 0 && collation < DB_COLLATIONS ? collation : db_collation_builtin(name);
}

/* PostgreSQL's CREATE COLLATION name (LOCALE = '...', ...): the ICU
 * locales a collation here can stand for. */
int db_collation_locale(const char *locale, int deterministic)
{
    int collation;
    collation = db_collation_builtin(locale);
    if (collation < 0 && (same_name(locale, "en-us") || same_name(locale, "en_us") || same_name(locale, "en") ||
                          same_name(locale, "en-us-x-icu") || same_name(locale, "en_us.utf8") ||
                          same_name(locale, "en_us.utf-8")))
        collation = DB_COLLATE_UNICODE;
    if (collation < 0 && (same_name(locale, "und-u-ks-level2-kc-false") || same_name(locale, "@colstrength=secondary") ||
                          same_name(locale, "und@colstrength=secondary")))
        collation = DB_COLLATE_NOCASE;
    if (collation < 0 && (same_name(locale, "und@colstrength=primary") || same_name(locale, "@colstrength=primary")))
        collation = DB_COLLATE_NOACCENT;
    /* A deterministic collation tells equal-looking strings apart. */
    if (collation >= 0 && deterministic && (collation == DB_COLLATE_NOCASE || collation == DB_COLLATE_NOACCENT))
        collation = DB_COLLATE_UNICODE;
    return collation;
}

/* CREATE COLLATION [IF NOT EXISTS] name ... and DROP COLLATION [IF
 * EXISTS] name: s->collation_action 1 or 2, the collation in
 * s->collation_base. */
db_status_t db_collation_statement(db_stmt_t *s)
{
    db_t *db;
    db_sql_text_t b;
    char number[16];
    const char *name;
    db = s->db;
    name = s->table_name;
    if (s->collation_action == 1) {
        if (db_collation_builtin(name) >= 0 || created(db, name) >= 0)
            return s->if_not_exists ? DB_OK : db_fail_state(db, "42710", DB_CONSTRAINT, 0, "collation already exists");
        if (!hidden(db)) {
            db_status_t status;
            status = db_sql_run(db, "CREATE TABLE " HIDDEN_COLLATIONS " (name VARCHAR(128) PRIMARY KEY, "
                                "collation INTEGER NOT NULL)", 1, NULL, NULL);
            if (status != DB_OK) return status;
        }
        memset(&b, 0, sizeof(b));
        b.db = db;
        db_sql_put(&b, "INSERT INTO " HIDDEN_COLLATIONS " VALUES (");
        db_sql_quoted(&b, name, '\'');
        sprintf(number, ", %d)", s->collation_base);
        db_sql_put(&b, number);
        return db_sql_run_text(db, &b, 1, NULL, NULL);
    }
    if (db_collation_builtin(name) >= 0)
        return db_fail(db, DB_DENIED, 0, "a built-in collation cannot be dropped");
    if (created(db, name) < 0)
        return s->if_exists ? DB_OK : db_fail_state(db, "42704", DB_NOT_FOUND, 0, "unknown collation");
    memset(&b, 0, sizeof(b));
    b.db = db;
    db_sql_put(&b, "DELETE FROM " HIDDEN_COLLATIONS " WHERE name = ");
    db_sql_quoted(&b, name, '\'');
    return db_sql_run_text(db, &b, 1, NULL, NULL);
}

/* information_schema.collations: the built-in collations, then the
 * created ones, each with its name and PAD attribute. */
size_t db_collation_count(db_t *db)
{
    db_table_t *t;
    t = hidden(db);
    return DB_COLLATIONS + (t ? ds_vec_size(&t->rows) : 0);
}

/* The i-th collation's name and collation: 0 when the slot is empty. */
int db_collation_entry(db_t *db, size_t i, const char **name, size_t *size, int *collation)
{
    db_table_t *t;
    db_row_slot_t *slot;
    if (i < DB_COLLATIONS) {
        *name = canonical[i];
        *size = strlen(canonical[i]);
        *collation = (int)i;
        return 1;
    }
    t = hidden(db);
    if (!t || t->disk || i - DB_COLLATIONS >= ds_vec_size(&t->rows)) return 0;
    slot = db_slot(t, i - DB_COLLATIONS);
    if (!slot->stored || slot->stored[0].type != DB_TEXT) return 0;
    *name = slot->stored[0].u.basic.text.data;
    *size = slot->stored[0].u.basic.text.size;
    *collation = (int)slot->stored[1].u.basic.integer;
    return 1;
}
