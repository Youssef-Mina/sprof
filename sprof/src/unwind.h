/*
 * unwind.h - walk the stack of a stopped thread using frame pointers.
 * Lecture link: [L4] "Stack frames" (one frame per call, return address).
 */
#ifndef SPROF_UNWIND_H
#define SPROF_UNWIND_H

#include <stdint.h>

#define MAX_DEPTH 64

/* Fill pcs[] with the program counter, then each return address.
 * pcs[0] = where the thread IS, pcs[1] = who called it, ...
 * memfd is an open /proc/<pid>/mem.
 * leaf_start = run-time start address of the function containing rip
 * (0 if unknown); used by the leaf-frame recovery (see unwind.c).
 * Returns the number of entries. */
int unwind_stack(int memfd, uint64_t rip, uint64_t rbp, uint64_t rsp,
                 uint64_t leaf_start, uint64_t *pcs, int max);

#endif
