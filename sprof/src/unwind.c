/*
 * unwind.c - frame-pointer stack walking on x86-64.
 *
 * When code is compiled with -fno-omit-frame-pointer, every function
 * starts with:
 *
 *     push %rbp          ; save the caller's frame pointer
 *     mov  %rsp, %rbp    ; rbp now points at our own frame
 *
 * So the stack is a LINKED LIST of frames  [L4 "Stack frames" slide]:
 *
 *   high addresses
 *     | ...                     |
 *     | return addr into main   |  <- [rbp_work + 8]
 *     | saved rbp of main  -----+--> main's frame
 *     | locals of work          |  <- rbp_work
 *     | return addr into work   |  <- [rbp_leaf + 8]
 *     | saved rbp of work  -----+--> work's frame
 *     | locals of leaf          |  <- rbp (register) when we stop leaf
 *   low addresses  (the stack grows DOWN)
 *
 * Each step: ret = *(rbp + 8);  rbp = *(rbp).
 */
#define _GNU_SOURCE
#include "unwind.h"

#include <string.h>
#include <unistd.h>

#if !defined(__x86_64__)
#error "sprof walks x86-64 frame pointers; build it on x86-64 Linux"
#endif

/* Read n bytes of the target's memory at address addr.
 * [L7] pread on /proc/<pid>/mem: the file offset IS the virtual address
 * in the target. pread takes the offset as an argument and never moves a
 * shared file offset ("everything is a file" [L6]). */
static int read_mem(int memfd, uint64_t addr, void *buf, size_t n)
{
    return pread(memfd, buf, n, (off_t)addr) == (ssize_t)n ? 0 : -1;
}

/*
 * BONUS - leaf-frame recovery with call-site verification.
 *
 * Problem: GCC does not build a frame in LEAF functions (functions that
 * call nothing), and no function has built its frame yet while it is on
 * its very first instruction. In both cases rbp still points at the
 * CALLER's frame, so a plain walk skips the caller:
 *     real stack:   main > work > heavy_math
 *     plain walk:   main > heavy_math                  (work is lost)
 *
 * Idea: the return address that the CALL instruction pushed may still be
 * on top of the stack, at [rsp] (or [rsp+8] after one push). But the top
 * of the stack can hold any data, so we PROVE it is a return address:
 *
 *   A direct call is 5 bytes:  E8 <rel32>,  target = ret + rel32.
 *   So if the 5 bytes before the candidate are E8 xx xx xx xx and
 *   candidate + rel32 == start of the function we are in, then that call
 *   really is the call that entered our function. Random data passes this
 *   test with a chance of about 1 in 2^40.
 */
static uint64_t recover_leaf_caller(int memfd, uint64_t rsp, uint64_t leaf_start)
{
    for (int k = 0; k < 2; k++) {
        uint64_t cand;
        unsigned char call[5];
        if (read_mem(memfd, rsp + 8 * (uint64_t)k, &cand, sizeof cand) < 0 ||
            cand < 5 ||
            read_mem(memfd, cand - 5, call, sizeof call) < 0)
            continue;
        if (call[0] != 0xE8)
            continue;
        int32_t rel;
        memcpy(&rel, call + 1, sizeof rel);   /* x86 is little-endian */
        if (cand + (uint64_t)(int64_t)rel == leaf_start)
            return cand;
    }
    return 0;
}

int unwind_stack(int memfd, uint64_t rip, uint64_t rbp, uint64_t rsp,
                 uint64_t leaf_start, uint64_t *pcs, int max)
{
    int n = 0;
    pcs[n++] = rip;                 /* frame 0: the current instruction */

    uint64_t recovered = 0;
    if (leaf_start != 0) {
        recovered = recover_leaf_caller(memfd, rsp, leaf_start);
        if (recovered)
            pcs[n++] = recovered;
    }

    uint64_t fp = rbp;
    while (n < max) {
        /* Sanity checks so garbage never sends us wandering:
         *  - 0 marks the outermost frame,
         *  - frames are 8-byte aligned,
         *  - a frame must be above the stack pointer (stack grows down). */
        if (fp == 0 || (fp & 7) != 0 || fp < rsp)
            break;

        uint64_t frame[2];          /* frame[0] = saved rbp, frame[1] = ret */
        if (read_mem(memfd, fp, frame, sizeof frame) < 0)
            break;                  /* unreadable: stop, keep what we have */

        uint64_t next_fp = frame[0], ret = frame[1];
        if (ret == 0)
            break;
        /* If the function DID have a frame, the walk finds the same
         * return address we recovered: do not count it twice. */
        if (!(n == 2 && recovered && ret == recovered))
            pcs[n++] = ret;

        /* The caller's frame must be HIGHER, otherwise we would loop. */
        if (next_fp <= fp)
            break;
        fp = next_fp;
    }
    return n;
}
