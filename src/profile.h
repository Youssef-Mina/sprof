/*
 * profile.h - where the samples are counted (aggregated).
 *
 * Two hash tables, like the compiler's symbol table [L3]
 * ("one or several hash tables are often used; access must be
 * constant-time"):
 *
 *   function table : name  -> id, self count, total count
 *   stack table    : [id, id, id ...] -> how many samples had this stack
 */
#ifndef SPROF_PROFILE_H
#define SPROF_PROFILE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t *ids;       /* function ids, LEAF FIRST (ids[0] = running fn) */
    uint32_t depth;
    uint64_t hash;
    uint64_t count;
} StackEntry;

typedef struct {
    /* function table */
    char **names;
    uint64_t *self;      /* samples where this function was RUNNING      */
    uint64_t *total;     /* samples where it was ANYWHERE on the stack   */
    uint64_t *stamp;     /* helper so recursion is counted once per sample */
    size_t nfuncs, funcs_cap;
    int32_t *fslots;     /* open-addressing slots, -1 = empty */
    size_t fslot_cap;

    /* stack table */
    StackEntry *stacks;
    size_t nstacks, stacks_cap;
    int32_t *sslots;
    size_t sslot_cap;

    uint64_t nsamples;
} Profile;

void profile_init(Profile *p);
uint32_t profile_intern(Profile *p, const char *name);
void profile_add(Profile *p, const uint32_t *ids, uint32_t depth);
void profile_free(Profile *p);

#endif
