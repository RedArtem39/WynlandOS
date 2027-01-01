/*
 * WynlandOS - nvidia.ko: the device files
 * /dev/nvidiactl, /dev/nvidiaN: the driver's calls (its core answers them),
 * its events by poll(), its memory by mmap(). /dev/nvidia-uvm: there, and
 * says it is not supported (Vulkan and OpenGL do without it; CUDA does not).
 */
#include "canopy.h"
#include <wynland/moddev.h>
#include <wynland/kfile.h>
#include <wynland/pmm.h>
#include <wynland/vmm.h>
#include <wynland/process.h>
#include <wynland/unix_socket.h>
#include <nv-ioctl-numbers.h>
#include <nv-ioctl.h>
#include <nv-ioctl-numa.h>

extern VfsFile *kfile_dup_fd(Process *p, uint64_t fd, int64_t *err);
extern int copy_to_user(void *dst, const void *src, size_t n);
extern int copy_from_user(void *dst, const void *src, size_t n);

typedef struct NvEvent { struct NvEvent *next; nv_event_t e; } NvEvent;

typedef struct NvFile {
    nv_file_private_t nvfp;                           /* first: the core's pointers are this */
    NvGpu   *g;                                       /* &g_nvctl: nvidiactl */
    Spinlock lock;                                    /* the events: posted by the interrupt handler too */
    WaitQueue wq;
    NvEvent *head, **tail;
    bool     dataless;
    void    *va_lock;
    nv_alloc_mapping_list_node_t *maps;               /* what the next mmap() is of */
    uint32_t attached;
} NvFile;
static NvFile *nv_file(nv_file_private_t *p) { return (NvFile *)p; }

static struct os_work_queue *g_closing;

/* ---- open, close ---- */

static int64_t dev_open(void *dev, void **out)
{
    NvGpu *g = dev;
    if (g != &g_nvctl && (!g->ready || g->lost)) return -5;      /* -EIO */
    void *p;
    if (os_alloc_mem(&p, sizeof(NvFile)) != NV_OK) return -12;
    NvFile *f = p;
    memset(f, 0, sizeof *f);
    f->g = g;
    f->lock = (Spinlock)SPINLOCK_INIT("nvidia events");

    f->tail = &f->head;
    if (!(f->va_lock = os_alloc_rwlock())) { os_free_mem(f); return -12; }
    *out = f;
    return 0;
}

static void closed(void *arg)
{
    NvFile *f = arg;
    NV_CORE();
    rm_cleanup_file_private(NULL, &f->g->nv, &f->nvfp);
    /* an event on its way still looks at the file */
    while (__atomic_load_n((volatile NvS32 *)&f->nvfp.event_posting_refcount, __ATOMIC_ACQUIRE)) sched_sleep_ms(1);
    for (NvEvent *e = f->head, *n; e; e = n) { n = e->next; kfree(e); }
    for (nv_alloc_mapping_list_node_t *m = f->maps, *n; m; m = n) {
        n = m->pNext;
        if (m->context.memArea.pRanges) os_free_mem(m->context.memArea.pRanges);
        os_free_mem(m);
    }
    os_free_rwlock(f->va_lock);
    os_free_mem(f);
}
/* (the core's locks are taken: not from inside the core, nor by a process
   that is being killed) */
static void dev_release(void *file, bool can_sleep)
{
    if (can_sleep || !nv_queue(g_closing, closed, file)) closed(file);
}

/* ---- ioctl ---- */

static bool known(uint32_t nr, uint32_t size)
{
    NV_STATUS s = rm_validate_ioctls(NULL, nr, size);
    if (s != NV_ERR_INVALID_COMMAND) return s == NV_OK;
    static const struct { uint32_t nr, size; bool array; } k[] = {
        { NV_ESC_CHECK_VERSION_STR,  sizeof(nv_ioctl_rm_api_version_t), false },
        { NV_ESC_IOCTL_XFER_CMD,     sizeof(nv_ioctl_xfer_t), false },
        { NV_ESC_ATTACH_GPUS_TO_FD,  sizeof(NvU32), true },
        { NV_ESC_CARD_INFO,          sizeof(nv_ioctl_card_info_t), true },
        { NV_ESC_QUERY_DEVICE_INTR,  sizeof(nv_ioctl_query_device_intr_t), false },
        { NV_ESC_SYS_PARAMS,         sizeof(nv_ioctl_sys_params_t), false },
        { NV_ESC_EXPORT_TO_DMABUF_FD, sizeof(nv_ioctl_export_to_dma_buf_fd_t), false },
        { NV_ESC_WAIT_OPEN_COMPLETE, sizeof(nv_ioctl_wait_open_complete_t), false },
        { NV_ESC_NUMA_INFO,          sizeof(nv_ioctl_numa_info_t), false },
    };
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++)
        if (k[i].nr == nr) return k[i].array ? size && size % k[i].size == 0 : size == k[i].size;
    return false;
}

static int64_t card_info(nv_ioctl_card_info_t *c, uint32_t n)
{
    uint32_t i = 0;
    memset(c, 0, n * sizeof *c);
    for (NvGpu *g = g_nvgpus; g; g = g->next) {
        if (!g->ready) continue;
        if (i == n) return -22;
        nv_state_t *nv = &g->nv;
        c[i].valid = NV_TRUE;
        c[i].pci_info.domain = nv->pci_info.domain;
        c[i].pci_info.bus = nv->pci_info.bus;
        c[i].pci_info.slot = nv->pci_info.slot;
        c[i].pci_info.vendor_id = nv->pci_info.vendor_id;
        c[i].pci_info.device_id = nv->pci_info.device_id;
        c[i].gpu_id = nv->gpu_id;
        c[i].interrupt_line = (NvU16)nv->interrupt_line;
        c[i].reg_address = nv->regs->cpu_address;
        c[i].reg_size = nv->regs->size;
        c[i].fb_address = nv->fb->cpu_address;
        c[i].fb_size = nv->fb->size;
        c[i].minor_number = g->minor;
        i++;
    }
    return 0;
}

/* the cards stay started as long as the module is there: nothing to hold */
static int64_t attach(NvFile *f, const NvU32 *ids, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (!ids[i]) continue;
        NvGpu *g = g_nvgpus;
        while (g && !(g->ready && g->nv.gpu_id == ids[i])) g = g->next;
        if (!g) return -22;
    }
    uint32_t none = 0;
    return __atomic_compare_exchange_n(&f->attached, &none, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 0 : -22;
}

static int64_t call(NvFile *f, uint32_t nr, void *a, uint32_t size)
{
    const bool ctl = f->g == &g_nvctl;
    if (nr == NV_ESC_WAIT_OPEN_COMPLETE) {
        nv_ioctl_wait_open_complete_t *p = a;
        p->rc = 0;
        p->adapterStatus = NV_OK;
        return 0;
    }
    if (f->g->lost) return -22;
    switch (nr) {
    case NV_ESC_CARD_INFO:
        return ctl ? card_info(a, size / sizeof(nv_ioctl_card_info_t)) : -22;
    case NV_ESC_ATTACH_GPUS_TO_FD:
        return ctl ? attach(f, a, size / sizeof(NvU32)) : -22;
    case NV_ESC_CHECK_VERSION_STR:
        return ctl && rm_perform_version_check(NULL, a, size) == NV_OK ? 0 : -22;
    case NV_ESC_SYS_PARAMS: {
        static NvU64 block;
        NvU64 none = 0, want = ((nv_ioctl_sys_params_t *)a)->memblock_size;
        if (!ctl) return -22;
        return __atomic_compare_exchange_n(&block, &none, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || none == want ? 0 : -16;
    }
    case NV_ESC_QUERY_DEVICE_INTR: {
        nv_ioctl_query_device_intr_t *q = a;
        if (ctl || !f->g->nv.regs->map) return -22;
        q->intrStatus = f->g->nv.regs->map[0x100 >> 2];          /* (NV_PMC_INTR_0) */
        q->status = NV_OK;
        return 0;
    }
    case NV_ESC_NUMA_INFO: {
        nv_ioctl_numa_info_t *n = a;
        if (ctl) return -22;
        if (rm_get_gpu_numa_info(NULL, &f->g->nv, n) != NV_OK) return -16;
        n->status = NV_IOCTL_NUMA_STATUS_DISABLED;
        n->use_auto_online = 0;
        n->memblock_size = 0;
        return 0;
    }
    case NV_ESC_EXPORT_TO_DMABUF_FD:
        if (ctl) return -22;
        ((nv_ioctl_export_to_dma_buf_fd_t *)a)->status = NV_ERR_NOT_SUPPORTED;       /* (comes with the screen) */
        return 0;
    }
    return rm_ioctl(NULL, &f->g->nv, &f->nvfp, nr, a, size) == NV_OK ? 0 : -22;
}

static int64_t dev_ioctl(void *file, uint32_t request, uint64_t arg)
{
    uint32_t nr = request & 0xFF, size = (request >> 16) & 0x3FFF;
    NV_CORE();
    if (!known(nr, size)) return -22;
    if (nr == NV_ESC_IOCTL_XFER_CMD) {
        nv_ioctl_xfer_t x;
        if (copy_from_user(&x, (void *)arg, sizeof x)) return -14;
        nr = x.cmd;
        size = x.size;
        arg = (uint64_t)NvP64_VALUE(x.ptr);
        if (size > NV_ABSOLUTE_MAX_IOCTL_SIZE || nr == NV_ESC_IOCTL_XFER_CMD || !known(nr, size)) return -22;
    }
    void *a;
    if (os_alloc_mem(&a, size ? size : 1) != NV_OK) return -12;
    int64_t r = copy_from_user(a, (void *)arg, size) ? -14 : call(file, nr, a, size);
    if (r != -14 && copy_to_user((void *)arg, a, size)) r = -14;
    os_free_mem(a);
    return r;
}

/* ---- events ---- */

void nv_post_event(nv_event_t *event, NvHandle handle, NvU32 index, NvU32 info32, NvU16 info16, NvBool data)
{
    NvFile *f = nv_file(event->nvfp);
    NvEvent *e = NULL;
    if (data) {
        if (!(e = kmalloc(sizeof *e))) return;
        e->next = NULL;
        e->e = *event;
        e->e.hObject = handle;
        e->e.index = index;
        e->e.info32 = info32;
        e->e.info16 = info16;
    }
    uint64_t fl = spin_lock_irqsave(&f->lock);
    if (e) { *f->tail = e; f->tail = &e->next; }
    else f->dataless = true;
    spin_unlock_irqrestore(&f->lock, fl);
    waitqueue_wake_all(&f->wq);
    waitqueue_wake_all(&g_poll_any_wq);               /* a poll() over several files */
}

NvS32 nv_get_event(nv_file_private_t *p, nv_event_t *event, NvU32 *pending)
{
    NvFile *f = nv_file(p);
    uint64_t fl = spin_lock_irqsave(&f->lock);
    NvEvent *e = f->head;
    if (e) {
        if (!(f->head = e->next)) f->tail = &f->head;
        *event = e->e;
        *pending = f->head != NULL;
    }
    spin_unlock_irqrestore(&f->lock, fl);
    if (!e) return NV_ERR_GENERIC;
    kfree(e);
    return NV_OK;
}

static uint32_t dev_poll(void *file, WaitQueue **wq)
{
    NvFile *f = file;
    if (f->g->lost) return UPOLLHUP;
    uint64_t fl = spin_lock_irqsave(&f->lock);
    bool have = f->head || f->dataless;
    f->dataless = false;
    spin_unlock_irqrestore(&f->lock, fl);
    *wq = &f->wq;
    return have ? UPOLLIN | 2 /* POLLPRI */ : 0;
}

/* ---- mmap ---- */

nv_alloc_mapping_list_node_t **nv_acquire_file_va(nv_file_private_t *p, NvBool write)
{
    NvFile *f = nv_file(p);
    if (write) os_acquire_rwlock_write(f->va_lock); else os_acquire_rwlock_read(f->va_lock);
    return &f->maps;
}
void nv_release_file_va(nv_file_private_t *p, NvBool write)
{
    NvFile *f = nv_file(p);
    if (write) os_release_rwlock_write(f->va_lock); else os_release_rwlock_read(f->va_lock);
}

static int64_t map_now(NvFile *f, const nv_alloc_mapping_context_t *c, uint64_t pages, uint64_t *pte)
{
    const uint64_t w = c->prot & NV_PROTECT_WRITEABLE ? PAGE_WRITE : 0;
    if (f->g == &g_nvctl) {                           /* the machine's memory */
        const NvAlloc *a = c->alloc;
        if (!a) return -22;
        if (c->page_index > a->n || pages > a->n - c->page_index) return -34;        /* -ERANGE */
        const uint64_t bits = w | nv_cache_bits(a->cache);
        const bool ram = a->owned || a->user;
        for (uint64_t i = 0; i < pages; i++) {
            const uint64_t phys = a->phys[c->page_index + i];
            /* a reference of the mapping's own: the frame outlives the core's letting it go */
            if (ram) pmm_page_incref((void *)phys);
            pte[i] = phys | bits | (ram ? PAGE_SHARED_REF : 0);
        }
        return 0;
    }
    uint64_t n = 0;                                   /* the card's: registers or its memory */
    const uint64_t bits = w | nv_cache_bits(c->caching);
    for (uint64_t r = 0; r < c->memArea.numRanges; r++) {
        const MemoryRange *m = &c->memArea.pRanges[r];
        if ((m->start | m->size) & 0xFFF || m->size >> 12 > pages - n) return -6;    /* -ENXIO */
        for (uint64_t o = 0; o < m->size; o += 4096) pte[n++] = (m->start + o) | bits;
    }
    return n == pages ? 0 : -6;
}

static int64_t dev_mmap(void *file, uint64_t offset, uint64_t pages, uint32_t prot, uint64_t *pte)
{
    NvFile *f = file;
    (void)prot;                                       /* what the core allows, as on Linux */
    if (offset || f->nvfp.handles) return -22;
    NV_CORE();
    int64_t r = -22;
    nv_alloc_mapping_list_node_t **l = nv_acquire_file_va(&f->nvfp, NV_FALSE);
    if (*l && !f->g->lost) {
        nv_acquire_mmap_lock(&f->g->nv);
        if (f->g != &g_nvctl && !f->g->safe_to_mmap) r = -11;    /* -EAGAIN */
        else if (!(r = map_now(f, &(*l)->context, pages, pte))) f->g->revoked = false;
        nv_release_mmap_lock(&f->g->nv);
    }
    nv_release_file_va(&f->nvfp, NV_FALSE);
    return r;
}

void nv_acquire_mmap_lock(nv_state_t *nv) { os_acquire_mutex(nv_gpu(nv)->mmap_lock); }
void nv_release_mmap_lock(nv_state_t *nv) { os_release_mutex(nv_gpu(nv)->mmap_lock); }
NvBool nv_get_all_mappings_revoked_locked(nv_state_t *nv) { return nv_gpu(nv)->revoked; }
void nv_set_safe_to_mmap_locked(nv_state_t *nv, NvBool safe) { nv_gpu(nv)->safe_to_mmap = safe; }
/* (for a card put to sleep or reset under its programs: not done here) */
NV_STATUS nv_revoke_gpu_mappings(nv_state_t *nv)
{
    if (nv_gpu(nv) != &g_nvctl) nv_say("the core wants the programs' mappings gone: not supported");
    return NV_ERR_NOT_SUPPORTED;
}

/* ---- one file named by another's call (its number) ---- */

static const ModDevOps nv_ops = { dev_open, dev_release, dev_ioctl, dev_poll, dev_mmap };

nv_file_private_t *nv_get_file_private(NvS32 fd, void **priv)
{
    int64_t err;
    Thread *t = sched_current();
    if (fd < 0 || !t || !t->proc) return NULL;
    VfsFile *v = kfile_dup_fd(t->proc, (uint64_t)fd, &err);
    if (!v) return NULL;
    /* (let go of with the core's locks held: a last reference ends later) */
    __atomic_or_fetch(&v->flags, VFS_F_TEARDOWN, __ATOMIC_RELAXED);
    NvFile *f = moddev_file(v, &nv_ops);
    if (!f) { kfile_close(v); return NULL; }
    *priv = v;
    return &f->nvfp;
}
void nv_put_file_private(void *priv) { kfile_close(priv); }
nv_state_t *nv_get_state_ptr_from_nvfp(nv_file_private_t *p) { return p ? &nv_file(p)->g->nv : NULL; }

/* ---- /dev/nvidia-uvm ---- */

static int64_t uvm_open(void *dev, void **file) { *file = dev; return 0; }
static void uvm_release(void *file, bool can_sleep) { (void)file; (void)can_sleep; }
static int64_t uvm_ioctl(void *file, uint32_t request, uint64_t arg)
{
    (void)file;
    const NvU32 no = NV_ERR_NOT_SUPPORTED;
    if (request == 0x30000001) return copy_to_user((void *)(arg + 8), &no, 4) ? -14 : 0;     /* UVM_INITIALIZE: its rmStatus */
    return request == 0x30000002 ? 0 : -25;
}
static const ModDevOps uvm_ops = { uvm_open, uvm_release, uvm_ioctl, NULL, NULL };

/* ---- all of them ---- */

static int version_text(char *out, size_t cap)
{
    static const char t[] = "NVRM version: ", g[] = "\nGCC version:  gcc version " __VERSION__ "\n";
    const char *part[] = { t, pNVRM_ID, g };
    size_t n = 0;
    for (int i = 0; i < 3; i++) for (const char *s = part[i]; *s && n + 1 < cap; s++) out[n++] = *s;
    out[n] = 0;
    return (int)n;
}

/* (the libraries look their majors up here) */
static int devices_text(char *out, size_t cap)
{
    static const char t[] = "Character devices:\n  1 mem\n  5 /dev/tty\n 13 input\n 14 sound\n136 pts\n195 nvidia\n195 nvidia-modeset\n195 nvidiactl\n226 drm\n\nBlock devices:\n";
    if (cap < sizeof t) return 0;
    memcpy(out, t, sizeof t);
    return sizeof t - 1;
}

bool nv_files(void)
{
    if (!(g_closing = nv_queue_new())) return false;
    static const char *const name[] = { "/dev/nvidia0", "/dev/nvidia1", "/dev/nvidia2", "/dev/nvidia3" };
    bool ok = true;
    for (NvGpu *g = g_nvgpus; g; g = g->next)
        if (g->ready && g->minor < 4) ok &= moddev_add(name[g->minor], (195u << 8) | g->minor, &nv_ops, g);
    return ok && moddev_add("/dev/nvidia-uvm", 237u << 8, &uvm_ops, &g_nvctl) &&
           moddev_text("/proc/driver/nvidia/params", nv_params_text) &&
           moddev_text("/proc/driver/nvidia/version", version_text) &&
           moddev_text("/proc/devices", devices_text) &&
           moddev_add("/dev/nvidiactl", (195u << 8) | 255, &nv_ops, &g_nvctl);
}
