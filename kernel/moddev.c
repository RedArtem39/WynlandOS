/*
 * WynlandOS - device files of loaded modules (include/wynland/moddev.h)
 */
#include <wynland/moddev.h>
#include <wynland/spinlock.h>
#include <wynland/heap.h>
#include <wynland/pmm.h>
#include <wynland/vmm.h>

extern void *memset(void *s, int c, size_t n);

#define MAX_DEVS  16
#define MAX_TEXTS 16
#define MAX_FILES 4096

typedef struct { const char *path; uint32_t rdev; const ModDevOps *ops; void *dev; } ModDev;
typedef struct { const ModDevOps *ops; uint32_t rdev; void *file; uint32_t refs; } ModFile;

/* only ever added to (a module with device files stays loaded) */
static ModDev g_devs[MAX_DEVS];
static uint32_t g_ndevs, g_ntexts;
static struct { const char *path; int (*text)(char *, size_t); } g_texts[MAX_TEXTS];
static ModFile *g_files[MAX_FILES];                  /* number - 1; an fd keeps its entry there */
static Spinlock g_lock = SPINLOCK_INIT("module files");

static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

bool moddev_add(const char *path, uint32_t rdev, const ModDevOps *ops, void *dev)
{
    uint64_t f = spin_lock_irqsave(&g_lock);
    bool ok = g_ndevs < MAX_DEVS;
    if (ok) {
        g_devs[g_ndevs] = (ModDev){ path, rdev, ops, dev };
        __atomic_store_n(&g_ndevs, g_ndevs + 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_lock, f);
    return ok;
}
bool moddev_text(const char *path, int (*text)(char *, size_t))
{
    uint64_t f = spin_lock_irqsave(&g_lock);
    bool ok = g_ntexts < MAX_TEXTS;
    if (ok) {
        g_texts[g_ntexts].path = path;
        g_texts[g_ntexts].text = text;
        __atomic_store_n(&g_ntexts, g_ntexts + 1, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_lock, f);
    return ok;
}

static const ModDev *find(const char *path)
{
    uint32_t n = __atomic_load_n(&g_ndevs, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++) if (same(g_devs[i].path, path)) return &g_devs[i];
    return NULL;
}
bool moddev_path(const char *path, uint32_t *rdev)
{
    const ModDev *d = find(path);
    if (d && rdev) *rdev = d->rdev;
    return d != NULL;
}
bool moddev_is_text(const char *path)
{
    uint32_t n = __atomic_load_n(&g_ntexts, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++) if (same(g_texts[i].path, path)) return true;
    return false;
}
int moddev_read_text(const char *path, char *out, size_t cap)
{
    uint32_t n = __atomic_load_n(&g_ntexts, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n; i++) if (same(g_texts[i].path, path)) return g_texts[i].text(out, cap);
    return -1;
}

/* an open file of these ops, numbered; its own part comes after */
static VfsFile *file_new(const ModDevOps *ops, uint32_t rdev, const char *name, uint32_t flags, ModFile **out, int64_t *err)
{
    VfsFile *vf = kmalloc(sizeof *vf);
    ModFile *m = kmalloc(sizeof *m);
    uint32_t no = MAX_FILES;
    *err = -12;                                       /* -ENOMEM */
    if (vf && m) {
        *m = (ModFile){ ops, rdev, NULL, 1 };
        uint64_t f = spin_lock_irqsave(&g_lock);
        for (no = 0; no < MAX_FILES && g_files[no]; no++) { }
        if (no < MAX_FILES) g_files[no] = m;
        spin_unlock_irqrestore(&g_lock, f);
        if (no == MAX_FILES) *err = -23;              /* -ENFILE */
    }
    if (no == MAX_FILES) {
        if (vf) kfree(vf);
        if (m) kfree(m);
        return NULL;
    }
    memset(vf, 0, sizeof *vf);
    for (uint32_t i = 0; name[i] && i < MAX_FILENAME - 1; i++) vf->node.name[i] = name[i];
    vf->node.mode = 0666;
    vf->node.first_cluster = DEV_MODULE;
    vf->current_cluster = no + 1;
    vf->flags = flags;
    *out = m;
    return vf;
}
static void file_undo(VfsFile *vf, ModFile *m)
{
    uint64_t f = spin_lock_irqsave(&g_lock);
    g_files[vf->current_cluster - 1] = NULL;
    spin_unlock_irqrestore(&g_lock, f);
    kfree(m);
    kfree(vf);
}

VfsFile *moddev_open(const char *path, uint32_t flags, int64_t *err)
{
    const ModDev *d = find(path);
    ModFile *m;
    if (!d) { *err = -2; return NULL; }               /* -ENOENT */
    const char *name = path;
    for (const char *s = path; *s; s++) if (*s == '/') name = s + 1;
    VfsFile *vf = file_new(d->ops, d->rdev, name, flags, &m, err);
    if (!vf) return NULL;
    if ((*err = d->ops->open(d->dev, &m->file)) == 0) return vf;
    file_undo(vf, m);
    return NULL;
}
int moddev_fd(const ModDevOps *ops, const char *name, void *file, uint64_t size, bool cloexec)
{
    extern int kfile_install(VfsFile *f, bool cloexec);
    int64_t err;
    ModFile *m;
    VfsFile *vf = file_new(ops, 0, name, 0, &m, &err);
    if (!vf) return (int)err;
    m->file = file;
    vf->node.size = (uint32_t)size;
    int fd = kfile_install(vf, cloexec);
    if (fd < 0) file_undo(vf, m);
    return fd;
}

/* (an fd holds a reference, and a system call holds the fd: what is looked
   up here stays) */
static ModFile *at(uint32_t no) { return no && no <= MAX_FILES ? g_files[no - 1] : NULL; }

void moddev_get(uint32_t no) { ModFile *m = at(no); if (m) __atomic_add_fetch(&m->refs, 1, __ATOMIC_RELAXED); }
void moddev_put(uint32_t no, bool can_sleep)
{
    ModFile *m = at(no);
    if (!m || __atomic_sub_fetch(&m->refs, 1, __ATOMIC_ACQ_REL)) return;
    uint64_t f = spin_lock_irqsave(&g_lock);
    g_files[no - 1] = NULL;
    spin_unlock_irqrestore(&g_lock, f);
    m->ops->release(m->file, can_sleep);
    kfree(m);
}
int64_t moddev_ioctl(uint32_t no, uint32_t request, uint64_t arg)
{
    ModFile *m = at(no);
    return m && m->ops->ioctl ? m->ops->ioctl(m->file, request, arg) : -25;        /* -ENOTTY */
}
uint32_t moddev_poll(uint32_t no, WaitQueue **wq)
{
    ModFile *m = at(no);
    return m && m->ops->poll ? m->ops->poll(m->file, wq) : 0;
}
int64_t moddev_read(uint32_t no, uint64_t ubuf, uint64_t len, bool nonblock)
{
    ModFile *m = at(no);
    return m && m->ops->read ? m->ops->read(m->file, ubuf, len, nonblock) : -22;
}
uint32_t moddev_rdev(uint32_t no) { ModFile *m = at(no); return m ? m->rdev : 0; }
void *moddev_file(const VfsFile *f, const ModDevOps *ops)
{
    ModFile *m = f->node.first_cluster == DEV_MODULE ? at(f->current_cluster) : NULL;
    return m && m->ops == ops ? m->file : NULL;
}

uint64_t *moddev_mmap(uint32_t no, uint64_t offset, uint64_t pages, uint32_t prot, int64_t *err)
{
    ModFile *m = at(no);
    *err = -19;                                       /* -ENODEV */
    if (!m || !m->ops->mmap) return NULL;
    *err = -12;
    if (!pages || pages > (16ull << 30) / PAGE_SIZE) return NULL;
    uint64_t *pte = kmalloc(pages * sizeof *pte);
    if (!pte) return NULL;
    if ((*err = m->ops->mmap(m->file, offset, pages, prot, pte)) == 0) return pte;
    kfree(pte);
    return NULL;
}
void moddev_unpin(uint64_t *pte, uint64_t pages)
{
    for (uint64_t i = 0; i < pages; i++)
        if (pte[i] & PAGE_SHARED_REF) pmm_free_page((void *)(uintptr_t)(pte[i] & PAGE_ADDR_MASK));
    kfree(pte);
}
