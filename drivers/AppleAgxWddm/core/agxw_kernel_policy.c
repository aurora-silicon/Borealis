/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_kernel_policy.h"

#include "agx_heap_set.h"
#include "agx_hwdata_iomap.h"
#include "agx_initdata.h"
#include "agx_rtkit_transport.h"

static int range_contains(uint64_t start, uint64_t limit, uint64_t address,
                          uint64_t length)
{
    return address >= start && address < limit && length != 0u &&
           length <= limit - address;
}

int agxw_kernel_policy_validate(uint64_t device_address, uint64_t length,
                                AGXW_KERNEL_PROTECTION protection)
{
    switch (protection) {
    case AgxwKernelFwPrivateRw:
        return range_contains(NTASI_AGX_INITDATA_IOVA_PRIVATE_START,
                              NTASI_AGX_INITDATA_IOVA_PRIVATE_END,
                              device_address, length);
    case AgxwKernelGpuRoFwPrivateRw:
        return range_contains(NTASI_AGX_HEAP_GPU_RO_BASE,
                              NTASI_AGX_HEAP_GPU_RO_END,
                              device_address, length);
    case AgxwKernelFwSharedRw:
        return range_contains(NTASI_AGX_INITDATA_IOVA_SHARED_START,
                              NTASI_AGX_INITDATA_IOVA_SHARED_END,
                              device_address, length) ||
               range_contains(NTASI_AGX_RTKIT_DVA_BASE,
                              NTASI_AGX_RTKIT_DVA_LIMIT,
                              device_address, length) ||
               (device_address == NTASI_AGX_INITDATA_BUFFER_MGR_HIGH &&
                length == NTASI_AGX_UAT_PAGE_SIZE);
    case AgxwKernelFwSharedRo:
        return range_contains(NTASI_AGX_INITDATA_IOVA_SHARED_RO_START,
                              NTASI_AGX_INITDATA_IOVA_SHARED_RO_END,
                              device_address, length);
    case AgxwKernelGpuFwSharedRw:
        return range_contains(NTASI_AGX_HEAP_GPU_SHARED_BASE,
                              NTASI_AGX_HEAP_GPU_SHARED_END,
                              device_address, length);
    case AgxwKernelGpuSharedRw:
        return (device_address == NTASI_AGX_INITDATA_BUFFER_MGR_LOW &&
                length == NTASI_AGX_UAT_PAGE_SIZE) ||
               range_contains(NTASI_AGX_HEAP_GPU_SHARED_BASE,
                              NTASI_AGX_HEAP_GPU_SHARED_END,
                              device_address, length);
    case AgxwKernelFwMmioRw:
    case AgxwKernelFwMmioRo:
    case AgxwKernelFwSharedRwMmioVa:
        return range_contains(NTASI_AGX_IOMAP_IOVA_MMIO_START,
                              NTASI_AGX_IOMAP_IOVA_MMIO_END,
                              device_address, length);
    default:
        return 0;
    }
}

const struct ntasi_agx_uat_prot *agxw_kernel_policy_protection(
    AGXW_KERNEL_PROTECTION protection)
{
    static const struct ntasi_agx_uat_prot fw_private_rw = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 0,
        .attridx = 0, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot gpu_ro_fw_private_rw = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 1,
        .attridx = 0, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot fw_shared_rw = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 0,
        .attridx = 2, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot fw_shared_ro = {
        .os = 1, .ap = 1, .uxn = 0, .pxn = 0,
        .attridx = 2, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot gpu_shared_rw = {
        .os = 1, .ap = 2, .uxn = 1, .pxn = 0,
        .attridx = 2, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot gpu_fw_shared_rw = {
        .os = 1, .ap = 0, .uxn = 1, .pxn = 1,
        .attridx = 2, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot fw_mmio_rw = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 0,
        .attridx = 1, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot fw_mmio_ro = {
        .os = 1, .ap = 1, .uxn = 0, .pxn = 0,
        .attridx = 1, .sh = 0, .ng = 0,
    };

    switch (protection) {
    case AgxwKernelFwPrivateRw:
        return &fw_private_rw;
    case AgxwKernelGpuRoFwPrivateRw:
        return &gpu_ro_fw_private_rw;
    case AgxwKernelFwSharedRw:
    case AgxwKernelFwSharedRwMmioVa:
        return &fw_shared_rw;
    case AgxwKernelFwSharedRo:
        return &fw_shared_ro;
    case AgxwKernelGpuSharedRw:
        return &gpu_shared_rw;
    case AgxwKernelGpuFwSharedRw:
        return &gpu_fw_shared_rw;
    case AgxwKernelFwMmioRw:
        return &fw_mmio_rw;
    case AgxwKernelFwMmioRo:
        return &fw_mmio_ro;
    default:
        return NULL;
    }
}
