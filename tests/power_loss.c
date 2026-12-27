/* A power loss for a server's log, preloaded (LD_PRELOAD): what the
 * process writes to its log (a file whose name begins with dsadb.wal)
 * stays in this library's memory until an fsync or fdatasync of the log
 * that began after the write; that sync writes it to the file. Reads of
 * the log see it meanwhile. Each sync of the log first sleeps
 * DSADB_SLOW_SYNC_US microseconds (0 by default), as a slow disk would;
 * the sync numbered DSADB_FAIL_SYNC (counted from 1; none by default)
 * fails with EIO, writing nothing, as a failing disk's would.
 *
 * A kill -9 of the process then loses every write to the log no sync
 * covered, as a power loss loses what the disk had not made durable: the
 * file holds exactly what the log's syncs promised. tests/sync_thread.py
 * runs the server so, kills it, and checks that every commit it
 * acknowledged, and everything a reply showed, survived. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef struct extent {
    dev_t dev;
    ino_t ino;
    off_t at;
    size_t size;
    unsigned long seq;
    unsigned char *bytes;
} extent_t;

typedef struct known {
    dev_t dev;
    ino_t ino;
    int log;
} known_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static extent_t *extents;
static size_t extent_count, extent_room;
static unsigned long next_seq, syncs;
static known_t files[256];
static size_t file_count;

static ssize_t (*real_pwrite)(int, const void *, size_t, off_t);
static ssize_t (*real_pread)(int, void *, size_t, off_t);
static int (*real_fsync)(int);
static int (*real_fdatasync)(int);
static int (*real_ftruncate)(int, off_t);

static void bind_real(void)
{
    if (real_pwrite) return;
    *(void **)(&real_pread) = dlsym(RTLD_NEXT, "pread");
    *(void **)(&real_fsync) = dlsym(RTLD_NEXT, "fsync");
    *(void **)(&real_fdatasync) = dlsym(RTLD_NEXT, "fdatasync");
    *(void **)(&real_ftruncate) = dlsym(RTLD_NEXT, "ftruncate");
    *(void **)(&real_pwrite) = dlsym(RTLD_NEXT, "pwrite");
}

/* Whether fd is the log, by its inode (lock held): looked up by name once. */
static int is_log(int fd, struct stat *st)
{
    size_t i;
    char link[64], path[4096];
    ssize_t n;
    const char *base;
    if (fstat(fd, st) != 0 || !S_ISREG(st->st_mode)) return 0;
    for (i = 0; i < file_count; i++)
        if (files[i].dev == st->st_dev && files[i].ino == st->st_ino) return files[i].log;
    sprintf(link, "/proc/self/fd/%d", fd);
    n = readlink(link, path, sizeof(path) - 1);
    if (n < 0) return 0;
    path[n] = '\0';
    base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (file_count < sizeof(files) / sizeof(files[0])) {
        files[file_count].dev = st->st_dev;
        files[file_count].ino = st->st_ino;
        files[file_count].log = !strncmp(base, "dsadb.wal", 9);
        file_count++;
    }
    return !strncmp(base, "dsadb.wal", 9);
}

ssize_t pwrite(int fd, const void *buf, size_t n, off_t at)
{
    struct stat st;
    extent_t *e;
    bind_real();
    pthread_mutex_lock(&lock);
    if (!is_log(fd, &st)) {
        pthread_mutex_unlock(&lock);
        return real_pwrite(fd, buf, n, at);
    }
    if (extent_count == extent_room) {
        size_t room;
        extent_t *grown;
        room = extent_room ? extent_room * 2 : 1024;
        grown = (extent_t *)realloc(extents, room * sizeof(*grown));
        if (!grown) {
            pthread_mutex_unlock(&lock);
            errno = ENOMEM;
            return -1;
        }
        extents = grown;
        extent_room = room;
    }
    e = &extents[extent_count];
    e->bytes = (unsigned char *)malloc(n ? n : 1);
    if (!e->bytes) {
        pthread_mutex_unlock(&lock);
        errno = ENOMEM;
        return -1;
    }
    memcpy(e->bytes, buf, n);
    e->dev = st.st_dev;
    e->ino = st.st_ino;
    e->at = at;
    e->size = n;
    e->seq = ++next_seq;
    extent_count++;
    pthread_mutex_unlock(&lock);
    return (ssize_t)n;
}

ssize_t pwrite64(int fd, const void *buf, size_t n, off_t at)
{
    return pwrite(fd, buf, n, at);
}

ssize_t pread(int fd, void *buf, size_t n, off_t at)
{
    struct stat st;
    ssize_t got;
    size_t i, end;
    bind_real();
    pthread_mutex_lock(&lock);
    if (!is_log(fd, &st)) {
        pthread_mutex_unlock(&lock);
        return real_pread(fd, buf, n, at);
    }
    got = real_pread(fd, buf, n, at);
    if (got < 0) {
        pthread_mutex_unlock(&lock);
        return got;
    }
    end = (size_t)got;
    /* The writes no sync covered yet, over the file, in their order. */
    for (i = 0; i < extent_count; i++) {
        extent_t *e;
        off_t from, to;
        e = &extents[i];
        if (e->dev != st.st_dev || e->ino != st.st_ino) continue;
        from = e->at > at ? e->at : at;
        to = e->at + (off_t)e->size < at + (off_t)n ? e->at + (off_t)e->size : at + (off_t)n;
        if (from >= to) continue;
        if ((size_t)(from - at) > end) memset((unsigned char *)buf + end, 0, (size_t)(from - at) - end);
        memcpy((unsigned char *)buf + (from - at), e->bytes + (from - e->at), (size_t)(to - from));
        if ((size_t)(to - at) > end) end = (size_t)(to - at);
    }
    pthread_mutex_unlock(&lock);
    return (ssize_t)end;
}

ssize_t pread64(int fd, void *buf, size_t n, off_t at)
{
    return pread(fd, buf, n, at);
}

/* A sync of the log: the writes before it reach the file, after the
 * disk's delay; later ones wait for a later sync. */
static int sync_log(int fd, int data_only)
{
    struct stat st;
    unsigned long upto;
    size_t i, kept;
    const char *delay;
    long us;
    bind_real();
    pthread_mutex_lock(&lock);
    if (!is_log(fd, &st)) {
        pthread_mutex_unlock(&lock);
        return data_only ? real_fdatasync(fd) : real_fsync(fd);
    }
    upto = next_seq;
    syncs++;
    delay = getenv("DSADB_FAIL_SYNC");
    if (delay && (unsigned long)atol(delay) == syncs) {
        pthread_mutex_unlock(&lock);
        errno = EIO;
        return -1;
    }
    pthread_mutex_unlock(&lock);
    delay = getenv("DSADB_SLOW_SYNC_US");
    us = delay ? atol(delay) : 0;
    if (us > 0) {
        struct timespec pause;
        pause.tv_sec = us / 1000000L;
        pause.tv_nsec = (us % 1000000L) * 1000L;
        while (nanosleep(&pause, &pause) != 0 && errno == EINTR) continue;
    }
    pthread_mutex_lock(&lock);
    for (i = kept = 0; i < extent_count; i++) {
        extent_t *e;
        e = &extents[i];
        if (e->seq <= upto && e->dev == st.st_dev && e->ino == st.st_ino) {
            size_t done;
            for (done = 0; done < e->size;) {
                ssize_t w;
                w = real_pwrite(fd, e->bytes + done, e->size - done, e->at + (off_t)done);
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) {
                    pthread_mutex_unlock(&lock);
                    return -1;
                }
                done += (size_t)w;
            }
            free(e->bytes);
        } else extents[kept++] = *e;
    }
    extent_count = kept;
    pthread_mutex_unlock(&lock);
    return data_only ? real_fdatasync(fd) : real_fsync(fd);
}

int fsync(int fd)
{
    return sync_log(fd, 0);
}

int fdatasync(int fd)
{
    return sync_log(fd, 1);
}

/* A shorter log: what no sync covered past its end goes too. */
int ftruncate(int fd, off_t length)
{
    struct stat st;
    size_t i, kept;
    bind_real();
    pthread_mutex_lock(&lock);
    if (is_log(fd, &st))
        for (i = kept = 0; i < extent_count; i++) {
            extent_t *e;
            e = &extents[i];
            if (e->dev == st.st_dev && e->ino == st.st_ino && e->at >= length) free(e->bytes);
            else {
                if (e->dev == st.st_dev && e->ino == st.st_ino && e->at + (off_t)e->size > length)
                    e->size = (size_t)(length - e->at);
                extents[kept++] = *e;
            }
        }
    else kept = extent_count;
    extent_count = kept;
    pthread_mutex_unlock(&lock);
    return real_ftruncate(fd, length);
}

int ftruncate64(int fd, off_t length)
{
    return ftruncate(fd, length);
}
