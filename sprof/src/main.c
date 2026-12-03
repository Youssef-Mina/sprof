/*
 * sprof - a sampling profiler for Linux x86-64.
 *
 *   sprof [options] -- ./program args...     start a program and profile it
 *   sprof [options] -p PID                   profile a program already running
 *
 * The idea in one sentence: about 99 times per second, stop each thread
 * for a few microseconds, write down which functions are on its stack,
 * and let it continue. Functions that appear in many samples are where
 * the time goes.
 *
 * This file only parses options and runs the sampling loop. The real
 * work is in:
 *   tracer.c   ptrace: start/attach, stop a thread, read its registers
 *   unwind.c   walk the stack frames to get the list of return addresses
 *   symbols.c  address -> function name (via /proc/pid/maps and ELF)
 *   profile.c  hash tables that count samples
 *   report.c   the text report and the flame-graph file
 */
#define _GNU_SOURCE
#include "profile.h"
#include "report.h"
#include "symbols.h"
#include "tracer.h"
#include "unwind.h"
#include "util.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Set by the SIGINT handler. volatile sig_atomic_t is the only type that is
 * safe to write from a signal handler and read in normal code. */
static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* Everything the sample callback needs. */
typedef struct {
    Profile prof;
    SymbolTable syms;
} Sampler;

/*
 * Called by the tracer while ONE thread is stopped. Steps:
 *   1. walk its stack -> list of addresses   (unwind.c)
 *   2. each address   -> function name       (symbols.c)
 *   3. name           -> small integer id    (profile.c hash table)
 *   4. count the stack                       (profile.c)
 */
static void take_sample(void *ctx, Tracer *t, Thread *th,
                        const struct user_regs_struct *regs)
{
    (void)th;
    Sampler *s = ctx;
    uint64_t pcs[MAX_DEPTH];
    uint32_t ids[MAX_DEPTH];
    char name[256];

    uint64_t leaf_start = symtab_func_start(&s->syms, regs->rip);
    int n = unwind_stack(t->memfd, regs->rip, regs->rbp, regs->rsp,
                         leaf_start, pcs, MAX_DEPTH);
    int depth = 0;
    for (int i = 0; i < n; i++) {
        /* A return address points to the instruction AFTER the call. If
         * the call was the last instruction of a function, that address
         * already belongs to the next function, so look up addr - 1. */
        uint64_t addr = (i == 0) ? pcs[i] : pcs[i] - 1;
        symtab_resolve(&s->syms, addr, name, sizeof name);
        uint32_t id = profile_intern(&s->prof, name);

        /* Inside a library without a full symbol table (e.g. libc keeps
         * only exported names) several internal functions in a row all
         * become "[libc.so.6]". Keep just one of them. */
        if (name[0] == '[' && depth > 0 && ids[depth - 1] == id)
            continue;
        ids[depth++] = id;
    }
    profile_add(&s->prof, ids, (uint32_t)depth);
}

static void usage(FILE *out)
{
    fprintf(out,
        "usage: sprof [options] -- program [args...]\n"
        "       sprof [options] -p PID\n"
        "\n"
        "options:\n"
        "  -F HZ        samples per second (default 99)\n"
        "  -d SECONDS   stop after this many seconds (default: until exit/Ctrl-C)\n"
        "  -p PID       attach to a running process\n"
        "  -n N         show the top N functions (default 15)\n"
        "  -o FILE      also save the report to FILE (atomic + fsync)\n"
        "  -f FILE      save folded stacks for flame graphs to FILE\n"
        "  -O FILE      send the program's stdout to FILE (like '> FILE')\n"
        "  -w, --wall   sample sleeping threads too (default: only running ones)\n"
        "  --no-jitter  sample at exactly regular intervals\n"
        "  -h           this help\n"
        "\n"
        "Build your program with -fno-omit-frame-pointer to get full stacks.\n");
}

int main(int argc, char **argv)
{
    int hz = 99, top = 15, cpu_only = 1, jitter = 1;
    double duration = 0;
    pid_t attach_pid = 0;
    const char *report_path = NULL, *folded_path = NULL, *target_out = NULL;

    static const struct option longopts[] = {
        { "wall",      no_argument, NULL, 'w' },
        { "no-jitter", no_argument, NULL, 'J' },
        { "help",      no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 },
    };
    /* The leading '+' stops option parsing at the first non-option, so
     * "sprof ./prog -x" passes -x to prog, not to sprof. */
    int c;
    while ((c = getopt_long(argc, argv, "+F:d:p:n:o:f:O:wh", longopts, NULL)) != -1) {
        switch (c) {
        case 'F': hz = atoi(optarg); break;
        case 'd': duration = atof(optarg); break;
        case 'p': attach_pid = (pid_t)atoi(optarg); break;
        case 'n': top = atoi(optarg); break;
        case 'o': report_path = optarg; break;
        case 'f': folded_path = optarg; break;
        case 'O': target_out = optarg; break;
        case 'w': cpu_only = 0; break;
        case 'J': jitter = 0; break;
        case 'h': usage(stdout); return 0;
        default:  usage(stderr); return 2;
        }
    }
    if (hz < 1 || hz > 10000 || top < 1 ||
        (attach_pid == 0 && optind >= argc) || (attach_pid != 0 && optind < argc)) {
        usage(stderr);
        return 2;
    }

    /* SIGINT (Ctrl-C) and SIGTERM end the sampling, then we still print
     * the report. No SA_RESTART: a blocked sleep or waitpid returns with
     * EINTR so the loop sees g_stop quickly [L6 EINTR]. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    Sampler s;
    profile_init(&s.prof);
    Tracer tr;
    tracer_init(&tr, take_sample, &s);

    char target[512];
    if (attach_pid) {
        if (tracer_attach(&tr, attach_pid) < 0) {
            fprintf(stderr, "sprof: cannot attach to pid %d: %s\n",
                    (int)attach_pid, strerror(errno));
            return 1;
        }
        snprintf(target, sizeof target, "attached");
    } else {
        if (tracer_launch(&tr, &argv[optind], target_out) < 0) {
            fprintf(stderr, "sprof: the program did not start\n");
            return 1;
        }
        /* Join argv into one string for the report header. */
        size_t used = 0;
        target[0] = '\0';
        for (int i = optind; i < argc && used < sizeof target - 1; i++)
            used += (size_t)snprintf(target + used, sizeof target - used,
                                     "%s%s", i > optind ? " " : "", argv[i]);
    }
    fprintf(stderr, "sprof: sampling pid %d at %d Hz (%s mode), Ctrl-C to stop\n",
            (int)tr.pid, hz, cpu_only ? "cpu" : "wall");

    symtab_init(&s.syms, tr.pid);
    if (symtab_refresh(&s.syms) < 0)
        die("read /proc/<pid>/maps");
    tr.exec_seen = 0;

    /* ---------------- the sampling loop ---------------- */
    const uint64_t period = 1000000000ull / (uint64_t)hz;
    uint64_t rng = (uint64_t)now_ns() | 1;     /* xorshift needs non-zero */
    uint64_t start = now_ns(), next = start;
    size_t *snapshot = NULL;

    while (!g_stop && tr.nalive > 0) {
        /*
         * BONUS - jitter against aliasing: if the program does something
         * every 10 ms and we sample every 10 ms, we would always hit the
         * same moment and get a biased picture (like a strobe light making
         * a wheel look still). 99 Hz instead of 100 Hz helps; a random
         * +-25% offset on each period removes the lock-step completely,
         * while the AVERAGE rate stays hz.
         */
        uint64_t delay = period;
        if (jitter) {
            uint64_t quarter = period / 4;
            delay = period - quarter + rng_next(&rng) % (2 * quarter + 1);
        }
        next += delay;

        /* Sleep until an ABSOLUTE time, so the time we spend sampling does
         * not slowly shift the schedule. */
        struct timespec ts = { (time_t)(next / 1000000000ull),
                               (long)(next % 1000000000ull) };
        int err = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        if (err == EINTR)
            continue;               /* Ctrl-C: the loop test sees g_stop */

        uint64_t now = now_ns();
        if (now > next + period)
            next = now;             /* we fell behind: do not burst */

        tracer_drain(&tr);          /* new threads, signals, exits */
        if (tr.exec_seen) {         /* program ran exec: new code */
            symtab_refresh(&s.syms);
            tr.exec_seen = 0;
        }

        /* tracer_sample may add threads to the array, so first copy the
         * list of indexes we want to visit in this round. */
        size_t count = tr.nthreads;
        snapshot = xrealloc(snapshot, (count ? count : 1) * sizeof(size_t));
        for (size_t i = 0; i < count; i++)
            snapshot[i] = i;
        for (size_t i = 0; i < count; i++)
            tracer_sample(&tr, snapshot[i], cpu_only);

        if (duration > 0 && (double)(now_ns() - start) / 1e9 >= duration)
            break;
    }
    free(snapshot);
    double seconds = (double)(now_ns() - start) / 1e9;

    tracer_drain(&tr);
    tracer_finish(&tr);   /* kill what we started, detach from the rest */

    /* ---------------- reports ---------------- */
    ReportInfo info = {
        .target = target, .seconds = seconds, .hz = hz,
        .cpu_only = cpu_only, .jitter = jitter, .top = top, .tracer = &tr,
    };
    size_t len;
    char *text = report_text(&s.prof, &info, &len);

    /* Where does the report go?
     *  - with -O the program's stdout went to a file, so stdout is ours;
     *  - otherwise the program printed to stdout, so we use stderr and
     *    the two outputs never mix.
     * write_all handles short writes [L6]. */
    int out_fd = target_out ? STDOUT_FILENO : STDERR_FILENO;
    if (write_all(out_fd, text, len) < 0)
        perror("sprof: write report");

    int status = 0;
    if (report_path) {
        if (save_atomic(report_path, text, len) < 0) {
            perror("sprof: save report");
            status = 1;
        } else {
            fprintf(stderr, "sprof: report saved to %s\n", report_path);
        }
    }
    free(text);

    if (folded_path) {
        char *folded = report_folded(&s.prof, &len);
        if (save_atomic(folded_path, folded, len) < 0) {
            perror("sprof: save folded stacks");
            status = 1;
        } else {
            fprintf(stderr, "sprof: folded stacks saved to %s "
                            "(open in speedscope.app or flamegraph.pl)\n",
                    folded_path);
        }
        free(folded);
    }

    symtab_free(&s.syms);
    profile_free(&s.prof);
    tracer_free(&tr);
    return status;
}
