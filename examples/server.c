/*
 * server.c - a long-running program to practise ATTACH mode (-p PID).
 *
 * It loops forever: does some work, then sleeps a little, like a server
 * handling requests. Start it, then:  sudo ./sprof -p $(pgrep server) -d 3
 *
 * Because it sleeps half the time, compare:
 *   sprof -p PID -d 3          cpu mode: only compute_request shows up
 *   sprof -p PID -d 3 --wall   wall mode: the sleep (nanosleep) shows up too
 */
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define NOINLINE __attribute__((noinline))

static volatile unsigned long sink;

NOINLINE static unsigned long hash_bytes(unsigned long seed)
{
    unsigned long h = 1469598103934665603ul;
    for (int i = 0; i < 2000000; i++)
        h = (h ^ (seed + (unsigned long)i)) * 1099511628211ul;
    return h;
}

NOINLINE static void compute_request(int id)
{
    sink = hash_bytes((unsigned long)id);
}

NOINLINE static void wait_for_request(void)
{
    struct timespec ts = { 0, 5 * 1000 * 1000 };   /* 5 ms */
    nanosleep(&ts, NULL);
}

int main(void)
{
    printf("server: pid %d, press Ctrl-C to stop\n", (int)getpid());
    fflush(stdout);
    for (int id = 0;; id++) {
        wait_for_request();
        compute_request(id);
    }
}
