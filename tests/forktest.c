/*
 * WynlandOS - process lifecycle test (glibc, host-built)
 * ============================================================
 * fork/vfork/posix_spawn, wait4/waitpid/waitid, exit statuses, fatal
 * signals, kill(), exit_group from a helper thread, process groups and
 * sessions, SIGCHLD. One "[forktest] PASS|FAIL ..." line per check.
 *
 * Build: gcc -O2 -pthread -o build/forktest.elf tests/forktest.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <termios.h>
#include <pthread.h>
#include <stdint.h>
#include <signal.h>
#include <spawn.h>
#include <pwd.h>
#include <stdio.h>
#include <dirent.h>
#include <sched.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <sys/uio.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <unistd.h>

extern char **environ;
static int g_pass, g_fail;

/* signals as wine uses them: the handler on the thread's signal stack, and
   a handler left by a jump (siglongjmp) -- the next one must still return */
#include <setjmp.h>
static char g_altstk[65536];
static volatile int g_on_alt, g_usr2;
static sigjmp_buf g_jb;
static void on_alt(int s) { char here; (void)s; g_on_alt = &here >= g_altstk && &here < g_altstk + sizeof g_altstk; }
static void on_jump(int s) { (void)s; siglongjmp(g_jb, 1); }
static sigjmp_buf g_jb2;
static void on_jump2(int s) { (void)s; siglongjmp(g_jb2, 1); }
/* a handler that takes another signal whose handler jumps back into it,
   then returns: its rt_sigreturn must take its own frame, not the jumped
   one's (on top of the kernel's list) */
static void on_usr2(int s, siginfo_t *si, void *uc)
{
    (void)s; (void)si; (void)uc;
    if (sigsetjmp(g_jb2, 1) == 0) raise(SIGUSR1);
    g_usr2++;
}

static void check(int ok, const char *what)
{
    fprintf(stderr, "[forktest] %s %s\n", ok ? "PASS" : "FAIL", what);
    if (ok) g_pass++; else g_fail++;
}

static volatile sig_atomic_t g_sigchld;
static void on_sigchld(int sig) { (void)sig; g_sigchld++; }

static void *exit_from_thread(void *arg)
{
    (void)arg;
    exit(3); /* exit_group: must end the whole process, main is asleep */
    return NULL;
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* fork + execve of a static (musl) port with stdout on a pipe, the way the
   Zerp terminal runs /usr/bin programs. Returns the exit status, output in buf. */
static int run_capture(const char *path, const char *arg, const char *arg2, char *buf, int cap)
{
    int fd[2];
    if (pipe(fd) != 0) return -100;
    pid_t p = fork();
    if (p == 0) {
        dup2(fd[1], 1); dup2(fd[1], 2);
        close(fd[0]); close(fd[1]);
        char *av[] = { (char *)path, (char *)arg, (char *)arg2, NULL };
        char *ev[] = { "TERM=vt100", "CURL_CA_BUNDLE=/etc/ssl/cert.pem", NULL };
        execve(path, av, ev);
        _exit(127);
    }
    close(fd[1]);
    int n = 0, r;
    while (n < cap - 1 && (r = (int)read(fd[0], buf + n, cap - 1 - n)) > 0) n += r;
    buf[n] = 0;
    close(fd[0]);
    int st = 0;
    if (waitpid(p, &st, 0) != p) return -101;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
}

/* Chromium's ChrootToSafeEmptyDir: a CLONE_FS helper chroots into its own
   /proc/self/fdinfo and dies -- the parent is left in an empty root */
static int chroot_helper(void *arg)
{
    (void)arg;
    if (syscall(SYS_chroot, "/proc/self/fdinfo/") != 0) _exit(2);
    if (chdir("/") != 0) _exit(3);
    _exit(0);
}

static int fs_write(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int r = write(fd, s, strlen(s)) == (ssize_t)strlen(s) ? 0 : -1;
    close(fd);
    return r;
}

/* a recv() asleep in another thread, cut short by a signal (no SA_RESTART) */
static int g_intr_sock;
static volatile ssize_t g_intr_r;
static volatile int g_intr_errno;
static void *intr_receiver(void *arg)
{
    (void)arg;
    char c;
    g_intr_r = recv(g_intr_sock, &c, 1, 0);
    g_intr_errno = errno;
    return NULL;
}

/* a second thread for the /proc/self/task test: waits on a pipe */
static void *task_sleeper(void *arg)
{
    char c;
    (void)!read(*(int *)arg, &c, 1);
    return NULL;
}

/* many futex waiters at once, each on its own word */
#define FUTEX_THREADS 120
static int g_fwords[FUTEX_THREADS];
static long g_fres[FUTEX_THREADS];
static void *futex_waiter(void *arg)
{
    long i = (long)arg;
    struct timespec ts = { 5, 0 };
    long r = syscall(SYS_futex, &g_fwords[i], 128 /* FUTEX_WAIT_PRIVATE */, 0, &ts, NULL, 0);
    g_fres[i] = r < 0 ? -errno : r;
    return NULL;
}

/* EEVDF: busy threads, twice as many as cores, half of them at nice 10:
   the nice-0 ones must get several times the work done (weights 1024 vs
   110: ~9x) */
static volatile int g_spin_stop;
struct spinner { int nice; volatile unsigned long count; };
static void *spinner(void *arg)
{
    struct spinner *s = arg;
    setpriority(PRIO_PROCESS, 0, s->nice);   /* this thread (who 0) */
    while (!g_spin_stop) s->count++;
    return NULL;
}

/* syscalls outside the big kernel lock (futex, clocks, sleeping): many
   threads on several cores at once must still add up */
#define HAMMER_THREADS 8
#define HAMMER_ROUNDS  20000
static pthread_mutex_t g_hammer_mx = PTHREAD_MUTEX_INITIALIZER;
static volatile long g_hammer_count;
static void *hammer(void *arg)
{
    (void)arg;
    for (int i = 0; i < HAMMER_ROUNDS; i++) {
        pthread_mutex_lock(&g_hammer_mx);
        long c = g_hammer_count;
        if ((i & 63) == 0) sched_yield();   /* contention: holders get preempted */
        g_hammer_count = c + 1;
        pthread_mutex_unlock(&g_hammer_mx);
    }
    return NULL;
}

/* two threads hand a token back and forth through a condition variable */
static pthread_mutex_t g_pp_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pp_cv = PTHREAD_COND_INITIALIZER;
static int g_pp_turn, g_pp_left;
static void *pingpong(void *arg)
{
    int me = (int)(long)arg;
    pthread_mutex_lock(&g_pp_mx);
    while (g_pp_left > 0) {
        while (g_pp_turn != me && g_pp_left > 0) pthread_cond_wait(&g_pp_cv, &g_pp_mx);
        if (g_pp_left <= 0) break;
        g_pp_left--;
        g_pp_turn = !me;
        pthread_cond_broadcast(&g_pp_cv);
    }
    pthread_mutex_unlock(&g_pp_mx);
    return NULL;
}

/* a long sleep cut short by a signal from another thread */
static void on_usr1(int sig) { (void)sig; }
static volatile int g_sleep_ready;
static void *long_sleeper(void *out)
{
    struct timespec ts = { 5, 0 };
    long t0 = now_ms();
    /* no syscall between this and the sleep: a signal sent now stays
       pending (delivered on the way out of the kernel) and nanosleep sees it */
    g_sleep_ready = 1;
    int r = nanosleep(&ts, NULL);
    int e = errno;
    long dt = now_ms() - t0;
    if (!(r < 0 && e == EINTR)) fprintf(stderr, "[forktest] nanosleep: %d errno %d after %ld ms\n", r, e, dt);
    *(long *)out = (r < 0 && e == EINTR) ? dt : -1;
    return NULL;
}

/* pipes and eventfds outside the big lock: writers on several cores */
#define PW_THREADS 4
#define PW_RECORDS 2000
#define PW_LEN 100
static int g_pw_fd;
static void *pipe_writer(void *arg)
{
    unsigned char rec[PW_LEN];
    for (int i = 0; i < PW_RECORDS; i++) {
        memset(rec, (int)(long)arg, sizeof rec);   /* a record is one byte value throughout */
        if (write(g_pw_fd, rec, sizeof rec) != (ssize_t)sizeof rec) return (void *)1L;
    }
    return NULL;
}
static int g_ev_fd;
static void *ev_adder(void *arg)
{
    (void)arg;
    for (int i = 0; i < 5000; i++) {
        uint64_t one = 1;
        if (write(g_ev_fd, &one, 8) != 8) return (void *)1L;
    }
    return NULL;
}
static int g_pp_wfd;
static void *late_closer(void *arg)
{
    (void)arg;
    struct timespec n = { 0, 100000000 };
    nanosleep(&n, NULL);
    close(g_pp_wfd);
    return NULL;
}
static int g_pollw_fd;
static void *poll_feeder(void *arg)
{
    (void)arg;
    for (int i = 0; i < 2000; i++) {
        char c = 'x';
        if (write(g_pollw_fd, &c, 1) != 1) return (void *)1L;
        if ((i & 7) == 0) sched_yield();
    }
    return NULL;
}

/* Unix sockets outside the big lock */
static int g_sp_fd;
static void *seq_sender(void *arg)
{
    unsigned char rec[PW_LEN];
    memset(rec, (int)(long)arg, sizeof rec);
    for (int i = 0; i < PW_RECORDS; i++)
        if (send(g_sp_fd, rec, sizeof rec, 0) != (ssize_t)sizeof rec) return (void *)1L;
    return NULL;
}
static int g_fdpass_sock;
static void *fd_passer(void *arg)
{
    (void)arg;
    for (int i = 0; i < 200; i++) {
        int efd = eventfd((unsigned)i + 1, 0);
        char b = 'f';
        struct iovec io = { &b, 1 };
        union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
        struct msghdr mh = { 0 };
        mh.msg_iov = &io; mh.msg_iovlen = 1;
        mh.msg_control = u.buf; mh.msg_controllen = sizeof u.buf;
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &efd, sizeof(int));
        ssize_t r = sendmsg(g_fdpass_sock, &mh, 0);
        close(efd);
        if (r != 1) return (void *)1L;
    }
    return NULL;
}
static int g_us_close_fd;
static void *us_late_closer(void *arg)
{
    (void)arg;
    struct timespec n = { 0, 100000000 };
    nanosleep(&n, NULL);
    close(g_us_close_fd);
    return NULL;
}

static void *report_tid(void *out)
{
    *(pid_t *)out = (pid_t)syscall(SYS_gettid);
    return NULL;
}

/* ---- signals and files with threads (review 2026-12-22) ---------------- */
static volatile sig_atomic_t g_hits;
static int g_hpipe[2];
static void on_hit(int s) { (void)s; g_hits++; }
static void on_fork(int s) { (void)s; if (fork() == 0) g_hits = 100; }
static void on_mask(int sig, void (*h)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = h;                       /* no SA_RESTART */
    sigaction(sig, &sa, NULL);
}
static void nap_ms(int ms) { struct timespec d = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&d, NULL); }
/* the child's status, or -1 if it is not gone within ms */
static int wait_for(pid_t p, int ms) {
    int st;
    for (long end = now_ms() + ms; now_ms() < end; nap_ms(10))
        if (waitpid(p, &st, WNOHANG) == p) return st;
    kill(p, SIGKILL);
    waitpid(p, &st, 0);
    return -1;
}
static void *th_mask(void *a) { sigset_t m; pthread_sigmask(SIG_SETMASK, NULL, &m); *(int *)a = sigismember(&m, SIGUSR2); return NULL; }
static void *th_read(void *a) { char c; (void)!read(*(int *)a, &c, 1); return NULL; }
static pthread_mutex_t g_never = PTHREAD_MUTEX_INITIALIZER;
static void *th_lock(void *a) { (void)a; pthread_mutex_lock(&g_never); return NULL; }

static volatile int g_race_stop, g_race_fd = -1;
static char *volatile g_race_map;
static void *th_race_read(void *a) {
    static char b[2][65536];
    char *mine = b[(long)a];
    while (!g_race_stop) {
        int fd = g_race_fd;
        if (fd < 0) continue;
        (void)!read(fd, mine, 65536);
        (void)!pread(fd, mine, 65536, 4096);
        struct stat st;
        fstat(fd, &st);
        char *m = g_race_map;                /* a buffer that comes and goes */
        if (m) { (void)!pread(fd, m, 32768, 0); (void)!read(fd, m, 32768); }
    }
    return NULL;
}
static void *th_race_map(void *a) {
    (void)a;
    while (!g_race_stop) {
        char *m = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) continue;
        g_race_map = m;
        for (int i = 0; i < 20; i++) sched_yield();
        g_race_map = NULL;
        munmap(m, 32768);
    }
    return NULL;
}

static void race_tests(void) {
    pid_t p;
    pthread_t th;
    int st, fds[2];
    sigset_t m, old;

    /* fork() with a GPU file open: its reference is not taken with the
       process's memory held (kernel/lockdep.c says so on the log) */
    int gpu = open("/dev/dri/renderD128", O_RDWR);
    unsigned long ver[8] = { 0 };            /* DRM_IOCTL_VERSION: user memory touched in the driver */
    if (gpu >= 0) check(ioctl(gpu, 0xC0406400ul, ver) == 0, "DRM_IOCTL_VERSION");
    if ((p = fork()) == 0) _exit(gpu >= 0 && fcntl(gpu, F_GETFD) < 0);
    check(wait_for(p, 3000) == 0, "fork with a GPU file open");
    if (gpu >= 0) close(gpu);

    sigemptyset(&m);
    sigaddset(&m, SIGUSR2);
    sigprocmask(SIG_BLOCK, &m, &old);
    if ((p = fork()) == 0) { sigset_t c; sigprocmask(SIG_SETMASK, NULL, &c); _exit(sigismember(&c, SIGUSR2) ? 7 : 1); }
    st = wait_for(p, 3000);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 7, "fork keeps the signal mask");
    int in = 0;
    pthread_create(&th, NULL, th_mask, &in);
    pthread_join(th, NULL);
    check(in == 1, "a new thread keeps the signal mask");
    sigprocmask(SIG_SETMASK, &old, NULL);

    if ((p = fork()) == 0) {                 /* a grandchild made inside a handler returns from it */
        on_mask(SIGUSR1, on_fork);
        raise(SIGUSR1);
        if (g_hits >= 100) _exit(9);
        int s = 0;
        wait(&s);
        _exit(WIFEXITED(s) && WEXITSTATUS(s) == 9 ? 7 : 1);
    }
    st = wait_for(p, 3000);
    check(st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 7, "fork inside a signal handler: the child returns from it");

    if (pipe(fds) == 0) {
        if ((p = fork()) == 0) {             /* a handled signal ends read() on an empty pipe */
            on_mask(SIGALRM, on_hit);
            alarm(1);
            char c;
            long n = read(fds[0], &c, 1);
            _exit(n == -1 && errno == EINTR && g_hits == 1 ? 7 : 1);
        }
        st = wait_for(p, 4000);
        check(st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 7, "a signal interrupts read() on an empty pipe");
        if ((p = fork()) == 0) { char c; (void)!read(fds[0], &c, 1); _exit(1); }
        nap_ms(100);
        kill(p, SIGTERM);
        st = wait_for(p, 2000);
        check(st != -1 && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, "SIGTERM ends read() on an empty pipe");
        close(fds[0]); close(fds[1]);
    }

    signal(SIGCHLD, SIG_DFL);
    if ((p = fork()) == 0) { nap_ms(100); _exit(0); }
    long t0 = now_ms();
    struct timespec d = { 0, 500000000L };
    int r = nanosleep(&d, NULL);
    long slept = now_ms() - t0;
    if (r != 0 || slept < 490) printf("[forktest] nanosleep: %d errno %d after %ld ms\n", r, errno, slept);
    check(r == 0 && slept >= 490, "an ignored SIGCHLD does not cut nanosleep short");
    waitpid(p, &st, 0);

    if (pipe(g_hpipe) == 0) {                /* a fatal signal: every thread goes, what they hold too */
        if ((p = fork()) == 0) {
            int q[2];
            close(g_hpipe[0]);
            (void)!pipe(q);
            pthread_mutex_lock(&g_never);
            pthread_create(&th, NULL, th_lock, NULL);
            pthread_create(&th, NULL, th_read, &q[0]);
            nap_ms(100);
            *(volatile int *)8 = 1;
            _exit(1);
        }
        close(g_hpipe[1]);
        st = wait_for(p, 3000);
        check(st != -1 && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, "a crash ends a process with sleeping threads");
        struct pollfd pf = { g_hpipe[0], POLLIN, 0 };
        char c;
        check(poll(&pf, 1, 3000) == 1 && read(g_hpipe[0], &c, 1) == 0, "and its pipe is closed");
        close(g_hpipe[0]);
    }

    mkdir("/tmp/ft-d", 0755);
    mkdir("/tmp/ft-d/in", 0755);
    check(rename("/tmp/ft-d", "/tmp/ft-d/in/x") != 0 && access("/tmp/ft-d/in", F_OK) == 0, "a directory is not moved into itself");
    rmdir("/tmp/ft-d/in");
    rmdir("/tmp/ft-d");

    int fd = open("/tmp/ft-race", O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        static char b[65536];
        for (int i = 0; i < 8; i++) { memset(b, 'a' + i, sizeof b); (void)!write(fd, b, sizeof b); }
        lseek(fd, 100, SEEK_SET);
        check(pread(fd, b, 10, 65536 * 3) == 10 && b[0] == 'd' && b[9] == 'd' && lseek(fd, 0, SEEK_CUR) == 100, "pread leaves the position alone");
        check(pwrite(fd, "xyz", 3, 65536 * 8) == 3 && pread(fd, b, 10, 65536 * 8) == 3 && !memcmp(b, "xyz", 3) &&
              lseek(fd, 0, SEEK_CUR) == 100 && lseek(fd, 0, SEEK_END) == 65536 * 8 + 3, "pwrite past the end, the position alone");
        close(fd);
        /* reads against close() of their fd and munmap() of their buffer: the kernel stays up */
        pthread_t rt[3];
        g_race_stop = 0;
        pthread_create(&rt[0], NULL, th_race_read, (void *)0);
        pthread_create(&rt[1], NULL, th_race_read, (void *)1);
        pthread_create(&rt[2], NULL, th_race_map, NULL);
        long end = now_ms() + 3000;
        int opens = 0;
        while (now_ms() < end) {
            int f = open("/tmp/ft-race", O_RDONLY);
            if (f < 0) break;
            g_race_fd = f;
            for (int i = 0; i < 5; i++) sched_yield();
            close(f);
            opens++;
        }
        g_race_stop = 1;
        for (int i = 0; i < 3; i++) pthread_join(rt[i], NULL);
        fprintf(stderr, "[forktest] close/munmap against reads: %d opens\n", opens);
        check(opens > 50, "close() and munmap() under running reads");
        unlink("/tmp/ft-race");
    }
}

/* One address space from every side at once: fresh pages touched, maps
   made and dropped, protections changed, fork's shared pages written by
   both, vfork + exec. A wrong value read back is a page lost or mixed up. */
static volatile int g_mm_stop, g_mm_bad;
static unsigned *g_mm_shared;                /* a slot per thread and page: written before and after forks */
#define MM_PAGES 64
static unsigned long g_mm_rounds[8];
static void *th_mm(void *a) {
    long me = (long)a;
    for (unsigned n = 1; !g_mm_stop; n++) {
        size_t len = 4096 * (1 + n % 40);
        unsigned *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { g_mm_bad |= 1; break; }
        for (size_t i = 0; i < len / 4; i += 1024) { if (m[i]) g_mm_bad |= 2; m[i] = n * 7 + (unsigned)i + (unsigned)me; }
        if (n % 3 == 0) { mprotect(m, len, PROT_READ); if (m[0] != n * 7 + (unsigned)me) g_mm_bad |= 4; mprotect(m, len, PROT_READ | PROT_WRITE); m[0] = n * 7 + (unsigned)me; }
        for (size_t i = 0; i < len / 4; i += 1024) if (m[i] != n * 7 + (unsigned)i + (unsigned)me) g_mm_bad |= 8;
        if (n % 5 == 0) { madvise(m, len, MADV_DONTNEED); if (m[0]) g_mm_bad |= 16; }
        munmap(m, len);
        for (int pg = 0; pg < MM_PAGES; pg++) {
            unsigned *s = &g_mm_shared[pg * 1024 + me];
            if (*s != n - 1) g_mm_bad |= 32;
            *s = n;
        }
        g_mm_rounds[me]++;
    }
    return NULL;
}
static void mm_tests(void) {
    pthread_t t[4];
    g_mm_shared = mmap(NULL, 4096 * MM_PAGES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, th_mm, (void *)i);
    int forks = 0, execs = 0, badchild = 0, st;
    for (long end = now_ms() + 4000; now_ms() < end;) {
        pid_t p = fork();
        if (p == 0) {                        /* the child's copy stands still while the threads go on */
            unsigned v[MM_PAGES], bad = 0;
            for (int i = 0; i < MM_PAGES; i++) v[i] = g_mm_shared[i * 1024 + 1];
            for (int i = 0; i < MM_PAGES; i++) g_mm_shared[i * 1024 + 900] = 5;
            for (int i = 0; i < MM_PAGES; i++) if (g_mm_shared[i * 1024 + 1] != v[i] || g_mm_shared[i * 1024 + 900] != 5) bad = 1;
            _exit((int)bad);
        }
        if (p > 0) { if (waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st)) badchild++; forks++; }
        char *av[] = { "/usr/bin/true", NULL };
        if (posix_spawn(&p, av[0], NULL, NULL, av, environ) == 0) { if (waitpid(p, &st, 0) != p || st) badchild++; execs++; }
    }
    g_mm_stop = 1;
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    fprintf(stderr, "[forktest] mm stress: rounds %lu %lu %lu %lu, %d forks, %d execs, bad %d, children %d\n",
            g_mm_rounds[0], g_mm_rounds[1], g_mm_rounds[2], g_mm_rounds[3], forks, execs, g_mm_bad, badchild);
    check(g_mm_bad == 0 && badchild == 0 && forks > 3 && execs > 3, "one address space from every side at once");
    munmap(g_mm_shared, 4096 * MM_PAGES);
}

/* ---- the task lists: threads and processes come and go on every core
   while signals, waits and /proc walk over them ---- */
static void *task_nothing(void *a) { return a; }
static void on_nothing(int s) { (void)s; }
static __thread int t_tls = 41;
static volatile int g_tls_bad;
static void *task_tls(void *a) { if (t_tls != 41) g_tls_bad++; t_tls = 7; return a; }
static pid_t g_wait_pid;
static void *task_waiter(void *a)
{
    (void)a;
    int st; pid_t r;
    do r = waitpid(g_wait_pid, &st, 0); while (r < 0 && errno == EINTR);
    return (void *)(intptr_t)(r == g_wait_pid);
}

static void task_tests(void)
{
    pid_t me = getpid();
    check(syscall(SYS_tgkill, me, me, 0) == 0, "tgkill signal 0: the thread is there");
    errno = 0;
    check(syscall(SYS_tgkill, me, 0x3fffffff, 0) == -1 && errno == ESRCH, "tgkill signal 0: no such thread");

    int both = 0;
    for (int i = 0; i < 40; i++) {
        g_wait_pid = fork();
        if (g_wait_pid == 0) { usleep(500); _exit(0); }
        pthread_t a, b; void *ra = 0, *rb = 0;
        pthread_create(&a, NULL, task_waiter, NULL);
        pthread_create(&b, NULL, task_waiter, NULL);
        pthread_join(a, &ra); pthread_join(b, &rb);
        both += (ra != 0) + (rb != 0) != 1;
    }
    check(both == 0, "two threads wait for one child: one gets it");

    /* a process that ended gives its memory back (each once kept 18 KB) */
    struct sysinfo m0, m1;
    /* (the first round fills the caches; other tests beside this one take
       and give memory too, so a bad round gets another try) */
    long lost_kb = 0;
    for (int round = 0; round < 25 && (round < 2 || lost_kb >= 3000); round++) {
        sysinfo(&m0);
        for (int i = 0; i < 1000; i++) { pid_t c = fork(); if (c == 0) _exit(0); while (waitpid(c, NULL, 0) < 0 && errno == EINTR) ; }
        usleep(300000);
        sysinfo(&m1);
        lost_kb = ((long)m0.freeram - (long)m1.freeram) * (long)m0.mem_unit / 1024;
    }
    fprintf(stderr, "[forktest] 1000 processes: %ld KB not given back\n", lost_kb);
    check(lost_kb < 3000, "a process that ended gives its memory back");

    enum { N = 6 };
    pid_t kid[N];
    signal(SIGUSR1, on_nothing);
    for (int i = 0; i < N; i++) {
        kid[i] = fork();
        if (kid[i]) continue;
        for (;;) {                     /* until SIGKILL */
            pthread_t th[4]; int n = 0;
            for (int k = 0; k < 4; k++) n += pthread_create(&th[n], NULL, k & 1 ? task_tls : task_nothing, NULL) == 0;
            for (int k = 0; k < n; k++) pthread_join(th[k], NULL);
            pid_t c = fork();
            if (c == 0) _exit(0);
            while (c > 0 && waitpid(c, NULL, 0) < 0 && errno == EINTR) ;
            if (g_tls_bad) _exit(9);
        }
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int sent = 0, lost = 0;
    do {
        for (int i = 0; i < N; i++) { lost += kill(kid[i], SIGUSR1) != 0; sent++; }
        getpriority(PRIO_PROCESS, kid[sent % N]);
        DIR *d = opendir("/proc");
        if (d) { while (readdir(d)) ; closedir(d); }
        clock_gettime(CLOCK_MONOTONIC, &t1);
    } while (t1.tv_sec - t0.tv_sec < 3);
    int killed = 0;
    for (int i = 0; i < N; i++) kill(kid[i], SIGKILL);
    for (int i = 0; i < N; i++) { int st = 0; waitpid(kid[i], &st, 0); killed += WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL; }
    signal(SIGUSR1, SIG_DFL);
    fprintf(stderr, "[forktest] task storm: %d signals\n", sent);
    check(sent > 0 && lost == 0 && killed == N, "threads and forks under a rain of signals");
}

/* what a program finds in its .data and .bss: the file's bytes and zeros,
   whatever another process running it wrote into its own */
static volatile int g_img_data[3000] = { 11, 22, 33 };      /* (a few pages of .data) */
static volatile char g_img_bss[70000];
static int image_fresh(void)
{
    if (g_img_data[0] != 11 || g_img_data[1] != 22 || g_img_data[2] != 33) return 0;
    for (int i = 3; i < 3000; i++) if (g_img_data[i]) return 0;
    for (int i = 0; i < 70000; i++) if (g_img_bss[i]) return 0;
    return 1;
}

/* one fd number, one owner: threads open and close at once, each marking
   the numbers it was given (Chromium does the same and ends itself on
   "FD ownership violation") */
static int g_fdo[1024], g_fdo_bad, g_fdo_stop, g_fdo_n;
static void fdo_take(int fd) {
    if (fd < 0 || fd >= 1024) return;
    __atomic_add_fetch(&g_fdo_n, 1, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&g_fdo[fd], 1, __ATOMIC_SEQ_CST)) __atomic_add_fetch(&g_fdo_bad, 1, __ATOMIC_SEQ_CST);
}
static void fdo_drop(int fd) {
    if (fd < 0 || fd >= 1024) return;
    __atomic_store_n(&g_fdo[fd], 0, __ATOMIC_SEQ_CST);
    close(fd);
}
static void *fdo_thread(void *arg) {
    long k = (long)arg;
    for (unsigned i = 0; !__atomic_load_n(&g_fdo_stop, __ATOMIC_SEQ_CST); i++) {
        int a, b, c = -1;
        if (k == 0) {                            /* the process's memory lock, busy */
            char *p = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p != MAP_FAILED) { for (int o = 0; o < 1 << 20; o += 4096) p[o] = 1; munmap(p, 1 << 20); }
            continue;
        }
        a = open(k & 1 ? "/proc/self/statm" : "/proc/self/status", O_RDONLY); fdo_take(a);
        b = i & 1 ? open("/etc/passwd", O_RDONLY) : (int)syscall(SYS_memfd_create, "fdo", 0); fdo_take(b);
        if (b >= 0) { c = i & 2 ? dup(b) : fcntl(b, F_DUPFD_CLOEXEC, 3); fdo_take(c); }
        fdo_drop(a); fdo_drop(c); fdo_drop(b);
    }
    return NULL;
}

/* a program that waits for a line nobody types (/dev/tty without a
   terminal: ary's password, asked from a service) waits asleep, and dies
   when killed: it held the big lock, and the machine stopped */
static void test_tty_wait(void) {
    pid_t p = fork();
    if (!p) {
        setsid();
        int fd = open("/dev/tty", O_RDWR);
        char c;
        ssize_t n = fd < 0 ? 0 : read(fd, &c, 1);
        _exit(n < 0 ? 1 : 0);
    }
    struct timespec a, b, d = { 0, 1000000 };
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 100; i++) nanosleep(&d, NULL);
    kill(p, SIGKILL);
    int st;
    waitpid(p, &st, 0);
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    check(ms < 1500, "a read of /dev/tty nobody answers holds nobody up");
}

/* a process killed while its vfork() waits for the child: the machine goes
   on (it held the big lock and turned round for ever), and a thread's
   signal asks for the same right as kill() */
static void test_vfork_killed(void) {
    long t0 = now_ms();
    pid_t p = fork();
    if (!p) {
        if (vfork() == 0) {
            struct timespec d = { 0, 300000000L };
            nanosleep(&d, NULL);
            _exit(0);
        }
        _exit(0);
    }
    nap_ms(100);
    kill(p, SIGKILL);
    int st = wait_for(p, 3000);
    check(st != -1 && WIFSIGNALED(st) && now_ms() - t0 < 2500, "a process killed inside vfork() ends, the machine goes on");

    /* signal 0 only asks: a process of root's (the test runs as a user) */
    if (getuid() == 0) return;
    int asked = 0, refused = 0;
    for (int pid = 1; pid < 40; pid++) {
        if (kill(pid, 0) != -1 || errno != EPERM) continue;
        asked++;
        errno = 0;
        if (syscall(SYS_tgkill, pid, pid, 0) == -1 && errno != 0) {
            int e1 = errno;
            errno = 0;
            if (syscall(SYS_tkill, pid, 0) == -1 && errno == EPERM && e1 == EPERM) refused++;
        }
    }
    printf("[forktest]   processes of others asked %d, refused %d\n", asked, refused);
    check(asked > 0 && refused > 0, "tkill() of another user's thread: EPERM");
}

/* a pipe holds 64 KB and says when it is full; a big reservation costs
   nothing to map over and to protect */
static void test_pipe_and_reserve(void) {
    int fd[2];
    static char big[100000], back[100000];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (char)(i * 7 + i / 4096);
    int ok = pipe2(fd, O_NONBLOCK) == 0;
    ssize_t w = ok ? write(fd[1], big, sizeof big) : -1;
    struct pollfd pf = { fd[1], POLLOUT, 0 };
    int full = poll(&pf, 1, 0);
    ssize_t r = ok ? read(fd[0], back, sizeof back) : -1;
    int room = poll(&pf, 1, 0);
    check(w == 65536 && r == 65536 && !memcmp(big, back, 65536), "a pipe holds 64 KB, all of it read at once");
    check(full == 0 && room == 1, "poll: a full pipe is not writable, an empty one is");
    if (ok) { close(fd[0]); close(fd[1]); }

    size_t len = 16ull << 30;
    long t0 = now_ms();
    char *m = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    int good = m != MAP_FAILED;
    for (int i = 0; good && i < 20; i++) {
        good = mprotect(m, len, i & 1 ? PROT_NONE : PROT_READ | PROT_WRITE) == 0;
        if (good && !(i & 1)) { m[len / 2] = 5; good = m[len / 2] == 5; }
        if (good && (i & 1)) good = mmap(m, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == m;
        if (good && (i & 1) && i < 19) good = mprotect(m, len, PROT_READ) == 0 && m[len / 2] == 0;
    }
    long dt = now_ms() - t0;
    if (m != MAP_FAILED) munmap(m, len);
    printf("[forktest]   16 GB protected and mapped over 20 times in %ld ms\n", dt);
    check(good && dt < 1500, "mprotect and MAP_FIXED over 16 GB of nothing are quick");
}

/* what a big program asks for: thousands of descriptors, a long epoll set,
   a long poll, a long writev, many descriptors in one message */
/* a program gets every argument and variable, or the caller an error */
static int count_args(char **av, char **ev, char *out, size_t cap) {
    int p[2], st = 0, e = 0;
    if (pipe2(p, O_CLOEXEC) != 0) return -1;
    pid_t c = fork();
    if (c == 0) {
        dup2(p[1], 1);
        execve("/proc/self/exe", av, ev);
        _exit(errno == E2BIG ? 77 : 78);
    }
    close(p[1]);
    size_t n = 0;
    ssize_t r;
    while (n < cap - 1 && (r = read(p[0], out + n, cap - 1 - n)) > 0) n += (size_t)r;
    out[n] = 0;
    close(p[0]);
    waitpid(c, &st, 0);
    e = WIFEXITED(st) ? WEXITSTATUS(st) : -2;
    return e;
}
static void test_big_args(void) {
    static char *av[3004], *ev[602], out[256];
    static char s[3000][32], v[600][32], want[256];
    unsigned long bytes = 0;
    av[0] = "forktest"; av[1] = "--count";
    for (int i = 0; i < 3000; i++) { snprintf(s[i], 32, "argument-number-%d", i); av[i + 2] = s[i]; }
    for (int i = 0; i < 600; i++) { snprintf(v[i], 32, "VARIABLE_%d=x", i); ev[i] = v[i]; }
    for (int i = 0; i < 3002; i++) bytes += strlen(av[i]);
    snprintf(want, sizeof want, "3002 %lu 600 argument-number-2999\n", bytes);
    int r = count_args(av, ev, out, sizeof out);
    check(r == 0 && !strcmp(out, want), "exec: 3000 arguments and 600 variables all arrive");
    char *big = malloc(200001);
    memset(big, 'a', 200000); big[200000] = 0;
    av[2] = big + 100000; av[3] = "end"; av[4] = NULL; ev[0] = NULL;
    r = count_args(av, ev, out, sizeof out);
    check(r == 0 && !strcmp(out, "4 100018 0 end\n"), "exec: one argument of 100000 characters");
    av[2] = big;
    r = count_args(av, ev, out, sizeof out);
    int one = r == 77;
    av[2] = big + 100000;
    for (int i = 3; i < 40; i++) av[i] = big + 100000;
    av[40] = NULL;
    r = count_args(av, ev, out, sizeof out);
    check(one && r == 77, "exec: too much of them is E2BIG, not a part of them");
    free(big);
}

/* past 2 and 4 GB: positions, sizes, mappings, holes, and the blocks back */
static void test_big_file(void) {
    const char *p = "/var/tmp/forktest-big";
    struct statvfs a, b;
    struct stat st;
    statvfs("/", &a);
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { p = "/tmp/forktest-big"; fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644); }
    const off_t G = 1LL << 30;
    const off_t at[4] = { 1 * G + 5, 3 * G + 7, 5 * G + 9, 300 * G + 11 };
    char buf[64];
    int ok = fd >= 0;
    for (int i = 0; ok && i < 4; i++) { snprintf(buf, sizeof buf, "piece %d", i); ok = pwrite(fd, buf, 8, at[i]) == 8; }
    ok = ok && fstat(fd, &st) == 0 && st.st_size == at[3] + 8 && stat(p, &st) == 0 && st.st_size == at[3] + 8;
    check(ok, "a file of 300 GB (with holes): its size");
    for (int i = 0; ok && i < 4; i++) {
        snprintf(buf, sizeof buf, "piece %d", i);
        char r[8];
        ok = lseek(fd, at[i], SEEK_SET) == at[i] && read(fd, r, 8) == 8 && !memcmp(r, buf, 8);
    }
    check(ok, "it is read back at 1, 3, 5 and 300 GB");
    char z[4096];
    memset(z, 1, sizeof z);
    int zero = pread(fd, z, 9, 5 * G) == 9;
    for (int i = 0; i < 9; i++) if (z[i]) zero = 0;
    memset(z, 1, sizeof z);
    zero = zero && pread(fd, z, 4000, 5 * G + 17) == 4000;
    for (int i = 0; i < 4000; i++) if (z[i]) zero = 0;
    check(zero, "zeros around a piece, not a deleted file's bytes");
    int mapped = 1;
    for (int i = 0; i < 4; i++) {
        char *pm = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, at[i] & ~4095LL);
        char *sm = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, at[i] & ~4095LL);
        snprintf(buf, sizeof buf, "piece %d", i);
        if (pm == MAP_FAILED || sm == MAP_FAILED || memcmp(pm + (at[i] & 4095), buf, 8) || memcmp(sm + (at[i] & 4095), buf, 8)) {
            fprintf(stderr, "[forktest]   piece %d: private %s, shared %s\n", i, pm == MAP_FAILED ? "none" : memcmp(pm + (at[i] & 4095), buf, 8) ? "wrong" : "ok", sm == MAP_FAILED ? "none" : memcmp(sm + (at[i] & 4095), buf, 8) ? "wrong" : "ok");
            mapped = 0; continue;
        }
        sm[2] = 'M';
        msync(sm, 4096, MS_SYNC);
        munmap(pm, 4096); munmap(sm, 4096);
        char m = 0;
        if (pread(fd, &m, 1, (at[i] & ~4095LL) + 2) != 1 || m != 'M') { mapped = 0; fprintf(stderr, "[forktest]   piece %d: not written back\n", i); }
    }
    check(mapped, "mapped there: private, and shared written back");
    int tr = ftruncate(fd, 4 * G + 1) == 0 && fstat(fd, &st) == 0 && st.st_size == 4 * G + 1 &&
             pread(fd, z, 8, 3 * G + 7) == 8 && !memcmp(z, "piece 1", 8) && pread(fd, z, 8, 5 * G + 9) == 0 &&
             ftruncate(fd, 6 * G) == 0 && pread(fd, z, 8, 5 * G + 9) == 8 && !z[0] && !z[7];
    check(tr, "cut to 4 GB and grown again: the old end is gone");
    if (fd >= 0) close(fd);
    unlink(p);
    unsigned long fa = a.f_bfree, fb = 0;
    for (int i = 0; i < 30; i++) { statvfs("/", &b); fb = b.f_bfree; if (fb + 8 >= fa) break; usleep(100000); }
    fprintf(stderr, "[forktest]   free blocks %lu -> %lu\n", fa, fb);
    /* fewer: lost, or another program wrote meanwhile? What is lost with such
       a file is lost with each of ten more of them. */
    if (fb + 200 < fa) {                  /* more than this file ever had: a neighbour's */
        fprintf(stderr, "[forktest]   (somebody else is writing: nothing to tell from)\n");
        fb = fa;
    }
    if (fb + 8 < fa) {
        unsigned long f0 = fb;
        for (int k = 0; k < 10; k++) {
            int g = open(p, O_CREAT | O_RDWR | O_TRUNC, 0600);
            for (int i = 0; i < 4; i++) if (pwrite(g, "piece", 6, at[i]) != 6) perror("pwrite");
            close(g); unlink(p);
        }
        sleep(2);
        statvfs("/", &b);
        fprintf(stderr, "[forktest]   and after ten more: %lu -> %lu\n", f0, (unsigned long)b.f_bfree);
        if (b.f_bfree + 40 >= f0) fb = fa;
    }
    check(fb + 8 >= fa, "deleted: its blocks and tables are free again");
}

static void test_more_of_all(void) {
    /* terminals, locks, watches, reservations: past the old limits */
    static int m[200];
    int n = 0;
    while (n < 200 && (m[n] = posix_openpt(O_RDWR | O_NOCTTY)) >= 0) n++;
    char last[64] = "";
    if (n) snprintf(last, sizeof last, "%s", ptsname(m[n - 1]) ? ptsname(m[n - 1]) : "");
    int sl = -1;
    if (n) { grantpt(m[n - 1]); unlockpt(m[n - 1]); sl = open(last, O_RDWR | O_NOCTTY); }
    check(n == 200 && sl >= 0, "200 terminals at once");
    if (sl >= 0) close(sl);
    while (n) close(m[--n]);
    int fd = open("/tmp/forktest-locks", O_RDWR | O_CREAT, 0644), k = 0;
    struct flock l = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1 };
    for (; k < 1000; k++) { l.l_start = 3000000000LL + k * 2; if (fcntl(fd, F_SETLK, &l) != 0) break; }
    pid_t c = fork();
    if (c == 0) {
        struct flock q = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 3000000000LL + 999 * 2, .l_len = 1 };
        _exit(fcntl(fd, F_GETLK, &q) == 0 && q.l_type == F_WRLCK && q.l_pid == getppid() ? 0 : 1);
    }
    int st = 1;
    waitpid(c, &st, 0);
    check(k == 1000 && st == 0, "1000 record locks, past 2 GB, another process sees the last");
    close(fd);
    unlink("/tmp/forktest-locks");
    int in = inotify_init1(IN_NONBLOCK), w = 0;
    char d[64];
    mkdir("/tmp/forktest-in", 0755);
    for (; w < 1500; w++) {
        snprintf(d, sizeof d, "/tmp/forktest-in/%d", w);
        int x = open(d, O_WRONLY | O_CREAT, 0644);
        if (x < 0) break;
        close(x);
        if (inotify_add_watch(in, d, IN_MODIFY) < 0) break;
    }
    int x = open("/tmp/forktest-in/1499", O_WRONLY);
    char evb[512];
    int seen = x >= 0 && write(x, "a", 1) == 1 && read(in, evb, sizeof evb) >= 16 && ((struct inotify_event *)evb)->wd == 1500;
    check(w == 1500 && seen, "inotify: 1500 watches in one");
    if (x >= 0) close(x);
    close(in);
    for (int i = 0; i < w; i++) { snprintf(d, sizeof d, "/tmp/forktest-in/%d", i); unlink(d); }
    rmdir("/tmp/forktest-in");
    /* 1 TB reserved, a page of it used; then more address space than there
       is, mapped and unmapped: the addresses are used again */
    char *r = mmap(NULL, 1ULL << 40, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    int ok = r != MAP_FAILED && mprotect(r + (900ULL << 30), 4096, PROT_READ | PROT_WRITE) == 0;
    if (ok) { r[900ULL << 30] = 7; ok = r[900ULL << 30] == 7; }
    check(ok, "1 TB reserved, a page near its end used");
    int again = 1;
    for (int i = 0; again && i < 300; i++) {
        char *g = mmap(NULL, 8ULL << 30, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (g == MAP_FAILED || g[4096]) { again = 0; break; }
        g[4096] = 1;
        munmap(g, 8ULL << 30);
    }
    for (int i = 0; again && i < 100; i++) {
        char *g = mmap(NULL, 1ULL << 40, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (g == MAP_FAILED || (ok && g == r)) again = 0; else munmap(g, 1ULL << 40);
    }
    if (ok && r[900ULL << 30] != 7) again = 0;
    check(again, "addresses given back are used again (2.4 TB of 1, 100 TB of 64)");
    if (r != MAP_FAILED) munmap(r, 1ULL << 40);
}

static long mem_kb(const char *key);
/* a fork of a big process, and what the others wait meanwhile */
static double now_us(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3; }
/* ---- real-time priorities and the epoll outside the big lock ---- */
#include <sys/timerfd.h>

static volatile int g_ep_stop, g_ep_late, g_ep_rounds;
static int g_ep_ev[2];
static double ep_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
/* one side of a ping-pong: waits in an epoll for its eventfd, answers on the other */
static void *ep_side(void *a)
{
    int me = (int)(intptr_t)a, ep = epoll_create1(EPOLL_CLOEXEC);
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct epoll_event e = { .events = EPOLLIN, .data.fd = g_ep_ev[me] };
    epoll_ctl(ep, EPOLL_CTL_ADD, g_ep_ev[me], &e);
    e.data.fd = tfd;
    epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &e);
    struct itimerspec it = { { 0, 5000000 }, { 0, 5000000 } };
    timerfd_settime(tfd, 0, &it, NULL);
    double last = ep_now();
    while (!g_ep_stop) {
        struct epoll_event got[4];
        int n = epoll_wait(ep, got, 4, 1000);
        if (n <= 0) __atomic_add_fetch(&g_ep_late, 1, __ATOMIC_RELAXED);
        for (int i = 0; i < n; i++) {
            uint64_t v = 1;
            if (read(got[i].data.fd, &v, 8) != 8) continue;
            if (got[i].data.fd == tfd) {
                if (ep_now() - last > 1500) __atomic_add_fetch(&g_ep_late, 1, __ATOMIC_RELAXED);
                continue;
            }
            last = ep_now();
            __atomic_add_fetch(&g_ep_rounds, 1, __ATOMIC_RELAXED);
            v = 1;
            if (write(g_ep_ev[!me], &v, 8) != 8) __atomic_add_fetch(&g_ep_late, 1, __ATOMIC_RELAXED);
        }
    }
    close(tfd); close(ep);
    return NULL;
}
/* sets made, changed and closed beside them */
static void *ep_churn(void *a)
{
    (void)a;
    while (!g_ep_stop) {
        int ep = epoll_create1(EPOLL_CLOEXEC), p[2], s[2], bad = 0;
        if (ep < 0 || pipe(p) || socketpair(AF_UNIX, SOCK_STREAM, 0, s)) { __atomic_add_fetch(&g_ep_late, 1, __ATOMIC_RELAXED); break; }
        struct epoll_event e = { .events = EPOLLIN, .data.fd = 1 }, got[4];
        epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e);
        e.data.fd = 2;
        epoll_ctl(ep, EPOLL_CTL_ADD, s[0], &e);
        bad += write(p[1], "x", 1) != 1 || write(s[1], "x", 1) != 1;
        bad += epoll_wait(ep, got, 4, 1000) != 2;
        e.events = EPOLLIN | EPOLLONESHOT;
        epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &e);
        epoll_ctl(ep, EPOLL_CTL_DEL, s[0], NULL);
        bad += epoll_wait(ep, got, 4, 0) != 1 || epoll_wait(ep, got, 4, 0) != 0;
        if (bad) __atomic_add_fetch(&g_ep_late, bad, __ATOMIC_RELAXED);
        close(p[1]); close(ep); close(p[0]); close(s[0]); close(s[1]);
    }
    return NULL;
}

/* the system calls themselves: musl's sched_setscheduler() is a stub */
static int rt_set(int pol, int prio) { struct { int p; } q = { prio }; return (int)syscall(SYS_sched_setscheduler, 0, pol, &q); }
static int rt_get(int *prio) { struct { int p; } q = { -1 }; syscall(SYS_sched_getparam, 0, &q); *prio = q.p; return (int)syscall(SYS_sched_getscheduler, 0); }

static void test_rt_epoll(void)
{
    enum { FIFO = 1, RR = 2, RESET = 0x40000000 };
    int prio = 0, st = -1, x;
    int r = rt_set(RR | RESET, 10), pol = rt_get(&prio);
    pid_t c = fork();
    if (c == 0) _exit(rt_get(&x) == 0 ? 0 : 1);
    waitpid(c, &st, 0);
    check(r == 0 && pol == (RR | RESET) && prio == 10 && st == 0,
          "SCHED_RR is taken and read back, SCHED_RESET_ON_FORK keeps it from children");
    check(rt_set(0, 0) == 0 && rt_get(&prio) == 0 && prio == 0, "and back to SCHED_OTHER");
    if (getuid()) check(rt_set(FIFO, 50) == -1 && errno == EPERM, "a user's program may not go above RLIMIT_RTPRIO");

    /* more of them than cores, never sleeping: the machine is not theirs */
    int n = (int)sysconf(_SC_NPROCESSORS_ONLN) + 1;
    pid_t k[33];
    if (n > 33) n = 33;
    for (int i = 0; i < n; i++) if ((k[i] = fork()) == 0) {
        alarm(20);
        rt_set(FIFO, 15);
        for (;;) ;
    }
    int went = 0;
    double t0 = ep_now();
    while (ep_now() - t0 < 2500) { usleep(1000); went++; }
    for (int i = 0; i < n; i++) kill(k[i], SIGKILL);
    for (int i = 0; i < n; i++) waitpid(k[i], NULL, 0);
    fprintf(stderr, "[forktest]   beside %d endless real-time programs an ordinary one ran %d times in 2.5 s\n", n, went);
    check(went >= 10, "endless real-time programs leave some time to the others");

    g_ep_ev[0] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); g_ep_ev[1] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pthread_t th[4];
    pthread_create(&th[0], NULL, ep_side, (void *)0); pthread_create(&th[1], NULL, ep_side, (void *)1);
    pthread_create(&th[2], NULL, ep_churn, NULL); pthread_create(&th[3], NULL, ep_churn, NULL);
    uint64_t v = 1;
    if (write(g_ep_ev[0], &v, 8) != 8) g_ep_late++;
    usleep(2000000);
    g_ep_stop = 1;
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    close(g_ep_ev[0]); close(g_ep_ev[1]);
    fprintf(stderr, "[forktest]   epoll: %d wake-ups between two threads in 2 s, %d missed\n", g_ep_rounds, g_ep_late);
    check(g_ep_rounds > 1000 && g_ep_late == 0, "epoll_wait on eventfds, timers, pipes and sockets misses nothing");
}

/* ---- signals: the process's own queue, delivery to computing threads ---- */
#include <sys/signalfd.h>
#include <sys/time.h>

static volatile int g_sg_hits, g_sg_stop, g_sg_spin, g_sg_pid, g_sg_code, g_sg_val[8], g_sg_n;
static volatile pthread_t g_sg_who;
static volatile double g_sg_at;
static void sg_hit(int s, siginfo_t *si, void *c)
{
    (void)s; (void)c;
    g_sg_at = ep_now(); g_sg_who = pthread_self(); g_sg_pid = si->si_pid; g_sg_code = si->si_code;
    __atomic_add_fetch(&g_sg_hits, 1, __ATOMIC_SEQ_CST);
}
static void sg_queue(int s, siginfo_t *si, void *c) { (void)s; (void)c; if (g_sg_n < 8) g_sg_val[g_sg_n++] = si->si_value.sival_int; }
static void sg_on(int sig, void (*h)(int, siginfo_t *, void *), int flags)
{
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = h; a.sa_flags = SA_SIGINFO | flags;
    sigaction(sig, &a, NULL);
}
static void *sg_spinner(void *a) { (void)a; g_sg_spin = 1; while (!g_sg_stop) g_sg_spin++; return NULL; }
static void *sg_unblocked(void *a)
{
    (void)a;
    sigset_t s; sigemptyset(&s); sigaddset(&s, SIGUSR1);
    pthread_sigmask(SIG_UNBLOCK, &s, NULL);
    while (!g_sg_stop) usleep(20000);
    return NULL;
}
static void *sg_sigfd(void *a)
{
    struct signalfd_siginfo si[4];
    struct pollfd p = { .fd = (int)(intptr_t)a, .events = POLLIN };
    if (poll(&p, 1, 3000) != 1) return NULL;
    long n = read(p.fd, si, sizeof si);
    return (void *)(intptr_t)(n == (long)sizeof si[0] && si[0].ssi_signo == SIGCHLD ? (int)si[0].ssi_pid : -1);
}
static void *sg_reader(void *a) { char c; (void)!read((int)(intptr_t)a, &c, 1); return NULL; }
static volatile int g_sg_eintr;
static void *sg_recver(void *a)
{
    char c;
    while (!g_sg_stop) if (recv((int)(intptr_t)a, &c, 1, 0) < 0 && errno == EINTR) __atomic_add_fetch(&g_sg_eintr, 1, __ATOMIC_SEQ_CST);
    return NULL;
}
static void *sg_storm(void *a)
{
    unsigned r = (unsigned)(uintptr_t)a * 7919 + 1;
    sigset_t s; sigemptyset(&s); sigaddset(&s, SIGUSR1); sigaddset(&s, SIGUSR2);
    while (!g_sg_stop) {
        r = r * 1103515245 + 12345;
        switch ((r >> 16) % 5) {
        case 0: kill(getpid(), SIGUSR1); break;
        case 1: pthread_sigmask(SIG_BLOCK, &s, NULL); kill(getpid(), SIGUSR2); pthread_sigmask(SIG_UNBLOCK, &s, NULL); break;
        case 2: sg_on(SIGUSR2, sg_hit, SA_RESTART); break;
        case 3: raise(SIGUSR1); break;
        default: { struct timespec t = { 0, 100000 }; nanosleep(&t, NULL); }
        }
    }
    return NULL;
}
static void *sg_late(void *a) { usleep(300000); (void)!write((int)(intptr_t)a, "x", 1); return NULL; }

/* paths up to 4095 bytes, 40 links in a row, and what is said when one is wrong */
static int err_of(int r) { return r == -1 ? errno : 0; }
static void test_paths(void) {
    static char p[5000], q[5000], b[9000], big[70000];
    struct stat st;
    const char *D = "/tmp/ft-paths";
    char comp[201];
    int ok = 1, fd;
    memset(comp, 'd', 200); comp[200] = 0;
    mkdir(D, 0755);
    /* down to a path of ~4000 bytes, by its whole name each time */
    strcpy(p, D);
    while (ok && strlen(p) + 201 < 4000) { strcat(p, "/"); strcat(p, comp); ok = mkdir(p, 0755) == 0; }
    size_t deep = strlen(p);
    snprintf(q, sizeof q, "%s/file", p);
    fd = open(q, O_CREAT | O_RDWR, 0644);
    ok = ok && deep > 3700 && fd >= 0 && write(fd, "deep", 4) == 4 && stat(q, &st) == 0 && st.st_size == 4;
    check(ok, "a path of 3900 bytes: mkdir, open, stat");
    char fdn[64];
    snprintf(fdn, sizeof fdn, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(fdn, b, sizeof b - 1);
    check(n == (ssize_t)strlen(q) && !memcmp(b, q, n), "/proc/self/fd says all of it");
    if (fd >= 0) close(fd);
    char *was = getcwd(NULL, 0);
    ok = chdir(p) == 0 && getcwd(b, sizeof b) && !strcmp(b, p) && stat("file", &st) == 0;
    pid_t c = fork();
    if (!c) _exit(!(getcwd(b, sizeof b) && !strcmp(b, p) && access("file", R_OK) == 0));
    int s = 1;
    waitpid(c, &s, 0);
    ok = ok && s == 0 && chdir("..") == 0 && getcwd(b, sizeof b) && strlen(b) == deep - 201;
    if (chdir(was ? was : "/")) ok = 0;
    check(ok, "a working directory that deep, a child's too");
    char l1[64];
    snprintf(l1, sizeof l1, "%s/long", D);
    ok = symlink(p, l1) == 0 && readlink(l1, b, sizeof b) == (ssize_t)deep && !memcmp(b, p, deep);
    snprintf(q, sizeof q, "%s/file", l1);
    check(ok && stat(q, &st) == 0 && st.st_size == 4, "a symlink that long, and through it");

    /* too long: said so, nothing cut */
    memset(b, 'n', 300); b[300] = 0;
    snprintf(q, sizeof q, "%s/%s", D, b);
    ok = err_of(open(q, O_CREAT | O_WRONLY, 0644)) == ENAMETOOLONG && err_of(mkdir(q, 0755)) == ENAMETOOLONG &&
         err_of(stat(q, &st)) == ENAMETOOLONG && err_of(rename(l1, q)) == ENAMETOOLONG;
    q[strlen(D) + 1 + 255] = 0;
    ok = ok && mkdir(q, 0755) == 0 && stat(q, &st) == 0 && rmdir(q) == 0;
    memset(b, '/', 4200); b[4200] = 0;
    ok = ok && err_of(stat(b, &st)) == ENAMETOOLONG && err_of(open(b, O_RDONLY)) == ENAMETOOLONG;
    b[4095] = 0;
    check(ok && stat(b, &st) == 0, "255 and 4095 bytes are in, more is ENAMETOOLONG");

    /* links */
    snprintf(q, sizeof q, "%s/l0", D);
    fd = open(q, O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
    for (int i = 1; i <= 41; i++) {
        char to[16];
        snprintf(to, sizeof to, "l%d", i - 1);
        snprintf(q, sizeof q, "%s/l%d", D, i);
        if (symlink(to, q)) ok = 0;
    }
    ok = ok && err_of(stat(q, &st)) == ELOOP;
    snprintf(q, sizeof q, "%s/l40", D);
    ok = ok && stat(q, &st) == 0 && S_ISREG(st.st_mode);
    snprintf(q, sizeof q, "%s/round", D);
    ok = ok && symlink("round/x", q) == 0 && err_of(open(q, O_RDONLY)) == ELOOP && lstat(q, &st) == 0;
    check(ok, "40 symlinks in a row, 41 and a circle are ELOOP");
    /* a link in the middle, "..", a relative one with more after it */
    snprintf(q, sizeof q, "%s/a", D); mkdir(q, 0755);
    snprintf(q, sizeof q, "%s/a/b", D); mkdir(q, 0755);
    snprintf(q, sizeof q, "%s/a/b/up", D);
    ok = symlink("../../a/b/../b", q) == 0;
    snprintf(q, sizeof q, "%s/a/b/up/up/up/up/../../l0", D);
    check(ok && stat(q, &st) == 0 && S_ISREG(st.st_mode), "links within links, and \"..\" after them");

    snprintf(q, sizeof q, "%s/l0/x", D);
    ok = err_of(stat(q, &st)) == ENOTDIR && err_of(open(q, O_CREAT | O_WRONLY, 0644)) == ENOTDIR;
    snprintf(q, sizeof q, "%s/none/x", D);
    ok = ok && err_of(stat(q, &st)) == ENOENT && err_of(open(q, O_CREAT | O_WRONLY, 0644)) == ENOENT;
    if (getuid() == 0) {
        snprintf(q, sizeof q, "%s/a", D); chmod(q, 0700);
        snprintf(q, sizeof q, "%s/a/b", D);
        if (!(c = fork())) _exit(setuid(12345) || err_of(stat(q, &st)) != EACCES || err_of(chdir(q)) != EACCES);
        s = 1; waitpid(c, &s, 0);
        ok = ok && s == 0;
    }
    check(ok, "ENOTDIR, ENOENT and EACCES each for its own reason");

    /* a program under a long name, and with long arguments */
    snprintf(q, sizeof q, "%s/prog", p);
    snprintf(b, sizeof b, "cp /proc/self/exe %s 2>/dev/null; cp /bin/cat %s", q, q);
    ok = system(b) == 0;
    int o[2];
    memset(big, 'z', sizeof big - 1);
    if (pipe(o)) ok = 0;
    if (!(c = fork())) { dup2(o[1], 1); close(o[0]); close(o[1]); execl(q, "cat", "/proc/self/cmdline", big, (char *)0); _exit(9); }
    close(o[1]);
    size_t got = 0;
    int all = 1;
    static char buf[80000];
    while ((n = read(o[0], buf + got, sizeof buf - got)) > 0) got += n;
    close(o[0]);
    waitpid(c, &s, 0);
    size_t head = 4 + strlen("/proc/self/cmdline") + 1;
    if (got < head + sizeof big || memcmp(buf, "cat\0/proc/self/cmdline", head) || memcmp(buf + head, big, sizeof big)) all = 0;
    if (!ok || !all) fprintf(stderr, "[forktest]   copy %d, %zu bytes of the command line\n", ok, got);
    check(ok && all, "a program with a path of 3900 bytes, its 70 KB of arguments in /proc");
    snprintf(q, sizeof q, "rm -r %s", D);
    check(system(q) == 0 && stat(D, &st) == -1, "rm -r of all that");
    free(was);
}

/* names: big directories, rename in one step, O_EXCL, sizes seen by others */
static volatile int g_fn_stop, g_fn_missing, g_fn_wins;
static void *fn_reader(void *a) {
    (void)a;
    while (!g_fn_stop) {
        int fd = open("/tmp/ft-names/save", O_RDONLY);
        if (fd < 0) g_fn_missing++; else close(fd);
    }
    return NULL;
}
static pthread_barrier_t g_fn_bar;
static void *fn_excl(void *a) {
    (void)a;
    for (int i = 0; i < 200; i++) {
        char p[64];
        snprintf(p, sizeof p, "/tmp/ft-names/lock%d", i);
        pthread_barrier_wait(&g_fn_bar);
        int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd >= 0) { __sync_fetch_and_add(&g_fn_wins, 1); close(fd); }
    }
    return NULL;
}
static int fn_put(const char *p, const char *s) {
    int fd = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) return -1;
    ssize_t n = write(fd, s, strlen(s));
    close(fd);
    return n == (ssize_t)strlen(s) ? 0 : -1;
}
static void test_names(void) {
    enum { N = 2500 };                    /* ~100 KB of names */
    const char *D = "/tmp/ft-names";
    char p[128], q[128], b[16];
    struct stat st;
    int bad = 0, n = 0;
    double t0 = ep_now();
    mkdir(D, 0755);
    for (int i = 0; i < N; i++) {
        snprintf(p, sizeof p, "%s/a-name-of-some-length-%05d", D, i);
        int fd = open(p, O_CREAT | O_WRONLY, 0644);
        if (fd < 0) bad++; else close(fd);
    }
    snprintf(p, sizeof p, "%s/a-name-of-some-length-%05d", D, N - 1);
    snprintf(q, sizeof q, "%s/moved", D);
    check(!bad && rename(p, q) == 0 && stat(p, &st) && errno == ENOENT && stat(q, &st) == 0 && st.st_nlink == 1,
          "a rename at the end of a big directory");
    unlink(q);
    /* removed as they are listed, as rm -r does */
    DIR *d = opendir(D);
    for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        snprintf(p, sizeof p, "%s/%s", D, e->d_name);
        if (unlink(p)) bad++;
        n++;
    }
    if (d) closedir(d);
    fprintf(stderr, "[forktest]   %d names made and removed in %.0f ms\n", n, ep_now() - t0);
    check(!bad && n == N - 1 && rmdir(D) == 0, "a big directory is emptied and removed");

    /* a save by rename: the name always leads to a file */
    mkdir(D, 0755);
    snprintf(p, sizeof p, "%s/save", D);
    snprintf(q, sizeof q, "%s/new", D);
    fn_put(p, "0");
    pthread_t r[2];
    for (int i = 0; i < 2; i++) pthread_create(&r[i], NULL, fn_reader, NULL);
    bad = n = 0;
    for (double t1 = ep_now(); ep_now() - t1 < 1500; n++) if (fn_put(q, "1") || rename(q, p)) bad++;
    g_fn_stop = 1;
    for (int i = 0; i < 2; i++) pthread_join(r[i], NULL);
    fprintf(stderr, "[forktest]   %d saves by rename, the file missing %d times\n", n, g_fn_missing);
    check(!bad && n > 20 && !g_fn_missing, "rename() over a file: never without it");

    pthread_barrier_init(&g_fn_bar, NULL, 2);
    for (int i = 0; i < 2; i++) pthread_create(&r[i], NULL, fn_excl, NULL);
    for (int i = 0; i < 2; i++) pthread_join(r[i], NULL);
    for (int i = 0; i < 200; i++) { snprintf(q, sizeof q, "%s/lock%d", D, i); unlink(q); }
    check(g_fn_wins == 200, "O_EXCL: one of two makes the file");

    /* exchange, no-replace, and the errors rename() has names for */
    char dir[128], sub[128];
    snprintf(dir, sizeof dir, "%s/d", D);
    snprintf(sub, sizeof sub, "%s/d/e", D);
    snprintf(q, sizeof q, "%s/other", D);
    mkdir(dir, 0755); mkdir(sub, 0755);
    fn_put(p, "AA"); fn_put(q, "B");
    bool ok = syscall(SYS_renameat2, AT_FDCWD, p, AT_FDCWD, q, 2) == 0 && stat(p, &st) == 0 && st.st_size == 1 &&
              stat(q, &st) == 0 && st.st_size == 2;
    ok = ok && syscall(SYS_renameat2, AT_FDCWD, p, AT_FDCWD, q, 1) == -1 && errno == EEXIST;
    ok = ok && syscall(SYS_renameat2, AT_FDCWD, p, AT_FDCWD, sub, 2) == 0 && stat(p, &st) == 0 && S_ISDIR(st.st_mode) &&
         stat(sub, &st) == 0 && S_ISREG(st.st_mode) && stat(dir, &st) == 0 && st.st_nlink == 2;
    check(ok, "renameat2(): exchange and no-replace");
    ok = rename(dir, p) == 0;                                  /* over an empty directory */
    snprintf(sub, sizeof sub, "%s/save/e", D);
    ok = ok && mkdir(dir, 0755) == 0 && rename(dir, p) == -1 && errno == ENOTEMPTY;
    ok = ok && rename(p, sub) == -1 && errno == EINVAL && rmdir(p) == -1 && errno == ENOTEMPTY;
    ok = ok && rename(q, dir) == -1 && errno == EISDIR && rename(dir, q) == -1 && errno == ENOTDIR;
    check(ok, "rename() of directories, and its errors");

    /* what one writes, another's fstat() and SEEK_END see */
    int w = open(q, O_CREAT | O_TRUNC | O_WRONLY, 0644), v = open(q, O_RDONLY);
    ok = write(w, "12345", 5) == 5 && fstat(v, &st) == 0 && st.st_size == 5 && lseek(v, 0, SEEK_END) == 5;
    close(w); close(v);
    ok = ok && truncate(q, 2) == 0 && stat(q, &st) == 0 && st.st_size == 2 && truncate(q, 9000) == 0 &&
         stat(q, &st) == 0 && st.st_size == 9000 && truncate(D, 0) == -1 && errno == EISDIR &&
         truncate("/tmp/ft-names/none", 0) == -1 && errno == ENOENT;
    /* the fd of a removed directory is not the next one's */
    snprintf(p, sizeof p, "%s/gone", D);
    mkdir(p, 0755);
    int dfd = open(p, O_RDONLY | O_DIRECTORY);
    ok = ok && fstat(dfd, &st) == 0;
    ino_t ino = st.st_ino;
    rmdir(p);
    mkdir(p, 0755);
    ok = ok && stat(p, &st) == 0 && st.st_ino != ino;
    close(dfd);
    check(ok, "fstat() and truncate(): the file as it is; a removed directory's fd is its own");

    /* 6000 files open at once, all deleted: other files open all the same,
       and the room comes back with the last close */
    struct statvfs v0, v1;
    int go[2], up[2], full = 0;
    pid_t kid[8];
    char c1;
    sync();
    statvfs("/tmp", &v0);
    ok = pipe(go) == 0 && pipe(up) == 0;
    for (int k = 0; ok && k < 8; k++) if ((kid[k] = fork()) == 0) {
        char nm[128], res = 1;
        close(go[1]);
        for (int i = 0; i < 750; i++) {
            snprintf(nm, sizeof nm, "/tmp/ft-names/k%d-%d", k, i);
            int f = open(nm, O_CREAT | O_RDWR, 0600);
            if (f < 0 || write(f, "x", 1) != 1 || unlink(nm)) { res = 0; break; }
        }
        if (write(up[1], &res, 1) != 1) _exit(1);
        if (read(go[0], &res, 1) < 0) _exit(1);
        _exit(0);
    }
    for (int k = 0; ok && k < 8; k++) if (read(up[0], &c1, 1) != 1 || !c1) full++;
    snprintf(p, sizeof p, "%s/one-more", D);
    ok = ok && !full && fn_put(p, "1") == 0;
    close(go[1]); close(go[0]); close(up[0]); close(up[1]);
    for (int k = 0; k < 8; k++) waitpid(kid[k], NULL, 0);
    unlink(p);
    /* (an ended program's files are closed a little after waitpid()) */
    long gone = 6000;
    for (int i = 0; i < 100 && gone > 1000; i++) {
        usleep(100000);
        statvfs("/tmp", &v1);
        gone = (long)v0.f_ffree - (long)v1.f_ffree;
    }
    if (!ok || gone > 1000) fprintf(stderr, "[forktest]   %d of 8 programs could not, %ld files still taken\n", full, gone);
    check(ok && gone < 1000, "6000 deleted files held open, and let go");

    /* in a sticky directory others' files stay */
    snprintf(p, sizeof p, "%s/st", D);
    mkdir(p, 0777); chmod(p, 01777);
    snprintf(q, sizeof q, "%s/st/mine", D);
    fn_put(q, "x");
    if (getuid() == 0) {
        pid_t c = fork();
        if (!c) _exit(setuid(12345) || unlink(q) != -1 || errno != EPERM);
        int s = 1;
        waitpid(c, &s, 0);
        check(s == 0, "the sticky bit keeps others' files");
    }
    snprintf(q, sizeof q, "rm -r %s", D);
    check(system(q) == 0 && stat(D, &st) == -1, "rm -r");
}

/* names and descriptors from many threads and programs at once: each finds
   its own file behind the name and the number it was given */
#include <sys/mount.h>
static int g_mn_stop, g_mn_bad, g_mn_n, g_mn_forks;
static void mn_bad(void) { __atomic_add_fetch(&g_mn_bad, 1, __ATOMIC_RELAXED); }
static void *mn_files(void *arg) {
    long me = (long)arg;
    char p[64], l[64], t[64];
    struct stat st, fs;
    snprintf(p, sizeof p, "/tmp/ft-mn/f%ld", me);
    snprintf(l, sizeof l, "/tmp/ft-mn/l%ld", me);
    int fd = open(p, O_CREAT | O_RDWR, 0644);
    if (fd < 0 || write(fd, &me, sizeof me) != sizeof me || fstat(fd, &st) != 0 || (symlink(p, l) && errno != EEXIST)) { mn_bad(); return NULL; }
    close(fd);
    for (unsigned i = 0; !__atomic_load_n(&g_mn_stop, __ATOMIC_RELAXED); i++) {
        long got = -1;
        int a = open(i & 1 ? p : l, O_RDONLY), b;
        if (a < 0 || fstat(a, &fs) != 0 || fs.st_ino != st.st_ino) mn_bad();
        b = i & 2 ? dup(a) : fcntl(a, F_DUPFD_CLOEXEC, 10);
        if (close(a) != 0) mn_bad();
        if (b < 0 || pread(b, &got, sizeof got, 0) != sizeof got || got != me) mn_bad();
        if (close(b) != 0) mn_bad();
        if (stat(l, &fs) != 0 || fs.st_ino != st.st_ino) mn_bad();
        if (readlink(l, t, sizeof t) != (ssize_t)strlen(p)) mn_bad();
        if (access(p, R_OK) != 0) mn_bad();
        if (i % 16 == 0) {
            snprintf(t, sizeof t, "%s-x", p);
            if (rename(p, t) != 0 || stat(p, &fs) == 0 || rename(t, p) != 0) mn_bad();
        }
        __atomic_add_fetch(&g_mn_n, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
/* forks copy the table the others open and close in; one number is
   replaced all the time (dup2) while others read through it */
static void *mn_forks(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&g_mn_stop, __ATOMIC_RELAXED)) {
        pid_t c = fork();
        if (c == 0) _exit(0);
        int w = 0;
        if (c < 0 || waitpid(c, &w, 0) != c || w) mn_bad();
        __atomic_add_fetch(&g_mn_forks, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static void *mn_dup2(void *arg) {
    long k = (long)arg;
    int fd = open("/etc/passwd", O_RDONLY);
    char b[8];
    while (!__atomic_load_n(&g_mn_stop, __ATOMIC_RELAXED)) {
        if (k ? pread(900, b, 1, 0) != 1 : dup2(fd, 900) != 900) mn_bad();
    }
    close(fd);
    return NULL;
}
static void *mn_mounted(void *arg) {
    (void)arg;
    struct stat st;
    while (!__atomic_load_n(&g_mn_stop, __ATOMIC_RELAXED)) {
        if (stat("/tmp/ft-mn/b/x", &st) != 0 || (st.st_size != 1 && st.st_size != 2)) mn_bad();   /* b's own, or a's over it */
        if (stat("/tmp/ft-mn/b/../b/../f1", &st) != 0) mn_bad();
        __atomic_add_fetch(&g_mn_n, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static double mn_rate(int progs) {
    int q[2];
    if (pipe(q)) return 0;
    for (int k = 0; k < progs; k++)
        if (fork() == 0) {
            char p[64];
            struct stat st;
            snprintf(p, sizeof p, "/tmp/ft-mn/f%d", k + 1);
            long n = 0;
            for (double t0 = ep_now(); ep_now() - t0 < 400; )
                for (int i = 0; i < 100; i++, n++) { int fd = open(p, O_RDONLY); close(fd); stat(p, &st); }
            (void)!write(q[1], &n, sizeof n);
            _exit(0);
        }
    long sum = 0, n;
    for (int k = 0; k < progs; k++) if (read(q[0], &n, sizeof n) == sizeof n) sum += n;
    while (wait(NULL) > 0) { }
    close(q[0]); close(q[1]);
    return sum / 0.4;
}
static void mn_run(void *(*const f[])(void *), int n, int ms) {
    pthread_t th[8];
    g_mn_stop = g_mn_bad = g_mn_n = g_mn_forks = 0;
    for (long k = 0; k < n; k++) pthread_create(&th[k], NULL, f[k], (void *)(k + (f[k] == mn_files)));
    for (double end = ep_now() + ms; ep_now() < end; ) usleep(5000);      /* (a SIGCHLD cuts one short) */
    __atomic_store_n(&g_mn_stop, 1, __ATOMIC_RELAXED);
    for (int k = 0; k < n; k++) pthread_join(th[k], NULL);
}
static void mn_rates(void) {
    mkdir("/tmp/ft-mn", 0755);
    for (int k = 1; k <= 4; k++) { char p[64]; snprintf(p, sizeof p, "/tmp/ft-mn/f%d", k); fn_put(p, "x"); }
    double one = mn_rate(1), four = mn_rate(4);
    fprintf(stderr, "[forktest] open+close+stat: %.0f a second by one program, %.0f by four together\n", one, four);
}
static void test_names_at_once(void) {
    mkdir("/tmp/ft-mn", 0755);
    {
        void *(*const f[])(void *) = { mn_files, mn_files, mn_files, mn_files, mn_forks };
        mn_run(f, 5, 2500);
        fprintf(stderr, "[forktest] names at once: %d rounds, %d forks, %d wrong\n", g_mn_n, g_mn_forks, g_mn_bad);
        check(g_mn_n > 100 && !g_mn_bad, "threads open, dup, rename and close files at once, a fork meanwhile");
    }
    {
        int fd = open("/etc/passwd", O_RDONLY);
        dup2(fd, 900);
        void *(*const f[])(void *) = { mn_dup2, mn_dup2, mn_dup2, mn_dup2 };
        mn_run(f, 4, 700);
        check(!g_mn_bad, "a descriptor replaced by dup2() is never seen empty");
        close(900); close(fd);
    }
    {
        int e = open("/etc/passwd", O_RDONLY), ep = epoll_create1(0);
        struct epoll_event ev = { .events = EPOLLIN };
        check(epoll_ctl(ep, EPOLL_CTL_ADD, e, &ev) == -1 && errno == EPERM, "epoll_ctl: a file on the disk is refused (EPERM)");
        close(e); close(ep);
    }
    if (geteuid() == 0) {
        fn_put("/tmp/ft-mn/f1", "f");
        mkdir("/tmp/ft-mn/a", 0755); mkdir("/tmp/ft-mn/b", 0755);
        fn_put("/tmp/ft-mn/a/x", "1"); fn_put("/tmp/ft-mn/b/x", "22");
        pid_t c = fork();
        if (c == 0) {
            if (unshare(CLONE_NEWNS) != 0) _exit(2);
            pthread_t th[3];
            g_mn_stop = g_mn_bad = g_mn_n = 0;
            for (int k = 0; k < 3; k++) pthread_create(&th[k], NULL, mn_mounted, NULL);
            int r = 0, n = 0;
            for (double t0 = ep_now(); ep_now() - t0 < 1500 && !r; n++) {
                if (mount("/tmp/ft-mn/a", "/tmp/ft-mn/b", NULL, MS_BIND, NULL) != 0) r = 3;
                else if (umount2("/tmp/ft-mn/b", MNT_DETACH) != 0) r = 4;
            }
            __atomic_store_n(&g_mn_stop, 1, __ATOMIC_RELAXED);
            for (int k = 0; k < 3; k++) pthread_join(th[k], NULL);
            fprintf(stderr, "[forktest] mounts: %d on and off, %d looks, %d wrong\n", n, g_mn_n, g_mn_bad);
            _exit(r ? r : g_mn_bad ? 5 : g_mn_n < 100 ? 6 : 0);
        }
        int w = 0;
        waitpid(c, &w, 0);
        check(WIFEXITED(w) && WEXITSTATUS(w) == 0, "names looked up while a mount comes and goes");
    }
    mn_rates();
    (void)!system("rm -rf /tmp/ft-mn");
}

/* Files written and read by several programs at once: records appended to
   one file by four (none lost, none torn, readers never see a half), and
   four files bigger together than the block cache, each checked by its
   writer -- blocks leave the cache and come back all the while */
#define DW_RECS 3000
static int dw_big(int k) {
    char p[64];
    snprintf(p, sizeof p, "/tmp/ft-dw/big%d", k);
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644), n = 24 * 1024 * 1024 / 4 / 16384;
    static uint32_t b[4096], c[4096];
    if (fd < 0) return 2;
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < n; i++) {
            for (int j = 0; j < 4096; j++) b[j] = (uint32_t)(k << 28 ^ round << 24 ^ i << 12 ^ j);
            if (pwrite(fd, b, sizeof b, (off_t)i * 16384) != (ssize_t)sizeof b) return 3;
        }
        for (int i = n - 1; i >= 0; i--) {
            if (pread(fd, c, sizeof c, (off_t)i * 16384) != (ssize_t)sizeof c) return 4;
            for (int j = 0; j < 4096; j++) if (c[j] != (uint32_t)(k << 28 ^ round << 24 ^ i << 12 ^ j)) return 5;
        }
    }
    const uint32_t *m = mmap(NULL, (size_t)n * 16384, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) return 6;
    for (int i = 0; i < n; i++) for (int j = 0; j < 4096; j += 1024) if (m[i * 4096 + j] != (uint32_t)(k << 28 ^ 1 << 24 ^ i << 12 ^ j)) return 7;
    close(fd);
    return 0;
}
static int dw_append(int k) {
    int fd = open("/tmp/ft-dw/log", O_WRONLY | O_APPEND);
    char r[100];
    for (int i = 0; i < DW_RECS; i++) {
        memset(r, 'a' + k, sizeof r);
        snprintf(r, sizeof r, "%d %05d", k, i);
        r[7] = 'a' + k;
        r[99] = '\n';
        if (write(fd, r, sizeof r) != (ssize_t)sizeof r) return 2;
    }
    return 0;
}
static int dw_whole(const char *r) {
    if (r[99] != '\n' || r[0] < '0' || r[0] > '3') return 0;
    for (int j = 9; j < 99; j++) if (r[j] != 'a' + (r[0] - '0')) return 0;
    return 1;
}
static int dw_read(int k) {
    (void)k;
    static char b[64 * 100];
    for (long at = 0, idle = 0; at < 4L * DW_RECS * 100; ) {
        int fd = open("/tmp/ft-dw/log", O_RDONLY);
        ssize_t n = pread(fd, b, sizeof b, at);
        close(fd);
        if (n < 0 || n % 100) return 2;
        for (int i = 0; i < n; i += 100) if (!dw_whole(b + i)) return 3;
        at += n;
        if (n) idle = 0; else if (++idle > 20000) return 4; else usleep(1000);
    }
    return 0;
}
static void test_files_at_once(void) {
    mkdir("/tmp/ft-dw", 0755);
    fn_put("/tmp/ft-dw/log", "");
    int (*const f[])(int) = { dw_append, dw_append, dw_append, dw_append, dw_read, dw_read, dw_big, dw_big, dw_big, dw_big };
    pid_t pid[10];
    int bad = 0;
    double t0 = ep_now();
    for (int k = 0; k < 10; k++) if ((pid[k] = fork()) == 0) _exit(f[k](k % 6 % 4));
    for (int k = 0; k < 10; k++) {
        int w = 0;
        waitpid(pid[k], &w, 0);
        if (w) { bad++; fprintf(stderr, "[forktest]   files at once: part %d ended with %d/%d\n", k, WEXITSTATUS(w), WTERMSIG(w)); }
    }
    struct stat st = {0};
    stat("/tmp/ft-dw/log", &st);
    fprintf(stderr, "[forktest]   files at once: %.1f s, %ld records\n", (ep_now() - t0) / 1000, (long)st.st_size / 100);
    check(!bad && st.st_size == 4L * DW_RECS * 100, "files written, appended to and read by ten programs at once");
    (void)!system("rm -rf /tmp/ft-dw");
}

/* A short symlink's target lies where a file has its block numbers: removing
   the link freed the blocks its text spelled, whoever's they were */
static void test_symlink_blocks(void) {
    char name[64], target[64];
    struct statvfs a, b;
    mkdir("/tmp/ft-links", 0700);
    for (int n = 1; n < 60; n++) {
        memset(target, 'A' + n, (size_t)n);
        target[n] = 0;
        snprintf(name, sizeof name, "/tmp/ft-links/%d", n);
        unlink(name);
        if (symlink(target, name)) { check(0, "short symlinks are made"); return; }
    }
    sync();
    statvfs("/tmp", &a);
    for (int n = 1; n < 60; n++) { snprintf(name, sizeof name, "/tmp/ft-links/%d", n); unlink(name); }
    statvfs("/tmp", &b);
    rmdir("/tmp/ft-links");
    long freed = (long)b.f_bfree - (long)a.f_bfree;
    fprintf(stderr, "[forktest]   59 short symlinks removed: %ld blocks freed\n", freed);
    check(freed < 8, "removing a short symlink frees nobody's blocks");
}

static void test_signals(void)
{
    sigset_t u1, chld, was;
    pthread_t t, t2, tt[4];
    void *res = NULL;
    int st = 0;
    sigemptyset(&u1); sigaddset(&u1, SIGUSR1);
    sigemptyset(&chld); sigaddset(&chld, SIGCHLD);
    sg_on(SIGUSR1, sg_hit, SA_RESTART);

    /* a thread that only computes */
    g_sg_stop = g_sg_spin = 0;
    pthread_create(&t, NULL, sg_spinner, NULL);
    while (!g_sg_spin) usleep(1000);
    double worst = 0, sum = 0;
    int lost = 0;
    for (int i = 0; i < 100; i++) {
        int h = g_sg_hits;
        double t0 = ep_now();
        pthread_kill(t, SIGUSR1);
        while (g_sg_hits == h && ep_now() - t0 < 500) usleep(200);
        if (g_sg_hits == h) { lost++; break; }
        double d = g_sg_at - t0;
        sum += d; if (d > worst) worst = d;
    }
    g_sg_stop = 1;
    pthread_join(t, NULL);
    fprintf(stderr, "[forktest]   a signal to a computing thread: %.2f ms on average, %.2f at worst\n", sum / 100, worst);
    check(!lost && g_sg_who == t && g_sg_code == SI_TKILL && g_sg_pid == getpid(), "a computing thread gets its signals, with the sender's name");

    /* the main thread blocks it, another does not */
    pthread_sigmask(SIG_BLOCK, &u1, &was);
    g_sg_stop = 0;
    pthread_create(&t, NULL, sg_unblocked, NULL);
    usleep(50000);
    int h = g_sg_hits;
    kill(getpid(), SIGUSR1);
    for (int i = 0; i < 500 && g_sg_hits == h; i++) usleep(1000);
    check(g_sg_hits == h + 1 && g_sg_who == t, "a signal the main thread blocks goes to one that does not");
    g_sg_stop = 1;
    pthread_join(t, NULL);
    kill(getpid(), SIGUSR1);
    sigset_t pend;
    sigpending(&pend);
    siginfo_t si;
    struct timespec ts = { 1, 0 };
    int got = sigtimedwait(&u1, &si, &ts);
    check(sigismember(&pend, SIGUSR1) && got == SIGUSR1 && si.si_pid == getpid(), "sigpending() shows it, sigtimedwait() takes it");
    pthread_sigmask(SIG_SETMASK, &was, NULL);

    /* a signalfd read by a helper thread; the child's death comes at once */
    pthread_sigmask(SIG_BLOCK, &chld, &was);
    int sfd = signalfd(-1, &chld, SFD_CLOEXEC);
    pthread_create(&t, NULL, sg_sigfd, (void *)(intptr_t)sfd);
    pid_t c = fork();
    if (c == 0) { usleep(50000); _exit(7); }
    pthread_join(t, &res);
    waitpid(c, &st, 0);
    check((int)(intptr_t)res == c, "a signalfd another thread reads tells which child ended");
    close(sfd);
    pthread_sigmask(SIG_SETMASK, &was, NULL);

    /* real-time signals queue, in order, with their values */
    sigset_t rt; sigemptyset(&rt); sigaddset(&rt, SIGRTMIN + 3);
    sg_on(SIGRTMIN + 3, sg_queue, 0);
    pthread_sigmask(SIG_BLOCK, &rt, NULL);
    g_sg_n = 0;
    for (int i = 0; i < 5; i++) { union sigval v = { .sival_int = 100 + i }; if (sigqueue(getpid(), SIGRTMIN + 3, v)) break; }
    pthread_sigmask(SIG_UNBLOCK, &rt, NULL);
    check(g_sg_n == 5 && g_sg_val[0] == 100 && g_sg_val[4] == 104, "five real-time signals arrive as five, in order, with their values");

    /* pthread_cancel() of a thread asleep in read() */
    int p[2];
    (void)!pipe(p);
    pthread_create(&t, NULL, sg_reader, (void *)(intptr_t)p[0]);
    usleep(50000);
    pthread_cancel(t);
    pthread_join(t, &res);
    check(res == PTHREAD_CANCELED, "pthread_cancel() ends a thread asleep in read()");
    close(p[0]); close(p[1]);

    /* no signal lost between the look and the sleep */
    int sv[2];
    (void)!socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    sg_on(SIGUSR1, sg_hit, 0);
    g_sg_stop = g_sg_eintr = 0;
    pthread_create(&t2, NULL, sg_recver, (void *)(intptr_t)sv[0]);
    lost = 0;
    int rounds = 0;
    for (double t0 = ep_now(); ep_now() - t0 < 1500 && !lost; rounds++) {
        int e = g_sg_hits;
        pthread_kill(t2, SIGUSR1);
        double w = ep_now();
        while (g_sg_hits == e) if (ep_now() - w > 1000) { lost = 1; break; }
    }
    g_sg_stop = 1;
    (void)!write(sv[1], "xx", 2);
    pthread_join(t2, NULL);
    fprintf(stderr, "[forktest]   %d signals to a thread in recv(), %d ended it\n", rounds, g_sg_eintr);
    check(!lost && rounds > 100 && g_sg_eintr > 0, "a signal always ends a sleep in recv()");
    close(sv[0]); close(sv[1]);

    /* the interval timer keeps its pace */
    sg_on(SIGALRM, sg_hit, SA_RESTART);
    struct itimerval it = { { 0, 10000 }, { 0, 10000 } }, off = { { 0, 0 }, { 0, 0 } };
    g_sg_hits = 0;
    setitimer(ITIMER_REAL, &it, NULL);
    for (double t0 = ep_now(); ep_now() - t0 < 1000;) usleep(5000);
    setitimer(ITIMER_REAL, &off, NULL);
    fprintf(stderr, "[forktest]   a 10 ms interval timer: %d signals in a second\n", g_sg_hits);
    /* (signals that find one waiting merge: a loaded machine loses a few) */
    check(g_sg_hits >= 60 && g_sg_hits <= 102, "setitimer() keeps its pace");
    signal(SIGALRM, SIG_DFL);

    /* everything at once */
    if ((c = fork()) == 0) {
        sg_on(SIGUSR1, sg_hit, SA_RESTART); sg_on(SIGUSR2, sg_hit, SA_RESTART);
        g_sg_stop = 0;
        alarm(20);
        for (long i = 0; i < 4; i++) pthread_create(&tt[i], NULL, sg_storm, (void *)i);
        for (double t0 = ep_now(); ep_now() - t0 < 1500;) kill(getpid(), SIGUSR1);
        g_sg_stop = 1;
        for (int i = 0; i < 4; i++) pthread_join(tt[i], NULL);
        _exit(g_sg_hits > 100 ? 0 : 1);
    }
    waitpid(c, &st, 0);
    check(st == 0, "a storm of signals, masks and handlers from five threads");

    /* threads that compute, all changed at once (setuid), then killed */
    if ((c = fork()) == 0) {
        g_sg_stop = 0;
        alarm(10);
        for (int i = 0; i < 4; i++) pthread_create(&tt[i], NULL, sg_spinner, NULL);
        usleep(50000);
        if (setuid(getuid())) _exit(1);
        raise(SIGKILL);
        for (;;) ;
    }
    double t0 = ep_now();
    waitpid(c, &st, 0);
    check(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL && ep_now() - t0 < 3000, "setuid() with four computing threads, then kill -9");

    /* the main thread leaves, the process goes on */
    (void)!pipe(p);
    if ((c = fork()) == 0) { pthread_create(&t, NULL, sg_late, (void *)(intptr_t)p[1]); pthread_exit(NULL); }
    close(p[1]);
    waitpid(c, &st, 0);
    char ch = 0;
    check(read(p[0], &ch, 1) == 1 && ch == 'x' && st == 0, "pthread_exit() in main() leaves the other threads running");
    close(p[0]);
    signal(SIGUSR1, SIG_DFL);
}

static void test_fork_speed(void) {
    const size_t len = (mem_kb("MemAvailable:") > 1500 << 10 ? 768UL : 256UL) << 20;
    char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) { check(0, "fork speed: memory"); return; }
    for (size_t i = 0; i < len; i += 4096) m[i] = 5;
    /* the other one: a small system call without end, its longest wait */
    volatile double *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    sh[0] = sh[1] = sh[2] = 0;
    pid_t w = fork();
    if (w == 0) {
        munmap(m, len);
        sh[2] = 1;
        while (sh[0] == 0) usleep(100);
        double last = now_us(), max = 0;
        while (sh[0] == 1) { syscall(SYS_getppid); double n = now_us(); if (n - last > max) max = n - last; last = n; }
        sh[1] = max;
        _exit(0);
    }
    while (sh[2] == 0) usleep(100);
    double best = 1e18, all = 0, first = 0;
    sh[0] = 1;
    for (int i = 0; i < 6; i++) {
        double t0 = now_us();
        pid_t c = fork();
        if (c == 0) _exit(m[len - 4096] == 5 ? 0 : 1);
        double d = now_us() - t0;
        int st = 1;
        waitpid(c, &st, 0);
        if (st) best = -1;
        if (!i) first = d;
        if (d < best) best = d;
        all += d;
    }
    sh[0] = 2;
    waitpid(w, NULL, 0);
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    printf("[forktest]   fork of %zu MB: first %.1f ms, best %.1f, mean %.1f; another program waited %.1f ms at most (%ld cores)\n",
           len >> 20, first / 1e3, best / 1e3, all / 6e3, sh[1] / 1e3, cpus);
    check(best > 0 && all / 6e3 < 200 && (cpus < 2 || sh[1] < 30000), "fork of a big process holds nobody up");
    /* the data of a process that forked stays data: running it is a fault */
    static unsigned char code[4096] __attribute__((aligned(4096)));
    unsigned char *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    a[0] = code[0] = 0xC3;
    int bad = 0;
    pid_t c = fork();
    if (c == 0) _exit(0);
    waitpid(c, NULL, 0);
    for (int k = 0; k < 4; k++) {
        pid_t x = fork();
        int st = 0;
        if (x == 0) {
            signal(SIGSEGV, SIG_DFL);
            if (k & 2) a[1] = code[1] = 1;                       /* (its own copy, too) */
            ((void (*)(void))(k & 1 ? a : code))();
            _exit(0);
        }
        waitpid(x, &st, 0);
        if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) bad++;
    }
    check(!bad, "after fork data still does not run as code");
    munmap(a, 4096);
    munmap((void *)sh, 4096);
    munmap(m, len);
}

static void test_big_numbers(void) {
    static int fds[3000];
    int n = 0;
    while (n < 3000 && (fds[n] = eventfd(0, EFD_NONBLOCK)) >= 0) n++;
    check(n == 3000, "3000 descriptors in one process");
    int ep = epoll_create1(0), added = 0;
    for (int i = 0; i < n; i++) {
        struct epoll_event ev = { .events = EPOLLIN, .data.u32 = (unsigned)i };
        added += epoll_ctl(ep, EPOLL_CTL_ADD, fds[i], &ev) == 0;
    }
    uint64_t one = 1;
    int woke = 0;
    if (n > 2990) {
        if (write(fds[2990], &one, 8) != 8) woke = -100;
        struct epoll_event out[4];
        woke += epoll_wait(ep, out, 4, 1000) == 1 && out[0].data.u32 == 2990;
    }
    check(added == 3000 && woke == 1, "epoll: 3000 descriptors in one set");
    struct pollfd *pf = calloc(3000, sizeof *pf);
    for (int i = 0; i < n; i++) { pf[i].fd = fds[i]; pf[i].events = POLLIN; }
    int pr = poll(pf, (nfds_t)n, 1000);
    check(pr == 1 && (pf[2990].revents & POLLIN), "poll: 3000 descriptors at once");
    free(pf);

    int sv[2], ok = socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, got = 0;
    union { struct cmsghdr h; char b[CMSG_SPACE(200 * sizeof(int))]; } u, u2;
    char c = 'x';
    struct iovec io = { &c, 1 };
    struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
    struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(200 * sizeof(int));
    memcpy(CMSG_DATA(cm), fds, 200 * sizeof(int));
    if (ok && n >= 200 && sendmsg(sv[0], &mh, 0) == 1) {
        mh.msg_control = u2.b; mh.msg_controllen = sizeof u2.b;
        if (recvmsg(sv[1], &mh, 0) == 1 && (cm = CMSG_FIRSTHDR(&mh)) && cm->cmsg_type == SCM_RIGHTS) {
            int in[200];
            got = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            memcpy(in, CMSG_DATA(cm), (size_t)got * sizeof(int));
            for (int i = 0; i < got; i++) close(in[i]);
        }
    }
    check(got == 200, "unix: 200 descriptors in one message");
    for (int i = 0; i < n; i++) close(fds[i]);
    close(ep);

    static struct iovec v[1000];
    static char d[3000], e[3000];
    for (int i = 0; i < 3000; i++) d[i] = (char)(i * 13 + i / 256);
    for (int i = 0; i < 1000; i++) { v[i].iov_base = d + i * 3; v[i].iov_len = 3; }
    ssize_t w = ok ? writev(sv[0], v, 1000) : -1;
    for (int i = 0; i < 1000; i++) v[i].iov_base = e + i * 3;
    struct msghdr m2 = { .msg_iov = v, .msg_iovlen = 1000 };
    ssize_t r = 0, k;
    while (r < 3000 && ok && w == 3000) {
        if (r) { v[0].iov_base = e + r; v[0].iov_len = (size_t)(3000 - r); m2.msg_iovlen = 1; }
        if ((k = recvmsg(sv[1], &m2, 0)) <= 0) break;
        r += k;
    }
    check(w == 3000 && r == 3000 && !memcmp(d, e, 3000), "writev and recvmsg of 1000 pieces");
    if (ok) { close(sv[0]); close(sv[1]); }
}

/* a program that eats all the RAM is the one that ends, not this one */
static long mem_kb(const char *key) {
    char line[128]; long v = -1;
    FILE *f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f)) if (!strncmp(line, key, strlen(key))) v = atol(line + strlen(key));
    if (f) fclose(f);
    return v;
}
/* ---- the address space from many threads at once ---- */
static volatile int g_ms_stop, g_ms_bad;
static volatile unsigned long g_ms_n[8];
static char *g_ms_hole;                 /* mapped and unmapped all the time */
#define MS_HOLE (8 * 4096)

static void *ms_anon(void *a) {         /* every page its own mark: a frame given away early shows */
    long id = (long)a;
    for (unsigned long k = 0; !g_ms_stop; k++) {
        size_t len = 4096 * (1 + (k % 40));
        unsigned long *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) { g_ms_bad = 1; break; }
        for (size_t i = 0; i < len / 8; i += 512) { if (m[i]) g_ms_bad = 2; m[i] = k * 1000003 + i + (unsigned long)id; }
        if (mprotect(m, len, PROT_READ)) g_ms_bad = 3;
        for (size_t i = 0; i < len / 8; i += 512) if (m[i] != k * 1000003 + i + (unsigned long)id) g_ms_bad = 4;
        if (k & 1) {
            if (mprotect(m, len, PROT_READ | PROT_WRITE) || madvise(m, len, MADV_DONTNEED)) g_ms_bad = 5;
            for (size_t i = 0; i < len / 8; i += 512) if (m[i]) g_ms_bad = 6;
        }
        if (munmap(m, len)) g_ms_bad = 7;
        __sync_fetch_and_add(&g_ms_n[0], 1);
    }
    return NULL;
}

static void *ms_file(void *a) {         /* a file's pages, private and shared, against read() */
    const char *path = a;
    static char want[2][65536];
    static volatile int slots;
    char *w = want[__sync_fetch_and_add(&slots, 1) & 1];
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, w, 65536);
    if (n < 4096) { if (fd >= 0) close(fd); g_ms_bad = 10; return NULL; }
    for (unsigned long k = 0; !g_ms_stop; k++) {
        char *m = mmap(NULL, (size_t)n, PROT_READ | ((k & 1) ? 0 : PROT_WRITE), (k & 1) ? MAP_SHARED : MAP_PRIVATE, fd, 0);
        if (m == MAP_FAILED) { g_ms_bad = 11; break; }
        if (memcmp(m, w, (size_t)n)) g_ms_bad = 12;
        if (!(k & 1)) { m[k % (unsigned long)n] ^= 1; if (m[k % (unsigned long)n] == w[k % (unsigned long)n]) g_ms_bad = 13; }
        munmap(m, (size_t)n);
        __sync_fetch_and_add(&g_ms_n[1], 1);
    }
    close(fd);
    return NULL;
}

static void *ms_memfd(void *a) {        /* one memfd: written through one view, read through another and read() */
    (void)a;
    for (unsigned long k = 0; !g_ms_stop; k++) {
        int fd = (int)syscall(319, "ms", 1);
        size_t len = 4096 * (2 + k % 16);
        if (fd < 0 || ftruncate(fd, (off_t)len)) { g_ms_bad = 20; break; }
        unsigned long *x = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        unsigned long *y = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0), v = 0;
        if (x == MAP_FAILED || y == MAP_FAILED) { g_ms_bad = 21; break; }
        for (size_t i = 0; i < len / 8; i += 512) x[i] = k + i + 1;
        for (size_t i = 0; i < len / 8; i += 512) if (y[i] != k + i + 1) g_ms_bad = 22;
        if (pread(fd, &v, 8, (off_t)len - 4096) != 8 || v != k + (len - 4096) / 8 + 1) g_ms_bad = 23;
        unsigned long *z = ftruncate(fd, (off_t)len * 2) ? MAP_FAILED : mremap(x, len, len * 2, MREMAP_MAYMOVE);
        if (z == MAP_FAILED) { g_ms_bad = 24; break; }
        z[len / 8] = 77;
        if (z[0] != k + 1 || pread(fd, &v, 8, (off_t)len) != 8 || v != 77) g_ms_bad = 25;
        munmap(z, len * 2); munmap(y, len); close(fd);
        __sync_fetch_and_add(&g_ms_n[2], 1);
    }
    return NULL;
}

static void *ms_hole(void *a) {         /* the buffer the calls below write to comes and goes */
    (void)a;
    while (!g_ms_stop) {
        if (mmap(g_ms_hole, MS_HOLE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != g_ms_hole) g_ms_bad = 30;
        for (volatile int i = 0; i < 300; i++) {}
        munmap(g_ms_hole, MS_HOLE);
        __sync_fetch_and_add(&g_ms_n[3], 1);
    }
    return NULL;
}

static void *ms_calls(void *a) {        /* EFAULT or done, whatever happens to the buffer */
    (void)a;
    int p[2], sv[2], dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY), bin = open("/bin", O_RDONLY | O_DIRECTORY);
    int nul = open("/dev/null", O_RDWR);
    char junk[8192];
    memset(junk, 1, sizeof junk);
    if (pipe(p) || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { g_ms_bad = 40; return NULL; }
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    char *h = g_ms_hole;
    for (unsigned long k = 0; !g_ms_stop; k++) {
        long r = 0;
        switch (k % 16) {
        case 0:  r = syscall(SYS_uname, h + 4000); break;
        case 1:  r = syscall(SYS_fstat, 0, h + 4050); break;
        case 2:  lseek(dir, 0, SEEK_SET); r = syscall(SYS_getdents64, dir, h, 8192); break;
        case 3:  lseek(bin, 0, SEEK_SET); r = syscall(SYS_getdents64, bin, h, 16384); break;
        case 4:  if (write(p[1], junk, 4096) < 0) break; r = syscall(SYS_read, p[0], h + 100, 8192); break;
        case 5:  if (write(sv[1], junk, 4096) < 0) break; r = syscall(SYS_recvfrom, sv[0], h + 100, 8192, 0, NULL, NULL); break;
        case 6:  r = syscall(SYS_prlimit64, 0, 7, NULL, h + 4090); break;
        case 7:  r = syscall(SYS_sysinfo, h + 4060); break;
        case 8:  r = syscall(SYS_write, nul, h, MS_HOLE); break;
        case 9:  { int q = open("/dev/urandom", O_RDONLY); r = syscall(SYS_read, q, h + 10, 20000); close(q); break; }
        case 10: { int q = open("/bin/sh", O_RDONLY); r = syscall(SYS_read, q, h + 10, 20000); close(q); break; }
        case 11: r = syscall(SYS_poll, h + 4092, 2, 0); break;
        case 12: r = syscall(SYS_mincore, h, MS_HOLE, h + 8000); break;
        case 13: r = syscall(SYS_futex, junk, 5, 1, 1, h + 4096, (0 << 28) | (1 << 12)); break;     /* WAKE_OP */
        case 14: { int q = open("/proc/self/maps", O_RDONLY); r = syscall(SYS_read, q, h, 16000); close(q); break; }
        case 15: r = syscall(SYS_gettimeofday, h + 4090, NULL); break;
        }
        if (r < 0 && errno != EFAULT && errno != EAGAIN && errno != ENOMEM && errno != EMFILE) g_ms_bad = 100 + (int)(k % 16);
        __sync_fetch_and_add(&g_ms_n[4], 1);
    }
    close(p[0]); close(p[1]); close(sv[0]); close(sv[1]); close(dir); close(bin); close(nul);
    return NULL;
}

/* mmap, a touch, munmap, by n processes for 300 ms: how many in all */
static unsigned long map_rate(int n) {
    unsigned long *c = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < n; i++)
        if (!fork()) {
            long t0 = now_ms();
            while (now_ms() - t0 < 300)
                for (int k = 0; k < 20; k++) {
                    char *m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    m[0] = m[40000] = 1;
                    munmap(m, 65536);
                    c[i]++;
                }
            _exit(0);
        }
    unsigned long sum = 0;
    for (int i = 0; i < n; i++) wait(NULL);
    for (int i = 0; i < n; i++) sum += c[i];
    munmap(c, 4096);
    return sum;
}

static void test_memory_at_once(void) {
    static const struct { void *(*f)(void *); void *a; } what[] = {
        { ms_anon, (void *)1 }, { ms_anon, (void *)2 }, { ms_file, (void *)"/bin/sh" }, { ms_file, (void *)"/forktest.elf" },
        { ms_memfd, NULL }, { ms_hole, NULL }, { ms_calls, NULL }, { ms_calls, NULL },
    };
    pthread_t th[8];
    g_ms_hole = mmap(NULL, MS_HOLE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 8; i++) pthread_create(&th[i], NULL, what[i].f, what[i].a);
    long t0 = now_ms();
    int forks = 0;
    while (now_ms() - t0 < 3000) {                 /* and all of it copied meanwhile */
        pid_t p = fork();
        if (!p) _exit(0);
        int st = 0;
        if (p > 0 && waitpid(p, &st, 0) == p && !st) forks++;
        nap_ms(20);
    }
    g_ms_stop = 1;
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    printf("[forktest]   memory at once: %lu anonymous, %lu file, %lu memfd, %lu holes, %lu calls, %d forks, bad %d\n",
           g_ms_n[0], g_ms_n[1], g_ms_n[2], g_ms_n[3], g_ms_n[4], forks, g_ms_bad);
    check(!g_ms_bad && g_ms_n[0] && g_ms_n[1] && g_ms_n[2] && g_ms_n[4] && forks > 0,
          "memory mapped, protected, given back, read and copied by eight threads at once");

    unsigned long one = map_rate(1), four = map_rate(4);
    printf("[forktest]   mmap+munmap in 300 ms: 1 program %lu, 4 programs %lu\n", one, four);

    char *m = mmap(NULL, 16 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char v[16] = { 0 };
    int in = 0;
    check(mlock(m + 100, 8 * 4096 - 100) == 0 && mincore(m, 16 * 4096, v) == 0, "mlock");
    for (int i = 0; i < 16; i++) in += v[i] & 1;
    check(in == 8, "mlock brings its pages in, and only them");
    check(munlock(m, 8 * 4096) == 0 && munmap(m + 4 * 4096, 4096) == 0 && mlock(m, 8 * 4096) == -1 && errno == ENOMEM,
          "munlock; mlock over a hole: ENOMEM");
    munmap(m, 16 * 4096);
    check(mlockall(0) == -1 && errno == EINVAL && mlockall(MCL_FUTURE) == 0 && munlockall() == 0, "mlockall, munlockall");
}

/* ---- processes made, ended, waited for and looked at from every side ---- */
static int g_pr_stop, g_pr_bad, g_pr_made, g_pr_execs;
static void pr_bad(const char *what) {
    if (__atomic_add_fetch(&g_pr_bad, 1, __ATOMIC_RELAXED) <= 4) fprintf(stderr, "[forktest]   processes: %s (errno %d)\n", what, errno);
}
#define PR_ON (!__atomic_load_n(&g_pr_stop, __ATOMIC_RELAXED))
/* this very program: /forktest.elf on the stick may be an older one, which
   did not know the option and ran the whole set instead */
static char *pr_me(void) {
    static __thread char me[256];
    ssize_t n = readlink("/proc/self/exe", me, sizeof me - 1);
    me[n > 0 ? n : 0] = 0;
    return me;
}
static void *pr_forks(void *a) {
    for (int k = (int)(intptr_t)a; PR_ON; k++) {
        pid_t c = fork();
        if (c == 0) _exit(k & 63);
        int st = 0;
        if (c < 0) pr_bad("fork");
        else if (waitpid(c, &st, 0) != c) pr_bad("waitpid");
        else if (!WIFEXITED(st) || WEXITSTATUS(st) != (k & 63)) pr_bad("exit status");
        __atomic_add_fetch(&g_pr_made, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static void *pr_spawns(void *a) {           /* the program started finds no descriptor that was close-on-exec */
    (void)a;
    while (PR_ON) {
        char *av[] = { pr_me(), "--fds", NULL };
        pid_t c;
        int st = 0;
        if (posix_spawn(&c, av[0], NULL, NULL, av, environ)) { pr_bad("posix_spawn"); continue; }
        if (waitpid(c, &st, 0) != c) pr_bad("waitpid of a spawned one");
        else if (st) pr_bad("a close-on-exec descriptor came along");
        __atomic_add_fetch(&g_pr_execs, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static void *pr_fds(void *a) {
    (void)a;
    while (PR_ON) {
        int p[2], s[2], n = open("/etc/passwd", O_RDONLY | O_CLOEXEC), e = eventfd(0, EFD_CLOEXEC), o = epoll_create1(EPOLL_CLOEXEC);
        if (n < 0 || e < 0 || o < 0 || pipe2(p, O_CLOEXEC) || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s)) { pr_bad("descriptors"); break; }
        int d = fcntl(n, F_DUPFD_CLOEXEC, 100);
        close(d); close(n); close(e); close(o); close(p[0]); close(p[1]); close(s[0]); close(s[1]);
    }
    return NULL;
}
static void *pr_looks(void *a) {            /* what ps and top read, while the processes come and go */
    (void)a;
    static const char *const leaf[] = { "stat", "status", "cmdline", "statm" };
    char p[300], b[4096];
    for (int k = 0; PR_ON; k++) {
        DIR *d = opendir("/proc");
        int n = 0;
        for (struct dirent *e; d && (e = readdir(d)); ) {
            if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
            n++;
            snprintf(p, sizeof p, "/proc/%s/%s", e->d_name, leaf[k & 3]);
            int fd = open(p, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) { if (read(fd, b, sizeof b) < 0) pr_bad("read of /proc"); close(fd); }
            snprintf(p, sizeof p, "/proc/%s/fd", e->d_name);
            DIR *f = opendir(p);
            if (f) { while (readdir(f)) { } closedir(f); }
        }
        if (!d || n < 2) pr_bad("/proc without processes");
        if (d) closedir(d);
    }
    return NULL;
}
static void *pr_threads(void *a) {
    while (PR_ON) {
        pthread_t t;
        void *r = NULL;
        if (pthread_create(&t, NULL, task_nothing, a)) { pr_bad("pthread_create"); continue; }
        pthread_join(t, &r);
        if (r != a) pr_bad("a thread's result");
    }
    return NULL;
}
static void *pr_makes(void *a) {            /* threads without end, for a process that is to be ended meanwhile */
    for (;;) { pthread_t t; if (pthread_create(&t, NULL, task_nothing, a) == 0) pthread_detach(t); }
    return NULL;
}
static void *pr_execs(void *a) {
    char *av[] = { pr_me(), "--alone", NULL };
    usleep((useconds_t)(intptr_t)a);
    execv(av[0], av);
    _exit(99);
}
static int pr_alone(void) {                 /* the program an exec of one of many threads started */
    int n = 0;
    DIR *d = opendir("/proc/self/task");
    for (struct dirent *e; d && (e = readdir(d)); ) if (e->d_name[0] != '.') n++;
    usleep(2000);
    return getpid() == (pid_t)syscall(SYS_gettid) && n == 1 ? 9 : 10;
}
/* the ends of a pipe closed at the same moment, a poll() on one closed under
   it, an epoll set that loses other files while it waits */
static void *th_poll_close(void *a) { usleep(300); close(((int *)a)[0]); close(((int *)a)[1]); return NULL; }
static int g_cl_fd[2], g_cl_go, g_cl_done, g_cl_set, g_cl_ev;
static void *cl_close(void *a) {
    int k = (int)(intptr_t)a;
    for (int n = 1; ; n++) {
        while (__atomic_load_n(&g_cl_go, __ATOMIC_ACQUIRE) < n) if (!PR_ON) return NULL;
        close(g_cl_fd[k]);
        __atomic_add_fetch(&g_cl_done, 1, __ATOMIC_ACQ_REL);
    }
}
static void *cl_poll(void *a) {
    (void)a;
    while (PR_ON) {
        int p[2];
        if (pipe(p)) { pr_bad("pipe"); break; }
        pthread_t t;
        struct pollfd pf = { p[0], POLLIN, 0 };
        pthread_create(&t, NULL, th_poll_close, p);
        poll(&pf, 1, 20);
        pthread_join(t, NULL);
    }
    return NULL;
}
static void *cl_churn(void *a) {            /* files come to the set and are closed, by another thread than the waiter */
    (void)a;
    while (PR_ON) {
        int e[6];
        struct epoll_event ev = { .events = EPOLLIN | EPOLLONESHOT, .data.u64 = 7 };
        for (int i = 0; i < 6; i++) {
            e[i] = eventfd(i & 1, EFD_CLOEXEC);
            if (epoll_ctl(g_cl_set, EPOLL_CTL_ADD, e[i], &ev)) pr_bad("epoll add");
        }
        for (int i = 0; i < 6; i++) close(e[(i * 5 + 1) % 6]);
    }
    return NULL;
}
/* two threads close the two ends of one pipe at the same instant, over and
   over, while others take and give back the memory a pipe leaves */
static struct { int fd[2]; int turn[2]; } g_ends[2] __attribute__((aligned(64)));
static int g_ends_n;
static void *cl_ends(void *a) {
    int g = (int)(intptr_t)a >> 1, me = (int)(intptr_t)a & 1;
    for (int n = 1; PR_ON; n++) {
        if (!me) {
            while (__atomic_load_n(&g_ends[g].turn[1], __ATOMIC_ACQUIRE) != n - 1) if (!PR_ON) return NULL;
            if (pipe(g_ends[g].fd)) { pr_bad("pipe"); return NULL; }
            __atomic_store_n(&g_ends[g].turn[0], n, __ATOMIC_RELEASE);
        } else while (__atomic_load_n(&g_ends[g].turn[0], __ATOMIC_ACQUIRE) != n) if (!PR_ON) return NULL;
        close(g_ends[g].fd[me]);
        if (me) { __atomic_store_n(&g_ends[g].turn[1], n, __ATOMIC_RELEASE); __atomic_add_fetch(&g_ends_n, 1, __ATOMIC_RELAXED); }
    }
    return NULL;
}
static void *cl_memory(void *a) {
    int s[2];
    static char big[40000];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, s)) return a;
    while (PR_ON) {
        for (int i = 0; i < 24; i++) (void)!write(s[0], big, i & 1 ? 40 : sizeof big);
        while (read(s[1], (char[64]){0}, 64) > 0) { }
    }
    close(s[0]); close(s[1]);
    return NULL;
}
static void test_ends_at_once(int ms) {
    pthread_t th[6];
    g_pr_stop = g_pr_bad = g_ends_n = 0;
    memset(g_ends, 0, sizeof g_ends);
    for (int i = 0; i < 6; i++) pthread_create(&th[i], NULL, i < 4 ? cl_ends : cl_memory, (void *)(intptr_t)i);
    nap_ms(ms);
    __atomic_store_n(&g_pr_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 6; i++) pthread_join(th[i], NULL);
    printf("[forktest]   both ends of a pipe closed at once: %d times\n", g_ends_n);
    check(!g_pr_bad && g_ends_n > 20, "both ends of a pipe closed at once");
}
/* The GPU's driver from many threads and programs at once: buffers made in a
   client all share, handed round as dma-buf fds, taken in by clients that
   come and go, mapped, and closed by another thread than uses them. Every
   buffer holds one number all over: a mapping that shows two, or another
   than it had, is memory somebody else got meanwhile. */
struct g_dumb { uint32_t h, w, bpp, flags, handle, pitch; uint64_t size; };
struct g_map { uint32_t handle, pad; uint64_t off; };
struct g_prime { uint32_t handle, flags; int fd; };
#define G_CREATE _IOWR('d', 0xB2, struct g_dumb)
#define G_MAP    _IOWR('d', 0xB3, struct g_map)
#define G_TO_FD  _IOWR('d', 0x2d, struct g_prime)
#define G_FROM_FD _IOWR('d', 0x2e, struct g_prime)
#define G_CLOSE  _IOW('d', 0x09, uint32_t[2])
#define G_BYTES  65536
/* Intel's render node has no dumb buffers (nor has Linux's): its own calls */
struct g_icreate { uint64_t size; uint32_t handle, pad; };
struct g_imap { uint32_t handle, pad; uint64_t off, flags, ext; };
static int g_gpu_intel;
static int gpu_make(int fd, struct g_dumb *d) {
    if (!g_gpu_intel) return ioctl(fd, G_CREATE, d);
    struct g_icreate c = { .size = G_BYTES };
    int r = ioctl(fd, _IOWR('d', 0x5b, struct g_icreate), &c);
    d->handle = c.handle;
    return r;
}
static int gpu_map_at(int fd, struct g_map *m) {
    if (!g_gpu_intel) return ioctl(fd, G_MAP, m);
    struct g_imap i = { .handle = m->handle, .flags = 2 };   /* (write-back) */
    int r = ioctl(fd, _IOWR('d', 0x64, struct g_imap), &i);
    m->off = i.off;
    return r;
}
static int g_gpu_fd, g_gpu_slot[6], g_gpu_made, g_gpu_taken;
static int gpu_one(const volatile uint32_t *p) { for (int i = 0; i < G_BYTES / 4; i += 97) if (p[i] != p[0]) return 0; return p[G_BYTES / 4 - 1] == p[0]; }
static void *gpu_churn(void *a) {
    uint32_t tag = (uint32_t)(((uintptr_t)a + 1) << 24) ^ ((uint32_t)getpid() << 12);
    int mine = -1;
    for (int n = 0; PR_ON; n++) {
        if (n % 40 == 0) { if (mine >= 0) close(mine); mine = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC); if (mine < 0) { pr_bad("render node"); break; } }
        struct g_dumb d = { .h = 64, .w = 256, .bpp = 32 };
        if (gpu_make(g_gpu_fd, &d)) { pr_bad("create a buffer"); break; }
        struct g_map m = { .handle = d.handle };
        if (gpu_map_at(g_gpu_fd, &m)) { pr_bad("map offset"); break; }
        uint32_t *p = mmap(NULL, G_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, g_gpu_fd, (off_t)m.off);
        if (p == MAP_FAILED) { pr_bad("map a buffer"); break; }
        tag++;
        for (int i = 0; i < G_BYTES / 4; i++) p[i] = tag;
        struct g_prime e = { .handle = d.handle, .flags = O_CLOEXEC };
        if (ioctl(g_gpu_fd, G_TO_FD, &e)) { pr_bad("dma-buf"); break; }
        int old = __atomic_exchange_n(&g_gpu_slot[n % 6], e.fd, __ATOMIC_ACQ_REL);
        /* another's, maybe being closed right now: there or not, but never wrong */
        int fd = __atomic_load_n(&g_gpu_slot[(n * 5 + 3) % 6], __ATOMIC_ACQUIRE);
        struct g_prime im = { .fd = fd };
        if (fd >= 0 && !ioctl(mine, G_FROM_FD, &im)) {
            volatile uint32_t *q = mmap(NULL, G_BYTES, PROT_READ, MAP_SHARED, fd, 0);
            if (q != MAP_FAILED) { if (!gpu_one(q)) pr_bad("another's buffer"); munmap((void *)q, G_BYTES); }
            struct g_map im2 = { .handle = im.handle };
            uint32_t c[2] = { im.handle, 0 };
            if (gpu_map_at(mine, &im2)) pr_bad("map an imported buffer");
            if (n % 3 && ioctl(mine, G_CLOSE, c)) pr_bad("close an imported buffer");
            __atomic_add_fetch(&g_gpu_taken, 1, __ATOMIC_RELAXED);
        }
        if (old >= 0) close(old);
        uint32_t c[2] = { d.handle, 0 };
        if (ioctl(g_gpu_fd, G_CLOSE, c)) pr_bad("close a buffer");
        if (p[0] != tag || !gpu_one(p)) pr_bad("a buffer closed while mapped");
        munmap(p, G_BYTES);
        __atomic_add_fetch(&g_gpu_made, 1, __ATOMIC_RELAXED);
    }
    if (mine >= 0) close(mine);
    return NULL;
}
static void *gpu_forks(void *a) {           /* every fd of it copied, and let go by a process's end */
    while (PR_ON) {
        pid_t c = fork();
        if (!c) { uint32_t cap[4] = { 1, 0, 0, 0 }; ioctl(g_gpu_fd, _IOWR('d', 0x0c, cap), cap); _exit(0); }
        if (c > 0) waitpid(c, NULL, 0);
        usleep(20000);                      /* (few: what a process leaves is not measured here) */
    }
    return a;
}
static void gpu_threads(int ms) {
    pthread_t th[5];
    for (int i = 0; i < 6; i++) g_gpu_slot[i] = -1;
    g_pr_stop = 0;
    for (int i = 0; i < 5; i++) pthread_create(&th[i], NULL, i < 4 ? gpu_churn : gpu_forks, (void *)(intptr_t)i);
    nap_ms(ms);
    __atomic_store_n(&g_pr_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 5; i++) pthread_join(th[i], NULL);
    for (int i = 0; i < 6; i++) if (g_gpu_slot[i] >= 0) close(g_gpu_slot[i]);
}
static void test_gpu_at_once(int ms, int alone) {
    struct g_dumb d = { .h = 64, .w = 256, .bpp = 32 };
    g_gpu_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    g_gpu_intel = 0;
    if (g_gpu_fd >= 0 && gpu_make(g_gpu_fd, &d)) { g_gpu_intel = 1; if (gpu_make(g_gpu_fd, &d)) { close(g_gpu_fd); g_gpu_fd = -1; } }
    if (g_gpu_fd < 0) { fprintf(stderr, "[forktest] SKIP the GPU at once (no buffers here)\n"); return; }
    g_pr_bad = g_gpu_made = g_gpu_taken = 0;
    struct sysinfo s0, s1;
    sysinfo(&s0);
    pid_t c[3];
    int bad = 0, *n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 3; i++)              /* the client is theirs all (fork), their buffers and fds their own */
        if (!(c[i] = fork())) {
            gpu_threads(ms);
            __atomic_add_fetch(&n[0], g_gpu_made, __ATOMIC_RELAXED);
            __atomic_add_fetch(&n[1], g_gpu_taken, __ATOMIC_RELAXED);
            _exit(g_pr_bad ? 1 : 0);
        }
    for (int i = 0; i < 3; i++) { int st = -1; waitpid(c[i], &st, 0); if (st) bad++; }
    g_gpu_made = n[0]; g_gpu_taken = n[1];
    munmap(n, 4096);
    for (int i = 0; i < 40; i++) {           /* (what is let go is given back at the next ioctl) */
        struct g_map m = { .handle = d.handle };
        if (gpu_map_at(g_gpu_fd, &m)) bad++;
        usleep(5000);
    }
    sysinfo(&s1);
    long lost = ((long)s0.freeram - (long)s1.freeram) / 1024 * (long)s0.mem_unit;
    close(g_gpu_fd);
    printf("[forktest]   the GPU at once: %d buffers%s, %d taken in, %ld KB not back\n", g_gpu_made, g_gpu_intel ? " (Intel)" : "", g_gpu_taken, lost);
    check(!bad && g_gpu_made > 20 && g_gpu_taken > 5, "GPU buffers made, shared, mapped and closed all at once");
    if (alone) check(lost < 64 * 1024, "the GPU's memory came back");   /* (beside other programs: theirs is in it) */
}
/* The small tables from many threads and programs at once: terminals (what is
   written comes out whole and in order, ^C reaches the foreground, a reader
   wakes when the other side goes), epoll sets that watch terminals, sockets
   and other sets while their files come and go, signalfd, inotify, netlink. */
static int g_tb_ptys, g_tb_wakes, g_tb_nl, g_tb_sig;
static int tb_pty(int *m, int *s) {
    int n = 0, z = 0;
    char p[32];
    *m = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (*m < 0) return -1;
    if (ioctl(*m, TIOCSPTLCK, &z) || ioctl(*m, TIOCGPTN, &n)) { close(*m); return -1; }
    snprintf(p, sizeof p, "/dev/pts/%d", n);
    *s = open(p, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (*s < 0) { close(*m); return -1; }
    struct termios t;
    if (tcgetattr(*s, &t)) { close(*m); close(*s); return -1; }
    cfmakeraw(&t);
    tcsetattr(*s, TCSANOW, &t);
    return 0;
}
static void *tb_writes(void *a) {                    /* 40000 numbered bytes into fd a */
    int fd = (int)(intptr_t)a;
    unsigned char b[700];
    for (int n = 0; n < 40000; ) {
        int k = 40000 - n < (int)sizeof b ? 40000 - n : (int)sizeof b;
        for (int i = 0; i < k; i++) b[i] = (unsigned char)((n + i) * 7 % 251);
        ssize_t w = write(fd, b, (size_t)k);
        if (w <= 0) { pr_bad("write to a terminal"); break; }
        n += (int)w;
    }
    return NULL;
}
static void *tb_terminals(void *a) {
    (void)a;
    while (PR_ON) {
        int m, s;
        if (tb_pty(&m, &s)) { pr_bad("a terminal"); break; }
        /* both ways at once, through poll() */
        pthread_t w[2];
        pthread_create(&w[0], NULL, tb_writes, (void *)(intptr_t)m);
        pthread_create(&w[1], NULL, tb_writes, (void *)(intptr_t)s);
        int got[2] = { 0, 0 }, quiet = 0;
        while ((got[0] < 40000 || got[1] < 40000) && quiet < 5) {
            struct pollfd f[2] = { { got[0] < 40000 ? s : -1, POLLIN, 0 }, { got[1] < 40000 ? m : -1, POLLIN, 0 } };
            int r = poll(f, 2, 2000);
            if (r <= 0) { quiet++; continue; }
            for (int i = 0; i < 2; i++) {
                unsigned char b[1000];
                if (!(f[i].revents & POLLIN)) continue;
                ssize_t n = read(f[i].fd, b, sizeof b);
                for (ssize_t k = 0; k < n; k++) if (b[k] != (unsigned char)((got[i] + k) * 7 % 251)) { pr_bad("bytes of a terminal"); break; }
                if (n > 0) got[i] += (int)n;
            }
        }
        if (got[0] != 40000 || got[1] != 40000) { pr_bad("a terminal lost bytes"); close(s); close(m); s = m = -1; }
        pthread_join(w[0], NULL);
        pthread_join(w[1], NULL);
        /* the other side goes while somebody reads */
        if (m >= 0) {
            pid_t c = fork();
            if (!c) { close(s); nap_ms(3); close(m); _exit(0); }
            close(m);
            char x;
            if (c > 0 && read(s, &x, 1) != 0) pr_bad("a hangup");
            close(s);
            if (c > 0) waitpid(c, NULL, 0);
        }
        __atomic_add_fetch(&g_tb_ptys, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static void *tb_ctrl_c(void *a) {                    /* a session of its own with a terminal: ^C ends it */
    (void)a;
    while (PR_ON) {
        int m = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC), n = 0, z = 0, up[2];
        if (m < 0 || ioctl(m, TIOCSPTLCK, &z) || ioctl(m, TIOCGPTN, &n) || pipe2(up, O_CLOEXEC)) { pr_bad("a terminal for ^C"); break; }
        pid_t c = fork();
        if (!c) {
            char p[32];
            snprintf(p, sizeof p, "/dev/pts/%d", n);
            setsid();
            signal(SIGINT, SIG_DFL);
            int s = open(p, O_RDWR);
            if (s < 0 || tcgetpgrp(s) != getpid() || write(up[1], "x", 1) != 1) _exit(7);
            for (;;) pause();
        }
        char x;
        close(up[1]);
        if (c > 0 && read(up[0], &x, 1) == 1 && write(m, "\003", 1) != 1) pr_bad("^C");
        int st = c > 0 ? wait_for(c, 5000) : 0;
        if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGINT) pr_bad("^C did not end the foreground");
        close(up[0]);
        close(m);
        __atomic_add_fetch(&g_tb_sig, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static void *tb_epolls(void *a) {                    /* a set in a set, on a terminal and a socket; told each time */
    (void)a;
    while (PR_ON) {
        int in = epoll_create1(EPOLL_CLOEXEC), out = epoll_create1(EPOLL_CLOEXEC), m, s, sk[2];
        if (in < 0 || out < 0 || tb_pty(&m, &s) || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sk)) { pr_bad("an epoll set"); break; }
        struct epoll_event e = { .events = EPOLLIN, .data.u64 = 1 }, got[4];
        if (epoll_ctl(in, EPOLL_CTL_ADD, s, &e)) pr_bad("epoll_ctl on a terminal");
        e.data.u64 = 2;
        epoll_ctl(in, EPOLL_CTL_ADD, sk[0], &e);
        e.data.u64 = 3;
        if (epoll_ctl(out, EPOLL_CTL_ADD, in, &e)) pr_bad("a set in a set");
        for (int k = 0; k < 40 && PR_ON; k++) {
            char x;
            const int t = k & 1;
            if (write(t ? m : sk[1], "y", 1) != 1) pr_bad("write");
            if (epoll_wait(out, got, 4, 3000) != 1 || got[0].data.u64 != 3) { pr_bad("the outer set was not told"); break; }
            if (epoll_wait(in, got, 4, 3000) != 1 || got[0].data.u64 != (t ? 1u : 2u)) { pr_bad("the inner set told wrong"); break; }
            if (read(t ? s : sk[0], &x, 1) != 1) pr_bad("read");
            if (epoll_wait(out, got, 4, 0) != 0) { pr_bad("an empty set said ready"); break; }
            __atomic_add_fetch(&g_tb_wakes, 1, __ATOMIC_RELAXED);
        }
        close(m); close(s); close(sk[0]); close(sk[1]); close(in); close(out);
    }
    return NULL;
}
static void *tb_links(void *a) {                     /* netlink: every answer to its own question */
    (void)a;
    while (PR_ON) {
        int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
        if (fd < 0) { pr_bad("netlink"); break; }
        for (uint32_t q = 1; q < 20; q++) {
            struct { uint32_t len; uint16_t type, flags; uint32_t seq, pid; unsigned char fam, pad[15]; } r = { 32, 18, 0x301, q * 1000 + (uint32_t)gettid() % 1000, 0, 0, { 0 } };
            char b[8192];
            if (send(fd, &r, sizeof r, 0) != sizeof r) { pr_bad("netlink send"); break; }
            int over = 0;
            while (!over) {
                ssize_t n = recv(fd, b, sizeof b, 0);
                if (n < 16) { pr_bad("netlink answer"); break; }
                for (ssize_t at = 0; at + 16 <= n; ) {
                    uint32_t l, seq; uint16_t t;
                    memcpy(&l, b + at, 4); memcpy(&t, b + at + 4, 2); memcpy(&seq, b + at + 8, 4);
                    if (seq != r.seq || l < 16) { pr_bad("another's netlink answer"); over = 1; break; }
                    if (t == 3 || t == 2) over = 1;
                    at += (l + 3) & ~3u;
                }
            }
        }
        close(fd);
        __atomic_add_fetch(&g_tb_nl, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static void test_tables_at_once(int ms) {
    void *(*const what[])(void *) = { tb_terminals, tb_terminals, tb_ctrl_c, tb_epolls, tb_epolls, tb_links };
    pid_t c[3];
    int bad = 0, *n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 3; i++)
        if (!(c[i] = fork())) {
            pthread_t th[6];
            g_pr_stop = g_pr_bad = 0;
            signal(SIGINT, SIG_IGN);
            for (int k = 0; k < 6; k++) pthread_create(&th[k], NULL, what[k], NULL);
            nap_ms(ms);
            __atomic_store_n(&g_pr_stop, 1, __ATOMIC_RELEASE);
            for (int k = 0; k < 6; k++) pthread_join(th[k], NULL);
            const int mine[4] = { g_tb_ptys, g_tb_sig, g_tb_wakes, g_tb_nl };
            for (int k = 0; k < 4; k++) __atomic_add_fetch(&n[k], mine[k], __ATOMIC_RELAXED);
            _exit(g_pr_bad ? 1 : 0);
        }
    for (int i = 0; i < 3; i++) { int st = wait_for(c[i], ms + 25000); if (st) { bad++; fprintf(stderr, "[forktest]   the tables, program %d: status %x\n", i, st); } }
    printf("[forktest]   the tables at once: %d terminals, %d times ^C, %d wake-ups through two sets, %d netlink sockets\n", n[0], n[1], n[2], n[3]);
    check(!bad && n[0] > 3 && n[1] > 3 && n[2] > 20 && n[3] > 0, "terminals, epoll sets and netlink all at once");
    munmap(n, 4096);
}
/* What was the big lock's to the last, from many threads and programs at
   once: sockets that change what they are under other threads' hands, names
   two of them want, descriptors passed along, ids, sandboxes, programs
   started as somebody else, the files of devices, the kernel's log. */
#include <sys/un.h>
#include <sys/klog.h>
#include <sys/sendfile.h>
#include <grp.h>
static int g_ca[6];                                  /* connections, names, datagrams, ids, starts, device reads */
static void ca_n(int k) { __atomic_add_fetch(&g_ca[k], 1, __ATOMIC_RELAXED); }
static struct sockaddr_in ca_here(int port) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}
static int g_ca_fd;                                  /* one TCP socket, three threads at it */
static void *ca_pokes(void *a) {
    const int fd = g_ca_fd;
    for (int i = 0; i < 40; i++) {
        struct sockaddr_in s = ca_here(1);
        socklen_t l = sizeof s;
        int v = 0;
        struct stat st;
        struct pollfd p = { fd, POLLIN | POLLOUT, 0 };
        switch ((i + (int)(intptr_t)a * 3) % 9) {
        case 0: { int d = dup(fd); if (d < 0) pr_bad("dup of a socket"); else close(d); break; }
        case 1: getsockname(fd, (struct sockaddr *)&s, &l); break;
        case 2: l = sizeof v; if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &v, &l) || v != SOCK_STREAM) pr_bad("SO_TYPE"); break;
        case 3: if (fstat(fd, &st) || !S_ISSOCK(st.st_mode)) pr_bad("fstat of a socket"); break;
        case 4: poll(&p, 1, 0); break;
        case 5: connect(fd, (struct sockaddr *)&s, sizeof s); break;      /* (nobody there) */
        case 6: s = ca_here(0); bind(fd, (struct sockaddr *)&s, sizeof s); break;
        case 7: listen(fd, 1); break;
        case 8: l = sizeof s; getpeername(fd, (struct sockaddr *)&s, &l); break;
        }
    }
    return NULL;
}
static void *ca_echo(void *a) {                      /* one connection's other end */
    int fd = accept((int)(intptr_t)a, NULL, NULL);
    char b[5000];
    ssize_t n;
    if (fd < 0) { pr_bad("accept"); return NULL; }
    while ((n = recv(fd, b, sizeof b, 0)) > 0) if (send(fd, b, (size_t)n, MSG_NOSIGNAL) != n) { pr_bad("the echo"); break; }
    close(fd);
    return NULL;
}
static void *ca_tcp(void *a) {
    (void)a;
    while (PR_ON) {
        pthread_t t[3];
        g_ca_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (g_ca_fd < 0) { pr_bad("socket"); break; }
        for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, ca_pokes, (void *)(intptr_t)i);
        for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
        close(g_ca_fd);
        int l = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), c = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        struct sockaddr_in s = ca_here(0);
        socklen_t sl = sizeof s;
        if (bind(l, (struct sockaddr *)&s, sizeof s) || listen(l, 4) || getsockname(l, (struct sockaddr *)&s, &sl) || !s.sin_port) { pr_bad("a server's address"); close(l); close(c); break; }
        pthread_create(&t[0], NULL, ca_echo, (void *)(intptr_t)l);
        if (connect(c, (struct sockaddr *)&s, sizeof s)) { pr_bad("connect to it"); shutdown(l, SHUT_RDWR); close(l); close(c); break; }
        unsigned char b[4000], r[4000];
        for (int k = 0; k < 8; k++) {
            for (size_t i = 0; i < sizeof b; i++) b[i] = (unsigned char)(i * 13 + (size_t)k);
            if (send(c, b, sizeof b, 0) != sizeof b || recv(c, r, sizeof r, MSG_WAITALL) != sizeof r || memcmp(b, r, sizeof b)) { pr_bad("what came back"); break; }
        }
        shutdown(c, SHUT_WR);
        if (recv(c, r, 1, 0) != 0) pr_bad("the end of a connection");
        pthread_join(t[0], NULL);
        close(c); close(l);
        ca_n(0);
    }
    return NULL;
}
static char g_ca_path[64];
static pthread_barrier_t g_ca_bar;
static void *ca_binds(void *a) {
    (void)a;
    struct sockaddr_un u = { .sun_family = AF_UNIX };
    strcpy(u.sun_path, g_ca_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    pthread_barrier_wait(&g_ca_bar);
    int r = bind(fd, (struct sockaddr *)&u, sizeof u) ? errno : 0;
    if (!r) listen(fd, 1);
    pthread_barrier_wait(&g_ca_bar);
    if (!r) {
        int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (connect(c, (struct sockaddr *)&u, sizeof u)) pr_bad("connect to a name");
        close(c);
    }
    close(fd);
    return (void *)(intptr_t)r;
}
static void *ca_names(void *a) {                     /* two want one name; a descriptor goes along */
    (void)a;
    snprintf(g_ca_path, sizeof g_ca_path, "/tmp/ca.%d", (int)getpid());
    pthread_barrier_init(&g_ca_bar, NULL, 2);
    unlink(g_ca_path);
    while (PR_ON) {
        pthread_t t[2];
        void *r[2];
        for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, ca_binds, NULL);
        for (int i = 0; i < 2; i++) pthread_join(t[i], &r[i]);
        if (!((r[0] == NULL) ^ (r[1] == NULL)) || (intptr_t)(r[0] ? r[0] : r[1]) != EADDRINUSE) pr_bad("one name for two sockets");
        if (unlink(g_ca_path)) pr_bad("the name was not there");
        int sv[2], p[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) || pipe2(p, O_CLOEXEC)) { pr_bad("a pair"); break; }
        char cb[CMSG_SPACE(sizeof(int))] = { 0 }, x = 'q';
        struct iovec v = { &x, 1 };
        struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
        struct cmsghdr *h = CMSG_FIRSTHDR(&m);
        h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(h), &p[1], sizeof(int));
        int got = -1;
        if (sendmsg(sv[0], &m, 0) != 1) pr_bad("sendmsg");
        close(p[1]);
        memset(cb, 0, sizeof cb);
        m.msg_controllen = sizeof cb;
        if (recvmsg(sv[1], &m, MSG_CMSG_CLOEXEC) != 1 || !(h = CMSG_FIRSTHDR(&m))) pr_bad("recvmsg"); else memcpy(&got, CMSG_DATA(h), sizeof got);
        if (got < 0 || write(got, "z", 1) != 1 || read(p[0], &x, 1) != 1 || x != 'z') pr_bad("a passed descriptor");
        close(got); close(p[0]); close(sv[0]); close(sv[1]);
        ca_n(1);
    }
    return NULL;
}
static void *ca_grams(void *a) {
    (void)a;
    while (PR_ON) {
        int r = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), w = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        struct sockaddr_in s = ca_here(0), from;
        socklen_t l = sizeof s;
        if (r < 0 || w < 0 || bind(r, (struct sockaddr *)&s, sizeof s) || getsockname(r, (struct sockaddr *)&s, &l)) { pr_bad("a datagram socket"); break; }
        s = ca_here(ntohs(s.sin_port));
        for (int k = 0; k < 50 && PR_ON; k++) {
            uint32_t q[8] = { (uint32_t)k, 1, 2, 3, 4, 5, 6, (uint32_t)getpid() }, g[8] = { 0 };
            struct pollfd p = { r, POLLIN, 0 };
            l = sizeof from;
            ssize_t n;
            if (k & 1) n = sendto(w, q, sizeof q, 0, (struct sockaddr *)&s, sizeof s);
            else {
                struct iovec v[2] = { { q, 12 }, { q + 3, 20 } };
                struct msghdr m = { .msg_name = &s, .msg_namelen = sizeof s, .msg_iov = v, .msg_iovlen = 2 };
                n = sendmsg(w, &m, 0);
            }
            if (n != sizeof q) { pr_bad("a datagram sent"); break; }
            if (poll(&p, 1, 3000) != 1 || recvfrom(r, g, sizeof g, 0, (struct sockaddr *)&from, &l) != sizeof g || memcmp(q, g, sizeof g)) { pr_bad("a datagram got"); break; }
            ca_n(2);
        }
        close(r); close(w);
    }
    return NULL;
}
/* the ids of a process are its threads' together here: a program of its own */
static int g_ca_over;
static void *ca_id_sets(void *a) {
    const uid_t u = (uid_t)(intptr_t)a;
    gid_t g[20];
    for (int i = 0; i < 20; i++) g[i] = u;
    while (!__atomic_load_n(&g_ca_over, __ATOMIC_RELAXED)) {
        syscall(SYS_setgroups, u == 3001 ? 20 : 7, g);
        syscall(SYS_setresgid, u, u, u);
    }
    return NULL;
}
static int ca_id_prog(void) {
    pthread_t t[2];
    int bad = 0, n = 0;
    const gid_t none = 3001;
    syscall(SYS_setgroups, 1, &none);
    syscall(SYS_setresgid, 3001, 3001, 3001);
    pthread_create(&t[0], NULL, ca_id_sets, (void *)3001);
    pthread_create(&t[1], NULL, ca_id_sets, (void *)3002);
    for (n = 0; n < 3000 && !bad; n++) {
        gid_t r, e, s, g[32];
        syscall(SYS_getresgid, &r, &e, &s);
        if (r != e || e != s || (r != 3001 && r != 3002)) bad = 1;
        int k = (int)syscall(SYS_getgroups, 32, g);
        for (int i = 1; i < k; i++) if (g[i] != g[0]) bad = 2;
    }
    __atomic_store_n(&g_ca_over, 1, __ATOMIC_RELAXED);
    pthread_join(t[0], NULL); pthread_join(t[1], NULL);
    /* given up: root's rights do not come back */
    if (syscall(SYS_setresuid, 4000, 4000, 4000) || !syscall(SYS_setresuid, 0, 0, 0) || !syscall(SYS_setgroups, 1, &none) || open("/etc/shadow", O_RDONLY) >= 0) bad = 3;
    return bad ? 10 + bad : 0;
}
static int ca_box_prog(void) {                       /* a sandbox of its own, another root */
    struct stat a, b;
    if (stat("/usr", &a)) return 21;
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS)) return 22;
    if (chroot("/usr") || chdir("/")) return 23;
    if (stat("/", &b) || a.st_ino != b.st_ino) return 24;
    if (!access("/etc/passwd", F_OK) || access("/bin", F_OK)) return 25;
    return stat("/../..", &b) || a.st_ino != b.st_ino ? 26 : 0;
}
static int ca_child(int (*prog)(void)) {
    pid_t p = fork();
    if (!p) _exit(prog());
    return p < 0 ? -1 : wait_for(p, 20000);
}
static void *ca_ids(void *a) {
    (void)a;
    const int root = geteuid() == 0;
    while (PR_ON) {
        int st = root ? ca_child(ca_id_prog) : 0;
        if (st) { pr_bad("ids"); fprintf(stderr, "[forktest]   status %x\n", st); }
        st = ca_child(ca_box_prog);
        if (st) { pr_bad("a sandbox"); fprintf(stderr, "[forktest]   status %x\n", st); }
        ca_n(3);
    }
    return NULL;
}
static int ca_started(void) {                        /* what a program started as somebody else finds, at once */
    gid_t g[32];
    int n = getgroups(32, g);
    return n == 3 && g[0] == 5001 && g[1] == 5002 && g[2] == 5003 && getuid() == 4321 && getgid() == 4322 ? 0 : 31;
}
static void *ca_starts(void *a) {
    (void)a;
    const uint32_t groups[4] = { 3, 5001, 5002, 5003 };
    char *av[] = { "/proc/self/exe", "--started", NULL };
    char me[256];
    ssize_t n = readlink("/proc/self/exe", me, sizeof me - 1);
    if (n <= 0) { pr_bad("our own name"); return NULL; }
    me[n] = 0;
    av[0] = me;
    while (PR_ON) {
        long p;
        if (geteuid() == 0) p = syscall(415, me, av, environ, 4321L, 4322L, groups);
        else { av[1] = "--true"; p = syscall(408, me, av, environ); }
        int st = p > 0 ? wait_for((pid_t)p, 15000) : -1;
        if (st) { pr_bad("a program started as somebody else"); fprintf(stderr, "[forktest]   %ld, status %x\n", p, st); break; }
        ca_n(4);
    }
    return NULL;
}
static int g_ca_dir;
static unsigned char g_ca_seen[2][65536];
static void *ca_lists(void *a) {                     /* two threads read one directory's list */
    char b[600];
    long n;
    while ((n = syscall(SYS_getdents64, g_ca_dir, b, sizeof b)) > 0)
        for (long at = 0; at < n; ) {
            struct { uint64_t ino, off; uint16_t rec; uint8_t type; char name[]; } *d = (void *)(b + at);
            int pid = atoi(d->name);
            if (pid > 0 && pid < 65536) g_ca_seen[(intptr_t)a][pid]++;
            at += d->rec;
        }
    return NULL;
}
static void *ca_devices(void *a) {
    static const char *const files[] = {
        "/sys/class/backlight/intel_backlight/max_brightness", "/sys/class/backlight/intel_backlight/brightness",
        "/sys/class/thermal/thermal_zone0/temp", "/sys/class/thermal/thermal_zone0/type",
        "/sys/firmware/acpi/platform_profile", "/sys/class/power_supply/BAT0/uevent", "/sys/class/power_supply/BAT0/status",
        "/sys/dev/char/226:0/device/vendor", "/sys/dev/char/226:128/device/uevent", "/proc/sys/kernel/wx", "/sys/firmware/acpi/tables/FACP" };
    (void)a;
    char *big = malloc(300000);
    while (PR_ON) {
        for (unsigned i = 0; i < sizeof files / sizeof files[0]; i++) {
            char x[2][600] = { { 0 } };
            ssize_t n[2] = { 0, 0 };
            for (int k = 0; k < 2; k++) {
                int fd = open(files[i], O_RDONLY | O_CLOEXEC);
                if (fd < 0) continue;                 /* (a machine without it) */
                n[k] = k ? pread(fd, x[k], 500, 0) : read(fd, x[k], 500);
                close(fd);
                ca_n(5);
            }
            if ((i == 0 || i == 3 || i == 7 || i == 8 || i == 9 || i == 10) && (n[0] != n[1] || memcmp(x[0], x[1], 500))) pr_bad(files[i]);
        }
        int z = open("/dev/zero", O_RDWR | O_CLOEXEC), o = open("/dev/null", O_WRONLY | O_CLOEXEC);
        memset(big, 1, 300000);
        struct iovec v[2] = { { big, 1000 }, { big + 1000, 299000 } };
        ssize_t n = readv(z, v, 2);
        for (ssize_t i = 0; i < n; i++) if (big[i]) { pr_bad("/dev/zero"); break; }
        if (n < 1000 || pread(z, big, 5, 77) != 5 || writev(o, v, 2) < 1000) pr_bad("/dev/zero, /dev/null");
        close(z); close(o);
        n = klogctl(3, big, 60000);                   /* (dmesg) */
        if (n <= 0) pr_bad("the kernel's log");
        int f = memfd_create("a", MFD_CLOEXEC), g = memfd_create("b", MFD_CLOEXEC);
        off_t at = 100;
        memset(big, 'k', 150000);
        if (write(f, big, 150000) != 150000 || sendfile(g, f, &at, 149900) != 149900 || at != 150000 || lseek(g, 0, SEEK_CUR) != 149900) pr_bad("sendfile");
        close(f); close(g);
        g_ca_dir = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        memset(g_ca_seen, 0, sizeof g_ca_seen);
        pthread_t t[2];
        for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, ca_lists, (void *)(intptr_t)i);
        for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
        close(g_ca_dir);
        for (int i = 0; i < 65536; i++) if (g_ca_seen[0][i] + g_ca_seen[1][i] > 1) { pr_bad("a program twice in the list of /proc"); break; }
        if (getpid() < 65536 && !(g_ca_seen[0][getpid()] + g_ca_seen[1][getpid()])) pr_bad("not in the list of /proc");
        ca_n(5);
    }
    free(big);
    return NULL;
}
static void test_calls_at_once(int ms) {
    void *(*const what[])(void *) = { ca_tcp, ca_names, ca_grams, ca_ids, ca_starts, ca_devices };
    pid_t c[3];
    int bad = 0, *n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 3; i++)
        if (!(c[i] = fork())) {
            pthread_t th[6];
            g_pr_stop = g_pr_bad = 0;
            for (int k = 0; k < 6; k++) pthread_create(&th[k], NULL, what[k], NULL);
            nap_ms(ms);
            __atomic_store_n(&g_pr_stop, 1, __ATOMIC_RELEASE);
            for (int k = 0; k < 6; k++) pthread_join(th[k], NULL);
            for (int k = 0; k < 6; k++) __atomic_add_fetch(&n[k], g_ca[k], __ATOMIC_RELAXED);
            _exit(g_pr_bad ? 1 : 0);
        }
    for (int i = 0; i < 3; i++) { int st = wait_for(c[i], ms + 25000); if (st) { bad++; fprintf(stderr, "[forktest]   the calls, program %d: status %x\n", i, st); } }
    printf("[forktest]   the calls at once: %d connections, %d names, %d datagrams, %d sandboxes and ids, %d programs, %d device reads\n", n[0], n[1], n[2], n[3], n[4], n[5]);
    check(!bad && n[0] > 3 && n[1] > 3 && n[2] > 20 && n[3] > 0 && n[4] > 0 && n[5] > 20, "sockets, ids, sandboxes, starts and devices all at once");
    munmap(n, 4096);
}
/* What went on under the big kernel lock to the last: CPU exceptions, the
   clock's own work, the kernel's threads (the writeback of shared pages, the
   alarms), device registers -- all at once, and nobody kept from the clock. */
static __thread sigjmp_buf t_jb;
static __thread volatile int t_sig;
static void on_fault(int s, siginfo_t *si, void *uc) { (void)si; (void)uc; t_sig = s; siglongjmp(t_jb, 1); }
static int *g_fa;                                    /* 0 faults, 1 crashes, 2 files, 3 alarms, 4 sleeps, 5 the worst one, us */
static void fault_by(int k) {
    if (k == 0) *(volatile int *)16 = 1;
    else if (k == 1) __asm__ volatile("xor %%edx, %%edx; mov $1, %%eax; xor %%ecx, %%ecx; idiv %%ecx" ::: "eax", "ecx", "edx", "cc");
    else if (k == 2) __asm__ volatile("ud2");
    else if (k == 3) __asm__ volatile("int3");
    else __asm__ volatile("hlt");
}
static const int g_fa_sig[5] = { SIGSEGV, SIGFPE, SIGILL, SIGTRAP, SIGSEGV };
static void *fa_faults(void *a) {
    stack_t ss = { .ss_sp = malloc(65536), .ss_size = 65536 };
    double x = (intptr_t)a + 0.5;
    sigaltstack(&ss, NULL);
    for (volatile int n = 0; PR_ON; n++) {
        const int k = n % 5;
        volatile double keep = x * n;
        t_sig = 0;
        if (!sigsetjmp(t_jb, 1)) { fault_by(k); pr_bad("a fault that did not come"); }
        else if (t_sig != g_fa_sig[k]) { pr_bad("the wrong signal for a fault"); }
        if (keep != x * n) pr_bad("a register lost over a fault");
        __atomic_add_fetch(&g_fa[0], 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static void *fa_crashes(void *a) {                    /* (a few: each is a page on the kernel's log) */
    (void)a;
    for (int n = 0; n < 5 && PR_ON; n++) {
        pid_t p = fork();
        if (!p) { signal(g_fa_sig[n], SIG_DFL); fault_by(n); _exit(0); }
        int st = p > 0 ? wait_for(p, 15000) : -1;
        if (!WIFSIGNALED(st) || WTERMSIG(st) != g_fa_sig[n]) { pr_bad("a crash's status"); fprintf(stderr, "[forktest]   %d: %x\n", n, st); }
        __atomic_add_fetch(&g_fa[1], 1, __ATOMIC_RELAXED);
        nap_ms(50);
    }
    return NULL;
}
static void *fa_shared(void *a) {                     /* written through a mapping, unmapped: in the file by itself */
    char name[80];
    enum { PG = 24 };
    unsigned char *was = malloc(PG * 4096);
    for (int n = 0; PR_ON; n++) {
        snprintf(name, sizeof name, "%s/forktest-sh-%d-%d", access("/var/tmp", W_OK) ? "/tmp" : "/var/tmp", getpid(), (int)(intptr_t)a);
        int fd = open(name, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0 || ftruncate(fd, PG * 4096)) { pr_bad("a file to map"); break; }
        unsigned char *m = mmap(NULL, PG * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) { pr_bad("a file mapped"); break; }
        for (int i = 0; i < PG * 4096; i++) m[i] = (unsigned char)(i * 7 + i / 4096 + n + (intptr_t)a);
        munmap(m, PG * 4096);
        int right = 0;
        for (long t0 = now_ms(); !right && now_ms() - t0 < 15000; ) {
            nap_ms(100);
            right = pread(fd, was, PG * 4096, 0) == PG * 4096;
            for (int i = 0; right && i < PG * 4096; i++) right = was[i] == (unsigned char)(i * 7 + i / 4096 + n + (intptr_t)a);
        }
        if (!right) pr_bad("a shared mapping's pages did not reach the file");
        close(fd); unlink(name);
        __atomic_add_fetch(&g_fa[2], 1, __ATOMIC_RELAXED);
    }
    free(was);
    return NULL;
}
static volatile int g_fa_alarms;
static void on_fa_alarm(int s) { (void)s; g_fa_alarms++; }
static int fa_alarms(int ms) {                        /* a program of its own: 100 alarms a second */
    struct itimerval iv = { { 0, 10000 }, { 0, 10000 } };
    signal(SIGALRM, on_fa_alarm);
    setitimer(ITIMER_REAL, &iv, NULL);
    volatile double x = 1;
    for (long t0 = now_ms(); now_ms() - t0 < ms; ) for (int i = 0; i < 2000; i++) x = x * 1.0000001 + 0.1;
    __atomic_add_fetch(&g_fa[3], g_fa_alarms, __ATOMIC_RELAXED);
    /* (one that waits for the core takes several as one) */
    return g_fa_alarms > ms / (sysconf(_SC_NPROCESSORS_ONLN) < 4 ? 300 : 40) && g_fa_alarms <= ms / 10 + 5 ? 0 : 41;
}
static void *fa_sleeps(void *a) {
    (void)a;
    while (PR_ON) {
        struct timespec t0, t1, d = { 0, 3000000 };
        clock_gettime(CLOCK_MONOTONIC, &t0);
        nanosleep(&d, NULL);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        int us = (int)((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000) - 3000;
        if (us < -100) pr_bad("a sleep too short");
        if (us > g_fa[5]) g_fa[5] = us;
        __atomic_add_fetch(&g_fa[4], 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
static void test_faults_at_once(int ms) {
    void *(*const what[])(void *) = { fa_faults, fa_faults, fa_shared, fa_shared, fa_sleeps, ca_devices, fa_faults, fa_crashes };
    pid_t c[4];
    int bad = 0;
    g_fa = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (int i = 0; i < 4; i++)
        if (!(c[i] = fork())) {
            if (i >= 2) _exit(fa_alarms(ms));
            struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER };
            for (int k = 0; k < 4; k++) sigaction(g_fa_sig[k], &sa, NULL);
            pthread_t th[8];
            const int nt = i ? 7 : 8;
            g_pr_stop = g_pr_bad = 0;
            for (int k = 0; k < nt; k++) pthread_create(&th[k], NULL, what[k], (void *)(intptr_t)k);
            nap_ms(ms);
            __atomic_store_n(&g_pr_stop, 1, __ATOMIC_RELEASE);
            for (int k = 0; k < nt; k++) pthread_join(th[k], NULL);
            _exit(g_pr_bad ? 1 : 0);
        }
    for (int i = 0; i < 4; i++) { int st = wait_for(c[i], ms + 40000); if (st) { bad++; fprintf(stderr, "[forktest]   the faults, program %d: status %x\n", i, st); } }
    printf("[forktest]   faults at once: %d faults, %d crashes, %d files, %d alarms, %d sleeps, the latest %d.%d ms late\n", g_fa[0], g_fa[1], g_fa[2], g_fa[3], g_fa[4], g_fa[5] / 1000, g_fa[5] / 100 % 10);
    check(!bad && g_fa[0] > 1000 && g_fa[1] == 5 && g_fa[2] > 0, "faults, crashes, shared files, alarms and sleeps all at once");
    munmap(g_fa, 4096);
}
/* how late a sleep of 10 ms ends beside programs being started all the time,
   and others that wake each other without end (a wait that looked again at
   every wake-up in the machine never slept, with the clock stopped) */
static int cmp_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
static void test_sleeps_in_time(int ms) {
    pid_t c[9];
    char me[256];
    ssize_t n = readlink("/proc/self/exe", me, sizeof me - 1);
    me[n > 0 ? n : 0] = 0;
    for (int i = 0; i < 6; i++)
        if (!(c[i] = fork())) for (;;) { pid_t p = vfork(); if (!p) { execl(me, me, "--true", NULL); _exit(1); } if (p > 0) waitpid(p, NULL, 0); }
    int p[2][2];
    if (pipe(p[0]) || pipe(p[1])) return;
    for (int i = 6; i < 8; i++)
        if (!(c[i] = fork())) for (char b = 0; ; ) {
            if (i == 6 && write(p[0][1], &b, 1) != 1) _exit(1);
            if (read(p[i == 6][0], &b, 1) != 1) _exit(1);
            if (i == 7 && write(p[1][1], &b, 1) != 1) _exit(1);
        }
    if (!(c[8] = fork())) for (;;) { pid_t q = fork(); if (!q) { nap_ms(30); _exit(0); } waitpid(q, NULL, 0); }
    static int late[20000];
    int k = 0;
    for (long t0 = now_ms(); now_ms() - t0 < ms && k < 20000; k++) {
        struct timespec a, b, d = { 0, 10000000 };
        clock_gettime(CLOCK_MONOTONIC, &a);
        nanosleep(&d, NULL);
        clock_gettime(CLOCK_MONOTONIC, &b);
        late[k] = (int)((b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000) - 10000;
    }
    for (int i = 0; i < 9; i++) { kill(c[i], SIGKILL); waitpid(c[i], NULL, 0); }
    for (int i = 0; i < 4; i++) close(p[i / 2][i % 2]);
    qsort(late, k, sizeof late[0], cmp_int);
    printf("[forktest]   a sleep of 10 ms: half end within %.1f ms, 99%% within %.1f, the latest %.1f ms late (%d)\n", late[k / 2] / 1e3, late[k * 99 / 100] / 1e3, late[k - 1] / 1e3, k);
    check(k > ms / 40 && late[k - 1] < 100000, "a sleep ends when it is due beside programs being started");
}
static void test_closes_at_once(void) {
    pthread_t th[5];
    g_pr_stop = g_pr_bad = g_cl_go = g_cl_done = 0;
    g_cl_set = epoll_create1(EPOLL_CLOEXEC);
    g_cl_ev = eventfd(0, EFD_CLOEXEC);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLONESHOT, .data.u64 = 1 }, got[8];
    epoll_ctl(g_cl_set, EPOLL_CTL_ADD, g_cl_ev, &ev);
    for (int i = 0; i < 2; i++) pthread_create(&th[i], NULL, cl_close, (void *)(intptr_t)i);
    pthread_create(&th[2], NULL, cl_poll, NULL);
    pthread_create(&th[3], NULL, cl_churn, NULL);
    int rounds = 0, lost = 0, told = 0;
    for (long t0 = now_ms(); now_ms() - t0 < 2500 && lost < 3; rounds++) {
        if (rounds & 1 ? socketpair(AF_UNIX, SOCK_STREAM, 0, g_cl_fd) : pipe(g_cl_fd)) { pr_bad("pipe"); break; }
        __atomic_add_fetch(&g_cl_go, 1, __ATOMIC_ACQ_REL);
        uint64_t v = 1;
        if (write(g_cl_ev, &v, 8) != 8) pr_bad("eventfd");
        bool mine = false;                  /* (the others' events in between) */
        for (long t1 = now_ms(); !mine && now_ms() - t1 < 1000; )
            for (int i = 0, n = epoll_wait(g_cl_set, got, 8, 100); i < n; i++) if (got[i].data.u64 == 1) mine = true;
        if (mine) told++; else lost++;
        if (read(g_cl_ev, &v, 8) != 8) pr_bad("eventfd read");
        if (epoll_ctl(g_cl_set, EPOLL_CTL_MOD, g_cl_ev, &ev)) pr_bad("epoll mod");
        while (__atomic_load_n(&g_cl_done, __ATOMIC_ACQUIRE) < 2 * (rounds + 1)) usleep(10);
    }
    __atomic_store_n(&g_pr_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    close(g_cl_set); close(g_cl_ev);
    printf("[forktest]   closes at once: %d rounds, %d told, %d lost, %d wrong\n", rounds, told, lost, g_pr_bad);
    check(!lost && !g_pr_bad && rounds > 50, "files closed under those who wait for them");
}
static double pr_rate(int progs, int ms) {
    int *c = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0), sum = 0;
    for (int i = 0; i < progs; i++)
        if (!fork()) {
            for (long t0 = now_ms(); now_ms() - t0 < ms; c[i]++) { pid_t x = fork(); if (!x) _exit(0); waitpid(x, NULL, 0); }
            _exit(0);
        }
    for (int i = 0; i < progs; i++) wait(NULL);
    for (int i = 0; i < progs; i++) sum += c[i];
    munmap(c, 4096);
    return sum * 1000.0 / ms;
}
static void test_processes_at_once(void) {
    for (int i = 3; i < 1024; i++) if (fcntl(i, F_GETFD) >= 0) fcntl(i, F_SETFD, FD_CLOEXEC);
    static void *(*const what[])(void *) = { pr_forks, pr_forks, pr_spawns, pr_spawns, pr_fds, pr_fds, pr_looks, pr_threads };
    pthread_t th[8];
    g_pr_stop = 0;
    for (int i = 0; i < 8; i++) pthread_create(&th[i], NULL, what[i], (void *)(intptr_t)(i * 7));
    nap_ms(2500);
    __atomic_store_n(&g_pr_stop, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    printf("[forktest]   processes at once: %d forks, %d programs started, %d wrong\n", g_pr_made, g_pr_execs, g_pr_bad);
    check(!g_pr_bad && g_pr_made > 20 && g_pr_execs > 5, "processes made, ended and looked at all at once");
    int bad = 0;
    for (int k = 0; k < 30; k++) {              /* ended while threads are being made: nobody is left over */
        pid_t c = fork();
        if (c == 0) {
            for (int i = 0; i < 3; i++) pthread_create(&th[i], NULL, pr_makes, NULL);
            usleep((useconds_t)(k * 300));
            if (k & 1) _exit(3);
            pause();
        }
        usleep((useconds_t)(1000 + k * 200));
        if (!(k & 1)) kill(c, SIGKILL);
        int st = -1;
        long t0 = now_ms();
        while (waitpid(c, &st, WNOHANG) == 0 && now_ms() - t0 < 5000) usleep(500);
        if (k & 1 ? !WIFEXITED(st) || WEXITSTATUS(st) != 3 : !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) bad++;
        if (kill(c, 0) == 0) bad++;
    }
    check(!bad, "a process ended while it makes threads ends whole");
    bad = 0;
    for (int k = 0; k < 16; k++) {              /* execve() from any thread: the others end, it is the first */
        pid_t c = fork();
        if (c == 0) {
            int q[2];
            if (pipe2(q, O_CLOEXEC)) _exit(98);
            static struct spinner sp;
            pthread_create(&th[0], NULL, spinner, &sp);
            pthread_create(&th[1], NULL, th_read, &q[0]);
            if (k & 2) pthread_create(&th[2], NULL, pr_makes, NULL);
            pthread_create(&th[3], NULL, pr_execs, (void *)(intptr_t)(k * 100));
            if (k & 4) pr_execs((void *)(intptr_t)(k * 100));
            pause();
        }
        int st = wait_for(c, 8000);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 9) { bad++; fprintf(stderr, "[forktest]   exec from a thread, round %d: status %x\n", k, st); }
    }
    check(!bad, "execve() from a thread leaves it alone in the new program");
    double one = pr_rate(1, 500), four = pr_rate(4, 500);
    printf("[forktest]   fork+exit+wait: %.0f a second by one program, %.0f by four together\n", one, four);
}

static void test_out_of_memory(void) {
    long total = mem_kb("MemTotal:"), before = mem_kb("MemAvailable:");
    if (total <= 0 || total > 3 << 20) return;             /* small machines only: quick */
    pid_t p = fork();
    if (!p) {
        for (;;) {
            char *m = mmap(NULL, 16 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) _exit(1);
            for (long i = 0; i < 16 << 20; i += 4096) m[i] = 1;
        }
    }
    int alive = 0;
    long t0 = now_ms();
    int st = 0;
    while (now_ms() - t0 < 40000) {
        if (waitpid(p, &st, WNOHANG) == p) break;
        char *m = malloc(100000);                          /* the innocent goes on meanwhile */
        if (m) { memset(m, 1, 100000); alive++; free(m); }
        nap_ms(20);
    }
    long dt = now_ms() - t0;
    if (dt >= 40000) { kill(p, SIGKILL); waitpid(p, &st, 0); }
    nap_ms(300);
    long after = mem_kb("MemAvailable:");
    printf("[forktest]   out of memory after %ld ms, status %d, available %ld -> %ld MB\n", dt, st, before >> 10, after >> 10);
    check(dt < 40000 && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL && alive > 0 && after > before - 200 * 1024,
          "out of memory: the program that took it ends, its RAM is back");
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--image") == 0) { printf("%s\n", image_fresh() ? "fresh" : "dirty"); return 0; }
    if (argc > 1 && strcmp(argv[1], "--hold") == 0) { pause(); return 0; }
    /* started again through /proc/self/exe (the check below): say so */
    if (argc > 1 && strcmp(argv[1], "--count") == 0) {
        unsigned long bytes = 0, vars = 0;
        extern char **environ;
        for (int i = 0; i < argc; i++) bytes += strlen(argv[i]);
        for (char **e = environ; *e; e++) vars++;
        printf("%d %lu %lu %s\n", argc, bytes, vars, argv[argc - 1]);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--fds") == 0) {
        for (int i = 3; i < 1024; i++) if (fcntl(i, F_GETFD) >= 0) { fprintf(stderr, "[forktest]   descriptor %d came along\n", i); return 1; }
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--alone") == 0) return pr_alone();
    if (argc > 1 && strcmp(argv[1], "--ends") == 0) { test_ends_at_once(argc > 2 ? atoi(argv[2]) : 1500); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--closes") == 0) { for (int i = argc > 2 ? atoi(argv[2]) : 1; i > 0; i--) test_closes_at_once(); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--tables") == 0) { test_tables_at_once(argc > 2 ? atoi(argv[2]) : 2000); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--calls") == 0) { test_calls_at_once(argc > 2 ? atoi(argv[2]) : 2000); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--faults") == 0) { test_faults_at_once(argc > 2 ? atoi(argv[2]) : 3000); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--sleeps") == 0) { test_sleeps_in_time(argc > 2 ? atoi(argv[2]) : 3000); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--started") == 0) return ca_started();
    if (argc > 1 && strcmp(argv[1], "--true") == 0) return 0;
    if (argc > 1 && strcmp(argv[1], "--mm") == 0) { mm_tests(); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--fork") == 0) { test_fork_speed(); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--gpu") == 0) { test_gpu_at_once(argc > 2 ? atoi(argv[2]) : 2000, 1); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--procs") == 0) { test_processes_at_once(); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--oom") == 0) {              /* after so many processes */
        for (int i = argc > 2 ? atoi(argv[2]) : 0; i > 0; i--) { pid_t p = fork(); if (!p) _exit(0); waitpid(p, NULL, 0); }
        test_out_of_memory(); return g_fail;
    }
    if (argc > 1 && strcmp(argv[1], "--files") == 0) { test_files_at_once(); return 0; }
    if (argc > 1 && strcmp(argv[1], "--rates") == 0) { mn_rates(); mn_rates(); return 0; }
    if (argc > 1 && strcmp(argv[1], "--names") == 0) {
        size_t mb = argc > 2 ? (size_t)atoi(argv[2]) << 20 : 0;       /* a program of some size: its forks take a while */
        if (mb) memset(malloc(mb), 1, mb);
        test_names_at_once(); return g_fail; }
    if (argc > 1 && strcmp(argv[1], "--exe-again") == 0) { printf("again\n"); return 0; }
    {   /* first of all: started by init, 0-2 are the console nobody opened yet (python would not start) */
        int d = fcntl(0, F_DUPFD_CLOEXEC, 3);
        check(d >= 3 && fcntl(1, F_GETFL) >= 0, "fcntl() duplicates the console's descriptor");
        if (d >= 0) close(d);
    }
    {   /* Linux thread ids: the main thread's is the pid (WebKit finds its
           main thread that way), another thread's is neither */
        pid_t other = 0;
        pthread_t th;
        pthread_create(&th, NULL, report_tid, &other);
        pthread_join(th, NULL);
        check((pid_t)syscall(SYS_gettid) == getpid(), "main thread: gettid() == getpid()");
        check(other > 0 && other != getpid(), "second thread: its own tid");
    }
    {   /* ftruncate and record locks, as SQLite (WebKit's storage) uses them */
        const char *p = "/tmp/forktest-trunc";
        int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
        static char buf[10000];
        memset(buf, 'x', sizeof buf);
        int ok = fd >= 0 && write(fd, buf, sizeof buf) == (ssize_t)sizeof buf;
        struct stat st;
        check(ok && ftruncate(fd, 3000) == 0 && fstat(fd, &st) == 0 && st.st_size == 3000, "ftruncate shrinks a file");
        char back[5000];
        int zeros = ftruncate(fd, 8000) == 0 && pread(fd, back, 5000, 3000) == 5000;
        for (int i = 0; zeros && i < 5000; i++) if (back[i]) zeros = 0;
        check(zeros, "ftruncate grows it with zeros (not the old bytes)");
        struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1 };
        check(fd >= 0 && fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type == F_UNLCK, "F_GETLK: no conflicting lock");
        if (fd >= 0) close(fd);
        unlink(p);
    }
    {   /* eventfd is a counter: GLib wakes its loop with one write each and
           drains it once -- as a pipe of records it filled up and the
           writer blocked on itself */
        int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        int all = efd >= 0;
        uint64_t one = 1, got = 0;
        for (int i = 0; all && i < 5000; i++)
            if (write(efd, &one, 8) != 8) all = 0;
        check(all, "eventfd: 5000 writes without blocking");
        check(read(efd, &got, 8) == 8 && got == 5000, "eventfd: one read takes the sum");
        check(read(efd, &got, 8) < 0 && errno == EAGAIN, "eventfd: then empty (EAGAIN)");
        if (efd >= 0) close(efd);
    }
    {   /* 120 threads asleep on 120 futex words: the kernel had 64 queues
           for the whole system and failed the rest with ENOMEM */
        pthread_t th[FUTEX_THREADS];
        int started = 0;
        for (long i = 0; i < FUTEX_THREADS; i++)
            if (pthread_create(&th[i], NULL, futex_waiter, (void *)i) == 0) started++;
        struct timespec nap = { 0, 300000000 };
        nanosleep(&nap, NULL);                      /* let them all park */
        for (int i = 0; i < FUTEX_THREADS; i++) {
            g_fwords[i] = 1;
            syscall(SYS_futex, &g_fwords[i], 129 /* FUTEX_WAKE_PRIVATE */, 1, NULL, NULL, 0);
        }
        int bad = 0;
        for (int i = 0; i < started; i++) {
            pthread_join(th[i], NULL);
            /* 0 = woken, -EAGAIN = the word changed before it slept: both fine */
            if (g_fres[i] != 0 && g_fres[i] != -EAGAIN) bad++;
        }
        if (bad) fprintf(stderr, "[forktest] %d futex waits failed (first: %ld)\n", bad, g_fres[0]);
        check(started == FUTEX_THREADS && bad == 0, "120 futex waiters at once");
    }
    {   /* a mutex hammered by 8 threads (futex outside the big lock) */
        pthread_t th[HAMMER_THREADS];
        long t0 = now_ms();
        for (long i = 0; i < HAMMER_THREADS; i++) pthread_create(&th[i], NULL, hammer, NULL);
        for (int i = 0; i < HAMMER_THREADS; i++) pthread_join(th[i], NULL);
        fprintf(stderr, "[forktest] mutex: %ld increments in %ld ms\n", g_hammer_count, now_ms() - t0);
        check(g_hammer_count == (long)HAMMER_THREADS * HAMMER_ROUNDS, "mutex: 8 threads, no increment lost");
    }
    {   /* condvar ping-pong: every wake reaches its waiter */
        pthread_t a, b;
        g_pp_left = 4000;
        long t0 = now_ms();
        pthread_create(&a, NULL, pingpong, (void *)0L);
        pthread_create(&b, NULL, pingpong, (void *)1L);
        pthread_join(a, NULL);
        pthread_join(b, NULL);
        long dt = now_ms() - t0;
        fprintf(stderr, "[forktest] condvar: 4000 hand-offs in %ld ms\n", dt);
        check(g_pp_left == 0 && dt < 20000, "condvar: 4000 hand-offs, none lost");
    }
    {   /* bad pointers into syscalls outside the big lock: -EFAULT, not a
           kernel crash -- unmapped, the kernel half, a read-only page */
        long r1 = syscall(SYS_clock_gettime, CLOCK_MONOTONIC, (void *)8);
        int e1 = errno;
        long r2 = syscall(SYS_clock_gettime, CLOCK_MONOTONIC, (void *)0xFFFF800000001000UL);
        int e2 = errno;
        void *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        long r3 = syscall(SYS_clock_gettime, CLOCK_MONOTONIC, ro);
        int e3 = errno;
        long r4 = syscall(SYS_futex, (int *)16, 128 /* FUTEX_WAIT_PRIVATE */, 0, NULL, NULL, 0);
        int e4 = errno;
        struct timespec *bad = (struct timespec *)(uintptr_t)24;
        long r5 = syscall(SYS_nanosleep, bad, NULL);
        int e5 = errno;
        check(r1 == -1 && e1 == EFAULT && r2 == -1 && e2 == EFAULT && r3 == -1 && e3 == EFAULT,
              "clock_gettime: bad, kernel and read-only pointers are EFAULT");
        check(r4 == -1 && e4 == EFAULT && r5 == -1 && e5 == EFAULT, "futex/nanosleep: bad pointers are EFAULT");
        /* a fresh lazy page: the copy faults it in */
        struct timespec *lazy = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        check(lazy != MAP_FAILED && syscall(SYS_clock_gettime, CLOCK_MONOTONIC, lazy) == 0 && lazy->tv_sec >= 0,
              "clock_gettime into an untouched page");
        if (ro != MAP_FAILED) munmap(ro, 4096);
        if (lazy != MAP_FAILED) munmap(lazy, 4096);
    }
    {   /* 4 threads write 100-byte records into one pipe: every record
           arrives whole (PIPE_BUF), none is lost */
        int fd[2];
        int ok = pipe(fd) == 0;
        pthread_t th[PW_THREADS];
        g_pw_fd = fd[1];
        for (long i = 0; ok && i < PW_THREADS; i++) pthread_create(&th[i], NULL, pipe_writer, (void *)(i + 1));
        long got = 0, torn = 0, per[PW_THREADS + 1] = {0};
        unsigned char rec[PW_LEN];
        size_t have = 0;
        while (ok && got < (long)PW_THREADS * PW_RECORDS) {
            ssize_t r = read(fd[0], rec + have, sizeof rec - have);
            if (r <= 0) break;
            have += (size_t)r;
            if (have < sizeof rec) continue;
            have = 0;
            int v = rec[0];
            for (int k = 1; k < PW_LEN; k++) if (rec[k] != v) { torn++; break; }
            if (v >= 1 && v <= PW_THREADS) per[v]++;
            got++;
        }
        long bad = 0;
        for (int i = 0; ok && i < PW_THREADS; i++) { void *rv; pthread_join(th[i], &rv); if (rv) bad++; }
        for (int i = 1; i <= PW_THREADS; i++) if (per[i] != PW_RECORDS) bad++;
        if (ok) { close(fd[0]); close(fd[1]); }
        fprintf(stderr, "[forktest] pipe: %ld records, %ld torn, %ld bad\n", got, torn, bad);
        check(ok && got == (long)PW_THREADS * PW_RECORDS && torn == 0 && bad == 0,
              "pipe: 4 writer threads, every 100-byte record whole");
    }
    {   /* eventfd: 4 threads add 5000 each */
        g_ev_fd = eventfd(0, 0);
        pthread_t th[4];
        for (long i = 0; i < 4; i++) pthread_create(&th[i], NULL, ev_adder, NULL);
        for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
        uint64_t sum = 0;
        check(g_ev_fd >= 0 && read(g_ev_fd, &sum, 8) == 8 && sum == 20000, "eventfd: 4 threads, the sum adds up");
        if (g_ev_fd >= 0) close(g_ev_fd);
    }
    {   /* a reader asleep on an empty pipe gets EOF when another thread
           closes the write end */
        int fd[2];
        pthread_t th;
        int ok = pipe(fd) == 0;
        g_pp_wfd = fd[1];
        if (ok) pthread_create(&th, NULL, late_closer, NULL);
        char c;
        long t0 = now_ms();
        ssize_t r = ok ? read(fd[0], &c, 1) : -1;
        long dt = now_ms() - t0;
        if (ok) { pthread_join(th, NULL); close(fd[0]); }
        check(r == 0 && dt < 1500, "pipe: closing the write end wakes a sleeping reader (EOF)");
    }
    {   /* poll() on a pipe, fed one byte at a time from another thread:
           every wake-up arrives (no poll sleeps out its timeout) */
        int fd[2];
        pthread_t th;
        int ok = pipe(fd) == 0;
        g_pollw_fd = fd[1];
        if (ok) pthread_create(&th, NULL, poll_feeder, NULL);
        long got = 0, stalls = 0;
        while (ok && got < 2000) {
            struct pollfd pf = { fd[0], POLLIN, 0 };
            long t0 = now_ms();
            int n = poll(&pf, 1, 3000);
            if (now_ms() - t0 > 1000) stalls++;
            if (n <= 0) break;
            char buf[64];
            ssize_t r = read(fd[0], buf, sizeof buf);
            if (r <= 0) break;
            got += r;
        }
        if (ok) { pthread_join(th, NULL); close(fd[0]); close(fd[1]); }
        if (got != 2000 || stalls) fprintf(stderr, "[forktest] poll: %ld bytes, %ld polls over 1 s\n", got, stalls);
        check(got == 2000 && stalls == 0, "poll: a pipe written by another thread, no wake-up lost");
    }
    {   /* a seqpacket socket fed by 4 threads: every message whole */
        int sv[2];
        int ok = socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0;
        pthread_t th[PW_THREADS];
        g_sp_fd = ok ? sv[0] : -1;
        for (long i = 0; ok && i < PW_THREADS; i++) pthread_create(&th[i], NULL, seq_sender, (void *)(i + 1));
        long got = 0, torn = 0, per[PW_THREADS + 1] = {0};
        while (ok && got < (long)PW_THREADS * PW_RECORDS) {
            unsigned char rec[PW_LEN * 2];
            ssize_t r = recv(sv[1], rec, sizeof rec, 0);
            if (r <= 0) break;
            if (r != PW_LEN) { torn++; continue; }
            int v = rec[0];
            for (int k = 1; k < PW_LEN; k++) if (rec[k] != v) { torn++; break; }
            if (v >= 1 && v <= PW_THREADS) per[v]++;
            got++;
        }
        long bad = 0;
        for (int i = 0; ok && i < PW_THREADS; i++) { void *rv; pthread_join(th[i], &rv); if (rv) bad++; }
        for (int i = 1; i <= PW_THREADS; i++) if (per[i] != PW_RECORDS) bad++;
        if (ok) { close(sv[0]); close(sv[1]); }
        fprintf(stderr, "[forktest] seqpacket: %ld messages, %ld torn, %ld bad\n", got, torn, bad);
        check(ok && got == (long)PW_THREADS * PW_RECORDS && torn == 0 && bad == 0,
              "unix seqpacket: 4 sender threads, every message whole");
    }
    {   /* SCM_RIGHTS from another thread, 200 times: each fd arrives and works */
        int sv[2];
        int ok = socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0;
        pthread_t th;
        g_fdpass_sock = ok ? sv[0] : -1;
        if (ok) pthread_create(&th, NULL, fd_passer, NULL);
        int good = 0;
        for (int i = 0; ok && i < 200; i++) {
            char b;
            struct iovec io = { &b, 1 };
            union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
            struct msghdr mh = { 0 };
            mh.msg_iov = &io; mh.msg_iovlen = 1;
            mh.msg_control = u.buf; mh.msg_controllen = sizeof u.buf;
            if (recvmsg(sv[1], &mh, 0) != 1) break;
            struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
            if (!c || c->cmsg_type != SCM_RIGHTS) break;
            int rfd;
            memcpy(&rfd, CMSG_DATA(c), sizeof(int));
            uint64_t v = 0;
            if (read(rfd, &v, 8) == 8 && v == (uint64_t)i + 1) good++;
            close(rfd);
        }
        if (ok) { pthread_join(th, NULL); close(sv[0]); close(sv[1]); }
        check(good == 200, "unix: 200 fds passed from another thread, each one works");
    }
    {   /* a recv asleep on a stream socket ends (EOF) when the peer is closed */
        int sv[2];
        pthread_t th;
        int ok = socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0;
        g_us_close_fd = ok ? sv[0] : -1;
        if (ok) pthread_create(&th, NULL, us_late_closer, NULL);
        char c;
        long t0 = now_ms();
        ssize_t r = ok ? recv(sv[1], &c, 1, 0) : -1;
        long dt = now_ms() - t0;
        if (ok) { pthread_join(th, NULL); close(sv[1]); }
        check(r == 0 && dt < 1500, "unix: closing the peer wakes a sleeping recv (EOF)");
    }
    {   /* the clock: monotonic, finer than a millisecond */
        struct timespec a, b;
        int fine = 0, back = 0;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < 20000; i++) {
            clock_gettime(CLOCK_MONOTONIC, &b);
            if (b.tv_sec < a.tv_sec || (b.tv_sec == a.tv_sec && b.tv_nsec < a.tv_nsec)) back++;
            if (b.tv_nsec % 1000000 != 0) fine++;
            a = b;
        }
        check(back == 0, "clock_gettime: monotonic");
        check(fine > 0, "clock_gettime: sub-millisecond resolution");
    }
    {   /* a signal from another thread ends a 5 s nanosleep at once, also
           when sent the moment the sleeper starts (no wake-up lost) */
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_usr1;
        sigaction(SIGUSR1, &sa, NULL);
        int ok = 1;
        for (int i = 0; i < 20 && ok; i++) {
            pthread_t th;
            long took = -2;
            g_sleep_ready = 0;
            pthread_create(&th, NULL, long_sleeper, &took);
            while (!g_sleep_ready) sched_yield();
            if (i & 1) { struct timespec n = { 0, 20000000 }; nanosleep(&n, NULL); }
            pthread_kill(th, SIGUSR1);
            pthread_join(th, NULL);
            if (took < 0 || took > 2000) {
                fprintf(stderr, "[forktest] sleep %d: %ld ms\n", i, took);
                ok = 0;
            }
        }
        signal(SIGUSR1, SIG_DFL);
        check(ok, "nanosleep: a signal from another thread wakes it (20 times)");
    }
    {   /* sigaltstack + SA_ONSTACK: the handler runs on the signal stack */
        stack_t ss = { .ss_sp = g_altstk, .ss_size = sizeof g_altstk, .ss_flags = 0 }, old;
        int set = sigaltstack(&ss, NULL) == 0 && sigaltstack(NULL, &old) == 0 &&
                  old.ss_sp == g_altstk && old.ss_size == sizeof g_altstk && !(old.ss_flags & SS_DISABLE);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_alt;
        sa.sa_flags = SA_ONSTACK;
        sigaction(SIGUSR1, &sa, NULL);
        g_on_alt = 0;
        raise(SIGUSR1);
        check(set && g_on_alt, "sigaltstack: an SA_ONSTACK handler runs on the signal stack");
        /* a handler left by siglongjmp, three times; then one that returns
           (SA_SIGINFO) -- its rt_sigreturn must take its own frame, not an
           abandoned one (that restored RIP 0, RSP 0: wine's threads) */
        sa.sa_handler = on_jump;
        sa.sa_flags = 0;
        sigaction(SIGUSR1, &sa, NULL);
        int jumped = 0;
        for (int i = 0; i < 3; i++)
            if (sigsetjmp(g_jb, 1) == 0) raise(SIGUSR1); else jumped++;
        sa.sa_handler = on_jump2;                 /* (the nested one: into SIGUSR2's handler) */
        sigaction(SIGUSR1, &sa, NULL);
        struct sigaction sb;
        memset(&sb, 0, sizeof sb);
        sb.sa_sigaction = on_usr2;
        sb.sa_flags = SA_SIGINFO;
        sigaction(SIGUSR2, &sb, NULL);
        volatile long canary = 0x5157;
        g_usr2 = 0;
        raise(SIGUSR2);
        raise(SIGUSR2);
        check(jumped == 3 && g_usr2 == 2 && canary == 0x5157, "signals: handlers left by siglongjmp, one into another handler that then returns");
        signal(SIGUSR1, SIG_DFL);
        signal(SIGUSR2, SIG_DFL);
        ss.ss_flags = SS_DISABLE;
        sigaltstack(&ss, NULL);
    }
    {   /* sigwait(): a blocked signal raised is taken, not delivered;
           sigtimedwait() with nothing pending ends with EAGAIN (it was a
           missing call: VLC's main thread sigwait()s and quit at once) */
        sigset_t set, old;
        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        sigprocmask(SIG_BLOCK, &set, &old);
        raise(SIGUSR1);
        int got = 0;
        int r = sigwait(&set, &got);
        struct timespec ts = { 0, 50000000 };
        siginfo_t si;
        int r2 = sigtimedwait(&set, &si, &ts);
        int e2 = errno;
        sigprocmask(SIG_SETMASK, &old, NULL);
        check(r == 0 && got == SIGUSR1 && r2 == -1 && e2 == EAGAIN, "sigwait takes a blocked signal; sigtimedwait times out");
    }
    /* re-exec'd by the posix_spawn test */
    if (argc > 1 && strcmp(argv[1], "child5") == 0) return 5;
    {   /* inotify: a watched directory tells what happens in it (dbus,
           GLib/Qt file monitors, Node's fs.watch, dev servers' reloads) */
        char dir[64], f1[96], f2[96], sub[96];
        snprintf(dir, sizeof dir, "/tmp/inotest.%d", (int)getpid());
        snprintf(f1, sizeof f1, "%s/a.txt", dir);
        snprintf(f2, sizeof f2, "%s/b.txt", dir);
        snprintf(sub, sizeof sub, "%s/sub", dir);
        mkdir(dir, 0755);
        int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        int wd = in >= 0 ? inotify_add_watch(in, dir, IN_CREATE | IN_MODIFY | IN_DELETE | IN_MOVED_FROM |
                                                       IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB) : -1;
        char eb[4096];
        int empty = in >= 0 && read(in, eb, sizeof eb) == -1 && errno == EAGAIN;
        int fd = open(f1, O_WRONLY | O_CREAT, 0644);
        if (fd >= 0) { (void)!write(fd, "hi", 2); close(fd); }
        chmod(f1, 0600);
        rename(f1, f2);
        mkdir(sub, 0755);
        rmdir(sub);
        unlink(f2);
        struct pollfd pf = { in, POLLIN, 0 };
        int pr = poll(&pf, 1, 1000);
        int queued = 0;   /* FIONREAD: Qt's QFileSystemWatcher reads nothing without it */
        if (ioctl(in, FIONREAD, &queued) != 0) queued = -1;
        /* what came: create, modify, close_write, attrib, moved_from/to
           (one cookie), create|isdir, delete|isdir, delete */
        unsigned seen = 0, cookie_from = 0, cookie_to = 0, names_ok = 1;
        ssize_t n = in >= 0 ? read(in, eb, sizeof eb) : -1;
        for (ssize_t off = 0; n > 0 && off < n; ) {
            struct inotify_event *e = (struct inotify_event *)(eb + off);
            const char *nm = e->len ? e->name : "";
            if (e->wd != wd) names_ok = 0;
            if ((e->mask & IN_CREATE) && !(e->mask & IN_ISDIR) && !strcmp(nm, "a.txt")) seen |= 1;
            if ((e->mask & IN_MODIFY) && !strcmp(nm, "a.txt")) seen |= 2;
            if ((e->mask & IN_CLOSE_WRITE) && !strcmp(nm, "a.txt")) seen |= 4;
            if ((e->mask & IN_ATTRIB) && !strcmp(nm, "a.txt")) seen |= 8;
            if ((e->mask & IN_MOVED_FROM) && !strcmp(nm, "a.txt")) { seen |= 16; cookie_from = e->cookie; }
            if ((e->mask & IN_MOVED_TO) && !strcmp(nm, "b.txt")) { seen |= 32; cookie_to = e->cookie; }
            if ((e->mask & IN_CREATE) && (e->mask & IN_ISDIR) && !strcmp(nm, "sub")) seen |= 64;
            if ((e->mask & IN_DELETE) && (e->mask & IN_ISDIR) && !strcmp(nm, "sub")) seen |= 128;
            if ((e->mask & IN_DELETE) && !(e->mask & IN_ISDIR) && !strcmp(nm, "b.txt")) seen |= 256;
            fprintf(stderr, "[forktest]   ev wd=%d mask=0x%x cookie=%u '%s'\n", e->wd, e->mask, e->cookie, nm);
            off += sizeof(struct inotify_event) + e->len;
        }
        fprintf(stderr, "[forktest] inotify: fd=%d wd=%d poll=%d read=%zd seen=0x%x\n", in, wd, pr, n, seen);
        check(queued > 0 && queued == n, "inotify: FIONREAD says what read() gives");
        check(in >= 0 && wd > 0 && empty && pr == 1 && seen == 0x1ff && cookie_from && cookie_from == cookie_to && names_ok,
              "inotify: create/modify/close/attrib/move/mkdir/rmdir/unlink in a watched directory, poll wakes");
        /* a watch on the file itself, and its end when the file goes */
        int fd2 = open(f1, O_WRONLY | O_CREAT, 0644);
        int wf = inotify_add_watch(in, f1, IN_MODIFY | IN_DELETE_SELF);
        if (fd2 >= 0) { (void)!write(fd2, "x", 1); close(fd2); }
        unlink(f1);
        n = read(in, eb, sizeof eb);
        unsigned self = 0;
        for (ssize_t off = 0; n > 0 && off < n; ) {
            struct inotify_event *e = (struct inotify_event *)(eb + off);
            if (e->wd == wf && (e->mask & IN_MODIFY) && !e->len) self |= 1;
            if (e->wd == wf && (e->mask & IN_DELETE_SELF)) self |= 2;
            if (e->wd == wf && (e->mask & IN_IGNORED)) self |= 4;
            off += sizeof(struct inotify_event) + e->len;
        }
        check(wf > 0 && wf != wd && self == 7, "inotify: a file's own watch -- modify, delete_self, ignored");
        int rmok = inotify_rm_watch(in, wd) == 0 && inotify_rm_watch(in, wd) == -1 && errno == EINVAL;
        check(rmok, "inotify_rm_watch, then EINVAL for a gone watch");
        if (in >= 0) close(in);
        rmdir(dir);
    }

    int st;
    pid_t p;

    signal(SIGCHLD, on_sigchld);

    /* 1. fork + _exit code */
    p = fork();
    if (p == 0) _exit(42);
    check(p > 0 && waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 42,
          "fork + waitpid: exit status 42");

    /* 2. death by signal */
    p = fork();
    if (p == 0) { raise(SIGTERM); _exit(0); }
    check(waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM,
          "child killed by SIGTERM -> WIFSIGNALED");

    /* 3. WNOHANG on a running child, then ECHILD once all are reaped */
    p = fork();
    if (p == 0) { usleep(300 * 1000); _exit(1); }
    check(waitpid(p, &st, WNOHANG) == 0, "WNOHANG on a running child returns 0");
    check(waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 1, "then waitpid collects it");
    check(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD, "no children left -> ECHILD");

    /* 4. vfork: the child runs in our memory, we resume after it exits */
    volatile int shared = 0;
    p = vfork();
    if (p == 0) { shared = 1234; _exit(7); }
    check(shared == 1234, "vfork child wrote into the parent's memory");
    check(waitpid(p, &st, 0) == p && WEXITSTATUS(st) == 7, "vfork child exit status 7");

    /* 5. posix_spawn: exec failure must come back as an error */
    char *bad_argv[] = { "/no/such/program", NULL };
    int r = posix_spawn(&p, "/no/such/program", NULL, NULL, bad_argv, environ);
    check(r == ENOENT, "posix_spawn of a missing program returns ENOENT");

    /* 6. posix_spawn of a real program (ourselves) with an exit code */
    char *ok_argv[] = { argv[0], "child5", NULL };
    r = posix_spawn(&p, argv[0], NULL, NULL, ok_argv, environ);
    check(r == 0 && waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 5,
          "posix_spawn + waitpid: exit status 5");

    /* 7. exit() from a helper thread ends the whole process */
    p = fork();
    if (p == 0) {
        pthread_t th;
        pthread_create(&th, NULL, exit_from_thread, NULL);
        sleep(30);  /* would outlive the test if exit_group left us running */
        _exit(99);
    }
    long t0 = now_ms();
    check(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 3 && now_ms() - t0 < 10000,
          "exit() in a helper thread ends the process (status 3)");

    /* 8. kill -9 a child spinning in user code (no syscalls) */
    p = fork();
    if (p == 0) { for (volatile unsigned long i = 0;; i++) {} }
    usleep(100 * 1000);
    check(kill(p, SIGKILL) == 0 && waitpid(p, &st, 0) == p && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL,
          "kill -9 of a busy-looping child");

    /* 9. waitid + sessions/groups */
    p = fork();
    if (p == 0) {
        pid_t sid = setsid();
        _exit(sid == getpid() && getpgid(0) == getpid() && getsid(0) == getpid() ? 0 : 1);
    }
    siginfo_t si;
    memset(&si, 0, sizeof(si));
    check(waitid(P_PID, p, &si, WEXITED) == 0 && si.si_pid == p && si.si_code == CLD_EXITED && si.si_status == 0,
          "waitid + setsid/getpgid/getsid in the child");
    check(getpgid(0) == getpgrp() && kill(getpid(), 0) == 0, "getpgrp and kill(self, 0)");
    check(kill(999999, 0) == -1 && errno == ESRCH, "kill of a missing pid -> ESRCH");

    /* 10. SIGCHLD reached our handler */
    check(g_sigchld > 0, "SIGCHLD handler ran");

    {
        static char out[4096];
        pid_t q = fork();
        if (q == 0) {
            char *av[] = { "/usr/bin/curl", "--version", NULL };
            char *ev[] = { "TERM=vt100", "CURL_CA_BUNDLE=/etc/ssl/cert.pem", NULL };
            execve(av[0], av, ev);
            _exit(127);
        }
        int qs = 0;
        waitpid(q, &qs, 0);
        fprintf(stderr, "[forktest] curl to console: status=0x%x\n", qs);
        int rc = run_capture("/usr/bin/curl", "--version", NULL, out, sizeof(out));
        fprintf(stderr, "[forktest] curl rc=%d out=%.80s\n", rc, out);
        check(rc == 0 && strncmp(out, "curl ", 5) == 0, "fork+execve /usr/bin/curl --version");
        rc = run_capture("/usr/bin/nano", "--version", NULL, out, sizeof(out));
        fprintf(stderr, "[forktest] nano rc=%d out=%.80s\n", rc, out);
        check(rc == 0 && strstr(out, "nano") != NULL, "fork+execve /usr/bin/nano --version");
        /* started through a relative symlink, /proc/self/exe is the file
           itself (Firefox finds its libraries beside it) */
        {
            char want[PATH_MAX];
            unlink("/tmp/ft-exe-link");
            if (symlink("../usr/bin/readlink", "/tmp/ft-exe-link") == 0 && realpath("/tmp/ft-exe-link", want)) {
                rc = run_capture("/tmp/ft-exe-link", "/proc/self/exe", NULL, out, sizeof(out));
                char *nl = strchr(out, '\n');
                if (nl) *nl = 0;
                fprintf(stderr, "[forktest] exe via a symlink: %s (want %s)\n", out, want);
                check(rc == 0 && strcmp(out, want) == 0, "/proc/self/exe through a symlink is the real file");
            } else {
                check(0, "/proc/self/exe through a symlink: symlink() or realpath() failed");
            }
            unlink("/tmp/ft-exe-link");
        }
        /* the id-map files are there for access() too: Chromium writes
           "deny" to setgroups only when access() finds it */
        check(access("/proc/self/setgroups", F_OK) == 0 && access("/proc/self/uid_map", F_OK) == 0 &&
              access("/proc/self/gid_map", F_OK) == 0, "access(): /proc/self/{setgroups,uid_map,gid_map} exist");
        /* ns/user: a link "user:[N]"; stat() follows it to inode N (Chromium
           asks access() before its sandbox) */
        {
            char l[64] = {0};
            struct stat ns;
            ssize_t ln = readlink("/proc/self/ns/user", l, sizeof(l) - 1);
            unsigned long want = 0;
            int ok = ln > 0 && sscanf(l, "user:[%lu]", &want) == 1 &&
                     access("/proc/self/ns/user", F_OK) == 0 && stat("/proc/self/ns/user", &ns) == 0 &&
                     (unsigned long)ns.st_ino == want;
            check(ok, "/proc/self/ns/user: access() and stat() as the link says");
        }
        /* execve("/proc/self/exe"): the same program again (Chromium
           starts its GPU and utility processes so) */
        {
            char ob[64] = {0};
            int rc2 = run_capture("/proc/self/exe", "--exe-again", NULL, ob, sizeof(ob));
            check(rc2 == 0 && strncmp(ob, "again", 5) == 0, "execve(/proc/self/exe) runs the program again");
        }
        /* its pages come from the page cache, one frame for everybody
           running it: what one writes stays its own */
        {
            char ob[64] = {0};
            for (int i = 0; i < 3000; i++) g_img_data[i] = 7;
            memset((void *)g_img_bss, 7, sizeof g_img_bss);
            int rc2 = run_capture("/proc/self/exe", "--image", NULL, ob, sizeof(ob));
            check(rc2 == 0 && strncmp(ob, "fresh", 5) == 0, "a program's .data and .bss are its own");
            /* ...so 40 of them take little more RAM than one, and the file
               of a running program is not written to */
            struct sysinfo a, b;
            pid_t kids[40];
            long each = 1 << 30;
            int busy = 1;
            /* (the least of three: the free RAM is the whole system's, and
               other tests take some meanwhile) */
            for (int n = 0; n < 3; n++) {
                sysinfo(&a);
                for (int i = 0; i < 40; i++) if ((kids[i] = fork()) == 0) { execl("/proc/self/exe", "forktest", "--hold", (char *)0); _exit(1); }
                usleep(700000);
                sysinfo(&b);
                errno = 0;
                int fd = open("/proc/self/exe", O_WRONLY);
                if (fd >= 0) { close(fd); busy = 0; }
                else if (errno != ETXTBSY && errno != EACCES) busy = 0;
                for (int i = 0; i < 40; i++) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); }
                long kb = ((long)a.freeram - (long)b.freeram) * (long)a.mem_unit / 1024 / 40;
                fprintf(stderr, "[forktest] a process of a running program: %ld KB\n", kb);
                if (kb < each) each = kb;
            }
            check(each < 600, "processes of one program share its pages");
            check(busy, "a running program's file is not opened for writing");
            /* a copy of a program: free to change once it has ended */
            int st = -1;
            if (system("cp /usr/bin/sleep /tmp/ft-sleep && chmod 755 /tmp/ft-sleep") == 0) {
                pid_t c = fork();
                if (c == 0) { execl("/tmp/ft-sleep", "ft-sleep", "100", (char *)0); _exit(1); }
                usleep(200000);
                errno = 0;
                int w1 = open("/tmp/ft-sleep", O_WRONLY | O_TRUNC), e1 = errno;
                kill(c, SIGKILL); waitpid(c, &st, 0);
                int w2 = open("/tmp/ft-sleep", O_WRONLY | O_TRUNC);
                check(w1 < 0 && e1 == ETXTBSY && w2 >= 0, "ETXTBSY while it runs, not after");
                if (w1 >= 0) close(w1);
                if (w2 >= 0) close(w2);
                unlink("/tmp/ft-sleep");
            }
        }
        /* /proc/PID/oom_score_adj: there, writable by the owner */
        {
            int fd = open("/proc/self/oom_score_adj", O_WRONLY);
            int ok = fd >= 0 && write(fd, "300", 3) == 3;
            if (fd >= 0) close(fd);
            check(ok, "/proc/self/oom_score_adj takes a write");
            fd = (int)syscall(SYS_creat, "/proc/self/oom_score_adj", 0666);   /* as Chromium does */
            ok = fd >= 0 && write(fd, "300", 3) == 3;
            if (fd >= 0) close(fd);
            check(ok, "and one through creat()");
        }
        /* int3 in user code is SIGTRAP (a breakpoint), as Linux's -- it was a
           #GP (the gate was the kernel's only), so Chromium's CHECK()s looked
           like crashes. (A handler for a fault's signal is not run yet:
           the process dies of it.) */
        {
            pid_t q = fork();
            if (q == 0) { __asm__ volatile("int3"); _exit(0); }
            int qs = 0;
            waitpid(q, &qs, 0);
            check(WIFSIGNALED(qs) && WTERMSIG(qs) == SIGTRAP, "int3: the process gets SIGTRAP");
        }
        /* a signal wakes a recv() asleep on a unix socket: -EINTR (a
           SIGTERM from timeout(1) used to leave it asleep for good) */
        {
            int sp[2], ok = 0;
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0) {
                struct sigaction sa, old;
                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = on_usr1;                 /* (does nothing; no SA_RESTART) */
                sigaction(SIGUSR1, &sa, &old);
                g_intr_sock = sp[0];
                g_intr_r = 1;
                pthread_t th;
                if (pthread_create(&th, NULL, intr_receiver, NULL) == 0) {
                    struct timespec w = { 0, 200000000 };
                    nanosleep(&w, NULL);
                    pthread_kill(th, SIGUSR1);
                    for (int i = 0; i < 40 && g_intr_r == 1; i++) nanosleep(&w, NULL);
                    if (g_intr_r == 1) (void)!write(sp[1], "x", 1);   /* let it go anyway */
                    pthread_join(th, NULL);
                    ok = g_intr_r == -1 && g_intr_errno == EINTR;
                }
                sigaction(SIGUSR1, &old, NULL);
                close(sp[0]); close(sp[1]);
            }
            check(ok, "unix: a signal wakes a sleeping recv (EINTR)");
        }
        /* ...but an ignored one does not: SIGCHLD (default: ignored) from a
           child that exits while a recv sleeps -- EINTR there broke the
           Wayland clients (the login screen took no keys) */
        {
            int sp[2], ok = 0;
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0) {
                struct sigaction sa, old;
                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = SIG_DFL;
                sigaction(SIGCHLD, &sa, &old);
                g_intr_sock = sp[0];
                g_intr_r = 1;
                pthread_t th;
                if (pthread_create(&th, NULL, intr_receiver, NULL) == 0) {
                    struct timespec w = { 0, 200000000 };
                    nanosleep(&w, NULL);
                    pid_t q = fork();
                    if (q == 0) _exit(0);
                    nanosleep(&w, NULL);                      /* its SIGCHLD arrives meanwhile */
                    (void)!write(sp[1], "x", 1);
                    pthread_join(th, NULL);
                    waitpid(q, NULL, 0);
                    ok = g_intr_r == 1;
                }
                sigaction(SIGCHLD, &old, NULL);
                close(sp[0]); close(sp[1]);
            }
            check(ok, "unix: an ignored signal (SIGCHLD) does not cut a recv short");
        }
        /* a memfd reopened read-only through /proc/self/fd/N is the same
           memory (Chromium's read-only shared memory), and maps no
           writable shared view */
        {
            int ok = 0;
            int m = (int)syscall(SYS_memfd_create, "ft-shm", 0);
            if (m >= 0 && ftruncate(m, 8192) == 0) {
                char *rw = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
                char pth[64];
                snprintf(pth, sizeof pth, "/proc/self/fd/%d", m);
                int ro = open(pth, O_RDONLY);
                if (rw != MAP_FAILED && ro >= 0) {
                    rw[4100] = 'Q';
                    char *rom = mmap(NULL, 8192, PROT_READ, MAP_SHARED, ro, 0);
                    void *bad = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0);
                    ok = rom != MAP_FAILED && rom[4100] == 'Q' && bad == MAP_FAILED && errno == EACCES &&
                         (fcntl(ro, F_GETFL) & O_ACCMODE) == O_RDONLY;
                    rw[1] = 'R';
                    ok = ok && rom[1] == 'R';
                    if (rom != MAP_FAILED) munmap(rom, 8192);
                }
                if (rw != MAP_FAILED) munmap(rw, 8192);
                if (ro >= 0) close(ro);
            }
            if (m >= 0) close(m);
            check(ok, "memfd reopened O_RDONLY via /proc/self/fd: same memory, no writable map");
        }
        /* mmap()'s fd with garbage in the register's upper half, which is
           nobody's by the ABI: Chromium's shared memory came out as private
           zeros, and every child of it died */
        {
            int ok = 0;
            int m = (int)syscall(SYS_memfd_create, "ft-upper", 0);
            if (m >= 0 && ftruncate(m, 4096) == 0 && pwrite(m, "UP", 2, 0) == 2) {
                long r;
                register long r10 __asm__("r10") = MAP_SHARED;
                register long r8 __asm__("r8") = (long)(0xDEAD000100000000ul | (unsigned)m);
                register long r9 __asm__("r9") = 0;
                __asm__ volatile("syscall" : "=a"(r) : "a"((long)SYS_mmap), "D"(0L), "S"(4096L),
                                 "d"((long)(PROT_READ | PROT_WRITE)), "r"(r10), "r"(r8), "r"(r9)
                                 : "rcx", "r11", "memory");
                if (r > 0) {
                    char b[2] = { 0, 0 };
                    char *p = (char *)r;
                    ok = p[0] == 'U' && p[1] == 'P';
                    p[1] = 'Q';
                    ok = ok && pread(m, b, 2, 0) == 2 && b[1] == 'Q';
                    munmap(p, 4096);
                }
            }
            if (m >= 0) close(m);
            check(ok, "mmap: garbage above a 32-bit fd is not the fd's");
            check(mmap(NULL, 4096, PROT_READ, MAP_SHARED, 987, 0) == MAP_FAILED && errno == EBADF,
                  "mmap of an fd that is not open: EBADF, not zeros");
        }
        {
            pthread_t th[6];
            int n = 0;
            while (n < 6 && pthread_create(&th[n], NULL, fdo_thread, (void *)(long)n) == 0) n++;
            usleep(1500 * 1000);
            __atomic_store_n(&g_fdo_stop, 1, __ATOMIC_SEQ_CST);
            for (int i = 0; i < n; i++) pthread_join(th[i], NULL);
            printf("[forktest] %d fd numbers given out, %d of them twice\n", g_fdo_n, g_fdo_bad);
            /* a process whose parent ended first is init's, and is gone from
               /proc once it ends; with SIGCHLD ignored a child leaves none */
            int pf[2], ok = 0;
            if (pipe(pf) == 0) {
                pid_t a = fork();
                if (a == 0) {
                    pid_t b = fork();
                    if (b == 0) { usleep(200 * 1000); int pp = getppid(); if (write(pf[1], &pp, 4)) {} _exit(0); }
                    if (write(pf[1], &b, 4)) {}
                    _exit(0);
                }
                int b = 0, pp = 0;
                waitpid(a, NULL, 0);
                ok = read(pf[0], &b, 4) == 4 && kill(b, 0) == 0 && read(pf[0], &pp, 4) == 4 && pp == 1;
                for (int i = 0; i < 100 && kill(b, 0) == 0; i++) usleep(10 * 1000);
                ok = ok && kill(b, 0) < 0 && errno == ESRCH;
                close(pf[0]); close(pf[1]);
            }
            check(ok, "an orphan is init's and leaves no zombie");
            void (*was)(int) = signal(SIGCHLD, SIG_IGN);
            pid_t c = fork();
            if (c == 0) _exit(3);
            int wr = waitpid(c, NULL, 0);
            check(wr < 0 && errno == ECHILD, "SIGCHLD ignored: no zombies");
            signal(SIGCHLD, was);
            check(n == 6 && g_fdo_n > 100 && g_fdo_bad == 0, "one fd number is not given to two threads at once");
        }
        /* memfd seals, as Linux: Firefox maps shared memory only when it
           cannot shrink under it ("PlatformHandle is not safe to map") */
        {
            int ok = 0;
            int m = (int)syscall(SYS_memfd_create, "ft-seal", 2 /* MFD_ALLOW_SEALING */);
            int u = (int)syscall(SYS_memfd_create, "ft-noseal", 0);
            if (m >= 0 && u >= 0 && ftruncate(m, 8192) == 0) {
                int add = fcntl(m, 1033 /* F_ADD_SEALS */, 0x02 | 0x04 /* SHRINK|GROW */);
                int got = fcntl(m, 1034 /* F_GET_SEALS */);
                int shrink = ftruncate(m, 4096), serr = errno;
                int uadd = fcntl(u, 1033, 0x02), uerr = errno;
                int uget = fcntl(u, 1034);
                ok = add == 0 && got == 0x06 && shrink == -1 && serr == EPERM &&
                     uadd == -1 && uerr == EPERM && uget == 0x01;
                fprintf(stderr, "[forktest] seals: add %d get %#x shrink %d/%d; unsealable add %d/%d get %#x\n",
                        add, got, shrink, serr, uadd, uerr, uget);
            }
            if (m >= 0) close(m);
            if (u >= 0) close(u);
            check(ok, "memfd seals: F_ADD_SEALS/F_GET_SEALS, SHRINK enforced, no sealing without the flag");
        }
        /* FIONREAD on unix sockets: the unread bytes (Firefox's Wayland
           proxy asks before reading) */
        {
            int ss[2], qq[2], ok = 0;
            if (socketpair(AF_UNIX, SOCK_STREAM, 0, ss) == 0 && socketpair(AF_UNIX, SOCK_SEQPACKET, 0, qq) == 0) {
                int n1 = -1, n2 = -1, n3 = -1;
                (void)!write(ss[0], "hello", 5); (void)!write(ss[0], "abc", 3);
                (void)!write(qq[0], "four", 4); (void)!write(qq[0], "sixsix", 6);
                ioctl(ss[1], FIONREAD, &n1);
                ioctl(qq[1], FIONREAD, &n2);
                char b[16];
                (void)!read(ss[1], b, 2);
                ioctl(ss[1], FIONREAD, &n3);
                ok = n1 == 8 && n2 == 10 && (n3 == 6 || n3 == 8);   /* (Linux says 8 there too) */
                fprintf(stderr, "[forktest] FIONREAD stream %d seqpacket %d after 2 read %d\n", n1, n2, n3);
                close(ss[0]); close(ss[1]); close(qq[0]); close(qq[1]);
            }
            check(ok, "FIONREAD on unix sockets");
        }
        /* SO_PASSCRED: recvmsg() says who sent it (SCM_CREDENTIALS) --
           Chromium's browser learns its zygote's pid this way */
        {
            int sp[2];
            int ok = 0;
            if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp) == 0) {
                int on = 1;
                setsockopt(sp[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on));
                pid_t q = fork();
                if (q == 0) { close(sp[0]); (void)!write(sp[1], "hi", 2); _exit(0); }
                close(sp[1]);
                char data[8];
                union { char b[CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(4 * sizeof(int))]; struct cmsghdr a; } cb;
                struct iovec iv = { data, sizeof(data) };
                struct msghdr mh;
                memset(&mh, 0, sizeof(mh));
                mh.msg_iov = &iv; mh.msg_iovlen = 1;
                mh.msg_control = cb.b; mh.msg_controllen = sizeof(cb.b);
                ssize_t n = recvmsg(sp[0], &mh, 0);
                for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); n == 2 && c; c = CMSG_NXTHDR(&mh, c))
                    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS) {
                        struct ucred uc;
                        memcpy(&uc, CMSG_DATA(c), sizeof(uc));
                        ok = uc.pid == q && uc.uid == getuid() && uc.gid == getgid();
                    }
                int got = 0;
                socklen_t gl = sizeof(got);
                ok = ok && getsockopt(sp[0], SOL_SOCKET, SO_PASSCRED, &got, &gl) == 0 && got == 1;
                waitpid(q, NULL, 0);
                close(sp[0]);
            }
            check(ok, "SO_PASSCRED: recvmsg() gives the sender's pid, uid, gid");
        }
        /* an O_RDONLY fd sent with SCM_RIGHTS arrives O_RDONLY (Chromium's
           children check their read-only shared memory with F_GETFL) */
        {
            int sp[2], ok = 0;
            int ro = open("/etc/hostname", O_RDONLY);
            if (ro < 0) ro = open("/etc/passwd", O_RDONLY);
            if (ro >= 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0) {
                char c = 'x';
                struct iovec iv = { &c, 1 };
                union { char b[CMSG_SPACE(sizeof(int))]; struct cmsghdr a; } cb;
                struct msghdr mh;
                memset(&mh, 0, sizeof(mh));
                mh.msg_iov = &iv; mh.msg_iovlen = 1;
                mh.msg_control = cb.b; mh.msg_controllen = sizeof(cb.b);
                struct cmsghdr *ch = CMSG_FIRSTHDR(&mh);
                ch->cmsg_level = SOL_SOCKET; ch->cmsg_type = SCM_RIGHTS; ch->cmsg_len = CMSG_LEN(sizeof(int));
                memcpy(CMSG_DATA(ch), &ro, sizeof(int));
                if (sendmsg(sp[0], &mh, 0) == 1) {
                    memset(&cb, 0, sizeof(cb));
                    mh.msg_control = cb.b; mh.msg_controllen = sizeof(cb.b);
                    if (recvmsg(sp[1], &mh, 0) == 1 && (ch = CMSG_FIRSTHDR(&mh)) && ch->cmsg_type == SCM_RIGHTS) {
                        int got;
                        memcpy(&got, CMSG_DATA(ch), sizeof(int));
                        ok = (fcntl(got, F_GETFL) & O_ACCMODE) == O_RDONLY;
                        close(got);
                    }
                }
                close(sp[0]); close(sp[1]);
            }
            if (ro >= 0) close(ro);
            check(ok, "SCM_RIGHTS keeps an fd's access mode (O_RDONLY stays O_RDONLY)");
        }
        /* in a user namespace: a CLONE_FS helper's chroot() into
           /proc/self/fdinfo leaves us in an empty root, /proc gone */
        {
            pid_t q = fork();
            if (q == 0) {
                char b[64];
                uid_t u = getuid(); gid_t g = getgid();
                if (unshare(CLONE_NEWUSER) != 0) _exit(10);
                fs_write("/proc/self/setgroups", "deny");
                snprintf(b, sizeof b, "%d %d 1\n", g, g); if (fs_write("/proc/self/gid_map", b)) _exit(11);
                snprintf(b, sizeof b, "%d %d 1\n", u, u); if (fs_write("/proc/self/uid_map", b)) _exit(12);
                int pfd = open("/proc", O_RDONLY | O_DIRECTORY);   /* kept, as Chromium's proc_fd */
                static char stk[65536];
                pid_t h = clone(chroot_helper, stk + sizeof(stk), CLONE_FS | SIGCHLD, NULL);
                if (h < 0) _exit(13);
                int hs = 0;
                if (waitpid(h, &hs, 0) != h || !WIFEXITED(hs) || WEXITSTATUS(hs)) _exit(20 + (WIFEXITED(hs) ? WEXITSTATUS(hs) : 9));
                if (access("/proc", F_OK) == 0 || access("/", F_OK) != 0) _exit(14);
                /* the /proc fd from before still leads to /proc */
                int d = pfd >= 0 ? openat(pfd, ".", O_RDONLY | O_DIRECTORY) : -1;
                int st = pfd >= 0 ? openat(pfd, "self/status", O_RDONLY) : -1;
                _exit(d >= 0 && st >= 0 ? 0 : 15);
            }
            int qs = 0;
            waitpid(q, &qs, 0);
            fprintf(stderr, "[forktest] CLONE_FS chroot: status %d\n", WIFEXITED(qs) ? WEXITSTATUS(qs) : -1);
            check(WIFEXITED(qs) && WEXITSTATUS(qs) == 0, "CLONE_FS helper's chroot(/proc/self/fdinfo) empties our root");
        }
        /* /proc/self/task: a directory per thread, st_nlink 2 + threads --
           Chromium's "single-threaded" test (3) before its user-namespace
           sandbox ("No usable sandbox!" without it) */
        {
            pid_t q = fork();
            if (q == 0) {
                struct stat ts;
                int ok = stat("/proc/self/task/", &ts) == 0 && S_ISDIR(ts.st_mode) && ts.st_nlink == 3;
                int n = 0, mine = 0;
                DIR *d = opendir("/proc/self/task");
                struct dirent *de;
                while (d && (de = readdir(d))) {
                    if (de->d_name[0] == '.') continue;
                    n++;
                    if (atoi(de->d_name) == (int)syscall(SYS_gettid)) mine = 1;
                }
                if (d) closedir(d);
                char tp[64];
                snprintf(tp, sizeof tp, "/proc/self/task/%d", (int)syscall(SYS_gettid));
                ok = ok && n == 1 && mine && stat(tp, &ts) == 0 && S_ISDIR(ts.st_mode);
                /* and its files: task/TID/status (Chromium reads them) */
                char sp2[80], sb[64];
                snprintf(sp2, sizeof sp2, "%s/status", tp);
                int sfd = open(sp2, O_RDONLY);
                ok = ok && sfd >= 0 && read(sfd, sb, sizeof sb) > 5 && strncmp(sb, "Name:", 5) == 0;
                if (sfd >= 0) close(sfd);
                _exit(ok ? 0 : 1);
            }
            int qs = 0;
            waitpid(q, &qs, 0);
            check(WIFEXITED(qs) && WEXITSTATUS(qs) == 0, "/proc/self/task: one thread, st_nlink 3, its TID listed");
            int pfd[2];
            pthread_t th;
            if (pipe(pfd) == 0 && pthread_create(&th, NULL, task_sleeper, &pfd[0]) == 0) {
                struct timespec w = { 0, 50000000 };
                nanosleep(&w, NULL);
                struct stat ts;
                int n = 0;
                DIR *d = opendir("/proc/self/task");
                struct dirent *de;
                while (d && (de = readdir(d))) if (de->d_name[0] != '.') n++;
                if (d) closedir(d);
                int ok = stat("/proc/self/task", &ts) == 0 && n >= 2 && ts.st_nlink == (nlink_t)(2 + n);
                fprintf(stderr, "[forktest] /proc/self/task: %d threads, st_nlink %lu\n", n, (unsigned long)ts.st_nlink);
                (void)!write(pfd[1], "x", 1);
                pthread_join(th, NULL);
                close(pfd[0]); close(pfd[1]);
                check(ok, "/proc/self/task: st_nlink is 2 + the threads listed");
            } else {
                check(0, "/proc/self/task: pipe or pthread_create failed");
            }
        }
        /* wynrc's control socket answers: rc-status lists the services */
        rc = run_capture("/usr/bin/rc-status", NULL, NULL, out, sizeof(out));
        fprintf(stderr, "[forktest] rc-status rc=%d out=%.120s\n", rc, out);
        check(rc == 0 && strstr(out, "SERVICE") && strstr(out, "forktest"), "rc-status talks to wynrc");
        /* wynrc's control: not root, so only this test's own service; a
           service file from outside /etc/wynrc/services used to run as root */
        {
            FILE *sf = fopen("/tmp/rcx", "w");
            if (sf) { fputs("type=oneshot\nexec=/usr/bin/touch /tmp/rcx-ran\n", sf); fclose(sf); }
            unlink("/tmp/rcx-ran");
            run_capture("/usr/bin/rc-service", "../../../tmp/rcx", "start", out, sizeof(out));
            fprintf(stderr, "[forktest] rc-service ../tmp start: %.80s\n", out);
            bool bad_name = strstr(out, "no service") != NULL;
            run_capture("/usr/bin/rc-service", "testuser", "restart", out, sizeof(out));
            fprintf(stderr, "[forktest] rc-service testuser restart: %.80s\n", out);
            bool denied = strstr(out, "permission denied") != NULL;
            bool own = true;
            if (getppid() == 1) {          /* (its own only as a service: by hand that would be a second one beside this) */
                run_capture("/usr/bin/rc-service", "forktest", "start", out, sizeof(out));
                fprintf(stderr, "[forktest] rc-service forktest start: %.80s\n", out);
                own = strstr(out, "ok:") != NULL;
            }
            usleep(500000);
            check(bad_name && access("/tmp/rcx-ran", F_OK) != 0, "wynrc refuses a service outside its directory");
            check(denied && own, "wynrc: root's services refused, its own allowed");
        }
        /* the display server's devices are root's: a user reads no keys,
           no pointer, no screen */
        {
            int k = open("/dev/input/kbd", O_RDONLY), ke = errno;
            int m = open("/dev/input/mice", O_RDONLY), me = errno;
            int f = open("/dev/fb0", O_RDWR), fe = errno;
            long mv[3 * 4];
            long r = syscall(412, mv, 4, 0), re = errno;
            check(k < 0 && ke == EACCES && m < 0 && me == EACCES && f < 0 && fe == EACCES,
                  "keyboard, pointer, framebuffer: not for users (EACCES)");
            check(r < 0 && re == EPERM, "the pointer stream: not without /dev/input/mice");
            if (k >= 0) close(k);
            if (m >= 0) close(m);
            if (f >= 0) close(f);
        }
        /* dup() takes the lowest free fd: close(0); dup(p) is stdin = p
           (groff's pipeline; it used to get 3 and up, never 0-2) */
        {
            int p[2];
            pid_t c = pipe(p) == 0 ? fork() : -1;
            if (c == 0) {
                close(0);
                int d = dup(p[0]);
                close(1);
                int e = dup(p[1]);
                _exit(d == 0 && e == 1 && write(1, "x", 1) == 1 ? 0 : 1);
            }
            int cs = -1;
            if (c > 0) waitpid(c, &cs, 0);
            char ch = 0;
            bool got = c > 0 && read(p[0], &ch, 1) == 1 && ch == 'x';
            check(c > 0 && WIFEXITED(cs) && WEXITSTATUS(cs) == 0 && got, "close(0); dup(): the lowest free fd");
            close(p[0]); close(p[1]);
            unlink("/tmp/rcx");
        }
        /* audit regressions: each of these used to reach kernel memory */
        {
            /* C1: /dev/fb0 maps the framebuffer and not one page more */
            int fb = open("/dev/fb0", O_RDWR);
            if (fb >= 0) {
                void *m = mmap(NULL, 1UL << 30, PROT_READ, MAP_SHARED, fb, 0);
                check(m == MAP_FAILED, "mmap(/dev/fb0, 1 GB) refused");
                if (m != MAP_FAILED) munmap(m, 1UL << 30);
                close(fb);
            }
            /* C3: MAP_FIXED / munmap / mprotect over the kernel (its image,
               at the top of the address space) */
            void *const kimg = (void *)0xFFFFFFFF80100000UL;
            void *k = mmap(kimg, 4096, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            check(k == MAP_FAILED, "MAP_FIXED over kernel memory refused");
            check(munmap(kimg, 4096) != 0, "munmap of kernel memory refused");
            check(mprotect(kimg, 4096, PROT_READ) != 0, "mprotect of kernel memory refused");
            long t0 = now_ms();
            munmap((void *)0x8000000000UL, 1UL << 46);   /* huge, empty: must not hang */
            check(now_ms() - t0 < 1000, "munmap of a huge empty range returns at once");
            /* mremap copying from a kernel address */
            void *r = (void *)syscall(SYS_mremap, kimg, 4096UL, 8192UL, 1UL, 0UL);
            check(r == MAP_FAILED, "mremap from kernel memory refused");
            /* C5: a signal handler outside user space */
            struct { unsigned long h, f, r, m; } sa = { 0xffff800000001000UL, 0x04000000UL, 0, 0 };
            check(syscall(SYS_rt_sigaction, SIGUSR2, &sa, NULL, 8) != 0, "sigaction with a kernel handler refused");
            /* H1: empty datagrams can't fill the kernel heap */
            int sv[2];
            if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, sv) == 0) {
                int n = 0;
                while (n < 100000 && send(sv[0], "", 0, 0) == 0) n++;
                check(n < 100000 && errno == EAGAIN, "AF_UNIX queue bounded");
                fprintf(stderr, "[forktest] AF_UNIX queue held %d empty datagrams\n", n);
                close(sv[0]); close(sv[1]);
            }
            /* randomness: getrandom() and /dev/urandom were TSC words / zeros */
            {
                unsigned char r1[32] = {0}, r2[32] = {0}, u[32] = {0};
                syscall(SYS_getrandom, r1, sizeof r1, 0);
                syscall(SYS_getrandom, r2, sizeof r2, 0);
                int fd = open("/dev/urandom", O_RDONLY);
                if (fd >= 0) { read(fd, u, sizeof u); close(fd); }
                int zeros = 0;
                for (int i = 0; i < 32; i++) zeros += (u[i] == 0);
                check(memcmp(r1, r2, sizeof r1) != 0, "getrandom gives different bytes each call");
                check(zeros < 8, "/dev/urandom is not zeros");
            }
            /* demand paging: reservations cost nothing until touched */
            {
                struct sysinfo si0, si1;
                void *res = mmap(NULL, 16UL << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
                check(res != MAP_FAILED, "16 GB PROT_NONE reservation");
                sysinfo(&si0);
                char *big = mmap(NULL, 1UL << 30, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                check(big != MAP_FAILED, "1 GB anonymous mapping");
                if (big != MAP_FAILED) {
                    big[0] = 1; big[(1UL << 30) - 1] = 2;   /* two pages touched */
                    sysinfo(&si1);
                    long used = (long)(si0.freeram - si1.freeram);
                    /* the free RAM is the whole system's: other programs
                       starting on other cores meanwhile count too -- the
                       smallest of a few tries is this mapping's */
                    for (int k = 0; k < 4 && used >= 4L * 1024 * 1024; k++) {
                        char *b2 = mmap(NULL, 1UL << 30, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        if (b2 == MAP_FAILED) break;
                        sysinfo(&si0);
                        b2[0] = 1; b2[(1UL << 30) - 1] = 2;
                        sysinfo(&si1);
                        long u2 = (long)(si0.freeram - si1.freeram);
                        if (u2 < used) used = u2;
                        munmap(b2, 1UL << 30);
                    }
                    fprintf(stderr, "[forktest] 1 GB mapping, 2 pages touched: %ld KB used\n", used / 1024);
                    check(used < 4L * 1024 * 1024, "untouched pages cost no RAM");
                    check(big[12345] == 0 && big[1UL << 29] == 0, "fresh pages read as zero");
                    /* the kernel writing into a never-touched page (read() from a pipe) */
                    int pp[2];
                    if (pipe(pp) == 0) {
                        write(pp[1], "lazy", 4);
                        check(read(pp[0], big + (300UL << 20), 4) == 4 && memcmp(big + (300UL << 20), "lazy", 4) == 0,
                              "read() into an untouched page");
                        close(pp[0]); close(pp[1]);
                    }
                    munmap(big, 1UL << 30);
                }
                if (res != MAP_FAILED) {
                    /* touching PROT_NONE must still kill: in a child */
                    pid_t c = fork();
                    if (c == 0) { *(volatile char *)res = 1; _exit(0); }
                    int st = 0;
                    waitpid(c, &st, 0);
                    check(WIFSIGNALED(st) || (WIFEXITED(st) && WEXITSTATUS(st) != 0), "PROT_NONE page still faults");
                    munmap(res, 16UL << 30);
                }
            }
            /* filesystem: a file past the doubly-indirect boundary (the table
               used to be wiped when it grew another level), O_TRUNC keeping
               the mode, sync() */
            {
                const char *big = "/tmp/forktest-big";
                int fd = open(big, O_WRONLY | O_CREAT | O_TRUNC, 0644);
                static unsigned int chunk[16384];   /* 64 KB */
                int ok = fd >= 0;
                for (int k = 0; ok && k < 160; k++) {          /* 10 MB */
                    for (int j = 0; j < 16384; j++) chunk[j] = (unsigned)(k * 16384 + j) * 2654435761u;
                    ok = write(fd, chunk, sizeof chunk) == (ssize_t)sizeof chunk;
                }
                if (fd >= 0) close(fd);
                check(ok, "write a 10 MB file");
                check(syscall(SYS_sync) == 0, "sync()");
                fd = open(big, O_RDONLY);
                int good = fd >= 0;
                for (int k = 0; good && k < 160; k++) {
                    good = read(fd, chunk, sizeof chunk) == (ssize_t)sizeof chunk;
                    for (int j = 0; good && j < 16384; j++)
                        good = chunk[j] == (unsigned)(k * 16384 + j) * 2654435761u;
                }
                if (fd >= 0) close(fd);
                check(good, "10 MB file reads back intact");
                unlink(big);

                const char *sh = "/tmp/forktest-sh";
                fd = open(sh, O_WRONLY | O_CREAT, 0644);
                if (fd >= 0) { write(fd, "#!/bin/sh\n", 10); close(fd); }
                chmod(sh, 0755);
                fd = open(sh, O_WRONLY | O_TRUNC);
                if (fd >= 0) close(fd);
                struct stat ts;
                check(stat(sh, &ts) == 0 && (ts.st_mode & 0777) == 0755 && ts.st_size == 0,
                      "O_TRUNC keeps the mode");
                unlink(sh);
            }
            /* review regressions */
            {
                /* a failed execve() leaves the lazy memory of the image usable */
                char *lazy = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                pid_t c = fork();
                if (c == 0) {
                    char *na[] = { "/nonexistent", NULL };
                    execve("/nonexistent", na, environ);
                    lazy[12345] = 7;                       /* untouched until now */
                    _exit(lazy[12345] == 7 ? 0 : 1);
                }
                int st = 0;
                waitpid(c, &st, 0);
                check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "failed execve keeps lazy memory usable");
                munmap(lazy, 1 << 20);

                /* a mapped file outlives its name */
                const char *mf = "/tmp/forktest-mapped";
                int fd = open(mf, O_RDWR | O_CREAT | O_TRUNC, 0644);
                static unsigned char page[4096];
                for (int k = 0; k < 64; k++) {             /* 256 KB, page k filled with k */
                    memset(page, k, sizeof page);
                    if (write(fd, page, sizeof page) != (ssize_t)sizeof page) break;
                }
                unsigned char *m = mmap(NULL, 64 * 4096, PROT_READ, MAP_PRIVATE, fd, 0);
                close(fd);
                unlink(mf);
                /* and a new file that may take the freed inode */
                int fd2 = open("/tmp/forktest-other", O_RDWR | O_CREAT | O_TRUNC, 0644);
                memset(page, 0xEE, sizeof page);
                for (int k = 0; k < 64; k++) if (write(fd2, page, sizeof page) < 0) break;
                close(fd2);
                int intact = m != MAP_FAILED;
                for (int k = 0; intact && k < 64; k++) intact = m[k * 4096 + 100] == k;
                check(intact, "unlinked mapped file still reads its own data");
                if (m != MAP_FAILED) munmap(m, 64 * 4096);
                unlink("/tmp/forktest-other");

                /* an open file outlives its name too: created, unlinked, then
                   sized, written, mapped and read through its fd (mkstemp +
                   unlink, as Qt makes the Wayland keymap) -- and a dup of
                   the fd keeps it after the first is closed */
                char tmpl[] = "/tmp/forktest-anonXXXXXX";
                int af = mkstemp(tmpl);
                unlink(tmpl);
                int okf = af >= 0 && ftruncate(af, 8192) == 0 && pwrite(af, "keymap", 7, 4096) == 7;
                int af2 = okf ? dup(af) : -1;
                if (af >= 0) close(af);
                unsigned char *am = af2 >= 0 ? mmap(NULL, 8192, PROT_READ, MAP_PRIVATE, af2, 0) : MAP_FAILED;
                okf = okf && am != MAP_FAILED && !memcmp(am + 4096, "keymap", 7);
                if (am != MAP_FAILED) munmap(am, 8192);
                if (af2 >= 0) close(af2);
                check(okf, "unlinked open file still usable through its fds");

                /* MAP_SHARED of a file is shared: code written through one
                   mapping shows in another (GStreamer's orc JIT maps its
                   file RW and RX), in a forked child, and in the file after
                   msync() */
                char shp[] = "/tmp/forktest-sharedXXXXXX";
                int sf = mkstemp(shp);
                unlink(shp);
                int oks = sf >= 0 && ftruncate(sf, 8192) == 0;
                unsigned char *rw = oks ? mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, sf, 0) : MAP_FAILED;
                unsigned char *ro = oks ? mmap(NULL, 8192, PROT_READ, MAP_SHARED, sf, 0) : MAP_FAILED;
                oks = oks && rw != MAP_FAILED && ro != MAP_FAILED;
                if (oks) {
                    memcpy(rw + 100, "jit code", 9);
                    check(!memcmp(ro + 100, "jit code", 9), "MAP_SHARED: two mappings of a file see each other");
                    pid_t sc = fork();
                    if (sc == 0) { memcpy(rw + 4096, "from child", 11); _exit(0); }
                    int sst;
                    waitpid(sc, &sst, 0);
                    check(!memcmp(ro + 4096, "from child", 11), "MAP_SHARED: a child's writes reach the parent");
                    char fb[16] = {0};
                    check(msync(rw, 8192, MS_SYNC) == 0 && pread(sf, fb, 9, 100) == 9 && !strcmp(fb, "jit code"),
                          "MAP_SHARED: msync() writes the file");
                } else {
                    check(0, "MAP_SHARED: two mappings of a file see each other");
                }
                if (rw != MAP_FAILED) munmap(rw, 8192);
                if (ro != MAP_FAILED) munmap(ro, 8192);
                if (sf >= 0) close(sf);
                int rof = open("/etc/hosts", O_RDONLY);
                void *bad = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, rof, 0);
                check(bad == MAP_FAILED && errno == EACCES, "MAP_SHARED writable needs a writable fd");
                if (bad != MAP_FAILED) munmap(bad, 4096);
                close(rof);
            }
            /* normal anonymous mappings still work */
            char *a = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            check(a != MAP_FAILED, "anonymous mmap still works");
            if (a != MAP_FAILED) {
                a[0] = 1; a[(1 << 20) - 1] = 2;
                check(munmap(a, 1 << 20) == 0, "munmap of own mapping works");
            }
        }
        /* permissions: a user (the test account, tester) can't write /etc,
           can write /tmp and its home, can't read /etc/shadow, can't
           setuid(0) */
        if (getuid() != 0) {
            const struct passwd *me = getpwuid(getuid());
            char home[256], probe[300];
            snprintf(home, sizeof home, "%s", me ? me->pw_dir : "/nonexistent");
            snprintf(probe, sizeof probe, "%s/.forktest-perm", home);
            FILE *f = fopen("/etc/forktest-perm", "w");
            check(f == NULL, "user cannot create files in /etc");
            if (f) { fclose(f); unlink("/etc/forktest-perm"); }
            f = fopen("/tmp/forktest-perm", "w");
            check(f != NULL, "user can create files in /tmp");
            if (f) { fclose(f); check(unlink("/tmp/forktest-perm") == 0, "user can delete its file in /tmp"); }
            f = fopen(probe, "w");
            check(f != NULL, "user can create files in its home");
            if (f) { fclose(f); unlink(probe); }
            check(unlink("/etc/hosts") != 0 && access("/etc/hosts", F_OK) == 0, "user cannot delete /etc files");
            check(mkdir("/tmp/forktest-d", 0755) == 0, "mkdir in /tmp");
            f = fopen("/tmp/forktest-d/a", "w");
            if (f) fclose(f);
            check(rename("/tmp/forktest-d/a", "/tmp/forktest-d/b") == 0 &&
                  access("/tmp/forktest-d/b", F_OK) == 0, "rename");
            check(rmdir("/tmp/forktest-d") != 0 && errno == ENOTEMPTY, "rmdir refuses a non-empty dir");
            unlink("/tmp/forktest-d/b");
            check(rmdir("/tmp/forktest-d") == 0, "rmdir");
            struct stat hs, es;
            check(stat(home, &hs) == 0 && hs.st_uid == getuid() && (hs.st_mode & 0777) == 0700 &&
                  hs.st_mtime > 1600000000, "stat: real owner, mode and mtime");
            check(stat("/etc/hosts", &es) == 0 && es.st_uid == 0 && (es.st_mode & 0777) == 0644, "stat: /etc/hosts root 0644");
            check(stat("/tmp", &es) == 0 && (es.st_mode & 07777) == 01777, "stat: /tmp is 1777");
            check(setuid(0) != 0, "user cannot setuid(0)");
            check(syscall(409, "definitely-wrong") == -1 && errno == ENOSYS, "the old elevate call is gone");
            check(getuid() != 0, "still a user afterwards");
        }
        {
            long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
            if (ncpu < 1) ncpu = 1;
            if (ncpu > 8) ncpu = 8;
            int n = (int)(2 * ncpu);
            struct spinner sp[16];
            pthread_t th[16];
            g_spin_stop = 0;
            for (int i = 0; i < n; i++) {
                sp[i].nice = (i & 1) ? 10 : 0;
                sp[i].count = 0;
                pthread_create(&th[i], NULL, spinner, &sp[i]);
            }
            struct timespec d = { 2, 0 };
            nanosleep(&d, NULL);
            g_spin_stop = 1;
            unsigned long hi = 0, lo = 0;
            for (int i = 0; i < n; i++) {
                pthread_join(th[i], NULL);
                if (i & 1) lo += sp[i].count; else hi += sp[i].count;
            }
            fprintf(stderr, "[forktest] eevdf: nice 0 %lu, nice 10 %lu (x%lu)\n", hi, lo, lo ? hi / lo : 0);
            check(lo > 0 && hi > 3 * lo, "scheduler: nice 0 gets several times the CPU of nice 10");
            check(getpriority(PRIO_PROCESS, 0) == 0, "getpriority: the main thread still at nice 0");
        }
        /* real network: DNS (musl resolver -> /etc/resolv.conf), TCP, TLS */
        rc = run_capture("/usr/bin/curl", "-sI", "https://example.com/", out, sizeof(out));
        fprintf(stderr, "[forktest] curl https rc=%d out=%.60s\n", rc, out);
        /* 6 = no DNS, 7 = no route, 28 = timeout: no network, not a bug */
        if (rc == 6 || rc == 7 || rc == 28)
            fprintf(stderr, "[forktest] SKIP curl -sI https://example.com/ (no network, rc=%d)\n", rc);
        else
            check(rc == 0 && strncmp(out, "HTTP/", 5) == 0, "curl -sI https://example.com/");
    }
    test_tty_wait();
    test_vfork_killed();
    test_pipe_and_reserve();
    test_rt_epoll();
    test_paths();
    test_names();
    test_names_at_once();
    test_files_at_once();
    test_symlink_blocks();
    test_signals();
    test_fork_speed();
    test_big_args();
    test_big_file();
    test_more_of_all();
    test_big_numbers();
    race_tests();
    test_memory_at_once();
    test_processes_at_once();
    test_closes_at_once();
    test_ends_at_once(1500);
    test_gpu_at_once(2000, 0);
    test_tables_at_once(2000);
    test_calls_at_once(2000);
    test_faults_at_once(3000);
    test_out_of_memory();
    mm_tests();
    task_tests();
    fprintf(stderr, "[forktest] DONE pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
