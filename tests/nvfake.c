/*
 * WynlandOS - build/devhost/nvfake.ko: nvidia.ko with a made-up card
 * For QEMU: modules/nvidia/screen.c and gem.c on a display engine that is
 * only this file. It checks what it is asked the way NVIDIA's does, says a
 * frame is shown 16 ms after it was given, and has one monitor.
 * (tools/nvidia.sh fake)
 */
#include "drm.h"
#include <wynland/pmm.h>

struct NvKmsKapiDevice { int own, bufs, surfs, sems, maps, awake; };
struct NvKmsKapiMemory { void *phys; NvU32 pages; int maps; };
struct NvKmsKapiSurface { struct NvKmsKapiMemory *m; NvU32 w, h; };
struct NvKmsKapiSemaphoreSurface { int x; };

static struct NvKmsKapiDevice D;
static void (*g_event)(const struct NvKmsKapiEvent *);
static bool g_on, g_was_surf;
static uint64_t g_due;
static NvU32 g_flips, g_modes, g_moves, g_wrong;
static void wrong(const char *what) { g_wrong++; nv_say("fake: WRONG: %s", what); }

static struct NvKmsKapiDevice *dev(const struct NvKmsKapiAllocateDeviceParams *p) { g_event = p->eventCallback; return &D; }
static void dev_free(struct NvKmsKapiDevice *d) { (void)d; }
static NvBool grab(struct NvKmsKapiDevice *d) { if (d->own) wrong("the screen taken twice"); d->own = 1; return NV_TRUE; }
static void letgo(struct NvKmsKapiDevice *d) { if (!d->own) wrong("the screen let go of twice"); d->own = 0; g_on = g_was_surf = false; }
static NvBool interest(const struct NvKmsKapiDevice *d, const NvU32 m) { (void)d; (void)m; return NV_TRUE; }
static NvBool resources(struct NvKmsKapiDevice *d, struct NvKmsKapiDeviceResourcesInfo *r)
{
    (void)d;
    memset(r, 0, sizeof *r);
    r->numHeads = 4; r->numConnectors = 1;
    r->caps.maxWidthInPixels = r->caps.maxHeightInPixels = 32768; r->caps.maxCursorSizeInPixels = 256;
    r->caps.pitchAlignment = 256; r->caps.hasVideoMemory = 1; r->caps.genericPageKind = 6; r->caps.semsurf.stride = 16;
    return NV_TRUE;
}
static NvBool displays(struct NvKmsKapiDevice *d, NvU32 *n, NvKmsKapiDisplay *id) { (void)d; *n = 1; if (id) id[0] = 0x800; return NV_TRUE; }
static NvBool conn(struct NvKmsKapiDevice *d, NvKmsKapiConnector c, struct NvKmsKapiConnectorInfo *i) { (void)d; (void)c; memset(i, 0, sizeof *i); i->type = NVKMS_CONNECTOR_TYPE_DP; return NV_TRUE; }
static NvBool stat_(struct NvKmsKapiDevice *d, NvKmsKapiDisplay c, struct NvKmsKapiStaticDisplayInfo *i) { (void)d; memset(i, 0, sizeof *i); i->handle = c; i->headMask = 0xF; return NV_TRUE; }
static NvBool dyn(struct NvKmsKapiDevice *d, struct NvKmsKapiDynamicDisplayParams *p) { (void)d; p->connected = 1; p->edid.bufferSize = 128; return NV_TRUE; }
static int mode(struct NvKmsKapiDevice *d, NvKmsKapiDisplay y, NvU32 i, struct NvKmsKapiDisplayMode *m, NvBool *valid, NvBool *best)
{
    static const struct NvKmsKapiDisplayModeTimings t[2] = {
        { 60000, 148500000, 1920, 2008, 2052, 2200, 0, 1080, 1084, 1089, 1125, .widthMM = 600, .heightMM = 340 },
        { 60000, 65000000, 1024, 1048, 1184, 1344, 0, 768, 771, 777, 806 } };
    (void)d; (void)y;
    if (i > 1) return 0;
    m->timings = t[i]; *valid = NV_TRUE; *best = i == 0;
    return 1;
}
static struct NvKmsKapiMemory *mem(struct NvKmsKapiDevice *d, struct NvKmsKapiAllocateMemoryParams *p)
{
    struct NvKmsKapiMemory *m = kmalloc(sizeof *m);
    m->pages = (NvU32)NV_PAGES(p->size); m->maps = 0;
    if (!(m->phys = pmm_alloc_contiguous(m->pages))) { kfree(m); return NULL; }
    d->bufs++;
    return m;
}
static void mem_free(struct NvKmsKapiDevice *d, struct NvKmsKapiMemory *m)
{
    if (m->maps) wrong("a mapped buffer freed");
    for (NvU32 i = 0; i < m->pages; i++) pmm_free_page((char *)m->phys + i * 4096ull);
    kfree(m); d->bufs--;
}
static NvBool map(const struct NvKmsKapiDevice *d, const struct NvKmsKapiMemory *m, NvKmsKapiMappingType t, void **at)
{ (void)d; if (t != NVKMS_KAPI_MAPPING_TYPE_USER) wrong("mapping kind"); ((struct NvKmsKapiMemory *)m)->maps++; D.maps++; *at = m->phys; return NV_TRUE; }
static void unmap(const struct NvKmsKapiDevice *d, const struct NvKmsKapiMemory *m, NvKmsKapiMappingType t, const void *at)
{ (void)d; (void)t; if (at != m->phys) wrong("unmapped elsewhere"); ((struct NvKmsKapiMemory *)m)->maps--; D.maps--; }
static NvBool vid(const struct NvKmsKapiMemory *m) { (void)m; return NV_TRUE; }
static NvBool awake(const struct NvKmsKapiDevice *d) { (void)d; D.awake++; return NV_TRUE; }
static NvBool asleep(const struct NvKmsKapiDevice *d) { (void)d; if (--D.awake < 0) wrong("asleep twice"); return NV_TRUE; }
static struct NvKmsKapiSurface *surf(struct NvKmsKapiDevice *d, struct NvKmsKapiCreateSurfaceParams *p)
{
    if (!p->planes[0].memory || !p->width || !p->height || p->planes[0].pitch < p->width * 4 || p->planes[0].pitch % 256 ||
        (uint64_t)p->planes[0].pitch * p->height > p->planes[0].memory->pages * 4096ull) return NULL;
    struct NvKmsKapiSurface *s = kmalloc(sizeof *s);
    *s = (struct NvKmsKapiSurface){ p->planes[0].memory, p->width, p->height };
    d->surfs++;
    return s;
}
static void surf_free(struct NvKmsKapiDevice *d, struct NvKmsKapiSurface *s) { kfree(s); d->surfs--; }
static NvBool apply(struct NvKmsKapiDevice *d, const struct NvKmsKapiRequestedModeSetConfig *q, struct NvKmsKapiModeSetReplyConfig *r, const NvBool commit)
{
    const struct NvKmsKapiHeadRequestedConfig *c = &q->headRequestedConfig[0];
    const struct NvKmsKapiLayerRequestedConfig *l = &c->layerRequestedConfig[0];
    const bool set = c->flags.activeChanged || c->flags.displaysChanged || c->flags.modeChanged;
    if (!commit || !d->own) wrong("set without having the screen");
    if (q->headsMask != 1) { wrong("another head"); return NV_FALSE; }
    if (l->config.csc.m[0][0] != 0x10000 || c->modeSetConfig.olutFpNormScale != NVKMS_OLUT_FP_NORM_SCALE_DEFAULT) wrong("colours");
    if (set) {
        if (!c->modeSetConfig.bActive || c->modeSetConfig.displays[0] != 0x800 || !c->modeSetConfig.mode.timings.hVisible) { wrong("a mode"); return NV_FALSE; }
        g_modes++;
        sched_sleep_ms(50);
    } else if (!g_on) { wrong("a frame on a dark head"); return NV_FALSE; }
    g_on = true;
    if (l->flags.surfaceChanged) {
        if (!l->config.surface || l->config.surface->w < l->config.srcWidth || l->config.srcWidth != l->config.dstWidth || !l->config.srcHeight) { wrong("a frame"); return NV_FALSE; }
        if (g_due) { r->flipResult = NV_KMS_FLIP_RESULT_IN_PROGRESS; return NV_FALSE; }
        if (g_was_surf) __atomic_store_n(&g_due, timer_get_ms() + 16, __ATOMIC_RELEASE);
        g_was_surf = true;
        g_flips++;
    }
    if (c->cursorRequestedConfig.flags.dstXYChanged) g_moves++;
    return NV_TRUE;
}
/* the semaphore's value is a counter here: a waiter for n is called n ms later */
static struct { NvKmsSemaphoreSurfaceCallbackProc *fn; void *arg; uint64_t due; } g_wait[32];
static Spinlock g_wl = SPINLOCK_INIT("fake waiters");
static struct NvKmsKapiSemaphoreSurface *sem(struct NvKmsKapiDevice *d, NvU64 p, NvU64 n, void **a, void **b)
{ (void)p; (void)n; *a = *b = NULL; d->sems++; return kmalloc(sizeof(struct NvKmsKapiSemaphoreSurface)); }
static void sem_free(struct NvKmsKapiDevice *d, struct NvKmsKapiSemaphoreSurface *s) { d->sems--; kfree(s); }
static NvU32 g_next;
static NvKmsKapiRegisterWaiterResult sem_reg(struct NvKmsKapiDevice *d, struct NvKmsKapiSemaphoreSurface *s, NvKmsSemaphoreSurfaceCallbackProc *fn, void *arg,
                                             NvU64 i, NvU64 v, NvU64 nv, struct NvKmsKapiSemaphoreSurfaceCallback **h)
{
    (void)d; (void)s; (void)i; (void)nv;
    if (!fn) { __atomic_add_fetch(&g_next, 1, __ATOMIC_RELAXED); return NVKMS_KAPI_REG_WAITER_SUCCESS; }
    if (!v) return NVKMS_KAPI_REG_WAITER_ALREADY_SIGNALLED;
    uint64_t f = spin_lock_irqsave(&g_wl);
    int k = 0;
    while (k < 32 && g_wait[k].fn) k++;
    if (k < 32) { g_wait[k].arg = arg; g_wait[k].due = timer_get_ms() + v; g_wait[k].fn = fn; *h = (void *)(uint64_t)(k + 1); }
    spin_unlock_irqrestore(&g_wl, f);
    return k < 32 ? NVKMS_KAPI_REG_WAITER_SUCCESS : NVKMS_KAPI_REG_WAITER_FAILED;
}
static NvBool sem_unreg(struct NvKmsKapiDevice *d, struct NvKmsKapiSemaphoreSurface *s, NvU64 i, NvU64 v, struct NvKmsKapiSemaphoreSurfaceCallback *h)
{
    (void)d; (void)s; (void)i; (void)v;
    uint64_t f = spin_lock_irqsave(&g_wl), k = (uint64_t)h - 1;
    bool had = g_wait[k].fn != NULL;
    g_wait[k].fn = NULL;
    spin_unlock_irqrestore(&g_wl, f);
    return had;
}

static void ticks(void *arg)
{
    (void)arg;
    for (;;) {
        sched_sleep_ms(1);
        const uint64_t now = timer_get_ms();
        if (g_due && now >= g_due) {
            struct NvKmsKapiEvent e = { .type = NVKMS_EVENT_TYPE_FLIP_OCCURRED };
            __atomic_store_n(&g_due, 0, __ATOMIC_RELEASE);
            g_event(&e);
        }
        for (int k = 0; k < 32; k++) {
            uint64_t f = spin_lock_irqsave(&g_wl);
            NvKmsSemaphoreSurfaceCallbackProc *fn = g_wait[k].fn && now >= g_wait[k].due ? g_wait[k].fn : NULL;
            void *a = g_wait[k].arg;
            if (fn) g_wait[k].fn = NULL;
            spin_unlock_irqrestore(&g_wl, f);
            if (fn) fn(a);
        }
    }
}
static int state(char *b, size_t cap)
{
    return nvkms_snprintf(b, cap, "wrong %u own %d buffers %d surfaces %d semaphores %d mapped %d awake %d modes %u frames %u moves %u next %u\n", g_wrong, D.own, D.bufs, D.surfs,
                          D.sems, D.maps, D.awake, g_modes, g_flips, g_moves, g_next);
}
void nv_fake(void);
void nv_fake(void)
{
    static NvGpu g;
    extern bool simpledrm_detach(void);
    extern void simpledrm_attach(void);
    if (simpledrm_detach()) simpledrm_attach();
    g.ready = true; g.bus = 1; g.nv.gpu_id = 0x100; g.nv.pci_info.vendor_id = 0x10DE; g.nv.pci_info.device_id = 0x2D05;
    g_nvgpus = &g;
    nv_kapi = (struct NvKmsKapiFunctionsTable){ .versionString = NV_VERSION, .allocateDevice = dev, .freeDevice = dev_free, .grabOwnership = grab,
        .releaseOwnership = letgo, .declareEventInterest = interest, .getDeviceResourcesInfo = resources, .getDisplays = displays, .getConnectorInfo = conn,
        .getStaticDisplayInfo = stat_, .getDynamicDisplayInfo = dyn, .getDisplayMode = mode, .allocateMemory = mem, .freeMemory = mem_free, .mapMemory = map,
        .unmapMemory = unmap, .isVidmem = vid, .gc6BlockerRefCntInc = awake, .gc6BlockerRefCntDec = asleep, .createSurface = surf, .destroySurface = surf_free,
        .applyModeSetConfig = apply, .importSemaphoreSurface = sem, .freeSemaphoreSurface = sem_free, .registerSemaphoreSurfaceCallback = sem_reg,
        .unregisterSemaphoreSurfaceCallback = sem_unreg };
    moddev_text("/proc/driver/nvidia/fake", state);
    nv_thread(ticks, NULL);
    nv_say("fake: the screen: %s", screen_start() ? "ok" : "FAILED");
}
