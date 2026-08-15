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

static uint32_t AgxwDiagRead32(_In_ volatile LONG *Value)
{
    return (uint32_t)InterlockedCompareExchange(Value, 0, 0);
}

_Static_assert(sizeof(DXGK_64_BIT_ONLY_CAPS) == sizeof(UINT32),
               "pinned WDK 64-bit-only caps ABI drift");
_Static_assert(sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION) == sizeof(UINT32),
               "pinned WDDM 2.0 display caps extension ABI drift");

/* GetPhysicalAdapterCapsSizeFromInterfaceVersion excludes the C structure's
 * trailing alignment padding.  On ARM64 the fields through Flags occupy 20
 * bytes although sizeof(DXGK_PHYSICALADAPTERCAPS) is 24.  The live 26200
 * WDDM-2.0 query supplies that exact 20-byte wire prefix. */
#define AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES                         \
    ((ULONG)(FIELD_OFFSET(DXGK_PHYSICALADAPTERCAPS, Flags) +            \
             sizeof(DXGK_PHYSICALADAPTERFLAGS)))
_Static_assert(AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES == 20u,
               "WDDM 2.0 physical-adapter caps wire ABI drift");

/* Performance QAI values 24-27 were added after the WDDM 2.0 interface this
 * driver deliberately compiles against, so the pinned WDK hides their kernel
 * output types behind a newer DXGKDDI_INTERFACE_VERSION. Windows 26200 still
 * sends the interval queries to a WDDM 2.0 render adapter during admission.
 * Keep the stable wire prefixes local instead of raising the callback-table
 * version merely to name later telemetry structures. */
struct agxw_node_perfdata_wire {
    ULONGLONG Frequency;
    ULONGLONG MaxFrequency;
    ULONGLONG MaxFrequencyOC;
    ULONG Voltage;
    ULONG VoltageMax;
    ULONG VoltageMaxOC;
};

struct agxw_adapter_perfdata_wire {
    ULONGLONG MemoryFrequency;
    ULONGLONG MaxMemoryFrequency;
    ULONGLONG MaxMemoryFrequencyOC;
    ULONGLONG MemoryBandwidth;
    ULONGLONG PCIEBandwidth;
    ULONG FanRPM;
    ULONG Power;
    ULONG Temperature;
    UCHAR PowerStateOverride;
};

struct agxw_adapter_perfdata_caps_wire {
    ULONGLONG MaxMemoryBandwidth;
    ULONGLONG MaxPCIEBandwidth;
    ULONG MaxFanRPM;
    ULONG TemperatureMax;
    ULONG TemperatureWarning;
};

#define AGXW_QAI_NODEPERFDATA UINT32_C(24)
#define AGXW_QAI_ADAPTERPERFDATA UINT32_C(25)
#define AGXW_QAI_ADAPTERPERFDATA_CAPS UINT32_C(26)
#define AGXW_QAI_GPUVERSION UINT32_C(27)
#define AGXW_GPU_VERSION_NAME_LENGTH 32u
struct agxw_gpu_version_wire {
    WCHAR BiosVersion[AGXW_GPU_VERSION_NAME_LENGTH];
    WCHAR GpuArchitecture[AGXW_GPU_VERSION_NAME_LENGTH];
};

_Static_assert(sizeof(struct agxw_node_perfdata_wire) == 40u,
               "node performance wire ABI drift");
_Static_assert(sizeof(struct agxw_adapter_perfdata_wire) == 56u,
               "adapter performance wire ABI drift");
_Static_assert(sizeof(struct agxw_adapter_perfdata_caps_wire) == 32u,
               "adapter performance caps wire ABI drift");
_Static_assert(sizeof(struct agxw_gpu_version_wire) == 128u,
               "GPU version wire ABI drift");

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_DRIVERCAPS
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryDriverCaps(PAGXW_ADAPTER Adapter,
                                    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_DRIVERCAPS *caps;

    if (Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    caps = (DXGK_DRIVERCAPS *)Query->pOutputData;
    /* The running OS can append fields beyond the WDDM 2.0 prefix this driver
     * compiled.  Clear the complete caller-owned output, as the working UTM
     * miniport does, so unknown/reserved tail bits cannot fail AddAdapter
     * validation. */
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* AGX addresses system memory through the UAT; there is no bounce
     * requirement below any particular physical address. */
    caps->HighestAcceptableAddress.QuadPart = -1;

    /*
     * Live 0.1.18/0.1.19 A/B evidence on the target OS settles the otherwise
     * contradictory documentation: this WDDM 2.0 callback table must report
     * DXGKDDI_WDDMv2 here.  Zero stopped admission immediately after
     * DRIVERCAPS; 0x2000 advanced through physical-adapter and 64-bit caps.
     */
    caps->WDDMVersion = DXGKDDI_WDDMv2;

    /* --- memory management: the load-bearing block --- */
    caps->MemoryManagementCaps.VirtualAddressingSupported = 1;
    caps->MemoryManagementCaps.GpuMmuSupported = 1;
    caps->MemoryManagementCaps.IoMmuSupported = 0;
    /* The standard shared primary is mapped through our aperture without an
     * alternate CPU VA.  WDDM recommends a section-backed primary for exactly
     * this shape; the display handoff resolves the actual scanout pages from
     * the allocation-owned aperture ledger rather than conflating VidMm's
     * section backing segment with the hardware aperture segment. */
    caps->MemoryManagementCaps.SectionBackedPrimary = 1;
    /* Shared resources are used by Vulkan/DXGI interop even though display
     * and render now live on this same physical adapter. */
    caps->MemoryManagementCaps.CrossAdapterResource = 1;
    caps->MemoryManagementCaps.PagingNode = AGXW_NODE_3D;

    /* This WDDM 2.0 GPUVA driver does not use dxgkrnl's single internal-VA
     * reservation.  Kernel/shared UAT carve-outs are enforced by the driver's
     * own VA validator and root-table construction; reporting that private
     * reservation here caused VidMm to validate it as an OS-owned range. */
    caps->InternalGpuVirtualAddressRangeStart = 0u;
    caps->InternalGpuVirtualAddressRangeEnd = 0u;

    /* --- engine topology: one node, 3D and compute (CONTRACT.md SS5.3) --- */
    caps->GpuEngineTopology.NbAsymetricProcessingNodes = AGXW_NODE_COUNT;

    /* --- one integrated panel, software cursor, no overlays --- */
    caps->MaxPointerWidth = 0;
    caps->MaxPointerHeight = 0;
    caps->PointerCaps.Value = 0;
    caps->MaxOverlays = 0;
    caps->MaxOverlayPlanes = 0;
    caps->SupportNonVGA = TRUE; /* there is no VGA on this platform, ever */
    caps->SupportSmoothRotation = FALSE;
    caps->SupportDirectFlip = FALSE;
    caps->SupportMultiPlaneOverlay = FALSE;

    /* DXGK_PRESENTATIONCAPS dimensions are 2^(shift + 11).  Leaving this
     * structure zero advertised a 2048x2048 ceiling, smaller than the native
     * 3024x1964 panel, and let DWM size its primary around that false limit.
     * Four-byte pitch alignment is the documented minimum.  The internal GDI
     * Present path implements CDD's bounded shadow-to-primary BLT/ColorFill
     * contract.  It deliberately rejects source==destination operations, so
     * publish that limitation with the CDD/DWM interop capability. */
    caps->PresentationCaps.AlignmentShift = 2;
    caps->PresentationCaps.MaxTextureWidthShift = 1;
    caps->PresentationCaps.MaxTextureHeightShift = 0;
    caps->PresentationCaps.NoScreenToScreenBlt = 1;
    caps->PresentationCaps.DriverSupportsCddDwmInterop = 1;
    /* AGX user UAT leaves use Asahi's non-snooping AttrIndex-2 memory class.
     * The CPU and GPU share physical pages, but not a coherent cache domain.
     * Advertising coherent aperture memory lets VidMm legitimately omit the
     * cache ownership transition requested by D3DKMTInvalidateCache. */
    caps->PresentationCaps.NoCacheCoherentApertureMemory = 1;

    /*
     * dxgkrnl 26200 requires bit 1 of FlipCaps for every WDDM >= 2.0
     * render core unless the adapter is MCDM.  This is the MMIO-vsync
     * scheduling contract used by Microsoft's render-only sample and the
     * working UTM/Neptune miniport; it does not claim a scanout source,
     * DirectFlip, or a VidPN topology.
     */
    caps->FlipCaps.FlipOnVSyncMmIo = TRUE;
    /* One retained pending surface is latched at the next synthesized VSync.
     * A zero queue depth contradicts FlipOnVSyncMmIo and tells DWM that no
     * composition flip can be pending at all. */
    caps->MaxQueuedFlipOnVSync = 1;
    /* With one source/child dxgkrnl creates a display core and applies the
     * full-WDDM >=1.3 validator.  Independent flip is mandatory there (and
     * is set by Microsoft's full render sample); the former render-only FDO
     * skipped that branch because it had no display core. */
    caps->FlipCaps.FlipIndependent = TRUE;

    /* One NTAS0024 FDO owns AGX render/compute and the DCP panel. It is not a
     * hybrid pair and must not trigger dList selection or cross-adapter DWM. */
    caps->HybridDiscrete = FALSE;
    caps->HybridIntegrated = FALSE;

    /* --- scheduling and TDR --- */
    /* This driver creates and consumes real context handles and implements the
     * Windows 8+ preemption request path.  Leaving these bits clear tells
     * dxgkrnl to substitute device handles for context handles and selects the
     * legacy scheduling policy, contradicting the registered DDI table. */
    caps->SchedulingCaps.MultiEngineAware = 1;
    caps->SchedulingCaps.PreemptionAware = 1;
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

    /* Every allocation is system memory behind the UAT.  This is the bounded
     * software-aperture commit budget, not a claim of dedicated VRAM. */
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
    /* A WDDM 64 KiB leaf covers the same 32 MiB VA span as the 4 KiB leaf
     * with one sixteenth as many logical entries. Both are materialized into
     * the same 16 KiB AGX hardware table: every 64 KiB entry expands to four
     * native 16 KiB UAT PTEs. */
    mmu->LeafPageTableSizeFor64KPagesInBytes = (UINT)AGXW_PAGE_SIZE;

    /* We write PTEs with the CPU: the UAT lives in a firmware-shared carveout
     * that AppleAgxGpu already maps and journals writes into (uat.c). */
    mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;

    /* UAT AP bits give read-only; UXN/PXN give no-execute. */
    mmu->ReadOnlyMemorySupported = 1;
    mmu->NoExecuteMemorySupported = 1;
    /* User mappings are always encoded with the non-snooping AttrIndex-2
     * class.  UMDs must publish CPU writes and acquire GPU writes explicitly
     * through D3DKMTInvalidateCache. */
    mmu->CacheCoherentMemorySupported = 0;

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
    mmu->PageTableUpdateRequireAddressSpaceIdle = 0;

    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_PAGETABLELEVELDESC
 *
 * Level 0 is expressed in VidMm's fixed 4 KiB PTE units. Its logical 13 index
 * bits therefore include the two subpage bits that the hardware's 16 KiB leaf
 * folds together: 13 + 11 + 3 + 12 == the 39-bit input address size. The
 * separate DXGK_PTE input carries those logical entries; PageTableSizeInBytes
 * is the hardware allocation, so the UAT leaf remains 2048 entries / 16 KiB.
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
    case 0: /* leaf: 8192 logical 4 KiB PTEs -> 2048 UAT entries */
        desc->PageTableIndexBitCount =
            AGXW_PT_INDEX_BITS + (AGXW_PAGE_BITS - 12u);
        desc->PageTableSizeInBytes = (UINT)AGXW_PAGE_SIZE;
        desc->PageTableAlignmentInBytes = (UINT)AGXW_PAGE_SIZE;
        break;
    case 1: /* mid: 2048 entries x 8 bytes */
        desc->PageTableIndexBitCount = AGXW_PT_INDEX_BITS;
        desc->PageTableSizeInBytes = (UINT)AGXW_PAGE_SIZE;
        desc->PageTableAlignmentInBytes = (UINT)AGXW_PAGE_SIZE;
        break;
    case 2: /* eight decoded entries, padded to one physical UAT page */
        desc->PageTableIndexBitCount = AGXW_PT_ROOT_INDEX_BITS;
        desc->PageTableSizeInBytes = (UINT)AGXW_PAGE_SIZE;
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
 * DXGKQAITYPE_QUERYSEGMENT4
 *
 * One segment, and it is CPU-visible. That single bit is what lets the D3D
 * UMD's pfnResourceMap return a direct pointer instead of staging a copy
 * (CONTRACT.md SS12.3).
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQuerySegment4(PAGXW_ADAPTER Adapter,
                                  const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYSEGMENTIN4 *in;
    DXGK_QUERYSEGMENTOUT4 *out;
    DXGK_SEGMENTDESCRIPTOR4 *seg;
    BYTE *suppliedDescriptors;
    UINT suppliedCount;
    SIZE_T suppliedStride;

    if (Query->pInputData == NULL ||
        Query->InputDataSize < sizeof(DXGK_QUERYSEGMENTIN4)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT4)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    in = (const DXGK_QUERYSEGMENTIN4 *)Query->pInputData;
    if (in->PhysicalAdapterIndex != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    out = (DXGK_QUERYSEGMENTOUT4 *)Query->pOutputData;

    /* The count query is identified by NbSegment==0.  The WDDM contract says
     * every other output member is undefined on that call, so do not even read
     * them before returning the count. */
    if (out->NbSegment == 0u) {
        out->NbSegment = AGXW_SEGMENT_COUNT;
        return STATUS_SUCCESS;
    }

    suppliedCount = out->NbSegment;
    suppliedStride = out->SegmentDescriptorStride;
    suppliedDescriptors = out->pSegmentDescriptor;

    out->NbSegment = AGXW_SEGMENT_COUNT;
    out->PagingBufferSegmentId = 0u;
    out->PagingBufferSize = (UINT)AGXW_PAGE_SIZE;
    out->PagingBufferPrivateDataSize = 0u;
    out->SegmentDescriptorStride = suppliedStride;

    if (suppliedCount < AGXW_SEGMENT_COUNT) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (suppliedDescriptors == NULL ||
        suppliedStride < sizeof(DXGK_SEGMENTDESCRIPTOR4)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    seg = (DXGK_SEGMENTDESCRIPTOR4 *)(
        suppliedDescriptors +
        ((AGXW_SEGMENT_APERTURE - 1u) * suppliedStride));
    RtlZeroMemory(seg, sizeof(*seg));

    /*
     * There is no VRAM on this part. Everything is system memory reached
     * through the UAT, and the same physical pages are visible to both the CPU
     * and the GPU -- which is exactly what AppleAgxGpu's GEM_MMAP already does
     * (ioctl_gem.c:522-609).
     */
    seg->Flags.Aperture = 1;
    /* Same physical UMA pages does not imply I/O cache coherency. */
    seg->Flags.CacheCoherent = 0;
    /* VidMm may select its 64 KiB leaf format only when both allocation
     * alignment/size and the resident segment advertise this capability. */
    seg->Flags.Use64KBPages = 1;
    seg->Size = Adapter->ApertureSegmentSize;
    seg->CommitLimit = Adapter->ApertureSegmentSize;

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
    if (Query->OutputDataSize ==
        sizeof(struct agxw_paging_diagnostics)) {
        struct agxw_paging_diagnostics *diagnosticsOutput =
            (struct agxw_paging_diagnostics *)Query->pOutputData;

        /* The diagnostics ABI is intentionally large and append-only.  It is
         * already the caller's validated output buffer, and every operation
         * below is a non-fallible scalar snapshot.  Populate that buffer in
         * place so QueryAdapterInfo cannot consume most of the ARM64 kernel
         * stack merely to copy an identical temporary aggregate. */
#define diagnostics (*diagnosticsOutput)

        RtlZeroMemory(diagnosticsOutput, sizeof(*diagnosticsOutput));
        diagnostics.magic = AGXW_PAGING_DIAGNOSTICS_MAGIC;
        diagnostics.version = AGXW_PAGING_DIAGNOSTICS_VERSION;
        diagnostics.struct_size = sizeof(diagnostics);
        diagnostics.failure_count = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingFailureCount, 0, 0);
        diagnostics.failure_status = InterlockedCompareExchange(
            &Adapter->PagingFailureStatus, 0, 0);
        diagnostics.failure_operation = InterlockedCompareExchange(
            &Adapter->PagingFailureOperation, 0, 0);
        diagnostics.poisoned = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingPoisoned, 0, 0);
        diagnostics.aperture_mapping_count = Adapter->ApertureMappingCount;
        diagnostics.page_table_shadow_count = Adapter->PageTableShadowCount;
        diagnostics.user_uat_live_count = Adapter->UserUat.live_count;
        diagnostics.last_completed_fence =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LastCompletedFence, 0, 0);
        diagnostics.legacy_notification_count =
            Adapter->LegacySchedulerCount;
        diagnostics.scheduler_timer_armed =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SchedulerCompletionTimerArmed, 0, 0);
        diagnostics.completion_poisoned =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionPoisoned, 0, 0);
        diagnostics.accepted_submission_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AcceptedSubmissionCount, 0, 0);
        diagnostics.publication_in_flight =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmissionPublicationInFlight, 0, 0);
        diagnostics.allocation_count = Adapter->AllocationCount;
        diagnostics.allocation_shadow_bound_pages =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowBoundPages, 0, 0);
        diagnostics.allocation_shadow_dirty_pages =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowDirtyPages, 0, 0);
        diagnostics.allocation_shadow_sync_failures =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationShadowSyncFailures, 0, 0);
        diagnostics.allocation_shadow_copy_in_bytes =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AllocationShadowCopyInBytes, 0, 0);
        diagnostics.allocation_shadow_copy_out_bytes =
            (uint64_t)InterlockedCompareExchange64(
                &Adapter->AllocationShadowCopyOutBytes, 0, 0);
        diagnostics.hardware_completion_poll_armed =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollTimerArmed, 0, 0);
        diagnostics.hardware_completion_poll_arm_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollArmCount, 0, 0);
        diagnostics.hardware_completion_poll_fire_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollFireCount, 0, 0);
        diagnostics.hardware_completion_poll_drain_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->HardwareCompletionPollDrainCount, 0, 0);
        diagnostics.failure_detail = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingFailureDetail, 0, 0);
        diagnostics.update_flags = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdateFlags, 0, 0);
        diagnostics.page_table_level =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateLevel, 0, 0);
        diagnostics.start_index = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdateStartIndex, 0, 0);
        diagnostics.entry_count = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdateEntryCount, 0, 0);
        diagnostics.allocation_present =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationPresent, 0, 0);
        diagnostics.update_mode = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdateMode, 0, 0);
        diagnostics.pte_page_table_page_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdatePtePageSize, 0, 0);
        diagnostics.pte_valid = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdatePteValid, 0, 0);
        diagnostics.pte_segment = (uint32_t)InterlockedCompareExchange(
            &Adapter->PagingUpdatePteSegment, 0, 0);
        diagnostics.first_pte_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstVaLow, 0, 0);
        diagnostics.first_pte_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstVaHigh, 0, 0);
        diagnostics.allocation_offset_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationOffsetLow, 0, 0);
        diagnostics.allocation_offset_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationOffsetHigh, 0, 0);
        diagnostics.pte_page_address_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdatePteAddressLow, 0, 0);
        diagnostics.pte_page_address_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdatePteAddressHigh, 0, 0);
        diagnostics.update_driver_protection_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateDriverProtectionLow, 0, 0);
        diagnostics.update_driver_protection_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateDriverProtectionHigh, 0, 0);
        diagnostics.update_effective_driver_protection_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateEffectiveDriverProtectionLow, 0, 0);
        diagnostics.update_effective_driver_protection_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateEffectiveDriverProtectionHigh, 0, 0);
        diagnostics.update_protection_canonicalization_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateProtectionCanonicalizationCount,
                0, 0);
        diagnostics.update_protection_canonicalization_reason =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateProtectionCanonicalizationReason,
                0, 0);
        diagnostics.update_first_pte_flags_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteFlagsLow, 0, 0);
        diagnostics.update_first_pte_flags_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteFlagsHigh, 0, 0);
        diagnostics.update_first_pte_no_execute =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteNoExecute, 0, 0);
        diagnostics.update_first_pte_read_only =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteReadOnly, 0, 0);
        diagnostics.update_first_pte_zero =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteZero, 0, 0);
        diagnostics.update_first_pte_large_page =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateFirstPteLargePage, 0, 0);
        diagnostics.update_allocation_size_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationSizeLow, 0, 0);
        diagnostics.update_allocation_size_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->PagingUpdateAllocationSizeHigh, 0, 0);
        diagnostics.allocation_fallback_capacity =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationFallbackCapacity, 0, 0);
        diagnostics.allocation_fallback_in_use =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationFallbackInUse, 0, 0);
        diagnostics.allocation_fallback_high_water =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationFallbackHighWater, 0, 0);
        diagnostics.allocation_fallback_exhaustions =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->AllocationFallbackExhaustions, 0, 0);
        diagnostics.allocation_shadow_lookup_count =
            Adapter->AllocationShadowLookupCount;
        diagnostics.allocation_shadow_lookup_generation_low =
            (uint32_t)Adapter->AllocationShadowLookupGeneration;
        diagnostics.allocation_shadow_lookup_generation_high =
            (uint32_t)(Adapter->AllocationShadowLookupGeneration >> 32);
        diagnostics.display_scanout_mode =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutMode, 0, 0);
        diagnostics.display_scanout_caps_version =
            Adapter->DisplayScanoutCaps.version;
        diagnostics.display_completion_source =
            Adapter->DisplayScanoutCaps.completion_source;
        diagnostics.display_retirement_model =
            Adapter->DisplayScanoutCaps.retirement_model;
        diagnostics.display_map_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutMapCount, 0, 0);
        diagnostics.display_present_attempt_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutPresentAttemptCount, 0, 0);
        diagnostics.display_present_submitted_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutPresentSubmittedCount, 0, 0);
        diagnostics.display_present_uncertain_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutPresentUncertainCount, 0, 0);
        diagnostics.display_completion_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutCompletionCount, 0, 0);
        diagnostics.display_completion_completed_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutCompletionCompletedCount, 0, 0);
        diagnostics.display_completion_abandoned_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutCompletionAbandonedCount, 0, 0);
        diagnostics.display_retirement_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayScanoutRetirementCount, 0, 0);
        diagnostics.display_refresh_hz =
            Adapter->Display.ActiveRefreshHz;
        diagnostics.display_refresh_millihz =
            Adapter->Display.ActiveRefreshMilliHz;
        diagnostics.display_dcp_timing_fps_16_16 =
            Adapter->Display.ActiveDcpTimingFps16_16;
        diagnostics.display_vsync_period_100ns =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayVsyncPeriod100ns, 0, 0);
        diagnostics.display_vsync_enabled =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DisplayVsyncEnabled, 0, 0);
        {
            uint64_t callbackCount = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayVsyncCallbackCount, 0, 0);
            uint64_t notifyCount = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayVsyncNotifyCount, 0, 0);

            diagnostics.display_vsync_callback_count_low =
                (uint32_t)callbackCount;
            diagnostics.display_vsync_callback_count_high =
                (uint32_t)(callbackCount >> 32);
            diagnostics.display_vsync_notify_count_low =
                (uint32_t)notifyCount;
            diagnostics.display_vsync_notify_count_high =
                (uint32_t)(notifyCount >> 32);
        }
        diagnostics.display_resume_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->Display.RefreshResumeSuccessCount, 0, 0);
        diagnostics.display_resume_rate_mismatch_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->Display.RefreshResumeRateMismatchCount, 0, 0);
        diagnostics.display_resume_last_status =
            InterlockedCompareExchange(
                &Adapter->Display.RefreshResumeLastStatus, 0, 0);
        diagnostics.display_resume_selected_fps_16_16 =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->Display.RefreshResumeSelectedFps16_16, 0, 0);
        diagnostics.display_fixed_120_enabled =
            Adapter->Display.ActiveFixed120Enabled ? 1u : 0u;
        diagnostics.display_dcp_client_mode =
            (uint32_t)Adapter->Display.DcpPlatform.Rtkit.DcpClientMode;
        diagnostics.display_iomfb_client_open =
            Adapter->Display.DcpPlatform.Rtkit.IomfbClientOpen ? 1u : 0u;
        diagnostics.queue_create_failure_step =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueCreateFailureStep, 0, 0);
        diagnostics.queue_create_failure_status =
            InterlockedCompareExchange(
                &Adapter->QueueCreateFailureStatus, 0, 0);
        diagnostics.root_publish_failure_reason =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishFailureReason, 0, 0);
        diagnostics.root_publish_device_references =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishDeviceReferences, 0, 0);
        diagnostics.root_publish_matching_vm_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishMatchingVmCount, 0, 0);
        diagnostics.root_publish_old_root_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishOldRootLow, 0, 0);
        diagnostics.root_publish_old_root_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishOldRootHigh, 0, 0);
        diagnostics.root_publish_new_root_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishNewRootLow, 0, 0);
        diagnostics.root_publish_new_root_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->RootPublishNewRootHigh, 0, 0);
        diagnostics.submit_generation =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagGeneration, 0, 0);
        diagnostics.submit_phase = (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitDiagPhase, 0, 0);
        diagnostics.submit_vm_id = (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitDiagVmId, 0, 0);
        diagnostics.submit_queue_id = (uint32_t)InterlockedCompareExchange(
            &Adapter->SubmitDiagQueueId, 0, 0);
        diagnostics.submit_hardware_command_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagHardwareCommandCount, 0, 0);
        diagnostics.submit_notification_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagNotificationCount, 0, 0);
        diagnostics.submit_pipe_mask =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagPipeMask, 0, 0);
        for (uint32_t index = 0u; index < 3u; index++) {
            diagnostics.submit_command_count[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagCommandCount[index], 0, 0);
            diagnostics.submit_event_count[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagEventCount[index], 0, 0);
        }
        diagnostics.submit_cdm_base_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmBaseLow, 0, 0);
        diagnostics.submit_cdm_base_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmBaseHigh, 0, 0);
        diagnostics.submit_cdm_end_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmEndLow, 0, 0);
        diagnostics.submit_cdm_end_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmEndHigh, 0, 0);
        diagnostics.submit_cdm_walk_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagCdmWalkStatus, 0, 0);
        diagnostics.submit_cdm_physical_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmPhysicalLow, 0, 0);
        diagnostics.submit_cdm_physical_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagCdmPhysicalHigh, 0, 0);
        for (uint32_t index = 0u; index < 4u; index++)
            diagnostics.submit_cdm_word[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagCdmWord[index], 0, 0);
        diagnostics.submit_usc_base_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagUscBaseLow, 0, 0);
        diagnostics.submit_usc_base_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagUscBaseHigh, 0, 0);
        diagnostics.submit_usc_walk_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagUscWalkStatus, 0, 0);
        diagnostics.submit_usc_physical_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagUscPhysicalLow, 0, 0);
        diagnostics.submit_usc_physical_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagUscPhysicalHigh, 0, 0);
        diagnostics.submit_work_dva_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagWorkDvaLow, 0, 0);
        diagnostics.submit_work_dva_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagWorkDvaHigh, 0, 0);
        diagnostics.submit_compute_ring_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagComputeRingCount, 0, 0);
        diagnostics.submit_target_stamp =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagTargetStamp, 0, 0);
        diagnostics.submit_ddi_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiEntryCount, 0, 0);
        diagnostics.submit_ddi_stage =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiStage, 0, 0);
        diagnostics.submit_ddi_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagDdiStatus, 0, 0);
        diagnostics.submit_ddi_flags =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiFlags, 0, 0);
        diagnostics.submit_ddi_node =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiNode, 0, 0);
        diagnostics.submit_ddi_engine =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiEngine, 0, 0);
        diagnostics.submit_ddi_dma_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiDmaSize, 0, 0);
        diagnostics.submit_ddi_umd_private_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiUmdPrivateSize, 0, 0);
        diagnostics.submit_ddi_private_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiPrivateSize, 0, 0);
        diagnostics.submit_ddi_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiVaLow, 0, 0);
        diagnostics.submit_ddi_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiVaHigh, 0, 0);
        diagnostics.submit_ddi_context_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiContextLow, 0, 0);
        diagnostics.submit_ddi_context_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDdiContextHigh, 0, 0);
        diagnostics.legacy_submit_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagEntryCount, 0, 0);
        diagnostics.legacy_submit_flags =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagFlags, 0, 0);
        diagnostics.legacy_submit_node =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagNode, 0, 0);
        diagnostics.legacy_submit_engine =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagEngine, 0, 0);
        diagnostics.legacy_submit_segment =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagSegment, 0, 0);
        diagnostics.legacy_submit_dma_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagDmaSize, 0, 0);
        diagnostics.legacy_submit_start =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagStart, 0, 0);
        diagnostics.legacy_submit_end =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagEnd, 0, 0);
        diagnostics.legacy_submit_private_size =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPrivateSize, 0, 0);
        diagnostics.legacy_submit_private_start =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPrivateStart, 0, 0);
        diagnostics.legacy_submit_private_end =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPrivateEnd, 0, 0);
        diagnostics.legacy_submit_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagVaLow, 0, 0);
        diagnostics.legacy_submit_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagVaHigh, 0, 0);
        diagnostics.legacy_submit_physical_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPhysicalLow, 0, 0);
        diagnostics.legacy_submit_physical_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagPhysicalHigh, 0, 0);
        diagnostics.legacy_submit_context_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagContextLow, 0, 0);
        diagnostics.legacy_submit_context_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagContextHigh, 0, 0);
        diagnostics.legacy_submit_fence =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->LegacySubmitDiagFence, 0, 0);
        diagnostics.submit_dma_vm_id =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaVmId, 0, 0);
        diagnostics.submit_dma_fetch_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagDmaFetchStatus, 0, 0);
        diagnostics.submit_dma_walk_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagDmaWalkStatus, 0, 0);
        diagnostics.submit_dma_path_status = InterlockedCompareExchange(
            &Adapter->SubmitDiagDmaPathStatus, 0, 0);
        diagnostics.submit_dma_failure_va_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaFailureVaLow, 0, 0);
        diagnostics.submit_dma_failure_va_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaFailureVaHigh, 0, 0);
        diagnostics.submit_dma_ttbr0_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaTtbr0Low, 0, 0);
        diagnostics.submit_dma_ttbr0_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaTtbr0High, 0, 0);
        diagnostics.submit_dma_ttbr1_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaTtbr1Low, 0, 0);
        diagnostics.submit_dma_ttbr1_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaTtbr1High, 0, 0);
        diagnostics.submit_dma_path_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitDiagDmaPathCount, 0, 0);
        for (uint32_t index = 0u; index < 3u; index++) {
            diagnostics.submit_dma_path_pa_low[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagDmaPathPaLow[index], 0, 0);
            diagnostics.submit_dma_path_pa_high[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagDmaPathPaHigh[index], 0, 0);
            diagnostics.submit_dma_path_value_low[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagDmaPathValueLow[index], 0, 0);
            diagnostics.submit_dma_path_value_high[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitDiagDmaPathValueHigh[index], 0, 0);
        }
        diagnostics.submit_transport_attempts =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitTransportAttempts, 0, 0);
        diagnostics.submit_transport_status = InterlockedCompareExchange(
            &Adapter->SubmitTransportStatus, 0, 0);
        diagnostics.submit_transport_committed =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitTransportCommitted, 0, 0);
        diagnostics.submit_transport_irreversible =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitTransportIrreversible, 0, 0);
        diagnostics.submit_terminal_faulted =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitTerminalFaulted, 0, 0);
        diagnostics.submit_publish_status = InterlockedCompareExchange(
            &Adapter->SubmitPublishStatus, 0, 0);
        diagnostics.completion_notify_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyCount, 0, 0);
        diagnostics.completion_notify_succeeded =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifySucceeded, 0, 0);
        diagnostics.completion_notify_fault =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyFault, 0, 0);
        diagnostics.completion_notify_fence =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyFence, 0, 0);
        diagnostics.completion_notify_interrupt_type =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyInterruptType, 0, 0);
        diagnostics.completion_notify_page_fault_flags =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionNotifyPageFaultFlags, 0, 0);
        diagnostics.completion_notify_status = InterlockedCompareExchange(
            &Adapter->CompletionNotifyStatus, 0, 0);
        diagnostics.tdr_deferred_abandon =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->TdrDeferredAbandon, 0, 0);
        diagnostics.completion_message_endpoint =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionMessageEndpoint, 0, 0);
        diagnostics.completion_message_payload_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionMessagePayloadLow, 0, 0);
        diagnostics.completion_message_payload_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionMessagePayloadHigh, 0, 0);
        diagnostics.completion_event_prepare_result =
            InterlockedCompareExchange(
                &Adapter->CompletionEventPrepareResult, 0, 0);
        diagnostics.completion_event_kind =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventKind, 0, 0);
        diagnostics.completion_event_timeout_counter =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventTimeoutCounter, 0, 0);
        diagnostics.completion_event_timeout_unk =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventTimeoutUnk, 0, 0);
        diagnostics.completion_event_timeout_slot =
            InterlockedCompareExchange(
                &Adapter->CompletionEventTimeoutSlot, 0, 0);
        diagnostics.completion_event_before_rptr =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventBeforeRptr, 0, 0);
        diagnostics.completion_event_before_wptr =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventBeforeWptr, 0, 0);
        diagnostics.completion_event_action_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventActionCount, 0, 0);
        diagnostics.completion_event_action_token_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventActionTokenLow, 0, 0);
        diagnostics.completion_event_action_token_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionEventActionTokenHigh, 0, 0);
        diagnostics.completion_progress_status =
            InterlockedCompareExchange(
                &Adapter->CompletionProgressStatus, 0, 0);
        diagnostics.completion_progress_queue_id =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionProgressQueueId, 0, 0);
        diagnostics.completion_progress_queue_generation =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionProgressQueueGeneration, 0, 0);
        diagnostics.completion_progress_priority =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->CompletionProgressPriority, 0, 0);
        for (uint32_t index = 0u;
             index < NTASI_AGX_QUEUE_PIPE_COUNT; index++) {
            diagnostics.completion_pipe_channel_rptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionPipeChannelRptr[index], 0, 0);
            diagnostics.completion_pipe_channel_wptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionPipeChannelWptr[index], 0, 0);
            diagnostics.completion_work_queue_doneptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionWorkQueueDoneptr[index], 0, 0);
            diagnostics.completion_work_queue_rptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionWorkQueueRptr[index], 0, 0);
            diagnostics.completion_work_queue_wptr[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->CompletionWorkQueueWptr[index], 0, 0);
        }
        diagnostics.submit_compute_helper_binary =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeHelperBinary, 0, 0);
        diagnostics.submit_compute_helper_cfg =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeHelperCfg, 0, 0);
        diagnostics.submit_compute_sampler_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeSamplerCount, 0, 0);
        diagnostics.submit_compute_helper_data_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeHelperDataLow, 0, 0);
        diagnostics.submit_compute_helper_data_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeHelperDataHigh, 0, 0);
        diagnostics.submit_compute_sampler_heap_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeSamplerHeapLow, 0, 0);
        diagnostics.submit_compute_sampler_heap_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeSamplerHeapHigh, 0, 0);
        diagnostics.submit_compute_shader_dva_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeShaderDvaLow, 0, 0);
        diagnostics.submit_compute_shader_dva_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeShaderDvaHigh, 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_POINTER_COUNT; index++) {
            diagnostics.submit_compute_pointer_dva_low[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerDvaLow[index], 0, 0);
            diagnostics.submit_compute_pointer_dva_high[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerDvaHigh[index], 0, 0);
            diagnostics.submit_compute_pointer_walk_status[index] =
                InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerWalkStatus[index], 0, 0);
            diagnostics.submit_compute_pointer_physical_low[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerPhysicalLow[index], 0, 0);
            diagnostics.submit_compute_pointer_physical_high[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePointerPhysicalHigh[index], 0, 0);
        }
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS; index++)
            diagnostics.submit_compute_work_head[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeWorkHead[index], 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS; index++)
            diagnostics.submit_compute_work_tail[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeWorkTail[index], 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_WORK_META_WORDS; index++)
            diagnostics.submit_compute_work_meta[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeWorkMeta[index], 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS; index++)
            diagnostics.submit_compute_micro_head[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeMicroHead[index], 0, 0);
        diagnostics.submit_compute_pipeline_copy_status =
            InterlockedCompareExchange(
                &Adapter->SubmitComputePipelineCopyStatus, 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_PIPELINE_WORDS; index++)
            diagnostics.submit_compute_pipeline_word[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputePipelineWord[index], 0, 0);
        diagnostics.submit_compute_code_offset =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeOffset, 0, 0);
        diagnostics.submit_compute_code_dva_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeDvaLow, 0, 0);
        diagnostics.submit_compute_code_dva_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeDvaHigh, 0, 0);
        diagnostics.submit_compute_code_walk_status =
            InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeWalkStatus, 0, 0);
        diagnostics.submit_compute_code_physical_low =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodePhysicalLow, 0, 0);
        diagnostics.submit_compute_code_physical_high =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodePhysicalHigh, 0, 0);
        diagnostics.submit_compute_code_copy_status =
            InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeCopyStatus, 0, 0);
        diagnostics.submit_compute_code_nonzero_words =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->SubmitComputeCodeNonzeroWords, 0, 0);
        for (uint32_t index = 0u;
             index < AGXW_COMPUTE_DIAG_CODE_WORDS; index++)
            diagnostics.submit_compute_code_word[index] =
                (uint32_t)InterlockedCompareExchange(
                    &Adapter->SubmitComputeCodeWord[index], 0, 0);
        diagnostics.context_destroy_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ContextDestroyEntryCount, 0, 0);
        diagnostics.context_destroy_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ContextDestroySuccessCount, 0, 0);
        diagnostics.context_destroy_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ContextDestroyFailureCount, 0, 0);
        diagnostics.context_destroy_last_status = InterlockedCompareExchange(
            &Adapter->ContextDestroyLastStatus, 0, 0);
        diagnostics.context_destroy_last_backend_status =
            InterlockedCompareExchange(
                &Adapter->ContextDestroyLastBackendStatus, 0, 0);
        diagnostics.context_destroy_last_result = InterlockedCompareExchange(
            &Adapter->ContextDestroyLastResult, 0, 0);
        diagnostics.device_destroy_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DeviceDestroyEntryCount, 0, 0);
        diagnostics.device_destroy_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DeviceDestroySuccessCount, 0, 0);
        diagnostics.device_destroy_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DeviceDestroyFailureCount, 0, 0);
        diagnostics.device_destroy_last_status = InterlockedCompareExchange(
            &Adapter->DeviceDestroyLastStatus, 0, 0);
        diagnostics.device_destroy_last_detail =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->DeviceDestroyLastDetail, 0, 0);
        diagnostics.device_destroy_last_vm_result =
            InterlockedCompareExchange(
                &Adapter->DeviceDestroyLastVmResult, 0, 0);
        diagnostics.device_destroy_last_backend_status =
            InterlockedCompareExchange(
                &Adapter->DeviceDestroyLastBackendStatus, 0, 0);
        diagnostics.process_destroy_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ProcessDestroyEntryCount, 0, 0);
        diagnostics.process_destroy_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ProcessDestroySuccessCount, 0, 0);
        diagnostics.process_destroy_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ProcessDestroyFailureCount, 0, 0);
        diagnostics.process_destroy_last_status =
            InterlockedCompareExchange(
                &Adapter->ProcessDestroyLastStatus, 0, 0);
        diagnostics.process_destroy_last_detail =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->ProcessDestroyLastDetail, 0, 0);
        diagnostics.vm_live_count = Adapter->VmTable.live_count;
        diagnostics.context_live_count = Adapter->ContextTable.live_count;
        diagnostics.queue_destroy_entry_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyEntryCount, 0, 0);
        diagnostics.queue_destroy_success_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroySuccessCount, 0, 0);
        diagnostics.queue_destroy_failure_count =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyFailureCount, 0, 0);
        diagnostics.queue_destroy_last_context_id =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyLastContextId, 0, 0);
        diagnostics.queue_destroy_last_stage =
            (uint32_t)InterlockedCompareExchange(
                &Adapter->QueueDestroyLastStage, 0, 0);
        diagnostics.queue_destroy_last_status = InterlockedCompareExchange(
            &Adapter->QueueDestroyLastStatus, 0, 0);
#define AGXW_COPY_RENDER_U32(Field, Member)                              \
        diagnostics.Field = AgxwDiagRead32(&Adapter->Member)
        AGXW_COPY_RENDER_U32(render_generation, SubmitRenderGeneration);
        AGXW_COPY_RENDER_U32(render_vm_id, SubmitRenderVmId);
        AGXW_COPY_RENDER_U32(render_queue_id, SubmitRenderQueueId);
        AGXW_COPY_RENDER_U32(render_pipe_mask, SubmitRenderPipeMask);
        for (uint32_t index = 0u; index < 3u; index++) {
            diagnostics.render_event_slot[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderEventSlot[index]);
            diagnostics.render_start_stamp[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderStartStamp[index]);
            diagnostics.render_target_stamp[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderTargetStamp[index]);
        }
        AGXW_COPY_RENDER_U32(render_flags, SubmitRenderFlags);
        AGXW_COPY_RENDER_U32(
            render_isp_zls_pixels, SubmitRenderIspZlsPixels);
        AGXW_COPY_RENDER_U32(render_vdm_base_low, SubmitRenderVdmBaseLow);
        AGXW_COPY_RENDER_U32(render_vdm_base_high, SubmitRenderVdmBaseHigh);
        AGXW_COPY_RENDER_U32(
            render_vertex_helper_binary, SubmitRenderVertexHelperBinary);
        AGXW_COPY_RENDER_U32(
            render_vertex_helper_cfg, SubmitRenderVertexHelperCfg);
        AGXW_COPY_RENDER_U32(
            render_vertex_helper_data_low,
            SubmitRenderVertexHelperDataLow);
        AGXW_COPY_RENDER_U32(
            render_vertex_helper_data_high,
            SubmitRenderVertexHelperDataHigh);
        AGXW_COPY_RENDER_U32(
            render_fragment_helper_binary,
            SubmitRenderFragmentHelperBinary);
        AGXW_COPY_RENDER_U32(
            render_fragment_helper_cfg, SubmitRenderFragmentHelperCfg);
        AGXW_COPY_RENDER_U32(
            render_fragment_helper_data_low,
            SubmitRenderFragmentHelperDataLow);
        AGXW_COPY_RENDER_U32(
            render_fragment_helper_data_high,
            SubmitRenderFragmentHelperDataHigh);
        AGXW_COPY_RENDER_U32(render_bg_usc, SubmitRenderBgUsc);
        AGXW_COPY_RENDER_U32(render_bg_rsrc_spec, SubmitRenderBgRsrcSpec);
        AGXW_COPY_RENDER_U32(render_eot_usc, SubmitRenderEotUsc);
        AGXW_COPY_RENDER_U32(
            render_eot_rsrc_spec, SubmitRenderEotRsrcSpec);
        AGXW_COPY_RENDER_U32(
            render_partial_bg_usc, SubmitRenderPartialBgUsc);
        AGXW_COPY_RENDER_U32(
            render_partial_bg_rsrc_spec, SubmitRenderPartialBgRsrcSpec);
        AGXW_COPY_RENDER_U32(
            render_partial_eot_usc, SubmitRenderPartialEotUsc);
        AGXW_COPY_RENDER_U32(
            render_partial_eot_rsrc_spec, SubmitRenderPartialEotRsrcSpec);
        AGXW_COPY_RENDER_U32(
            render_depth_base_low, SubmitRenderDepthBaseLow);
        AGXW_COPY_RENDER_U32(
            render_depth_base_high, SubmitRenderDepthBaseHigh);
        AGXW_COPY_RENDER_U32(
            render_depth_stride, SubmitRenderDepthStride);
        AGXW_COPY_RENDER_U32(
            render_stencil_base_low, SubmitRenderStencilBaseLow);
        AGXW_COPY_RENDER_U32(
            render_stencil_base_high, SubmitRenderStencilBaseHigh);
        AGXW_COPY_RENDER_U32(
            render_stencil_stride, SubmitRenderStencilStride);
        AGXW_COPY_RENDER_U32(render_zls_ctrl_low, SubmitRenderZlsCtrlLow);
        AGXW_COPY_RENDER_U32(render_zls_ctrl_high, SubmitRenderZlsCtrlHigh);
        AGXW_COPY_RENDER_U32(render_width_px, SubmitRenderWidthPx);
        AGXW_COPY_RENDER_U32(render_height_px, SubmitRenderHeightPx);
        AGXW_COPY_RENDER_U32(render_layers, SubmitRenderLayers);
        AGXW_COPY_RENDER_U32(render_samples, SubmitRenderSamples);
        AGXW_COPY_RENDER_U32(
            render_sample_size_b, SubmitRenderSampleSizeB);
        AGXW_COPY_RENDER_U32(render_usc_base_low, SubmitRenderUscBaseLow);
        AGXW_COPY_RENDER_U32(render_usc_base_high, SubmitRenderUscBaseHigh);
        AGXW_COPY_RENDER_U32(
            render_tvb_block_count, SubmitRenderTvbBlockCount);
        AGXW_COPY_RENDER_U32(render_clustering, SubmitRenderClustering);
        AGXW_COPY_RENDER_U32(render_tile_count, SubmitRenderTileCount);
        AGXW_COPY_RENDER_U32(render_tiles_x, SubmitRenderTilesX);
        AGXW_COPY_RENDER_U32(render_tiles_y, SubmitRenderTilesY);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_POINTER_COUNT; index++) {
            diagnostics.render_pointer_dva_low[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPointerDvaLow[index]);
            diagnostics.render_pointer_dva_high[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPointerDvaHigh[index]);
            diagnostics.render_pointer_walk_status[index] =
                (int32_t)AgxwDiagRead32(
                    &Adapter->SubmitRenderPointerWalkStatus[index]);
            diagnostics.render_pointer_physical_low[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderPointerPhysicalLow[index]);
            diagnostics.render_pointer_physical_high[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderPointerPhysicalHigh[index]);
        }
        diagnostics.render_vdm_copy_status = (int32_t)AgxwDiagRead32(
            &Adapter->SubmitRenderVdmCopyStatus);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_VDM_WORDS; index++)
            diagnostics.render_vdm_word[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVdmWord[index]);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_ZERO_ROLE_COUNT; index++)
            diagnostics.render_zero_first_nonzero[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderZeroFirstNonzero[index]);
        AGXW_COPY_RENDER_U32(
            render_vertex_work_dva_low, SubmitRenderVertexWorkDvaLow);
        AGXW_COPY_RENDER_U32(
            render_vertex_work_dva_high, SubmitRenderVertexWorkDvaHigh);
        AGXW_COPY_RENDER_U32(
            render_fragment_work_dva_low, SubmitRenderFragmentWorkDvaLow);
        AGXW_COPY_RENDER_U32(
            render_fragment_work_dva_high, SubmitRenderFragmentWorkDvaHigh);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_WORK_HEAD_WORDS; index++) {
            diagnostics.render_vertex_work_head[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexWorkHead[index]);
            diagnostics.render_fragment_work_head[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderFragmentWorkHead[index]);
        }
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_MICRO_HEAD_WORDS; index++) {
            diagnostics.render_vertex_micro_head[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexMicroHead[index]);
            diagnostics.render_fragment_micro_head[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderFragmentMicroHead[index]);
        }
        for (uint32_t block = 0u;
             block < AGXW_RENDER_DIAG_BLOCK_COUNT; block++) {
            diagnostics.render_block_dva_low[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockDvaLow[block]);
            diagnostics.render_block_dva_high[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockDvaHigh[block]);
            diagnostics.render_block_walk_status[block] =
                (int32_t)AgxwDiagRead32(
                    &Adapter->SubmitRenderBlockWalkStatus[block]);
            diagnostics.render_block_physical_low[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockPhysicalLow[block]);
            diagnostics.render_block_physical_high[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockPhysicalHigh[block]);
            diagnostics.render_block_leaf_low[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockLeafLow[block]);
            diagnostics.render_block_leaf_high[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockLeafHigh[block]);
            diagnostics.render_block_copy_status[block] =
                (int32_t)AgxwDiagRead32(
                    &Adapter->SubmitRenderBlockCopyStatus[block]);
            diagnostics.render_block_declared_words[block] = AgxwDiagRead32(
                &Adapter->SubmitRenderBlockDeclaredWords[block]);
            for (uint32_t index = 0u;
                 index < AGXW_RENDER_DIAG_BLOCK_WORDS; index++)
                diagnostics.render_block_word[block][index] = AgxwDiagRead32(
                    &Adapter->SubmitRenderBlockWord[block][index]);
        }
        diagnostics.render_post_generation = AgxwDiagRead32(
            &Adapter->SubmitRenderPostGeneration);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_POST_ROLE_COUNT; index++) {
            diagnostics.render_post_size_low[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostSizeLow[index]);
            diagnostics.render_post_size_high[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostSizeHigh[index]);
            diagnostics.render_post_nonzero_words[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostNonzeroWords[index]);
            diagnostics.render_post_first_nonzero[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostFirstNonzero[index]);
            diagnostics.render_post_last_nonzero[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostLastNonzero[index]);
            diagnostics.render_post_xor[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostXor[index]);
            diagnostics.render_post_hash[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderPostHash[index]);
        }
        diagnostics.render_fragment_attachment_count = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentCount);
        diagnostics.render_fragment_attachment_dva_low = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentDvaLow);
        diagnostics.render_fragment_attachment_dva_high = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentDvaHigh);
        diagnostics.render_fragment_attachment_cache_lines = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentCacheLines);
        diagnostics.render_fragment_attachment_flags = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentFlags);
        diagnostics.render_fragment_attachment_walk_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderFragmentAttachmentWalkStatus);
        diagnostics.render_fragment_attachment_physical_low = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentPhysicalLow);
        diagnostics.render_fragment_attachment_physical_high = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentPhysicalHigh);
        diagnostics.render_fragment_attachment_leaf_low = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentLeafLow);
        diagnostics.render_fragment_attachment_leaf_high = AgxwDiagRead32(
            &Adapter->SubmitRenderFragmentAttachmentLeafHigh);
        diagnostics.render_fragment_attachment_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderFragmentAttachmentCopyStatus);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_ATTACHMENT_WORDS; index++) {
            diagnostics.render_fragment_attachment_word[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderFragmentAttachmentWord[index]);
        }
        AGXW_COPY_RENDER_U32(
            render_plan_command_index, SubmitRenderPlanCommandIndex);
        AGXW_COPY_RENDER_U32(
            render_plan_explicit_barrier_mask,
            SubmitRenderPlanExplicitBarrierMask);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_BARRIER_KIND_COUNT; index++) {
            diagnostics.render_plan_explicit_barrier_index[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderPlanExplicitBarrierIndex[index]);
            diagnostics.render_barrier_source_owner_queue[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceOwnerQueue[index]);
            diagnostics.render_barrier_source_owner_generation[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceOwnerGeneration[index]);
            diagnostics.render_barrier_source_pipe[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderBarrierSourcePipe[index]);
            diagnostics.render_barrier_source_slot[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderBarrierSourceSlot[index]);
            diagnostics.render_barrier_source_target_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceTargetStamp[index]);
            diagnostics.render_barrier_source_stamp_status[index] =
                (int32_t)AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceStampStatus[index]);
            diagnostics.render_barrier_source_driver_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceDriverStamp[index]);
            diagnostics.render_barrier_source_firmware_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierSourceFirmwareStamp[index]);
            diagnostics.render_barrier_destination_pipe[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationPipe[index]);
            diagnostics.render_barrier_destination_slot[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationSlot[index]);
            diagnostics.render_barrier_destination_start_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationStartStamp[index]);
            diagnostics.render_barrier_destination_target_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationTargetStamp[index]);
            diagnostics.render_barrier_destination_barrier_stamp[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderBarrierDestinationBarrierStamp[index]);
        }
        AGXW_COPY_RENDER_U32(
            render_init_prediction_valid,
            SubmitRenderInitPredictionValid);
        AGXW_COPY_RENDER_U32(
            render_init_predicted, SubmitRenderInitPredicted);
        AGXW_COPY_RENDER_U32(
            render_init_actual_mask_low, SubmitRenderInitActualMaskLow);
        AGXW_COPY_RENDER_U32(
            render_init_actual_mask_high, SubmitRenderInitActualMaskHigh);
        AGXW_COPY_RENDER_U32(
            render_init_emitted, SubmitRenderInitEmitted);
        for (uint32_t index = 0u;
             index < NTASI_AGX_QUEUE_PIPE_COUNT; index++) {
            diagnostics.render_reserved_ring_count[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderReservedRingCount[index]);
            diagnostics.render_materialized_ring_count[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderMaterializedRingCount[index]);
        }
        for (uint32_t index = 0u;
             index < AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT; index++) {
            diagnostics.render_vertex_ring_role[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexRingRole[index]);
            diagnostics.render_vertex_ring_dva_low[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexRingDvaLow[index]);
            diagnostics.render_vertex_ring_dva_high[index] = AgxwDiagRead32(
                &Adapter->SubmitRenderVertexRingDvaHigh[index]);
        }
        AGXW_COPY_RENDER_U32(
            render_scheduler_fence_low, SubmitRenderSchedulerFenceLow);
        AGXW_COPY_RENDER_U32(
            render_scheduler_fence_high, SubmitRenderSchedulerFenceHigh);
#undef AGXW_COPY_RENDER_U32
        diagnostics.tdr_recovery_attempts = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryAttempts);
        diagnostics.tdr_recovery_stage = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryStage);
        diagnostics.tdr_recovery_status = (int32_t)AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryLastStatus);
        diagnostics.tdr_recovery_halt_count_entry_low = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltCountEntryLow);
        diagnostics.tdr_recovery_halt_count_entry_high = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltCountEntryHigh);
        diagnostics.tdr_recovery_halt_count_exit_low = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltCountExitLow);
        diagnostics.tdr_recovery_halt_count_exit_high = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltCountExitHigh);
        diagnostics.tdr_recovery_halted_at_entry = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryHaltedAtEntry);
        diagnostics.tdr_recovery_poll_count = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryPollCount);
        diagnostics.tdr_recovery_boundary_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrInPlaceRecoveryBoundaryStatus);
        diagnostics.tdr_recovery_abandon_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrInPlaceRecoveryAbandonStatus);
        diagnostics.tdr_recovery_event_discard_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrInPlaceRecoveryEventDiscardStatus);
        diagnostics.tdr_recovery_queue_prepare_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrInPlaceRecoveryQueuePrepareStatus);
        diagnostics.tdr_recovery_ready = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoveryReadyObserved);
        diagnostics.tdr_recovery_successes = AgxwDiagRead32(
            &Adapter->TdrInPlaceRecoverySuccesses);
        diagnostics.tdr_recovery_fallback_attempts = AgxwDiagRead32(
            &Adapter->TdrRecoveryFallbackAttempts);
        diagnostics.tdr_recovery_fallback_successes = AgxwDiagRead32(
            &Adapter->TdrRecoveryFallbackSuccesses);
        diagnostics.tdr_recovery_fallback_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrRecoveryFallbackStatus);
        diagnostics.tdr_recovery_restart_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->TdrRecoveryRestartStatus);
        diagnostics.barrier_elision_attempt_count = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionAttemptCount);
        diagnostics.barrier_elision_count = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionCount);
        diagnostics.barrier_elision_original_mask = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionOriginalMask);
        diagnostics.barrier_elision_post_mask = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionPostMask);
        diagnostics.barrier_elision_last_reason = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionLastReason);
        diagnostics.barrier_elision_last_command_index = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionLastCommandIndex);
        diagnostics.barrier_elision_last_kind = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionLastKind);
        diagnostics.barrier_elision_source_queue = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceQueue);
        diagnostics.barrier_elision_source_generation = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceGeneration);
        diagnostics.barrier_elision_source_pipe = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourcePipe);
        diagnostics.barrier_elision_source_slot = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceSlot);
        diagnostics.barrier_elision_source_target_stamp = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceTargetStamp);
        diagnostics.barrier_elision_source_driver_stamp = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceDriverStamp);
        diagnostics.barrier_elision_source_firmware_stamp = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceFirmwareStamp);
        diagnostics.barrier_elision_source_token_low = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceTokenLow);
        diagnostics.barrier_elision_source_token_high = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceTokenHigh);
        diagnostics.barrier_elision_source_scheduler_fence = AgxwDiagRead32(
            &Adapter->SubmitBarrierElisionSourceSchedulerFence);
        diagnostics.render_tdr_generation = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrGeneration);
        diagnostics.render_tdr_fragment_micro_dva_low = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrFragmentMicroDvaLow);
        diagnostics.render_tdr_fragment_micro_dva_high = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrFragmentMicroDvaHigh);
        diagnostics.render_tdr_progress_status = (int32_t)AgxwDiagRead32(
            &Adapter->SubmitRenderTdrProgressStatus);
        diagnostics.render_tdr_fragment_work_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentWorkCopyStatus);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS; index++) {
            diagnostics.render_tdr_fragment_work_tail[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderTdrFragmentWorkTail[index]);
        }
        diagnostics.render_tdr_fragment_attachment_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentAttachmentCopyStatus);
        for (uint32_t index = 0u;
             index < AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS; index++) {
            diagnostics.render_tdr_fragment_attachment_word[index] =
                AgxwDiagRead32(
                    &Adapter->SubmitRenderTdrFragmentAttachmentWord[index]);
        }
        diagnostics.render_tdr_fragment_count_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentCountCopyStatus);
        diagnostics.render_tdr_fragment_count = AgxwDiagRead32(
            &Adapter->SubmitRenderTdrFragmentCount);
        diagnostics.render_tdr_fragment_finalize_copy_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentFinalizeCopyStatus);
        diagnostics.render_tdr_fragment_finalize_has_attachments =
            AgxwDiagRead32(
                &Adapter->SubmitRenderTdrFragmentFinalizeHasAttachments);
        diagnostics.pnp_stop_attempts = AgxwDiagRead32(
            &Adapter->PnpStopAttempts);
        diagnostics.pnp_stop_successes = AgxwDiagRead32(
            &Adapter->PnpStopSuccesses);
        diagnostics.pnp_restart_attempts = AgxwDiagRead32(
            &Adapter->PnpRestartAttempts);
        diagnostics.pnp_restart_successes = AgxwDiagRead32(
            &Adapter->PnpRestartSuccesses);
        diagnostics.pnp_restart_status = (int32_t)AgxwDiagRead32(
            &Adapter->PnpRestartStatus);
        diagnostics.lifecycle_restart_stage = AgxwDiagRead32(
            &Adapter->LifecycleRestartStage);
        diagnostics.lifecycle_restart_status = (int32_t)AgxwDiagRead32(
            &Adapter->LifecycleRestartStatus);
        diagnostics.lifecycle_owner_mask = AgxwDiagRead32(
            &Adapter->LifecycleOwnerMask);
        diagnostics.lifecycle_owner_polls = AgxwDiagRead32(
            &Adapter->LifecycleOwnerPolls);
        diagnostics.hardware_completion_poll_work_requests =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkRequestCount);
        diagnostics.hardware_completion_poll_work_enqueued =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkEnqueueCount);
        diagnostics.hardware_completion_poll_work_coalesced =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkCoalescedCount);
        diagnostics.hardware_completion_poll_work_queued =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkQueued);
        diagnostics.hardware_completion_poll_work_followup =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkFollowup);
        diagnostics.hardware_completion_poll_work_active =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkActive);
        diagnostics.hardware_completion_poll_work_active_peak =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkActivePeak);
        diagnostics.hardware_completion_poll_work_entries =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkEntryCount);
        diagnostics.hardware_completion_poll_work_exits =
            AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkExitCount);
        diagnostics.hardware_completion_poll_work_last_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->HardwareCompletionPollWorkLastStatus);
        diagnostics.application_completion_drain_entries =
            AgxwDiagRead32(
                &Adapter->ApplicationCompletionDrainEntryCount);
        diagnostics.application_completion_drain_owner_busy =
            AgxwDiagRead32(
                &Adapter->ApplicationCompletionDrainOwnerBusyCount);
        diagnostics.application_completion_drain_owned =
            AgxwDiagRead32(
                &Adapter->ApplicationCompletionDrainOwnedCount);
        diagnostics.application_completion_drain_exits =
            AgxwDiagRead32(
                &Adapter->ApplicationCompletionDrainExitCount);
        diagnostics.scheduler_dpc_request_generation =
            AgxwDiagRead32(&Adapter->SchedulerDpcRequestGeneration);
        diagnostics.scheduler_dpc_ack_generation =
            AgxwDiagRead32(&Adapter->SchedulerDpcAckGeneration);
        diagnostics.scheduler_dpc_active =
            AgxwDiagRead32(&Adapter->SchedulerDpcActive);
        diagnostics.scheduler_dpc_requests =
            AgxwDiagRead32(&Adapter->SchedulerDpcRequestCount);
        diagnostics.scheduler_dpc_queue_attempts =
            AgxwDiagRead32(&Adapter->SchedulerDpcQueueAttemptCount);
        diagnostics.scheduler_dpc_queue_successes =
            AgxwDiagRead32(&Adapter->SchedulerDpcQueueSuccessCount);
        diagnostics.scheduler_dpc_queue_false =
            AgxwDiagRead32(&Adapter->SchedulerDpcQueueFalseCount);
        diagnostics.scheduler_dpc_coalesced =
            AgxwDiagRead32(&Adapter->SchedulerDpcCoalescedCount);
        diagnostics.scheduler_dpc_entries =
            AgxwDiagRead32(&Adapter->SchedulerDpcEntryCount);
        diagnostics.scheduler_dpc_exits =
            AgxwDiagRead32(&Adapter->SchedulerDpcExitCount);
        diagnostics.scheduler_dpc_notifies =
            AgxwDiagRead32(&Adapter->SchedulerDpcNotifyCount);
        diagnostics.scheduler_dpc_reruns =
            AgxwDiagRead32(&Adapter->SchedulerDpcRerunCount);
        diagnostics.scheduler_dpc_retry_attempts =
            AgxwDiagRead32(&Adapter->SchedulerDpcRetryAttemptCount);
        diagnostics.scheduler_dpc_retry_queued =
            AgxwDiagRead32(&Adapter->SchedulerDpcRetryQueuedCount);
        diagnostics.scheduler_dpc_retry_coalesced =
            AgxwDiagRead32(&Adapter->SchedulerDpcRetryCoalescedCount);
        diagnostics.scheduler_dpc_retry_fires =
            AgxwDiagRead32(&Adapter->SchedulerDpcRetryFireCount);
        diagnostics.cdd_present_entries =
            AgxwDiagRead32(&Adapter->CddPresentEntryCount);
        diagnostics.cdd_present_blts =
            AgxwDiagRead32(&Adapter->CddPresentBltCount);
        diagnostics.cdd_present_color_fills =
            AgxwDiagRead32(&Adapter->CddPresentColorFillCount);
        diagnostics.cdd_present_packets_accepted =
            AgxwDiagRead32(&Adapter->CddPresentPacketAcceptedCount);
        diagnostics.cdd_present_packets_executed =
            AgxwDiagRead32(&Adapter->CddPresentPacketExecutedCount);
        diagnostics.cdd_present_failures =
            AgxwDiagRead32(&Adapter->CddPresentFailureCount);
        diagnostics.cdd_present_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->CddPresentLastStatus);
        diagnostics.cdd_present_diagnostic_refreshes =
            AgxwDiagRead32(&Adapter->CddPresentDiagnosticRefreshCount);
        diagnostics.cdd_present_diagnostic_refresh_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentDiagnosticRefreshStatus);
        diagnostics.cdd_present_last_reject_reason =
            AgxwDiagRead32(&Adapter->CddPresentLastRejectReason);
        diagnostics.cdd_present_last_flags =
            AgxwDiagRead32(&Adapter->CddPresentLastFlags);
        diagnostics.cdd_present_last_context_flags =
            AgxwDiagRead32(&Adapter->CddPresentLastContextFlags);
        diagnostics.cdd_present_last_source_shape =
            AgxwDiagRead32(&Adapter->CddPresentLastSourceShape);
        diagnostics.cdd_present_last_destination_shape =
            AgxwDiagRead32(&Adapter->CddPresentLastDestinationShape);
        diagnostics.cdd_present_last_num_src_allocations =
            AgxwDiagRead32(&Adapter->CddPresentLastNumSrcAllocations);
        diagnostics.cdd_present_last_num_dst_allocations =
            AgxwDiagRead32(&Adapter->CddPresentLastNumDstAllocations);
        diagnostics.cdd_present_last_subrect_count =
            AgxwDiagRead32(&Adapter->CddPresentLastSubRectCount);
        diagnostics.cdd_present_last_multipass_offset =
            AgxwDiagRead32(&Adapter->CddPresentLastMultipassOffset);
        diagnostics.cdd_present_execute_stage =
            AgxwDiagRead32(&Adapter->CddPresentExecuteStage);
        diagnostics.cdd_present_execute_raw_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteRawStatus);
        diagnostics.cdd_present_execute_source_state =
            AgxwDiagRead32(&Adapter->CddPresentExecuteSourceState);
        diagnostics.cdd_present_execute_destination_state =
            AgxwDiagRead32(&Adapter->CddPresentExecuteDestinationState);
        diagnostics.cdd_present_execute_source_format =
            AgxwDiagRead32(&Adapter->CddPresentExecuteSourceFormat);
        diagnostics.cdd_present_execute_destination_format =
            AgxwDiagRead32(&Adapter->CddPresentExecuteDestinationFormat);
        diagnostics.cdd_present_execute_source_width =
            AgxwDiagRead32(&Adapter->CddPresentExecuteSourceWidth);
        diagnostics.cdd_present_execute_source_height =
            AgxwDiagRead32(&Adapter->CddPresentExecuteSourceHeight);
        diagnostics.cdd_present_execute_destination_width =
            AgxwDiagRead32(&Adapter->CddPresentExecuteDestinationWidth);
        diagnostics.cdd_present_execute_destination_height =
            AgxwDiagRead32(&Adapter->CddPresentExecuteDestinationHeight);
        diagnostics.cdd_present_execute_source_rect_width =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteSourceRectWidth);
        diagnostics.cdd_present_execute_source_rect_height =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteSourceRectHeight);
        diagnostics.cdd_present_execute_destination_rect_width =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteDestinationRectWidth);
        diagnostics.cdd_present_execute_destination_rect_height =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteDestinationRectHeight);
        diagnostics.cdd_present_execute_source_resolve_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteSourceResolveStatus);
        diagnostics.cdd_present_execute_destination_resolve_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->CddPresentExecuteDestinationResolveStatus);
        {
            uint64_t generation =
                (uint64_t)InterlockedCompareExchange64(
                    &Adapter->DisplayFlipGeneration, 0, 0);
            uint64_t dequeuedGeneration =
                (uint64_t)InterlockedCompareExchange64(
                    &Adapter->DisplayFlipDequeuedGeneration, 0, 0);
            uint64_t completedGeneration =
                (uint64_t)InterlockedCompareExchange64(
                    &Adapter->DisplayFlipCompletedGeneration, 0, 0);

            diagnostics.display_flip_generation_low = (uint32_t)generation;
            diagnostics.display_flip_generation_high =
                (uint32_t)(generation >> 32);
            diagnostics.display_flip_dequeued_generation_low =
                (uint32_t)dequeuedGeneration;
            diagnostics.display_flip_dequeued_generation_high =
                (uint32_t)(dequeuedGeneration >> 32);
            diagnostics.display_flip_completed_generation_low =
                (uint32_t)completedGeneration;
            diagnostics.display_flip_completed_generation_high =
                (uint32_t)(completedGeneration >> 32);
        }
        diagnostics.display_flip_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->DisplayFlipLastStatus);
        diagnostics.display_get_or_map_attempts =
            AgxwDiagRead32(&Adapter->DisplayGetOrMapAttemptCount);
        diagnostics.display_get_or_map_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->DisplayGetOrMapLastStatus);
        diagnostics.display_get_or_map_last_stage =
            AgxwDiagRead32(&Adapter->DisplayGetOrMapLastStage);
        diagnostics.display_map_scanout_attempts =
            AgxwDiagRead32(&Adapter->DisplayMapScanoutAttemptCount);
        diagnostics.display_map_scanout_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->DisplayMapScanoutLastStatus);
        diagnostics.display_map_scanout_last_stage =
            AgxwDiagRead32(&Adapter->DisplayMapScanoutLastStage);
        diagnostics.display_compatibility_copy_attempts =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyAttemptCount);
        diagnostics.display_compatibility_copy_successes =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopySuccessCount);
        diagnostics.display_compatibility_copy_last_stage =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastStage);
        diagnostics.display_compatibility_copy_last_status =
            (int32_t)AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastStatus);
        diagnostics.display_compatibility_copy_last_page_index =
            (int32_t)AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastPageIndex);
        diagnostics.display_compatibility_copy_last_page_state =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastPageState);
        diagnostics.display_compatibility_copy_last_source =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastSource);
        diagnostics.display_compatibility_copy_last_length =
            AgxwDiagRead32(
                &Adapter->DisplayCompatibilityCopyLastLength);
        diagnostics.set_root_calls =
            AgxwDiagRead32(&Adapter->SetRootCalls);
        diagnostics.set_root_successes =
            AgxwDiagRead32(&Adapter->SetRootSuccesses);
        diagnostics.set_root_failures =
            AgxwDiagRead32(&Adapter->SetRootFailures);
        diagnostics.set_root_last_stage =
            AgxwDiagRead32(&Adapter->SetRootLastStage);
        diagnostics.set_root_last_detail =
            AgxwDiagRead32(&Adapter->SetRootLastDetail);
        diagnostics.set_root_context_low =
            AgxwDiagRead32(&Adapter->SetRootContextLow);
        diagnostics.set_root_context_high =
            AgxwDiagRead32(&Adapter->SetRootContextHigh);
        diagnostics.set_root_segment_id =
            AgxwDiagRead32(&Adapter->SetRootSegmentId);
        diagnostics.set_root_offset_low =
            AgxwDiagRead32(&Adapter->SetRootOffsetLow);
        diagnostics.set_root_offset_high =
            AgxwDiagRead32(&Adapter->SetRootOffsetHigh);
        diagnostics.set_root_num_entries =
            AgxwDiagRead32(&Adapter->SetRootNumEntries);
        diagnostics.set_root_vm_id =
            AgxwDiagRead32(&Adapter->SetRootVmId);
        diagnostics.set_root_process_low =
            AgxwDiagRead32(&Adapter->SetRootProcessLow);
        diagnostics.set_root_process_high =
            AgxwDiagRead32(&Adapter->SetRootProcessHigh);
        diagnostics.set_root_desired_low =
            AgxwDiagRead32(&Adapter->SetRootDesiredLow);
        diagnostics.set_root_desired_high =
            AgxwDiagRead32(&Adapter->SetRootDesiredHigh);
        diagnostics.set_root_current_low =
            AgxwDiagRead32(&Adapter->SetRootCurrentLow);
        diagnostics.set_root_current_high =
            AgxwDiagRead32(&Adapter->SetRootCurrentHigh);
        diagnostics.set_root_resolved_low =
            AgxwDiagRead32(&Adapter->SetRootResolvedLow);
        diagnostics.set_root_resolved_high =
            AgxwDiagRead32(&Adapter->SetRootResolvedHigh);
        diagnostics.set_root_historical_match =
            AgxwDiagRead32(&Adapter->SetRootHistoricalMatch);
        diagnostics.set_root_backend_result =
            (int32_t)AgxwDiagRead32(&Adapter->SetRootBackendResult);
        diagnostics.set_root_platform_status =
            (int32_t)AgxwDiagRead32(&Adapter->SetRootPlatformStatus);
        diagnostics.set_root_mapper_status =
            (int32_t)AgxwDiagRead32(&Adapter->SetRootMapperStatus);
        diagnostics.set_root_context_kind =
            AgxwDiagRead32(&Adapter->SetRootContextKind);
        diagnostics.set_root_device_low =
            AgxwDiagRead32(&Adapter->SetRootDeviceLow);
        diagnostics.set_root_device_high =
            AgxwDiagRead32(&Adapter->SetRootDeviceHigh);
        diagnostics.set_root_device_flags =
            AgxwDiagRead32(&Adapter->SetRootDeviceFlags);
        diagnostics.cdd_source_resolve_allocation_pages =
            AgxwDiagRead32(&Adapter->CddSourceResolveAllocationPages);
        diagnostics.cdd_source_resolve_mapping_matches =
            AgxwDiagRead32(&Adapter->CddSourceResolveMappingMatches);
        diagnostics.cdd_source_resolve_mapped_pages =
            AgxwDiagRead32(&Adapter->CddSourceResolveMappedPages);
        diagnostics.cdd_source_resolve_base_found =
            AgxwDiagRead32(&Adapter->CddSourceResolveBaseFound);
        diagnostics.cdd_source_resolve_base_offset_pages =
            AgxwDiagRead32(&Adapter->CddSourceResolveBaseOffsetPages);
        diagnostics.cdd_source_resolve_base_page_count =
            AgxwDiagRead32(&Adapter->CddSourceResolveBasePageCount);
        diagnostics.cdd_source_resolve_contiguous_pages =
            AgxwDiagRead32(&Adapter->CddSourceResolveContiguousPages);
        diagnostics.cdd_source_resolve_reject_partial =
            AgxwDiagRead32(&Adapter->CddSourceResolveRejectPartial);
        diagnostics.cdd_source_resolve_reject_align =
            AgxwDiagRead32(&Adapter->CddSourceResolveRejectAlign);
        diagnostics.cdd_source_resolve_reject_discontiguous =
            AgxwDiagRead32(&Adapter->CddSourceResolveRejectDiscontiguous);
        diagnostics.cdd_fallback_fail_page_index =
            (int32_t)AgxwDiagRead32(&Adapter->CddFallbackFailPageIndex);
        diagnostics.cdd_fallback_fail_predicate =
            AgxwDiagRead32(&Adapter->CddFallbackFailPredicate);
        diagnostics.cdd_fallback_fail_record_state =
            AgxwDiagRead32(&Adapter->CddFallbackFailRecordState);
        diagnostics.cdd_patch_call_count =
            AgxwDiagRead32(&Adapter->CddPatchCallCount);
        diagnostics.cdd_patch_paging_count =
            AgxwDiagRead32(&Adapter->CddPatchPagingCount);
        diagnostics.cdd_patch_record_null_count =
            AgxwDiagRead32(&Adapter->CddPatchRecordNullCount);
        diagnostics.cdd_patch_reject_count =
            AgxwDiagRead32(&Adapter->CddPatchRejectCount);
        diagnostics.cdd_patch_promoted_count =
            AgxwDiagRead32(&Adapter->CddPatchPromotedCount);
        diagnostics.cdd_patch_last_patch_list_length =
            AgxwDiagRead32(&Adapter->CddPatchLastPatchListLength);
        diagnostics.cdd_source_va_low =
            AgxwDiagRead32(&Adapter->CddSourceVaLow);
        diagnostics.cdd_source_va_high =
            AgxwDiagRead32(&Adapter->CddSourceVaHigh);
        diagnostics.cdd_destination_va_low =
            AgxwDiagRead32(&Adapter->CddDestinationVaLow);
        diagnostics.cdd_destination_va_high =
            AgxwDiagRead32(&Adapter->CddDestinationVaHigh);
        diagnostics.cdd_va_copy_attempts =
            AgxwDiagRead32(&Adapter->CddVaCopyAttempts);
        diagnostics.cdd_va_copy_successes =
            AgxwDiagRead32(&Adapter->CddVaCopySuccesses);
        diagnostics.cdd_va_copy_last_status =
            (int32_t)AgxwDiagRead32(&Adapter->CddVaCopyLastStatus);
        diagnostics.cdd_va_copy_failure_va_low =
            AgxwDiagRead32(&Adapter->CddVaCopyFailureVaLow);
        diagnostics.cdd_va_copy_failure_va_high =
            AgxwDiagRead32(&Adapter->CddVaCopyFailureVaHigh);
        diagnostics.cdd_va_copy_byte_or =
            AgxwDiagRead32(&Adapter->CddVaCopyByteOr);
        diagnostics.cdd_va_copy_nonzero_pages =
            AgxwDiagRead32(&Adapter->CddVaCopyNonZeroPages);
        diagnostics.cdd_va_copy_pages_copied =
            AgxwDiagRead32(&Adapter->CddVaCopyPagesCopied);
        diagnostics.cdd_va_copy_first_nonzero_offset =
            AgxwDiagRead32(&Adapter->CddVaCopyFirstNonZeroOffset);
        diagnostics.cdd_source_pitch =
            AgxwDiagRead32(&Adapter->CddSourcePitch);
        diagnostics.cdd_destination_pitch =
            AgxwDiagRead32(&Adapter->CddDestinationPitch);
        diagnostics.isr_entries = AgxwDiagRead32(&Adapter->IsrEntries);
        diagnostics.isr_claims = AgxwDiagRead32(&Adapter->IsrClaims);
        diagnostics.isr_display_claims =
            AgxwDiagRead32(&Adapter->IsrDisplayClaims);
        diagnostics.isr_mailbox_messages =
            AgxwDiagRead32(&Adapter->IsrMailboxMessages);
        /* v51: adoption counters + the on-demand read of the latched
         * panel-source pages (see AgxwFillAdoptionDiagnostics).  In the
         * bisect configuration the call compiles out and the adoption
         * fields of the (pre-zeroed) diagnostics stay zero. */
#if AGXW_ENABLE_SCANOUT_ADOPTION
        AgxwFillAdoptionDiagnostics(Adapter, diagnosticsOutput);
#endif
#undef diagnostics
        return STATUS_SUCCESS;
    }
    if (Query->OutputDataSize < sizeof(struct agxw_adapter_identity)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Query->pOutputData, &Adapter->Identity,
                  sizeof(struct agxw_adapter_identity));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwCapturePagingDiagnostics(
    PAGXW_ADAPTER Adapter,
    struct agxw_paging_diagnostics *Diagnostics)
{
    DXGKARG_QUERYADAPTERINFO query;

    if (Adapter == NULL || Diagnostics == NULL) {
        return;
    }
    RtlZeroMemory(&query, sizeof(query));
    RtlZeroMemory(Diagnostics, sizeof(*Diagnostics));
    query.Type = DXGKQAITYPE_UMDRIVERPRIVATE;
    query.pOutputData = Diagnostics;
    query.OutputDataSize = (UINT)sizeof(*Diagnostics);
    (VOID)AgxwQueryUmdPrivate(Adapter, &query);
}

/* ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryNumPowerComponents(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    if (Query->OutputDataSize < sizeof(UINT)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    /* Runtime component power management is not advertised in DRIVERCAPS and
     * no component-power DDIs are registered.  Zero is the complete topology,
     * not a temporary placeholder. */
    *(UINT *)Query->pOutputData = 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryHistoryBufferPrecision(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGKARG_HISTORYBUFFERPRECISION *precision;
    UINT count;
    UINT index;

    if (Query->OutputDataSize <
        AGXW_NODE_COUNT * sizeof(DXGKARG_HISTORYBUFFERPRECISION)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if ((Query->OutputDataSize %
         sizeof(DXGKARG_HISTORYBUFFERPRECISION)) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    precision =
        (DXGKARG_HISTORYBUFFERPRECISION *)Query->pOutputData;
    count = Query->OutputDataSize /
        (UINT)sizeof(DXGKARG_HISTORYBUFFERPRECISION);
    for (index = 0u; index < count; index++) {
        precision[index].PrecisionBits = 64u;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryPhysicalAdapterCaps(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYPHYSICALADAPTERCAPSIN *in;
    DXGK_PHYSICALADAPTERCAPS *caps;

    if (Query->pInputData == NULL || Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->InputDataSize < sizeof(DXGK_QUERYPHYSICALADAPTERCAPSIN) ||
        Query->OutputDataSize < AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    in = (const DXGK_QUERYPHYSICALADAPTERCAPSIN *)Query->pInputData;
    if (in->PhysicalAdapterIndex != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    caps = (DXGK_PHYSICALADAPTERCAPS *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* This is one physical adapter with one execution/paging node.  The
     * physical-adapter handle is the DeviceHandle dxgkrnl supplied through
     * DXGKRNL_INTERFACE at StartDevice; synthesising any other handle would
     * break VidMm's physical-adapter identity. */
    caps->NumExecutionNodes = (WORD)AGXW_NODE_COUNT;
    caps->PagingNodeIndex = (WORD)AGXW_NODE_3D;
    caps->DxgkPhysicalAdapterHandle = Adapter->DxgkInterface.DeviceHandle;
    caps->Flags.GpuMmuSupported = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQuery64BitOnlyCaps(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_64_BIT_ONLY_CAPS *caps;

    if (Query->OutputDataSize < sizeof(DXGK_64_BIT_ONLY_CAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    caps = (DXGK_64_BIT_ONLY_CAPS *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* The kernel driver and UMD are native ARM64-only.  Do not invite the OS
     * to load an x86 or 32-bit userspace driver that this package cannot
     * provide. */
    caps->SupportsOnly64Bit = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryDisplayDriverCapsExtension(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_DISPLAY_DRIVERCAPS_EXTENSION *caps;

    if (Query->OutputDataSize <
        sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    caps = (DXGK_DISPLAY_DRIVERCAPS_EXTENSION *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* This is a mandatory WDDM 2.0 query once StartDevice publishes a
     * display source.  Zero is a complete, truthful capability set: the
     * driver supports neither secure display nor virtual modes, and the
     * forbidden NonSpecificPrimarySupport bit remains clear.  Refusing the
     * query made dxgkrnl collapse an otherwise successful StartDevice into
     * STATUS_DEVICE_CONFIGURATION_ERROR after its system context was
     * created. */
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryNodePerfData(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_node_perfdata_wire *data;

    if (Query->OutputDataSize < sizeof(*data)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    data = (struct agxw_node_perfdata_wire *)Query->pOutputData;
    /* There is one combined 3D/compute node. Accurate DVFS telemetry is not
     * yet exposed by the PMGR core, so report an available but unknown sample
     * rather than rejecting dxgkrnl's mandatory interval query. */
    RtlZeroMemory(data, Query->OutputDataSize);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryAdapterPerfData(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_adapter_perfdata_wire *data;

    if (Query->OutputDataSize < sizeof(*data)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    data = (struct agxw_adapter_perfdata_wire *)Query->pOutputData;
    RtlZeroMemory(data, Query->OutputDataSize);
    /* FULL-mode QueryAdapterInfo is reachable only while the adapter owns its
     * firmware transaction. Preserve that useful power-state fact even while
     * the frequency/thermal counters remain unavailable. */
    data->PowerStateOverride = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryAdapterPerfDataCaps(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    if (Query->OutputDataSize <
        sizeof(struct agxw_adapter_perfdata_caps_wire)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlZeroMemory(Query->pOutputData, Query->OutputDataSize);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryGpuVersion(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_gpu_version_wire *version;
    static const WCHAR bios[] = L"m1n1/Mu";
    static const WCHAR architecture[] = L"Apple T6020 G14S";

    if (Query->OutputDataSize < sizeof(*version)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    version = (struct agxw_gpu_version_wire *)Query->pOutputData;
    RtlZeroMemory(version, Query->OutputDataSize);
    RtlCopyMemory(version->BiosVersion, bios, sizeof(bios));
    RtlCopyMemory(version->GpuArchitecture, architecture,
                  sizeof(architecture));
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
    case DXGKQAITYPE_QUERYSEGMENT4:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_QUERYSEGMENT4);
        status = AgxwQuerySegment4(Adapter, Query);
        break;
    case DXGKQAITYPE_GPUMMUCAPS:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_GPUMMUCAPS);
        status = AgxwQueryGpuMmuCaps(Query);
        break;
    case DXGKQAITYPE_PAGETABLELEVELDESC:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_PAGETABLELEVELDESC);
        status = AgxwQueryPageTableLevelDesc(Adapter, Query);
        break;
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        status = AgxwQueryNumPowerComponents(Query);
        break;
    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        status = AgxwQueryHistoryBufferPrecision(Query);
        break;
    case DXGKQAITYPE_PHYSICALADAPTERCAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_PHYSICALADAPTERCAPS);
        status = AgxwQueryPhysicalAdapterCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_64BITONLYCAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_64BITONLYCAPS);
        status = AgxwQuery64BitOnlyCaps(Query);
        break;
    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION:
        agxw_probe_note_query(
            &Adapter->Probe,
            AGXW_PROBE_QAI_DISPLAY_DRIVERCAPS_EXTENSION);
        status = AgxwQueryDisplayDriverCapsExtension(Query);
        break;
    case AGXW_QAI_NODEPERFDATA:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_NODEPERFDATA);
        status = AgxwQueryNodePerfData(Query);
        break;
    case AGXW_QAI_ADAPTERPERFDATA:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_ADAPTERPERFDATA);
        status = AgxwQueryAdapterPerfData(Query);
        break;
    case AGXW_QAI_ADAPTERPERFDATA_CAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_ADAPTERPERFDATA_CAPS);
        status = AgxwQueryAdapterPerfDataCaps(Query);
        break;
    case AGXW_QAI_GPUVERSION:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_GPUVERSION);
        status = AgxwQueryGpuVersion(Query);
        break;
    default:
        /* Refuse rather than zero-fill: a zero-filled cap block reads as a
         * definite "no" for capabilities we have not considered. */
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_OTHER);
        agxw_probe_note_unsupported_query(
            &Adapter->Probe, (uint32_t)Query->Type);
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    if (status == STATUS_BUFFER_TOO_SMALL) {
        /* dxgkrnl offered a smaller struct than our pinned WDK declares: the
         * running OS and our headers disagree, which is worth knowing exactly
         * once rather than inferring from a start failure. */
        Adapter->Probe.undersized_output_buffers++;
    }

    agxw_probe_note_query_call(&Adapter->Probe, (uint32_t)Query->Type,
                               Query->InputDataSize, Query->OutputDataSize,
                               (int32_t)status);

    /* Persist after every query so a record survives even if a later query
     * faults or the adapter never finishes starting -- which is precisely the
     * case where the record is most valuable. */
    AgxwWriteProbeResult(Adapter->PhysicalDeviceObject, &Adapter->Probe);
    return status;
}
