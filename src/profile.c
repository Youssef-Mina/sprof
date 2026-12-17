/*
 * profile.c - two hash tables with open addressing (linear probing).
 *
 * How a lookup works:
 *   slot = hash(key) % capacity
 *   while slot is used and holds a different key: slot = slot + 1
 *   -> either we find the key, or an empty slot where we insert it.
 * We keep the table at most 70% full (then double it), so the average
 * lookup touches only one or two slots: constant time.
 */
#include "profile.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

/* FNV-1a: a simple, well-known hash. Mix each byte in with xor, then
 * multiply by a prime so every bit of input affects the result. */
static uint64_t fnv1a(const void *data, size_t len, uint64_t h)
{
    const unsigned char *p = data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
#define FNV_SEED 14695981039346656037ull

static int32_t *new_slots(size_t cap)
{
    int32_t *s = xmalloc(cap * sizeof(int32_t));
    for (size_t i = 0; i < cap; i++)
        s[i] = -1;                          /* -1 means "empty" */
    return s;
}

void profile_init(Profile *p)
{
    memset(p, 0, sizeof *p);
    p->fslot_cap = 256;
    p->fslots = new_slots(p->fslot_cap);
    p->sslot_cap = 1024;
    p->sslots = new_slots(p->sslot_cap);
}

/* ---------------- function table ---------------- */

static void grow_funcs(Profile *p)
{
    /* 1) grow the arrays that hold the data */
    if (p->nfuncs == p->funcs_cap) {
        p->funcs_cap = p->funcs_cap ? p->funcs_cap * 2 : 64;
        p->names = xrealloc(p->names, p->funcs_cap * sizeof(char *));
        p->self  = xrealloc(p->self,  p->funcs_cap * sizeof(uint64_t));
        p->total = xrealloc(p->total, p->funcs_cap * sizeof(uint64_t));
        p->stamp = xrealloc(p->stamp, p->funcs_cap * sizeof(uint64_t));
    }
    /* 2) keep the slot table under 70% full: rebuild it twice as big */
    if ((p->nfuncs + 1) * 10 > p->fslot_cap * 7) {
        free(p->fslots);
        p->fslot_cap *= 2;
        p->fslots = new_slots(p->fslot_cap);
        for (size_t i = 0; i < p->nfuncs; i++) {
            const char *n = p->names[i];
            size_t s = fnv1a(n, strlen(n), FNV_SEED) % p->fslot_cap;
            while (p->fslots[s] != -1)
                s = (s + 1) % p->fslot_cap;
            p->fslots[s] = (int32_t)i;
        }
    }
}

/* Return the id of name, adding it if it is new ("interning"). */
uint32_t profile_intern(Profile *p, const char *name)
{
    size_t len = strlen(name);
    size_t s = fnv1a(name, len, FNV_SEED) % p->fslot_cap;
    while (p->fslots[s] != -1) {
        if (strcmp(p->names[p->fslots[s]], name) == 0)
            return (uint32_t)p->fslots[s];  /* found */
        s = (s + 1) % p->fslot_cap;         /* linear probing */
    }

    /* Not found: insert. Growing may rebuild the slots, so search again
     * for an empty slot afterwards. */
    grow_funcs(p);
    uint32_t id = (uint32_t)p->nfuncs++;
    p->names[id] = xstrdup(name);
    p->self[id] = p->total[id] = 0;
    p->stamp[id] = 0;

    s = fnv1a(name, len, FNV_SEED) % p->fslot_cap;
    while (p->fslots[s] != -1)
        s = (s + 1) % p->fslot_cap;
    p->fslots[s] = (int32_t)id;
    return id;
}

/* ---------------- stack table ---------------- */

static int same_stack(const StackEntry *e, uint64_t h,
                      const uint32_t *ids, uint32_t depth)
{
    return e->hash == h && e->depth == depth &&
           memcmp(e->ids, ids, depth * sizeof(uint32_t)) == 0;
}

static void grow_stacks(Profile *p)
{
    if (p->nstacks == p->stacks_cap) {
        p->stacks_cap = p->stacks_cap ? p->stacks_cap * 2 : 256;
        p->stacks = xrealloc(p->stacks, p->stacks_cap * sizeof(StackEntry));
    }
    if ((p->nstacks + 1) * 10 > p->sslot_cap * 7) {
        free(p->sslots);
        p->sslot_cap *= 2;
        p->sslots = new_slots(p->sslot_cap);
        for (size_t i = 0; i < p->nstacks; i++) {
            size_t s = p->stacks[i].hash % p->sslot_cap;
            while (p->sslots[s] != -1)
                s = (s + 1) % p->sslot_cap;
            p->sslots[s] = (int32_t)i;
        }
    }
}

/* Record ONE sample whose call stack is ids[0..depth-1] (leaf first). */
void profile_add(Profile *p, const uint32_t *ids, uint32_t depth)
{
    if (depth == 0)
        return;
    p->nsamples++;

    /* self: only the function that was actually running */
    p->self[ids[0]]++;

    /* total: every function on the stack, but ONCE per sample.
     * With recursion f->f->f, f appears 3 times; the stamp remembers
     * "already counted in sample number nsamples". O(depth), no extra
     * memory per sample. */
    for (uint32_t i = 0; i < depth; i++) {
        if (p->stamp[ids[i]] != p->nsamples) {
            p->stamp[ids[i]] = p->nsamples;
            p->total[ids[i]]++;
        }
    }

    /* Find this exact stack in the stack table, or insert it. */
    uint64_t h = fnv1a(ids, depth * sizeof(uint32_t), FNV_SEED);
    size_t s = h % p->sslot_cap;
    while (p->sslots[s] != -1) {
        StackEntry *e = &p->stacks[p->sslots[s]];
        if (same_stack(e, h, ids, depth)) {
            e->count++;
            return;
        }
        s = (s + 1) % p->sslot_cap;
    }

    grow_stacks(p);
    StackEntry *e = &p->stacks[p->nstacks];
    e->ids = xmalloc(depth * sizeof(uint32_t));
    memcpy(e->ids, ids, depth * sizeof(uint32_t));
    e->depth = depth;
    e->hash = h;
    e->count = 1;

    s = h % p->sslot_cap;
    while (p->sslots[s] != -1)
        s = (s + 1) % p->sslot_cap;
    p->sslots[s] = (int32_t)p->nstacks;
    p->nstacks++;
}

/* One free per malloc [L4]. */
void profile_free(Profile *p)
{
    for (size_t i = 0; i < p->nfuncs; i++)
        free(p->names[i]);
    for (size_t i = 0; i < p->nstacks; i++)
        free(p->stacks[i].ids);
    free(p->names);
    free(p->self);
    free(p->total);
    free(p->stamp);
    free(p->fslots);
    free(p->stacks);
    free(p->sslots);
    memset(p, 0, sizeof *p);
}
