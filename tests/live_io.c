/* Interrupt every observed storage boundary on a dedicated local database. */
#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "live_io.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

enum fault { COUNT, FAIL_BEFORE, STOP_BEFORE, STOP_AFTER };
enum operation { BOOTSTRAP, FIRST_COMMIT, AUTO_INSERT, COMMIT_TX, CHECKPOINT_DB, VACUUM_DB };
static int armed, boundary, target;
static enum fault action;
static const char directory[] = "live";

ssize_t __real_pwrite(int fd, const void *buf, size_t n, off_t off);
ssize_t __wrap_pwrite(int fd, const void *buf, size_t n, off_t off);
int __real_fsync(int fd);
int __wrap_fsync(int fd);
int __real_fdatasync(int fd);
int __wrap_fdatasync(int fd);
int __real_ftruncate(int fd, off_t length);
int __wrap_ftruncate(int fd, off_t length);
int __real_renameat(int from, const char *old_name, int to, const char *new_name);
int __wrap_renameat(int from, const char *old_name, int to, const char *new_name);

static int before(void)
{
    if (!armed || ++boundary != target) return 0;
    if (action == STOP_BEFORE) _exit(80);
    if (action == FAIL_BEFORE) { errno = EIO; return 1; }
    return 0;
}

static void after(void)
{
    if (armed && boundary == target && action == STOP_AFTER) _exit(80);
}

ssize_t __wrap_pwrite(int fd, const void *buf, size_t n, off_t off)
{
    ssize_t rc;
    if (before()) return -1;
    rc = __real_pwrite(fd, buf, n, off); after(); return rc;
}

int __wrap_fsync(int fd)
{
    int rc;
    if (before()) return -1;
    rc = __real_fsync(fd); after(); return rc;
}

/* A commit syncs the log with fdatasync: a boundary like fsync's. */
int __wrap_fdatasync(int fd)
{
    int rc;
    if (before()) return -1;
    rc = __real_fdatasync(fd); after(); return rc;
}

int __wrap_ftruncate(int fd, off_t length)
{
    int rc;
    if (before()) return -1;
    rc = __real_ftruncate(fd, length); after(); return rc;
}

int __wrap_renameat(int from, const char *old_name, int to, const char *new_name)
{
    int rc;
    if (before()) return -1;
    rc = __real_renameat(from, old_name, to, new_name); after(); return rc;
}

static db_status_t sql(db_t *db, const char *text)
{
    db_stmt_t *s;
    db_status_t status;
    status = db_prepare(db, text, &s);
    if (status == DB_OK) {
        status = db_execute(s); db_finalize(s);
    }
    return status;
}

static void stage(db_t *db)
{
    static char large[9000];
    db_stmt_t *s;
    CHECK(sql(db, "BEGIN") == DB_OK);
    CHECK(sql(db, "UPDATE accounts SET n=n+50 WHERE id=1") == DB_OK);
    CHECK(sql(db, "DELETE FROM accounts WHERE id=2") == DB_OK);
    CHECK(sql(db, "ALTER TABLE accounts RENAME TO ledger") == DB_OK);
    CHECK(sql(db, "ALTER TABLE ledger RENAME COLUMN n TO balance") == DB_OK);
    CHECK(sql(db, "CREATE TABLE accounts(x INTEGER)") == DB_OK);
    CHECK(sql(db, "INSERT INTO accounts VALUES(17)") == DB_OK);
    CHECK(sql(db, "TRUNCATE accounts RESTART IDENTITY") == DB_OK);
    CHECK(sql(db, "DROP TABLE accounts") == DB_OK);
    CHECK(sql(db, "ALTER TABLE ledger RENAME TO accounts") == DB_OK);
    CHECK(sql(db, "ALTER TABLE accounts RENAME COLUMN balance TO n") == DB_OK);
    CHECK(sql(db, "CREATE TABLE receipts(note TEXT)") == DB_OK);
    memset(large, 'x', sizeof(large)); large[31] = '\0';
    CHECK(db_prepare(db, "INSERT INTO receipts VALUES (?)", &s) == DB_OK);
    CHECK(db_bind_text(s, 1, large, sizeof(large)) == DB_OK);
    CHECK(db_execute(s) == DB_OK); db_finalize(s);
    CHECK(sql(db, "INSERT INTO accounts VALUES (3,300)") == DB_OK);
}

static db_t *open_db(void)
{
    db_t *db;
    CHECK(db_open_live(NULL, directory, &db) == DB_OK);
    return db;
}

/* The first commit of a new store grows the log by a zeroed run first. */
static void first_stage(db_t *db)
{
    static char large[9000];
    db_stmt_t *s;
    CHECK(sql(db, "BEGIN") == DB_OK);
    CHECK(sql(db, "CREATE TABLE accounts(id INT PRIMARY KEY, n INT)") == DB_OK);
    CHECK(sql(db, "INSERT INTO accounts VALUES (1,150),(3,300)") == DB_OK);
    CHECK(sql(db, "CREATE TABLE receipts(note TEXT)") == DB_OK);
    memset(large, 'x', sizeof(large)); large[31] = '\0';
    CHECK(db_prepare(db, "INSERT INTO receipts VALUES (?)", &s) == DB_OK);
    CHECK(db_bind_text(s, 1, large, sizeof(large)) == DB_OK);
    CHECK(db_execute(s) == DB_OK); db_finalize(s);
}

static void baseline(enum operation op)
{
    db_t *db;
    if (op == BOOTSTRAP) return;
    db = open_db();
    if (op == FIRST_COMMIT) { CHECK(db_close(db) == DB_OK); return; }
    CHECK(sql(db, "BEGIN") == DB_OK);
    CHECK(sql(db, "CREATE TABLE accounts(id INT PRIMARY KEY, n INT)") == DB_OK);
    CHECK(sql(db, "INSERT INTO accounts VALUES (1,100),(2,200)") == DB_OK);
    CHECK(sql(db, "COMMIT") == DB_OK);
    if (op >= CHECKPOINT_DB) { stage(db); CHECK(sql(db, "COMMIT") == DB_OK); }
    if (op == VACUUM_DB) {
        CHECK(sql(db, "UPDATE accounts SET n=n") == DB_OK);
        CHECK(db_checkpoint(db) == DB_OK);
    }
    CHECK(db_close(db) == DB_OK);
}

static void child_run(enum operation op)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t status;
    int seen;
    db = NULL;
    if (op != BOOTSTRAP) db = open_db();
    if (op == COMMIT_TX) stage(db);
    if (op == FIRST_COMMIT) first_stage(db);
    if (op == AUTO_INSERT) CHECK(db_prepare(db, "INSERT INTO accounts VALUES (?, 300)", &s) == DB_OK &&
                                 db_bind_integer(s, 1, 3) == DB_OK);
    armed = 1;
    if (op == BOOTSTRAP) status = db_open_live(NULL, directory, &db);
    else if (op == AUTO_INSERT) { status = db_execute(s); armed = 0; db_finalize(s); }
    else if (op == COMMIT_TX || op == FIRST_COMMIT) status = sql(db, "COMMIT");
    else if (op == VACUUM_DB) status = db_vacuum(db);
    else status = db_checkpoint(db);
    armed = 0; seen = boundary;
    if (action == COUNT) CHECK(status == DB_OK);
    if (action == FAIL_BEFORE && op == AUTO_INSERT) {
        /* Undone in memory unless the sync's outcome is unknown. */
        CHECK(status == DB_IO || status == DB_IO_UNCERTAIN);
        if (status == DB_IO) {
            CHECK(!db_in_transaction(db));
            CHECK(db_prepare(db, "SELECT COUNT(*) FROM accounts", &s) == DB_OK && db_execute(s) == DB_OK);
            CHECK(db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 2);
            db_finalize(s);
        }
    }
    if (action == FAIL_BEFORE && (op == COMMIT_TX || op == FIRST_COMMIT)) {
        if (status == DB_IO_UNCERTAIN) {
            CHECK(db_prepare(db, "SELECT 1", &s) == DB_IO_UNCERTAIN && s == NULL);
            CHECK(db_checkpoint(db) == DB_IO_UNCERTAIN);
        } else {
            CHECK(status == DB_IO && db_in_transaction(db));
            CHECK(sql(db, "ROLLBACK") == DB_OK);
        }
    }
    if (action == FAIL_BEFORE && op == VACUUM_DB) {
        if (status == DB_IO_UNCERTAIN) CHECK(db_vacuum(db) == DB_IO_UNCERTAIN);
        else {
            CHECK(status == DB_IO || status == DB_OK);
            CHECK(sql(db, "UPDATE accounts SET n=n WHERE id=3") == DB_OK);
        }
    }
    if (db != NULL) CHECK(db_close(db) == DB_OK);
    if (action == COUNT) { CHECK(seen > 0 && seen < 70); _exit(seen + 100); }
    CHECK(action == FAIL_BEFORE && seen >= target);
    _exit(0);
}

static int verify(enum operation op, int expected)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    db_status_t rc;
    int after_state, i;
    for (i = 0; i < 2; i++) {
        db = open_db();
        if (op == BOOTSTRAP) {
            CHECK(sql(db, "BEGIN") == DB_OK && sql(db, "ROLLBACK") == DB_OK);
            CHECK(db_close(db) == DB_OK); continue;
        }
        if (op == AUTO_INSERT) {
            CHECK(db_prepare(db, "SELECT id,n FROM accounts ORDER BY id", &s) == DB_OK);
            CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
            CHECK(b->row_count == (size_t)(expected ? 3 : 2));
            CHECK(b->columns[0].integers[0] == 1 && b->columns[1].integers[0] == 100);
            CHECK(b->columns[0].integers[1] == 2 && b->columns[1].integers[1] == 200);
            if (expected) CHECK(b->columns[0].integers[2] == 3 && b->columns[1].integers[2] == 300);
            db_finalize(s);
            if (i == 0) CHECK(db_checkpoint(db) == DB_OK);
            CHECK(db_close(db) == DB_OK);
            continue;
        }
        if (op == FIRST_COMMIT) {
            /* All of the first transaction, or nothing of it. */
            rc = db_prepare(db, "SELECT id,n FROM accounts", &s);
            after_state = rc == DB_OK;
            CHECK(after_state == expected);
            if (after_state) {
                CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 2);
                CHECK(b->columns[0].integers[0] == 1 && b->columns[1].integers[0] == 150);
                CHECK(b->columns[0].integers[1] == 3 && b->columns[1].integers[1] == 300);
                db_finalize(s);
            } else CHECK(rc == DB_NOT_FOUND);
            rc = db_prepare(db, "SELECT note FROM receipts", &s);
            if (after_state) {
                CHECK(rc == DB_OK && db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
                CHECK(b->row_count == 1 && b->columns[0].texts[0].size == 9000);
                db_finalize(s);
            } else CHECK(rc == DB_NOT_FOUND);
            /* Commits after recovery land on the reused blocks. */
            CHECK(sql(db, "CREATE TABLE later(v INT)") == DB_OK);
            CHECK(sql(db, "INSERT INTO later VALUES (9)") == DB_OK);
            if (i == 0) CHECK(db_checkpoint(db) == DB_OK);
            CHECK(db_close(db) == DB_OK);
            db = open_db();
            CHECK(db_prepare(db, "SELECT v FROM later", &s) == DB_OK);
            CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 9);
            db_finalize(s);
            CHECK(sql(db, "DROP TABLE later") == DB_OK);
            CHECK(db_close(db) == DB_OK);
            continue;
        }
        CHECK(db_prepare(db, "SELECT id,n FROM accounts", &s) == DB_OK);
        CHECK(db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW && b->row_count == 2);
        CHECK(b->columns[0].integers[0] == 1);
        after_state = b->columns[1].integers[0] == 150;
        CHECK(b->columns[1].integers[0] == (after_state ? 150 : 100));
        CHECK(b->columns[0].integers[1] == (after_state ? 3 : 2));
        CHECK(b->columns[1].integers[1] == (after_state ? 300 : 200));
        CHECK(db_next(s, &b) == DB_DONE); db_finalize(s);
        CHECK(after_state == expected);
        rc = db_prepare(db, "SELECT note FROM receipts", &s);
        if (after_state) {
            CHECK(rc == DB_OK && db_execute(s) == DB_OK && db_next(s, &b) == DB_ROW);
            CHECK(b->row_count == 1 && b->columns[0].texts[0].size == 9000);
            CHECK(b->columns[0].texts[0].data[31] == 0 && b->columns[0].texts[0].data[8999] == 'x');
            db_finalize(s);
        } else CHECK(rc == DB_NOT_FOUND);
        if (i == 0) CHECK(db_checkpoint(db) == DB_OK);
        CHECK(db_close(db) == DB_OK);
    }
    return 1;
}

static int trial(enum operation op, enum fault how, int which, int total)
{
    pid_t pid;
    int status, code, new_state;
    baseline(op);
    action = how; target = which;
    pid = fork(); CHECK(pid >= 0);
    if (pid == 0) child_run(op);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    code = WEXITSTATUS(status);
    if (how == COUNT) CHECK(code > 100 && code < 170);
    else CHECK(code == (how == FAIL_BEFORE ? 0 : 80));
    new_state = how == COUNT || op >= CHECKPOINT_DB;
    /* In this process-exit model the kernel retains a written commit
     * marker. The final two commit operations are marker write and fsync. */
    if ((op == COMMIT_TX || op == FIRST_COMMIT || op == AUTO_INSERT) && how != COUNT)
        new_state = which == total || (which == total - 1 && how == STOP_AFTER);
    verify(op, new_state);
    CHECK(unlink("live/dsadb.pages") == 0 && unlink("live/dsadb.wal") == 0);
    CHECK(rmdir("live/dsadb.ready") == 0 && rmdir(directory) == 0);
    return how == COUNT ? code - 100 : 1;
}

int main(void)
{
    char temp[] = "live-io-XXXXXX";
    int op, how, i, total, cases;
    CHECK(mkdtemp(temp) != NULL && chdir(temp) == 0);
    cases = 0;
    for (op = BOOTSTRAP; op <= VACUUM_DB; op++) {
        total = trial((enum operation)op, COUNT, 0, 0);
        for (i = 1; i <= total; i++)
            for (how = FAIL_BEFORE; how <= STOP_AFTER; how++)
                cases += trial((enum operation)op, (enum fault)how, i, total);
    }
    CHECK(chdir("..") == 0 && rmdir(temp) == 0);
    printf("Live bootstrap, commit, checkpoint and vacuum fault cases passed: %d\n", cases);
    return 0;
}
