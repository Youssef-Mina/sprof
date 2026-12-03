/*
 * util.h - small helpers used by every other file.
 *
 * Lecture links:
 *   [L6] write_all()  : the "Writing every byte" loop (short writes + EINTR)
 *   [L7] save_atomic(): durable + atomic save (O_EXCL, fsync, rename)
 *   [L4] xmalloc()    : "check return values" of malloc
 */
#ifndef SPROF_UTIL_H
#define SPROF_UTIL_H

#include <stddef.h>
#include <stdint.h>

/* Print "sprof: <msg>: <strerror(errno)>" and exit(1). */
void die(const char *msg);

/* malloc / calloc / realloc that never return NULL (they exit instead). */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);

/* Write all n bytes to fd, retrying on short writes and EINTR.
 * Returns 0 on success, -1 on error (errno is set). */
int write_all(int fd, const void *buf, size_t n);

/* Save data to path so that a crash never leaves a half-written file:
 * write a temp file, fsync it, rename it over path, fsync the directory.
 * Returns 0 on success, -1 on error. */
int save_atomic(const char *path, const char *data, size_t len);

/* Current time from the monotonic clock, in nanoseconds. */
uint64_t now_ns(void);

/* A tiny fast random number generator (xorshift64). */
uint64_t rng_next(uint64_t *state);

#endif
