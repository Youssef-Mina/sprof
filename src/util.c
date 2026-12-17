/*
 * util.c - helpers: error handling, safe allocation, robust I/O.
 */
#define _GNU_SOURCE
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void die(const char *msg)
{
    /* perror prints msg + the text for the current errno [L6 errno slide]. */
    fprintf(stderr, "sprof: ");
    perror(msg);
    exit(1);
}

/* [L4] "Check return values: malloc and realloc can return NULL." */
void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (p == NULL)
        die("malloc");
    return p;
}

void *xcalloc(size_t n, size_t size)
{
    /* calloc also detects n * size overflow and zero-fills [L4 heap API]. */
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (p == NULL)
        die("calloc");
    return p;
}

void *xrealloc(void *p, size_t n)
{
    /* On failure realloc returns NULL but the OLD block stays valid, so we
     * must not write "p = realloc(p, n)" blindly. Here we just exit. */
    void *q = realloc(p, n ? n : 1);
    if (q == NULL)
        die("realloc");
    return q;
}

char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;          /* +1 for the terminating NUL [L4 bug #1] */
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

/*
 * [L6] "Writing every byte": write() may write fewer bytes than asked
 * (a short count). That is not an error, so we advance and try again.
 * A signal can interrupt the call (EINTR): also not a failure, retry.
 */
int write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/*
 * [L7] Durability + atomicity in one function.
 *
 *  1. open(tmp, O_CREAT | O_EXCL)  -> the kernel checks "does it exist?"
 *     and creates it in ONE atomic step (no TOCTOU race).
 *  2. write_all + fsync(fd)        -> bytes really reach the disk, not just
 *     the kernel page cache.
 *  3. rename(tmp, path)            -> atomic: a reader sees either the old
 *     file or the complete new one, never half a file.
 *  4. fsync(directory)             -> "for a new or renamed file, also fsync
 *     the directory that holds it".
 */
int save_atomic(const char *path, const char *data, size_t len)
{
    char tmp[4096];
    int n = snprintf(tmp, sizeof tmp, "%s.tmp.%d", path, (int)getpid());
    if (n < 0 || (size_t)n >= sizeof tmp) {
        errno = ENAMETOOLONG;
        return -1;
    }

    /* Always pass a mode with O_CREAT [L7 bug table]. 0644 & ~umask. */
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;

    if (write_all(fd, data, len) < 0 || fsync(fd) < 0) {
        int saved = errno;
        close(fd);
        unlink(tmp);
        errno = saved;
        return -1;
    }
    /* "Some write errors only show up when the file is closed" [L6]. */
    if (close(fd) < 0) {
        int saved = errno;
        unlink(tmp);
        errno = saved;
        return -1;
    }
    if (rename(tmp, path) < 0) {
        int saved = errno;
        unlink(tmp);
        errno = saved;
        return -1;
    }

    /* fsync the directory so the new name itself is durable.
     * dirname() may modify its argument, so give it a copy. */
    char dircopy[4096];
    snprintf(dircopy, sizeof dircopy, "%s", path);
    int dfd = open(dirname(dircopy), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        fsync(dfd);   /* best effort: some file systems refuse this */
        close(dfd);
    }
    return 0;
}

uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* xorshift64: three shifts and xors give a fast pseudo-random sequence.
 * Good enough for timing jitter (not for cryptography, see Lab 7!). */
uint64_t rng_next(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}
