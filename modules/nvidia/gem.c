/*
 * WynlandOS - nvidia.ko: the DRM node's buffers
 * A buffer is memory of the card's display engine (NvKmsKapiMemory), given
 * out here or brought by a program from the driver's own files; what one
 * program draws into another gets by a file (dma-buf), and learns when it is
 * drawn by a fence (sync file). Fences are values a semaphore in memory
 * reaches: the core calls back then.
 */
#include "drm.h"
#include <wynland/kfile.h>
#include <wynland/pmm.h>
#include <wynland/vmm.h>
#include <wynland/process.h>
#include <wynland/unix_socket.h>

extern VfsFile *kfile_dup_fd(Process *p, uint64_t fd, int64_t *err);

static struct os_work_queue *g_work;                  /* what may not be done where it comes up */

/* ---- fences ---- */

typedef struct FenceCb { struct FenceCb *next; void (*fn)(void *); void *arg; } FenceCb;
struct Fence {
    int32_t  refs;
    volatile bool done;
    Spinlock lock;
    WaitQueue wq;
    FenceCb *cbs;
};
static Fence *fence_new(void)
{
    Fence *f = kmalloc(sizeof *f);
    if (!f) return NULL;
    memset(f, 0, sizeof *f);
    f->refs = 1;
    f->lock = (Spinlock)SPINLOCK_INIT("nvidia fence");
    return f;
}
static Fence *fence_get(Fence *f) { if (f) __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED); return f; }
void fence_put(Fence *f) { if (f && !__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL)) kfree(f); }
/* from the core's interrupt handler too */
static void fence_signal(Fence *f)
{
    uint64_t fl = spin_lock_irqsave(&f->lock);
    FenceCb *c = f->done ? NULL : f->cbs;
    f->done = true;
    f->cbs = NULL;
    spin_unlock_irqrestore(&f->lock, fl);
    for (FenceCb *n; c; c = n) { n = c->next; c->fn(c->arg); }     /* (each is its owner's memory) */
    waitqueue_wake_all(&f->wq);
    waitqueue_wake_all(&g_poll_any_wq);
}
/* fn(arg) once it is done; false: it is already */
static bool fence_then(Fence *f, FenceCb *c)
{
    uint64_t fl = spin_lock_irqsave(&f->lock);
    const bool wait = !f->done;
    if (wait) { c->next = f->cbs; f->cbs = c; }
    spin_unlock_irqrestore(&f->lock, fl);
    return wait;
}

/* a sync file: done when all its fences are */
typedef struct { uint32_t n; Fence *f[]; } SyncFile;
static SyncFile *sync_new(uint32_t n)
{
    SyncFile *s = kmalloc(sizeof *s + n * sizeof(Fence *));
    if (s) { s->n = n; memset(s->f, 0, n * sizeof(Fence *)); }
    return s;
}
static void sync_free(SyncFile *s)
{
    for (uint32_t i = 0; i < s->n; i++) fence_put(s->f[i]);
    kfree(s);
}
static Fence *sync_left(const SyncFile *s)
{
    for (uint32_t i = 0; i < s->n; i++) if (!s->f[i]->done) return s->f[i];
    return NULL;
}
static void sync_release(void *file, bool can_sleep) { (void)can_sleep; sync_free(file); }
static uint32_t sync_poll(void *file, WaitQueue **wq)
{
    Fence *f = sync_left(file);
    if (!f) return UPOLLIN;
    *wq = &f->wq;
    return 0;
}
static int64_t sync_ioctl(void *file, uint32_t request, uint64_t arg);
static const ModDevOps sync_ops = { .release = sync_release, .ioctl = sync_ioctl, .poll = sync_poll };

static int sync_fd(SyncFile *s)
{
    int fd = moddev_fd(&sync_ops, "sync_file", s, 0, true);
    if (fd < 0) sync_free(s);
    return fd;
}
/* the caller's fd held, and what of ours it is; NULL: another file */
static void *fd_file(int fd, const ModDevOps *ops, VfsFile **v)
{
    int64_t err;
    Thread *t = sched_current();
    *v = fd >= 0 && t && t->proc ? kfile_dup_fd(t->proc, (uint64_t)fd, &err) : NULL;
    /* asked with the lock held, and closing a file takes it: a last reference ends later */
    if (*v) __atomic_or_fetch(&(*v)->flags, VFS_F_TEARDOWN, __ATOMIC_RELAXED);
    void *f = *v ? moddev_file(*v, ops) : NULL;
    if (*v && !f) kfile_close(*v);
    return f;
}

struct sync_merge_u { char name[32]; int32_t fd2, fence; uint32_t flags, pad; };
struct sync_info_u { char name[32]; int32_t status; uint32_t flags, num, pad; uint64_t ptr; };
static int64_t sync_ioctl(void *file, uint32_t request, uint64_t arg)
{
    SyncFile *s = file;
    if (((request >> 8) & 0xFF) != '>') return -25;
    if ((request & 0xFF) == 3) {                      /* SYNC_IOC_MERGE */
        struct sync_merge_u m;
        VfsFile *v;
        if (copy_from_user(&m, (void *)arg, sizeof m)) return -14;
        SyncFile *b = fd_file(m.fd2, &sync_ops, &v), *r;
        if (!b) return -2;
        if ((r = sync_new(s->n + b->n))) {
            for (uint32_t i = 0; i < s->n; i++) r->f[i] = fence_get(s->f[i]);
            for (uint32_t i = 0; i < b->n; i++) r->f[s->n + i] = fence_get(b->f[i]);
        }
        kfile_close(v);
        if (!r) return -12;
        if ((m.fence = sync_fd(r)) < 0) return m.fence;
        return copy_to_user((void *)arg, &m, sizeof m) ? -14 : 0;
    }
    if ((request & 0xFF) == 4) {                      /* SYNC_IOC_FILE_INFO */
        struct sync_info_u q;
        if (copy_from_user(&q, (void *)arg, sizeof q)) return -14;
        if (q.flags || q.pad) return -22;
        q.status = sync_left(s) ? 0 : 1;
        q.num = 0;                                    /* (which fences: nobody has asked) */
        return copy_to_user((void *)arg, &q, sizeof q) ? -14 : 0;
    }
    return -25;
}

/* ---- a semaphore's value as a fence ---- */

/* the core calls waiter_hit() once, unless told not to in time */
typedef struct Waiter {
    struct Waiter *next;
    Fence *fence;
    uint64_t value;
    struct NvKmsKapiSemaphoreSurfaceCallback *cb;
    volatile bool hit;
} Waiter;
static void waiter_hit(void *p)
{
    Waiter *w = p;
    fence_signal(w->fence);
    __atomic_store_n(&w->hit, true, __ATOMIC_RELEASE);     /* (it may be freed from here on) */
}
static void waiters_reap(Gem *c)
{
    for (Waiter **p = &c->waiters, *w; (w = *p); )
        if (__atomic_load_n(&w->hit, __ATOMIC_ACQUIRE)) { *p = w->next; fence_put(w->fence); kfree(w); } else p = &w->next;
}
static int64_t sem_fence(Gem *c, uint64_t value, Fence **out)
{
    if (!c || !c->sem) return -22;
    waiters_reap(c);
    Waiter *w = kmalloc(sizeof *w);
    Fence *f = fence_new();
    if (!w || !f) { if (w) kfree(w); fence_put(f); return -12; }
    *w = (Waiter){ NULL, f, value, NULL, false };
    NvKmsKapiRegisterWaiterResult r = nv_kapi.registerSemaphoreSurfaceCallback(g_scr.dev, c->sem, waiter_hit, w, c->sem_index, value, 0, &w->cb);
    if (r == NVKMS_KAPI_REG_WAITER_SUCCESS) {
        w->next = c->waiters;
        c->waiters = w;
        *out = fence_get(f);
        return 0;
    }
    kfree(w);
    if (r != NVKMS_KAPI_REG_WAITER_ALREADY_SIGNALLED) { fence_put(f); return -22; }
    f->done = true;
    *out = f;
    return 0;
}
static void sem_free(Gem *c)
{
    for (Waiter *w = c->waiters; w; w = w->next)
        if (!w->hit && nv_kapi.unregisterSemaphoreSurfaceCallback(g_scr.dev, c->sem, c->sem_index, w->value, w->cb)) waiter_hit(w);
    /* (the others are being called right now) */
    while (waiters_reap(c), c->waiters) sched_sleep_ms(1);
    nv_kapi.freeSemaphoreSurface(g_scr.dev, c->sem);
}

/* once a sync file is done: the semaphore goes from `pre`, when it gets
   there, to `post` */
typedef struct { FenceCb *cb; int32_t left; Gem *ctx; SyncFile *of; uint64_t pre, post; } SemWait;
static void sem_wait_go(void *arg)
{
    SemWait *w = arg;
    if (nv_kapi.registerSemaphoreSurfaceCallback(g_scr.dev, w->ctx->sem, NULL, NULL, w->ctx->sem_index, w->pre, w->post, NULL) != NVKMS_KAPI_REG_WAITER_SUCCESS)
        nv_say("drm: a semaphore did not take its next value");
    scr_lock();
    gem_put(w->ctx);
    scr_unlock();
    sync_free(w->of);
    kfree(w->cb);
    kfree(w);
}
static void sem_wait_one(void *arg)
{
    SemWait *w = arg;
    if (!__atomic_sub_fetch(&w->left, 1, __ATOMIC_ACQ_REL)) nv_queue(g_work, sem_wait_go, w);
}
static int64_t sem_wait(Gem *c, int fd, uint64_t pre, uint64_t post)
{
    if (!c || !c->sem || pre >= post) return -22;
    VfsFile *v;
    SyncFile *s = fd_file(fd, &sync_ops, &v);
    if (!s) return -22;
    SemWait *w = kmalloc(sizeof *w);
    FenceCb *cb = kmalloc(s->n * sizeof *cb + 1);
    SyncFile *of = sync_new(s->n);
    if (of) for (uint32_t i = 0; i < s->n; i++) of->f[i] = fence_get(s->f[i]);
    kfile_close(v);
    if (!w || !cb || !of) {
        if (w) kfree(w);
        if (cb) kfree(cb);
        if (of) sync_free(of);
        return -12;
    }
    __atomic_add_fetch(&c->refs, 1, __ATOMIC_RELAXED);
    *w = (SemWait){ cb, (int32_t)of->n + 1, c, of, pre, post };
    const uint32_t n = of->n;
    for (uint32_t i = 0; i < n; i++) {
        cb[i] = (FenceCb){ NULL, sem_wait_one, w };
        if (!fence_then(of->f[i], &cb[i])) sem_wait_one(w);
    }
    sem_wait_one(w);
    return 0;
}

/* ---- buffers ---- */

static Gem *gem_blank(uint64_t size)
{
    static uint32_t no;
    Gem *g = kmalloc(sizeof *g);
    if (!g) return NULL;
    memset(g, 0, sizeof *g);
    g->refs = 1;
    g->no = __atomic_add_fetch(&no, 1, __ATOMIC_RELAXED) & 0x3FFFFFFF;       /* (a file's offset is not negative) */
    g->size = size;
    return g;
}
Gem *gem_new(struct NvKmsKapiMemory *mem, uint64_t size)
{
    if (!mem) return NULL;
    Gem *g = gem_blank(size);
    if (g) g->mem = mem; else nv_kapi.freeMemory(g_scr.dev, mem);
    return g;
}
Gem *gem_alloc(uint64_t size, bool pitch, bool scanout, bool uncached, NvU8 *compressible, bool sysmem_too)
{
    NvU8 none = 0;
    struct NvKmsKapiAllocateMemoryParams p = {
        .layout = pitch ? NvKmsSurfaceMemoryLayoutPitch : NvKmsSurfaceMemoryLayoutBlockLinear,
        .type = scanout ? NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT : NVKMS_KAPI_ALLOCATION_TYPE_OFFSCREEN,
        .size = size, .noDisplayCaching = uncached, .useVideoMemory = g_scr.res.caps.hasVideoMemory != 0,
        .compressible = compressible ? compressible : &none,
    };
    struct NvKmsKapiMemory *m = nv_kapi.allocateMemory(g_scr.dev, &p);
    if (!m && sysmem_too && p.useVideoMemory) {
        p.useVideoMemory = NV_FALSE;
        m = nv_kapi.allocateMemory(g_scr.dev, &p);
    }
    return gem_new(m, size);
}
/* (with the lock: NVKMS's calls below are in order then) */
void gem_put(Gem *g)
{
    if (!g || __atomic_sub_fetch(&g->refs, 1, __ATOMIC_ACQ_REL)) return;
    if (g->sem) sem_free(g);
    if (g->bar) {
        nv_kapi.unmapMemory(g_scr.dev, g->mem, NVKMS_KAPI_MAPPING_TYPE_USER, (void *)g->bar);
        nv_kapi.gc6BlockerRefCntDec(g_scr.dev);
    }
    if (g->pages) nv_kapi.freeMemoryPages(g->pages);
    if (g->mem) nv_kapi.freeMemory(g_scr.dev, g->mem);
    fence_put(g->busy);
    kfree(g);
}
bool gem_bar(Gem *g)
{
    if (g->bar || g->pages) return true;
    if (!g->mem) return false;
    if (!nv_kapi.isVidmem(g->mem)) return nv_kapi.getMemoryPages(g_scr.dev, g->mem, &g->pages, &g->npages) && g->pages;
    void *at = NULL;
    if (!nv_kapi.gc6BlockerRefCntInc(g_scr.dev)) return false;       /* (the card stays awake while it is seen) */
    if (nv_kapi.mapMemory(g_scr.dev, g->mem, NVKMS_KAPI_MAPPING_TYPE_USER, &at) && at) { g->bar = (uint64_t)at; return true; }
    nv_kapi.gc6BlockerRefCntDec(g_scr.dev);
    return false;
}

/* ---- a program's numbers for them ---- */

int64_t gem_add(Handles *h, Gem *g, uint32_t *handle)
{
    if (!g) return -12;
    uint32_t i = 0;
    while (i < h->n && h->g[i]) i++;
    if (i == h->n) {
        const uint32_t n = h->n ? h->n * 2 : 64;
        Gem **a = n <= 65536 ? kmalloc(n * sizeof *a) : NULL;
        if (!a) { gem_put(g); return -12; }
        memset(a, 0, n * sizeof *a);
        if (h->g) { memcpy(a, h->g, h->n * sizeof *a); kfree(h->g); }
        h->g = a;
        h->n = n;
    }
    h->g[i] = g;
    *handle = i + 1;
    return 0;
}
Gem *gem_get(Handles *h, uint32_t handle) { return handle && handle <= h->n ? h->g[handle - 1] : NULL; }
int64_t gem_close(Handles *h, uint32_t handle)
{
    Gem *g = gem_get(h, handle);
    if (!g) return -22;
    h->g[handle - 1] = NULL;
    gem_put(g);
    return 0;
}
/* What is mapped into a program stays until the program ends (or, its file
   still open, that is closed too): nobody says when a mapping goes, and the
   card gives the same addresses to the next buffer. */
static GemMap *g_left;                                /* of closed files */
void gem_reap(void)
{
    for (GemMap **p = &g_left, *m; (m = *p); ) {
        const Process *of = process_find_by_pid(m->pid);
        if (of && !of->exited) { p = &m->next; continue; }
        *p = m->next;
        gem_put(m->g);
        kfree(m);
    }
}
void gem_close_all(Handles *h)
{
    for (uint32_t i = 0; i < h->n; i++) gem_put(h->g[i]);
    for (GemMap *m; (m = h->maps); ) { h->maps = m->next; m->next = g_left; g_left = m; }
    if (h->g) kfree(h->g);
    memset(h, 0, sizeof *h);
}

int64_t gem_mmap(Handles *h, uint64_t offset, uint64_t pages, uint32_t prot, uint64_t *pte)
{
    Gem *g = NULL;
    for (uint32_t i = 0; i < h->n && !g; i++) if (h->g[i] && h->g[i]->no == offset >> 32) g = h->g[i];
    const uint64_t first = (offset & 0xFFFFFFFFull) >> 12, have = g ? NV_PAGES(g->size) : 0;
    if (!g || offset & 0xFFF || first > have || pages > have - first) return -22;
    const uint64_t pid = sched_current()->proc->pid;
    GemMap *m = h->maps;
    while (m && (m->g != g || m->pid != pid)) m = m->next;
    if (!m) {
        if (!gem_bar(g) || !(m = kmalloc(sizeof *m))) return -12;
        __atomic_add_fetch(&g->refs, 1, __ATOMIC_RELAXED);
        *m = (GemMap){ h->maps, g, pid };
        h->maps = m;
    }
    const uint64_t w = prot & 2 ? PAGE_WRITE : 0;
    if (g->bar) {
        const uint64_t bits = w | nv_cache_bits(NV_MEMORY_WRITECOMBINED);
        for (uint64_t k = 0; k < pages; k++) pte[k] = (g->bar + ((first + k) << 12)) | bits;
        return 0;
    }
    if (first + pages > g->npages) return -22;
    for (uint64_t k = 0; k < pages; k++) {
        const uint64_t phys = g->pages[first + k];
        pmm_page_incref((void *)phys);
        pte[k] = phys | w | PAGE_SHARED_REF;
    }
    return 0;
}

/* ---- as files between programs (dma-buf) ---- */

static void buf_let_go(void *arg) { scr_lock(); gem_put(arg); scr_unlock(); }
static void buf_release(void *file, bool can_sleep)
{
    NV_CORE();
    if (can_sleep || !nv_queue(g_work, buf_let_go, file)) buf_let_go(file);
}
static uint32_t buf_poll(void *file, WaitQueue **wq)
{
    Gem *g = file;
    NV_CORE();
    scr_lock();
    const bool busy = g->busy && !g->busy->done;
    scr_unlock();
    *wq = &g_poll_any_wq;                             /* (the fence's own may go with it) */
    return busy ? 0 : UPOLLIN | UPOLLOUT;
}
struct dma_buf_sync_file_u { uint32_t flags; int32_t fd; };
static int64_t buf_ioctl(void *file, uint32_t request, uint64_t arg)
{
    Gem *g = file;
    struct dma_buf_sync_file_u p;
    if (((request >> 8) & 0xFF) != 'b') return -25;
    NV_CORE();
    const uint32_t nr = request & 0xFF;
    if (nr < 2) return 0;                             /* SYNC (memory of the card's: nothing cached), SET_NAME */
    if (nr > 3) return -25;
    if (copy_from_user(&p, (void *)arg, sizeof p)) return -14;
    if (nr == 3) {                                    /* IMPORT_SYNC_FILE */
        VfsFile *v;
        SyncFile *s = fd_file(p.fd, &sync_ops, &v);
        if (!s) return -22;
        Fence *f = fence_get(sync_left(s)), *was;
        kfile_close(v);
        scr_lock();
        was = g->busy;
        g->busy = f;
        scr_unlock();
        fence_put(was);
        return 0;
    }
    scr_lock();                                       /* EXPORT_SYNC_FILE */
    Fence *f = fence_get(g->busy);
    scr_unlock();
    SyncFile *s = sync_new(f != NULL);
    if (!s) { fence_put(f); return -12; }
    if (f) s->f[0] = f;
    if ((p.fd = sync_fd(s)) < 0) return p.fd;
    return copy_to_user((void *)arg, &p, sizeof p) ? -14 : 0;
}
static const ModDevOps buf_ops = { .release = buf_release, .ioctl = buf_ioctl, .poll = buf_poll };

int64_t gem_to_fd(Handles *h, struct drm_prime_handle_u *p)
{
    Gem *g = gem_get(h, p->handle);
    if (!g || g->sem) return -2;
    __atomic_add_fetch(&g->refs, 1, __ATOMIC_RELAXED);
    p->fd = moddev_fd(&buf_ops, "dmabuf", g, g->size, (p->flags & 02000000) != 0 /* O_CLOEXEC */);
    if (p->fd >= 0) return 0;
    gem_put(g);
    return p->fd;
}
int64_t gem_from_fd(Handles *h, struct drm_prime_handle_u *p)
{
    VfsFile *v;
    Gem *g = fd_file(p->fd, &buf_ops, &v);
    if (!g) return -22;                               /* (another driver's memory) */
    __atomic_add_fetch(&g->refs, 1, __ATOMIC_RELAXED);
    kfile_close(v);
    /* one number per buffer, as on Linux: programs count on it */
    for (uint32_t i = 0; i < h->n; i++) if (h->g[i] == g) { gem_put(g); p->handle = i + 1; return 0; }
    return gem_add(h, g, &p->handle);
}

/* ---- NVIDIA's calls ---- */

int64_t gem_call(Handles *h, uint32_t nr, void *b)
{
    switch (nr) {
    case DRM_NVIDIA_GEM_IMPORT_NVKMS_MEMORY: {
        struct drm_nvidia_gem_import_nvkms_memory_params *p = b;
        struct NvKmsKapiMemory *m = nv_kapi.importMemory(g_scr.dev, p->mem_size, p->nvkms_params_ptr, p->nvkms_params_size);
        return m ? gem_add(h, gem_new(m, p->mem_size), &p->handle) : -22;
    }
    case DRM_NVIDIA_GEM_EXPORT_NVKMS_MEMORY:
    case DRM_NVIDIA_GEM_EXPORT_DMABUF_MEMORY: {       /* (laid out alike) */
        struct drm_nvidia_gem_export_nvkms_memory_params *p = b;
        Gem *g = gem_get(h, p->handle);
        if (p->__pad || !g || !g->mem) return -22;
        return nv_kapi.exportMemory(g_scr.dev, g->mem, p->nvkms_params_ptr, p->nvkms_params_size) ? 0 : -22;
    }
    case DRM_NVIDIA_GEM_MAP_OFFSET: {
        struct drm_nvidia_gem_map_offset_params *p = b;
        Gem *g = gem_get(h, p->handle);
        if (p->__pad || !g || !g->mem) return -22;
        p->offset = (uint64_t)g->no << 32;
        return 0;
    }
    case DRM_NVIDIA_GEM_ALLOC_NVKMS_MEMORY: {
        struct drm_nvidia_gem_alloc_nvkms_memory_params *p = b;
        if (p->__pad0 || p->__pad1 || !p->memory_size) return -22;
        const bool off = p->flags & NV_GEM_ALLOC_NO_SCANOUT;
        return gem_add(h, gem_alloc(p->memory_size, !p->block_linear, !off, false, &p->compressible, off), &p->handle);
    }
    case DRM_NVIDIA_GEM_IDENTIFY_OBJECT: {
        struct drm_nvidia_gem_identify_object_params *p = b;
        Gem *g = gem_get(h, p->handle);
        p->object_type = g && g->mem ? NV_GEM_OBJECT_NVKMS : NV_GEM_OBJECT_UNKNOWN;
        return 0;
    }
    case DRM_NVIDIA_SEMSURF_FENCE_CTX_CREATE: {
        struct drm_nvidia_semsurf_fence_ctx_create_params *p = b;
        void *sem_map, *max_map;
        if (p->__pad) return -22;
        Gem *c = gem_blank(0);
        if (!c) return -12;
        c->sem_index = p->index;
        c->sem = nv_kapi.importSemaphoreSurface(g_scr.dev, p->nvkms_params_ptr, p->nvkms_params_size, &sem_map, &max_map);
        if (!c->sem) { gem_put(c); return -22; }
        return gem_add(h, c, &p->handle);
    }
    case DRM_NVIDIA_SEMSURF_FENCE_CREATE: {
        struct drm_nvidia_semsurf_fence_create_params *p = b;
        Fence *f;
        if (p->__pad) return -22;
        int64_t r = sem_fence(gem_get(h, p->fence_context_handle), p->wait_value, &f);
        if (r) return r;
        SyncFile *s = sync_new(1);
        if (!s) { fence_put(f); return -12; }
        s->f[0] = f;
        return (p->fd = sync_fd(s)) < 0 ? p->fd : 0;
    }
    case DRM_NVIDIA_SEMSURF_FENCE_WAIT: {
        struct drm_nvidia_semsurf_fence_wait_params *p = b;
        return sem_wait(gem_get(h, p->fence_context_handle), p->fd, p->pre_wait_value, p->post_wait_value);
    }
    case DRM_NVIDIA_SEMSURF_FENCE_ATTACH: {
        struct drm_nvidia_semsurf_fence_attach_params *p = b;
        Gem *g = gem_get(h, p->handle);
        Fence *f, *was;
        if (!g || !g->mem) return -22;
        int64_t r = sem_fence(gem_get(h, p->fence_context_handle), p->wait_value, &f);
        if (r) return r;
        was = g->busy;
        g->busy = f;
        fence_put(was);
        return 0;
    }
    }
    return -25;
}

bool gem_start(void) { return (g_work = nv_queue_new()) != NULL; }
