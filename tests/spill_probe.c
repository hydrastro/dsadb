/* Test executable only. Inspect unlinked regular files at close, even
 * on hosts without /proc. Never change the offset or log file contents. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int __wrap_close(int fd);
int __real_close(int fd);
int __wrap_fclose(FILE *f);
int __real_fclose(FILE *f);

static void inspect(int fd, FILE *f)
{
    static const char marker[] = "SPILLMARK";
    struct stat st;
    off_t pos;
    ssize_t n;
    size_t i, carry, length;
    unsigned char buf[16384 + sizeof(marker)];
    int clear;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink) return;
    if (f && (fflush(f) != 0 || fstat(fd, &st))) abort();
    if (st.st_size < 65536) return;
    clear = 0;
    carry = 0;
    for (pos = 0; pos < st.st_size; pos += n) {
        do { n = pread(fd, buf + carry, 16384, pos); } while (n < 0 && errno == EINTR);
        if (n <= 0) abort();
        length = carry + (size_t)n;
        for (i = 0; i + sizeof(marker) - 1 <= length; i++)
            if (!memcmp(buf + i, marker, sizeof(marker) - 1)) clear = 1;
        carry = length < sizeof(marker) - 2 ? length : sizeof(marker) - 2;
        memmove(buf, buf + length - carry, carry);
    }
    fprintf(stderr, "spill-probe %s %d\n", f ? "stream" : "descriptor", clear);
}

int __wrap_close(int fd)
{
    int saved;
    saved = errno;
    inspect(fd, NULL);
    errno = saved;
    return __real_close(fd);
}

int __wrap_fclose(FILE *f)
{
    int saved;
    saved = errno;
    inspect(fileno(f), f);
    errno = saved;
    return __real_fclose(f);
}
