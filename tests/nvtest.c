/* test-wyn 70: the NVIDIA layer (nvidia.ko): its files, its core's calls, without a card too.
   gcc -O2 -static -pthread -DKO='"build/devhost/nvidia.ko"' (make nvidia) */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>

#define VER "620.73.04"
#define IOC(nr, size) (0xC0000000u | ((uint32_t)(size) << 16) | ('F' << 8) | (nr))
typedef struct { uint32_t root, parent, obj, cls; uint64_t parms, rights; uint32_t psize, flags, status, pad; } Alloc;
typedef struct { uint32_t client, obj, cmd, flags; uint64_t params; uint32_t psize, status; } Ctrl;
typedef struct { uint32_t root, parent, old, status; } Free;
typedef struct { uint32_t cmd, reply; char v[64]; } Ver;
typedef struct { uint32_t client, dev, fd, status; } OsEv;

__asm__(".section .rodata\n.globl ko\n.balign 16\nko: .incbin \"" KO "\"\n.globl ko_end\nko_end:\n.text");
extern const char ko[], ko_end[];

static int bad;
static void ok(int good, const char *what) { printf("%s %s\n", good ? "ok  " : "FAIL", what); if (!good) bad++; fflush(stdout); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static long avail(void)
{
    char b[4096]; int fd = open("/proc/meminfo", O_RDONLY); int n = read(fd, b, sizeof b - 1); close(fd);
    b[n > 0 ? n : 0] = 0;
    char *p = strstr(b, "MemFree:");
    return p ? atol(p + 8) : 0;
}
static int ctl(void) { return open("/dev/nvidiactl", O_RDWR | O_CLOEXEC); }
static uint32_t client(int fd)
{
    Alloc a = { 0 };
    return ioctl(fd, IOC(0x2B, 48), &a) == 0 && a.status == 0 ? a.obj : 0;
}
static int gpus(int fd, uint32_t c, uint32_t *ids)
{
    Ctrl q = { c, c, 0x201, 0, (uintptr_t)ids, 128, 0 };
    return ioctl(fd, IOC(0x2A, sizeof q), &q) ? -errno : (int)q.status;
}
static int text(const char *path, char *b, int cap)
{
    int fd = open(path, O_RDONLY); if (fd < 0) return -1;
    int n = read(fd, b, cap - 1); close(fd); b[n > 0 ? n : 0] = 0; return n;
}

static volatile int stop, tfail; static volatile long rounds;
static void *hammer(void *arg)
{
    double x = 1.0 + (long)arg, y = x;                /* (a register an interrupt would spoil) */
    while (!stop) {
        int fd = ctl(); uint32_t ids[32], c;
        if (fd < 0 || !(c = client(fd)) || gpus(fd, c, ids)) { tfail++; if (fd >= 0) close(fd); break; }
        if (rounds & 1) { Free f = { c, c, c, 0 }; if (ioctl(fd, IOC(0x29, sizeof f), &f) || f.status) tfail++; }
        close(fd);                                    /* every other one: the client goes with its file */
        for (int i = 0; i < 1000; i++) x = x * 1.0000001 + 0.5;
        for (int i = 0; i < 1000; i++) y = y * 1.0000001 + 0.5;
        if (x != y) { tfail += 1000; break; }
        __atomic_add_fetch(&rounds, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

int main(void)
{
    double t0 = now();
    if (access("/dev/nvidiactl", F_OK)) {             /* load it: it is inside this program */
        int r = syscall(SYS_init_module, ko, ko_end - ko, "");
        printf("     the driver loaded: %d (%s), %.1f s\n", r, r ? strerror(errno) : "ok", now() - t0);
    }
    struct stat st;
    ok(!stat("/dev/nvidiactl", &st) && S_ISCHR(st.st_mode) && st.st_rdev == makedev(195, 255), "/dev/nvidiactl is there (195:255)");
    int fd = ctl();
    ok(fd >= 0, "it opens");
    if (fd < 0) { printf("     errno %d\nFAILED\n", errno); return 1; }
    ok(!fstat(fd, &st) && S_ISCHR(st.st_mode) && st.st_rdev == makedev(195, 255), "fstat says the same");
    char b[8192];
    ok(text("/proc/driver/nvidia/version", b, sizeof b) > 0 && strstr(b, VER), "/proc/driver/nvidia/version");
    ok(text("/proc/driver/nvidia/params", b, sizeof b) > 0 && strstr(b, "DeviceFileMode:"), "/proc/driver/nvidia/params");

    Ver v = { 0 }; strcpy(v.v, VER);
    ok(!ioctl(fd, IOC(210, sizeof v), &v) && v.reply == 1, "the version check passes");
    v = (Ver){ 0 }; strcpy(v.v, "1.2.3");
    ok(ioctl(fd, IOC(210, sizeof v), &v) < 0 && errno == EINVAL && !strcmp(v.v, VER), "another version is refused, ours named");
    ok(ioctl(fd, IOC(210, 8), &v) < 0 && errno == EINVAL, "a wrong size is refused");
    ok(ioctl(fd, IOC(210, sizeof v), (void *)0x10) < 0 && errno == EFAULT, "a bad address is refused");
    ok(ioctl(fd, IOC(210, sizeof v), (void *)0xFFFFFFFF80100000) < 0 && errno == EFAULT, "a kernel address is refused");
    ok(read(fd, b, 1) < 0 && write(fd, b, 1) < 0, "read and write are refused");

    uint8_t ci[32 * 72]; memset(ci, 0xFF, sizeof ci);
    int r = ioctl(fd, IOC(200, sizeof ci), ci), cards = 0;
    for (int i = 0; i < 32; i++) cards += ci[i * 72] == 1;
    ok(!r, "the list of cards"); printf("     cards: %d\n", cards);

    uint32_t c = client(fd), ids[32];
    ok(c != 0, "a client of the core's");
    ok(gpus(fd, c, ids) == 0 && (cards ? ids[0] != ~0u : ids[0] == ~0u), "the core answers it (its cards)");
    { Ctrl q = { c, c, 0x201, 0, 0x10, 128, 0 }; ioctl(fd, IOC(0x2A, sizeof q), &q); ok(q.status != 0, "a bad address inside a call"); }
    { int o = ctl(); ok(gpus(o, c, ids) != 0, "another file does not get at this client"); close(o); }
    {   /* the long way round */
        Alloc a = { 0 }; struct { uint32_t cmd, size; uint64_t p; } x = { 0x2B, 48, (uintptr_t)&a };
        ok(!ioctl(fd, IOC(211, 16), &x) && !a.status && a.obj, "a call through NV_ESC_IOCTL_XFER_CMD");
        x.size = 1 << 20; ok(ioctl(fd, IOC(211, 16), &x) < 0 && errno == EINVAL, "one too large");
    }
    struct pollfd p = { fd, POLLIN | POLLPRI, 0 };
    t0 = now(); r = poll(&p, 1, 60); double dt = now() - t0;
    ok(r == 0 && dt > 0.05 && dt < 0.5, "poll waits: no event");
    { int e = epoll_create1(0); struct epoll_event ev = { EPOLLIN | EPOLLPRI, { 0 } };
      ok(!epoll_ctl(e, EPOLL_CTL_ADD, fd, &ev) && epoll_wait(e, &ev, 1, 30) == 0, "epoll too"); close(e); }
    ok(mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EINVAL, "mmap of nothing is refused");

    {   /* fork, dup: the file stays the parent's */
        int d = dup(fd); pid_t k = fork();
        if (!k) { uint32_t i2[32]; _exit(gpus(d, c, i2) == 0 ? 0 : 1); }
        int s; waitpid(k, &s, 0); close(d);
        ok(s == 0 && gpus(fd, c, ids) == 0, "a child uses it, ends, and it is still ours");
    }
    {   /* a killed program's client goes with it */
        int pp[2]; if (pipe(pp)) return 1;
        pid_t k = fork(); uint32_t kc = 0;
        if (!k) { int o = ctl(); kc = client(o); if (write(pp[1], &kc, 4) != 4) _exit(1); pause(); _exit(0); }
        if (read(pp[0], &kc, 4) != 4) kc = 0;
        kill(k, SIGKILL); waitpid(k, NULL, 0); close(pp[0]); close(pp[1]);
        ok(kc != 0, "a killed program with a client");
    }
    { int m = open("/dev/nvidia-modeset", O_RDWR | O_CLOEXEC); struct { uint32_t cmd, size; uint64_t p; } k = { 9999, 0, 0 };
      struct pollfd pf = { m, POLLIN | POLLPRI, 0 };
      ok(m >= 0 && ioctl(m, 0xC0106D00, &k) < 0 && errno == EPERM, "/dev/nvidia-modeset opens and turns down a wrong command");
      ok(m >= 0 && ioctl(m, 0xC0046D07, &k) < 0 && errno == ENOTTY && poll(&pf, 1, 0) == 0, "  not its ioctl; no events yet");
      if (m >= 0) close(m);
      ok(text("/proc/driver/nvidia/displays", b, sizeof b) > 0, "/proc/driver/nvidia/displays"); }
    { int u = open("/dev/nvidia-uvm", O_RDWR); struct { uint64_t f; uint32_t s, pad; } i = { 0 };
      ok(u >= 0 && !ioctl(u, 0x30000001, &i) && i.s == 0x56, "/dev/nvidia-uvm says: not supported"); close(u); }

    int n = sysconf(_SC_NPROCESSORS_ONLN) * 2; if (n > 16) n = 16;
    pthread_t t[16]; long least = 1 << 30, all = 0;
    for (int pass = 0; pass < 5; pass++) {            /* the first one fills the caches */
        long m0 = avail();
        stop = 0; rounds = 0;
        for (long i = 0; i < n; i++) pthread_create(&t[i], NULL, hammer, (void *)i);
        sleep(3); stop = 1;
        for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
        usleep(300000);
        long lost = m0 - avail();
        printf("     %d threads, %ld clients in 3 s, memory %+ld KB\n", n, rounds, -lost);
        if (pass) { all += rounds; if (lost < least) least = lost; }
    }
    ok(!tfail && all > 50, "clients made and dropped by many threads");
    /* (the whole system's memory: a window opened meanwhile takes some, a leak takes it every time) */
    ok(least < 2048, "without a leak");
    ok(gpus(fd, c, ids) == 0, "the first client still answers");
    close(fd);
    printf(bad ? "FAILED: %d\n" : "all ok\n", bad);
    return bad != 0;
}
