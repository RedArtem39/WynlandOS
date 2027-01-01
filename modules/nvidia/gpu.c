/*
 * WynlandOS - nvidia.ko: the cards: finding them, their PCI registers,
 * interrupts and firmware, and starting them
 * (NVIDIA's own for Linux: nv_pci_probe_body(), nv_start_device())
 */
/* (before nv.h includes nv-firmware.h) */
#define NV_FIRMWARE_FOR_NAME(name) "/lib/firmware/nvidia/" NV_VERSION "/" name ".bin"
#include "canopy.h"
#include <wynland/acpi.h>
#include <wynland/pci.h>
#include <wynland/vfs.h>
#include <wynland/boot_info.h>

NvGpu *g_nvgpus, g_nvctl;

/* ---- PCI registers ------------------------------------------------------ */

/* past the first 256 bytes only by ACPI's window (MCFG) */
static bool cfg_read(uint8_t b, uint8_t s, uint8_t f, uint32_t off, uint32_t *v)
{
    if (off < 0x100) { *v = pci_read_config(b, s, f, (uint8_t)off); return true; }
    return acpi_pci_cfg_read(b, s, f, (uint16_t)off, v);
}
static bool cfg_write(uint8_t b, uint8_t s, uint8_t f, uint32_t off, uint32_t v)
{
    if (off < 0x100) { pci_write_config(b, s, f, (uint8_t)off, v); return true; }
    return acpi_pci_cfg_write(b, s, f, (uint16_t)off, v);
}

/* the core's handle of a PCI function: its address, never NULL */
#define HANDLE(b, s, f) ((void *)(0x10000ull | (b) << 8 | (s) << 3 | (f)))
#define HB(h) ((uint8_t)((uint64_t)(h) >> 8))
#define HS(h) ((uint8_t)((uint64_t)(h) >> 3 & 31))
#define HF(h) ((uint8_t)((uint64_t)(h) & 7))

void *os_pci_init_handle(NvU32 domain, NvU8 b, NvU8 s, NvU8 f, NvU16 *vendor, NvU16 *device)
{
    if (domain) return NULL;
    uint32_t id = pci_read_config(b, s, f, 0);
    if ((id & 0xFFFF) == 0xFFFF) return NULL;
    if (vendor) *vendor = (NvU16)id;
    if (device) *device = (NvU16)(id >> 16);
    return HANDLE(b, s, f);
}
static NV_STATUS rd(void *h, uint32_t off, uint32_t size, uint32_t *v)
{
    *v = ~0u;
    if (off + size > 0x1000 || !cfg_read(HB(h), HS(h), HF(h), off & ~3u, v)) return NV_ERR_NOT_SUPPORTED;
    *v >>= (off & 3) * 8;
    return NV_OK;
}
static NV_STATUS wr(void *h, uint32_t off, uint32_t size, uint32_t v)
{
    if (off + size > 0x1000) return NV_ERR_NOT_SUPPORTED;
    if (size < 4) {
        uint32_t old, sh = (off & 3) * 8, m = (size == 1 ? 0xFFu : 0xFFFFu) << sh;
        if (!cfg_read(HB(h), HS(h), HF(h), off & ~3u, &old)) return NV_ERR_NOT_SUPPORTED;
        /* (the status register's bits are cleared by writing ones: not along with the command's) */
        if ((off & ~3u) == 4 && off < 6) old &= 0xFFFF;
        v = (old & ~m) | ((v << sh) & m);
    }
    return cfg_write(HB(h), HS(h), HF(h), off & ~3u, v) ? NV_OK : NV_ERR_NOT_SUPPORTED;
}
NV_STATUS os_pci_read_byte(void *h, NvU32 off, NvU8 *v)   { uint32_t x; NV_STATUS s = rd(h, off, 1, &x); *v = (NvU8)x; return s; }
NV_STATUS os_pci_read_word(void *h, NvU32 off, NvU16 *v)  { uint32_t x; NV_STATUS s = rd(h, off, 2, &x); *v = (NvU16)x; return s; }
NV_STATUS os_pci_read_dword(void *h, NvU32 off, NvU32 *v) { return rd(h, off, 4, v); }
NV_STATUS os_pci_write_byte(void *h, NvU32 off, NvU8 v)   { return wr(h, off, 1, v); }
NV_STATUS os_pci_write_word(void *h, NvU32 off, NvU16 v)  { return wr(h, off, 2, v); }
NV_STATUS os_pci_write_dword(void *h, NvU32 off, NvU32 v) { return wr(h, off, 4, v); }
NvBool os_pci_remove_supported(void) { return NV_FALSE; }
void os_pci_remove(void *h) { (void)h; }
NV_STATUS os_enable_pci_req_atomics(void *h, enum os_pci_req_atomics_type t) { (void)h; (void)t; return NV_ERR_NOT_SUPPORTED; }
NvBool os_is_bif_reset_supported(void *h) { (void)h; return NV_TRUE; }

/* the card's serial number, in a capability of NVIDIA's own */
NV_STATUS nv_pci_read_gpu_pdi_from_dvsec(nv_state_t *nv, NvU64 *pdi)
{
    NvGpu *g = nv_gpu(nv);
    uint32_t off = 0x100, h[5];
    for (int i = 0; i < 64 && off >= 0x100 && off <= 0xFEC; i++) {
        if (!cfg_read(g->bus, g->slot, g->func, off, &h[0]) || !h[0] || h[0] == ~0u) break;
        if ((h[0] & 0xFFFF) == 0x23) {
            for (uint32_t k = 1; k < 5; k++) if (!cfg_read(g->bus, g->slot, g->func, off + k * 4, &h[k])) return NV_ERR_NOT_SUPPORTED;
            if ((h[1] & 0xFFFF) == 0x10DE && h[1] >> 20 >= 0x14 && (h[2] & 0xFFFF) == 3) {
                *pdi = (uint64_t)h[4] << 32 | h[3];
                return *pdi && *pdi != ~0ull ? NV_OK : NV_ERR_NOT_SUPPORTED;
            }
        }
        off = h[0] >> 20 & 0xFFC;
    }
    return NV_ERR_NOT_SUPPORTED;
}

/* ---- interrupts --------------------------------------------------------- */

/* All of the card's messages come as one vector to the boot core
   (kernel/irq.c), one after the other: the core takes no two at once. */
static void bottom(void *arg)
{
    NvGpu *g = arg;
    __atomic_store_n(&g->bh_queued, false, __ATOMIC_SEQ_CST);
    if (!g->lost) rm_isr_bh(NULL, &g->nv);
}
static void bottom_unlocked(void *arg)
{
    NvGpu *g = arg;
    __atomic_store_n(&g->bh2_queued, false, __ATOMIC_SEQ_CST);
    if (!g->lost) rm_isr_bh_unlocked(NULL, &g->nv);
}
static void interrupt(void)
{
    NvCpu *c = &g_nvcpu[this_cpu()->id];
    c->isr++;
    for (NvGpu *g = g_nvgpus; g; g = g->next) {
        if (!g->bh || g->lost) continue;
        NvU32 faults = 0, more = 0;
        g->irqs++;
        rm_gpu_handle_mmu_faults(NULL, &g->nv, &faults);
        rm_isr(NULL, &g->nv, &more);
        if (more && !__atomic_exchange_n(&g->bh_queued, true, __ATOMIC_SEQ_CST) && !nv_queue(g->bh, bottom, g)) g->bh_queued = false;
        if (!more && faults && !__atomic_exchange_n(&g->bh2_queued, true, __ATOMIC_SEQ_CST) && !nv_queue(g->bh, bottom_unlocked, g)) g->bh2_queued = false;
    }
    c->isr--;
}
nv_soc_irq_type_t nv_get_current_irq_type(nv_state_t *nv) { (void)nv; return NV_SOC_IRQ_INVALID_TYPE; }
NV_STATUS nv_get_current_irq_priv_data(nv_state_t *nv, NvU32 *p) { (void)nv; (void)p; return NV_ERR_GENERIC; }
void nv_schedule_uvm_isr(nv_state_t *nv) { (void)nv; }

static uint8_t cap_find(const NvGpu *g, uint8_t id)
{
    if (!(pci_read_config(g->bus, g->slot, g->func, 4) >> 16 & 0x10)) return 0;
    uint8_t p = (uint8_t)pci_read_config(g->bus, g->slot, g->func, 0x34) & 0xFC;
    for (int i = 0; p >= 0x40 && i < 48; i++) {
        uint32_t c = pci_read_config(g->bus, g->slot, g->func, p);
        if ((c & 0xFF) == id) return p;
        p = (uint8_t)(c >> 8) & 0xFC;
    }
    return 0;
}

static uint64_t bar_at(const NvGpu *g, uint32_t i)
{
    uint32_t lo = pci_read_config(g->bus, g->slot, g->func, (uint8_t)(0x10 + i * 4));
    uint64_t a = lo & ~0xFull;
    if ((lo & 6) == 4) a |= (uint64_t)pci_read_config(g->bus, g->slot, g->func, (uint8_t)(0x14 + i * 4)) << 32;
    return a;
}

static bool interrupts_on(NvGpu *g)
{
    const uint32_t addr = 0xFEE00000u | (uint32_t)g_cpus[0].apic_id << 12;
    uint8_t c = rm_is_msix_allowed(NULL, &g->nv) ? cap_find(g, 0x11) : 0;
    if (c) {
        uint32_t ctl = pci_read_config(g->bus, g->slot, g->func, c), tab = pci_read_config(g->bus, g->slot, g->func, c + 4);
        uint32_t n = (ctl >> 16 & 0x7FF) + 1;
        volatile uint32_t *t = os_map_kernel_space(bar_at(g, tab & 7) + (tab & ~7u), n * 16, NV_MEMORY_UNCACHED);
        if (!t) return false;
        /* masked as a whole while the table is filled in */
        pci_write_config(g->bus, g->slot, g->func, c, (ctl & 0x3FFFFFFF) | 0xC0000000u);
        const uint32_t use = n < NV_RM_MAX_MSIX_LINES ? n : NV_RM_MAX_MSIX_LINES;
        for (uint32_t i = 0; i < n; i++) {
            t[i * 4] = addr; t[i * 4 + 1] = 0; t[i * 4 + 2] = VEC_MODULE;
            t[i * 4 + 3] = i < use ? 0 : 1;
        }
        (void)t[0];
        os_unmap_kernel_space((void *)t, n * 16);
        pci_write_config(g->bus, g->slot, g->func, c, (ctl & 0x3FFFFFFF) | 0x80000000u);
        g->nv.flags |= NV_FLAG_USES_MSIX;
    } else if ((c = cap_find(g, 5))) {
        uint32_t ctl = pci_read_config(g->bus, g->slot, g->func, c);
        pci_write_config(g->bus, g->slot, g->func, c + 4, addr);
        if (ctl >> 16 & 0x80) {
            pci_write_config(g->bus, g->slot, g->func, c + 8, 0);
            pci_write_config(g->bus, g->slot, g->func, c + 12, VEC_MODULE);
        } else {
            pci_write_config(g->bus, g->slot, g->func, c + 8, VEC_MODULE);
        }
        pci_write_config(g->bus, g->slot, g->func, c, (ctl & ~(7u << 20)) | 1u << 16);    /* one message */
        g->nv.flags |= NV_FLAG_USES_MSI;
    } else {
        nv_say("no MSI-X and no MSI: the card cannot be used");
        return false;
    }
    g->nv.interrupt_line = VEC_MODULE;
    return true;
}
static void interrupts_off(NvGpu *g)
{
    uint8_t c;
    if ((g->nv.flags & NV_FLAG_USES_MSIX) && (c = cap_find(g, 0x11)))
        pci_write_config(g->bus, g->slot, g->func, c, pci_read_config(g->bus, g->slot, g->func, c) & 0x7FFFFFFF);
    if ((g->nv.flags & NV_FLAG_USES_MSI) && (c = cap_find(g, 5)))
        pci_write_config(g->bus, g->slot, g->func, c, pci_read_config(g->bus, g->slot, g->func, c) & ~(1u << 16));
    g->nv.flags &= ~(NV_FLAG_USES_MSIX | NV_FLAG_USES_MSI);
}

/* ---- firmware ----------------------------------------------------------- */

const void *nv_get_firmware(nv_state_t *nv, nv_firmware_type_t type, nv_firmware_chip_family_t family, const void **buf, NvU32 *size)
{
    (void)nv;
    const char *path = nv_firmware_for_chip_family(type, family);
    void *mem = NULL;
    VfsFile *f = *path ? vfs_open(path) : NULL;
    if (!f) { if (type != NV_FIRMWARE_TYPE_GSP_LOG) nv_say("no firmware file %s", path); return NULL; }
    const uint64_t n = f->node.size;
    if (n && n < (512u << 20) && os_alloc_mem(&mem, n) == NV_OK) {
        uint64_t at = 0;
        while (at < n) {
            int r = vfs_read(f, (char *)mem + at, (uint32_t)(n - at < 1u << 20 ? n - at : 1u << 20));
            if (r <= 0) break;
            at += (uint32_t)r;
        }
        if (at < n) { nv_say("%s: read %llu of %llu bytes", path, at, n); os_free_mem(mem); mem = NULL; }
    }
    vfs_close(f);
    if (!mem) return NULL;
    nv_say("firmware %s, %u KB", path, (NvU32)(n >> 10));
    *buf = mem;
    *size = (NvU32)n;
    return mem;
}
void nv_put_firmware(const void *h) { os_free_mem((void *)h); }

/* ---- what the core asks of a card --------------------------------------- */

NvU32 nv_get_dev_minor(nv_state_t *nv) { return nv_gpu(nv)->minor; }
nv_state_t *nv_get_ctl_state(void) { return &g_nvctl.nv; }
nv_state_t *nv_get_adapter_state(NvU32 domain, NvU8 bus, NvU8 slot)
{
    for (NvGpu *g = g_nvgpus; g && !domain; g = g->next) if (g->bus == bus && g->slot == slot) return &g->nv;
    return NULL;
}
NvBool nv_is_gpu_accessible(nv_state_t *nv) { return !nv_gpu(nv)->lost; }
NvBool nv_match_gpu_os_info(nv_state_t *nv, void *os) { return nv->os_state == os; }

/* the screen the firmware left on, when it is in this card's memory: the
   core keeps its hands off it */
void nv_get_screen_info(nv_state_t *nv, NvU64 *phys, NvU32 *w, NvU32 *h, NvU32 *depth, NvU32 *pitch, NvU64 *size)
{
    extern BootInfo *g_boot_info;
    const BootInfo *b = g_boot_info;
    *phys = *size = 0;
    *w = *h = *depth = *pitch = 0;
    if (!b || !nv->fb || !b->fb_addr || b->fb_addr < nv->fb->cpu_address || b->fb_addr >= nv->fb->cpu_address + nv->fb->size) return;
    *phys = b->fb_addr; *w = b->fb_width; *h = b->fb_height; *depth = b->fb_bpp ? b->fb_bpp : 32; *pitch = b->fb_pitch;
    *size = (NvU64)b->fb_pitch * b->fb_height;
}

/* ---- starting ----------------------------------------------------------- */

/* the memory ranges: address and size of each, the core's 0 registers,
   1 memory window, 2 the third */
static void bars(NvGpu *g)
{
    uint64_t f;
    /* sized by writing ones: not to be read by anybody meanwhile */
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(f) :: "memory");
    const uint32_t cmd = pci_read_config(g->bus, g->slot, g->func, 4) & 0xFFFF;
    pci_write_config(g->bus, g->slot, g->func, 4, cmd & ~3u);
    for (uint32_t i = 0, k = 0; i < 6 && k < NV_GPU_NUM_BARS; i++) {
        const uint8_t r = (uint8_t)(0x10 + i * 4);
        uint32_t lo = pci_read_config(g->bus, g->slot, g->func, r), hi = 0;
        if (lo & 1) continue;                         /* I/O ports */
        const bool wide = (lo & 6) == 4;
        if (wide) hi = pci_read_config(g->bus, g->slot, g->func, r + 4);
        pci_write_config(g->bus, g->slot, g->func, r, ~0u);
        uint64_t m = pci_read_config(g->bus, g->slot, g->func, r) & ~0xFu;
        pci_write_config(g->bus, g->slot, g->func, r, lo);
        if (wide) {
            pci_write_config(g->bus, g->slot, g->func, r + 4, ~0u);
            m |= (uint64_t)pci_read_config(g->bus, g->slot, g->func, r + 4) << 32;
            pci_write_config(g->bus, g->slot, g->func, r + 4, hi);
        } else if (m) {
            m |= 0xFFFFFFFF00000000ull;
        }
        const uint64_t at = (uint64_t)hi << 32 | (lo & ~0xFu);
        if (m && at) {
            g->nv.bars[k].offset = r;
            g->nv.bars[k].cpu_address = at;
            g->nv.bars[k].size = ~m + 1;
            k++;
        }
        if (wide) i++;
    }
    pci_write_config(g->bus, g->slot, g->func, 4, cmd);
    if (f & 0x200) __asm__ volatile("sti" ::: "memory");
}

static bool start_card(NvGpu *g)
{
    nv_state_t *nv = &g->nv;
    const uint32_t id = pci_read_config(g->bus, g->slot, g->func, 0), cls = pci_read_config(g->bus, g->slot, g->func, 8),
                   sub = pci_read_config(g->bus, g->slot, g->func, 0x2C);
    if (!rm_wait_for_bar_firewall(NULL, 0, g->bus, g->slot, g->func, (NvU16)(id >> 16), (NvU16)(sub >> 16))) {
        nv_say("the card does not answer (its firewall stays up)");
        return false;
    }
    if (!rm_is_supported_pci_device((NvU8)(cls >> 24), (NvU8)(cls >> 16), (NvU16)id, (NvU16)(id >> 16), (NvU16)sub, (NvU16)(sub >> 16), NV_FALSE)) {
        nv_say("a card this driver does not know (too old)");
        return false;
    }
    bars(g);
    /* registers and bus mastering on, the old interrupt line off */
    pci_write_config(g->bus, g->slot, g->func, 4, (pci_read_config(g->bus, g->slot, g->func, 4) & 0xFFFF) | 0x406);

    memcpy(nv->cached_gpu_info.vbios_version, "??.??.??.??.??", 15);
    nv->os_state = g;
    nv->handle = HANDLE(g->bus, g->slot, g->func);
    nv->regs = &nv->bars[NV_GPU_BAR_INDEX_REGS];
    nv->fb = &nv->bars[NV_GPU_BAR_INDEX_FB];
    nv->pci_info.vendor_id = (NvU16)id;
    nv->pci_info.device_id = (NvU16)(id >> 16);
    nv->subsystem_vendor = (NvU16)sub;
    nv->subsystem_id = (NvU16)(sub >> 16);
    nv->pci_info.bus = g->bus;
    nv->pci_info.slot = g->slot;
    nv->pci_info.function = g->func;
    nv->dma_dev = &g->dma;
    nv->dma_mask = 0xFFFFFFFF;
    nv->cpu_numa_node_id = -1;
    g->dma.addressable_range.limit = 0xFFFFFFFF;
    g->safe_to_mmap = g->revoked = true;
    NvU64 phys, size;
    NvU32 a, b, c, d;
    nv_get_screen_info(nv, &phys, &a, &b, &c, &d, &size);
    nv->primary_vga = phys != 0;
    for (int i = 0; i < NV_GPU_NUM_BARS; i++) nv_say("BAR %d: 0x%llx, %llu MB", i, nv->bars[i].cpu_address, nv->bars[i].size >> 20);
    if (!nv->regs->size || !nv->fb->size) { nv_say("its memory ranges are not set up"); return false; }

    if (os_alloc_mutex(&g->mmap_lock) != NV_OK || !rm_init_event_locks(NULL, nv)) return false;
    if (rm_is_supported_device(NULL, nv) != NV_OK) { nv_say("the core does not support this card"); goto no_state; }
    if (!rm_init_private_state(NULL, nv)) { nv_say("rm_init_private_state failed"); goto no_state; }
    rm_set_rm_firmware_requested(NULL, nv);
    if (!(nv->queue = nv_queue_new()) || !(g->bh = nv_queue_new()) || !interrupts_on(g)) goto no_start;
    nv_say("starting the card (its firmware boots: some seconds)");
    uint64_t t0 = timer_get_ms();
    if (!rm_init_adapter(NULL, nv)) {
        nv_say("rm_init_adapter failed after %llu ms, %llu interrupts", timer_get_ms() - t0, g->irqs);
        rm_disable_adapter(NULL, nv);
        interrupts_off(g);
        rm_shutdown_adapter(NULL, nv);
        goto no_start;
    }
    rm_get_gpu_uuid_raw(NULL, nv);
    nv->flags |= NV_FLAG_INITIALIZED;
    rm_notify_gpu_addition(NULL, nv);
    nv_say("the card is up after %llu ms, %llu interrupts", timer_get_ms() - t0, g->irqs);
    return true;

no_start:
    interrupts_off(g);
    rm_free_private_state(NULL, nv);
no_state:
    rm_destroy_event_locks(NULL, nv);
    return false;
}

/* the picture's writers off the card's memory while it starts; for good
   when it did not (it may take no write at all then) */
static bool start(NvGpu *g)
{
    extern bool simpledrm_detach(void);
    extern void simpledrm_attach(void);
    const bool off = simpledrm_detach();
    if (!start_card(g)) { nv_say("the screen stays as it is: nobody draws on this card any more"); return false; }
    if (off) simpledrm_attach();
    return true;
}

int nv_probe(void)
{
    int up = 0;
    uint32_t minor = 0;
    g_nvctl.nv.os_state = &g_nvctl;
    g_nvctl.nv.flags = NV_FLAG_CONTROL;
    g_nvctl.nv.pci_info.domain = 0xFFFF;
    g_nvctl.minor = 255;
    os_alloc_mutex(&g_nvctl.mmap_lock);
    rm_init_event_locks(NULL, &g_nvctl.nv);
    for (uint32_t b = 0; b < 256; b++)
        for (uint32_t s = 0; s < 32; s++) {
            if ((pci_read_config((uint8_t)b, (uint8_t)s, 0, 0) & 0xFFFF) != 0x10DE) continue;
            if (pci_read_config((uint8_t)b, (uint8_t)s, 0, 8) >> 24 != 3) continue;     /* a display controller */
            NvGpu *g = kmalloc(sizeof *g);
            if (!g) return up;
            memset(g, 0, sizeof *g);
            g->bus = (uint8_t)b; g->slot = (uint8_t)s;
            g->minor = minor++;
            nv_say("a card at %02x:%02x.0, device %04x", b, s, pci_read_config((uint8_t)b, (uint8_t)s, 0, 0) >> 16);
            NvGpu **p = &g_nvgpus;
            while (*p) p = &(*p)->next;
            *p = g;                                   /* (the core looks it up while it starts) */
            irq_module_handler(interrupt);
            if ((g->ready = start(g))) up++;
            else g->lost = true;
        }
    return up;
}
