/*
 * WynlandOS - AHCI SATA Driver Implementation
 */

#include <wynland/smp.h>
#include <wynland/sched.h>
#include <wynland/sched.h>
#include <wynland/ahci.h>
#include <wynland/nvme.h>
#include <wynland/disklabel.h>
#include <wynland/pci.h>
#include <wynland/vmm.h>
#include <wynland/heap.h>
#include <wynland/pmm.h>
#include <wynland/types.h>
#include <wynland/spinlock.h>

extern void serial_write_string(const char *str);


static volatile HbaMem *hba_mem = NULL;
int sata_port_num = -1;

static uint8_t *bounce(void);

/* The live boot (boot/boot.c LiveLoad): the loader read our disk, LBA 0 to
   the end of the root partition, into RAM. Reads and writes are memcpy
   then; no disk controller is touched at all (a writing goes away with
   the power: a live system).
   Sparse: a piece the system left all zeros (its free space) gets no
   memory from the loader -- its table entry is 0. Here it gets a list of
   pages at its first write, and a page at the first write into it; reads
   of what was never written are zeros. So the root can be a few GB while
   only what is written costs RAM (leaf's Chromium did not fit in 2 GB). */
#define PIECE_PAGES (RAMDISK_CHUNK / PAGE_SIZE)
static const uint64_t *g_ram = NULL;   /* the pieces' physical addresses (0: sparse) */
static uint64_t g_ram_sectors = 0;
static uint64_t **g_sparse = NULL;     /* a sparse piece's pages, once written (NULL: all zeros) */
static uint64_t g_pieces = 0;
static Spinlock g_sparse_lock = SPINLOCK_INIT("live sparse");

static void map_wb(uint64_t phys, uint64_t size)
{
    PageTable *k = vmm_get_kernel_pml4();
    for (uint64_t off = 0; off < size; off += PAGE_SIZE)
        vmm_map_page(k, HHDM_BASE + phys + off, phys + off, PAGE_WRITE | PAGE_NX);
}

void ahci_live_init(BootInfo *bi)
{
    if (!bi || !bi->ramdisk_addr || bi->ramdisk_size < 512) return;
    uint64_t n = (bi->ramdisk_size + RAMDISK_CHUNK - 1) / RAMDISK_CHUNK;
    map_wb(bi->ramdisk_addr, n * 8);
    const uint64_t *t = (const uint64_t *)P2V(bi->ramdisk_addr);
    uint64_t sparse = 0;
    for (uint64_t i = 0; i < n; i++) {
        if (t[i]) map_wb(t[i], RAMDISK_CHUNK);
        else sparse++;
    }
    g_pieces = n;   /* (the table of sparse pieces: at the first write -- this runs before the heap) */
    g_ram = t;
    g_ram_sectors = bi->ramdisk_size / 512;
    {
        extern void uint_to_str(uint64_t val, char *buf);
        char b[24];
        serial_write_string("AHCI: live: ");
        uint_to_str(bi->ramdisk_size >> 20, b); serial_write_string(b);
        serial_write_string(" MB, of it in RAM ");
        uint_to_str(((n - sparse) * RAMDISK_CHUNK) >> 20, b); serial_write_string(b);
        serial_write_string(" MB (the rest on first write)\r\n");
    }
}

/* the bytes of a sparse piece's page: its frame, made (zeroed) on a write;
   NULL on a read of a page never written, or when memory ran out */
static uint8_t *sparse_page(uint64_t piece, uint64_t page, bool write)
{
    if (!g_sparse) {
        if (!write) return NULL;
        uint64_t **tab = (uint64_t **)kmalloc(g_pieces * sizeof(uint64_t *));
        if (!tab) { serial_write_string("AHCI: live: no memory: the table\r\n"); return NULL; }
        memset(tab, 0, g_pieces * sizeof(uint64_t *));
        uint64_t f = spin_lock_irqsave(&g_sparse_lock);
        if (!g_sparse) { g_sparse = tab; tab = NULL; }
        spin_unlock_irqrestore(&g_sparse_lock, f);
        if (tab) kfree(tab);
    }
    uint64_t *pages = g_sparse[piece];
    if (!pages) {
        if (!write) return NULL;
        uint64_t *np = (uint64_t *)kmalloc(PIECE_PAGES * sizeof(uint64_t));
        if (!np) { serial_write_string("AHCI: live: no memory: a piece's list\r\n"); return NULL; }
        memset(np, 0, PIECE_PAGES * sizeof(uint64_t));
        uint64_t f = spin_lock_irqsave(&g_sparse_lock);
        if (!g_sparse[piece]) { g_sparse[piece] = np; np = NULL; }
        pages = g_sparse[piece];
        spin_unlock_irqrestore(&g_sparse_lock, f);
        if (np) kfree(np);
    }
    if (!pages[page]) {
        if (!write) return NULL;
        void *fr = pmm_alloc_page();
        if (!fr) {
            extern uint64_t pmm_get_free_memory(void);
            extern void uint_to_str(uint64_t val, char *buf);
            char b[24];
            serial_write_string("AHCI: live: no memory: a page; free MB ");
            uint_to_str(pmm_get_free_memory() >> 20, b); serial_write_string(b);
            serial_write_string("\r\n");
            return NULL;
        }
        memset(P2V((uint64_t)(uintptr_t)fr), 0, PAGE_SIZE);
        uint64_t f = spin_lock_irqsave(&g_sparse_lock);
        if (!pages[page]) { pages[page] = (uint64_t)(uintptr_t)fr; fr = NULL; }
        spin_unlock_irqrestore(&g_sparse_lock, f);
        if (fr) pmm_free_page(fr);
    }
    return (uint8_t *)P2V(pages[page]);
}

static bool ram_io(uint32_t lba, uint32_t count, uint8_t *buf, bool write)
{
    if ((uint64_t)lba + count > g_ram_sectors) return false;
    uint64_t pos = (uint64_t)lba * 512, left = (uint64_t)count * 512;
    while (left) {
        uint64_t piece = pos / RAMDISK_CHUNK, off = pos % RAMDISK_CHUNK;
        uint64_t n;
        uint8_t *mem;
        if (g_ram[piece]) {
            n = RAMDISK_CHUNK - off;
            mem = (uint8_t *)P2V(g_ram[piece]) + off;
        } else {
            /* a sparse piece: a page at a time */
            n = PAGE_SIZE - off % PAGE_SIZE;
            mem = sparse_page(piece, off / PAGE_SIZE, write);
            if (mem) mem += off % PAGE_SIZE;
            else if (write) {
                serial_write_string("AHCI: live: out of memory for a write\r\n");
                return false;
            }
        }
        if (n > left) n = left;
        if (write) memcpy(mem, buf, n);
        else if (mem) memcpy(buf, mem, n);
        else memset(buf, 0, n);
        buf += n; pos += n; left -= n;
    }
    return true;
}

/* sectors a filesystem freed: a sparse piece's pages wholly inside give
   their memory back (a TRIM for the RAM) -- leaf's downloaded packages,
   deleted after their install, kept hundreds of MB otherwise */
void ahci_live_discard(uint64_t lba, uint64_t count)
{
    if (!g_ram || !g_sparse) return;
    uint64_t start = lba * 512, end = (lba + count) * 512;
    uint64_t pos = (start + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    for (; pos + PAGE_SIZE <= end; pos += PAGE_SIZE) {
        uint64_t piece = pos / RAMDISK_CHUNK;
        if (piece >= g_pieces || g_ram[piece]) continue;   /* (the loader's pieces: whole) */
        uint64_t *pages = g_sparse[piece];
        if (!pages) continue;
        uint64_t pg = (pos % RAMDISK_CHUNK) / PAGE_SIZE;
        uint64_t f = spin_lock_irqsave(&g_sparse_lock);
        uint64_t fr = pages[pg];
        pages[pg] = 0;
        spin_unlock_irqrestore(&g_sparse_lock, f);
        if (fr) pmm_free_page((void *)(uintptr_t)fr);
    }
}

bool ahci_live(void) { return g_ram != NULL; }

void ahci_init(void) {
    if (g_ram) {
        serial_write_string("AHCI: live boot -- the system runs from RAM; no disk is touched.\r\n");
        return;
    }
    if (nvme_init()) {
        serial_write_string("AHCI: NVMe boot disk present; SATA path skipped.\r\n");
        return;
    }
    (void)bounce();
    serial_write_string("AHCI: Scanning PCI for SATA controller...\r\n");
    PciDevice dev;
    if (!pci_find_device(0x01, 0x06, &dev)) {
        serial_write_string("AHCI Error: No SATA AHCI controller found on PCI bus!\r\n");
        return;
    }
    
    serial_write_string("AHCI: Found SATA controller.\r\n");
    
    // Map the BAR5 MMIO space
    uint64_t bar5_addr = dev.bar5 & 0xFFFFFFF0; // Clear flag bits
    hba_mem = (volatile HbaMem *)vmm_map_mmio(bar5_addr, sizeof(HbaMem));

    // Enable AHCI globally
    hba_mem->ghc |= (1U << 31); // Set AHCI Enable (AE)


    
    // Print controller version
    serial_write_string("AHCI: Controller version: ");
    char ver_buf[16];
    extern void uint_to_hex(uint64_t val, char *buf);
    uint_to_hex(hba_mem->vs, ver_buf);
    serial_write_string(ver_buf);
    serial_write_string("\r\n");
    
    // Find first active SATA port
    uint32_t pi = hba_mem->pi;
    for (int i = 0; i < 32; i++) {
        if (pi & (1 << i)) {
            volatile HbaPort *port = &hba_mem->ports[i];
            uint32_t ssts = port->ssts;
            uint8_t ipm = (ssts >> 8) & 0x0F;
            uint8_t det = ssts & 0x0F;
            
            if (det == 3 && ipm == 1 && port->sig == SATA_SIG_ATA) {
                serial_write_string("AHCI: Found SATA drive on port ");
                char port_buf[8];
                extern void uint_to_str(uint64_t val, char *buf);
                uint_to_str(i, port_buf);
                serial_write_string(port_buf);
                serial_write_string("\r\n");
                
                sata_port_num = i;
                break;
            }
        }
    }
    
    if (sata_port_num == -1) {
        serial_write_string("AHCI Error: No active SATA drive found!\r\n");
        return;
    }
    
    // Initialize the selected port
    volatile HbaPort *port = &hba_mem->ports[sata_port_num];
    
    // 1. Stop port command execution
    port->cmd &= ~0x0001; // ST = 0
    port->cmd &= ~0x0010; // FRE = 0
    while (port->cmd & 0x8000 || port->cmd & 0x4000); // Wait for CR and FR to clear
    
    // 2. Allocate and set Command List Base and FIS Base
    // Allocate 1 physical page (4096 bytes) for Command List (1024 bytes) and FIS (256 bytes)
    void *cl_phys = pmm_alloc_page();
    memset(P2V((uint64_t)(uintptr_t)cl_phys), 0, 4096);
    
    uint64_t cl_addr = (uint64_t)(uintptr_t)cl_phys;
    uint64_t fis_addr = cl_addr + 1024;
    uint64_t ct_addr = cl_addr + 2048; // Command table base
    
    port->clb = (uint32_t)cl_addr;
    port->clbu = (uint32_t)(cl_addr >> 32);
    
    port->fb = (uint32_t)fis_addr;
    port->fbu = (uint32_t)(fis_addr >> 32);
    
    // 3. Set command headers
    HbaCmdHeader *cmd_header = (HbaCmdHeader *)P2V(cl_addr);
    for (int i = 0; i < 32; i++) {
        cmd_header[i].flags0 = 5; // CFL = 5 dwords (20 bytes)
        cmd_header[i].flags1 = 0;
        cmd_header[i].prdtl = 8; // 8 PRDT entries
        uint64_t port_ct_addr = ct_addr + i * 256;
        cmd_header[i].ctba = (uint32_t)port_ct_addr;
        cmd_header[i].ctbau = (uint32_t)(port_ct_addr >> 32);
    }
    
    // 4. Start port command execution
    while (port->cmd & 0x8000); // Wait for CR to clear
    port->serr = 0xFFFFFFFF; // Clear SATA errors
    port->is = 0xFFFFFFFF;   // Clear pending interrupts
    port->cmd |= 0x0010; // FRE = 1
    port->cmd |= 0x0001; // ST = 1
    
    serial_write_string("AHCI: Port initialized successfully.\r\n");

    /* only our own disk (disklabel.h): another one -- a real machine's
       Windows disk -- is never written */
    uint8_t *lba0 = (uint8_t *)kmalloc(512);
    if (!lba0 || !ahci_read(0, 1, lba0) || !wyn_disk_is_ours(lba0)) {
        serial_write_string("AHCI: the SATA disk is not a WynlandOS disk -- left alone.\r\n");
        sata_port_num = -1;
    }
    if (lba0) kfree(lba0);
}

/* ahci_read - read sectors from SATA disk via AHCI DMA */
/* After a Task File Error the port stays in an error state: every later
   command fails too. Stop the command engine, clear the error bits and
   start it again (AHCI 1.3, 6.2.2.1), and say what failed. */
static void ahci_recover(volatile HbaPort *port, const char *op, uint32_t lba, uint32_t count, uint64_t phys)
{
    extern void uint_to_hex(uint64_t val, char *buf);
    char b[32];
    serial_write_string("AHCI "); serial_write_string(op);
    serial_write_string(" error: lba="); uint_to_hex(lba, b); serial_write_string(b);
    serial_write_string(" count="); uint_to_hex(count, b); serial_write_string(b);
    serial_write_string(" phys="); uint_to_hex(phys, b); serial_write_string(b);
    serial_write_string(" tfd="); uint_to_hex(port->tfd, b); serial_write_string(b);
    serial_write_string(" serr="); uint_to_hex(port->serr, b); serial_write_string(b);
    serial_write_string("\r\n");
    port->cmd &= ~0x0001u;                      /* ST off */
    for (int i = 0; i < 1000000 && (port->cmd & 0x8000u); i++) { } /* CR clears */
    port->serr = 0xFFFFFFFF;
    port->is = 0xFFFFFFFF;
    port->cmd |= 0x0001u;                       /* ST on */
}

/* DMA goes to ONE physical range (a single PRDT entry, from the
   buffer's first byte). A kernel heap buffer is only virtually
   contiguous: one crossing a page boundary had the device write its
   second part into whatever frame follows the first -- someone else's
   memory, and the caller got garbage (block numbers far past the disk,
   loader crashes). Such buffers go through a physically contiguous
   bounce buffer instead. */
#define AHCI_BOUNCE_PAGES 128                     /* 512 KB: >= any one request */
static uint8_t *g_bounce;

static bool dma_contiguous(const void *buf, uint32_t len)
{
    PageTable *pml4 = vmm_get_current_pml4();
    uint64_t va = (uint64_t)(uintptr_t)buf;
    uint64_t p0 = pml4 ? vmm_get_phys(pml4, va) : va;
    if (!p0) return false;
    for (uint64_t off = PAGE_SIZE - (va & (PAGE_SIZE - 1)); off < len; off += PAGE_SIZE)
        if (vmm_get_phys(pml4, va + off) != p0 + off) return false;
    return true;
}

static uint8_t *bounce(void)
{
    if (!g_bounce) {
        extern void *pmm_alloc_contiguous(uint32_t count);
        void *p = pmm_alloc_contiguous(AHCI_BOUNCE_PAGES);
        if (p) g_bounce = (uint8_t *)P2V((uint64_t)(uintptr_t)p);
    }
    return g_bounce;
}

/* Every caller waits for its command with interrupts on -- the clock,
   sound and network keep going while the disk is slow (a write to an
   image on a Windows drive can take seconds). One command at a time: the
   callers hold the filesystem's mutex (drivers/fs/ext2.c g_fs_mutex).
   A thread whose filesystem work touches nothing of the big kernel lock's
   (Thread.fs_unlocked) gives the big lock back for the wait: the other
   cores go on meanwhile. Any other waits in the big lock, and is not
   switched away on its core (Thread.no_preempt) -- it may hold pointers
   into what the big lock guards. (The timer's kill-a-dead-thread path
   only acts on interrupted user code, never on a kernel wait like this.) */
static volatile bool g_ahci_irq_ok;
/* time in disk commands, for the big lock's profile (kernel/smp.c) */
volatile uint64_t g_disk_cyc, g_disk_cmds;
static uint64_t g_disk_t0;

/* returns whether the big lock was given back (ahci_wait_end() retakes it) */
bool disk_wait_begin(void)
{
    Thread *t = sched_current();
    g_disk_t0 = __builtin_ia32_rdtsc();
    g_ahci_irq_ok = true;
    if (t && t->fs_unlocked && bkl_drop()) return true;
    if (t) t->no_preempt++;
    return false;
}
void disk_wait_end(bool dropped)
{
    Thread *t = sched_current();
    g_disk_cyc += __builtin_ia32_rdtsc() - g_disk_t0;
    g_disk_cmds++;
    g_ahci_irq_ok = false;
    if (dropped) bkl_retake(true);
    else if (t) t->no_preempt--;
}
void disk_wait_step(void)
{
    if (g_ahci_irq_ok) __asm__ volatile("sti; pause; cli" ::: "memory");
}

bool ahci_read(uint32_t lba, uint32_t count, void *buf) {
    if (g_ram) return ram_io(lba, count, (uint8_t *)buf, false);
    if (nvme_ok()) return nvme_read(lba, count, buf);
    /* Everything uses command slot 0: a second command started while one
       is in flight (a kernel thread preempted mid-command, then a syscall
       reading) corrupted both -- "Task File Error", or a library read
       back damaged. Interrupts stay off for the whole command. */
    uint64_t rflags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(rflags) :: "memory");
    bool dropped = disk_wait_begin();
    bool ok = true;
    if (dma_contiguous(buf, count * 512)) {
        ok = ahci_read_hw(lba, count, buf);
    } else {
        uint8_t *b = bounce();
        uint8_t *out = (uint8_t *)buf;
        const uint32_t per = AHCI_BOUNCE_PAGES * PAGE_SIZE / 512;
        for (uint32_t done = 0; ok && done < count; ) {
            uint32_t n = count - done < per ? count - done : per;
            ok = b && ahci_read_hw(lba + done, n, b);
            if (ok) memcpy(out + (uint64_t)done * 512, b, (uint64_t)n * 512);
            done += n;
        }
    }
    disk_wait_end(dropped);
    if (rflags & 0x200) __asm__ volatile("sti" ::: "memory");
    return ok;
}

/* Hardware-level read */
bool ahci_read_hw(uint32_t lba, uint32_t count, void *buf) {

    if (sata_port_num == -1) return false;
    volatile HbaPort *port = &hba_mem->ports[sata_port_num];
    
    // Clear interrupt status
    port->is = 0xFFFFFFFF;
    
    int slot = 0; // Use slot 0 for simplicity
    
    int timeout = 100000000;
    while ((port->ci & (1 << slot)) || (port->tfd & (AHCI_DEV_BUSY | AHCI_DEV_DRQ))) {
        disk_wait_step();
        if (--timeout == 0) {
            serial_write_string("AHCI Read: Port is busy/hung!\r\n");
            return false;
        }
    }
    
    // Translate virtual buffer address to physical address for DMA
    uint64_t phys_buf = (uint64_t)(uintptr_t)buf;
    PageTable *pml4 = vmm_get_current_pml4();
    if (pml4) {
        uint64_t resolved = vmm_get_phys(pml4, (uint64_t)(uintptr_t)buf);
        if (resolved != 0) {
            phys_buf = resolved;
        }
    }

    HbaCmdHeader *cmd_headers = (HbaCmdHeader *)P2V(port->clb | ((uint64_t)port->clbu << 32));
    HbaCmdHeader *hdr = &cmd_headers[slot];
    hdr->flags0 = 5; // CFL = 5 dwords, W = 0 (Read)
    hdr->flags1 = 0;
    hdr->prdtl = 1; // 1 PRDT entry
    
    HbaCmdTable *tbl = (HbaCmdTable *)P2V(hdr->ctba | ((uint64_t)hdr->ctbau << 32));
    memset(tbl, 0, sizeof(HbaCmdTable) + sizeof(HbaPrdtEntry));
    
    tbl->prdt_entry[0].dba = (uint32_t)phys_buf;
    tbl->prdt_entry[0].dbau = (uint32_t)(phys_buf >> 32);
    tbl->prdt_entry[0].dbc = ((count * 512) - 1) | (1U << 31); // Size - 1, bit 31 = IOC
    
    FisRegH2D *fis = (FisRegH2D *)(tbl->cfis);
    fis->fis_type = 0x27; // Register FIS - Host to Device
    fis->c = 1; // Command
    fis->command = 0x25; // READ DMA EXT
    
    fis->lba0 = (uint8_t)lba;
    fis->lba1 = (uint8_t)(lba >> 8);
    fis->lba2 = (uint8_t)(lba >> 16);
    fis->device = 1 << 6; // LBA mode
    
    fis->lba3 = (uint8_t)(lba >> 24);
    fis->lba4 = 0;
    fis->lba5 = 0;
    
    fis->countl = (uint8_t)count;
    fis->counth = (uint8_t)(count >> 8);
    
    port->ci = (1 << slot);
    
    timeout = 100000000;
    while (1) {
        disk_wait_step();
        if ((port->ci & (1 << slot)) == 0) {
            break;
        }
        if (port->is & (1 << 30)) { // Task File Error
            ahci_recover(port, "read", lba, count, phys_buf);
            return false;
        }
        if (--timeout == 0) {
            serial_write_string("AHCI Read: Timeout waiting for command completion!\r\n");
            serial_write_string("Debug info:\r\n");
            char buf[32];
            extern void uint_to_hex(uint64_t val, char *buf);
            
            serial_write_string("  port->ci:   "); uint_to_hex(port->ci, buf); serial_write_string(buf); serial_write_string("\r\n");
            serial_write_string("  port->tfd:  "); uint_to_hex(port->tfd, buf); serial_write_string(buf); serial_write_string("\r\n");
            serial_write_string("  port->ssts: "); uint_to_hex(port->ssts, buf); serial_write_string(buf); serial_write_string("\r\n");
            serial_write_string("  port->cmd:  "); uint_to_hex(port->cmd, buf); serial_write_string(buf); serial_write_string("\r\n");
            serial_write_string("  port->is:   "); uint_to_hex(port->is, buf); serial_write_string(buf); serial_write_string("\r\n");
            serial_write_string("  port->serr: "); uint_to_hex(port->serr, buf); serial_write_string(buf); serial_write_string("\r\n");
            
            return false;
        }
    }
    
    if (port->is & (1 << 30)) {
        ahci_recover(port, "read", lba, count, phys_buf);
        return false;
    }
    
    return true;
}

static bool ahci_write_hw(uint32_t lba, uint32_t count, const void *buf);

bool ahci_write(uint32_t lba, uint32_t count, const void *buf) {
    if (g_ram) return ram_io(lba, count, (uint8_t *)buf, true);
    if (nvme_ok()) return nvme_write(lba, count, buf);
    uint64_t rflags;   /* see ahci_read(): one command at a time, contiguous DMA */
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(rflags) :: "memory");
    bool dropped = disk_wait_begin();
    bool ok = true;
    if (dma_contiguous(buf, count * 512)) {
        ok = ahci_write_hw(lba, count, buf);
    } else {
        uint8_t *b = bounce();
        const uint8_t *in = (const uint8_t *)buf;
        const uint32_t per = AHCI_BOUNCE_PAGES * PAGE_SIZE / 512;
        for (uint32_t done = 0; ok && done < count; ) {
            uint32_t n = count - done < per ? count - done : per;
            if (b) memcpy(b, in + (uint64_t)done * 512, (uint64_t)n * 512);
            ok = b && ahci_write_hw(lba + done, n, b);
            done += n;
        }
    }
    disk_wait_end(dropped);
    if (rflags & 0x200) __asm__ volatile("sti" ::: "memory");
    return ok;
}

static bool ahci_write_hw(uint32_t lba, uint32_t count, const void *buf) {
    if (sata_port_num == -1) return false;
    volatile HbaPort *port = &hba_mem->ports[sata_port_num];
    
    // Clear interrupt status
    port->is = 0xFFFFFFFF;
    
    int slot = 0; // Use slot 0 for simplicity
    
    int timeout = 100000000;
    while ((port->ci & (1 << slot)) || (port->tfd & (AHCI_DEV_BUSY | AHCI_DEV_DRQ))) {
        disk_wait_step();
        if (--timeout == 0) {
            serial_write_string("AHCI Write: Port is busy/hung!\r\n");
            return false;
        }
    }
    
    // Translate virtual buffer address to physical address for DMA
    uint64_t phys_buf = (uint64_t)(uintptr_t)buf;
    PageTable *pml4 = vmm_get_current_pml4();
    if (pml4) {
        uint64_t resolved = vmm_get_phys(pml4, (uint64_t)(uintptr_t)buf);
        if (resolved != 0) {
            phys_buf = resolved;
        }
    }

    HbaCmdHeader *cmd_headers = (HbaCmdHeader *)P2V(port->clb | ((uint64_t)port->clbu << 32));
    HbaCmdHeader *hdr = &cmd_headers[slot];
    hdr->flags0 = 5 | (1 << 6); // CFL = 5 dwords, W = 1 (Write)
    hdr->flags1 = 0;
    hdr->prdtl = 1; // 1 PRDT entry
    
    HbaCmdTable *tbl = (HbaCmdTable *)P2V(hdr->ctba | ((uint64_t)hdr->ctbau << 32));
    memset(tbl, 0, sizeof(HbaCmdTable) + sizeof(HbaPrdtEntry));
    
    tbl->prdt_entry[0].dba = (uint32_t)phys_buf;
    tbl->prdt_entry[0].dbau = (uint32_t)(phys_buf >> 32);
    tbl->prdt_entry[0].dbc = ((count * 512) - 1) | (1U << 31); // Size - 1, bit 31 = IOC
    
    FisRegH2D *fis = (FisRegH2D *)(tbl->cfis);
    fis->fis_type = 0x27; // Register FIS - Host to Device
    fis->c = 1; // Command
    fis->command = 0x35; // WRITE DMA EXT
    
    fis->lba0 = (uint8_t)lba;
    fis->lba1 = (uint8_t)(lba >> 8);
    fis->lba2 = (uint8_t)(lba >> 16);
    fis->device = 1 << 6; // LBA mode
    
    fis->lba3 = (uint8_t)(lba >> 24);
    fis->lba4 = 0;
    fis->lba5 = 0;
    
    fis->countl = (uint8_t)count;
    fis->counth = (uint8_t)(count >> 8);
    
    port->ci = (1 << slot);
    
    timeout = 100000000;
    while (1) {
        disk_wait_step();
        if ((port->ci & (1 << slot)) == 0) {
            break;
        }
        if (port->is & (1 << 30)) { // Task File Error
            serial_write_string("AHCI Write Error: Task File Error!\r\n");
            return false;
        }
        if (--timeout == 0) {
            serial_write_string("AHCI Write: Timeout waiting for command completion!\r\n");
            return false;
        }
    }
    
    if (port->is & (1 << 30)) {
        serial_write_string("AHCI Write Error: Task File Error!\r\n");
        return false;
    }
    
    return true;
}
