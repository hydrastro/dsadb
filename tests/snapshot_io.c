/* POSIX publication boundary tests. Only this executable wraps fsync/rename. */
#define _POSIX_C_SOURCE 200809L
#include "db.h"
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum injection {
    NORMAL, FAIL_WRITE, FAIL_FILE_SYNC, FAIL_RENAME, FAIL_DIR_SYNC,
    EXIT_BEFORE_RENAME, EXIT_AFTER_RENAME
};
static enum injection action;
static const char *path = "database.snap";

int __wrap_fsync(int fd);
int __real_fsync(int fd);
int __wrap_rename(const char *old_name, const char *new_name);
int __real_rename(const char *old_name, const char *new_name);

int __wrap_fsync(int fd)
{
    struct stat s;
    if (fstat(fd, &s) == 0 &&
        ((action == FAIL_FILE_SYNC && S_ISREG(s.st_mode)) ||
         (action == FAIL_DIR_SYNC && S_ISDIR(s.st_mode)))) {
        errno = EIO; return -1;
    }
    return __real_fsync(fd);
}

int __wrap_rename(const char *old_name, const char *new_name)
{
    int rc;
    if (action == FAIL_RENAME) { errno = EIO; return -1; }
    if (action == EXIT_BEFORE_RENAME) _exit(42);
    rc = __real_rename(old_name, new_name);
    if (rc == 0 && action == EXIT_AFTER_RENAME) _exit(42);
    return rc;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "snapshot_io.c:%d: %s\n", __LINE__, #expr); \
    exit(EXIT_FAILURE); } } while (0)

static void exec_sql(db_t *db, const char *sql)
{
    db_stmt_t *s;
    CHECK(db_prepare(db, sql, &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

static void check_published(int expect_new)
{
    db_t *db;
    db_stmt_t *s;
    const db_batch_t *b;
    CHECK(db_open_snapshot(NULL, path, &db) == DB_OK);
    CHECK(db_prepare(db, "SELECT id FROM t WHERE id=2", &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    if (expect_new) {
        CHECK(db_next(s, &b) == DB_ROW && b->row_count == 1);
        CHECK(b->columns[0].integers[0] == 2);
    }
    CHECK(db_next(s, &b) == DB_DONE);
    db_finalize(s);
    CHECK(db_prepare(db, "SELECT id FROM t WHERE id=1", &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    CHECK(db_next(s, &b) == DB_ROW && b->columns[0].integers[0] == 1);
    db_finalize(s);
    CHECK(db_close(db) == DB_OK);
}

static void save_in_child(db_t *db, enum injection which)
{
    struct rlimit lim;
    db_status_t rc;
    action = which;
    if (action == FAIL_WRITE) {
        CHECK(getrlimit(RLIMIT_FSIZE, &lim) == 0);
        lim.rlim_cur = 256;
        CHECK(setrlimit(RLIMIT_FSIZE, &lim) == 0);
        CHECK(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
    }
    rc = db_save_snapshot(db, path);
    if (action == FAIL_DIR_SYNC) CHECK(rc == DB_IO_UNCERTAIN);
    else CHECK(rc == DB_IO);
    CHECK(db_last_error(db)->code == rc);
    _exit(0);
}

static void check_temps(int expect_orphan)
{
    DIR *dir;
    struct dirent *entry;
    int orphans;
    orphans = 0;
    dir = opendir("."); CHECK(dir != NULL);
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, ".dsadb-", 7) == 0) {
            orphans++;
            CHECK(unlink(entry->d_name) == 0);
        }
    }
    CHECK(closedir(dir) == 0 && orphans == expect_orphan);
}

int main(void)
{
    char dir[] = "snapshot-io-XXXXXX";
    db_t *db, *old;
    pid_t child;
    int which, status;
    CHECK(mkdtemp(dir) != NULL && chdir(dir) == 0);
    CHECK(db_open(NULL, &old) == DB_OK);
    exec_sql(old, "CREATE TABLE t(id INT PRIMARY KEY)");
    exec_sql(old, "INSERT INTO t VALUES (1)");
    CHECK(db_save_snapshot(old, path) == DB_OK);
    CHECK(db_open_snapshot(NULL, path, &db) == DB_OK);
    exec_sql(db, "INSERT INTO t VALUES (2)");
    for (which = FAIL_WRITE; which <= EXIT_AFTER_RENAME; which++) {
        CHECK(db_save_snapshot(old, path) == DB_OK);
        child = fork(); CHECK(child != -1);
        if (child == 0) save_in_child(db, (enum injection)which);
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == (which >= EXIT_BEFORE_RENAME ? 42 : 0));
        check_published(which == FAIL_DIR_SYNC || which == EXIT_AFTER_RENAME);
        check_temps(which == EXIT_BEFORE_RENAME);
    }
    CHECK(db_close(db) == DB_OK && db_close(old) == DB_OK);
    CHECK(unlink(path) == 0 && chdir("..") == 0 && rmdir(dir) == 0);
    puts("Snapshot publication failure and process-exit cases passed: 6");
    return EXIT_SUCCESS;
}
