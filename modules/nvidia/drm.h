/*
 * WynlandOS - nvidia.ko: the DRM nodes, /dev/dri/card0 and renderD128
 * gem.c: buffers, sharing them, fences. screen.c: the nodes, monitors, frames.
 */
#pragma once

#include "canopy.h"
#include <wynland/moddev.h>
#include <wynland/drm_uapi.h>
#include <nvkms-kapi.h>
#include <nv_drm_common_ioctl.h>
#include <nvidia-modeset-os-interface.h>

extern struct NvKmsKapiFunctionsTable nv_kapi;        /* nvkms.c */
extern int copy_to_user(void *dst, const void *src, size_t n);
extern int copy_from_user(void *dst, const void *src, size_t n);

/* ---- the card, as both parts see it ---- */
typedef struct {
    struct NvKmsKapiDevice *dev;
    NvGpu   *gpu;
    struct NvKmsKapiDeviceResourcesInfo res;
    uint32_t page_gen;                                /* for block-linear modifiers */
} NvScreen;
extern NvScreen g_scr;
/* over the buffers, frames and heads. Taken before NVKMS's own; never in
   what the core calls back */
void scr_lock(void);
void scr_unlock(void);

/* ---- fences ---- */
typedef struct Fence Fence;
void   fence_put(Fence *f);

/* ---- buffers ---- */
typedef struct Gem {
    int32_t  refs;
    uint32_t no;                                      /* its mmap() offset's upper half */
    uint64_t size;
    struct NvKmsKapiMemory *mem;
    uint64_t bar;                                     /* where the processor sees it, once asked */
    NvU64   *pages; NvU32 npages;                     /* (in the machine's memory instead) */
    Fence   *busy;                                    /* who draws into it says when it is done */
    /* a fence context instead: a semaphore of a program's, its n-th value */
    struct NvKmsKapiSemaphoreSurface *sem;
    uint64_t sem_index;
    struct Waiter *waiters;
} Gem;

/* the numbers a program has for buffers. Under scr_lock() */
typedef struct GemMap { struct GemMap *next; Gem *g; uint64_t pid; } GemMap;   /* seen by a process */
typedef struct { Gem **g; uint32_t n; GemMap *maps; } Handles;

Gem    *gem_new(struct NvKmsKapiMemory *mem, uint64_t size);         /* mem is its from now on, also on failure */
Gem    *gem_alloc(uint64_t size, bool pitch, bool scanout, bool uncached, NvU8 *compressible, bool sysmem_too);
void    gem_put(Gem *g);
bool    gem_bar(Gem *g);                              /* fills in bar or pages */
int64_t gem_add(Handles *h, Gem *g, uint32_t *handle);               /* takes the reference, also on failure */
Gem    *gem_get(Handles *h, uint32_t handle);         /* no reference: as long as the lock is held */
int64_t gem_close(Handles *h, uint32_t handle);
void    gem_close_all(Handles *h);
int64_t gem_mmap(Handles *h, uint64_t offset, uint64_t pages, uint32_t prot, uint64_t *pte);
void    gem_reap(void);                               /* once in a while: what processes that ended had mapped */
int64_t gem_to_fd(Handles *h, struct drm_prime_handle_u *p);
int64_t gem_from_fd(Handles *h, struct drm_prime_handle_u *p);
/* NVIDIA's own calls about buffers and fences (0x40 taken off); -ENOTTY: not one */
int64_t gem_call(Handles *h, uint32_t nr, void *b);
bool    gem_start(void);

/* ---- screen.c ---- */
bool screen_start(void);
