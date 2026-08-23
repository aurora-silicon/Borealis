/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>

#include "agxw_kernel_policy.h"
#include "agx_heap_set.h"
#include "agx_hwdata_iomap.h"
#include "agx_initdata.h"
#include "agx_rtkit_transport.h"

static int checks;

static void check(int condition, const char *what)
{
    checks++;
    if (!condition) {
        printf("agxw-kernel-policy: FAIL: %s\n", what);
        exit(1);
    }
}

static void range(enum _AGXW_KERNEL_PROTECTION protection,
                  uint64_t start, uint64_t limit, const char *name)
{
    check(agxw_kernel_policy_validate(start, NTASI_AGX_UAT_PAGE_SIZE,
                                      protection), name);
    check(agxw_kernel_policy_validate(
              limit - NTASI_AGX_UAT_PAGE_SIZE,
              NTASI_AGX_UAT_PAGE_SIZE, protection),
          "last full page accepted");
    check(!agxw_kernel_policy_validate(
              limit, NTASI_AGX_UAT_PAGE_SIZE, protection),
          "exclusive limit rejected");
    check(!agxw_kernel_policy_validate(
              start - NTASI_AGX_UAT_PAGE_SIZE,
              NTASI_AGX_UAT_PAGE_SIZE, protection),
          "page before start rejected");
    check(!agxw_kernel_policy_validate(start, 0u, protection),
          "zero length rejected");
}

static void test_ranges(void)
{
    range(AgxwKernelFwPrivateRw,
          NTASI_AGX_INITDATA_IOVA_PRIVATE_START,
          NTASI_AGX_INITDATA_IOVA_PRIVATE_END, "private start accepted");
    range(AgxwKernelGpuRoFwPrivateRw,
          NTASI_AGX_HEAP_GPU_RO_BASE, NTASI_AGX_HEAP_GPU_RO_END,
          "GPU-RO start accepted");
    range(AgxwKernelFwSharedRw,
          NTASI_AGX_INITDATA_IOVA_SHARED_START,
          NTASI_AGX_INITDATA_IOVA_SHARED_END, "shared start accepted");
    range(AgxwKernelFwSharedRo,
          NTASI_AGX_INITDATA_IOVA_SHARED_RO_START,
          NTASI_AGX_INITDATA_IOVA_SHARED_RO_END,
          "shared-RO start accepted");
    range(AgxwKernelGpuFwSharedRw,
          NTASI_AGX_HEAP_GPU_SHARED_BASE,
          NTASI_AGX_HEAP_GPU_SHARED_END, "GPU+FW start accepted");
    range(AgxwKernelFwSharedRw,
          NTASI_AGX_RTKIT_DVA_BASE, NTASI_AGX_RTKIT_DVA_LIMIT,
          "RTKit start accepted");
    range(AgxwKernelFwMmioRw,
          NTASI_AGX_IOMAP_IOVA_MMIO_START,
          NTASI_AGX_IOMAP_IOVA_MMIO_END, "MMIO RW start accepted");
    range(AgxwKernelFwMmioRo,
          NTASI_AGX_IOMAP_IOVA_MMIO_START,
          NTASI_AGX_IOMAP_IOVA_MMIO_END, "MMIO RO start accepted");
    range(AgxwKernelFwSharedRwMmioVa,
          NTASI_AGX_IOMAP_IOVA_MMIO_START,
          NTASI_AGX_IOMAP_IOVA_MMIO_END, "SRAM VA start accepted");
}

static void test_fixed_aliases_and_holes(void)
{
    check(agxw_kernel_policy_validate(
              NTASI_AGX_INITDATA_BUFFER_MGR_LOW,
              NTASI_AGX_UAT_PAGE_SIZE, AgxwKernelGpuSharedRw),
          "BufferManager low GPU alias accepted");
    check(!agxw_kernel_policy_validate(
              NTASI_AGX_INITDATA_BUFFER_MGR_LOW,
              2u * NTASI_AGX_UAT_PAGE_SIZE, AgxwKernelGpuSharedRw),
          "BufferManager low alias exact extent enforced");
    check(agxw_kernel_policy_validate(
              NTASI_AGX_INITDATA_BUFFER_MGR_HIGH,
              NTASI_AGX_UAT_PAGE_SIZE, AgxwKernelFwSharedRw),
          "BufferManager high firmware alias accepted");
    check(!agxw_kernel_policy_validate(
              NTASI_AGX_INITDATA_BUFFER_MGR_HIGH,
              NTASI_AGX_UAT_PAGE_SIZE, AgxwKernelGpuSharedRw),
          "BufferManager high wrong policy rejected");
    check(!agxw_kernel_policy_validate(
              NTASI_AGX_IOMAP_IOVA_MMIO_START,
              NTASI_AGX_UAT_PAGE_SIZE, AgxwKernelFwSharedRw),
          "ordinary shared policy cannot escape into MMIO VA");
    check(!agxw_kernel_policy_validate(
              NTASI_AGX_INITDATA_IOVA_SHARED_START,
              NTASI_AGX_UAT_PAGE_SIZE, AgxwKernelFwMmioRw),
          "Device memattr cannot escape into shared heap");
    check(!agxw_kernel_policy_validate(
              UINT64_C(0xffffffa700000000),
              NTASI_AGX_UAT_PAGE_SIZE, AgxwKernelFwPrivateRw),
          "hole between private and shared ranges rejected");
}

static void test_protection_bits(void)
{
    const struct ntasi_agx_uat_prot *protection;

    protection = agxw_kernel_policy_protection(AgxwKernelFwPrivateRw);
    check(protection != NULL && protection->attridx == 0u &&
              protection->ap == 1u && protection->pxn == 0u,
          "private cached protection exact");
    protection = agxw_kernel_policy_protection(AgxwKernelGpuFwSharedRw);
    check(protection != NULL && protection->attridx == 2u &&
              protection->ap == 0u && protection->pxn == 1u,
          "GPU+firmware shared protection exact");
    protection = agxw_kernel_policy_protection(AgxwKernelFwMmioRo);
    check(protection != NULL && protection->attridx == 1u &&
              protection->uxn == 0u,
          "firmware MMIO RO protection exact");
    protection = agxw_kernel_policy_protection(
        AgxwKernelFwSharedRwMmioVa);
    check(protection != NULL && protection->attridx == 2u,
          "SGX SRAM uses uncached rather than Device memattr");
    check(agxw_kernel_policy_protection(AgxwKernelProtectionCount) == NULL,
          "unknown protection rejected");
}

int main(void)
{
    test_ranges();
    test_fixed_aliases_and_holes();
    test_protection_bits();
    printf("agxw-kernel-policy: OK (%d checks)\n", checks);
    return 0;
}
