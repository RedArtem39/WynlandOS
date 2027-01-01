/* test-wyn 72: NVIDIA's screen node (nvidia.ko, /dev/dri/card0): a picture, moving, its rate; buffers shared between
   programs, fences, the pointer, giving the screen back. Loads nothing itself. gcc -O2 -static */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/sync_file.h>
#include <linux/dma-buf.h>

static int bad;
static void ok(int good, const char *what) { printf("%s %s\n", good ? "ok  " : "FAIL", what); if (!good) bad++; fflush(stdout); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
#define NV(nr, size) (0xC0000000u | ((uint32_t)(size) << 16) | ('d' << 8) | (0x40 + (nr)))

typedef struct { uint32_t handle, pitch, fb; uint64_t size; uint32_t *px; } Buf;
static uint32_t W, H;
static int buf_make(int fd, Buf *b)
{
    struct drm_mode_create_dumb c = { .width = W, .height = H, .bpp = 32 };
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) { printf("     CREATE_DUMB: %s\n", strerror(errno)); return 0; }
    struct drm_mode_map_dumb m = { .handle = c.handle };
    if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m)) { printf("     MAP_DUMB: %s\n", strerror(errno)); return 0; }
    b->handle = c.handle; b->pitch = c.pitch; b->size = c.size;
    b->px = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
    if (b->px == MAP_FAILED) { printf("     mmap: %s\n", strerror(errno)); return 0; }
    struct drm_mode_fb_cmd2 f = { .width = W, .height = H, .pixel_format = 0x34325258, .handles = { c.handle }, .pitches = { c.pitch } };
    if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &f)) { printf("     ADDFB2: %s\n", strerror(errno)); return 0; }
    b->fb = f.fb_id;
    return 1;
}
static void draw(Buf *b, uint32_t at)
{
    static const uint32_t c[8] = { 0xE0E0E0, 0xD0C020, 0x20B0C0, 0x30A040, 0xB040A0, 0xC03030, 0x3040C0, 0x202020 };
    for (uint32_t y = 0; y < H; y++) {
        uint32_t *p = b->px + (uint64_t)y * (b->pitch / 4);
        for (uint32_t x = 0; x < W; x++) p[x] = c[x * 8 / W];
        if (y >= H * 2 / 5 && y < H * 3 / 5) for (uint32_t x = at; x < at + W / 16 && x < W; x++) p[x] = 0xFFFFFF;
    }
}
/* only the moving square: writing into the card's memory is slow */
static void step(Buf *b, uint32_t was, uint32_t at)
{
    static const uint32_t c[8] = { 0xE0E0E0, 0xD0C020, 0x20B0C0, 0x30A040, 0xB040A0, 0xC03030, 0x3040C0, 0x202020 };
    for (uint32_t y = H * 2 / 5; y < H * 3 / 5; y++) {
        uint32_t *p = b->px + (uint64_t)y * (b->pitch / 4);
        for (uint32_t x = was; x < was + W / 16 && x < W; x++) p[x] = c[x * 8 / W];
        for (uint32_t x = at; x < at + W / 16 && x < W; x++) p[x] = 0xFFFFFF;
    }
}
static int wait_flip(int fd, struct drm_event_vblank *e)
{
    struct pollfd p = { fd, POLLIN, 0 };
    if (poll(&p, 1, 2000) != 1) return 0;
    return read(fd, e, sizeof *e) == (ssize_t)sizeof *e && e->base.type == DRM_EVENT_FLIP_COMPLETE;
}
static void fake(const char *when)
{
    char b[300]; int fd = open("/proc/driver/nvidia/fake", O_RDONLY);
    if (fd < 0) return;
    int n = read(fd, b, sizeof b - 1); close(fd); b[n > 0 ? n : 0] = 0;
    printf("     %s: %s", when, b);
    ok(strncmp(b, "wrong 0 ", 8) == 0, "(the made-up card was asked nothing wrong)");
}

int main(int argc, char **argv)
{
    const int secs = argc > 1 ? atoi(argv[1]) : 4;
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    char name[32] = "", s[200];
    struct stat st;
    struct drm_version v = { .name = name, .name_len = sizeof name - 1 };
    ok(fd >= 0 && ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && !strcmp(name, "nvidia-drm"), "/dev/dri/card0 is nvidia-drm");
    if (strcmp(name, "nvidia-drm")) { printf("     it is \"%s\"\n", name); return 1; }
    ok(fstat(fd, &st) == 0 && st.st_rdev == 226 << 8 && !stat("/dev/dri/renderD128", &st) && st.st_rdev == ((226 << 8) | 128), "the device numbers");
    char ev[300] = ""; int u = open("/sys/dev/char/226:0/device/uevent", O_RDONLY);
    if (u >= 0) { read(u, ev, sizeof ev - 1); close(u); }
    ok(strstr(ev, "DRIVER=nvidia") && strstr(ev, "PCI_ID=10DE:"), "/sys says whose card it is");

    uint32_t conn[16], crtc[8], enc[16];
    struct drm_mode_card_res r = { .count_connectors = 16, .count_crtcs = 8, .count_encoders = 16, .connector_id_ptr = (uintptr_t)conn, .crtc_id_ptr = (uintptr_t)crtc, .encoder_id_ptr = (uintptr_t)enc };
    ok(ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r) == 0 && r.count_connectors && r.count_crtcs, "monitors' sockets and heads");
    static struct drm_mode_modeinfo modes[256];
    struct drm_mode_modeinfo m = { 0 };
    uint32_t use = 0;
    for (uint32_t i = 0; i < r.count_connectors && !use; i++) {
        struct drm_mode_get_connector c = { .connector_id = conn[i] };
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
        printf("     connector %u: kind %u-%u, %s, %u modes, %ux%u mm\n", conn[i], c.connector_type, c.connector_type_id, c.connection == 1 ? "a monitor" : "nothing", c.count_modes, c.mm_width, c.mm_height);
        if (c.connection != 1 || !c.count_modes || c.count_modes > 256) continue;
        c = (struct drm_mode_get_connector){ .connector_id = conn[i], .count_modes = c.count_modes, .modes_ptr = (uintptr_t)modes };
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
        use = conn[i]; m = modes[0];
        for (uint32_t k = 0; k < c.count_modes; k++) if (modes[k].type & DRM_MODE_TYPE_PREFERRED) { m = modes[k]; break; }
    }
    ok(use != 0, "a monitor with modes");
    if (!use) return 1;
    W = m.hdisplay; H = m.vdisplay;
    const double hz = m.clock * 1000.0 / m.htotal / m.vtotal;

    Buf b[2];
    int have = buf_make(fd, &b[0]) && buf_make(fd, &b[1]);
    ok(have, "two frames in the card's memory");
    if (!have) return 1;
    double t = now();
    draw(&b[0], 0); draw(&b[1], 0);
    printf("     drawing by the processor: %.0f MB/s\n", 2.0 * b[0].pitch * H / 1e6 / (now() - t));

    struct drm_mode_crtc c = { .set_connectors_ptr = (uintptr_t)&use, .count_connectors = 1, .crtc_id = crtc[0], .fb_id = b[0].fb, .mode_valid = 1, .mode = m };
    t = now();
    int e = ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &c) ? errno : 0;
    snprintf(s, sizeof s, "the picture is on: %ux%u at %.2f Hz, %.0f ms%s%s", W, H, hz, (now() - t) * 1000, e ? ": " : "", e ? strerror(e) : "");
    ok(!e, s);
    if (e) return 1;

    int n = 0, lost = 0, want = (int)(hz * secs);
    uint32_t at = 0, was[2] = { 0, 0 };
    double worst = 0, last;
    struct drm_event_vblank q = { 0 };
    t = last = now();
    for (; n < want && !lost; n++) {
        Buf *f = &b[(n + 1) & 1];
        at = (uint32_t)((uint64_t)n * 8 % (W - W / 16));
        step(f, was[(n + 1) & 1], at); was[(n + 1) & 1] = at;
        struct drm_mode_crtc_page_flip p = { .crtc_id = crtc[0], .fb_id = f->fb, .flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = 1000 + n };
        if (ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &p)) { printf("     frame %d: %s\n", n, strerror(errno)); lost++; break; }
        if (!wait_flip(fd, &q) || q.user_data != (uint64_t)(1000 + n) || q.crtc_id != crtc[0]) { printf("     frame %d: no word of it\n", n); lost++; break; }
        double x = now(); if (n > 5 && x - last > worst) worst = x - last; last = x;
    }
    double rate = n / (now() - t);
    snprintf(s, sizeof s, "%d frames, %.1f a second (the monitor's %.1f), the longest %.1f ms", n, rate, hz, worst * 1000);
    ok(!lost && rate > hz * 0.9 && rate < hz * 1.1, s);
    /* a second flip before the first is shown */
    struct drm_mode_crtc_page_flip p = { .crtc_id = crtc[0], .fb_id = b[0].fb, .flags = DRM_MODE_PAGE_FLIP_EVENT };
    int a1 = ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &p), a2 = ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &p), a3 = errno;
    ok(!a1 && a2 && a3 == EBUSY && wait_flip(fd, &q), "one frame at a time: the second is told to wait");
    fcntl(fd, F_SETFL, O_NONBLOCK);
    ok(read(fd, &q, sizeof q) < 0 && errno == EAGAIN, "nothing more to read");

    /* a buffer as a file, into another program */
    struct drm_prime_handle h = { .handle = b[0].handle, .flags = DRM_CLOEXEC | DRM_RDWR };
    ok(ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &h) == 0 && lseek(h.fd, 0, SEEK_END) == (off_t)b[0].size, "a buffer as a file, its size");
    b[0].px[0] = 0x12345678; __sync_synchronize();
    int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pid_t kid = fork();
    if (!kid) {
        int f2 = open("/dev/dri/renderD128", O_RDWR);
        char cb[CMSG_SPACE(4)], x; struct iovec io = { &x, 1 }; struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
        recvmsg(sv[1], &mh, 0);
        struct drm_prime_handle g = { .fd = *(int *)CMSG_DATA(CMSG_FIRSTHDR(&mh)) }, g2 = g;
        if (ioctl(f2, DRM_IOCTL_PRIME_FD_TO_HANDLE, &g) || ioctl(f2, DRM_IOCTL_PRIME_FD_TO_HANDLE, &g2)) _exit(1);
        if (g.handle != g2.handle) _exit(2);
        struct { uint32_t handle, type; } id = { g.handle, 9 };
        if (ioctl(f2, NV(0x0e, 8), &id) || id.type != 0) _exit(3);
        struct { uint32_t handle, pad; uint64_t off; } mo = { g.handle, 0, 0 };
        if (ioctl(f2, NV(0x0a, 16), &mo)) _exit(4);
        uint32_t *px = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f2, mo.off);
        if (px == MAP_FAILED || px[0] != 0x12345678) _exit(5);
        px[1] = 0x9ABCDEF0;
        struct drm_mode_card_res no = { 0 };
        if (!ioctl(f2, DRM_IOCTL_MODE_GETRESOURCES, &no)) _exit(6);
        _exit(0);
    }
    char cb[CMSG_SPACE(4)] = { 0 }, x = 0; struct iovec io = { &x, 1 }; struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
    struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(4); *(int *)CMSG_DATA(cm) = h.fd;
    sendmsg(sv[0], &mh, 0);
    int ws = -1; waitpid(kid, &ws, 0); __sync_synchronize();
    snprintf(s, sizeof s, "another program has the same memory by it (%d)", WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
    ok(ws == 0 && b[0].px[1] == 0x9ABCDEF0, s);
    struct dma_buf_export_sync_file xs = { .flags = DMA_BUF_SYNC_READ };
    struct pollfd pf = { .events = POLLIN };
    int xr = ioctl(h.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &xs); pf.fd = xs.fd;
    ok(!xr && poll(&pf, 1, 0) == 1, "nobody draws into it: its fence is done");
    close(xs.fd); close(h.fd);

    /* what the card is */
    struct { uint32_t gpu, mig, index, alloc, kind, gen, sector, syncfd, semsurf; } di = { 0 };
    ok(ioctl(fd, NV(3, sizeof di), &di) == 0 && di.gpu && di.alloc, "GET_DEV_INFO");
    printf("     gpu 0x%x, page kind %u.%u, sync files %u, semaphores %u\n", di.gpu, di.kind, di.gen, di.syncfd, di.semsurf);

    if (!access("/proc/driver/nvidia/fake", R_OK)) {  /* fences: the made-up card's semaphore reaches n after n ms */
        struct { uint64_t index, ptr, size; uint32_t handle, pad; } cx = { 0 };
        ok(ioctl(fd, NV(0x14, sizeof cx), &cx) == 0, "a semaphore's context");
        struct { uint32_t ctx, ms; uint64_t value; int32_t fd; uint32_t pad; } fc = { cx.handle, 0, 300, -1, 0 }, fd2 = fc;
        fd2.value = 100;
        int fr = ioctl(fd, NV(0x15, sizeof fc), &fc) || ioctl(fd, NV(0x15, sizeof fd2), &fd2);
        struct sync_merge_data mg = { .name = "both", .fd2 = fd2.fd };
        fr |= ioctl(fc.fd, SYNC_IOC_MERGE, &mg);
        struct { uint32_t ctx; int32_t fd; uint64_t pre, post; } fw = { cx.handle, mg.fence, 5, 6 };
        fr |= ioctl(fd, NV(0x16, sizeof fw), &fw);
        t = now();
        pf.fd = mg.fence;
        int early = poll(&pf, 1, 50), late = poll(&pf, 1, 2000);
        double took = now() - t;
        snprintf(s, sizeof s, "a fence of two is done with the later one (%.0f ms, 300 asked)", took * 1000);
        ok(!fr && early == 0 && late == 1 && took > 0.2 && took < 0.5, s);
        struct { uint32_t handle, ctx, ms, shared; uint64_t value; } at2 = { b[1].handle, cx.handle, 0, 0, 200 };
        h.handle = b[1].handle;
        fr = ioctl(fd, NV(0x17, sizeof at2), &at2) || ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &h);
        pf.fd = h.fd; early = poll(&pf, 1, 20); late = poll(&pf, 1, 2000);
        ok(!fr && early == 0 && late == 1, "a buffer being drawn into says when it is ready");
        fc.value = 60000;                             /* never comes: closing must not wait for it */
        ok(ioctl(fd, NV(0x15, sizeof fc), &fc) == 0, "a fence that never comes");
        struct drm_gem_close gc = { .handle = cx.handle };
        ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc);
        pf.fd = fc.fd;
        ok(poll(&pf, 1, 500) == 1, "its context closed: done with");
        usleep(50000);
        close(h.fd);
    }
    fake("while shown");

    /* wrong things */
    struct drm_mode_fb_cmd2 wf = { .width = 1 << 20, .height = 1 << 20, .pixel_format = 0x34325258, .handles = { b[0].handle }, .pitches = { 4096 } };
    int w1 = ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &wf);
    p.fb_id = 77; p.flags = 0;
    int w2 = ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &p), w3 = ioctl(fd, NV(0x5f - 0x40, 200), &wf), w4 = ioctl(fd, 0xFFFFFFFFu, 8);
    ok(w1 && w2 && w3 && w4 && mmap(NULL, 1ull << 30, PROT_READ, MAP_SHARED, fd, 1ull << 32) == MAP_FAILED, "wrong calls are refused");
    /* and gone: the screen goes back 3 s later */
    ioctl(fd, DRM_IOCTL_MODE_RMFB, &b[0].fb);
    close(fd);
    ok(b[0].px[1] != 1, "a mapping still there after the file");
    munmap(b[0].px, b[0].size); munmap(b[1].px, b[1].size);
    if (argc > 2) { sleep(4); fake("after"); }
    printf("== %s\n", bad ? "FAILED" : "all ok");
    return bad != 0;
}
