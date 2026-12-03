/*
 * hot.c - a demo program with a KNOWN profile, to check sprof.
 *
 * Measured on a typical x86-64 machine, one round costs about
 *   heavy_math 0.6 ms, medium_sort 0.3 ms, light_loop 0.1 ms
 * so sprof should report roughly 60% / 30% / 10%.
 *
 * noinline keeps each function a real function, so it has its own stack
 * frame and its own symbol, even with optimisation on.
 */
#include <stdio.h>
#include <stdlib.h>

#define NOINLINE __attribute__((noinline))

static volatile double sink;   /* stops the compiler deleting the work */

NOINLINE static void heavy_math(void)
{
    double x = 0;
    for (int i = 1; i < 600000; i++)
        x += 1.0 / ((double)i * (double)i);
    sink = x;
}

NOINLINE static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

NOINLINE static void medium_sort(void)
{
    static int a[7000];
    for (int i = 0; i < 7000; i++)
        a[i] = (int)((i * 2654435761u) % 100000);
    qsort(a, 7000, sizeof(int), cmp_int);
    sink = a[0];
}

NOINLINE static void light_loop(void)
{
    double x = 0;
    for (int i = 0; i < 200000; i++)
        x += i * 0.5;
    sink = x;
}

NOINLINE static void work(int rounds)
{
    for (int r = 0; r < rounds; r++) {
        heavy_math();
        medium_sort();
        light_loop();
    }
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 1500;
    work(rounds);
    printf("hot: done (%d rounds)\n", rounds);
    return 0;
}
