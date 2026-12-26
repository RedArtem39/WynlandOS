/*
 * WynlandOS - ELF64 Executable Loader Implementation
 */
#include <wynland/elf.h>
#include <wynland/vfs.h>
#include <wynland/pmm.h>
#include <wynland/vmm.h>
#include <wynland/heap.h>
#include <wynland/vma.h>
#include <wynland/process.h>
#include <wynland/sandbox.h>

#define PF_X 1
#define PF_W 2
#define PF_R 4

#define EI_MAG0        0
#define EI_MAG1        1
#define EI_MAG2        2
#define EI_MAG3        3
#define EI_CLASS       4
#define EI_DATA        5
#define EI_VERSION     6
#define ELFCLASS64     2
#define ELFDATA2LSB    1
#define EM_X86_64      62
#define ET_EXEC        2
#define ET_DYN         3

/* Highest exclusive address this loader ever treats as a legitimate user
   address -- same canonical-low-half bound kernel/usercopy.c uses. Every
   region this loader actually places things in (stack 0x600.., PIE load
   offset 0x500.., interpreter 0x700..) sits well inside it. */
#define ELF_USER_ADDR_LIMIT 0x0000800000000000ULL

#define PT_LOAD        1
#define PT_INTERP      3
#define PT_PHDR        6

#define AT_NULL        0
#define AT_PHDR        3
#define AT_PHENT       4
#define AT_PHNUM       5
#define AT_PAGESZ      6
#define AT_BASE        7
#define AT_FLAGS       8
#define AT_ENTRY       9
#define AT_UID         11
#define AT_EUID        12
#define AT_GID         13
#define AT_EGID        14
#define AT_SECURE      23
#define AT_RANDOM      25
#define AT_SYSINFO_EHDR 33

typedef struct {
    unsigned char e_ident[16];
    uint16_t      e_type;
    uint16_t      e_machine;
    uint32_t      e_version;
    uint64_t      e_entry;
    uint64_t      e_phoff;
    uint64_t      e_shoff;
    uint32_t      e_flags;
    uint16_t      e_ehsize;
    uint16_t      e_phentsize;
    uint16_t      e_phnum;
    uint16_t      e_shentsize;
    uint16_t      e_shnum;
    uint16_t      e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t   p_type;
    uint32_t   p_flags;
    uint64_t   p_offset;
    uint64_t   p_vaddr;
    uint64_t   p_paddr;
    uint64_t   p_filesz;
    uint64_t   p_memsz;
    uint64_t   p_align;
} Elf64_Phdr;

typedef struct {
    uint64_t a_type;
    uint64_t a_val;
} Elf64_Auxv;

extern void serial_write_string(const char *str);
extern void *memset(void *s, int c, size_t n);

static void *find_mapped_page(PageTable *pml4, uint64_t virt) {
    uint64_t phys = vmm_get_phys(pml4, virt);
    if (phys == 0) return NULL;
    return (void *)(uintptr_t)phys;
}

/* Validates every ELF header field this loader actually depends on being
   sane before trusting any of it -- type, version, endianness, and the
   header/program-header-entry sizes matching this loader's own struct
   layout exactly (a mismatched e_phentsize would make every subsequent
   `hdr->e_phoff + i * hdr->e_phentsize` walk the file at the wrong
   offsets). Also validates the program header TABLE itself
   (e_phoff/e_phnum/e_phentsize) fits within the file without overflowing
   -- every phdr-reading loop downstream (both here and in elf_load()) is
   safe from out-of-bounds/overflowing offsets as a direct result, since
   each one only ever reads `e_phoff + i * e_phentsize` for i < e_phnum,
   already covered by this same range. Magic number and ELFCLASS64/
   EM_X86_64 are checked by callers separately (before this can even be
   called for the interpreter, which needs its own magic check first) so
   this only covers what's left. `file_size` is the real file size on
   disk, so a header lying about phdr placement can't point past EOF. */
static bool validate_elf_header(const Elf64_Ehdr *hdr, uint64_t file_size) {
    if (hdr->e_ident[EI_DATA] != ELFDATA2LSB) {
        serial_write_string("ELF Loader Error: not little-endian.\r\n");
        return false;
    }
    if (hdr->e_ident[EI_VERSION] != 1) {
        serial_write_string("ELF Loader Error: bad e_ident[EI_VERSION].\r\n");
        return false;
    }
    if (hdr->e_version != 1) {
        serial_write_string("ELF Loader Error: bad e_version.\r\n");
        return false;
    }
    if (hdr->e_type != ET_EXEC && hdr->e_type != ET_DYN) {
        serial_write_string("ELF Loader Error: e_type is neither ET_EXEC nor ET_DYN.\r\n");
        return false;
    }
    if (hdr->e_ehsize != sizeof(Elf64_Ehdr)) {
        serial_write_string("ELF Loader Error: e_ehsize mismatch.\r\n");
        return false;
    }
    if (hdr->e_phentsize != sizeof(Elf64_Phdr)) {
        serial_write_string("ELF Loader Error: e_phentsize mismatch.\r\n");
        return false;
    }
    if (hdr->e_phnum == 0) {
        serial_write_string("ELF Loader Error: e_phnum is zero.\r\n");
        return false;
    }

    uint64_t phdr_table_size = (uint64_t)hdr->e_phnum * (uint64_t)hdr->e_phentsize;
    uint64_t phdr_table_end = hdr->e_phoff + phdr_table_size;
    if (phdr_table_end < hdr->e_phoff) { /* overflow */
        serial_write_string("ELF Loader Error: e_phoff + e_phnum*e_phentsize overflows.\r\n");
        return false;
    }
    if (phdr_table_end > file_size) {
        serial_write_string("ELF Loader Error: program header table extends past end of file.\r\n");
        return false;
    }
    return true;
}

/* May the program's segments be mapped instead of read: a file on the disk
   (as mmap() asks), every segment's place in memory and in the file alike
   within a page, and no page with two segments in it. */
static bool segments_mappable(VfsFile *f, const Elf64_Ehdr *hdr)
{
    if (f->node.is_dir || !f->node.first_cluster || f->node.first_cluster >= 0xFFFFFF00u) return false;
    uint64_t last_end = 0;       /* (PT_LOADs go up in address: the ELF specification) */
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr ph;
        vfs_seek(f, hdr->e_phoff + i * hdr->e_phentsize, VFS_SEEK_SET);
        if (vfs_read(f, &ph, sizeof ph) != sizeof ph) return false;
        if (ph.p_type != PT_LOAD || !ph.p_memsz) continue;
        if (ph.p_filesz && ((ph.p_vaddr ^ ph.p_offset) & (PAGE_SIZE - 1))) return false;
        if ((ph.p_vaddr & ~(uint64_t)(PAGE_SIZE - 1)) < last_end) return false;
        last_end = (ph.p_vaddr + ph.p_memsz + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    }
    return true;
}

static bool load_segments(VfsFile *f, Elf64_Ehdr *hdr, uint64_t load_offset, PageTable *pml4, struct Process *proc, VmaFile *vf)
{
    for (uint16_t i = 0; i < hdr->e_phnum; i++) {
        Elf64_Phdr phdr;
        uint64_t phdr_offset = hdr->e_phoff + i * hdr->e_phentsize;
        vfs_seek(f, phdr_offset, VFS_SEEK_SET);
        if (vfs_read(f, &phdr, sizeof(Elf64_Phdr)) != sizeof(Elf64_Phdr)) {
            serial_write_string("ELF Loader Error: Failed to read program header.\r\n");
            return false;
        }

        if (phdr.p_type != PT_LOAD) {
            continue; /* Skip non-loadable segments */
        }

        /* Validate this segment's own arithmetic before trusting any of it
           for allocation/copy-length decisions below. */
        if (phdr.p_filesz > phdr.p_memsz) {
            serial_write_string("ELF Loader Error: p_filesz > p_memsz.\r\n");
            return false;
        }
        if (phdr.p_filesz > 0) {
            /* Only meaningful when something is actually read from the file
               (p_filesz > 0) -- a BSS-only segment (p_filesz == 0) is free
               to carry a p_offset that lands at or past EOF (commonly right
               after the previous segment's file content ends); nothing is
               ever seeked/read there since the copy loop below only acts
               within [vaddr, vaddr+p_filesz), which is empty in that case. */
            uint64_t file_end = phdr.p_offset + phdr.p_filesz;
            if (file_end < phdr.p_offset) { /* overflow */
                serial_write_string("ELF Loader Error: p_offset + p_filesz overflows.\r\n");
                return false;
            }
            if (file_end > f->node.size) {
                serial_write_string("ELF Loader Error: segment file range extends past end of file.\r\n");
                return false;
            }
        }
        {
            uint64_t vaddr_with_offset = phdr.p_vaddr + load_offset;
            if (vaddr_with_offset < phdr.p_vaddr) { /* overflow */
                serial_write_string("ELF Loader Error: p_vaddr + load_offset overflows.\r\n");
                return false;
            }
            uint64_t mem_end = vaddr_with_offset + phdr.p_memsz;
            if (mem_end < vaddr_with_offset) { /* overflow */
                serial_write_string("ELF Loader Error: p_vaddr + load_offset + p_memsz overflows.\r\n");
                return false;
            }
            if (mem_end > ELF_USER_ADDR_LIMIT) { /* non-canonical / kernel-half */
                serial_write_string("ELF Loader Error: segment address is non-canonical or in the kernel half.\r\n");
                return false;
            }
        }

        /* Align to page boundaries */
        uint64_t vaddr = phdr.p_vaddr + load_offset;
        uint64_t start_addr = vaddr & ~(PAGE_SIZE - 1);
        uint64_t end_addr = (vaddr + phdr.p_memsz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        if (vf && end_addr == start_addr) continue;

        if (vf) {
            if ((phdr.p_flags & PF_W) && (phdr.p_flags & PF_X)) {
                serial_write_string("ELF Loader Error: segment requests both PF_W and PF_X (W^X violation) -- refusing to load.\r\n");
                return false;
            }
            for (uint64_t addr = start_addr; addr < end_addr; addr += PAGE_SIZE) {
                /* (the kernel's half was refused above; a page there already
                   would be one that is not this program's) */
                if (find_mapped_page(pml4, addr)) {
                    serial_write_string("ELF Loader Error: a segment on pages in use -- refusing to load.\r\n");
                    return false;
                }
            }
            uint32_t prot = 0;
            if (phdr.p_flags & PF_R) prot |= VMA_PROT_READ;
            if (phdr.p_flags & PF_W) prot |= VMA_PROT_WRITE;
            if (phdr.p_flags & PF_X) prot |= VMA_PROT_EXEC;
            /* the pages with the file's bytes (the last one's rest reads as
               zero), then .bss: nothing but zeros */
            uint64_t file_end = phdr.p_filesz ? (vaddr + phdr.p_filesz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1) : start_addr;
            uint64_t skew = vaddr - start_addr;
            if (file_end > start_addr &&
                !vma_insert_file(proc, start_addr, file_end, prot, VMA_LAZY | VMA_FILE, vf,
                                 phdr.p_offset - skew, phdr.p_filesz + skew)) return false;
            if (end_addr > file_end && !vma_insert(proc, file_end, end_addr, prot, VMA_ANON | VMA_LAZY)) return false;
            continue;
        }

        for (uint64_t addr = start_addr; addr < end_addr; addr += PAGE_SIZE) {
            void *phys = find_mapped_page(pml4, addr);

            /* An existing mapping at this address that ISN'T PAGE_USER is
               the kernel's (its half: a segment linked there). Writing
               segment content into it would corrupt kernel memory: refuse. */
            if (phys && !vmm_is_user_page(pml4, addr)) {
                serial_write_string("ELF Loader Error: segment at ");
                extern void uint_to_hex(uint64_t val, char *buf);
                char hb[20];
                uint_to_hex(addr, hb);
                serial_write_string(hb);
                serial_write_string(" collides with kernel memory -- refusing to load.\r\n");
                return false;
            }

            if (!phys) {
                phys = pmm_alloc_page();
                if (!phys) {
                    serial_write_string("ELF Loader Error: Out of physical memory for segment load.\r\n");
                    return false;
                }

                vmm_map_page(pml4, addr, (uint64_t)(uintptr_t)phys, PAGE_WRITE | PAGE_USER);
                memset((void *)addr, 0, PAGE_SIZE);
            }

            /* Calculate portion of file to read into this page */
            uint64_t page_start = addr;
            uint64_t page_end = addr + PAGE_SIZE;

            uint64_t file_start = vaddr;
            uint64_t file_end = vaddr + phdr.p_filesz;

            uint64_t overlap_start = (page_start > file_start) ? page_start : file_start;
            uint64_t overlap_end = (page_end < file_end) ? page_end : file_end;

            if (overlap_start < overlap_end) {
                uint64_t read_len = overlap_end - overlap_start;
                uint64_t file_off = phdr.p_offset + (overlap_start - vaddr);

                vfs_seek(f, file_off, VFS_SEEK_SET);
                int bytes = vfs_read(f, (void *)overlap_start, read_len);
                if (bytes != (int)read_len) {
                    serial_write_string("ELF Loader Error: Segment read mismatch.\r\n");
                    return false;
                }
            }
        }

        /* Phase 22c: register a real VMA for this segment (prot derived
           from p_flags), and if it's not supposed to be writable, drop
           PAGE_WRITE now that its content has been written -- every page
           above was mapped PAGE_WRITE|PAGE_USER unconditionally just to let
           the read-into-memory above work at all. This is what makes
           mprotect()/a stray write into .text/.rodata a real, correctly
           fatal page fault instead of silent success. */
        if (proc) {
            /* Reject W+X outright rather than silently granting both --
               every real toolchain here (gcc/clang default linker scripts,
               musl's own ld.so) always splits code and data into separate
               PT_LOAD segments with disjoint p_flags; a segment asking for
               both is either a malformed/hostile binary or genuinely needs
               a documented compatibility exception this OS doesn't have. */
            if ((phdr.p_flags & PF_W) && (phdr.p_flags & PF_X)) {
                serial_write_string("ELF Loader Error: segment requests both PF_W and PF_X (W^X violation) -- refusing to load.\r\n");
                return false;
            }

            uint32_t vma_prot = 0;
            if (phdr.p_flags & PF_R) vma_prot |= VMA_PROT_READ;
            if (phdr.p_flags & PF_W) vma_prot |= VMA_PROT_WRITE;
            if (phdr.p_flags & PF_X) vma_prot |= VMA_PROT_EXEC;
            vma_insert(proc, start_addr, end_addr, vma_prot, 0);

            /* Translate p_flags into real page-table permissions now that
               the segment's content has been written -- every page above
               was mapped PAGE_WRITE|PAGE_USER unconditionally just to let
               that write happen. The W+X reject above means at most one of
               PAGE_WRITE/PAGE_NX-absent ever applies to a given segment:
               code stays executable and becomes read-only; data/BSS stays
               writable and becomes non-executable. */
            uint64_t final_flags = PAGE_USER;
            if (phdr.p_flags & PF_W) final_flags |= PAGE_WRITE;
            if (!(phdr.p_flags & PF_X)) final_flags |= PAGE_NX;

            for (uint64_t addr = start_addr; addr < end_addr; addr += PAGE_SIZE) {
                vmm_protect_page(pml4, addr, final_flags);
            }
        }
    }
    return true;
}

static bool load_elf_segments(VfsFile *f, Elf64_Ehdr *hdr, uint64_t load_offset, PageTable *pml4, struct Process *proc)
{
    /* The program's pages come from the page cache on their first touch, as
       a library's do (kernel/vma.c), one frame for every process running
       it. Read whole into frames of each process's own, Chromium's 331 MB
       were read again, the big lock held, by each of the five or six
       processes a browser starts with: seconds of a frozen machine, and
       2 GB before its first window. */
    VmaFile *vf = proc && segments_mappable(f, hdr) ? vma_file_new(f) : NULL;
    if (vf) vf->refs = 1;        /* this function's own */
    bool ok = load_segments(f, hdr, load_offset, pml4, proc, vf);
    if (vf) vma_file_put(vf);
    return ok;
}

/* /etc/wynland/jit.allow: programs that may have writable+executable
   memory -- JIT compilers that write their code in place (V8: Node.js,
   Chromium, Electron), one absolute path per line, '#' starts a comment.
   It is root's file, read from the real root (a chroot's own copy does
   not count, nor does a chrooted program); what it lists is the
   administrator's choice, like starting a program with
   WYNLAND_ALLOW_JIT=1 (W^X is hardening, not a privilege line). */
/* The W^X level: "jit" (the default) is Linux's -- any program may have
   writable+executable memory, so every JIT (V8 in Chromium and Electron,
   Java, .NET, LuaJIT, wine) just works; "strict" refuses it but to the
   programs in jit.allow. Set in /var/lib/wynland/security ("wx=strict" or
   "wx=jit"; kept across reboots of a live stick by persistd) and read until
   the first program of a user (uid >= 1000) starts: then it holds until
   the next boot -- a change made in the running system takes effect after
   a reboot, and a running session never changes under its programs. */
static int g_wx_latched = -1;             /* -1 not yet, 0 jit, 1 strict */

/* "wx=strict" / "wx=jit" in a file: 1, 0; -1 when it says neither */
static int wx_from_file(const char *path)
{
    sandbox_real_root(true);
    VfsFile *f = vfs_open(path);
    char buf[1024];
    int n = f ? vfs_read(f, buf, sizeof(buf) - 1) : 0;
    if (f) vfs_close(f);
    sandbox_real_root(false);
    if (n <= 0) return -1;
    buf[n] = 0;
    for (int i = 0; buf[i]; i++) {
        if ((i == 0 || buf[i - 1] == '\n') && buf[i] == 'w' && buf[i + 1] == 'x' && buf[i + 2] == '=') {
            const char *v = buf + i + 3;
            const char *s = "strict";
            int k = 0;
            while (s[k] && v[k] == s[k]) k++;
            return !s[k] ? 1 : 0;
        }
    }
    return -1;
}

/* the user's setting first; else the image's default (boot.cfg "wx=",
   for an image that ships strict); else jit */
static int wx_read_level(void)
{
    int l = wx_from_file("/var/lib/wynland/security");
    if (l < 0) l = wx_from_file("/etc/wynland/boot.cfg");
    return l < 0 ? 0 : l;
}

/* 1 when the level is "strict" */
int elf_wx_strict(void)
{
    return g_wx_latched >= 0 ? g_wx_latched : wx_read_level();
}

static bool jit_listed(const char *path, const struct Process *proc)
{
    if (!path || path[0] != '/' || !proc || proc->root_inum) return false;
    sandbox_real_root(true);
    VfsFile *f = vfs_open("/etc/wynland/jit.allow");
    char buf[2048];
    int n = f ? vfs_read(f, buf, sizeof(buf) - 1) : 0;
    if (f) vfs_close(f);
    sandbox_real_root(false);
    if (n <= 0) return false;
    buf[n] = 0;
    for (char *line = buf; *line; ) {
        char *end = line;
        while (*end && *end != '\n') end++;
        char save = *end;
        *end = 0;
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        char *e = s;
        while (*e && *e != '#' && *e != ' ' && *e != '\t' && *e != '\r') e++;
        *e = 0;
        bool match = *s != 0;
        for (int k = 0; match; k++) {
            if (s[k] != path[k]) match = false;
            else if (!s[k]) break;
        }
        if (save) end++;
        line = end;
        if (match) return true;
    }
    return false;
}

static uint64_t str_bytes(const char *s)
{
    uint64_t n = 0;
    while (s[n]) n++;
    return n + 1;
}

bool elf_load(const char *path, uint64_t *out_entry, uint64_t *out_stack_top, PageTable *pml4, const char **argv, const char **envp, struct Process *proc)
{
    VfsFile *f = vfs_open(path);
    if (!f) {
        serial_write_string("ELF Loader Error: File not found: ");
        serial_write_string(path);
        serial_write_string("\r\n");
        return false;
    }

    /* 1. Read Elf64 Header */
    Elf64_Ehdr hdr;
    if (vfs_read(f, &hdr, sizeof(Elf64_Ehdr)) != sizeof(Elf64_Ehdr)) {
        serial_write_string("ELF Loader Error: Failed to read ELF header.\r\n");
        vfs_close(f);
        return false;
    }

    /* 2. Validate ELF Header */
    if (hdr.e_ident[EI_MAG0] != 0x7F ||
        hdr.e_ident[EI_MAG1] != 'E'  ||
        hdr.e_ident[EI_MAG2] != 'L'  ||
        hdr.e_ident[EI_MAG3] != 'F') {
        serial_write_string("ELF Loader Error: Invalid ELF magic.\r\n");
        vfs_close(f);
        return false;
    }

    if (hdr.e_ident[EI_CLASS] != ELFCLASS64) {
        serial_write_string("ELF Loader Error: Not a 64-bit ELF.\r\n");
        vfs_close(f);
        return false;
    }

    if (hdr.e_machine != EM_X86_64) {
        serial_write_string("ELF Loader Error: Not an x86_64 ELF.\r\n");
        vfs_close(f);
        return false;
    }

    if (!validate_elf_header(&hdr, f->node.size)) {
        vfs_close(f);
        return false;
    }

    /* a setuid/setgid program: its owner, from the file opened here -- not
       asked of the path again later, which may name another file by then
       (a symlink to ary swapped for one's own program, and it was root) */
    const uint32_t f_mode = f->node.mode, f_uid = f->node.uid, f_gid = f->node.gid;

    /* 3. Check for PT_INTERP (dynamic linker) and find PT_PHDR */
    PATH_BUF(interp_path);
    bool has_interp = false;
    uint64_t phdr_vaddr = 0;

    for (uint16_t i = 0; i < hdr.e_phnum; i++) {
        Elf64_Phdr phdr;
        uint64_t phdr_offset = hdr.e_phoff + i * hdr.e_phentsize;
        vfs_seek(f, phdr_offset, VFS_SEEK_SET);
        if (vfs_read(f, &phdr, sizeof(Elf64_Phdr)) != sizeof(Elf64_Phdr)) {
            serial_write_string("ELF Loader Error: Failed to read program header.\r\n");
            vfs_close(f);
            return false;
        }

        if (phdr.p_type == PT_INTERP) {
            uint64_t len = phdr.p_filesz;
            if (len >= MAX_PATH) len = MAX_PATH - 1;
            vfs_seek(f, phdr.p_offset, VFS_SEEK_SET);
            if (vfs_read(f, interp_path, len) != (int)len) {
                serial_write_string("ELF Loader Error: Failed to read PT_INTERP path.\r\n");
                vfs_close(f);
                return false;
            }
            interp_path[len] = '\0';
            has_interp = true;
        } else if (phdr.p_type == PT_PHDR) {
            phdr_vaddr = phdr.p_vaddr;
        }
    }

    /* If no PT_PHDR was found, fallback: assume it is mapped at e_phoff in segment 0 */
    if (phdr_vaddr == 0) {
        for (uint16_t i = 0; i < hdr.e_phnum; i++) {
            Elf64_Phdr phdr;
            uint64_t phdr_offset = hdr.e_phoff + i * hdr.e_phentsize;
            vfs_seek(f, phdr_offset, VFS_SEEK_SET);
            if (vfs_read(f, &phdr, sizeof(Elf64_Phdr)) == sizeof(Elf64_Phdr)) {
                if (phdr.p_type == PT_LOAD && phdr.p_offset == 0) {
                    phdr_vaddr = phdr.p_vaddr + hdr.e_phoff;
                    break;
                }
            }
        }
    }

    /* Load main program segments */
    uint64_t load_offset = 0;
    if (hdr.e_type == 3) { // ET_DYN (PIE executable or shared library)
        /* PML4 index 160 (0x500000000000): clear of the low addresses a
           program linked at a fixed address (ET_EXEC, 0x400000) uses, the
           interpreter base (index 224) and the user stack (index 192, see
           below). */
        load_offset = 0x500000000000ULL; // PML4 index 160
    }
    
    phdr_vaddr += load_offset;

    if (proc) proc->exe_inum = f->node.first_cluster < 0xFFFFFF00u ? f->node.first_cluster : 0;
    if (!load_elf_segments(f, &hdr, load_offset, pml4, proc)) {
        vfs_close(f);
        goto error_cleanup_no_file;
    }
    vfs_close(f);

    /* 4. Load Interpreter if present */
    uint64_t interpreter_base = 0x700000000000ULL;
    uint64_t entry_point = hdr.e_entry + load_offset;

    if (has_interp) {
        serial_write_string("ELF: opening interp=[");
        serial_write_string(interp_path);
        serial_write_string("]\r\n");
        VfsFile *interp_f = vfs_open(interp_path);
        if (!interp_f) {
            serial_write_string("ELF Loader Error: Dynamic linker not found: ");
            serial_write_string(interp_path);
            serial_write_string("\r\n");
            goto error_cleanup_no_file;
        }

        Elf64_Ehdr interp_hdr;
        if (vfs_read(interp_f, &interp_hdr, sizeof(Elf64_Ehdr)) != sizeof(Elf64_Ehdr)) {
            serial_write_string("ELF Loader Error: Failed to read interpreter ELF header.\r\n");
            vfs_close(interp_f);
            goto error_cleanup_no_file;
        }

        if (interp_hdr.e_ident[EI_MAG0] != 0x7F ||
            interp_hdr.e_ident[EI_MAG1] != 'E'  ||
            interp_hdr.e_ident[EI_MAG2] != 'L'  ||
            interp_hdr.e_ident[EI_MAG3] != 'F') {
            /* Debug: print first 8 bytes */
            serial_write_string("ELF Loader Error: Invalid interpreter ELF magic. Bytes: ");
            char hx[4]; extern void uint_to_hex(uint64_t, char*);
            for (int di = 0; di < 8; di++) {
                uint_to_hex(interp_hdr.e_ident[di], hx);
                serial_write_string(hx); serial_write_string(" ");
            }
            serial_write_string("\r\n");
            vfs_close(interp_f);
            goto error_cleanup_no_file;
        }

        if (interp_hdr.e_ident[EI_CLASS] != ELFCLASS64 || interp_hdr.e_machine != EM_X86_64) {
            serial_write_string("ELF Loader Error: interpreter is not a 64-bit x86_64 ELF.\r\n");
            vfs_close(interp_f);
            goto error_cleanup_no_file;
        }

        if (!validate_elf_header(&interp_hdr, interp_f->node.size)) {
            vfs_close(interp_f);
            goto error_cleanup_no_file;
        }

        if (!load_elf_segments(interp_f, &interp_hdr, interpreter_base, pml4, proc)) {
            vfs_close(interp_f);
            goto error_cleanup_no_file;
        }

        entry_point = interpreter_base + interp_hdr.e_entry;
        vfs_close(interp_f);
    }

    /* 5. Map user stack (8 MB -- see below for why it grew from 64 KB).
       PML4 index 192 (0x600000000000): disjoint from the low addresses of
       fixed-address programs, the ET_DYN load offset (index 160) and the
       interpreter base (index 224). Each
       PML4 index spans 512GB, so growing this by orders of magnitude below
       still leaves enormous headroom before the next region (/dev/fb0 at
       index 194, 0x610000000000).

       Size bumped from the original 64 KB to 8 MB (matching a typical real
       Linux default `ulimit -s`) after pkg-config's own real-world `main()`
       (a single ~66 KB local stack frame for its output-formatting buffers)
       stack-overflowed on its very first instruction -- 64 KB was simply
       too small for a real hosted program with realistically-sized locals,
       not something specific to pkg-config. Every future userspace port
       (CMake, git, curl, etc.) would hit the same wall sooner or later. */
    uint64_t stack_base = 0x600000000000ULL;
    uint64_t stack_size = 8 * 1024 * 1024;
    /* Demand-zero below the top: only the top 128 KB (argv, envp, auxv
       are written there right below, possibly not from this process's own
       context) get frames now; the rest arrives on first touch. All 8 MB
       used to be allocated and zeroed for every process. */
    uint64_t arg_bytes = 0;
    int arg_count = 16;                   /* (and the defaults') */
    if (argv) for (int i = 0; argv[i]; i++, arg_count++) arg_bytes += str_bytes(argv[i]);
    if (envp) for (int i = 0; envp[i]; i++, arg_count++) arg_bytes += str_bytes(envp[i]);
    arg_bytes += (uint64_t)arg_count * 8;
    if (arg_bytes > stack_size / 2) {     /* (execve() refused it before: -E2BIG) */
        serial_write_string("ELF Loader Error: arguments too long.\r\n");
        goto error_cleanup_no_file;
    }
    /* where each string went, envp's first */
    uint64_t *str_addrs = (uint64_t *)kmalloc((uint64_t)arg_count * 8);
    if (!str_addrs) goto error_cleanup_no_file;
    uint64_t stack_eager = proc ? 128 * 1024 + ((arg_bytes + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1)) : stack_size;
    for (uint64_t offset = stack_size - stack_eager; offset < stack_size; offset += PAGE_SIZE) {
        uint64_t addr = stack_base + offset;
        void *phys = find_mapped_page(pml4, addr);
        if (!phys) {
            phys = pmm_alloc_page();
            if (!phys) {
                serial_write_string("ELF Loader Error: Out of physical memory for stack allocation.\r\n");
                kfree(str_addrs);
                goto error_cleanup_no_file;
            }

            vmm_map_page(pml4, addr, (uint64_t)(uintptr_t)phys, PAGE_WRITE | PAGE_USER | PAGE_NX);
            memset((void *)addr, 0, PAGE_SIZE);
        }
    }

    if (proc) {
        vma_insert(proc, stack_base, stack_base + stack_size, VMA_PROT_READ | VMA_PROT_WRITE, VMA_ANON | VMA_LAZY);
        /* Guard page: one page immediately below the stack, deliberately
           left unmapped (bookkeeping only -- no vmm_map_page call for it,
           ever). A stack overflow faults here with no PAGE_COW bit and no
           covering non-guard VMA, so it hits the page fault handler's
           existing fatal path instead of silently corrupting whatever used
           to live at the next address down. */
        vma_insert(proc, stack_base - PAGE_SIZE, stack_base, 0, VMA_GUARD);
    }

    /* 6. Set up System V ABI stack layout */
    uint64_t stack_top = stack_base + stack_size;

    /* Write strings/data at the very top of stack */
    /* 16 random bytes -- real (if weak: rdtsc-based, same entropy source
       SYS_getrandom already uses, kernel/syscall.c) per-process randomness
       instead of a fixed byte pattern. glibc/musl use AT_RANDOM to seed
       the stack-protector canary and other ASLR-adjacent decisions, both
       of which a constant value here defeated outright -- every process
       got the exact same "random" bytes. */
    uint64_t random_addr = stack_top - 16;
    uint8_t *random_ptr = (uint8_t *)random_addr;
    {
        /* glibc's stack guard and pointer guard come from these bytes */
        extern void random_bytes(void *buf, uint64_t len);
        random_bytes(random_ptr, 16);
    }

    /* Program name string */
    uint32_t path_len = 0;
    while (path[path_len] != '\0') path_len++;
    uint64_t path_addr = random_addr - (path_len + 1);
    char *path_ptr = (char *)path_addr;
    for (uint32_t i = 0; i <= path_len; i++) path_ptr[i] = path[i];

    /* Align stack pointer to 16 bytes */
    uint64_t sp = (path_addr) & ~15ULL;

    /* The ids it runs with, before the auxv that tells the program of them.
       AT_SECURE: more rights than its caller (real ids unlike the effective
       ones) -- the dynamic loader then takes no LD_PRELOAD, LD_LIBRARY_PATH
       & co. from that caller. It was always 0, and the ids too: anyone's
       library ran as root inside ary, before any password. */
    uint32_t au_uid = 0, au_euid = 0, au_gid = 0, au_egid = 0;
    bool secure = false;
    if (proc) {
        if (proc->exec_setid) {
            if (f_mode & 04000) proc->uid = proc->suid = f_uid;
            if (f_mode & 02000) proc->gid = proc->sgid = f_gid;
        }
        secure = proc->uid != proc->ruid || proc->gid != proc->rgid;
        proc->nondumpable = secure;
        au_uid = uid_to_ns(proc, proc->ruid); au_euid = uid_to_ns(proc, proc->uid);
        au_gid = gid_to_ns(proc, proc->rgid); au_egid = gid_to_ns(proc, proc->gid);
    }

    /* Now build the auxv array */
    Elf64_Auxv auxv[16];
    int ac = 0;
    auxv[ac++] = (Elf64_Auxv){AT_PHDR, phdr_vaddr};
    auxv[ac++] = (Elf64_Auxv){AT_PHENT, hdr.e_phentsize};
    auxv[ac++] = (Elf64_Auxv){AT_PHNUM, hdr.e_phnum};
    auxv[ac++] = (Elf64_Auxv){AT_PAGESZ, 4096};
    auxv[ac++] = (Elf64_Auxv){AT_BASE, has_interp ? interpreter_base : 0};
    auxv[ac++] = (Elf64_Auxv){AT_FLAGS, 0};
    auxv[ac++] = (Elf64_Auxv){AT_ENTRY, hdr.e_entry + load_offset};
    auxv[ac++] = (Elf64_Auxv){AT_UID, au_uid};
    auxv[ac++] = (Elf64_Auxv){AT_EUID, au_euid};
    auxv[ac++] = (Elf64_Auxv){AT_GID, au_gid};
    auxv[ac++] = (Elf64_Auxv){AT_EGID, au_egid};
    auxv[ac++] = (Elf64_Auxv){AT_SECURE, secure ? 1 : 0};
    auxv[ac++] = (Elf64_Auxv){AT_RANDOM, random_addr};
    {
        /* the vDSO (kernel/vdso.c): glibc tells the time without the kernel */
        extern uint64_t vdso_map(PageTable *pml4, struct Process *proc);
        uint64_t vdso = vdso_map(pml4, proc);
        if (vdso) auxv[ac++] = (Elf64_Auxv){AT_SYSINFO_EHDR, vdso};
    }
    auxv[ac++] = (Elf64_Auxv){AT_NULL, 0};

    /* envp: NULL preserves the historical hardcoded 5-var default every
       existing caller relies on. A real caller-supplied array (Phase 18's
       execve()) fully replaces it, mirroring argv's own NULL-means-default
       convention immediately below. */
    int envp_count = 0;

    if (proc) {
        /* decided again by every image: the W^X level, and in "strict"
           the jit.allow list */
        int strict = elf_wx_strict();
        if (g_wx_latched < 0 && proc->uid >= 1000) {
            g_wx_latched = strict;
            serial_write_string(strict ? "W^X: strict (jit.allow only), until the next boot\r\n"
                                       : "W^X: jit (as Linux), until the next boot\r\n");
        }
        proc->wx_any = !strict;
        proc->allow_wx = !strict || jit_listed(path, proc);
    }
    if (envp == NULL) {
        /* no TZ: the time zone is /etc/localtime's (timezone(1)), as on
           Linux -- a TZ=UTC0 here (the geo-IP offset came only once the
           network was up, after the desktop had started) overrode it for
           every process, and a fixed offset knows no summer time */
        const char *default_envp[] = {
            "XDG_RUNTIME_DIR=/tmp",
            "LD_LIBRARY_PATH=/lib64",
            "WLR_BACKENDS=headless",
            "WLR_RENDERER=pixman",
            "LIBGL_DRIVERS_PATH=/lib64/dri",
        };
        for (int e = 0; e < 5; e++) {
            uint32_t len = 0;
            while (default_envp[e][len] != '\0') len++;
            uint64_t addr = sp - (len + 1);
            char *ptr = (char *)addr;
            for (uint32_t i = 0; i <= len; i++) ptr[i] = default_envp[e][i];
            sp = addr;
            str_addrs[envp_count++] = addr;
        }
    } else {
        /* WYNLAND_ALLOW_JIT=1: this program may have RWX anonymous memory */
        if (proc) {
            for (int e = 0; envp[e] != NULL; e++) {
                const char *k = "WYNLAND_ALLOW_JIT=1";
                int i = 0;
                while (k[i] && envp[e][i] == k[i]) i++;
                if (!k[i] && envp[e][i] == '\0') { proc->allow_wx = true; break; }
            }
        }
        for (int e = 0; envp[e] != NULL; e++) {
            uint32_t len = 0;
            while (envp[e][len] != '\0') len++;
            uint64_t addr = sp - (len + 1);
            char *ptr = (char *)addr;
            for (uint32_t i = 0; i <= len; i++) ptr[i] = envp[e][i];
            sp = addr;
            str_addrs[envp_count++] = addr;
        }
    }

    /* argv: NULL preserves the exact historical behavior every existing
       caller relies on (argc=2: path + a legacy dummy arg, both using
       stack addresses already built above/below). A real NULL-terminated
       array (e.g. Zerp spawning a client with fd numbers as argv) fully
       REPLACES that default -- argv[0] is whatever the caller supplied
       (real execve() semantics: argv[0] need not literally equal path),
       not appended after an implicit path_addr entry. Getting this
       conflated (path_addr always forced into argv[0], caller's argv
       appended after) was tried first and produced a duplicated/shifted
       argv in the child -- caught live via a spawn test where the child's
       argv[1] came back as the path string instead of the intended arg. */
    uint64_t *argv_addrs = str_addrs + envp_count;
    int argv_count = 0;

    if (argv == NULL) {
        const char *dummy = "--i-am-really-stupid";
        uint32_t dummy_len = 0;
        while (dummy[dummy_len] != '\0') dummy_len++;
        uint64_t dummy_addr = sp - (dummy_len + 1);
        char *dummy_ptr = (char *)dummy_addr;
        for (uint32_t i = 0; i <= dummy_len; i++) dummy_ptr[i] = dummy[i];
        sp = dummy_addr;
        argv_addrs[argv_count++] = path_addr;
        argv_addrs[argv_count++] = dummy_addr;
    } else {
        if (proc) {   /* /proc/self/cmdline: all of it, '\0' after each */
            uint32_t n = 0;
            for (int a = 0; argv[a] != NULL; a++) { for (uint32_t i = 0; argv[a][i]; i++) n++; n++; }
            KStr *k = kstr_new("", 0);
            if (n > 0) {
                kstr_put(k);
                k = (KStr *)kmalloc(sizeof(KStr) + (uint64_t)n + 1);
                if (k) {
                    k->refs = 1;
                    k->len = n;
                    uint32_t w = 0;
                    for (int a = 0; argv[a] != NULL; a++) for (uint32_t i = 0; ; i++) { k->s[w++] = argv[a][i]; if (!argv[a][i]) break; }
                    k->s[n] = 0;
                }
            }
            kstr_set(&proc->args, k);
        }
        for (int a = 0; argv[a] != NULL; a++) {
            uint32_t len = 0;
            while (argv[a][len] != '\0') len++;
            uint64_t addr = sp - (len + 1);
            char *ptr = (char *)addr;
            for (uint32_t i = 0; i <= len; i++) ptr[i] = argv[a][i];
            sp = addr;
            argv_addrs[argv_count++] = addr;
        }
    }

    /* Align stack to 16 bytes again */
    sp &= ~15ULL;

    uint32_t auxv_size = ac * sizeof(Elf64_Auxv);
    uint32_t envp_size = (envp_count + 1) * 8; // + NULL terminator
    uint32_t argc_val  = argv_count;
    uint32_t argv_size = (argc_val + 1) * 8;   // + NULL terminator
    uint32_t argc_size = 8;

    uint32_t total_stack_params = argc_size + argv_size + envp_size + auxv_size;
    sp = (sp - total_stack_params) & ~15ULL;

    uint64_t *sp_ptr = (uint64_t *)sp;
    int idx = 0;
    /* argc */
    sp_ptr[idx++] = argc_val;
    /* argv */
    for (int a = 0; a < argv_count; a++) sp_ptr[idx++] = argv_addrs[a];
    sp_ptr[idx++] = 0; // NULL
    /* envp */
    for (int e = 0; e < envp_count; e++) sp_ptr[idx++] = str_addrs[e];
    sp_ptr[idx++] = 0; // NULL
    kfree(str_addrs);

    /* Copied byte-by-byte through a volatile pointer rather than a plain
       `sp_auxv[i] = auxv[i]` struct assignment. This is NOT the same bug as
       the syscall_entry.asm stack-misalignment issue fixed elsewhere (that
       fix is confirmed independently, see drivers/video/virtio_gpu.c, which
       now uses a plain memset() with no workaround) -- reverting *this*
       byte-loop (with the asm fix in place) instead produces a *different*
       crash: a Page Fault with RIP=2 inside thread_enter_user_mode_clone's
       iretq setup (kernel/gdt_flush.asm), when process_spawn() is reached
       via a nested SYS_spawn call from a Ring-3 process (spawner.elf
       -> inherited.elf). Root cause of that second issue is still open;
       this workaround stays in place until it's diagnosed separately. */
    volatile uint8_t *sp_auxv_bytes = (volatile uint8_t *)&sp_ptr[idx];
    const uint8_t *auxv_bytes = (const uint8_t *)auxv;
    for (uint32_t b = 0; b < ac * sizeof(Elf64_Auxv); b++) {
        sp_auxv_bytes[b] = auxv_bytes[b];
    }

    if (proc) {
        VMA *entry_vma = vma_find(proc, entry_point);
        if (!entry_vma || !(entry_vma->prot & VMA_PROT_EXEC)) {
            serial_write_string("ELF Loader Error: entry point is not inside an executable mapped segment.\r\n");
            goto error_cleanup_no_file;
        }
    }

    *out_entry = entry_point;
    *out_stack_top = sp;
    return true;

error_cleanup_no_file:
    /* Unwind everything mapped so far by walking the actual page tables
       (vmm_free_user_mappings(), kernel/vmm.c) rather than a fixed-size
       tracking array -- no size limit on what gets rolled back, so a
       large binary (or its stack, interpreter, etc.) failing partway
       through can't leave untracked, unrecoverable pages behind. Doesn't
       free `pml4` itself -- this function doesn't own it; the caller
       (process_spawn()/execve(), kernel/process.c and kernel/syscall.c)
       does. */
    vmm_free_user_mappings(pml4);
    return false;
}
