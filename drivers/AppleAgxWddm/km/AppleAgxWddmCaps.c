/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DxgkDdiQueryAdapterInfo.
 *
 * This file is where the driver tells dxgkrnl what kind of GPU it is, and it
 * is where CONTRACT.md SS4 stops being a document and becomes a number. Every
 * value below has a citation, either into the pinned WDK or into the AGX
 * hardware description.
 *
 * PROOF LEVEL: compiles against the pinned WDK; never executed.
 */

#include "AppleAgxWddm.h"

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_DRIVERCAPS
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryDriverCaps(PAGXW_ADAPTER Adapter,
                                    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_DRIVERCAPS *caps;

    if (Query->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    caps = (DXGK_DRIVERCAPS *)Query->pOutputData;
    RtlZeroMemory(caps, sizeof(*caps));

    /* AGX addresses system memory through the UAT; there is no bounce
     * requirement below any particular physical address. */
    caps->HighestAcceptableAddress.QuadPart = -1;

    /*
     * WDDM 2.0 is the capability level (../README.md SS3): it is the version at
     * which GPU virtual addressing became the model rather than the
     * patch-location model, and AGX *is* a GPU-VA device. Claiming less would
     * mean emulating the patch model on top of a real MMU and then undoing it.
     */
    caps->WDDMVersion = AGXW_REPORTED_WDDM_VERSION;

    /* --- memory management: the load-bearing block --- */
    caps->MemoryManagementCaps.VirtualAddressingSupported = 1;
    caps->MemoryManagementCaps.GpuMmuSupported = 1;
    caps->MemoryManagementCaps.IoMmuSupported = 0;
    /* Needed so AppleDisplay can composite our output (../README.md SS4). */
    caps->MemoryManagementCaps.CrossAdapterResource = 1;
    caps->MemoryManagementCaps.PagingNode = AGXW_NODE_3D;

    /*
     * Reserve the GPU VA that the AGX firmware owns inside the user window, so
     * VidMm never hands it out. CONTRACT.md SS4.2: this single 16 KiB page at
     * 0x20_0000_0000 sits in the MIDDLE of [vm_start, vm_end) and is
     * classified AgxkmdUatKernelGpuSharedRw by uat.c:667-703.
     *
     * NOTE: this is one contiguous range and the AGX carve-outs are not. The
     * range below covers the single interior page; the top guard pages are
     * excluded instead by the segment/VA limits. If a second interior carve-out
     * ever appears, this mechanism cannot express it and the design must change.
     */
    caps->InternalGpuVirtualAddressRangeStart = AGXW_VM_KERNEL_CARVEOUT_BASE;
    caps->InternalGpuVirtualAddressRangeEnd =
        AGXW_VM_KERNEL_CARVEOUT_BASE + AGXW_VM_KERNEL_CARVEOUT_SIZE - 1;

    /* --- engine topology: one node, 3D and compute (CONTRACT.md SS5.3) --- */
    caps->GpuEngineTopology.NbAsymetricProcessingNodes = AGXW_NODE_COUNT;

    /* --- render-only: no display, no cursor, no overlays --- */
    caps->MaxPointerWidth = 0;
    caps->MaxPointerHeight = 0;
    caps->PointerCaps.Value = 0;
    caps->MaxOverlays = 0;
    caps->MaxOverlayPlanes = 0;
    caps->SupportNonVGA = TRUE; /* there is no VGA on this platform, ever */
    caps->SupportSmoothRotation = FALSE;
    caps->SupportDirectFlip = FALSE;
    caps->SupportMultiPlaneOverlay = FALSE;

    /*
     * Not hybrid. Setting HybridIntegrated invites the OS hybrid DList/mux
     * machinery, which has ACPI _DSM expectations this platform cannot satisfy.
     * Composition with AppleDisplay uses the plain cross-adapter-resource path.
     */
    caps->HybridDiscrete = FALSE;
    caps->HybridIntegrated = FALSE;

    /* --- scheduling and TDR --- */
    /* Per-engine TDR is claimed only when ResetEngine actually resets an
     * engine. It does not yet (Stage 5), so claiming it would be a lie that
     * costs a whole-adapter reset the first time a job hangs. */
    caps->SupportPerEngineTDR = FALSE;
    caps->PreemptionCaps.GraphicsPreemptionGranularity =
        D3DKMDT_GRAPHICS_PREEMPTION_NONE;
    caps->PreemptionCaps.ComputePreemptionGranularity =
        D3DKMDT_COMPUTE_PREEMPTION_NONE;

    caps->SupportSurpriseRemoval = FALSE;
    caps->SupportRuntimePowerManagement = FALSE;

    /* Aperture commit limit: every allocation is system memory behind the UAT,
     * so the ceiling is the 39-bit UAT input address space, not a VRAM size. */
    caps->ApertureSegmentCommitLimit = (SIZE_T)Adapter->ApertureSegmentSize;

    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_GPUMMUCAPS -- the AGX UAT, described to VidMm
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryGpuMmuCaps(const DXGKARG_QUERYADAPTERINFO *Query)
{
    /* Reaching here at all is half the answer the caps probe exists to get:
     * dxgkrnl only asks for GPUMMUCAPS when it is considering the GpuMmu path. */
    DXGK_GPUMMUCAPS *mmu;

    if (Query->OutputDataSize < sizeof(DXGK_GPUMMUCAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    mmu = (DXGK_GPUMMUCAPS *)Query->pOutputData;
    RtlZeroMemory(mmu, sizeof(*mmu));

    /* MEASURED, Asahi pgtable.rs:39,47-63 and agx_uat.h:68 -- a 3-level
     * ARMv8-style walk over 16 KiB pages with a 39-bit input address size. */
    mmu->VirtualAddressBitCount = AGXW_VA_BITS;
    mmu->PageTableLevelCount = AGXW_PAGE_TABLE_LEVELS;

    /* We write PTEs with the CPU: the UAT lives in a firmware-shared carveout
     * that AppleAgxGpu already maps and journals writes into (uat.c). */
    mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;

    /* GPU R/W uses the combined UAT AP/UXN/PXN matrix. Those XN bits
     * do not establish shader execute permission, so do not claim GPU NX. */
    mmu->ReadOnlyMemorySupported = 1;
    mmu->NoExecuteMemorySupported = 0;
    mmu->CacheCoherentMemorySupported = 1;

    /* We own TLB invalidation: TLBI ASIDE1OS + DSB SY, per ASID. The existing
     * driver's build gate disassembles uat.obj and fails if those two
     * instructions are absent, which is the level of seriousness this warrants. */
    mmu->ExplicitPageTableInvalidation = 1;

    /* Not in v0.1. Large pages and dual PTEs are optimisations, and claiming an
     * optimisation we have not implemented corrupts mappings rather than
     * merely being slow. */
    mmu->LargePageSupported = 0;
    mmu->DualPteSupported = 0;
    mmu->ZeroInPteSupported = 0;
    mmu->PageTableUpdateRequireAddressSpaceIdle = 1;

    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_PAGETABLELEVELDESC
 *
 * Level 0 has 13 logical index bits at 4 KiB granularity. Four entries
 * coalesce into one 16 KiB UAT descriptor: 12 + 13 + 11 + 3 == 39.
 * Microsoft documents this exact larger-hardware-page arrangement in
 * DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE. Root storage is CPU-page sized.
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryPageTableLevelDesc(PAGXW_ADAPTER Adapter,
                                            const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYPAGETABLELEVELDESCIN *in;
    DXGK_PAGE_TABLE_LEVEL_DESC *desc;

    if (Query->InputDataSize < sizeof(DXGK_QUERYPAGETABLELEVELDESCIN) ||
        Query->OutputDataSize < sizeof(DXGK_PAGE_TABLE_LEVEL_DESC)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    in = (const DXGK_QUERYPAGETABLELEVELDESCIN *)Query->pInputData;
    desc = (DXGK_PAGE_TABLE_LEVEL_DESC *)Query->pOutputData;
    RtlZeroMemory(desc, sizeof(*desc));

    /* Record WHICH levels dxgkrnl asks about before validating: a request for
     * a level we do not report is itself the interesting datum. */
    agxw_probe_note_pagetable_level(&Adapter->Probe, in->LevelIndex);

    if (in->LevelIndex >= AGXW_PAGE_TABLE_LEVELS) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (in->LevelIndex) {
    case 0: /* 8192 logical 4 KiB entries -> 2048 hardware 16 KiB entries */
        desc->PageTableIndexBitCount = AGXW_PT_INDEX_BITS + 2;
        desc->PageTableSizeInBytes = (UINT)AGXW_PAGE_SIZE;
        desc->PageTableAlignmentInBytes = (UINT)AGXW_PAGE_SIZE;
        break;
    case 1: /* mid: 2048 entries x 8 bytes */
        desc->PageTableIndexBitCount = AGXW_PT_INDEX_BITS;
        desc->PageTableSizeInBytes = (UINT)AGXW_PAGE_SIZE;
        desc->PageTableAlignmentInBytes = (UINT)AGXW_PAGE_SIZE;
        break;
    case 2: /* root: only 3 index bits are decoded, so 8 entries x 8 bytes */
        desc->PageTableIndexBitCount = AGXW_PT_ROOT_INDEX_BITS;
        desc->PageTableSizeInBytes =
            PAGE_SIZE;
        desc->PageTableAlignmentInBytes = (UINT)AGXW_PAGE_SIZE;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    /* Page tables live in the same aperture segment as everything else. */
    desc->PageTableSegmentId = AGXW_SEGMENT_APERTURE;
    desc->PagingProcessPageTableSegmentId = AGXW_SEGMENT_APERTURE;
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_QUERYSEGMENT3
 *
 * One segment, and it is CPU-visible. That single bit is what lets the D3D
 * UMD's pfnResourceMap return a direct pointer instead of staging a copy
 * (CONTRACT.md SS12.3).
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQuerySegment3(PAGXW_ADAPTER Adapter,
                                  const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_QUERYSEGMENTOUT3 *out;
    DXGK_SEGMENTDESCRIPTOR3 *seg;

    if (Query->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT3)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    out = (DXGK_QUERYSEGMENTOUT3 *)Query->pOutputData;

    /* First call: dxgkrnl asks only for the count, with a NULL descriptor
     * buffer. Second call: it provides the buffer. */
    if (out->pSegmentDescriptor == NULL) {
        out->NbSegment = AGXW_SEGMENT_COUNT;
        return STATUS_SUCCESS;
    }
    if (out->NbSegment < AGXW_SEGMENT_COUNT) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    seg = &out->pSegmentDescriptor[AGXW_SEGMENT_APERTURE - 1];
    RtlZeroMemory(seg, sizeof(*seg));

    /*
     * There is no VRAM on this part. Everything is system memory reached
     * through the UAT, and the same physical pages are visible to both the CPU
     * and the GPU -- which is exactly what AppleAgxGpu's GEM_MMAP already does
     * (ioctl_gem.c:522-609).
     */
    seg->Flags.Aperture = 1;
    seg->Flags.CpuVisible = 1;
    seg->Size = Adapter->ApertureSegmentSize;
    seg->CommitLimit = Adapter->ApertureSegmentSize;
    seg->NbOfBanks = 0;
    seg->pBankRangeTable = NULL;

    out->NbSegment = AGXW_SEGMENT_COUNT;

    /*
     * PAGING BUFFER SEGMENT -- 0 means system memory, and 0 is correct here.
     *
     * This read AGXW_SEGMENT_APERTURE until the UTM/virtio-gpu prior art
     * flagged the paging-pool segment choice as a trap that turns every TDR
     * into an 0x7E. Re-deriving it from our own design rather than copying
     * their value: we report PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL,
     * so the paging buffer is a CPU-written scratch buffer that the GPU never
     * executes and never needs mapped. Placing it in the aperture segment would
     * make every paging operation depend on an aperture mapping being live --
     * including the paging operations issued during reset, when it may not be.
     * That is a deadlock that only manifests under TDR, i.e. only once something
     * has already gone wrong.
     *
     * System memory has no such dependency, costs nothing (every allocation is
     * system memory behind the UAT anyway), and removes the reset-path coupling
     * entirely.
     */
    out->PagingBufferSegmentId = 0;
    out->PagingBufferSize = (UINT)AGXW_PAGE_SIZE;
    out->PagingBufferPrivateDataSize = 0;
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_UMDRIVERPRIVATE -- the identity blob (CONTRACT.md SS2.4)
 *
 * This is how userspace recognises an AppleAgxWddm adapter. It is deliberately
 * answerable before any device or context exists, and deliberately truthful
 * even when firmware boot has failed -- an adapter that cannot say what it is
 * cannot be diagnosed.
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryUmdPrivate(PAGXW_ADAPTER Adapter,
                                    const DXGKARG_QUERYADAPTERINFO *Query)
{
    if (Query->OutputDataSize < sizeof(struct agxw_adapter_identity)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Query->pOutputData, &Adapter->Identity,
                  sizeof(struct agxw_adapter_identity));
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------- */

NTSTATUS AgxwQueryAdapterInfo(PAGXW_ADAPTER Adapter,
                              const DXGKARG_QUERYADAPTERINFO *Query)
{
    NTSTATUS status;

    if (Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (Query->Type) {
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_UMDRIVERPRIVATE);
        status = AgxwQueryUmdPrivate(Adapter, Query);
        break;
    case DXGKQAITYPE_DRIVERCAPS:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_DRIVERCAPS);
        status = AgxwQueryDriverCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_QUERYSEGMENT3:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_QUERYSEGMENT3);
        status = AgxwQuerySegment3(Adapter, Query);
        break;
    case DXGKQAITYPE_GPUMMUCAPS:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_GPUMMUCAPS);
        status = AgxwQueryGpuMmuCaps(Query);
        break;
    case DXGKQAITYPE_PAGETABLELEVELDESC:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_PAGETABLELEVELDESC);
        status = AgxwQueryPageTableLevelDesc(Adapter, Query);
        break;
    default:
        /* Refuse rather than zero-fill: a zero-filled cap block reads as a
         * definite "no" for capabilities we have not considered. */
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_OTHER);
        Adapter->Probe.unsupported_queries++;
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    if (status == STATUS_BUFFER_TOO_SMALL) {
        /* dxgkrnl offered a smaller struct than our pinned WDK declares: the
         * running OS and our headers disagree, which is worth knowing exactly
         * once rather than inferring from a start failure. */
        Adapter->Probe.undersized_output_buffers++;
    }

    /* Persist after every query so a record survives even if a later query
     * faults or the adapter never finishes starting -- which is precisely the
     * case where the record is most valuable. */
    AgxwWriteProbeResult(Adapter->PhysicalDeviceObject, &Adapter->Probe);
    return status;
}
