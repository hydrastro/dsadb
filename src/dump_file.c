/* Named logical backup. Keep the existing db_dump sink API independent
 * of filesystem policy and the CLI's stdout path. */
#define _POSIX_C_SOURCE 200809L
#include "dump_file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STAGE_FILE "data.sql"

typedef struct dump_sink {
    int fd, error;
} dump_sink_t;

static int sync_fd(int fd)
{
    int rc;
    do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
    return rc;
}

static db_status_t write_sql(void *user, const char *text, size_t size)
{
    dump_sink_t *sink;
    ssize_t wrote;
    size_t chunk;
    sink = (dump_sink_t *)user;
    while (size) {
        chunk = size > 1048576UL ? 1048576UL : size;
        do { wrote = write(sink->fd, text, chunk); } while (wrote < 0 && errno == EINTR);
        if (wrote <= 0) {
            sink->error = wrote < 0 ? errno : EIO;
            return DB_IO;
        }
        text += wrote;
        size -= (size_t)wrote;
    }
    return DB_OK;
}

static void failure(const char *what, const char *path, int error)
{
    fprintf(stderr, "dsadb: %s '%s': %s\n", what, path, strerror(error));
}

/* Use a private staging directory in the trusted destination parent.
 * The temporary file and final link stay on the same filesystem. */
static int make_stage(int dir, const char *base, char name[64])
{
    unsigned long attempt;
    for (attempt = 0; attempt < 128; attempt++) {
        sprintf(name, ".dsadb-dump-%ld-%lu", (long)getpid(), attempt);
        if (!strcmp(name, base)) continue;
        if (mkdirat(dir, name, 0700) == 0) return 0;
        if (errno != EEXIST) return -1;
    }
    errno = EEXIST;
    return -1;
}

int cli_dump_file(db_t *db, const char *path)
{
    const char *base, *slash;
    char *parent;
    char staging[64];
    size_t n;
    struct stat existing;
    const db_error_t *detail;
    dump_sink_t sink;
    db_status_t status;
    int dir, stage, staged, have_file, published, ok;
    parent = NULL;
    slash = strrchr(path, '/');
    base = slash ? slash + 1 : path;
    if (!*base || !strcmp(base, ".") || !strcmp(base, "..")) {
        failure("invalid dump file", path, EINVAL);
        return 0;
    }
    if (slash) {
        n = slash == path ? 1 : (size_t)(slash - path);
        parent = (char *)malloc(n + 1);
        if (!parent) {
            failure("cannot allocate dump directory path", path, ENOMEM);
            return 0;
        }
        memcpy(parent, path, n);
        parent[n] = '\0';
    }
    dir = open(parent ? parent : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) {
        failure("cannot open dump directory for", path, errno);
        free(parent);
        return 0;
    }
    free(parent);
    stage = -1;
    staged = have_file = published = ok = 0;
    sink.fd = -1;
    sink.error = 0;
    /* Fast fail for an existing name, including a dangling symlink.
     * The no-overwrite link is authoritative when this check races. */
    if (fstatat(dir, base, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        failure("will not replace existing dump destination", path, EEXIST);
        goto done;
    }
    if (errno != ENOENT) {
        failure("cannot inspect dump destination", path, errno);
        goto done;
    }
    if (make_stage(dir, base, staging) < 0) {
        failure("cannot create private dump staging directory for", path, errno);
        goto done;
    }
    staged = 1;
    stage = openat(dir, staging, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (stage < 0) {
        failure("cannot open dump staging directory for", path, errno);
        goto done;
    }
    if (fstat(stage, &existing) < 0) {
        failure("cannot verify dump staging directory for", path, errno);
        goto done;
    }
    if (existing.st_uid != geteuid() || (existing.st_mode & 077) != 0) {
        failure("unsafe dump staging directory for", path, EPERM);
        goto done;
    }
    sink.fd = openat(stage, STAGE_FILE, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (sink.fd < 0) {
        failure("cannot create private dump staging file for", path, errno);
        goto done;
    }
    have_file = 1;
    status = db_dump(db, write_sql, &sink);
    if (status != DB_OK) {
        if (sink.error)
            failure("cannot write dump for", path, sink.error);
        else {
            detail = db_last_error(db);
            fprintf(stderr, "%s: cannot generate dump '%s'%s%s\n", db_status_name(status), path,
                    detail->code == status && detail->message[0] ? ": " : "",
                    detail->code == status ? detail->message : "");
        }
        goto done;
    }
    if (sync_fd(sink.fd) < 0) {
        failure("cannot sync dump file for", path, errno);
        goto done;
    }
    if (close(sink.fd) < 0) {
        sink.fd = -1; /* Do not retry close on Linux. */
        failure("cannot close dump file for", path, errno);
        goto done;
    }
    sink.fd = -1;
    if (linkat(stage, STAGE_FILE, dir, base, 0) < 0) {
        failure(errno == EEXIST ? "will not replace existing dump destination" :
                                  "cannot publish dump at", path, errno);
        goto done;
    }
    published = ok = 1;
done:
    if (sink.fd >= 0) (void)close(sink.fd);
    if (have_file && unlinkat(stage, STAGE_FILE, 0) < 0) {
        failure(published ? "complete dump published, but cannot remove its temporary file for" :
                            "cannot remove temporary dump file for", path, errno);
        ok = 0;
    }
    if (stage >= 0) (void)close(stage);
    if (staged && unlinkat(dir, staging, AT_REMOVEDIR) < 0) {
        failure(published ? "complete dump published, but cannot remove its staging directory for" :
                            "cannot remove dump staging directory for", path, errno);
        ok = 0;
    }
    if (published && sync_fd(dir) < 0) {
        failure("IO_UNCERTAIN: complete dump published; cannot sync its parent directory for",
                path, errno);
        ok = 0;
    }
    (void)close(dir);
    return ok;
}
