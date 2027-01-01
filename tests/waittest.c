/*
 * WynlandOS - test-wyn 75: how quickly threads and programs wait for each
 * other -- what a Windows game under Wine does thousands of times a frame
 * (every wait goes to wineserver over a socket and back). Static, so the
 * same file runs on Linux for comparison. Under half a minute.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3; }
static int fails;
static void say(const char *what, double us, double most)
{
    const int bad = most > 0 && us > most;
    fails += bad;
    printf("%s %-58s %9.2f us%s\n", bad ? "FAIL" : "ok  ", what, us, bad ? "  (too slow)" : "");
    fflush(stdout);
}
static long fx(int *a, int op, int v, struct timespec *t) { return syscall(SYS_futex, a, op | FUTEX_PRIVATE_FLAG, v, t, 0, 0); }

/* two threads, one wake each way */
static int ball;
#define N 20000
static void *pong(void *x)
{
    (void)x;
    for (int i = 0; i < N; i++) {
        while (__atomic_load_n(&ball, __ATOMIC_ACQUIRE) != 1) fx(&ball, FUTEX_WAIT, 0, 0);
        __atomic_store_n(&ball, 0, __ATOMIC_RELEASE);
        fx(&ball, FUTEX_WAKE, 1, 0);
    }
    return 0;
}
static void futexes(void)
{
    pthread_t t;
    pthread_create(&t, 0, pong, 0);
    const double a = now();
    for (int i = 0; i < N; i++) {
        __atomic_store_n(&ball, 1, __ATOMIC_RELEASE);
        fx(&ball, FUTEX_WAKE, 1, 0);
        while (__atomic_load_n(&ball, __ATOMIC_ACQUIRE) != 0) fx(&ball, FUTEX_WAIT, 1, 0);
    }
    say("a thread wakes another and is woken (futex)", (now() - a) / N, 60);
    pthread_join(t, 0);
}

/* as wineserver: one process in epoll, its clients ask over a socket and
   read the answer from a pipe */
typedef struct { int req[2], rep[2]; } Link;
static void server(Link *l, int n)
{
    int ep = epoll_create1(0), left = n;
    for (int i = 0; i < n; i++) {
        struct epoll_event e = { EPOLLIN | EPOLLHUP, { .u32 = (uint32_t)i } };
        epoll_ctl(ep, EPOLL_CTL_ADD, l[i].req[1], &e);
    }
    while (left) {
        struct epoll_event e[16];
        const int k = epoll_wait(ep, e, 16, -1);
        for (int i = 0; i < k; i++) {
            char b[64];
            Link *c = &l[e[i].data.u32];
            if (read(c->req[1], b, 64) <= 0) { epoll_ctl(ep, EPOLL_CTL_DEL, c->req[1], 0); left--; continue; }
            if (write(c->rep[1], b, 64) != 64) _exit(1);
        }
    }
    _exit(0);
}
static int g_asks;
static Link *g_first;
static char g_dist[200];
static int cmp(const void *a, const void *b) { const float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
static void *client(void *x)
{
    Link *l = x;
    char b[64] = { 0 };
    float *t = l == g_first ? malloc(sizeof *t * (size_t)g_asks) : 0;
    double was = now();
    for (int i = 0; i < g_asks; i++) {
        if (write(l->req[0], b, 64) != 64 || read(l->rep[0], b, 64) != 64) return (void *)1;
        if (t) { const double n = now(); t[i] = (float)(n - was); was = n; }
    }
    if (t) {
        qsort(t, (size_t)g_asks, sizeof *t, cmp);
        int slow = 0;
        for (int i = 0; i < g_asks; i++) slow += t[i] > 300;
        snprintf(g_dist, sizeof g_dist, "     half under %.1f us, nine of ten under %.1f, 99 of 100 under %.1f, worst %.0f; %d of %d over 300",
                 t[g_asks / 2], t[g_asks * 9 / 10], t[g_asks * 99 / 100], t[g_asks - 1], slow, g_asks);
        free(t);
    }
    return 0;
}
static void servers(int n, double most)
{
    Link l[8];
    for (int i = 0; i < n; i++) if (socketpair(AF_UNIX, SOCK_STREAM, 0, l[i].req) || pipe(l[i].rep)) exit(1);
    const pid_t p = fork();
    if (!p) { for (int i = 0; i < n; i++) close(l[i].req[0]); server(l, n); }
    pthread_t t[8];
    g_asks = N / n;
    g_first = l;
    const double a = now();
    for (int i = 0; i < n; i++) pthread_create(&t[i], 0, client, &l[i]);
    for (int i = 0; i < n; i++) pthread_join(t[i], 0);
    char s[80];
    snprintf(s, sizeof s, "a question to a server and its answer, %d thread%s asking", n, n > 1 ? "s" : "");
    say(s, (now() - a) / (N / n), most);
    puts(g_dist);
    for (int i = 0; i < n; i++) { close(l[i].req[0]); close(l[i].req[1]); close(l[i].rep[0]); close(l[i].rep[1]); }
    waitpid(p, 0, 0);
}

/* the same with every other core busy, as in a game */
static volatile int stop;
static void *busy(void *x) { while (!stop) __asm__ volatile("pause"); return x; }

static void on(int s) { (void)s; }
int main(void)
{
    printf("waittest: %ld cores\n", sysconf(_SC_NPROCESSORS_ONLN));
    double a = now();
    uint64_t v = 1;
    for (int i = 0; i < 100000000; i++) __asm__ volatile("add $1, %0; add $1, %0; add $1, %0; add $1, %0" : "+r"(v));
    printf("     a core runs at about %.2f GHz\n", 4e8 / (now() - a) / 1e3);
    a = now();
    for (int i = 0; i < 1000000; i++) now();
    say("reading the clock", (now() - a) / 1e6, 1);
    a = now();
    for (int i = 0; i < 200000; i++) syscall(SYS_getppid);
    say("an empty system call", (now() - a) / 2e5, 2);
    a = now();
    for (int i = 0; i < 100000; i++) { sigset_t s, o; sigfillset(&s); sigprocmask(SIG_BLOCK, &s, &o); sigprocmask(SIG_SETMASK, &o, 0); }
    say("signals off and on again", (now() - a) / 1e5, 4);

    futexes();
    servers(1, 80);
    servers(4, 250);
    const int c = (int)sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t b[64];
    int nb = c - 2 > 0 ? c - 2 : 0;
    if (nb > 64) nb = 64;
    for (int i = 0; i < nb; i++) pthread_create(&b[i], 0, busy, 0);
    ball = 0;
    printf("     (now with %d busy threads beside)\n", nb);
    futexes();
    servers(1, 120);
    stop = 1;
    for (int i = 0; i < nb; i++) pthread_join(b[i], 0);

    struct timespec ms = { 0, 1000000 };
    a = now();
    for (int i = 0; i < 300; i++) nanosleep(&ms, 0);
    say("a sleep of 1000 us", (now() - a) / 300, 2300);
    int z = 0;
    a = now();
    for (int i = 0; i < 300; i++) fx(&z, FUTEX_WAIT, 0, &ms);
    say("a futex waiting 1000 us in vain", (now() - a) / 300, 2300);
    int ep = epoll_create1(0);
    struct epoll_event e;
    a = now();
    for (int i = 0; i < 300; i++) epoll_wait(ep, &e, 1, 1);
    say("epoll waiting 1000 us in vain", (now() - a) / 300, 2300);
    struct timespec sh = { 0, 100000 };
    a = now();
    for (int i = 0; i < 300; i++) nanosleep(&sh, 0);
    say("a sleep of 100 us", (now() - a) / 300, 0);

    signal(SIGUSR1, on);
    a = now();
    for (int i = 0; i < 50000; i++) raise(SIGUSR1);
    say("a signal to oneself, handled", (now() - a) / 50000, 10);
    const size_t len = 256u << 20;
    char *m = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    a = now();
    for (size_t i = 0; i < len; i += 4096) m[i] = 1;
    say("a new page of memory", (now() - a) / (len / 4096), 3);
    a = now();
    for (int i = 0; i < 20000; i++) mprotect(m + (size_t)i * 4096, 4096, i & 1 ? PROT_READ : PROT_READ | PROT_WRITE);
    say("another protection for a page", (now() - a) / 20000, 20);
    printf("== waittest: %d too slow\n", fails);
    return fails != 0;
}
