/*
 * WynlandOS - nvidia.ko: the driver's settings (NVreg_* of Linux's module:
 * kernel-open/nvidia/nv-reg.h, the same names and defaults). The core reads
 * them from its registry, NVIDIA's libraries from
 * /proc/driver/nvidia/params.
 */
#include "canopy.h"

#define P(n, v) static NvU32 v_##n = (NvU32)(v);
#define PARAMS \
    P(ResmanDebugLevel, ~0u) P(RmLogonRC, 1) \
    /* our own /dev/nvidia*: nobody is to make them */ \
    P(ModifyDeviceFiles, 0) P(DeviceFileUID, 0) P(DeviceFileGID, 0) P(DeviceFileMode, 0666) \
    P(InitializeSystemMemoryAllocations, 1) P(EnableMSI, 1) P(EnablePCIeGen3, 0) P(MemoryPoolSize, 0) \
    P(KMallocHeapMaxSize, 0) P(VMallocHeapMaxSize, 0) P(IgnoreMMIOCheck, 0) P(EnableStreamMemOPs, 0) \
    P(EnableNUMA, 0) P(NvLinkDisable, 0) P(RmProfilingAdminOnly, 1) P(PreserveVideoMemoryAllocations, 2) \
    P(UseKernelSuspendNotifiers, 1) P(EnableS0ixPowerManagement, 0) P(S0ixPowerManagementVideoMemoryThreshold, 256) \
    P(DynamicPowerManagement, 0) P(DynamicPowerManagementVideoMemoryThreshold, 200) P(TegraGpuPgMask, ~0u) \
    P(RegisterPCIDriver, 1) P(EnablePCIeErrorRecovery, 1) P(EnablePCIERelaxedOrderingMode, 0) \
    P(EnableResizableBar, 0) P(EnableGpuFirmware, 0x12) P(EnableGpuFirmwareLogs, 2) \
    P(RmNvlinkBandwidthLinkCount, 0) P(EnableDbgBreakpoint, 0) P(OpenRmEnableUnsupportedGpus, 1) \
    P(DmaRemapPeerMmio, 1) P(ImexChannelCount, 2048) P(CreateImexChannel0, 0) P(EnableSystemMemoryPools, 0x211) \
    P(OsEnableCxlSupport, 0) P(EnableDebuggerInterface, 0) P(GpuInitOnProbe, 2)
PARAMS
#undef P
#define P(n, v) { (char *)#n, &v_##n },
nv_parm_t nv_parms[] = { PARAMS { NULL, NULL } };
#undef P

uint32_t nv_param(const char *name)
{
    for (nv_parm_t *p = nv_parms; p->name; p++)
        if (!os_string_compare(p->name, name)) return *p->data;
    return 0;
}

NV_STATUS os_registry_init(void)
{
    for (nv_parm_t *p = nv_parms; p->name; p++) rm_write_registry_dword(NULL, NULL, p->name, *p->data);
    return NV_OK;
}

int nv_params_text(char *out, size_t cap)
{
    int n = 0;
    for (nv_parm_t *p = nv_parms; p->name; p++)
        n += os_snprintf(out + n, (NvU32)(cap - n), "%s: %u\n", p->name, *p->data);
    n += os_snprintf(out + n, (NvU32)(cap - n), "CoherentGPUMemoryMode: \"driver\"\n");
    static const char *const strs[] = { "RegistryDwords", "RegistryDwordsPerDevice", "RegistryBinaryFilePerDevice",
                                        "RmMsg", "GpuBlacklist", "TemporaryFilePath", "ExcludedGpus" };
    for (uint32_t i = 0; i < sizeof strs / sizeof *strs; i++)
        n += os_snprintf(out + n, (NvU32)(cap - n), "%s: \"\"\n", strs[i]);
    return n;
}
