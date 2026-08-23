/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * The ISP's IOMMU, driven.  AppleIspIovaCore.{c,h} holds the contract -- the
 * six-window decode, the register offsets, the TTBR/PTE codecs and the IOVA
 * allocator; this file is the MMIO and the DMA allocation that act on it.
 *
 * Reimplemented from the GPL-2.0 Linux drivers drivers/iommu/apple-dart.c and
 * drivers/media/platform/apple/isp/isp-iommu.c at Asahi linux-asahi
 * 030248d39b401c94695c9f7df2fed630d35120cd, and from the MIT-licensed m1n1
 * src/dart.c.  Register offsets and the page-table format are hardware facts.
 * See LICENSES.md.
 *
 * ==========================================================================
 * ADOPT, NEVER REPLACE
 * ==========================================================================
 * iBoot placed the ISP firmware in DRAM (`pre-loaded = 1`) and installed a
 * SID-0 page table that maps it at IOVA 0.  This driver walks that table and
 * adds entries above heap_top; it never writes TTBR and never allocates an L1.
 *
 * Installing a fresh TTBR here would unmap a coprocessor's own text out from
 * under it in the moment before we reset it into that text.  There is no
 * recovery from that short of a full machine power cycle, and the symptom --
 * the stage-1 magic never appearing -- is indistinguishable from the firmware
 * carveout having been destroyed by Windows.  Which is precisely the question
 * this driver exists to answer, so the two must not be confusable.
 *
 * ==========================================================================
 * WHAT "KEPT IN SYNC" COSTS
 * ==========================================================================
 * Asahi's binding says the ISP's three IOMMUs "must be kept in sync".  There is
 * ONE page table.  Per-instance work is exactly two things: the TTBR/TCR
 * programming at attach (which we skip, because we adopt) and TLB invalidation
 * (which we do broadcast, to all three).  Everything else -- the table, the
 * allocator, the IOVA space -- is singular.  See AppleIspIovaCore.h.
 */

#include "AppleIsp.h"

/* dart-isp0 publishes pa_width = 42; nothing above that can be described. */
#define NTASI_ISP_DART_PA_LIMIT (1ULL << NTASI_ISP_DART_PA_WIDTH)

#define NTASI_ISP_DART_TLB_POLL_TRIES 1000u
#define NTASI_ISP_DART_TLB_POLL_US    10u

/* ------------------------------------------------------------------ table IO */

/*
 * Page tables are mapped non-cached.  The DART walker is coherent on this SoC,
 * so cached would also be correct, but non-cached removes the entire class of
 * "the walker read a stale entry" bug for the cost of a few hundred uncached
 * writes per streaming start.  That is a trade worth taking in a driver whose
 * failure mode is a coprocessor DMAing into the wrong page.
 */
static volatile ULONGLONG *AppleIspMapTable(_In_ ULONGLONG Physical)
{
    PHYSICAL_ADDRESS address;

    address.QuadPart = (LONGLONG)Physical;
    return (volatile ULONGLONG *)MmMapIoSpaceEx(address,
                                                NTASI_ISP_DART_PAGE_SIZE,
                                                PAGE_READWRITE | PAGE_NOCACHE);
}

static VOID AppleIspUnmapTable(_In_opt_ volatile ULONGLONG *Table)
{
    if (Table != NULL)
        MmUnmapIoSpace((PVOID)(ULONG_PTR)Table, NTASI_ISP_DART_PAGE_SIZE);
}

/* ------------------------------------------------------------ TLB broadcast */

VOID AppleIspDartFlush(_Inout_ PNTASI_ISP_DEVICE Device)
{
    ULONG instance;

    /*
     * Every translation instance walks the same tree through its own TLB, so an
     * invalidation that reaches only one of them leaves two caches holding a
     * mapping the host has already torn down.  All three, always.
     */
    for (instance = 0; instance < NTASI_ISP_DART_TRANSLATION_COUNT; instance++) {
        PVOID base = Device->Mapped[NTASI_ISP_RES_DART_FIRST + instance];
        ULONG tries;

        if (base == NULL)
            continue;

        AppleIspWrite32(base, NTASI_ISP_DART_TLB_COMMAND_OFFSET,
                        ntasi_isp_dart_tlb_flush_command(NTASI_ISP_DART_SID));

        for (tries = 0; tries < NTASI_ISP_DART_TLB_POLL_TRIES; tries++) {
            ULONG status = AppleIspRead32(base,
                                          NTASI_ISP_DART_TLB_COMMAND_OFFSET);

            if ((status & NTASI_ISP_DART_TLB_COMMAND_BUSY) == 0u)
                break;
            KeStallExecutionProcessor(NTASI_ISP_DART_TLB_POLL_US);
        }

        if (tries == NTASI_ISP_DART_TLB_POLL_TRIES) {
            /*
             * Not fatal on its own -- but say so, because a wedged invalidation
             * engine turns every later unmap into a silent stale mapping.
             */
            NTASI_ISP_ERR("DART instance %lu TLB invalidate never cleared BUSY",
                          instance);
        }
    }
}

/* ------------------------------------------------------------------- adopt */

static NTSTATUS AppleIspDartWalk(_Inout_ PNTASI_ISP_DEVICE Device,
                                 _In_ ULONGLONG Iova, _Out_ PULONGLONG Physical)
{
    ULONG l1Index = ntasi_isp_dart_l1_index(Iova);
    ULONG l2Index = ntasi_isp_dart_l2_index(Iova);
    ULONGLONG l2Physical = 0;
    ULONGLONG descriptor;
    ULONGLONG leaf;
    volatile ULONGLONG *l2;
    NTSTATUS status;

    *Physical = 0;

    if (Device->DartL1 == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (l1Index >= NTASI_ISP_DART_L2_ENTRIES)
        return STATUS_INVALID_PARAMETER;

    descriptor = Device->DartL1[l1Index];
    if (!ntasi_isp_dart_table_descriptor_decode(descriptor, &l2Physical))
        return STATUS_NOT_FOUND;

    l2 = AppleIspMapTable(l2Physical);
    if (l2 == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    leaf = l2[l2Index];
    AppleIspUnmapTable(l2);

    if (ntasi_dart_pte_decode(&ntasi_dart_params_t8110, leaf, Physical) !=
        NTASI_DART_OK) {
        status = STATUS_NOT_FOUND;
    } else {
        *Physical += Iova & (NTASI_ISP_DART_PAGE_SIZE - 1u);
        status = STATUS_SUCCESS;
    }

    return status;
}

NTSTATUS AppleIspDartAdopt(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PVOID base = Device->Mapped[NTASI_ISP_RES_DART_LLT];
    ULONG params1;
    ULONG params3;
    ULONG params4;
    ULONG protect;
    ULONG ttbr;
    ULONG tcr;
    ULONGLONG l1Physical = 0;
    ULONGLONG resolved = 0;
    ULONGLONG expected = 0;
    NTSTATUS status;

    if (base == NULL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    /*
     * Confirm the silicon is the shape the ADT says before trusting any offset.
     * A page_shift other than 14 or a sid_count other than 16 means this is not
     * dart-isp0 and every register offset below is pointing at something else.
     */
    params1 = AppleIspRead32(base, NTASI_ISP_DART_PARAMS1_OFFSET);
    params3 = AppleIspRead32(base, NTASI_ISP_DART_PARAMS3_OFFSET);
    params4 = AppleIspRead32(base, NTASI_ISP_DART_PARAMS4_OFFSET);

    if (((params1 & NTASI_ISP_DART_PARAMS1_LOG2_PAGE_SIZE_MASK) >>
         NTASI_ISP_DART_PARAMS1_LOG2_PAGE_SIZE_SHIFT) !=
        NTASI_ISP_DART_PAGE_SHIFT) {
        NTASI_ISP_ERR("dart-isp0 PARAMS1 %08lx does not describe 16 KiB pages",
                      params1);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (((params3 & NTASI_ISP_DART_PARAMS3_PA_WIDTH_MASK) >>
         NTASI_ISP_DART_PARAMS3_PA_WIDTH_SHIFT) != NTASI_ISP_DART_PA_WIDTH) {
        NTASI_ISP_ERR("dart-isp0 PARAMS3 %08lx does not describe pa_width 42",
                      params3);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if ((params4 & NTASI_ISP_DART_PARAMS4_SID_COUNT_MASK) <
        NTASI_ISP_DART_SID_COUNT) {
        NTASI_ISP_ERR("dart-isp0 PARAMS4 %08lx reports too few streams", params4);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * PROTECT bit 0 locks TCR and TTBR against further writes.  We never write
     * either, so a locked DART is not an obstacle -- it is confirmation that
     * adopting is the only available path, and worth recording as such.
     */
    protect = AppleIspRead32(base, NTASI_ISP_DART_PROTECT_OFFSET);
    tcr = AppleIspRead32(base, ntasi_isp_dart_tcr_offset(NTASI_ISP_DART_SID));
    ttbr = AppleIspRead32(base,
                          ntasi_isp_dart_ttbr_offset(NTASI_ISP_DART_SID, 0));

    NTASI_ISP_INFO("dart-isp0 protect=%08lx tcr=%08lx ttbr=%08lx%s", protect, tcr,
                   ttbr,
                   (protect & NTASI_ISP_DART_PROTECT_TCR_TTBR) ? " (locked)"
                                                               : "");

    if ((tcr & NTASI_ISP_DART_TCR_TRANSLATE_ENABLE) == 0u) {
        /*
         * Translation off means the stream is in bypass, which for this device
         * would mean iBoot never installed the firmware mapping at all.  Refuse
         * rather than guess: see the source-level contract "USB DARTs are left in
         * bypass" for how badly a bypassed stream can end.
         */
        NTASI_ISP_ERR("dart-isp0 stream 0 has translation disabled (tcr=%08lx)",
                      tcr);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (!ntasi_isp_dart_ttbr_decode(ttbr, &l1Physical)) {
        NTASI_ISP_ERR("dart-isp0 stream 0 TTBR %08lx is not valid", ttbr);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Device->DartL1Physical = l1Physical;
    Device->DartL1 = AppleIspMapTable(l1Physical);
    if (Device->DartL1 == NULL) {
        NTASI_ISP_ERR("could not map the inherited L1 at %I64x", l1Physical);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Device->DartAdopted = TRUE;
    AppleIspAdvancePhase(Device, NtasiIspPhaseDartAdopted);

    /*
     * ==================================================================
     * THE MEASUREMENT
     * ==================================================================
     * Walk the table iBoot left behind and ask what IOVA 0 resolves to.  If it
     * is still NTASI_ISP_FW_TEXT_PHYS then the firmware carveout survived Mu
     * and the Windows loader, and blocker #1 of
     * drivers/AppleIsp/README.md is closed -- without powering anything
     * on, without resetting the coprocessor, and without a debugger.
     *
     * If it is not, STOP.  Resetting the core into a destroyed image is how you
     * turn a diagnosable problem into a hang.
     */
    (VOID)ntasi_isp_iova_expected_firmware_mapping(0u, &expected);
    Device->Telemetry.ExpectedIova0Physical = expected;
    Device->Telemetry.FirmwareMappingChecked = 1u;

    status = AppleIspDartWalk(Device, 0u, &resolved);
    Device->Telemetry.InheritedIova0Physical = resolved;

    if (!NT_SUCCESS(status)) {
        NTASI_ISP_ERR("IOVA 0 is not mapped in the inherited table (0x%08lx) -- "
                      "the ISP firmware carveout did not survive the boot chain",
                      status);
        Device->Telemetry.FirmwareMappingIntact = 0u;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    if (resolved != expected) {
        NTASI_ISP_ERR("IOVA 0 resolves to %I64x, expected %I64x -- the ISP "
                      "firmware carveout was handed to Windows and overwritten",
                      resolved, expected);
        Device->Telemetry.FirmwareMappingIntact = 0u;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    /*
     * Check the __DATA segment too.  __TEXT alone passing would be consistent
     * with only the first megabyte having been spared, and the physical backing
     * is deliberately discontiguous across the seam -- so this is a genuinely
     * independent probe, not a restatement.
     */
    (VOID)ntasi_isp_iova_expected_firmware_mapping(NTASI_ISP_FW_DATA_IOVA,
                                                   &expected);
    status = AppleIspDartWalk(Device, NTASI_ISP_FW_DATA_IOVA, &resolved);
    if (!NT_SUCCESS(status) || resolved != expected) {
        NTASI_ISP_ERR("firmware __DATA at IOVA %x resolves to %I64x, expected "
                      "%I64x", NTASI_ISP_FW_DATA_IOVA, resolved, expected);
        Device->Telemetry.FirmwareMappingIntact = 0u;
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    Device->Telemetry.FirmwareMappingIntact = 1u;
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareMappingVerified);
    NTASI_ISP_INFO("firmware carveout intact: IOVA 0 -> %I64x, __DATA -> %I64x",
                   Device->Telemetry.InheritedIova0Physical, resolved);

    return STATUS_SUCCESS;
}

/* --------------------------------------------------------------- L2 tables */

static NTSTATUS AppleIspDartGetL2(_Inout_ PNTASI_ISP_DEVICE Device,
                                  _In_ ULONG L1Index, _In_ BOOLEAN Create,
                                  _Out_ volatile ULONGLONG **Table)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS physical;
    ULONGLONG descriptor = 0;
    ULONGLONG l2Physical = 0;
    volatile ULONGLONG *l2;
    PVOID allocation;
    ULONG i;

    *Table = NULL;

    if (L1Index >= NTASI_ISP_DART_L2_ENTRIES)
        return STATUS_INVALID_PARAMETER;

    /* Already created by us?  Reuse the mapping rather than re-map it. */
    for (i = 0; i < Device->L2Count; i++) {
        if (Device->L2Index[i] == L1Index) {
            *Table = Device->L2Virtual[i];
            return STATUS_SUCCESS;
        }
    }

    descriptor = Device->DartL1[L1Index];
    if (ntasi_isp_dart_table_descriptor_decode(descriptor, &l2Physical)) {
        /*
         * An L2 iBoot installed.  Map it, but do NOT record it in L2Allocation:
         * it is not ours to free.  It is recorded in the reuse list with a NULL
         * allocation so teardown unmaps without freeing.
         */
        if (Device->L2Count >= NTASI_ISP_DART_L2_TABLES_MAX)
            return STATUS_INSUFFICIENT_RESOURCES;

        l2 = AppleIspMapTable(l2Physical);
        if (l2 == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;

        Device->L2Allocation[Device->L2Count] = NULL;
        Device->L2Virtual[Device->L2Count] = l2;
        Device->L2Index[Device->L2Count] = L1Index;
        Device->L2Count++;
        *Table = l2;
        return STATUS_SUCCESS;
    }

    if (!Create)
        return STATUS_NOT_FOUND;

    if (Device->L2Count >= NTASI_ISP_DART_L2_TABLES_MAX) {
        NTASI_ISP_ERR("out of L2 table slots (max %u)",
                      NTASI_ISP_DART_L2_TABLES_MAX);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /*
     * A 16 KiB table that must not cross a 16 KiB boundary is, necessarily,
     * 16 KiB aligned -- which is what the descriptor encoder requires.  Using
     * BoundaryAddressMultiple this way is cheaper and more reliable than
     * over-allocating and aligning by hand.
     */
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(NTASI_ISP_DART_PA_LIMIT - 1ULL);
    boundary.QuadPart = NTASI_ISP_DART_PAGE_SIZE;

    allocation = MmAllocateContiguousMemorySpecifyCache(
        NTASI_ISP_DART_PAGE_SIZE, low, high, boundary, MmNonCached);
    if (allocation == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(allocation, NTASI_ISP_DART_PAGE_SIZE);
    physical = MmGetPhysicalAddress(allocation);

    if (!ntasi_isp_dart_table_descriptor_encode((ULONGLONG)physical.QuadPart,
                                                &descriptor)) {
        NTASI_ISP_ERR("L2 table at %I64x cannot be described by a T8110 "
                      "descriptor", (ULONGLONG)physical.QuadPart);
        MmFreeContiguousMemorySpecifyCache(allocation, NTASI_ISP_DART_PAGE_SIZE,
                                           MmNonCached);
        return STATUS_INVALID_ADDRESS;
    }

    Device->L2Allocation[Device->L2Count] = allocation;
    Device->L2Virtual[Device->L2Count] = (volatile ULONGLONG *)allocation;
    Device->L2Index[Device->L2Count] = L1Index;
    Device->L2Count++;

    /* The table must be zeroed and visible before the L1 entry points at it. */
    KeMemoryBarrier();
    Device->DartL1[L1Index] = descriptor;
    KeMemoryBarrier();

    *Table = (volatile ULONGLONG *)allocation;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------- map / unmap */

NTSTATUS AppleIspDartMap(_Inout_ PNTASI_ISP_DEVICE Device, _In_ ULONGLONG Iova,
                         _In_ PHYSICAL_ADDRESS Physical, _In_ ULONGLONG Size)
{
    ULONGLONG offset;
    NTSTATUS status;

    if (Device->DartL1 == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (Size == 0u)
        return STATUS_INVALID_PARAMETER;
    if ((Iova & (NTASI_ISP_DART_PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_PARAMETER;
    if ((Physical.QuadPart & (NTASI_ISP_DART_PAGE_SIZE - 1)) != 0)
        return STATUS_INVALID_PARAMETER;
    if ((Size & (NTASI_ISP_DART_PAGE_SIZE - 1u)) != 0u)
        return STATUS_INVALID_PARAMETER;

    /*
     * Refuse to touch the firmware's own IOVA under any circumstances.  The
     * allocator already never hands these out; this is the second, independent
     * gate, because the consequence of getting it wrong once is unrecoverable.
     */
    {
        ULONGLONG unused;

        if (ntasi_isp_iova_expected_firmware_mapping(Iova, &unused) ||
            ntasi_isp_iova_expected_firmware_mapping(Iova + Size - 1u, &unused)) {
            NTASI_ISP_ERR("refusing to remap firmware IOVA %I64x+%I64x", Iova,
                          Size);
            return STATUS_INVALID_ADDRESS;
        }
    }

    for (offset = 0; offset < Size; offset += NTASI_ISP_DART_PAGE_SIZE) {
        ULONGLONG iova = Iova + offset;
        ULONGLONG physical = (ULONGLONG)Physical.QuadPart + offset;
        volatile ULONGLONG *l2 = NULL;
        ULONGLONG pte = 0;

        status = AppleIspDartGetL2(Device, ntasi_isp_dart_l1_index(iova), TRUE,
                                   &l2);
        if (!NT_SUCCESS(status))
            goto unwind;

        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, physical, 0u, &pte) !=
            NTASI_DART_OK) {
            status = STATUS_INVALID_ADDRESS;
            goto unwind;
        }

        l2[ntasi_isp_dart_l2_index(iova)] = pte;
    }

    KeMemoryBarrier();
    AppleIspDartFlush(Device);
    return STATUS_SUCCESS;

unwind:
    /* Leave nothing half-mapped: a partial mapping is a fault the firmware
     * takes at DMA time, long after the cause has scrolled away. */
    if (offset > 0u)
        (VOID)AppleIspDartUnmap(Device, Iova, offset);
    return status;
}

NTSTATUS AppleIspDartUnmap(_Inout_ PNTASI_ISP_DEVICE Device, _In_ ULONGLONG Iova,
                           _In_ ULONGLONG Size)
{
    ULONGLONG offset;

    if (Device->DartL1 == NULL)
        return STATUS_DEVICE_NOT_READY;

    for (offset = 0; offset < Size; offset += NTASI_ISP_DART_PAGE_SIZE) {
        ULONGLONG iova = Iova + offset;
        volatile ULONGLONG *l2 = NULL;

        if (!NT_SUCCESS(AppleIspDartGetL2(Device, ntasi_isp_dart_l1_index(iova),
                                          FALSE, &l2)))
            continue;

        l2[ntasi_isp_dart_l2_index(iova)] = 0u;
    }

    KeMemoryBarrier();
    AppleIspDartFlush(Device);
    return STATUS_SUCCESS;
}

VOID AppleIspDartRelease(_Inout_ PNTASI_ISP_DEVICE Device)
{
    ULONG i;

    for (i = 0; i < Device->L2Count; i++) {
        if (Device->L2Allocation[i] != NULL) {
            /*
             * Ours: clear the L1 entry FIRST so the walker can never follow a
             * pointer into memory we are about to hand back.
             */
            if (Device->DartL1 != NULL)
                Device->DartL1[Device->L2Index[i]] = 0u;
            KeMemoryBarrier();
            AppleIspDartFlush(Device);

            MmFreeContiguousMemorySpecifyCache(Device->L2Allocation[i],
                                               NTASI_ISP_DART_PAGE_SIZE,
                                               MmNonCached);
        } else if (Device->L2Virtual[i] != NULL) {
            /* iBoot's: unmap our view, leave the table itself alone. */
            AppleIspUnmapTable(Device->L2Virtual[i]);
        }

        Device->L2Allocation[i] = NULL;
        Device->L2Virtual[i] = NULL;
        Device->L2Index[i] = 0;
    }
    Device->L2Count = 0;

    if (Device->DartL1 != NULL) {
        AppleIspUnmapTable(Device->DartL1);
        Device->DartL1 = NULL;
    }
    Device->DartL1Physical = 0;
    Device->DartAdopted = FALSE;
}

/* ---------------------------------------------------------------- surfaces */

NTSTATUS AppleIspSurfaceCreate(_Inout_ PNTASI_ISP_DEVICE Device,
                               _In_ ULONGLONG Size,
                               _Out_ PNTASI_ISP_SURFACE Surface)
{
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS physical;
    ULONGLONG rounded;
    ULONGLONG aligned;
    ULONGLONG delta;
    SIZE_T allocationSize;
    PVOID allocation;
    ULONGLONG iova = 0;
    NTSTATUS status;

    RtlZeroMemory(Surface, sizeof(*Surface));

    rounded = ntasi_isp_iova_round_up(Size);
    if (rounded == 0u)
        return STATUS_INVALID_PARAMETER;

    /*
     * Over-allocate by one DART page so the base can be aligned up.  Physical
     * and virtual move together inside a contiguous allocation, so aligning the
     * physical address also aligns the pointer we hand out.
     */
    allocationSize = (SIZE_T)(rounded + NTASI_ISP_DART_PAGE_SIZE);

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(NTASI_ISP_DART_PA_LIMIT - 1ULL);
    boundary.QuadPart = 0;

    /*
     * MmCached, not MmNonCached: the ISP is described with _CCA = 1, so its DMA
     * is coherent with the CPU caches and an uncached mapping would only make
     * every frame copy an order of magnitude slower.  If _CCA is ever changed
     * to 0 this must become MmNonCached and the frame path must gain explicit
     * flushes -- the two decisions are one decision.
     */
    allocation = MmAllocateContiguousMemorySpecifyCache(allocationSize, low, high,
                                                        boundary, MmCached);
    if (allocation == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    RtlZeroMemory(allocation, allocationSize);

    physical = MmGetPhysicalAddress(allocation);
    aligned = ((ULONGLONG)physical.QuadPart + NTASI_ISP_DART_PAGE_SIZE - 1u) &
              ~((ULONGLONG)NTASI_ISP_DART_PAGE_SIZE - 1u);
    delta = aligned - (ULONGLONG)physical.QuadPart;

    status = ntasi_isp_iova_alloc(&Device->Iova, rounded, &iova) ==
                     NTASI_ISP_IOVA_OK
                 ? STATUS_SUCCESS
                 : STATUS_INSUFFICIENT_RESOURCES;
    if (!NT_SUCCESS(status)) {
        MmFreeContiguousMemorySpecifyCache(allocation, allocationSize, MmCached);
        return status;
    }

    Surface->Allocation = allocation;
    Surface->AllocationSize = allocationSize;
    Surface->Virtual = (PVOID)((PUCHAR)allocation + delta);
    Surface->Physical.QuadPart = (LONGLONG)aligned;
    Surface->Iova = iova;
    Surface->Size = rounded;

    status = AppleIspDartMap(Device, iova, Surface->Physical, rounded);
    if (!NT_SUCCESS(status)) {
        (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
        MmFreeContiguousMemorySpecifyCache(allocation, allocationSize, MmCached);
        RtlZeroMemory(Surface, sizeof(*Surface));
        return status;
    }

    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

VOID AppleIspSurfaceDestroy(_Inout_ PNTASI_ISP_DEVICE Device,
                            _Inout_ PNTASI_ISP_SURFACE Surface)
{
    if (Surface->Mapped) {
        (VOID)AppleIspDartUnmap(Device, Surface->Iova, Surface->Size);
        (VOID)ntasi_isp_iova_free(&Device->Iova, Surface->Iova);
    }

    if (Surface->Allocation != NULL) {
        MmFreeContiguousMemorySpecifyCache(Surface->Allocation,
                                           Surface->AllocationSize, MmCached);
    }

    RtlZeroMemory(Surface, sizeof(*Surface));
}
