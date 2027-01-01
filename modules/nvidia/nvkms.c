/*
 * WynlandOS - nvidia.ko: the display engine's host
 * nv-modeset-kernel.o (NVKMS: monitors, modes, flips) asks for the nvkms_*
 * functions here; programs reach it by /dev/nvidia-modeset, the kernel by
 * its table of functions (nv_kapi).
 */
#include "drm.h"
#include <wynland/kfile.h>
#include <wynland/process.h>
#include <wynland/unix_socket.h>
#include <nv-gpu-info.h>
#include <nvkms.h>
#include <nvidia-modeset-os-interface.h>
#include <nvkms-ioctl.h>

extern VfsFile *kfile_dup_fd(Process *p, uint64_t fd, int64_t *err);

/* One lock over all of NVKMS, as on Linux: its functions are called with it
   held. (Linux has a second one against sleep; the machine does not sleep
   under a card here.) */
static void *g_lock;
static void lock(void) { os_acquire_mutex(g_lock); }
static void unlock(void) { os_release_mutex(g_lock); }

/* ---- small things ---- */

NvBool nvkms_test_fail_alloc_core_channel(enum NvKmsFailAllocCoreChannelMethod m) { (void)m; return NV_FALSE; }
enum NvKmsFrlRateForce nvkms_force_frl_rate(void) { return NVKMS_FRL_RATE_FORCE_NONE; }
NvBool nvkms_conceal_vrr_caps(void) { return NV_FALSE; }
NvBool nvkms_enhanced_pcon_support(void) { return NV_FALSE; }
NvBool nvkms_output_rounding_fix(void) { return NV_TRUE; }
NvBool nvkms_disable_hdmi_frl(void) { return NV_FALSE; }
NvBool nvkms_disable_vrr_memclk_switch(void) { return NV_FALSE; }
NvBool nvkms_hdmi_deepcolor(void) { return NV_TRUE; }
NvU32 nvkms_max_output_color_bpc(void) { return 10; }
NvBool nvkms_opportunistic_display_sync(void) { return NV_TRUE; }
enum NvKmsDebugForceColorSpace nvkms_debug_force_color_space(void) { return NVKMS_DEBUG_FORCE_COLOR_SPACE_NONE; }
NvBool nvkms_enable_overlay_layers(void) { return NV_TRUE; }
NvBool nvkms_opportunistic_flip_sync(void) { return NV_TRUE; }
NvBool nvkms_debug_logging(void) { return NV_FALSE; }
void nvkms_extcon_report_hdmi(NvBool on) { (void)on; }
void nvkms_extcon_report_hdmi_audio(NvBool on) { (void)on; }
NvBool nvkms_allow_write_combining(void) { return NV_TRUE; }
NvBool nvkms_kernel_supports_syncpts(void) { return NV_FALSE; }
NvBool nvkms_syncpt_op(enum NvKmsSyncPtOp op, NvKmsSyncPtOpParams *p) { (void)op; (void)p; return NV_FALSE; }
struct nvkms_backlight_device *nvkms_register_backlight(NvU32 g, NvU32 d, void *p, NvU32 b) { (void)g; (void)d; (void)p; (void)b; return NULL; }
void nvkms_unregister_backlight(struct nvkms_backlight_device *b) { (void)b; }

void *nvkms_alloc(size_t n, NvBool zero)
{
    void *p;
    if (os_alloc_mem(&p, n ? n : 1) != NV_OK) return NULL;
    if (zero) memset(p, 0, n);
    return p;
}
void nvkms_free(void *p, size_t n) { (void)n; if (p) os_free_mem(p); }
void *nvkms_memset(void *p, NvU8 c, size_t n) { return memset(p, c, n); }
void *nvkms_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *nvkms_memmove(void *d, const void *s, size_t n)
{
    if ((uint64_t)d - (uint64_t)s >= n) return memcpy(d, s, n);
    for (size_t i = n; i--; ) ((volatile uint8_t *)d)[i] = ((const uint8_t *)s)[i];
    return d;
}
int nvkms_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    for (; n; n--, x++, y++) if (*x != *y) return *x < *y ? -1 : 1;
    return 0;
}
size_t nvkms_strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int nvkms_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (uint8_t)*a - (uint8_t)*b;
}
NvU64 nvkms_get_usec(void) { return sched_clock_ns() / 1000; }
void nvkms_usleep(NvU64 us)
{
    if (us >= 1000 && !nv_atomic()) os_delay((NvU32)((us + 999) / 1000)); else os_delay_us((NvU32)us);
}
void nvkms_yield(void) { os_schedule(); }
int nvkms_copyin(void *k, NvU64 u, size_t n) { return copy_from_user(k, (void *)u, n) ? -14 : 0; }
int nvkms_copyout(NvU64 u, const void *k, size_t n) { return copy_to_user((void *)u, k, n) ? -14 : 0; }
int nvkms_vsnprintf(char *b, size_t cap, const char *fmt, va_list ap) { return nv_format(b, cap, fmt, ap); }
int nvkms_snprintf(char *b, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = nv_format(b, cap, fmt, ap);
    va_end(ap);
    return n;
}
void nvkms_log(const int level, const char *gpu, const char *msg)
{
    nv_say("modeset: %s%s%s", level == NVKMS_LOG_LEVEL_ERROR ? "ERROR: " : level == NVKMS_LOG_LEVEL_WARN ? "warning: " : "", gpu ? gpu : "", msg);
}

nvkms_sema_handle_t *nvkms_sema_alloc(void) { return os_alloc_semaphore(1); }
void nvkms_sema_free(nvkms_sema_handle_t *s) { os_free_semaphore(s); }
void nvkms_sema_down(nvkms_sema_handle_t *s) { os_acquire_semaphore(s); }
void nvkms_sema_up(nvkms_sema_handle_t *s) { os_release_semaphore(s); }

/* a pointer that is NULL once its owner let go of it, for who still has it */
struct nvkms_ref_ptr { int32_t refs; void *ptr; };
struct nvkms_ref_ptr *nvkms_alloc_ref_ptr(void *ptr)
{
    struct nvkms_ref_ptr *r = kmalloc(sizeof *r);
    if (r) *r = (struct nvkms_ref_ptr){ 1, ptr };
    return r;
}
void nvkms_inc_ref(struct nvkms_ref_ptr *r) { __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED); }
void *nvkms_dec_ref(struct nvkms_ref_ptr *r)
{
    void *p = r->ptr;
    if (!__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL)) kfree(r);
    return p;
}
void nvkms_free_ref_ptr(struct nvkms_ref_ptr *r)
{
    if (!r) return;
    r->ptr = NULL;
    nvkms_dec_ref(r);
}

/* ---- timers: a thread of their own ---- */

struct nvkms_timer_t {
    struct nvkms_timer_t *next;
    uint64_t due;                                     /* ns */
    nvkms_timer_proc_t *proc;
    void *data;
    struct nvkms_ref_ptr *ref;                        /* instead of data; no handle then */
    NvU32 arg;
    enum { SET, RUNS, RAN, DROPPED } state;
};
static struct nvkms_timer_t *g_timers;
static Spinlock g_tlock = SPINLOCK_INIT("nvkms timers");
static WaitQueue g_twq;

static void timer_main(void *arg)
{
    (void)arg;
    uint64_t f = spin_lock_irqsave(&g_tlock);
    for (;;) {
        uint64_t now = sched_clock_ns(), next = now + 1000000000ull;
        struct nvkms_timer_t **p, *t;
        for (p = &g_timers; (t = *p); p = &t->next) {
            if (t->due <= now) break;
            if (t->due < next) next = t->due;
        }
        if (!t) {
            waitqueue_wait_locked_nointr(&g_twq, timer_get_ms() + (next - now + 999999) / 1000000, &g_tlock);
            spin_lock(&g_tlock);
            continue;
        }
        *p = t->next;
        t->state = RUNS;
        spin_unlock_irqrestore(&g_tlock, f);
        {
            NV_CORE();
            lock();
            /* (dropped meanwhile: whoever does so has the lock) */
            if (t->ref) { void *d = nvkms_dec_ref(t->ref); if (d) t->proc(d, t->arg); }
            else if (t->state != DROPPED) t->proc(t->data, t->arg);
            unlock();
        }
        f = spin_lock_irqsave(&g_tlock);
        const bool gone = t->ref || t->state == DROPPED;
        if (!gone) t->state = RAN;
        if (gone) {
            spin_unlock_irqrestore(&g_tlock, f);
            kfree(t);
            f = spin_lock_irqsave(&g_tlock);
        }
    }
}
static struct nvkms_timer_t *timer_new(nvkms_timer_proc_t *proc, void *data, struct nvkms_ref_ptr *ref, NvU32 arg, NvU64 us)
{
    struct nvkms_timer_t *t = kmalloc(sizeof *t);
    if (!t) return NULL;
    *t = (struct nvkms_timer_t){ NULL, sched_clock_ns() + us * 1000, proc, data, ref, arg, SET };
    if (ref) nvkms_inc_ref(ref);
    uint64_t f = spin_lock_irqsave(&g_tlock);
    t->next = g_timers;
    g_timers = t;
    waitqueue_wake_all(&g_twq);
    spin_unlock_irqrestore(&g_tlock, f);
    return t;
}
nvkms_timer_handle_t *nvkms_alloc_timer(nvkms_timer_proc_t *proc, void *data, NvU32 arg, NvU64 us) { return timer_new(proc, data, NULL, arg, us); }
NvBool nvkms_alloc_timer_with_ref_ptr(nvkms_timer_proc_t *proc, struct nvkms_ref_ptr *ref, NvU32 arg, NvU64 us) { return timer_new(proc, NULL, ref, arg, us) != NULL; }
void nvkms_free_timer(nvkms_timer_handle_t *t)
{
    if (!t) return;
    uint64_t f = spin_lock_irqsave(&g_tlock);
    const bool runs = t->state == RUNS;
    if (runs) t->state = DROPPED;                     /* its thread frees it */
    else if (t->state == SET)
        for (struct nvkms_timer_t **p = &g_timers; *p; p = &(*p)->next) if (*p == t) { *p = t->next; break; }
    spin_unlock_irqrestore(&g_tlock, f);
    if (!runs) kfree(t);
}

/* ---- the cards ---- */

void nvkms_call_rm(void *ops) { rm_kernel_rmapi_op(NULL, ops); }
NvU32 nvkms_enumerate_gpus(nv_gpu_info_t *out)
{
    NvU32 n = 0;
    for (NvGpu *g = g_nvgpus; g && n < NV_MAX_GPUS; g = g->next) {
        if (!g->ready) continue;
        memset(&out[n], 0, sizeof out[n]);
        out[n].gpu_id = g->nv.gpu_id;
        out[n].pci_info.domain = g->nv.pci_info.domain;
        out[n].pci_info.bus = g->nv.pci_info.bus;
        out[n].pci_info.slot = g->nv.pci_info.slot;
        out[n].pci_info.function = g->nv.pci_info.function;
        out[n].os_device_ptr = g;
        n++;
    }
    return n;
}
/* (they stay started while the module is there) */
NvBool nvkms_open_gpu(NvU32 id, NvBool aware)
{
    (void)aware;
    for (NvGpu *g = g_nvgpus; g; g = g->next) if (g->ready && !g->lost && g->nv.gpu_id == id) return NV_TRUE;
    return NV_FALSE;
}
void nvkms_close_gpu(NvU32 id, NvBool aware) { (void)id; (void)aware; }

/* ---- who has it open: a program (its file) or the kernel ---- */

struct nvkms_per_open {
    void *data;                                       /* NVKMS's own */
    enum NvKmsClientType type;
    struct NvKmsKapiDevice *device;
    volatile bool events;
    WaitQueue wq;
};
static struct os_work_queue *g_events, *g_closing;

static struct nvkms_per_open *open_common(enum NvKmsClientType type, struct NvKmsKapiDevice *device)
{
    struct nvkms_per_open *o = nvkms_alloc(sizeof *o, NV_TRUE);
    if (!o) return NULL;
    o->type = type;
    o->device = device;
    Thread *t = sched_current();
    lock();
    o->data = nvKmsOpen(t && t->proc ? (NvU32)t->proc->pid : 0, type, o);
    unlock();
    if (o->data) return o;
    nvkms_free(o, sizeof *o);
    return NULL;
}
static void close_common(void *arg)
{
    struct nvkms_per_open *o = arg;
    NV_CORE();
    lock();
    nvKmsClose(o->data);
    unlock();
    nvkms_free(o, sizeof *o);
}

static void kapi_events(void *arg) { nvKmsKapiHandleEventQueueChange(arg); }
void nvkms_event_queue_changed(nvkms_per_open_handle_t *o, NvBool have)
{
    if (o->type == NVKMS_CLIENT_KERNEL_SPACE) {
        if (have) nv_queue(g_events, kapi_events, o->device);
        return;
    }
    o->events = have;
    waitqueue_wake_all(&o->wq);
    waitqueue_wake_all(&g_poll_any_wq);
}

struct nvkms_per_open *nvkms_open_from_kapi(struct NvKmsKapiDevice *device) { return open_common(NVKMS_CLIENT_KERNEL_SPACE, device); }
void nvkms_close_from_kapi(struct nvkms_per_open *o)
{
    os_flush_work_queue(g_events, NV_FALSE);          /* (its events still on their way) */
    close_common(o);
}
NvBool nvkms_ioctl_from_kapi(struct nvkms_per_open *o, NvU32 cmd, void *p, const size_t n)
{
    lock();
    NvBool r = nvKmsIoctl(o->data, cmd, (NvU64)p, n);
    unlock();
    return r;
}
NvBool nvkms_ioctl_from_kapi_try_pmlock(struct nvkms_per_open *o, NvU32 cmd, void *p, const size_t n) { return nvkms_ioctl_from_kapi(o, cmd, p, n); }
void nvkms_lock_pm_from_kapi(void) { }
void nvkms_unlock_pm_from_kapi(void) { }

/* ---- /dev/nvidia-modeset ---- */

static int64_t ms_open(void *dev, void **file)
{
    (void)dev;
    NV_CORE();
    struct nvkms_per_open *o = open_common(NVKMS_CLIENT_USER_SPACE, NULL);
    if (!o) return -1;
    *file = o;
    return 0;
}
static void ms_release(void *file, bool can_sleep) { if (can_sleep || !nv_queue(g_closing, close_common, file)) close_common(file); }
static int64_t ms_ioctl(void *file, uint32_t request, uint64_t arg)
{
    struct NvKmsIoctlParams p;
    if ((request & 0xFF) != NVKMS_IOCTL_CMD || ((request >> 16) & 0x3FFF) != sizeof p) return -25;
    NV_CORE();
    if (copy_from_user(&p, (void *)arg, sizeof p)) return -14;
    lock();
    NvBool ok = nvKmsIoctl(((struct nvkms_per_open *)file)->data, p.cmd, p.address, p.size);
    unlock();
    return ok ? 0 : -1;
}
static uint32_t ms_poll(void *file, WaitQueue **wq)
{
    struct nvkms_per_open *o = file;
    *wq = &o->wq;
    return o->events ? UPOLLIN | 2 /* POLLPRI */ : 0;
}
static const ModDevOps ms_ops = { ms_open, ms_release, ms_ioctl, ms_poll, NULL };

/* another's file by its number, looked at with NVKMS's lock held: a last
   reference ends later */
static VfsFile *file_of(int fd)
{
    int64_t err;
    Thread *t = sched_current();
    VfsFile *v = fd >= 0 && t && t->proc ? kfile_dup_fd(t->proc, (uint64_t)fd, &err) : NULL;
    if (v) __atomic_or_fetch(&v->flags, VFS_F_TEARDOWN, __ATOMIC_RELAXED);
    return v;
}
void *nvkms_get_per_open_data(int fd)
{
    VfsFile *v = file_of(fd);
    if (!v) return NULL;
    struct nvkms_per_open *o = moddev_file(v, &ms_ops);
    void *d = o ? o->data : NULL;
    kfile_close(v);
    return d;
}
NvBool nvkms_fd_is_nvidia_chardev(int fd)
{
    VfsFile *v = file_of(fd);
    if (!v) return NV_FALSE;
    const bool is = v->node.first_cluster == DEV_MODULE && moddev_rdev(v->current_cluster) >> 8 == 195;
    kfile_close(v);
    return is;
}

/* ---- what is plugged in: /proc/driver/nvidia/displays ---- */

struct NvKmsKapiFunctionsTable nv_kapi;

typedef struct { char *b; size_t n, cap; } Out;
static void put(Out *o, const char *fmt, ...)
{
    char l[200];
    va_list ap;
    va_start(ap, fmt);
    nv_format(l, sizeof l, fmt, ap);
    va_end(ap);
    nv_say("%s", l);                                  /* (on the log too: the screen may be gone) */
    for (const char *s = l; *s && o->n + 2 < o->cap; s++) o->b[o->n++] = *s;
    if (o->n + 1 < o->cap) o->b[o->n++] = '\n';
    o->b[o->n] = 0;
}

static void no_event(const struct NvKmsKapiEvent *e) { (void)e; }

static void displays_of(NvGpu *g, Out *o)
{
    struct NvKmsKapiAllocateDeviceParams ap = { .gpuId = g->nv.gpu_id, .migDevice = NO_MIG_DEVICE, .privateData = g, .eventCallback = no_event };
    struct NvKmsKapiDevice *d = nv_kapi.allocateDevice(&ap);
    if (!d) { put(o, "card %u: the display engine did not give a device", g->minor); return; }
    struct { struct NvKmsKapiDeviceResourcesInfo r; struct NvKmsKapiStaticDisplayInfo s; struct NvKmsKapiConnectorInfo c;
             struct NvKmsKapiDynamicDisplayParams p; NvKmsKapiDisplay id[64]; } *x = nvkms_alloc(sizeof *x, NV_TRUE);
    NvU32 n = 0;
    if (x && nv_kapi.getDeviceResourcesInfo(d, &x->r))
        put(o, "card %u: %u heads, %u connectors, up to %ux%u, cursor %u, pitch %u", g->minor, x->r.numHeads, x->r.numConnectors,
            x->r.caps.maxWidthInPixels, x->r.caps.maxHeightInPixels, x->r.caps.maxCursorSizeInPixels, x->r.caps.pitchAlignment);
    if (!x || !nv_kapi.getDisplays(d, &n, NULL) || n > 64 || !nv_kapi.getDisplays(d, &n, x->id)) { put(o, "no list of displays"); n = 0; }
    for (NvU32 i = 0; i < n; i++) {
        memset(&x->p, 0, sizeof x->p);
        x->p.handle = x->id[i];
        if (!nv_kapi.getStaticDisplayInfo(d, x->id[i], &x->s) || !nv_kapi.getConnectorInfo(d, x->s.connectorHandle, &x->c) ||
            !nv_kapi.getDynamicDisplayInfo(d, &x->p)) { put(o, "display 0x%x: no answer", x->id[i]); continue; }
        put(o, "display 0x%x: connector %u, kind %u, heads 0x%x: %s", x->id[i], x->c.physicalIndex, x->c.type, x->s.headMask,
            x->p.connected ? "a monitor" : "nothing");
        if (!x->p.connected) continue;
        const NvU8 *e = x->p.edid.buffer;
        for (int k = 54; x->p.edid.bufferSize >= 128 && k <= 108; k += 18)
            if (!e[k] && !e[k + 1] && e[k + 3] == 0xFC) {
                char name[14] = { 0 };
                for (int j = 0; j < 13 && e[k + 5 + j] >= ' ' && e[k + 5 + j] < 127; j++) name[j] = (char)e[k + 5 + j];
                put(o, "  its name: %s", name);
            }
        for (NvU32 m = 0; m < 200; m++) {
            struct NvKmsKapiDisplayMode mode;
            NvBool valid = NV_FALSE, best = NV_FALSE;
            memset(&mode, 0, sizeof mode);
            if (nv_kapi.getDisplayMode(d, x->id[i], m, &mode, &valid, &best) <= 0) break;
            if (valid && (best || m < 6)) put(o, "  %ux%u, %u.%03u Hz%s", mode.timings.hVisible, mode.timings.vVisible,
                                              mode.timings.refreshRate / 1000, mode.timings.refreshRate % 1000, best ? " (its own)" : "");
        }
    }
    nvkms_free(x, 0);
    nv_kapi.freeDevice(d);
}
static int displays_text(char *b, size_t cap)
{
    static int busy;
    Out o = { b, 0, cap };
    b[0] = 0;
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return 0;
    NV_CORE();
    for (NvGpu *g = g_nvgpus; g; g = g->next) if (g->ready) displays_of(g, &o);
    if (!o.n) put(&o, "no card");
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
    return (int)o.n;
}

bool nvkms_start(void)
{
    if (os_alloc_mutex(&g_lock) != NV_OK || !(g_events = nv_queue_new()) || !(g_closing = nv_queue_new()) || !nv_thread(timer_main, NULL)) return false;
    lock();
    NvBool ok = nvKmsModuleLoad();
    unlock();
    nv_kapi.versionString = NV_VERSION;
    if (!ok || !nvKmsKapiGetFunctionsTableInternal(&nv_kapi)) { nv_say("the display engine did not start"); return false; }
    return moddev_add("/dev/nvidia-modeset", (195u << 8) | 254, &ms_ops, NULL) &&
           moddev_text("/proc/driver/nvidia/displays", displays_text) && screen_start();
}
