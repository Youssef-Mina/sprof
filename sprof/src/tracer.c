/*
 * tracer.c - everything that talks to the kernel through ptrace().
 *
 * ptrace is the system call debuggers (gdb) and strace use. We use only
 * a few requests:
 *
 *   PTRACE_SEIZE      become the tracer of a thread (it keeps running)
 *   PTRACE_INTERRUPT  ask a running thread to stop
 *   PTRACE_GETREGS    copy its registers (rip, rbp, rsp, ...)
 *   PTRACE_CONT       let it run again (optionally delivering a signal)
 *   PTRACE_DETACH     stop tracing it
 *
 * After every request we learn WHAT happened with waitpid(): the kernel
 * reports "stopped because ...", "exited", "made a new thread", etc.
 */
#define _GNU_SOURCE
#include "tracer.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

void tracer_init(Tracer *t, sample_fn fn, void *ctx)
{
    memset(t, 0, sizeof *t);
    t->memfd = -1;
    t->exit_code = -1;
    t->on_sample = fn;
    t->ctx = ctx;
}

/* ---------------- thread list ---------------- */

static long find_thread(Tracer *t, pid_t tid)
{
    for (size_t i = 0; i < t->nthreads; i++)
        if (t->threads[i].tid == tid && t->threads[i].alive)
            return (long)i;
    return -1;
}

static void read_comm(Tracer *t, Thread *th)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/task/%d/comm", (int)t->pid, (int)th->tid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    ssize_t n = read(fd, th->comm, sizeof th->comm - 1);
    close(fd);
    if (n > 0) {
        th->comm[n] = '\0';                 /* read() adds no NUL [L6] */
        th->comm[strcspn(th->comm, "\n")] = '\0';
    }
}

static long add_thread(Tracer *t, pid_t tid)
{
    long i = find_thread(t, tid);
    if (i >= 0)
        return i;
    if (t->nthreads == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 8;
        t->threads = xrealloc(t->threads, t->cap * sizeof(Thread));
    }
    Thread *th = &t->threads[t->nthreads];
    memset(th, 0, sizeof *th);
    th->tid = tid;
    th->alive = 1;
    snprintf(th->comm, sizeof th->comm, "?");

    /* Keep the stat file open and re-read it with pread(fd, ..., 0):
     * cheaper than open/read/close on every sample. If we hit the
     * descriptor limit (EMFILE, see `ulimit -n` [L6]) we just do without. */
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/task/%d/stat", (int)t->pid, (int)tid);
    th->stat_fd = open(path, O_RDONLY | O_CLOEXEC);

    t->nalive++;
    return (long)t->nthreads++;
}

static void mark_dead(Tracer *t, long i)
{
    Thread *th = &t->threads[i];
    if (!th->alive)
        return;
    th->alive = 0;
    th->want_sample = 0;
    if (th->stat_fd >= 0)
        close(th->stat_fd);          /* close on every path [L7 bug table] */
    th->stat_fd = -1;
    t->nalive--;
}

/* Is this thread on a CPU right now? State is the field after ")" in
 * /proc/.../stat: R = running, S = sleeping, D = disk wait, ... */
static int thread_running(Thread *th)
{
    if (th->stat_fd < 0)
        return 1;
    char buf[512];
    ssize_t n = pread(th->stat_fd, buf, sizeof buf - 1, 0);
    if (n <= 0)
        return 1;
    buf[n] = '\0';
    char *p = strrchr(buf, ')');     /* the name may itself contain ')' */
    return p == NULL || p[1] == '\0' || p[2] == 'R';
}

static void resume(pid_t tid, int sig)
{
    /* ESRCH = the thread is already gone: not a problem here. */
    if (ptrace(PTRACE_CONT, tid, 0, (void *)(long)sig) < 0 && errno != ESRCH)
        perror("sprof: PTRACE_CONT");
}

static void open_mem(Tracer *t)
{
    if (t->memfd >= 0)
        close(t->memfd);
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/mem", (int)t->pid);
    /* /proc/<pid>/mem is a FILE whose offsets are the target's virtual
     * addresses ("everything is a file" [L6]). */
    t->memfd = open(path, O_RDONLY | O_CLOEXEC);
    if (t->memfd < 0)
        die("open /proc/<pid>/mem");
}

/*
 * The heart of the tracer: decide what one waitpid() status means.
 *
 *   exited / killed           -> forget the thread
 *   PTRACE_EVENT_STOP         -> the stop we asked for: take the sample
 *   PTRACE_EVENT_CLONE        -> the program made a new thread [L5]
 *   PTRACE_EVENT_EXEC         -> the program replaced itself (exec)
 *   anything else             -> a normal signal for the program: we must
 *                                hand it back, or we would "eat" it.
 */
static void handle_status(Tracer *t, pid_t tid, int status)
{
    long i = find_thread(t, tid);

    if (WIFEXITED(status) || WIFSIGNALED(status)) {
        if (tid == t->pid) {
            if (WIFEXITED(status))
                t->exit_code = WEXITSTATUS(status);
            else
                t->exit_signal = WTERMSIG(status);
        }
        if (i >= 0)
            mark_dead(t, i);
        return;
    }
    if (!WIFSTOPPED(status))
        return;

    /* A brand-new thread may report its first stop before its parent
     * reports the clone event. Either way, add it now. */
    if (i < 0)
        i = add_thread(t, tid);

    int sig = WSTOPSIG(status);
    int event = (unsigned)status >> 16;

    switch (event) {
    case PTRACE_EVENT_STOP: {
        Thread *th = &t->threads[i];
        if (th->want_sample && sig == SIGTRAP) {
            struct user_regs_struct regs;
            if (ptrace(PTRACE_GETREGS, tid, 0, &regs) == 0) {
                th->samples++;
                /* Threads may rename themselves (pthread_setname_np) after
                 * they start, so re-read the name at samples 1, 2, 4, 8,
                 * 16 ... (n & (n-1)) == 0 is true exactly for powers of
                 * two: cheap, and it stops costing anything quickly. */
                if ((th->samples & (th->samples - 1)) == 0)
                    read_comm(t, th);
                t->on_sample(t->ctx, t, th, &regs);
            }
        }
        /* Clear the flag on ANY event-stop so we never wait forever. */
        t->threads[i].want_sample = 0;
        resume(tid, 0);
        break;
    }
    case PTRACE_EVENT_CLONE: {
        unsigned long newtid = 0;
        if (ptrace(PTRACE_GETEVENTMSG, tid, 0, &newtid) == 0)
            add_thread(t, (pid_t)newtid);   /* auto-attached by the kernel */
        resume(tid, 0);
        break;
    }
    case PTRACE_EVENT_EXEC:
        /* After exec, the old threads are gone and the address space is
         * new: re-open /proc/<pid>/mem and ask main to re-read the maps. */
        for (size_t k = 0; k < t->nthreads; k++)
            if (t->threads[k].tid != t->pid)
                mark_dead(t, (long)k);
        open_mem(t);
        t->exec_seen = 1;
        resume(tid, 0);
        break;
    case 0:
        /* signal-delivery-stop: give the signal back to the program. */
        resume(tid, sig);
        break;
    default:
        resume(tid, 0);
        break;
    }
}

/* ---------------- starting the target ---------------- */

/*
 * Like a shell running "prog args > out.txt" [L7], with one extra step:
 * the child must wait until we are its tracer before it calls exec.
 * We use a PIPE as a "starting gun":
 *
 *   parent                                child
 *   ------                                -----
 *   pipe(p); fork()
 *                                         close(p[1])       (!)
 *                                         read(p[0]) ...blocks
 *   PTRACE_SEIZE(child)
 *   close(p[1])  -------- EOF ----------> read returns 0
 *                                         dup2(file, 1)     (optional)
 *                                         execvp(prog)
 *
 * [L7] "read() on a pipe returns 0 once EVERY writer has closed". The
 * child got a copy of p[1] from fork [L6], so it must close its own copy
 * first, otherwise it would wait forever.
 */
int tracer_launch(Tracer *t, char **argv, const char *stdout_path)
{
    int p[2];
    if (pipe(p) < 0)
        die("pipe");

    /* Empty our stdio buffers BEFORE fork, or the child would get a copy
     * of unwritten output and it could be printed twice [L7 buffering]. */
    fflush(stdout);
    fflush(stderr);

    pid_t child = fork();
    if (child < 0)
        die("fork");

    if (child == 0) {
        /* ---------------- child ---------------- */
        close(p[1]);
        char c;
        while (read(p[0], &c, 1) < 0 && errno == EINTR)
            ;                                    /* wait for EOF */
        close(p[0]);

        if (stdout_path) {
            /* [L7] "How the shell runs ls -l > out.txt": open, dup2 onto
             * descriptor 1, close the spare, exec. */
            int fd = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) {
                perror("sprof: open target output");
                _exit(127);
            }
            if (dup2(fd, STDOUT_FILENO) < 0) {
                perror("sprof: dup2");
                _exit(127);
            }
            close(fd);
        }
        execvp(argv[0], argv);
        /* Only reached if exec failed. _exit, not exit: do not flush the
         * parent's copied stdio buffers a second time. */
        fprintf(stderr, "sprof: cannot run '%s': %s\n", argv[0], strerror(errno));
        _exit(127);
    }

    /* ---------------- parent ---------------- */
    close(p[0]);
    t->pid = child;
    t->launched = 1;

    long opts = PTRACE_O_TRACECLONE    /* follow new threads           */
              | PTRACE_O_TRACEEXEC     /* tell us when exec happens    */
              | PTRACE_O_EXITKILL;     /* if sprof dies, kill target   */
    if (ptrace(PTRACE_SEIZE, child, 0, (void *)opts) < 0) {
        int saved = errno;
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        errno = saved;
        die("PTRACE_SEIZE");
    }
    add_thread(t, child);
    close(p[1]);                             /* the starting gun */

    /* Wait for the exec event; until then the child is still a copy of
     * sprof and sampling it would be meaningless. */
    for (;;) {
        int st;
        pid_t w = waitpid(child, &st, __WALL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            die("waitpid");
        }
        if (WIFSTOPPED(st) && ((unsigned)st >> 16) == PTRACE_EVENT_EXEC) {
            handle_status(t, w, st);         /* opens /proc/<pid>/mem */
            /* comm changes at exec: re-read it */
            read_comm(t, &t->threads[find_thread(t, child)]);
            return 0;
        }
        handle_status(t, w, st);
        if (t->nalive == 0)
            return -1;                       /* exec failed, child exited */
    }
}

/* ---------------- attaching to a running process ---------------- */

static int attach_new_threads(Tracer *t)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/task", (int)t->pid);
    DIR *d = opendir(path);
    if (d == NULL)
        return -1;

    int added = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        pid_t tid = (pid_t)atoi(e->d_name);
        if (find_thread(t, tid) >= 0)
            continue;
        if (ptrace(PTRACE_SEIZE, tid, 0, (void *)(long)PTRACE_O_TRACECLONE) < 0) {
            if (errno == ESRCH)
                continue;                    /* thread just exited */
            closedir(d);
            return -1;
        }
        add_thread(t, tid);
        added++;
    }
    closedir(d);
    return added;
}

int tracer_attach(Tracer *t, pid_t pid)
{
    t->pid = pid;
    t->launched = 0;

    /* Threads can be created while we read the directory, so repeat
     * until a full pass finds nothing new (after that, TRACECLONE makes
     * the kernel attach every new thread for us). */
    int n;
    do {
        n = attach_new_threads(t);
        if (n < 0) {
            if (errno == EPERM)
                fprintf(stderr,
                    "sprof: not allowed to trace pid %d.\n"
                    "  Run sprof as the same user, and either use sudo or run:\n"
                    "  echo 0 | sudo tee /proc/sys/kernel/yama/ptrace_scope\n",
                    (int)pid);
            return -1;
        }
    } while (n > 0);

    for (size_t i = 0; i < t->nthreads; i++)
        read_comm(t, &t->threads[i]);
    open_mem(t);
    return 0;
}

/* ---------------- sampling ---------------- */

void tracer_drain(Tracer *t)
{
    int st;
    pid_t w;
    /* WNOHANG: return immediately if nothing happened. */
    while ((w = waitpid(-1, &st, __WALL | WNOHANG)) > 0)
        handle_status(t, w, st);
}

void tracer_sample(Tracer *t, size_t index, int cpu_only)
{
    if (index >= t->nthreads || !t->threads[index].alive)
        return;
    pid_t tid = t->threads[index].tid;

    if (cpu_only && !thread_running(&t->threads[index]))
        return;         /* sleeping in read(), sleep(), a lock ... skip */

    uint64_t t0 = now_ns();
    if (ptrace(PTRACE_INTERRUPT, tid, 0, 0) < 0)
        return;         /* ESRCH: it just exited */
    t->threads[index].want_sample = 1;

    /* Wait only for THIS thread. Events of other threads stay queued in
     * the kernel until the next tracer_drain(). Note: t->threads may be
     * moved by realloc inside handle_status, so we look it up again by
     * index each time instead of keeping a pointer. */
    while (t->threads[index].alive && t->threads[index].want_sample) {
        int st;
        pid_t w = waitpid(tid, &st, __WALL);
        if (w < 0) {
            if (errno == EINTR)
                continue;    /* Ctrl-C: finish this sample first */
            mark_dead(t, (long)index);
            break;
        }
        handle_status(t, w, st);
    }
    t->pause_ns += now_ns() - t0;
    t->pauses++;
}

/* ---------------- the end ---------------- */

static void detach_one(Tracer *t, size_t i)
{
    pid_t tid = t->threads[i].tid;
    if (ptrace(PTRACE_INTERRUPT, tid, 0, 0) < 0) {
        mark_dead(t, (long)i);
        return;
    }
    for (;;) {
        int st;
        pid_t w = waitpid(tid, &st, __WALL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (WIFEXITED(st) || WIFSIGNALED(st))
            break;
        if (!WIFSTOPPED(st))
            continue;
        int event = (unsigned)st >> 16;
        int sig = 0;
        if (event == PTRACE_EVENT_CLONE) {
            unsigned long newtid = 0;
            if (ptrace(PTRACE_GETEVENTMSG, tid, 0, &newtid) == 0)
                add_thread(t, (pid_t)newtid);   /* detach it too, later */
        } else if (event == 0) {
            sig = WSTOPSIG(st);                 /* deliver it on detach */
        }
        ptrace(PTRACE_DETACH, tid, 0, (void *)(long)sig);
        break;
    }
    mark_dead(t, (long)i);
}

void tracer_finish(Tracer *t)
{
    if (t->launched) {
        /* We started it, so we end it. SIGKILL cannot be caught. */
        if (t->nalive > 0) {
            kill(t->pid, SIGKILL);
            t->killed_by_us = 1;
        }
        while (t->nalive > 0) {
            int st;
            pid_t w = waitpid(-1, &st, __WALL);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                break;                          /* ECHILD: all gone */
            }
            handle_status(t, w, st);
        }
    } else {
        /* We attached: leave the program running exactly as we found it. */
        for (size_t i = 0; i < t->nthreads; i++)
            if (t->threads[i].alive)
                detach_one(t, i);
    }
    if (t->memfd >= 0) {
        close(t->memfd);
        t->memfd = -1;
    }
}

void tracer_free(Tracer *t)
{
    for (size_t i = 0; i < t->nthreads; i++)
        if (t->threads[i].stat_fd >= 0)
            close(t->threads[i].stat_fd);
    free(t->threads);
    t->threads = NULL;
}
