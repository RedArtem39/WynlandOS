/*
 * WynlandOS - Boot Information Structure
 * Shared between the UEFI bootloader and the kernel.
 * The bootloader fills this structure, then passes a pointer to the kernel.
 */

#pragma once

#include <wynland/types.h>

/* UEFI Memory types (simplified) */
#define MEMORY_USABLE           1
#define MEMORY_RESERVED         2
#define MEMORY_ACPI_RECLAIMABLE 3
#define MEMORY_ACPI_NVS         4
#define MEMORY_BAD              5
#define MEMORY_BOOTLOADER       6
#define MEMORY_KERNEL           7
#define MEMORY_FRAMEBUFFER      8

/* A single memory region descriptor */
typedef struct PACKED {
    uint64_t base;      /* Physical base address */
    uint64_t size;      /* Size in bytes */
    uint32_t type;      /* MEMORY_* type */
    uint32_t reserved;  /* Padding for alignment */
} MemoryRegion;

/* Framebuffer pixel format */
/* fb_format as the loader writes it (boot/boot.c): 1 when the GOP says
   PixelBlueGreenRedReserved (bytes B,G,R,x: DRM's XRGB8888, the common
   one), 0 for PixelRedGreenBlueReserved (R,G,B,x: XBGR8888). (The names
   here once said the opposite: the firmware framebuffer path showed red
   and blue swapped on a desktop's NVIDIA GOP.) */
typedef enum {
    PIXEL_FORMAT_RGBX = 0,
    PIXEL_FORMAT_BGRX = 1,
} PixelFormat;

/* Information passed from bootloader to kernel */
typedef struct PACKED {
    /* === Framebuffer === */
    uint64_t    fb_addr;        /* Physical address of the framebuffer */
    uint32_t    fb_width;       /* Horizontal resolution in pixels */
    uint32_t    fb_height;      /* Vertical resolution in pixels */
    uint32_t    fb_pitch;       /* Bytes per scanline */
    uint32_t    fb_bpp;         /* Bits per pixel (usually 32) */
    uint32_t    fb_format;      /* Pixel format */

    /* === Memory Map === */
    uint64_t    mmap_addr;      /* Pointer to array of MemoryRegion */
    uint32_t    mmap_entries;   /* Number of entries in the memory map */
    uint32_t    mmap_reserved;  /* Padding */
    uint64_t    total_memory;   /* Total usable memory in bytes */

    /* === ACPI === */
    uint64_t    rsdp_addr;      /* Physical address of ACPI RSDP table */

    /* === Kernel === */
    uint64_t    kernel_phys;    /* Physical address where kernel was loaded */
    uint64_t    kernel_size;    /* Size of kernel image in bytes */

    /* === Magic === */
    uint64_t    magic;          /* WYNLAND_BOOT_MAGIC - for validation */

    /* === The boot log that outlives a crash (include/wynland/bootlog.h) === */
    uint64_t    log_addr;       /* physical; 0: none this boot */

    /* === The live boot: the disk's start, read into RAM by the loader === */
    uint64_t    ramdisk_addr;   /* physical: a table of the pieces' physical addresses
                                   (uint64_t, RAMDISK_CHUNK bytes each, in disk order);
                                   0: no live boot (the disk drivers find the disk) */
    uint64_t    ramdisk_size;   /* bytes: LBA 0 up to the end of the root partition */
} BootInfo;

#define RAMDISK_CHUNK (4ULL << 20)

#define WYNLAND_BOOT_MAGIC 0x57594E4C414E4400ULL  /* "WYNLAND\0" as uint64 */
