/*
 * WynlandOS - nvidia.ko: what the core asks for that a PC with Canopy does
 * not have: "not supported", as NVIDIA's own code for Linux answers there --
 * Tegra boards, virtual cards, NUMA, cgroups, power saving by the system,
 * ACPI methods of laptops.
 */
#include "canopy.h"

#define NO(name, ...)   NV_STATUS name(__VA_ARGS__) { return NV_ERR_NOT_SUPPORTED; }
#define OK(name, ...)   NV_STATUS name(__VA_ARGS__) { return NV_OK; }
#define NIL(name, ...)  void name(__VA_ARGS__) { }
#define ZERO(type, name, ...) type name(__VA_ARGS__) { return 0; }
#pragma GCC diagnostic ignored "-Wunused-parameter"

/* ---- ACPI ---- */
void nv_acpi_methods_init(NvU32 *handles) { *handles = 0; }
NIL(nv_acpi_methods_uninit, void)
NO(nv_acpi_d3cold_dsm_for_upstream_port, nv_state_t *nv, NvU8 *g, NvU32 r, NvU32 f, NvU32 *o)
NO(nv_acpi_dsm_method, nv_state_t *nv, NvU8 *g, NvU32 r, NvBool b, NvU32 f, void *i, NvU16 n, NvU32 *s, void *o, NvU16 *on)
NO(nv_acpi_ddc_method, nv_state_t *nv, void *e, NvU32 *n, NvBool b)
NO(nv_acpi_dod_method, nv_state_t *nv, NvU32 *o, NvU32 *n)
NO(nv_acpi_rom_method, nv_state_t *nv, NvU32 *i, NvU32 *o)
NO(nv_acpi_mux_method, nv_state_t *nv, NvU32 *m, NvU32 a, const char *n)
NV_STATUS nv_acpi_get_powersource(NvU32 *ac) { *ac = 1; return NV_OK; }
NV_STATUS os_get_acpi_rsdp_from_uefi(NvU32 *a) { *a = 0; return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_get_smbios_header(NvU64 *a) { *a = 0; return NV_ERR_NOT_SUPPORTED; }

/* ---- power ---- */
NO(nv_indicate_idle, nv_state_t *nv)
NO(nv_indicate_not_idle, nv_state_t *nv)
NIL(nv_idle_holdoff, nv_state_t *nv)
ZERO(NvBool, nv_dynamic_power_available, nv_state_t *nv)
NIL(nv_audio_dynamic_power, nv_state_t *nv)
NIL(nv_allow_runtime_suspend, nv_state_t *nv)
NIL(nv_disallow_runtime_suspend, nv_state_t *nv)
ZERO(NvBool, nv_s2idle_pm_configured, void)

/* ---- errors the core reports: "Xid" lines ---- */
NV_STATUS nv_log_error(nv_state_t *nv, NvU32 num, const char *fmt, va_list ap)
{
    char b[300];
    nv_format(b, sizeof b, fmt, ap);
    nv_say("Xid (%02x:%02x): %u, %s", nv ? nv->pci_info.bus : 0, nv ? nv->pci_info.slot : 0, num, b);
    return NV_OK;
}
NIL(os_add_record_for_crashLog, void *b, NvU32 n)
NIL(os_delete_record_for_crashLog, void *b)
OK(nv_emit_tracepoint_gpu_op_event, nv_state_t *nv, const nv_gpu_op_event_t *p)

/* ---- the unified memory driver (nvidia-uvm) ---- */
OK(nv_uvm_suspend, void)
OK(nv_uvm_resume, void)
OK(nv_schedule_uvm_drain_p2p, NvU8 *uuid)
NIL(nv_schedule_uvm_resume_p2p, NvU8 *uuid)

/* ---- memory of special machines ---- */
NO(nv_get_device_memory_config, nv_state_t *nv, NvU64 *a, NvU64 *b, NvU64 *c, NvU64 *d, NvU32 *e, NvS32 *f)
NO(nv_get_egm_info, nv_state_t *nv, NvU64 *a, NvU64 *s, NvS32 *n)
NO(nv_get_carveout_info, NvU64 *a, NvU64 *s)
NIL(nv_get_updated_emu_seg, NvU32 *a, NvU32 *b)
NO(os_numa_memblock_size, NvU64 *s)
NO(os_get_numa_node_memory_usage, NvS32 n, NvU64 *f, NvU64 *t)
ZERO(NvU64, os_get_reclaimable_memory_usage, void)
NO(os_numa_add_gpu_memory, void *h, NvU64 o, NvU64 s, NvU32 *n)
NO(os_numa_remove_gpu_memory, void *h, NvU64 o, NvU64 s, NvU32 n)
NO(os_offline_page_at_address, NvU64 a)
NO(os_iommu_sva_bind, void *a, void **h, NvU32 *p)
NIL(os_iommu_sva_unbind, void *h)
ZERO(void *, nv_dma_get_dev_pagemap, NvU64 a)
NIL(nv_dma_put_dev_pagemap, void *p)
NO(nv_dma_init_sysmem_window_for_fabric_access, nv_state_t *nv, NvU64 n, NvU64 *a, NvU64 *b, NvBool *c)
NIL(nv_dma_destroy_sysmem_window_for_fabric_access, nv_state_t *nv, NvU64 a, NvU64 b)
NIL(nv_pci_cxl_set_caching, nv_state_t *nv, NvBool on)

/* ---- between cards, other drivers' buffers ---- */
ZERO(NvBool, nv_grdma_pci_topology_supported, nv_state_t *nv, nv_dma_device_t *d)
NO(nv_dma_map_peer, nv_dma_device_t *d, nv_dma_device_t *p, NvU8 b, NvU64 n, NvU64 *a)
NIL(nv_dma_unmap_peer, nv_dma_device_t *d, NvU64 n, NvU64 a)
NO(nv_dma_import_sgt, nv_dma_device_t *d, struct sg_table *s, struct drm_gem_object *o)
NIL(nv_dma_release_sgt, struct sg_table *s, struct drm_gem_object *o)
NO(nv_dma_import_dma_buf, nv_dma_device_t *d, struct dma_buf *b, NvBool r, NvU32 *n, struct sg_table **s, nv_dma_buf_t **o)
NO(nv_dma_import_from_fd, nv_dma_device_t *d, NvS32 fd, NvBool r, NvU32 *n, struct sg_table **s, nv_dma_buf_t **o)
NIL(nv_dma_release_dma_buf, nv_dma_buf_t *b)
NO(nv_register_sgt, nv_state_t *nv, NvU64 *a, NvU64 n, NvU32 c, void **p, struct sg_table *s, void *i, NvBool r)
NIL(nv_unregister_sgt, nv_state_t *nv, struct sg_table **s, void **i, void *p)
NO(nv_acquire_fabric_mgmt_cap, int fd, int *dup)

/* ---- NVIDIA's capability files ---- */
ZERO(nv_cap_t *, os_nv_cap_create_dir_entry, nv_cap_t *p, const char *n, int m)
ZERO(nv_cap_t *, os_nv_cap_create_file_entry, nv_cap_t *p, const char *n, int m)
NIL(os_nv_cap_destroy_entry, nv_cap_t *c)
int os_nv_cap_validate_and_dup_fd(const nv_cap_t *c, int fd) { return -1; }
NIL(os_nv_cap_close_fd, int fd)
NvS32 os_imex_channel_get(NvU64 d) { return -1; }
ZERO(NvS32, os_imex_channel_count, void)

/* ---- cgroups ---- */
ZERO(void *, os_cgroup_for_pid, int pid, void *i, int m)
ZERO(NvU32, os_cgroup_implementation, void)
ZERO(void *, os_cgroup_get_from_fd, NvU32 fd)
NIL(os_cgroup_put, void *c)
NIL(os_cgroup_get, void *c)
ZERO(void *, os_cgroup_parent, void *c)
ZERO(void *, os_dmem_cgroup_register_region, const char *n, NvU64 s, NvU64 p, void **o)
NIL(os_dmem_cgroup_unregister_region, void *r, void *p, NvU64 n)
NO(os_dmem_cgroup_try_charge, void *r, NvU64 s, void **p, void **l)
NIL(os_dmem_cgroup_uncharge, void *p, NvU64 s)
NIL(os_dmem_cgroup_pool_state_put, void *p)
ZERO(NvBool, os_dmem_cgroup_state_evict_valuable, void *l, void *t, NvBool i, NvBool *h)

/* ---- virtual machines, confidential computing ---- */
NO(os_call_vgpu_vfio, void *p, NvU32 c)
NO(os_device_vm_present, void)
NO(os_inject_vgx_msi, NvU16 g, NvU64 a, NvU32 d)
ZERO(NvBool, os_is_tdisp_tdi_run_state, void *nv)
ZERO(bool, libspdm_check_crypto_backend, void)

/* ---- the card's I2C buses as the system's ---- */
ZERO(void *, nv_i2c_add_adapter, nv_state_t *nv, NvU32 p)
NIL(nv_i2c_del_adapter, nv_state_t *nv, void *a)

/* ---- files of the core's own (its long logs): in memory ---- */
typedef struct { NvU64 cap; NvU8 *b; } NvTmp;
NV_STATUS os_allocate_temporary_file(void **out, NvU64 size)
{
    NvTmp *t = kmalloc(sizeof *t);
    if (!t) return NV_ERR_NO_MEMORY;
    if (size > (512ull << 20) || os_alloc_mem((void **)&t->b, size) != NV_OK) { kfree(t); return NV_ERR_NO_MEMORY; }
    memset(t->b, 0, size);
    t->cap = size;
    *out = t;
    return NV_OK;
}
void os_close_file(void *f) { NvTmp *t = f; if (t) { os_free_mem(t->b); kfree(t); } }
static bool in_file(const NvTmp *t, NvU64 n, NvU64 off) { return off <= t->cap && n <= t->cap - off; }
NV_STATUS os_write_file(void *f, NvU8 *b, NvU64 n, NvU64 off)
{
    NvTmp *t = f;
    if (!in_file(t, n, off)) return NV_ERR_INVALID_ARGUMENT;
    memcpy(t->b + off, b, n);
    return NV_OK;
}
NV_STATUS os_read_file(void *f, NvU8 *b, NvU64 n, NvU64 off)
{
    NvTmp *t = f;
    if (!in_file(t, n, off)) return NV_ERR_INVALID_ARGUMENT;
    memcpy(b, t->b + off, n);
    return NV_OK;
}

/* ---- the NVLink library inside the core: its own names for the same ---- */
void *nvlink_malloc(NvU64 n);
void nvlink_free(void *p);
void *nvlink_memset(void *d, int c, NvU64 n);
void *nvlink_memcpy(void *d, const void *s, NvU64 n);
char *nvlink_strcpy(char *d, const char *s);
NvU64 nvlink_strlen(const char *s);
int nvlink_strcmp(const char *a, const char *b);
void nvlink_sleep(unsigned ms);
void nvlink_assert(int ok);
void *nvlink_allocLock(void);
void nvlink_acquireLock(void *l);
void nvlink_releaseLock(void *l);
void nvlink_freeLock(void *l);
NvU64 nvlink_get_platform_time(void);
NvBool nvlink_is_admin(void);
bool libspdm_check_crypto_backend(void);

void *nvlink_malloc(NvU64 n) { void *p; return os_alloc_mem(&p, n) == NV_OK ? p : NULL; }
void nvlink_free(void *p) { os_free_mem(p); }
void *nvlink_memset(void *d, int c, NvU64 n) { return memset(d, c, n); }
void *nvlink_memcpy(void *d, const void *s, NvU64 n) { return memcpy(d, s, n); }
char *nvlink_strcpy(char *d, const char *s) { return os_string_copy(d, s); }
NvU64 nvlink_strlen(const char *s) { return os_string_length(s); }
int nvlink_strcmp(const char *a, const char *b) { return os_string_compare(a, b); }
void nvlink_sleep(unsigned ms) { os_delay(ms); }
void nvlink_assert(int ok) { if (!ok) nv_say("nvlink: assertion failed at %p", __builtin_return_address(0)); }
void *nvlink_allocLock(void) { return os_alloc_semaphore(1); }
void nvlink_acquireLock(void *l) { os_acquire_semaphore(l); }
void nvlink_releaseLock(void *l) { os_release_semaphore(l); }
void nvlink_freeLock(void *l) { os_free_semaphore(l); }
NvU64 nvlink_get_platform_time(void) { return sched_clock_ns(); }
NvBool nvlink_is_admin(void) { return os_is_administrator(); }

/* ---- NVIDIA's own boards (Tegra), and what hangs on them ---- */
NO(nv_bpmp_send_mrq, nv_state_t *nv, NvU32 m, const void *i, NvU32 in, void *o, NvU32 on, NvS32 *r, NvS32 *e)
NIL(nv_control_soc_irqs, nv_state_t *nv, NvBool on)
NIL(nv_disable_clk, nv_state_t *nv, TEGRASOC_WHICH_CLK c)
NO(nv_enable_clk, nv_state_t *nv, TEGRASOC_WHICH_CLK c)
NO(nv_get_max_freq, nv_state_t *nv, TEGRASOC_WHICH_CLK c, NvU32 *f)
NO(nv_set_freq, nv_state_t *nv, TEGRASOC_WHICH_CLK c, NvU32 f)
NIL(nv_get_disp_smmu_stream_ids, nv_state_t *nv, NvU32 *a, NvU32 *b)
NO(nv_get_num_dpaux_instances, nv_state_t *nv, NvU32 *n)
NO(nv_get_syncpoint_aperture, NvU32 i, NvU64 *a, NvU64 *b, NvU32 *c)
NO(nv_get_tegra_brightness_level, nv_state_t *nv, NvU32 *l)
NO(nv_set_tegra_brightness_level, nv_state_t *nv, NvU32 l)
NO(nv_i2c_bus_status, nv_state_t *nv, NvU32 p, NvS32 *a, NvS32 *b)
NO(nv_i2c_transfer, nv_state_t *nv, NvU32 p, NvU8 a, nv_i2c_msg_t *m, int n)
NIL(nv_i2c_unregister_clients, nv_state_t *nv)
NO(nv_imp_enable_disable_rfl, nv_state_t *nv, NvBool on)
NO(nv_imp_get_import_data, TEGRA_IMP_IMPORT_DATA *d)
NO(nv_imp_get_uefi_data, nv_state_t *nv, NvU32 *a, NvU32 *b)
NO(nv_imp_icc_set_bw, nv_state_t *nv, NvU32 a, NvU32 b)
NIL(nv_pci_tegra_pm_deinit, nv_state_t *nv)
ZERO(NvBool, nv_pci_tegra_pm_init, nv_state_t *nv)
NO(nv_tegra_dce_client_ipc_send_recv, NvU32 c, void *m, NvU32 n)
NO(nv_tegra_dce_register_ipc_client, NvU32 t, void *c, nvTegraDceClientIpcCallback f, NvU32 *h)
NO(nv_tegra_dce_unregister_ipc_client, NvU32 h)
ZERO(NvU32, nv_tegra_get_rm_interface_type, NvU32 t)
NO(os_get_tegra_platform, NvU32 *p)
NO(os_tegra_igpu_perf_boost, void *h, NvBool on, NvU32 ms, int cl)
NO(os_read_device_cert_digests, void *nv, const NvU8 *c, NvU32 n, NvU8 *t, NvU8 *l, NvU32 *s)
NO(os_read_device_certificate, void *nv, NvU8 *b, NvU32 *n)

/* the NVLink fabric's manager: a program of big servers, none here */
int nvlink_acquire_fabric_mgmt_cap(void *priv, NvU64 fd);
int nvlink_is_fabric_manager(void *priv);
int nvlink_acquire_fabric_mgmt_cap(void *priv, NvU64 fd) { return -(int)NV_ERR_NOT_SUPPORTED; }
int nvlink_is_fabric_manager(void *priv) { return 0; }
