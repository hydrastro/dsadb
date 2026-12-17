/* Failures in named SQL backup publication, without a disk-space race. */
#define _POSIX_C_SOURCE 200809L
#include "dump_file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "dump_file.c:%d: %s\n", __LINE__, #x); \
    exit(EXIT_FAILURE); } } while (0)

enum fault { NORMAL, SHORT_WRITE, FAIL_WRITE, FAIL_FILE_SYNC, FAIL_CLOSE,
             FAIL_LINK, RACE_FILE, FAIL_DIR_SYNC };
static enum fault action;
static int nwrites;
static const char marker[] = "other process's file\n";

ssize_t __wrap_write(int fd, const void *buf, size_t count);
ssize_t __real_write(int fd, const void *buf, size_t count);
int __wrap_fsync(int fd);
int __real_fsync(int fd);
int __wrap_close(int fd);
int __real_close(int fd);
int __wrap_linkat(int source, const char *name, int target, const char *base, int flags);
int __real_linkat(int source, const char *name, int target, const char *base, int flags);

ssize_t __wrap_write(int fd, const void *buf, size_t count)
{
    nwrites++;
    if (action == FAIL_WRITE && nwrites == 2) { errno = ENOSPC; return -1; }
    if (action == SHORT_WRITE && nwrites == 1) { errno = EINTR; return -1; }
    if (action == SHORT_WRITE && nwrites == 2 && count > 1) count /= 2;
    return __real_write(fd, buf, count);
}

int __wrap_fsync(int fd)
{
    struct stat s;
    CHECK(fstat(fd, &s) == 0);
    if ((action == FAIL_FILE_SYNC && S_ISREG(s.st_mode)) ||
        (action == FAIL_DIR_SYNC && S_ISDIR(s.st_mode))) {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

int __wrap_close(int fd)
{
    struct stat s;
    if (action == FAIL_CLOSE && fstat(fd, &s) == 0 && S_ISREG(s.st_mode)) {
        CHECK(__real_close(fd) == 0);
        errno = EIO;
        return -1;
    }
    return __real_close(fd);
}

int __wrap_linkat(int source, const char *name, int target, const char *base, int flags)
{
    int fd;
    if (action == FAIL_LINK) { errno = EPERM; return -1; }
    if (action == RACE_FILE) {
        fd = openat(target, base, O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0);
        CHECK(__real_write(fd, marker, sizeof(marker)-1) == (ssize_t)(sizeof(marker)-1));
        CHECK(__real_close(fd) == 0);
    }
    return __real_linkat(source, name, target, base, flags);
}

static void sql(db_t *db, const char *text)
{
    db_stmt_t *s;
    CHECK(db_prepare(db, text, &s) == DB_OK);
    CHECK(db_execute(s) == DB_OK);
    db_finalize(s);
}

static void read_file(const char *path, char *out, size_t cap)
{
    FILE *f;
    size_t n;
    f = fopen(path, "rb");
    CHECK(f != NULL);
    n = fread(out, 1, cap - 1, f);
    CHECK(feof(f) && !ferror(f));
    out[n] = '\0';
    CHECK(fclose(f) == 0);
}

static void verify_cleanup(void)
{
    DIR *dir;
    struct dirent *entry;
    dir = opendir(".");
    CHECK(dir != NULL);
    while ((entry = readdir(dir)) != NULL)
        CHECK(strncmp(entry->d_name, ".dsadb-dump-", 12) != 0);
    CHECK(closedir(dir) == 0);
}

int main(void)
{
    char fixture[] = "dump-io-XXXXXX";
    char good[4096], out[4096], same_name[64];
    const char *path;
    db_t *db;
    struct stat st;
    path = "dump.sql";
    CHECK(mkdtemp(fixture) != NULL && chdir(fixture) == 0);
    CHECK(db_open(NULL, &db) == DB_OK);
    sql(db, "CREATE TABLE t(k INT PRIMARY KEY, label TEXT)");
    sql(db, "INSERT INTO t VALUES (1,'hello'),(2,'quoted '' sample')");
    CHECK(cli_dump_file(db, path));
    read_file(path, good, sizeof(good));
    CHECK(strstr(good, "hello") != NULL && strstr(good, "quoted '' sample") != NULL);
    CHECK(unlink(path) == 0);
    sprintf(same_name, ".dsadb-dump-%ld-0", (long)getpid());
    CHECK(cli_dump_file(db, same_name));
    read_file(same_name, out, sizeof(out));
    CHECK(!strcmp(out, good) && unlink(same_name) == 0);
    verify_cleanup();

    for (action = SHORT_WRITE; action <= FAIL_DIR_SYNC; action++) {
        nwrites = 0;
        CHECK(cli_dump_file(db, path) == (action == SHORT_WRITE));
        if (action == SHORT_WRITE || action == RACE_FILE || action == FAIL_DIR_SYNC) {
            read_file(path, out, sizeof(out));
            CHECK(!strcmp(out, action == RACE_FILE ? marker : good));
            CHECK(unlink(path) == 0);
        } else CHECK(lstat(path, &st) < 0 && errno == ENOENT);
        verify_cleanup();
    }
    CHECK(db_close(db) == DB_OK);
    CHECK(chdir("..") == 0 && rmdir(fixture) == 0);
    puts("Named SQL dump fault, no-clobber race and directory-sync checks passed");
    return EXIT_SUCCESS;
}
