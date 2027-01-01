/*
 * WynlandOS - nvidia.ko: /dev/dri/card0 and renderD128
 * What Linux's nvidia-drm gives programs: monitors, modes and frames (the
 * older calls, not the atomic ones: Zerp uses those), and the buffers of
 * gem.c. The display engine underneath is NVKMS, by its functions for the
 * kernel.
 *
 * The pointer is the kernel's, as on the other cards: the mouse's interrupt
 * says where it is, a thread here puts it there.
 */
#include "drm.h"
#include <wynland/process.h>
#include <wynland/mouse.h>
#include <wynland/virtio_gpu.h>
#include <wynland/unix_socket.h>

extern const uint32_t *vgpu_cursor_image(uint32_t *dim, uint32_t *stride);
extern void (*g_cursor_module)(uint32_t x, uint32_t y, int hidden);
extern void gpu_identity(const VgpuPciInfo *pi, const char *driver, const char *link);
extern uint32_t comp_get_width(void), comp_get_height(void);

NvScreen g_scr;
static void *g_lock;
void scr_lock(void) { os_acquire_mutex(g_lock); }
void scr_unlock(void) { os_release_mutex(g_lock); }

/* ---- what there is ---- */

#define MAX_CONN  16
#define MAX_MODES 128
#define CRTC_ID   0x40                                /* + its head */
#define PLANE_ID  0x50
#define ENC_ID    0x60                                /* + the connector's number */
#define CONN_ID   0x70
#define FB_ID     0x1000
enum { PROP_DPMS = 0x20, PROP_EDID, PROP_TYPE, PROP_FORMATS };
#define BLOB_FORMATS 0x30
#define BLOB_EDID    0x100                            /* + the connector's number */

typedef struct { struct NvKmsKapiDisplayMode k; struct drm_mode_modeinfo_u m; } Mode;
typedef struct {
    NvKmsKapiDisplay dpy;
    uint32_t type, type_id, heads;
    bool     there;                                   /* a monitor */
    uint32_t mm_w, mm_h, nmodes, nedid;
    uint64_t asked_ms;
    Mode    *modes;
    uint8_t *edid;
} Conn;
static Conn g_conn[MAX_CONN];
static uint32_t g_nconn;

typedef struct DrmFile {
    bool     render;
    uint64_t id, caps;
    Handles  h;
    /* finished frames, not read yet; under g_ev_lock */
    struct drm_event_vblank_u ev[16];
    uint32_t ev_head, ev_n;
    WaitQueue wq;
} DrmFile;

typedef struct Fb {
    struct Fb *next;
    int32_t  refs;
    uint32_t id, w, h, pitch, handle;
    DrmFile *owner;                                   /* NULL: only shown still */
    Gem     *g;
    struct NvKmsKapiSurface *surf;
} Fb;
static Fb *g_fbs;

/* frames on their way to the monitor: the display engine says when each is
   on it, in order. Under g_ev_lock */
typedef struct { DrmFile *f; uint64_t user, ms; } Flip;
#define MAX_FLIPS 8
typedef struct {
    bool     on;
    uint32_t conn, seq;
    Mode     mode;
    Fb      *fb;
    Flip     q[MAX_FLIPS];
    uint32_t q_head, q_n;
} Head;
static Head g_head[NVKMS_KAPI_MAX_HEADS];
static uint32_t g_nheads;
static Spinlock g_ev_lock = SPINLOCK_INIT("nvidia frames");

static struct NvKmsKapiRequestedModeSetConfig *g_req; /* what is set, all of it; the flags: what changes */
static struct NvKmsKapiModeSetReplyConfig *g_reply;
static bool g_own;                                    /* the screen is ours, not the firmware's text */
static uint64_t g_leave_ms;                           /* nobody shows anything: the text again then */
static WaitQueue g_wake;                              /* screen_main() */

/* ---- monitors ---- */

static uint32_t conn_type(const struct NvKmsKapiConnectorInfo *c, bool internal)
{
    switch (c->type) {
    case NVKMS_CONNECTOR_TYPE_DP:
    case NVKMS_CONNECTOR_TYPE_USBC:
    case NVKMS_CONNECTOR_TYPE_DP_SERIALIZER: return internal ? 14 : 10;
    case NVKMS_CONNECTOR_TYPE_HDMI:  return 11;
    case NVKMS_CONNECTOR_TYPE_DVI_D: return 3;
    case NVKMS_CONNECTOR_TYPE_DVI_I: return 2;
    case NVKMS_CONNECTOR_TYPE_VGA:   return 1;
    case NVKMS_CONNECTOR_TYPE_LVDS:  return 7;
    case NVKMS_CONNECTOR_TYPE_DSI:   return 16;
    default: return 0;
    }
}

static void mode_to_drm(Mode *o, bool best)
{
    const struct NvKmsKapiDisplayModeTimings *t = &o->k.timings;
    struct drm_mode_modeinfo_u *m = &o->m;
    memset(m, 0, sizeof *m);
    m->clock = (t->pixelClockHz + 500) / 1000;
    m->hdisplay = (uint16_t)t->hVisible; m->hsync_start = (uint16_t)t->hSyncStart;
    m->hsync_end = (uint16_t)t->hSyncEnd; m->htotal = (uint16_t)t->hTotal; m->hskew = (uint16_t)t->hSkew;
    m->vdisplay = (uint16_t)t->vVisible; m->vsync_start = (uint16_t)t->vSyncStart;
    m->vsync_end = (uint16_t)t->vSyncEnd; m->vtotal = (uint16_t)t->vTotal;
    m->vrefresh = (t->refreshRate + 500) / 1000;
    m->flags = t->flags.hSyncPos | t->flags.hSyncNeg << 1 | t->flags.vSyncPos << 2 | t->flags.vSyncNeg << 3 |
               t->flags.interlaced << 4 | t->flags.doubleScan << 5;
    m->type = 0x40 | (best ? 0x08 : 0);               /* DRIVER, PREFERRED */
    nvkms_snprintf(m->name, sizeof m->name, "%ux%u", t->hVisible, t->vVisible);
}
/* a mode a program made itself */
static void mode_from_drm(Mode *o, const struct drm_mode_modeinfo_u *m)
{
    memset(o, 0, sizeof *o);
    o->m = *m;
    struct NvKmsKapiDisplayModeTimings *t = &o->k.timings;
    const uint64_t px = (uint64_t)m->htotal * m->vtotal;
    t->pixelClockHz = m->clock * 1000;
    t->refreshRate = px ? (NvU32)((uint64_t)m->clock * 1000000 / px) : 60000;
    t->hVisible = m->hdisplay; t->hSyncStart = m->hsync_start; t->hSyncEnd = m->hsync_end; t->hTotal = m->htotal; t->hSkew = m->hskew;
    t->vVisible = m->vdisplay; t->vSyncStart = m->vsync_start; t->vSyncEnd = m->vsync_end; t->vTotal = m->vtotal;
    t->flags.hSyncPos = m->flags; t->flags.hSyncNeg = m->flags >> 1; t->flags.vSyncPos = m->flags >> 2;
    t->flags.vSyncNeg = m->flags >> 3; t->flags.interlaced = m->flags >> 4; t->flags.doubleScan = m->flags >> 5;
}

/* is something plugged in, and what can it show */
static void conn_ask(Conn *c)
{
    struct NvKmsKapiDynamicDisplayParams *p = nvkms_alloc(sizeof *p, NV_TRUE);
    if (!p) return;
    c->asked_ms = timer_get_ms();
    p->handle = c->dpy;
    c->there = nv_kapi.getDynamicDisplayInfo(g_scr.dev, p) && p->connected;
    c->nmodes = c->nedid = 0;
    if (c->there) {
        if (!c->edid) c->edid = kmalloc(sizeof p->edid.buffer);
        if (!c->modes) c->modes = kmalloc(MAX_MODES * sizeof *c->modes);
        if (c->edid && p->edid.bufferSize <= sizeof p->edid.buffer) memcpy(c->edid, p->edid.buffer, c->nedid = p->edid.bufferSize);
        for (NvU32 i = 0; c->modes && i < 1000 && c->nmodes < MAX_MODES; i++) {
            Mode *m = &c->modes[c->nmodes];
            NvBool valid = NV_FALSE, best = NV_FALSE;
            memset(m, 0, sizeof *m);
            if (nv_kapi.getDisplayMode(g_scr.dev, c->dpy, i, &m->k, &valid, &best) <= 0) break;
            if (!valid) continue;
            mode_to_drm(m, best);
            if (best || !c->nmodes) { c->mm_w = m->k.timings.widthMM; c->mm_h = m->k.timings.heightMM; }
            c->nmodes++;
        }
    }
    nvkms_free(p, sizeof *p);
}

static bool conns_find(void)
{
    NvU32 n = 64;
    struct { struct NvKmsKapiStaticDisplayInfo s; struct NvKmsKapiConnectorInfo c; NvKmsKapiDisplay id[64]; } *x = nvkms_alloc(sizeof *x, NV_TRUE);
    if (!x || !nv_kapi.getDisplays(g_scr.dev, &n, x->id) || n > 64) n = 0;
    for (NvU32 i = 0; i < n && g_nconn < MAX_CONN; i++) {
        if (!nv_kapi.getStaticDisplayInfo(g_scr.dev, x->id[i], &x->s) || !nv_kapi.getConnectorInfo(g_scr.dev, x->s.connectorHandle, &x->c)) continue;
        Conn *c = &g_conn[g_nconn];
        c->dpy = x->id[i];
        c->type = conn_type(&x->c, x->s.internal);
        c->type_id = 1;
        for (uint32_t k = 0; k < g_nconn; k++) if (g_conn[k].type == c->type) c->type_id++;
        c->heads = x->s.headMask & ((1u << g_nheads) - 1);
        g_nconn++;
        conn_ask(c);
        if (c->there) nv_say("drm: connector %u (kind %u-%u): a monitor, %u modes", CONN_ID + g_nconn - 1, c->type, c->type_id, c->nmodes);
    }
    nvkms_free(x, 0);
    return g_nconn != 0;
}

/* ---- finished frames ---- */

/* (g_ev_lock held) */
static void frame_done(DrmFile *f, uint64_t user, uint32_t head)
{
    if (!f || f->ev_n == 16) return;
    const uint64_t us = sched_clock_ns() / 1000;
    f->ev[(f->ev_head + f->ev_n++) % 16] = (struct drm_event_vblank_u){
        .type = 2 /* DRM_EVENT_FLIP_COMPLETE */, .length = sizeof(struct drm_event_vblank_u), .user_data = user,
        .tv_sec = (uint32_t)(us / 1000000), .tv_usec = (uint32_t)(us % 1000000), .sequence = ++g_head[head].seq, .crtc_id = CRTC_ID + head };
    waitqueue_wake_all(&f->wq);
    waitqueue_wake_all(&g_poll_any_wq);
}
static bool flip_next(uint32_t head)
{
    Head *h = &g_head[head];
    if (!h->q_n) return false;
    const Flip p = h->q[h->q_head];
    h->q_head = (h->q_head + 1) % MAX_FLIPS;
    h->q_n--;
    frame_done(p.f, p.user, head);
    return true;
}
static void on_event(const struct NvKmsKapiEvent *e)
{
    if (e->type == NVKMS_EVENT_TYPE_FLIP_OCCURRED && e->u.flipOccurred.head < g_nheads && e->u.flipOccurred.layer == NVKMS_KAPI_LAYER_PRIMARY_IDX) {
        uint64_t f = spin_lock_irqsave(&g_ev_lock);
        flip_next(e->u.flipOccurred.head);
        spin_unlock_irqrestore(&g_ev_lock, f);
        waitqueue_wake_all(&g_wake);
    }
}

/* ---- frames ---- */

static void fb_put(Fb *fb)
{
    if (!fb || --fb->refs) return;
    nv_kapi.destroySurface(g_scr.dev, fb->surf);
    gem_put(fb->g);
    kfree(fb);
}
static Fb *fb_find(uint32_t id)
{
    for (Fb *f = g_fbs; f; f = f->next) if (f->id == id) return f;
    return NULL;
}
static void fb_remove(Fb *fb)
{
    for (Fb **p = &g_fbs; *p; p = &(*p)->next) if (*p == fb) { *p = fb->next; break; }
    fb->owner = NULL;
    fb_put(fb);                                       /* (a head that shows it still has it) */
}

static const struct { uint32_t drm; enum NvKmsSurfaceMemoryFormat nv; } g_formats[] = {
    { 0x34325258, NvKmsSurfaceMemoryFormatX8R8G8B8 },    { 0x34325241, NvKmsSurfaceMemoryFormatA8R8G8B8 },     /* XR24 AR24 */
    { 0x34324258, NvKmsSurfaceMemoryFormatX8B8G8R8 },    { 0x34324241, NvKmsSurfaceMemoryFormatA8B8G8R8 },     /* XB24 AB24 */
    { 0x30334258, NvKmsSurfaceMemoryFormatX2B10G10R10 }, { 0x30334241, NvKmsSurfaceMemoryFormatA2B10G10R10 },  /* XB30 AB30 */
};
#define NFORMATS (sizeof g_formats / sizeof *g_formats)

/* mod: NULL, the memory itself knows how it is laid out */
static struct NvKmsKapiSurface *surface(Gem *g, uint32_t w, uint32_t h, uint32_t pitch, uint32_t offset,
                                        enum NvKmsSurfaceMemoryFormat format, const uint64_t *mod)
{
    struct NvKmsKapiCreateSurfaceParams p = { .width = w, .height = h, .format = format };
    p.planes[0].memory = g->mem;
    p.planes[0].offset = offset;
    p.planes[0].pitch = pitch;
    if (mod) {
        p.explicit_layout = NV_TRUE;
        p.layout = NvKmsSurfaceMemoryLayoutPitch;
        if (*mod) {                                   /* NVIDIA's, blocks, not compressed: what the display reads */
            if (*mod >> 56 != 3 || !(*mod & 0x10) || (*mod >> 23) & 7) return NULL;
            p.layout = NvKmsSurfaceMemoryLayoutBlockLinear;
            p.log2GobsPerBlockY = *mod & 0xF;
        }
    }
    return nv_kapi.createSurface(g_scr.dev, &p);
}
static int64_t fb_add(DrmFile *f, uint32_t w, uint32_t h, uint32_t pitch, uint32_t offset, uint32_t handle, uint32_t format,
                      const uint64_t *mod, uint32_t *id)
{
    static uint32_t last = FB_ID;
    Gem *g = gem_get(&f->h, handle);
    if (!g || !g->mem) return -2;
    unsigned i = 0;
    while (i < NFORMATS && g_formats[i].drm != format) i++;
    if (i == NFORMATS) return -22;
    Fb *fb = kmalloc(sizeof *fb);
    if (!fb) return -12;
    struct NvKmsKapiSurface *s = surface(g, w, h, pitch, offset, g_formats[i].nv, mod);
    if (!s) {
        static int said;
        if (said++ < 4) nv_say("drm: a frame of %ux%u, pitch %u, layout 0x%llx is refused", w, h, pitch, mod ? (unsigned long long)*mod : ~0ull);
        kfree(fb);
        return -22;
    }
    __atomic_add_fetch(&g->refs, 1, __ATOMIC_RELAXED);
    *fb = (Fb){ g_fbs, 1, *id = last++, w, h, pitch, handle, f, g, s };
    g_fbs = fb;
    return 0;
}

/* hand g_req over with these heads' flags; they are clear afterwards */
static int64_t apply(uint32_t head)
{
    struct NvKmsKapiHeadRequestedConfig *c = &g_req->headRequestedConfig[head];
    memset(g_reply, 0, sizeof *g_reply);
    g_req->headsMask = 1u << head;
    __asm__ volatile("sfence" ::: "memory");          /* (what was drawn by the processor is there) */
    const NvBool ok = nv_kapi.applyModeSetConfig(g_scr.dev, g_req, g_reply, NV_TRUE);
    memset(&c->flags, 0, sizeof c->flags);
    memset(&c->cursorRequestedConfig.flags, 0, sizeof c->cursorRequestedConfig.flags);
    memset(&c->layerRequestedConfig[0].flags, 0, sizeof c->layerRequestedConfig[0].flags);
    return ok ? 0 : g_reply->flipResult == NV_KMS_FLIP_RESULT_IN_PROGRESS ? -16 : -22;
}

/* show fb on a head, setting the mode too if `set`. f: gets word of it */
static int64_t show(uint32_t head, Fb *fb, bool set, bool now, DrmFile *f, uint64_t user)
{
    Head *h = &g_head[head];
    struct NvKmsKapiHeadRequestedConfig *c = &g_req->headRequestedConfig[head];
    struct NvKmsKapiLayerRequestedConfig *l = &c->layerRequestedConfig[0];
    const bool tells = h->on && h->fb;                /* (a frame that replaces one: the hardware says when) */
    const uint16_t w = (uint16_t)h->mode.k.timings.hVisible, t = (uint16_t)h->mode.k.timings.vVisible;
    if (fb->w < w || fb->h < t) return -28;           /* -ENOSPC, as Linux */
    c->flags.activeChanged = c->flags.displaysChanged = c->flags.modeChanged = set;
    l->flags.surfaceChanged = NV_TRUE;
    if (set) l->flags.srcXYChanged = l->flags.srcWHChanged = l->flags.dstXYChanged = l->flags.dstWHChanged = l->flags.cscChanged = NV_TRUE;
    l->config.surface = fb->surf;
    l->config.srcWidth = l->config.dstWidth = w;
    l->config.srcHeight = l->config.dstHeight = t;
    l->config.tearing = now;
    l->config.minPresentInterval = now ? 0 : 1;
    uint64_t fl = spin_lock_irqsave(&g_ev_lock);
    if (tells) h->q[(h->q_head + h->q_n++) % MAX_FLIPS] = (Flip){ f, user, timer_get_ms() };
    spin_unlock_irqrestore(&g_ev_lock, fl);
    int64_t r = apply(head);
    fl = spin_lock_irqsave(&g_ev_lock);
    if (r && tells && h->q_n) h->q_n--;
    if (!r && !tells) frame_done(f, user, head);
    spin_unlock_irqrestore(&g_ev_lock, fl);
    if (r) { l->config.surface = h->fb ? h->fb->surf : NULL; return r; }
    fb->refs++;
    fb_put(h->fb);
    h->fb = fb;
    h->on = true;
    g_leave_ms = 0;
    return 0;
}
static uint32_t flips_left(uint32_t head)
{
    uint64_t f = spin_lock_irqsave(&g_ev_lock);
    const uint32_t n = g_head[head].q_n;
    spin_unlock_irqrestore(&g_ev_lock, f);
    return n;
}

static void flips_wait(uint32_t head) { for (int k = 0; k < 100 && flips_left(head); k++) sched_sleep_ms(1); }

/* what is shown is nobody's any more. It stays for a moment: the next
   program (the session after the login screen) then takes over without the
   monitor going dark */
static void leave_soon(void)
{
    g_leave_ms = timer_get_ms() + 3000;
    waitqueue_wake_all(&g_wake);
}

static void req_reset(void)
{
    memset(g_req, 0, sizeof *g_req);
    for (uint32_t i = 0; i < NVKMS_KAPI_MAX_HEADS; i++) {
        struct NvKmsKapiHeadRequestedConfig *c = &g_req->headRequestedConfig[i];
        c->modeSetConfig.olutFpNormScale = NVKMS_OLUT_FP_NORM_SCALE_DEFAULT;
        c->modeSetConfig.colorFormat = NV_KMS_DPY_ATTRIBUTE_REQUESTED_COLOR_FORMAT_UNKNOWN;
        for (int k = 0; k < NVKMS_KAPI_LAYER_MAX; k++) c->layerRequestedConfig[k].config.csc = NVKMS_IDENTITY_CSC_MATRIX;
        c->layerRequestedConfig[0].config.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE;
        c->layerRequestedConfig[0].config.minPresentInterval = 1;
        c->cursorRequestedConfig.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_PREMULT_ALPHA;
    }
}

/* nobody shows anything any more: the firmware's framebuffer comes back
   (NVKMS keeps it for that), with the kernel's text or what draws into it */
static void leave(void)
{
    g_leave_ms = 0;
    if (!g_own) return;
    __atomic_store_n(&g_cursor_module, NULL, __ATOMIC_RELEASE);
    nv_kapi.releaseOwnership(g_scr.dev);
    g_own = false;
    req_reset();
    for (uint32_t i = 0; i < g_nheads; i++) {
        Head *h = &g_head[i];
        uint64_t f = spin_lock_irqsave(&g_ev_lock);
        while (flip_next(i)) { }
        spin_unlock_irqrestore(&g_ev_lock, f);
        fb_put(h->fb);
        h->fb = NULL;
        h->on = false;
    }
    mouse_set_bounds(comp_get_width(), comp_get_height());
    nv_say("drm: the screen is the firmware's again");
}

static void pointer_at(uint32_t x, uint32_t y, int hidden);
static int64_t set_crtc(DrmFile *f, const struct drm_mode_crtc_u *p)
{
    const uint32_t head = p->crtc_id - CRTC_ID;
    if (p->crtc_id < CRTC_ID || head >= g_nheads) return -2;
    Head *h = &g_head[head];
    if (!p->fb_id || !p->mode_valid) {                /* off: soon, unless somebody else shows something first */
        if (h->on) leave_soon();
        return 0;
    }
    Fb *fb = fb_find(p->fb_id);
    uint32_t id;
    if (!fb || fb->owner != f) return -2;
    if (p->x || p->y || p->count_connectors != 1) return -22;
    if (copy_from_user(&id, (void *)p->set_connectors_ptr, 4)) return -14;
    if (id < CONN_ID || id - CONN_ID >= g_nconn) return -2;
    Conn *c = &g_conn[id - CONN_ID];
    if (!(c->heads >> head & 1)) return -22;
    Mode m;
    uint32_t i = 0;
    while (i < c->nmodes && __builtin_memcmp(&c->modes[i].m, &p->mode, 28)) i++;    /* (up to the timings' end and the rate) */
    if (i < c->nmodes) m = c->modes[i]; else mode_from_drm(&m, &p->mode);
    const bool set = !h->on || h->conn != id - CONN_ID || __builtin_memcmp(&h->mode.k.timings, &m.k.timings, sizeof m.k.timings);
    if (!g_own) {
        if (!nv_kapi.grabOwnership(g_scr.dev)) { nv_say("drm: the display engine does not give us the screen"); return -13; }
        g_own = true;
    }
    flips_wait(head);
    const Mode was = h->mode;
    struct NvKmsKapiHeadModeSetConfig *q = &g_req->headRequestedConfig[head].modeSetConfig;
    h->mode = m;
    h->conn = id - CONN_ID;
    q->bActive = NV_TRUE;
    q->numDisplays = 1;
    q->displays[0] = c->dpy;
    q->mode = m.k;
    const uint64_t t0 = timer_get_ms();
    int64_t r = show(head, fb, set, false, NULL, 0);
    if (set) nv_say("drm: head %u: %ux%u, %u.%03u Hz: %s, %u ms", head, m.k.timings.hVisible, m.k.timings.vVisible,
                    m.k.timings.refreshRate / 1000, m.k.timings.refreshRate % 1000, r ? "refused" : "set", (NvU32)(timer_get_ms() - t0));
    if (r) {
        h->mode = was;
        q->mode = was.k;
        if (!h->on) { q->bActive = NV_FALSE; q->numDisplays = 0; g_leave_ms = timer_get_ms() + 1; waitqueue_wake_all(&g_wake); }
        return r;
    }
    flips_wait(head);                                 /* (this call says it is shown by coming back) */
    if (set) mouse_set_bounds(m.k.timings.hVisible, m.k.timings.vVisible);
    __atomic_store_n(&g_cursor_module, pointer_at, __ATOMIC_RELEASE);
    pointer_at((uint32_t)mouse_get_x(), (uint32_t)mouse_get_y(), -1);
    return 0;
}

static int64_t page_flip(DrmFile *f, const struct drm_mode_crtc_page_flip_u *p)
{
    const uint32_t head = p->crtc_id - CRTC_ID;
    if (p->crtc_id < CRTC_ID || head >= g_nheads) return -2;
    Fb *fb = fb_find(p->fb_id);
    if (!fb || fb->owner != f) return -2;
    if (!g_head[head].on || flips_left(head)) return -16;
    return show(head, fb, false, (p->flags & 2) != 0, p->flags & 1 ? f : NULL, p->user_data);
}

/* ---- the pointer, and frames nobody hears of ---- */

static volatile uint64_t g_ptr;                       /* x | y << 32 */
static volatile bool g_ptr_hidden, g_ptr_moved;
static Gem *g_ptr_mem;
static struct NvKmsKapiSurface *g_ptr_surf;

/* from the mouse's interrupt */
static void pointer_at(uint32_t x, uint32_t y, int hidden)
{
    if (hidden >= 0) g_ptr_hidden = hidden;
    g_ptr = x | (uint64_t)y << 32;
    __atomic_store_n(&g_ptr_moved, true, __ATOMIC_RELEASE);
    waitqueue_wake_all(&g_wake);
}
static bool pointer_make(void)
{
    enum { N = 64 };
    uint32_t dim, stride;
    const uint32_t *px = vgpu_cursor_image(&dim, &stride);
    if (!(g_ptr_mem = gem_alloc(N * N * 4, true, true, true, NULL, false)) || !gem_bar(g_ptr_mem) || !g_ptr_mem->bar) return false;
    volatile uint32_t *to = nv_vmap(NULL, g_ptr_mem->bar, NV_PAGES(N * N * 4), NV_MEMORY_WRITECOMBINED);
    if (!to) return false;
    for (uint32_t y = 0; y < N; y++) for (uint32_t x = 0; x < N; x++) {
        const uint32_t c = x < dim && y < dim ? px[y * stride + x] : 0, a = c >> 24;
        /* (the display wants the colours times the alpha) */
        to[y * N + x] = a << 24 | (c >> 16 & 0xFF) * a / 255 << 16 | (c >> 8 & 0xFF) * a / 255 << 8 | (c & 0xFF) * a / 255;
    }
    __asm__ volatile("sfence" ::: "memory");
    nv_vunmap((void *)to);
    const uint64_t linear = 0;
    return (g_ptr_surf = surface(g_ptr_mem, N, N, N * 4, 0, NvKmsSurfaceMemoryFormatA8R8G8B8, &linear)) != NULL;
}
/* (with the lock) one screen: where it is on several, the kernel does not know */
static void pointer_put(void)
{
    static bool tried;
    uint32_t head = 0;
    while (head < g_nheads && !g_head[head].on) head++;
    if (head == g_nheads) return;
    if (!tried) { tried = true; if (!pointer_make()) nv_say("drm: no pointer on the screen"); }
    __atomic_store_n(&g_ptr_moved, false, __ATOMIC_SEQ_CST);
    struct NvKmsKapiCursorRequestedConfig *c = &g_req->headRequestedConfig[head].cursorRequestedConfig;
    struct NvKmsKapiSurface *s = g_ptr_hidden ? NULL : g_ptr_surf;
    const uint64_t at = g_ptr;
    c->flags.surfaceChanged = c->surface != s;
    c->flags.dstXYChanged = NV_TRUE;
    struct NvKmsKapiSurface *was = c->surface;
    c->surface = s;
    c->dstX = (NvS16)(uint32_t)at;
    c->dstY = (NvS16)(at >> 32);
    static int said;
    int64_t r = apply(head);
    if (!r) return;
    c->surface = was;                                 /* (again in a moment) */
    if (r == -16) g_ptr_moved = true;
    else if (said++ < 3) nv_say("drm: the pointer is refused");
}

static void screen_main(void *arg)
{
    (void)arg;
    for (;;) {
        if (!g_ptr_moved) waitqueue_wait_ms_nointr(&g_wake, timer_get_ms() + (g_own ? 100 : 1000), 0, false);
        NV_CORE();
        const uint64_t now = timer_get_ms();
        if (g_own && g_ptr_moved) {
            scr_lock();
            if (g_own) pointer_put();
            scr_unlock();
            sched_sleep_ms(1);                        /* (a mouse says more than a screen shows) */
        }
        if (g_leave_ms && now >= g_leave_ms) {
            scr_lock();
            if (g_leave_ms) leave();
            scr_unlock();
        }
        static uint64_t reaped;
        if (now > reaped + 1000) { reaped = now; scr_lock(); gem_reap(); scr_unlock(); }
        for (uint32_t i = 0; i < g_nheads; i++) {
            static int said;
            uint64_t f = spin_lock_irqsave(&g_ev_lock);
            const Head *h = &g_head[i];
            const bool lost = h->q_n && now > h->q[h->q_head].ms + 1000 && flip_next(i);
            spin_unlock_irqrestore(&g_ev_lock, f);
            if (lost && said++ < 5) nv_say("drm: head %u did not say a frame is shown", i);
        }
    }
}

/* ---- the calls ---- */

static int64_t put(uint64_t to, const void *from, uint64_t n) { return n && copy_to_user((void *)to, from, n) ? -14 : 0; }
/* a list the caller has room for *n of: it, if there is room for all, and how many there are */
static int64_t put_list(uint64_t to, uint32_t *n, const uint32_t *list, uint32_t have)
{
    const bool fits = *n >= have;
    *n = have;
    return fits ? put(to, list, have * 4) : 0;
}
static int64_t put_text(uint64_t to, uint64_t *n, const char *s)
{
    uint64_t have = 0;
    while (s[have]) have++;
    const uint64_t room = *n;
    *n = have;
    return to ? put(to, s, room < have ? room : have) : 0;
}

static uint32_t formats_blob(uint8_t *b)              /* struct drm_format_modifier_blob */
{
    uint32_t *w = (uint32_t *)b;
    const uint32_t mods = 32 + ((NFORMATS * 4 + 7) & ~7u);
    memset(b, 0, mods + 7 * 24);
    w[0] = 1; w[2] = NFORMATS; w[3] = 32; w[4] = 7; w[5] = mods;
    for (unsigned i = 0; i < NFORMATS; i++) w[8 + i] = g_formats[i].drm;
    for (uint64_t i = 0; i < 7; i++) {
        uint64_t *m = (uint64_t *)(b + mods + i * 24);
        m[0] = (1u << NFORMATS) - 1;
        /* DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, gen, kind, 5 - i); the last: linear */
        m[2] = i == 6 ? 0 : 3ull << 56 | 0x10 | (5 - i) | (uint64_t)g_scr.res.caps.genericPageKind << 12 | (uint64_t)g_scr.page_gen << 20 | 1 << 22;
    }
    return mods + 7 * 24;
}
struct get_blob_u { uint32_t id, length; uint64_t data; };
struct get_prop_u { uint64_t values, enums; uint32_t id, flags; char name[32]; uint32_t nvalues, nenums; };
struct get_plane_u { uint32_t id, crtc, fb, heads, gamma, nformats; uint64_t formats; };

static int64_t get_blob(struct get_blob_u *p)
{
    uint8_t b[256];
    const void *from = b;
    uint32_t n;
    if (p->id == BLOB_FORMATS) n = formats_blob(b);
    else if (p->id >= BLOB_EDID && p->id - BLOB_EDID < g_nconn && g_conn[p->id - BLOB_EDID].nedid) {
        from = g_conn[p->id - BLOB_EDID].edid;
        n = g_conn[p->id - BLOB_EDID].nedid;
    } else return -2;
    const bool fits = p->length >= n;
    p->length = n;
    return fits ? put(p->data, from, n) : 0;
}
static int64_t get_prop(struct get_prop_u *p)
{
    static const struct { const char *name; uint32_t flags, n; const char *e[4]; } k[] = {
        { "DPMS", 8, 4, { "On", "Standby", "Suspend", "Off" } }, { "EDID", 0x14, 0, { 0 } },
        { "type", 0xC, 3, { "Overlay", "Primary", "Cursor" } },  { "IN_FORMATS", 0x14, 0, { 0 } },
    };
    if (p->id < PROP_DPMS || p->id > PROP_FORMATS) return -2;
    const uint32_t i = p->id - PROP_DPMS, n = k[i].n;
    p->flags = k[i].flags;
    memset(p->name, 0, sizeof p->name);
    for (int c = 0; k[i].name[c]; c++) p->name[c] = k[i].name[c];
    const bool v = p->nvalues >= n, e = p->nenums >= n;
    for (uint64_t q = 0; q < n; q++) {
        struct { uint64_t value; char name[32]; } one = { .value = q };
        for (int c = 0; k[i].e[q][c]; c++) one.name[c] = k[i].e[q][c];
        if ((v && put(p->values + q * 8, &q, 8)) || (e && put(p->enums + q * sizeof one, &one, sizeof one))) return -14;
    }
    p->nvalues = p->nenums = n;
    return 0;
}
static int64_t obj_props(uint32_t obj, uint64_t ids, uint64_t values, uint32_t *n)
{
    uint32_t id[2], have = 0;
    uint64_t v[2];
    if (obj >= CONN_ID && obj - CONN_ID < g_nconn) {
        id[have] = PROP_DPMS; v[have++] = 0;
        if (g_conn[obj - CONN_ID].nedid) { id[have] = PROP_EDID; v[have++] = BLOB_EDID + obj - CONN_ID; }
    } else if (obj >= PLANE_ID && obj - PLANE_ID < g_nheads) {
        id[have] = PROP_TYPE; v[have++] = 1;
        id[have] = PROP_FORMATS; v[have++] = BLOB_FORMATS;
    } else if (obj < CRTC_ID || obj - CRTC_ID >= g_nheads) return -2;
    const bool fits = *n >= have;
    *n = have;
    return fits && (put(ids, id, have * 4) || put(values, v, have * 8)) ? -14 : 0;
}

static int64_t resources(struct drm_mode_card_res_u *p)
{
    uint32_t crtc[NVKMS_KAPI_MAX_HEADS], conn[MAX_CONN], enc[MAX_CONN];
    for (uint32_t i = 0; i < g_nheads; i++) crtc[i] = CRTC_ID + i;
    for (uint32_t i = 0; i < g_nconn; i++) { conn[i] = CONN_ID + i; enc[i] = ENC_ID + i; }
    p->count_fbs = 0;
    p->min_width = g_scr.res.caps.minWidthInPixels; p->max_width = g_scr.res.caps.maxWidthInPixels;
    p->min_height = g_scr.res.caps.minHeightInPixels; p->max_height = g_scr.res.caps.maxHeightInPixels;
    return put_list(p->crtc_id_ptr, &p->count_crtcs, crtc, g_nheads) || put_list(p->connector_id_ptr, &p->count_connectors, conn, g_nconn) ||
           put_list(p->encoder_id_ptr, &p->count_encoders, enc, g_nconn) ? -14 : 0;
}
static uint32_t crtc_of(uint32_t conn)
{
    for (uint32_t i = 0; i < g_nheads; i++) if (g_head[i].on && g_head[i].conn == conn) return CRTC_ID + i;
    return 0;
}
static int64_t connector(struct drm_mode_get_connector_u *p)
{
    const uint32_t i = p->connector_id - CONN_ID;
    if (p->connector_id < CONN_ID || i >= g_nconn) return -2;
    Conn *c = &g_conn[i];
    if (!p->count_modes && timer_get_ms() - c->asked_ms > 2000 && !crtc_of(i)) conn_ask(c);      /* (as Linux: a first call looks again) */
    const bool fits = p->count_modes >= c->nmodes;
    p->count_modes = c->nmodes;
    for (uint32_t k = 0; fits && k < c->nmodes; k++)
        if (put(p->modes_ptr + k * sizeof c->modes[k].m, &c->modes[k].m, sizeof c->modes[k].m)) return -14;
    const uint32_t enc = ENC_ID + i;
    p->encoder_id = crtc_of(i) ? enc : 0;
    p->connector_type = c->type;
    p->connector_type_id = c->type_id;
    p->connection = c->there ? 1 : 2;
    p->mm_width = c->mm_w;
    p->mm_height = c->mm_h;
    p->subpixel = 1;                                  /* unknown */
    p->pad = 0;
    return put_list(p->encoders_ptr, &p->count_encoders, &enc, 1) ? -14 : obj_props(p->connector_id, p->props_ptr, p->prop_values_ptr, &p->count_props);
}

/* the display engine's calls for a program that has its own way to it: this
   one lets it */
static int64_t permission(uint32_t nr, void *b)
{
    if (nr == DRM_NVIDIA_GRANT_PERMISSIONS) {
        const struct drm_nvidia_grant_permissions_params *p = b;
        NvBool ok = p->type == NV_DRM_PERMISSIONS_TYPE_SUB_OWNER ? nv_kapi.grantSubOwnership(p->fd, g_scr.dev)
                  : p->type == NV_DRM_PERMISSIONS_TYPE_MODESET ? nv_kapi.grantPermissions(p->fd, g_scr.dev, 0, p->dpyId) : NV_FALSE;
        return ok ? 0 : -22;
    }
    const struct drm_nvidia_revoke_permissions_params *p = b;
    NvBool ok = p->type == NV_DRM_PERMISSIONS_TYPE_SUB_OWNER ? nv_kapi.revokeSubOwnership(g_scr.dev)
              : p->type == NV_DRM_PERMISSIONS_TYPE_MODESET ? nv_kapi.revokePermissions(g_scr.dev, 0, p->dpyId) : NV_FALSE;
    return ok ? 0 : -22;
}

/* (with the lock; b: the call's structure, zeroes after its end) */
static int64_t call(DrmFile *f, uint32_t nr, void *b)
{
    if (f->render && nr >= 0xA0 && nr < 0xBF && nr != 0xB2 && nr != 0xB3 && nr != 0xB4) return -13;
    if (nr >= 0x40 && nr < 0xA0) {
        switch (nr -= 0x40) {
        case DRM_NVIDIA_GET_DEV_INFO: {
            struct drm_nvidia_get_dev_info_params *p = b;
            *p = (struct drm_nvidia_get_dev_info_params){ .gpu_id = g_scr.gpu->nv.gpu_id, .supports_alloc = 1,
                .generic_page_kind = g_scr.res.caps.genericPageKind, .page_kind_generation = g_scr.page_gen, .sector_layout = 1,
                .supports_sync_fd = g_scr.res.caps.semsurf.stride != 0, .supports_semsurf = g_scr.res.caps.semsurf.stride != 0 };
            return 0;
        }
        case DRM_NVIDIA_FENCE_SUPPORTED:
        case DRM_NVIDIA_DMABUF_SUPPORTED: return 0;
        case DRM_NVIDIA_GET_CLIENT_CAPABILITY: {
            struct drm_nvidia_get_client_capability_params *p = b;
            if (f->render) return -13;
            if (p->capability < 1 || p->capability > 3) return -22;
            p->value = f->caps >> p->capability & 1;
            return 0;
        }
        case DRM_NVIDIA_GET_DPY_ID_FOR_CONNECTOR_ID: {
            struct drm_nvidia_get_dpy_id_for_connector_id_params *p = b;
            if (p->connectorId < CONN_ID || p->connectorId - CONN_ID >= g_nconn) return -22;
            p->dpyId = g_conn[p->connectorId - CONN_ID].dpy;
            return 0;
        }
        case DRM_NVIDIA_GET_CONNECTOR_ID_FOR_DPY_ID: {
            struct drm_nvidia_get_connector_id_for_dpy_id_params *p = b;
            for (uint32_t i = 0; i < g_nconn; i++) if (g_conn[i].dpy == p->dpyId) { p->connectorId = CONN_ID + i; return 0; }
            return -22;
        }
        case DRM_NVIDIA_GRANT_PERMISSIONS:
        case DRM_NVIDIA_REVOKE_PERMISSIONS: return f->render ? -13 : permission(nr, b);
        case DRM_NVIDIA_GET_DRM_FILE_UNIQUE_ID: ((struct drm_nvidia_get_drm_file_unique_id_params *)b)->id = f->id; return 0;
        default: return gem_call(&f->h, nr, b);
        }
    }
    switch (nr) {
    case 0x00: {                                      /* VERSION */
        struct drm_version_u *p = b;
        p->version_major = p->version_minor = p->version_patchlevel = 0;
        return put_text(p->name, &p->name_len, "nvidia-drm") || put_text(p->date, &p->date_len, "20160202") ||
               put_text(p->desc, &p->desc_len, "NVIDIA DRM driver") ? -14 : 0;
    }
    case 0x01: {                                      /* GET_UNIQUE */
        struct { uint64_t n, at; } *p = b;
        char s[24];
        nvkms_snprintf(s, sizeof s, "pci:0000:%02x:%02x.%u", g_scr.gpu->bus, g_scr.gpu->slot, g_scr.gpu->func);
        return put_text(p->at, &p->n, s);
    }
    case 0x02: *(uint32_t *)b = 1; return 0;          /* GET_MAGIC: anybody may what only one may on Linux */
    case 0x11: case 0x1E: case 0x1F: return 0;        /* AUTH_MAGIC, SET_MASTER, DROP_MASTER */
    case 0x09: return gem_close(&f->h, *(uint32_t *)b);
    case 0x0C: {                                      /* GET_CAP */
        struct drm_get_cap_u *p = b;
        switch (p->capability) {
        case 0x1: case 0x4: case 0x6: case 0x10: case 0x12: p->value = 1; break;   /* DUMB_BUFFER, PREFER_SHADOW, TIMESTAMP_MONOTONIC, ADDFB2_MODIFIERS, CRTC_IN_VBLANK_EVENT */
        case 0x3: p->value = 24; break;
        case 0x5: p->value = 3; break;                /* PRIME: import, export */
        case 0x8: case 0x9: p->value = g_scr.res.caps.maxCursorSizeInPixels; break;
        default: p->value = 0;
        }
        return 0;
    }
    case 0x0D: {                                      /* SET_CLIENT_CAP: planes with a type; the atomic calls are not there */
        const struct drm_set_client_cap_u *p = b;
        if (p->capability != 2) return -95;
        f->caps = (f->caps & ~4ull) | (p->value ? 4 : 0);
        return 0;
    }
    case 0x2D: return gem_to_fd(&f->h, b);
    case 0x2E: return gem_from_fd(&f->h, b);
    case 0xA0: return resources(b);
    case 0xA1: {                                      /* GETCRTC */
        struct drm_mode_crtc_u *p = b;
        if (p->crtc_id < CRTC_ID || p->crtc_id - CRTC_ID >= g_nheads) return -2;
        const Head *h = &g_head[p->crtc_id - CRTC_ID];
        p->x = p->y = p->gamma_size = 0;
        p->mode_valid = h->on;
        p->fb_id = h->on && h->fb->owner ? h->fb->id : 0;
        if (h->on) p->mode = h->mode.m; else memset(&p->mode, 0, sizeof p->mode);
        return 0;
    }
    case 0xA2: return set_crtc(f, b);
    case 0xA6: {                                      /* GETENCODER */
        struct drm_mode_get_encoder_u *p = b;
        const uint32_t i = p->encoder_id - ENC_ID;
        if (p->encoder_id < ENC_ID || i >= g_nconn) return -2;
        p->encoder_type = 2;                          /* TMDS */
        p->crtc_id = crtc_of(i);
        p->possible_crtcs = g_conn[i].heads;
        p->possible_clones = 0;
        return 0;
    }
    case 0xA7: return connector(b);
    case 0xAA: return get_prop(b);
    case 0xAB: case 0xBA: return 0;                   /* SETPROPERTY: only DPMS could be, and the screen stays on */
    case 0xAC: return get_blob(b);
    case 0xAE: {                                      /* ADDFB */
        struct drm_mode_fb_cmd_u *p = b;
        if (p->bpp != 32 || (p->depth != 24 && p->depth != 32)) return -22;
        return fb_add(f, p->width, p->height, p->pitch, 0, p->handle, g_formats[p->depth == 32].drm, NULL, &p->fb_id);
    }
    case 0xB8: {                                      /* ADDFB2 */
        struct drm_mode_fb_cmd2_u *p = b;
        return fb_add(f, p->width, p->height, p->pitches[0], p->offsets[0], p->handles[0], p->pixel_format,
                      p->flags & 2 ? &p->modifier[0] : NULL, &p->fb_id);
    }
    case 0xAF: case 0xD0: {                           /* RMFB, CLOSEFB */
        Fb *fb = fb_find(*(uint32_t *)b);
        if (!fb || fb->owner != f) return -2;
        for (uint32_t i = 0; i < g_nheads; i++) if (g_head[i].fb == fb) leave_soon();
        fb_remove(fb);
        return 0;
    }
    case 0xB0: return page_flip(f, b);
    case 0xB1: return 0;                              /* DIRTYFB: the display reads the memory itself */
    case 0xB2: {                                      /* CREATE_DUMB */
        struct drm_mode_create_dumb_u *p = b;
        if (!p->width || !p->height || p->width > 16384 || p->height > 16384 || !p->bpp || p->bpp > 32) return -22;
        const uint32_t a = g_scr.res.caps.pitchAlignment ? g_scr.res.caps.pitchAlignment : 256;
        p->pitch = (p->width * ((p->bpp + 7) / 8) + a - 1) / a * a;
        p->size = ((uint64_t)p->pitch * p->height + 4095) & ~4095ull;
        return gem_add(&f->h, gem_alloc(p->size, true, true, true, NULL, false), &p->handle);
    }
    case 0xB3: {                                      /* MAP_DUMB */
        struct drm_mode_map_dumb_u *p = b;
        Gem *g = gem_get(&f->h, p->handle);
        if (!g || !g->mem) return -2;
        p->offset = (uint64_t)g->no << 32;
        return 0;
    }
    case 0xB4: return gem_close(&f->h, *(uint32_t *)b);
    case 0xB5: {                                      /* GETPLANERESOURCES */
        struct drm_mode_get_plane_res_u *p = b;
        uint32_t id[NVKMS_KAPI_MAX_HEADS];
        for (uint32_t i = 0; i < g_nheads; i++) id[i] = PLANE_ID + i;
        return put_list(p->plane_id_ptr, &p->count_planes, id, f->caps & 4 ? g_nheads : 0);
    }
    case 0xB6: {                                      /* GETPLANE */
        struct get_plane_u *p = b;
        const uint32_t i = p->id - PLANE_ID;
        uint32_t fmt[NFORMATS];
        if (p->id < PLANE_ID || i >= g_nheads) return -2;
        for (unsigned k = 0; k < NFORMATS; k++) fmt[k] = g_formats[k].drm;
        const Head *h = &g_head[i];
        p->crtc = h->on ? CRTC_ID + i : 0;
        p->fb = h->on && h->fb->owner ? h->fb->id : 0;
        p->heads = 1u << i;
        p->gamma = 0;
        return put_list(p->formats, &p->nformats, fmt, NFORMATS);
    }
    case 0xB9: {                                      /* OBJ_GETPROPERTIES */
        struct drm_mode_obj_get_properties_u *p = b;
        return obj_props(p->obj_id, p->props_ptr, p->prop_values_ptr, &p->count_props);
    }
    }
    return -22;
}

/* ---- the files ---- */

static struct os_work_queue *g_closing;
static bool g_is_render = true, g_is_card = false;

static int64_t d_open(void *dev, void **file)
{
    static uint64_t id;
    DrmFile *f = kmalloc(sizeof *f);
    if (!f) return -12;
    memset(f, 0, sizeof *f);
    f->render = *(bool *)dev;
    f->id = __atomic_add_fetch(&id, 1, __ATOMIC_RELAXED);
    *file = f;
    return 0;
}
static void closed(void *arg)
{
    DrmFile *f = arg;
    NV_CORE();
    scr_lock();
    uint64_t fl = spin_lock_irqsave(&g_ev_lock);
    for (uint32_t i = 0; i < g_nheads; i++) for (int k = 0; k < MAX_FLIPS; k++) if (g_head[i].q[k].f == f) g_head[i].q[k].f = NULL;
    spin_unlock_irqrestore(&g_ev_lock, fl);
    for (uint32_t i = 0; i < g_nheads; i++) if (g_head[i].fb && g_head[i].fb->owner == f) leave_soon();
    for (Fb *b = g_fbs, *n; b; b = n) { n = b->next; if (b->owner == f) fb_remove(b); }
    gem_close_all(&f->h);
    scr_unlock();
    kfree(f);
}
static void d_release(void *file, bool can_sleep) { if (can_sleep || !nv_queue(g_closing, closed, file)) closed(file); }

static int64_t d_ioctl(void *file, uint32_t request, uint64_t arg)
{
    const uint32_t nr = request & 0xFF, n = (request >> 16) & 0x3FFF;
    uint64_t b[32];                                   /* (the largest is 104 bytes) */
    if (((request >> 8) & 0xFF) != 'd') return -25;
    if (n > sizeof b) return -22;
    memset(b, 0, sizeof b);
    if (n && copy_from_user(b, (void *)arg, n)) return -14;
    NV_CORE();
    scr_lock();
    int64_t r = call(file, nr, b);
    scr_unlock();
    /* what a program was refused, each call's first two times: the log of a
       machine nobody can look into says what it lacked */
    static uint8_t said[256];
    if (r && r != -16 && r != -11 && said[nr] < 2) {
        said[nr]++;
        nv_say("drm: pid %u: call 0x%x (%u bytes: %x %x %x %x): %d", (uint32_t)sched_current()->proc->pid, nr, n, (uint32_t)b[0], (uint32_t)(b[0] >> 32),
               (uint32_t)b[1], (uint32_t)(b[1] >> 32), (int)r);
    }
    return r ? r : put(arg, b, n);
}
static uint32_t d_poll(void *file, WaitQueue **wq)
{
    DrmFile *f = file;
    *wq = &f->wq;
    return __atomic_load_n(&f->ev_n, __ATOMIC_ACQUIRE) ? UPOLLIN : 0;
}
static int64_t d_read(void *file, uint64_t ubuf, uint64_t len, bool nonblock)
{
    DrmFile *f = file;
    struct drm_event_vblank_u e;
    uint64_t done = 0;
    if (len < sizeof e) return -22;
    for (;;) {
        uint64_t fl = spin_lock_irqsave(&g_ev_lock);
        const bool have = f->ev_n != 0;
        if (have) { e = f->ev[f->ev_head]; f->ev_head = (f->ev_head + 1) % 16; f->ev_n--; }
        spin_unlock_irqrestore(&g_ev_lock, fl);
        if (have) {
            if (put(ubuf + done, &e, sizeof e)) return done ? (int64_t)done : -14;
            if ((done += sizeof e) + sizeof e > len) return (int64_t)done;
        } else if (done) return (int64_t)done;
        else if (nonblock) return -11;
        else {
            if (sched_dying()) return -4;
            int64_t r = waitqueue_wait_ms(&f->wq, timer_get_ms() + 50);
            if (r == -4) return r;
        }
    }
}
static int64_t d_mmap(void *file, uint64_t offset, uint64_t pages, uint32_t prot, uint64_t *pte)
{
    NV_CORE();
    scr_lock();
    int64_t r = gem_mmap(&((DrmFile *)file)->h, offset, pages, prot, pte);
    scr_unlock();
    return r;
}
static const ModDevOps d_ops = { d_open, d_release, d_ioctl, d_poll, d_mmap, d_read };

bool screen_start(void)
{
    NvGpu *g = g_nvgpus;
    while (g && !g->ready) g = g->next;
    if (!g || os_alloc_mutex(&g_lock) != NV_OK || !gem_start() || !(g_closing = nv_queue_new())) return false;
    struct NvKmsKapiAllocateDeviceParams p = { .gpuId = g->nv.gpu_id, .migDevice = NO_MIG_DEVICE, .privateData = g, .eventCallback = on_event };
    g_scr.gpu = g;
    if (!(g_scr.dev = nv_kapi.allocateDevice(&p)) || !nv_kapi.getDeviceResourcesInfo(g_scr.dev, &g_scr.res)) { nv_say("drm: no display engine on the card"); return false; }
    g_req = nvkms_alloc(sizeof *g_req, NV_TRUE);
    g_reply = nvkms_alloc(sizeof *g_reply, NV_TRUE);
    if (!g_req || !g_reply) return false;
    req_reset();
    g_scr.page_gen = g_scr.res.caps.genericPageKind == 6 ? 2 : 0;
    g_nheads = g_scr.res.numHeads < NVKMS_KAPI_MAX_HEADS ? g_scr.res.numHeads : NVKMS_KAPI_MAX_HEADS;
    if (!nv_kapi.declareEventInterest(g_scr.dev, 1u << NVKMS_EVENT_TYPE_FLIP_OCCURRED) || !conns_find()) { nv_say("drm: no monitors to be had"); return false; }
    if (!nv_thread(screen_main, NULL)) return false;
    NvU8 rev = 0;
    void *cfg = os_pci_init_handle(0, g->bus, g->slot, g->func, NULL, NULL);
    if (cfg) os_pci_read_byte(cfg, 8, &rev);
    VgpuPciInfo pi = { .bus = g->bus, .slot = g->slot, .func = g->func, .revision = rev, .vendor = g->nv.pci_info.vendor_id,
                       .device = g->nv.pci_info.device_id, .subvendor = g->nv.subsystem_vendor, .subdevice = g->nv.subsystem_id, .class_code = 0x030000 };
    gpu_identity(&pi, "nvidia", "../../../bus/pci/drivers/nvidia");
    nv_say("drm: %u heads, %u connectors", g_nheads, g_nconn);
    return moddev_add("/dev/dri/card0", 226u << 8, &d_ops, &g_is_card) && moddev_add("/dev/dri/renderD128", (226u << 8) | 128, &d_ops, &g_is_render);
}
