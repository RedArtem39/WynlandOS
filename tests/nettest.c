/*
 * WynlandOS - TCP and UDP sockets, as a browser uses them.
 *
 * Talks to tests/nethost.py on the machine that runs QEMU (10.0.2.2):
 *   TCP 9101 echo, 9102 sends 16 MB of a pattern, 9103 reads nothing for
 *   2 s and then everything (answers its length and sum), 9100 nobody;
 *   UDP 9104 echo; "burst N" is answered by N datagrams of 1200 bytes.
 * Every check runs in a child of its own with a time limit: one that hangs
 * fails alone. "[nettest] PASS|FAIL what", then "[nettest] done" or
 * "[nettest] FAILED n".
 *
 * Build: gcc -O2 -static -pthread -o build/nettest.elf tests/nettest.c
 *
 * Copyright (C) 2026 Red_Artem39. GPL-2.0-or-later.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HOST "10.0.2.2"
static char g_why[200];
#define WHY(...) (snprintf(g_why, sizeof g_why, __VA_ARGS__), 0)

static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static struct sockaddr_in at(const char *ip, int port) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, ip, &a.sin_addr);
    return a;
}
static int dial(const char *ip, int port, int flags) {
    int s = socket(AF_INET, SOCK_STREAM | flags, 0);
    struct sockaddr_in a = at(ip, port);
    if (s < 0) return -1;
    if (connect(s, (void *)&a, sizeof a) < 0 && errno != EINPROGRESS) { int e = errno; close(s); errno = e; return -1; }
    return s;
}
static int wait_for(int s, int ev, int ms) { struct pollfd p = { s, (short)ev, 0 }; int r = poll(&p, 1, ms); return r > 0 ? p.revents : 0; }
static int so_error(int s) { int e = -1; socklen_t l = sizeof e; getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &l); return e; }
static int all(int s, void *b, size_t n) {
    size_t g = 0;
    while (g < n) { ssize_t r = recv(s, (char *)b + g, n - g, 0); if (r <= 0) return (int)g; g += (size_t)r; }
    return (int)g;
}
static int echo(int s, int tag) {
    char o[64], i[64];
    int n = snprintf(o, sizeof o, "hello %d", tag);
    if (send(s, o, (size_t)n, 0) != n) return WHY("send %d: %s", tag, strerror(errno));
    if (all(s, i, (size_t)n) != n || memcmp(o, i, (size_t)n)) return WHY("echo %d differs", tag);
    return 1;
}
static uint8_t pat(uint32_t i) { return (uint8_t)((i * 2654435761u) >> 23); }

/* a connect that need not wait does not */
static int t_nonblock_connect(void) {
    long t = now_ms();
    int s = dial(HOST, 9101, SOCK_NONBLOCK);
    if (s < 0) return WHY("connect: %s", strerror(errno));
    int again = connect(s, (void *)&(struct sockaddr_in){0}, sizeof(struct sockaddr_in));
    (void)again;
    if (now_ms() - t > 50) return WHY("connect took %ld ms", now_ms() - t);
    if (!(wait_for(s, POLLOUT, 3000) & POLLOUT)) return WHY("never writable");
    if (so_error(s)) return WHY("SO_ERROR set");
    fcntl(s, F_SETFL, 0);
    return echo(s, 1);
}
/* a dead address holds nobody up: neither the caller nor other sockets */
static int t_dead_address(void) {
    long t = now_ms();
    int d[8];
    for (int i = 0; i < 8; i++) if ((d[i] = dial("10.0.2.77", 80, SOCK_NONBLOCK)) < 0) return WHY("connect: %s", strerror(errno));
    if (now_ms() - t > 100) return WHY("8 connects took %ld ms", now_ms() - t);
    t = now_ms();
    int s = dial(HOST, 9101, 0);
    if (s < 0) return WHY("the other: %s", strerror(errno));
    if (!echo(s, 2)) return 0;
    if (now_ms() - t > 1000) return WHY("the other took %ld ms", now_ms() - t);
    t = now_ms();
    for (int i = 0; i < 8; i++) close(d[i]);
    if (now_ms() - t > 100) return WHY("closing took %ld ms", now_ms() - t);
    return 1;
}
static int t_refused(void) {
    int s = dial(HOST, 9100, 0);
    if (s >= 0) return WHY("connected");
    if (errno != ECONNREFUSED) return WHY("%s", strerror(errno));
    s = dial(HOST, 9100, SOCK_NONBLOCK);
    if (s < 0) return WHY("nonblocking: %s", strerror(errno));
    int r = wait_for(s, POLLOUT, 3000), e = so_error(s);
    if (!(r & (POLLERR | POLLHUP)) || e != ECONNREFUSED) return WHY("events %x, error %d", r, e);
    return 1;
}
static int t_many_tcp(void) {
    enum { N = 200 };
    int s[N];
    for (int i = 0; i < N; i++) if ((s[i] = dial(HOST, 9101, 0)) < 0) return WHY("number %d: %s", i, strerror(errno));
    for (int i = 0; i < N; i++) if (!echo(s[i], i)) return 0;
    long t = now_ms();
    for (int i = 0; i < N; i++) close(s[i]);
    if (now_ms() - t > 400) return WHY("closing %d took %ld ms", N, now_ms() - t);
    return 1;
}
static int udp_echo(int s, int tag) {
    struct sockaddr_in a = at(HOST, 9104);
    char o[32], i[32];
    int n = snprintf(o, sizeof o, "u%d", tag);
    for (int k = 0; k < 3; k++) {
        if (sendto(s, o, (size_t)n, 0, (void *)&a, sizeof a) != n) return WHY("sendto %d: %s", tag, strerror(errno));
        if (!(wait_for(s, POLLIN, 1000) & POLLIN)) continue;
        struct sockaddr_in f = {0}; socklen_t fl = sizeof f;
        ssize_t r = recvfrom(s, i, sizeof i, 0, (void *)&f, &fl);
        if (r != n || memcmp(i, o, (size_t)n)) return WHY("udp %d: another's answer", tag);
        if (f.sin_port != a.sin_port || f.sin_addr.s_addr != a.sin_addr.s_addr) return WHY("wrong sender");
        return 1;
    }
    return WHY("udp %d: no answer", tag);
}
static int t_many_udp(void) {
    enum { N = 300 };
    int s[N];
    for (int i = 0; i < N; i++) if ((s[i] = socket(AF_INET, SOCK_DGRAM, 0)) < 0) return WHY("number %d: %s", i, strerror(errno));
    for (int i = 0; i < N; i += 7) if (!udp_echo(s[i], i)) return 0;
    return udp_echo(s[N - 1], N - 1);
}
/* a child's end does not close the parent's sockets, nor does a dup's close */
static int t_fork_dup(void) {
    int s = dial(HOST, 9101, 0), u = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0 || u < 0) return WHY("%s", strerror(errno));
    close(dup(s)); close(dup(u));
    pid_t p = fork();
    if (!p) _exit(0);
    waitpid(p, NULL, 0);
    if (!echo(s, 3)) return 0;
    p = fork();
    if (!p) { close(s); _exit(0); }
    waitpid(p, NULL, 0);
    int x = dial(HOST, 9101, 0);                 /* (may not get s's place) */
    if (x < 0) return WHY("%s", strerror(errno));
    return echo(s, 4) && echo(x, 5) && udp_echo(u, 6);
}
static int t_peek(void) {
    int s = dial(HOST, 9101, 0);
    char b[8] = {0};
    if (s < 0 || send(s, "abcd", 4, 0) != 4) return WHY("%s", strerror(errno));
    if (recv(s, b, 1, MSG_PEEK) != 1 || b[0] != 'a') return WHY("peek");
    int n = 0;
    for (int k = 0; k < 200 && n < 4; k++) { ioctl(s, FIONREAD, &n); usleep(1000); }
    if (n != 4) return WHY("FIONREAD %d", n);
    if (all(s, b, 4) != 4 || memcmp(b, "abcd", 4)) return WHY("got '%.4s'", b);
    if (recv(s, b, 1, MSG_PEEK | MSG_DONTWAIT) != -1 || errno != EAGAIN) return WHY("an idle peek: %s", strerror(errno));
    return 1;
}
/* a peer that does not read: a nonblocking send says EAGAIN and returns, an
   edge-triggered epoll says when there is room, and nothing is lost */
static int t_slow_peer(void) {
    static uint8_t b[65536];
    enum { TOTAL = 6 << 20 };
    int s = dial(HOST, 9103, SOCK_NONBLOCK), again = 0;
    if (s < 0 || !(wait_for(s, POLLOUT, 3000) & POLLOUT)) return WHY("connect");
    int ep = epoll_create1(0);
    struct epoll_event e = { .events = EPOLLOUT | EPOLLIN | EPOLLET };
    epoll_ctl(ep, EPOLL_CTL_ADD, s, &e);
    uint32_t sent = 0, sum = 0;
    long worst = 0;
    while (sent < TOTAL) {
        uint32_t n = TOTAL - sent < sizeof b ? TOTAL - sent : sizeof b;
        for (uint32_t i = 0; i < n; i++) b[i] = pat(sent + i);
        long t = now_ms();
        ssize_t r = send(s, b, n, MSG_NOSIGNAL);
        if (now_ms() - t > worst) worst = now_ms() - t;
        if (r < 0 && errno == EAGAIN) {
            again++;
            if (epoll_wait(ep, &e, 1, 10000) != 1) return WHY("no room in 10 s after %u", sent);
            continue;
        }
        if (r <= 0) return WHY("send: %s after %u", strerror(errno), sent);
        for (ssize_t i = 0; i < r; i++) sum += b[i];
        sent += (uint32_t)r;
    }
    shutdown(s, SHUT_WR);
    fcntl(s, F_SETFL, 0);
    char a[64] = {0}, w[64];
    ssize_t r = recv(s, a, sizeof a - 1, 0);
    snprintf(w, sizeof w, "%u %u", sent, sum);
    if (r <= 0 || strcmp(a, w)) return WHY("the peer has '%s', we sent '%s'", a, w);
    if (recv(s, a, 1, 0) != 0) return WHY("no end after the answer");
    if (worst > 100) return WHY("one send took %ld ms", worst);
    if (!again) return WHY("never EAGAIN");
    return 1;
}
static int t_download(void) {
    static uint8_t b[262144];
    int s = dial(HOST, 9102, 0);
    if (s < 0) return WHY("%s", strerror(errno));
    uint32_t got = 0;
    long t = now_ms();
    for (;;) {
        ssize_t r = recv(s, b, sizeof b, 0);
        if (r < 0) return WHY("%s after %u", strerror(errno), got);
        if (!r) break;
        for (ssize_t i = 0; i < r; i++) if (b[i] != pat(got + (uint32_t)i)) return WHY("wrong byte at %u", got + (uint32_t)i);
        got += (uint32_t)r;
    }
    fprintf(stderr, "[nettest]   16 MB in %ld ms\n", now_ms() - t);
    return got == 16u << 20 ? 1 : WHY("%u bytes", got);
}
/* eight downloads at once, each whole */
static int t_downloads(void) {
    pid_t p[8]; int ok = 1;
    for (int i = 0; i < 8; i++) if (!(p[i] = fork())) { int r = t_download(); if (!r) fprintf(stderr, "[nettest]   one of 8: %s\n", g_why); _exit(!r); }
    for (int i = 0; i < 8; i++) { int st; waitpid(p[i], &st, 0); if (st) ok = 0; }
    return ok ? 1 : WHY("a download of the eight");
}
/* QUIC's way: a burst of full datagrams, read a little later */
static int t_udp_burst(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0), n = 0;
    struct sockaddr_in a = at(HOST, 9104);
    if (s < 0 || connect(s, (void *)&a, sizeof a) < 0) return WHY("%s", strerror(errno));
    char b[2048];
    send(s, "burst 60", 8, 0);
    usleep(300000);
    while (recv(s, b, sizeof b, MSG_DONTWAIT) == 1200) n++;
    return n >= 60 ? 1 : WHY("%d of 60", n);
}
/* sendmsg: one datagram of several pieces, to the address given; recvmsg says from whom */
static int t_udp_msg(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = at(HOST, 9104), f = {0};
    struct iovec v[3] = { { "ab", 2 }, { "cde", 3 }, { "f", 1 } };
    struct msghdr m = { .msg_name = &a, .msg_namelen = sizeof a, .msg_iov = v, .msg_iovlen = 3 };
    if (s < 0 || sendmsg(s, &m, 0) != 6) return WHY("sendmsg: %s", strerror(errno));
    if (!(wait_for(s, POLLIN, 2000) & POLLIN)) return WHY("no answer");
    char b[64] = {0};
    struct iovec w = { b, sizeof b };
    struct msghdr r = { .msg_name = &f, .msg_namelen = sizeof f, .msg_iov = &w, .msg_iovlen = 1 };
    ssize_t n = recvmsg(s, &r, 0);
    if (n != 6 || memcmp(b, "abcdef", 6)) return WHY("%zd '%s'", n, b);
    if (f.sin_port != a.sin_port || f.sin_addr.s_addr != a.sin_addr.s_addr) return WHY("no sender's address");
    if (recvmsg(s, &r, MSG_DONTWAIT) != -1 || errno != EAGAIN) return WHY("MSG_DONTWAIT");
    return 1;
}
static int t_epipe(void) {
    signal(SIGPIPE, SIG_IGN);
    int s = dial(HOST, 9101, 0);
    if (s < 0) return WHY("%s", strerror(errno));
    shutdown(s, SHUT_WR);
    if (send(s, "x", 1, 0) != -1 || errno != EPIPE) return WHY("send: %s", strerror(errno));
    char c;
    return recv(s, &c, 1, 0) == 0 ? 1 : WHY("no end of the stream");
}
/* connections made and dropped: every place comes back */
static int t_churn(void) {
    for (int i = 0; i < 600; i++) {
        int s = dial(HOST, 9101, 0);
        if (s < 0) return WHY("number %d: %s", i, strerror(errno));
        if (i % 3 == 0 && !echo(s, i)) return 0;
        if (i % 3 == 1) send(s, "left", 4, 0);          /* (closed with the answer unread) */
        close(s);
    }
    return 1;
}

static const struct { const char *name; int (*fn)(void); int secs; } tests[] = {
    { "a nonblocking connect returns at once", t_nonblock_connect, 20 },
    { "dead addresses hold nobody up", t_dead_address, 20 },
    { "a closed port is refused", t_refused, 20 },
    { "200 TCP connections at once", t_many_tcp, 30 },
    { "300 UDP sockets at once", t_many_udp, 30 },
    { "fork and dup keep the connection", t_fork_dup, 15 },
    { "MSG_PEEK and FIONREAD", t_peek, 10 },
    { "a peer that does not read, 6 MB", t_slow_peer, 40 },
    { "a download, 16 MB", t_download, 40 },
    { "eight downloads at once", t_downloads, 90 },
    { "a burst of 60 datagrams", t_udp_burst, 10 },
    { "sendmsg and recvmsg on UDP", t_udp_msg, 10 },
    { "EPIPE after shutdown", t_epipe, 10 },
    { "600 connections one after another", t_churn, 60 },
};

int main(void) {
    int fail = 0;
    struct rlimit rl = { 1024, 1024 };
    setrlimit(RLIMIT_NOFILE, &rl);
    for (int i = 0; ; i++) {                            /* the network comes up a little after boot */
        int s = dial(HOST, 9101, 0);
        if (s >= 0) { close(s); break; }
        if (i == 20) { fprintf(stderr, "[nettest] skip (no tests/nethost.py at " HOST ")\n"); return 0; }
        sleep(1);
    }
    for (unsigned i = 0; i < sizeof tests / sizeof *tests; i++) {
        int pp[2], st = 0;
        if (pipe(pp)) return 1;
        long t = now_ms();
        pid_t p = fork();
        if (!p) { setpgid(0, 0); int r = tests[i].fn(); if (!r) { ssize_t w = write(pp[1], g_why, strlen(g_why)); (void)w; } _exit(!r); }
        close(pp[1]);
        int done = 0;
        while (!(done = waitpid(p, &st, WNOHANG) == p) && now_ms() - t < tests[i].secs * 1000) usleep(5000);
        char why[200] = "";
        if (!done) { kill(-p, SIGKILL); waitpid(p, &st, 0); snprintf(why, sizeof why, "over %d s", tests[i].secs); st = 1; }
        else if (st) { ssize_t n = read(pp[0], why, sizeof why - 1); why[n > 0 ? n : 0] = 0; }
        close(pp[0]);
        if (st) fail++;
        fprintf(stderr, "[nettest] %s %s (%ld ms)%s%s\n", st ? "FAIL" : "PASS", tests[i].name, now_ms() - t, *why ? ": " : "", why);
    }
    if (fail) fprintf(stderr, "[nettest] FAILED %d\n", fail); else fprintf(stderr, "[nettest] done\n");
    return fail != 0;
}
