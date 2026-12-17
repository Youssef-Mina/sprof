/*
 * threads.c - a multithreaded demo [L5].
 *
 * Two worker threads do different work while main waits in pthread_join.
 * In cpu mode sprof should show worker_fast and worker_slow but almost no
 * main (it is sleeping). With --wall, main appears too, blocked in join.
 */
#define _GNU_SOURCE        /* for pthread_setname_np */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#define NOINLINE __attribute__((noinline))

static volatile double sink;

NOINLINE static double crunch(long n)
{
    double x = 0;
    for (long i = 1; i < n; i++)
        x += 1.0 / (double)i;
    return x;
}

NOINLINE static void *worker_fast(void *arg)
{
    long rounds = (long)arg;
    for (long r = 0; r < rounds; r++)
        sink = crunch(200000 + (r & 1));   /* depends on r: cannot be hoisted */
    return NULL;
}

NOINLINE static void *worker_slow(void *arg)
{
    long rounds = (long)arg;
    for (long r = 0; r < rounds; r++)
        sink = crunch(600000 + (r & 1));   /* 3x more work per round */
    return NULL;
}

int main(int argc, char **argv)
{
    long rounds = argc > 1 ? atol(argv[1]) : 1500;
    pthread_t a, b;

    if (pthread_create(&a, NULL, worker_fast, (void *)rounds) != 0 ||
        pthread_create(&b, NULL, worker_slow, (void *)rounds) != 0) {
        perror("pthread_create");
        return 1;
    }
    pthread_setname_np(a, "fast");
    pthread_setname_np(b, "slow");

    pthread_join(a, NULL);
    pthread_join(b, NULL);
    printf("threads: done\n");
    return 0;
}
