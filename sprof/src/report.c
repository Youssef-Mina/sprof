/*
 * report.c - build the reports in memory.
 *
 * open_memstream() gives us a FILE * whose "file" is a growing buffer in
 * memory. So we can use fprintf (stdio formatting [L7]) and afterwards
 * decide where the bytes go: the screen, a file, or both.
 */
#define _GNU_SOURCE
#include "report.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* qsort has no "context" argument, so the comparators read this. */
static const Profile *g_prof;

static int by_self_desc(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    if (g_prof->self[x] != g_prof->self[y])
        return g_prof->self[x] < g_prof->self[y] ? 1 : -1;
    if (g_prof->total[x] != g_prof->total[y])
        return g_prof->total[x] < g_prof->total[y] ? 1 : -1;
    return strcmp(g_prof->names[x], g_prof->names[y]);
}

static int by_count_desc(const void *a, const void *b)
{
    const StackEntry *x = &g_prof->stacks[*(const uint32_t *)a];
    const StackEntry *y = &g_prof->stacks[*(const uint32_t *)b];
    if (x->count != y->count)
        return x->count < y->count ? 1 : -1;
    return 0;
}

/*
 * BONUS - statistics: sampling is like an opinion poll. If a function got
 * k of n samples, the best estimate of its share is p = k/n, and with 95%
 * confidence the true share is within  p +- 1.96 * sqrt(p(1-p)/n)
 * (normal approximation of the binomial distribution). Few samples ->
 * wide interval -> "run longer before you trust the ranking".
 */
static double ci95(uint64_t k, uint64_t n)
{
    if (n == 0)
        return 0.0;
    double p = (double)k / (double)n;
    return 1.96 * sqrt(p * (1.0 - p) / (double)n) * 100.0;
}

/* Print a stack root-first: "main > work > multiply". ids[] is leaf-first,
 * so we walk it backwards. Very deep stacks are shortened in the middle. */
static void print_path(FILE *f, const Profile *p, const StackEntry *e)
{
    const uint32_t keep_root = 3, keep_leaf = 5;
    for (uint32_t k = 0; k < e->depth; k++) {
        uint32_t i = e->depth - 1 - k;              /* root first */
        if (e->depth > keep_root + keep_leaf + 1 &&
            k == keep_root) {
            fprintf(f, " > ...");
            k = e->depth - keep_leaf - 1;
            continue;
        }
        fprintf(f, "%s%s", k ? " > " : "", p->names[e->ids[i]]);
    }
}

char *report_text(const Profile *p, const ReportInfo *info, size_t *len)
{
    char *buf = NULL;
    FILE *f = open_memstream(&buf, len);
    if (f == NULL)
        die("open_memstream");

    const Tracer *t = info->tracer;
    uint64_t n = p->nsamples;

    fprintf(f, "\n=== sprof report ===\n");
    fprintf(f, "target   : %s (pid %d)\n", info->target, (int)t->pid);
    if (t->exit_code >= 0)
        fprintf(f, "status   : exited with code %d\n", t->exit_code);
    else if (t->killed_by_us)
        fprintf(f, "status   : stopped by sprof when sampling ended\n");
    else if (t->exit_signal > 0)
        fprintf(f, "status   : killed by signal %d (%s)\n",
                t->exit_signal, strsignal(t->exit_signal));
    else
        fprintf(f, "status   : still running when sampling stopped\n");
    fprintf(f, "duration : %.2f s at %d Hz%s, mode = %s\n", info->seconds,
            info->hz, info->jitter ? " (jittered)" : "",
            info->cpu_only ? "cpu (running threads only)" : "wall (all threads)");
    fprintf(f, "samples  : %llu in %zu unique stacks, %zu functions\n",
            (unsigned long long)n, p->nstacks, p->nfuncs);
    if (t->pauses)
        fprintf(f, "overhead : target paused %.1f us per sample on average\n",
                (double)t->pause_ns / (double)t->pauses / 1000.0);

    if (n == 0) {
        fprintf(f, "\nNo samples. The program may be too short, or (in cpu mode)\n"
                   "it was always sleeping. Try -F 997, or --wall.\n");
        fclose(f);
        return buf;
    }

    /* ---- flat profile ---- */
    uint32_t *order = xmalloc(p->nfuncs * sizeof(uint32_t));
    for (uint32_t i = 0; i < p->nfuncs; i++)
        order[i] = i;
    g_prof = p;
    qsort(order, p->nfuncs, sizeof(uint32_t), by_self_desc);

    fprintf(f, "\nFlat profile  (self = running in this function,"
               " total = this function or anything it called)\n");
    fprintf(f, "  %6s %7s %7s  %6s %7s  %s\n",
            "self%", "+-95%", "self", "total%", "total", "function");
    size_t shown = 0;
    for (size_t k = 0; k < p->nfuncs && shown < (size_t)info->top; k++) {
        uint32_t i = order[k];
        if (p->self[i] == 0)
            break;
        fprintf(f, "  %5.1f%% %6.1f%% %7llu  %5.1f%% %7llu  %s\n",
                100.0 * (double)p->self[i] / (double)n, ci95(p->self[i], n),
                (unsigned long long)p->self[i],
                100.0 * (double)p->total[i] / (double)n,
                (unsigned long long)p->total[i], p->names[i]);
        shown++;
    }
    free(order);

    /* ---- hottest call paths ---- */
    uint32_t *sorder = xmalloc(p->nstacks * sizeof(uint32_t));
    for (uint32_t i = 0; i < p->nstacks; i++)
        sorder[i] = i;
    qsort(sorder, p->nstacks, sizeof(uint32_t), by_count_desc);

    fprintf(f, "\nHottest call paths (root > ... > running function)\n");
    for (size_t k = 0; k < p->nstacks && k < 8; k++) {
        const StackEntry *e = &p->stacks[sorder[k]];
        fprintf(f, "  %5.1f%% %6llu  ", 100.0 * (double)e->count / (double)n,
                (unsigned long long)e->count);
        print_path(f, p, e);
        fputc('\n', f);
    }
    free(sorder);

    /* ---- per thread ---- */
    fprintf(f, "\nThreads\n  %8s  %-16s %8s\n", "tid", "name", "samples");
    for (size_t i = 0; i < t->nthreads; i++) {
        const Thread *th = &t->threads[i];
        if (th->samples == 0)
            continue;
        fprintf(f, "  %8d  %-16s %8llu  (%.1f%%)\n", (int)th->tid, th->comm,
                (unsigned long long)th->samples,
                100.0 * (double)th->samples / (double)n);
    }

    if (n < 100)
        fprintf(f, "\nNote: only %llu samples, so the percentages are rough "
                   "(see the +-95%% column). Sample longer or use a higher -F.\n",
                (unsigned long long)n);

    /* fclose writes the final bytes into buf and sets *len [L7: flush on
     * fclose]. Only after fclose may we use buf. */
    fclose(f);
    return buf;
}

/*
 * Folded stacks: one line per unique stack, root first, ';' between
 * frames, then the count:   main;work;multiply 186
 * This is the input format of flamegraph.pl and https://speedscope.app
 */
char *report_folded(const Profile *p, size_t *len)
{
    char *buf = NULL;
    FILE *f = open_memstream(&buf, len);
    if (f == NULL)
        die("open_memstream");
    for (size_t s = 0; s < p->nstacks; s++) {
        const StackEntry *e = &p->stacks[s];
        for (uint32_t k = 0; k < e->depth; k++)
            fprintf(f, "%s%s", k ? ";" : "", p->names[e->ids[e->depth - 1 - k]]);
        fprintf(f, " %llu\n", (unsigned long long)e->count);
    }
    fclose(f);
    return buf;
}
