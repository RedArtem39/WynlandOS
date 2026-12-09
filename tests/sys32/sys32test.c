/* WynlandOS - sys32test: syscalls whose arguments are 32 bits wide (int,
 * unsigned int: fds, flags, modes, timeouts) called twice -- once with clean
 * registers, once with garbage in the registers' upper halves -- and each
 * outcome compared. Linux looks at the low 32 bits of such an argument
 * only; a kernel that checks all 64 answers -EINVAL (or worse) at random,
 * whenever the caller's register held something above (renameat2's flags:
 * a program that saves by renaming looped on it).
 *
 * The syscall itself is raw.S's: the registers exactly as given.
 * Build: x86_64-linux-musl-gcc -static -O1 sys32test.c raw.S -o sys32test
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

long raw6(long nr, long a1, long a2, long a3, long a4, long a5, long a6);
#define S(nr, ...) raw6(nr, __VA_ARGS__)
#define Z 0

static const unsigned long GARB = 0xA5A5A5A500000000ul;
static int g;   /* this pass: the upper halves dirty */

/* a 32-bit argument as a caller passes it: an int sign-extended, an
   unsigned int zero-extended -- or, dirty, anything above the low half */
static long I(int v) { return g ? (long)(GARB | (unsigned int)v) : (long)v; }
static long U(unsigned int v) { return g ? (long)(GARB | v) : (long)(unsigned long)v; }

static char sig[256];
#define OUT(...) snprintf(sig, sizeof sig, __VA_ARGS__)
/* a result that is an fd or an address: "ok", or the error's number */
static const char *rc(long r) { static char b[4][24]; static int k; k = (k + 1) & 3;
    if (r < 0 && r > -4096) snprintf(b[k], 24, "E%ld", -r);
    else snprintf(b[k], 24, "ok"); return b[k]; }
#define RV(r) ((r) < 0 && (r) > -4096 ? (r) : 0)   /* an error as itself, a success as 0 */

static char tmp[64];
static void tpath(const char *name) { snprintf(tmp, sizeof tmp, "/tmp/.s32-%d-%d-%s", getpid(), g, name); }

static volatile sig_atomic_t alarmed;
static void on_alarm(int s) { (void)s; alarmed = 1; }

/* ---------------------------------------------------------------- the cases */

static void t_close(void) { int fd = open("/dev/null", O_RDONLY); long r = S(SYS_close, U(fd), Z, Z, Z, Z, Z);
    long r2 = close(fd); OUT("close %ld, again %ld", RV(r), r2 < 0 ? (long)-errno : 0L); }
static void t_dup(void) { int fd = open("/dev/null", O_RDONLY); long r = S(SYS_dup, U(fd), Z, Z, Z, Z, Z);
    OUT("%s", rc(r)); if (r >= 0) close(r); close(fd); }
static void t_dup2(void) { int fd = open("/dev/null", O_RDONLY); long r = S(SYS_dup2, U(fd), U(100), Z, Z, Z, Z);
    OUT("%ld", r); close(100); close(fd); }
static void t_dup3(void) { int fd = open("/dev/null", O_RDONLY); long r = S(SYS_dup3, U(fd), U(101), I(O_CLOEXEC), Z, Z, Z);
    OUT("%ld cloexec %d", r, r >= 0 ? fcntl(101, F_GETFD) : -1); close(101); close(fd); }
static void t_fcntl(void) { int fd = open("/dev/null", O_RDWR | O_APPEND); long r = S(SYS_fcntl, U(fd), U(F_GETFL), Z, Z, Z, Z);
    long r2 = S(SYS_fcntl, U(fd), U(F_SETFD), U(FD_CLOEXEC), Z, Z, Z);
    OUT("getfl %lx setfd %ld getfd %d", r & 0xfff, RV(r2), fcntl(fd, F_GETFD)); close(fd); }
static void t_openat(void) { long r = S(SYS_openat, I(AT_FDCWD), (long)"/dev/null", I(O_RDONLY | O_CLOEXEC), U(0), Z, Z);
    OUT("%s cloexec %d", rc(r), r >= 0 ? fcntl(r, F_GETFD) : -1); if (r >= 0) close(r); }
static void t_openat_mode(void) { tpath("m"); unlink(tmp); mode_t old = umask(0);
    long r = S(SYS_openat, I(AT_FDCWD), (long)tmp, I(O_CREAT | O_WRONLY | O_EXCL), U(0640), Z, Z); umask(old);
    struct stat st; int s = stat(tmp, &st); OUT("%s mode %o", rc(r), s == 0 ? st.st_mode & 07777 : 0); if (r >= 0) close(r); unlink(tmp); }
static void t_rw(void) { int p[2]; pipe(p); long w = S(SYS_write, U(p[1]), (long)"abc", 3, Z, Z, Z); char b[8] = {0};
    long r = S(SYS_read, U(p[0]), (long)b, 3, Z, Z, Z); OUT("write %ld read %ld '%s'", w, r, b); close(p[0]); close(p[1]); }
static void t_lseek(void) { tpath("l"); int fd = open(tmp, O_CREAT | O_RDWR | O_TRUNC, 0600); write(fd, "0123456789", 10);
    long r = S(SYS_lseek, U(fd), 4, U(SEEK_SET), Z, Z, Z); long r2 = S(SYS_lseek, U(fd), -2, U(SEEK_END), Z, Z, Z);
    OUT("%ld %ld", r, r2); close(fd); unlink(tmp); }
static void t_fstat(void) { int fd = open("/tmp", O_RDONLY | O_DIRECTORY); struct stat st; memset(&st, 0, sizeof st);
    long r = S(SYS_fstat, U(fd), (long)&st, Z, Z, Z, Z); OUT("%ld dir %d", RV(r), S_ISDIR(st.st_mode)); close(fd); }
static void t_fstatat(void) { struct stat st; memset(&st, 0, sizeof st);
    long r = S(SYS_newfstatat, I(AT_FDCWD), (long)"/tmp", (long)&st, I(AT_SYMLINK_NOFOLLOW), Z, Z);
    OUT("%ld dir %d", RV(r), S_ISDIR(st.st_mode)); }
static void t_statx(void) { unsigned char b[256]; memset(b, 0, sizeof b);
    long r = S(SYS_statx, I(AT_FDCWD), (long)"/tmp", U(AT_SYMLINK_NOFOLLOW), U(0x7ff), (long)b, Z);
    unsigned short mode; memcpy(&mode, b + 28, 2); OUT("%ld dir %d", RV(r), S_ISDIR(mode)); }
static void t_faccessat(void) { long r = S(SYS_faccessat, I(AT_FDCWD), (long)"/tmp", I(R_OK | X_OK), Z, Z, Z);
    long r2 = S(439 /* faccessat2 */, I(AT_FDCWD), (long)"/tmp", I(R_OK), I(0), Z, Z);
    OUT("%ld %ld", RV(r), RV(r2) == -ENOSYS ? 0 : RV(r2)); }
static void t_mkdir_unlink(void) { tpath("d"); rmdir(tmp);
    long r = S(SYS_mkdirat, I(AT_FDCWD), (long)tmp, U(0750), Z, Z, Z);
    long r2 = S(SYS_unlinkat, I(AT_FDCWD), (long)tmp, I(AT_REMOVEDIR), Z, Z, Z); OUT("%ld %ld", RV(r), RV(r2)); }
static void wr(const char *p, const char *s) { int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0600); write(fd, s, strlen(s)); close(fd); }
static void rd(const char *p, char *b) { int fd = open(p, O_RDONLY); int n = fd >= 0 ? read(fd, b, 7) : -1; b[n > 0 ? n : 0] = 0; if (fd >= 0) close(fd); }
static void t_renameat(void) { char a[64], b[64], ca[8], cb[8]; tpath("ra"); strcpy(a, tmp); tpath("rb"); strcpy(b, tmp);
    wr(a, "A"); unlink(b); long r = S(SYS_renameat, I(AT_FDCWD), (long)a, I(AT_FDCWD), (long)b, Z, Z);
    rd(a, ca); rd(b, cb); OUT("%ld a'%s' b'%s'", RV(r), ca, cb); unlink(a); unlink(b); }
static void t_renameat2(void) { char a[64], b[64], ca[8], cb[8]; tpath("xa"); strcpy(a, tmp); tpath("xb"); strcpy(b, tmp);
    wr(a, "A"); wr(b, "B");
    long r0 = S(SYS_renameat2, I(AT_FDCWD), (long)a, I(AT_FDCWD), (long)b, U(1 /* NOREPLACE */), Z);
    long r1 = S(SYS_renameat2, I(AT_FDCWD), (long)a, I(AT_FDCWD), (long)b, U(2 /* EXCHANGE */), Z);
    rd(a, ca); rd(b, cb); long r2 = S(SYS_renameat2, I(AT_FDCWD), (long)a, I(AT_FDCWD), (long)b, U(0), Z);
    char c2[8]; rd(b, c2);
    OUT("noreplace %ld exchange %ld a'%s' b'%s' plain %ld b'%s'", RV(r0), RV(r1), ca, cb, RV(r2), c2); unlink(a); unlink(b); }
static void t_pipe2(void) { int p[2] = {-1, -1}; long r = S(SYS_pipe2, (long)p, I(O_CLOEXEC | O_NONBLOCK), Z, Z, Z, Z);
    OUT("%ld cloexec %d nonblock %d", RV(r), fcntl(p[0], F_GETFD), !!(fcntl(p[0], F_GETFL) & O_NONBLOCK)); close(p[0]); close(p[1]); }
static void t_eventfd(void) { long fd = S(SYS_eventfd2, U(5), I(EFD_CLOEXEC), Z, Z, Z, Z); unsigned long v = 0;
    long n = fd >= 0 ? read(fd, &v, 8) : -1; OUT("%s read %ld value %lu", rc(fd), n, v); if (fd >= 0) close(fd); }
static void t_epoll(void) { long ep = S(SYS_epoll_create1, I(EPOLL_CLOEXEC), Z, Z, Z, Z, Z); int p[2]; pipe(p);
    struct epoll_event ev = { .events = EPOLLIN, .data.u64 = 7 }, out[4];
    long c = S(SYS_epoll_ctl, I(ep), I(EPOLL_CTL_ADD), I(p[0]), (long)&ev, Z, Z); write(p[1], "x", 1);
    alarmed = 0; alarm(3);
    long w = S(SYS_epoll_wait, I(ep), (long)out, I(4), I(0), Z, Z); alarm(0);
    OUT("create %s ctl %ld wait %ld%s", rc(ep), RV(c), w, alarmed ? " (TIMEOUT taken as long)" : "");
    close(p[0]); close(p[1]); if (ep >= 0) close(ep); }
static void t_epoll_timeout(void) { long ep = epoll_create1(0); struct epoll_event out[1];
    alarmed = 0; alarm(3); long w = S(SYS_epoll_wait, I(ep), (long)out, I(1), I(0), Z, Z); alarm(0);
    OUT("%ld%s", w, alarmed ? " (hung: timeout 0 not seen)" : ""); close(ep); }
static void t_poll(void) { int p[2]; pipe(p); struct pollfd pf = { .fd = p[0], .events = POLLIN };
    alarmed = 0; alarm(3); long r = S(SYS_poll, (long)&pf, U(1), I(0), Z, Z, Z); alarm(0);
    OUT("%ld%s", r, alarmed ? " (hung: timeout 0 not seen)" : ""); close(p[0]); close(p[1]); }
static void t_signalfd(void) { sigset_t m; sigemptyset(&m); sigaddset(&m, SIGUSR2);
    long fd = S(SYS_signalfd4, I(-1), (long)&m, 8, I(SFD_CLOEXEC | SFD_NONBLOCK), Z, Z);
    OUT("%s cloexec %d", rc(fd), fd >= 0 ? fcntl(fd, F_GETFD) : -1); if (fd >= 0) close(fd); }
static void t_inotify(void) { long fd = S(SYS_inotify_init1, I(IN_CLOEXEC | IN_NONBLOCK), Z, Z, Z, Z, Z);
    long wd = fd >= 0 ? S(SYS_inotify_add_watch, I(fd), (long)"/tmp", U(IN_CREATE | IN_DELETE), Z, Z, Z) : -1;
    OUT("%s watch %s", rc(fd), rc(wd)); if (fd >= 0) close(fd); }
static void t_memfd(void) { long fd = S(SYS_memfd_create, (long)"s32", U(MFD_CLOEXEC | MFD_ALLOW_SEALING), Z, Z, Z, Z);
    OUT("%s cloexec %d", rc(fd), fd >= 0 ? fcntl(fd, F_GETFD) : -1); if (fd >= 0) close(fd); }
static void t_close_range(void) { int fd = dup2(open("/dev/null", O_RDONLY), 300);
    long r = S(436 /* close_range */, U(300), U(~0u), U(0), Z, Z, Z);
    OUT("%ld then %d", RV(r) == -ENOSYS ? 0 : RV(r), fcntl(300, F_GETFD) < 0 ? -errno : 0); (void)fd; close(300); }
static void t_getrandom(void) { char b[8]; long r = S(SYS_getrandom, (long)b, 8, U(0), Z, Z, Z); OUT("%ld", r); }
static void t_clock(void) { struct timespec ts = {0}; long r = S(SYS_clock_gettime, I(CLOCK_MONOTONIC), (long)&ts, Z, Z, Z, Z);
    OUT("%ld set %d", RV(r), ts.tv_sec || ts.tv_nsec); }
static void t_ioctl(void) { int p[2]; pipe(p); write(p[1], "abc", 3); int n = -1;
    long r = S(SYS_ioctl, U(p[0]), U(FIONREAD), (long)&n, Z, Z, Z); OUT("%ld bytes %d", RV(r), n); close(p[0]); close(p[1]); }
static void t_kill(void) { long r = S(SYS_kill, I(getpid()), I(0), Z, Z, Z, Z); OUT("%ld", RV(r)); }
static void t_umask(void) { mode_t old = umask(022); long r = S(SYS_umask, U(027), Z, Z, Z, Z, Z); mode_t now = umask(old);
    OUT("old %lo now %o", r, now); }
static void t_getdents(void) { int fd = open("/", O_RDONLY | O_DIRECTORY); char b[4096];
    long r = S(SYS_getdents64, U(fd), (long)b, U(sizeof b), Z, Z, Z); OUT("%s", r > 0 ? "entries" : rc(r)); close(fd); }
static void t_fchmod(void) { tpath("c"); int fd = open(tmp, O_CREAT | O_RDWR, 0600); long r = S(SYS_fchmod, U(fd), U(0640), Z, Z, Z, Z);
    struct stat st; fstat(fd, &st); long r2 = S(SYS_fchmodat, I(AT_FDCWD), (long)tmp, U(0604), Z, Z, Z); struct stat st2; stat(tmp, &st2);
    OUT("%ld %o %ld %o", RV(r), st.st_mode & 0777, RV(r2), st2.st_mode & 0777); close(fd); unlink(tmp); }
static void t_socket(void) { long s = S(SYS_socket, I(AF_UNIX), I(SOCK_STREAM | SOCK_CLOEXEC), I(0), Z, Z, Z); int sv[2] = {-1, -1};
    long r = S(SYS_socketpair, I(AF_UNIX), I(SOCK_STREAM), I(0), (long)sv, Z, Z);
    long sh = r == 0 ? S(SYS_shutdown, I(sv[0]), I(SHUT_WR), Z, Z, Z, Z) : -1; char c; long rd0 = r == 0 ? read(sv[1], &c, 1) : -1;
    OUT("socket %s pair %ld shutdown %ld peer reads %ld", rc(s), RV(r), RV(sh), rd0); if (s >= 0) close(s); close(sv[0]); close(sv[1]); }
static void t_madvise(void) { char *m = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); m[0] = 9;
    long r = S(SYS_madvise, (long)m, 8192, I(MADV_DONTNEED), Z, Z, Z); OUT("%ld then %d", RV(r), m[0]); munmap(m, 8192); }
static void t_wait4(void) { pid_t c = fork(); if (c == 0) _exit(7); int st = 0;
    long r = S(SYS_wait4, I(c), (long)&st, I(0), Z, Z, Z); OUT("%s exit %d", r == c ? "the child" : rc(r), WIFEXITED(st) ? WEXITSTATUS(st) : -1); }
static void t_affinity(void) { unsigned char m[128]; long r = S(SYS_sched_getaffinity, I(0), sizeof m, (long)m, Z, Z, Z); OUT("%s", r > 0 ? "ok" : rc(r)); }
static void t_prctl(void) { long r = S(SYS_prctl, I(PR_GET_DUMPABLE), Z, Z, Z, Z, Z); OUT("%ld", r); }
static void t_futex(void) { int w = 0; long r = S(SYS_futex, (long)&w, I(1 | 128 /* WAKE_PRIVATE */), I(1), Z, Z, Z); OUT("%ld", r); }
static void t_mmap_fd(void) { tpath("p"); int fd = open(tmp, O_CREAT | O_RDWR | O_TRUNC, 0600); write(fd, "mapped", 6);
    /* (mmap's fd is an unsigned long, but Linux takes it as an unsigned int) */
    long m = S(SYS_mmap, 0, 4096, PROT_READ, MAP_PRIVATE, U(fd), 0);
    OUT("%s '%.6s'", m < 0 && m > -4096 ? rc(m) : "ok", m < 0 && m > -4096 ? "" : (char *)m);
    if (!(m < 0 && m > -4096)) munmap((void *)m, 4096); close(fd); unlink(tmp); }
static void t_linkat(void) { char a[64], b[64], c[64]; tpath("la"); strcpy(a, tmp); tpath("lb"); strcpy(b, tmp); tpath("lc"); strcpy(c, tmp);
    wr(a, "L"); unlink(b); unlink(c);
    long r = S(SYS_linkat, I(AT_FDCWD), (long)a, I(AT_FDCWD), (long)b, I(0), Z);
    long r2 = S(SYS_symlinkat, (long)a, I(AT_FDCWD), (long)c, Z, Z, Z); char buf[64] = {0};
    long r3 = S(SYS_readlinkat, I(AT_FDCWD), (long)c, (long)buf, sizeof buf - 1, Z, Z);
    OUT("link %ld symlink %ld readlink %s", RV(r), RV(r2), r3 > 0 && !strcmp(buf, a) ? "same" : rc(r3)); unlink(a); unlink(b); unlink(c); }
static void t_utimensat(void) { tpath("u"); wr(tmp, "u"); struct timespec ts[2] = { {1000, 0}, {2000, 0} };
    long r = S(SYS_utimensat, I(AT_FDCWD), (long)tmp, (long)ts, I(0), Z, Z); struct stat st; stat(tmp, &st);
    OUT("%ld mtime %ld", RV(r), (long)st.st_mtime); unlink(tmp); }

static struct { const char *name; void (*fn)(void); } cases[] = {
    {"close", t_close}, {"dup", t_dup}, {"dup2", t_dup2}, {"dup3", t_dup3}, {"fcntl", t_fcntl},
    {"openat", t_openat}, {"openat O_CREAT mode", t_openat_mode}, {"read/write", t_rw}, {"lseek", t_lseek},
    {"fstat", t_fstat}, {"newfstatat", t_fstatat}, {"statx", t_statx}, {"faccessat(2)", t_faccessat},
    {"mkdirat/unlinkat", t_mkdir_unlink}, {"renameat", t_renameat}, {"renameat2", t_renameat2},
    {"pipe2", t_pipe2}, {"eventfd2", t_eventfd}, {"epoll", t_epoll}, {"epoll_wait timeout 0", t_epoll_timeout},
    {"poll timeout 0", t_poll}, {"signalfd4", t_signalfd}, {"inotify", t_inotify}, {"memfd_create", t_memfd},
    {"close_range", t_close_range}, {"getrandom", t_getrandom}, {"clock_gettime", t_clock}, {"ioctl FIONREAD", t_ioctl},
    {"kill", t_kill}, {"umask", t_umask}, {"getdents64", t_getdents}, {"fchmod/fchmodat", t_fchmod},
    {"socket/socketpair/shutdown", t_socket}, {"madvise", t_madvise}, {"wait4", t_wait4},
    {"sched_getaffinity", t_affinity}, {"prctl", t_prctl}, {"futex wake", t_futex}, {"mmap fd", t_mmap_fd},
    {"linkat/symlinkat/readlinkat", t_linkat}, {"utimensat", t_utimensat},
};

/* One pass of one case, in a child of its own: a call the garbage made
   block (a shutdown that did not happen, a read waiting on it forever) is
   killed after 5 s and reported as HANG -- the run goes on. The parent's
   own calls are libc's, clean. */
static void pass(int i, int dirty, char *out)
{
    int p[2];
    if (pipe(p) != 0) { strcpy(out, "(no pipe)"); return; }
    pid_t c = fork();
    if (c == 0) {
        close(p[0]);
        struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_alarm; sigaction(SIGALRM, &sa, 0);   /* no SA_RESTART */
        g = dirty; sig[0] = 0;
        cases[i].fn();
        write(p[1], sig, strlen(sig) + 1);
        _exit(0);
    }
    close(p[1]);
    struct pollfd pf = { .fd = p[0], .events = POLLIN };
    int n = poll(&pf, 1, 5000);
    ssize_t got = n > 0 ? read(p[0], out, 255) : -1;
    if (got > 0) out[got] = 0;
    else { strcpy(out, n == 0 ? "HANG (killed after 5 s)" : "(the child died)"); kill(c, SIGKILL); }
    close(p[0]);
    waitpid(c, 0, 0);
}

int main(void)
{
    setvbuf(stdout, 0, _IONBF, 0);
    int bad = 0, n = (int)(sizeof cases / sizeof cases[0]);
    printf("garbage in the upper halves: %#lx\n", GARB);
    for (int i = 0; i < n; i++) {
        char clean[256];
        pass(i, 0, clean);
        pass(i, 1, sig);
        int same = !strcmp(clean, sig);
        if (!same) bad++;
        if (same) printf("  OK    %-28s %s\n", cases[i].name, clean);
        else printf("  DIFF  %-28s clean: %s\n        %-28s dirty: %s\n", cases[i].name, clean, "", sig);
    }
    printf("== %d of %d differ%s\n", bad, n, bad ? " -- the kernel reads all 64 bits of a 32-bit argument there" : "");
    return bad ? 1 : 0;
}
