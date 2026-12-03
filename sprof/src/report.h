/*
 * report.h - turn the counted samples into text a human can read,
 * and into "folded stacks" that flame-graph tools understand.
 */
#ifndef SPROF_REPORT_H
#define SPROF_REPORT_H

#include <stddef.h>
#include "profile.h"
#include "tracer.h"

typedef struct {
    const char *target;      /* command line or "pid 1234" */
    double seconds;          /* how long we sampled        */
    int hz;
    int cpu_only;
    int jitter;
    int top;                 /* how many functions to list */
    const Tracer *tracer;
} ReportInfo;

/* Both return a malloc'ed buffer (caller frees) and its length. */
char *report_text(const Profile *p, const ReportInfo *info, size_t *len);
char *report_folded(const Profile *p, size_t *len);

#endif
