/*
 * tracer.h - start or attach to a program, and stop its threads briefly
 * to look at their registers (ptrace).
 *
 * Lecture links:
 *   [L7]  fork + pipe + dup2 + exec   (how a shell starts a command)
 *   [L5]  threads: each user thread is a kernel thread (one-to-one model),
 *         with its OWN registers and stack, so we sample each thread.
 *   [L6]  file descriptors are inherited by fork and kept by exec.
 */
#ifndef SPROF_TRACER_H
#define SPROF_TRACER_H

#include <stdint.h>
#include <sys/types.h>
#include <sys/user.h>

typedef struct {
    pid_t tid;
    int alive;
    int want_sample;     /* we sent PTRACE_INTERRUPT, waiting for the stop */
    int stat_fd;         /* /proc/<pid>/task/<tid>/stat, for --cpu mode    */
    uint64_t samples;
    char comm[32];       /* thread name */
} Thread;

struct Tracer;
typedef void (*sample_fn)(void *ctx, struct Tracer *t, Thread *th,
                          const struct user_regs_struct *regs);

typedef struct Tracer {
    pid_t pid;           /* the process (= its main thread id)  */
    int launched;        /* 1: we started it, 0: we attached     */
    int memfd;           /* open /proc/<pid>/mem                 */
    int exec_seen;       /* set when the program called exec     */

    Thread *threads;     /* every thread ever seen (dead ones kept for the report) */
    size_t nthreads, cap, nalive;

    int exit_code;       /* -1 until the main thread exits */
    int exit_signal;
    int killed_by_us;    /* 1 if tracer_finish had to kill the program */

    uint64_t pause_ns;   /* total time threads were stopped by us */
    uint64_t pauses;

    sample_fn on_sample;
    void *ctx;
} Tracer;

void tracer_init(Tracer *t, sample_fn fn, void *ctx);
/* Start argv as a new traced process. stdout_path may be NULL. */
int tracer_launch(Tracer *t, char **argv, const char *stdout_path);
/* Attach to every thread of a running process. */
int tracer_attach(Tracer *t, pid_t pid);
/* Handle any pending events (new threads, signals, exits) without blocking. */
void tracer_drain(Tracer *t);
/* Stop one thread, call on_sample, resume it. cpu_only: skip sleeping threads. */
void tracer_sample(Tracer *t, size_t index, int cpu_only);
/* Kill (if launched) or detach (if attached). */
void tracer_finish(Tracer *t);
void tracer_free(Tracer *t);

#endif
