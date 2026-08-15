/* SPDX-License-Identifier: MIT */
/*
 * Full-WDDM scanout bridge.
 *
 * AppleDisplay remains the one DCP/VidPN implementation.  This file owns the
 * piece a KMDOD never needed: converting SetVidPnSourceAddress's VidMm
 * allocation into an AppleDisplay v3 DART scanout.  SetVidPnSourceAddress is
 * a DIRQL producer only: it retains the allocation and publishes one immutable
 * entry to a preallocated FIFO.  A PASSIVE worker snapshots the exact
 * AGX-visible 16-KiB leaves, maps them into both display DARTs, and submits a
 * v3 swap.  Neither the allocation nor a fragmented fallback leaf is released
 * until AppleDisplay proves exact retirement and UnmapScanout succeeds.
 *
 * The inherited-framebuffer CPU copy remains the bounded compatibility rung:
 * it is used in POST-only mode and when a successful DCP takeover reports the
 * coherent v3 "no completion / quiesce retirement" pair.  The latter matters
 * because dcpep is optional during bring-up: iBoot can own a perfectly live
 * panel even when endpoint 0x37 is unavailable.  Such a display cannot safely
 * retire direct scanout surfaces, but it can keep scanning the inherited
 * framebuffer while the AGX render path copies completed primaries into it.
 * Every malformed or internally contradictory v3 capability set still fails
 * StartDevice closed.
 */

#include "AppleAgxWddm.h"

#define AGXW_DISPLAY_FLIP_FLAG_MASK UINT32_C(0x00000067)
#define AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS 200u
#define AGXW_DISPLAY_FLIP_DRAIN_MS 1
#define AGXW_DISPLAY_PUBLICATION_CLOSED ((LONG)0x80000000u)
#define AGXW_DISPLAY_PUBLICATION_COUNT_MASK ((LONG)0x7fffffffu)
#define AGXW_DISPLAY_NATIVE_PAGE_SIZE UINT64_C(16384)
#define AGXW_DISPLAY_MAX_OUTSTANDING_PRESENTS 1u
#define AGXW_DISPLAY_FLIP_READY 1
#define AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED 2

static const GUID AgxwDisplayGpuInterfaceV3Guid =
    APPLE_DISPLAY_GPU_INTERFACE_V3_GUID_INITIALIZER;

static VOID AgxwDisplayFlipWorker(_In_ PVOID Context);
static VOID AgxwDisplayPresentCompletion(
    _In_opt_ PVOID Context,
    _In_ const struct apple_display_present_completion *Completion);
static VOID AgxwDisplayVsyncTimerCallback(
    _In_ PEX_TIMER Timer, _In_opt_ PVOID Context);

/* Publication is closed across Stop/Remove. The low bits count DIRQL
 * producers that entered before quiesce atomically raised the closed bit. */
static BOOLEAN AgxwDisplayPublicationEnter(_Inout_ PAGXW_ADAPTER Adapter)
{
    LONG observed;

    for (;;) {
        observed = InterlockedCompareExchange(
            &Adapter->DisplayFlipPublicationGate, 0, 0);
        if ((observed & AGXW_DISPLAY_PUBLICATION_CLOSED) != 0 ||
            (observed & AGXW_DISPLAY_PUBLICATION_COUNT_MASK) ==
                AGXW_DISPLAY_PUBLICATION_COUNT_MASK) {
            return FALSE;
        }
        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipPublicationGate, observed + 1,
                observed) == observed) {
            return TRUE;
        }
    }
}

static VOID AgxwDisplayPublicationLeave(_Inout_ PAGXW_ADAPTER Adapter)
{
    (VOID)InterlockedDecrement(&Adapter->DisplayFlipPublicationGate);
}

static PAGXW_DISPLAY_FLIP_SLOT AgxwDisplayReserveFlipSlot(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipSlots[index].Busy, 1, 0) == 0) {
            return &Adapter->DisplayFlipSlots[index];
        }
    }
    return NULL;
}

static PAGXW_DISPLAY_COMPLETION_SLOT AgxwDisplayReserveCompletionSlot(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; index++) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayCompletionSlots[index].Busy, 1, 0) == 0) {
            return &Adapter->DisplayCompletionSlots[index];
        }
    }
    return NULL;
}

/* The allocation reference is transferred into a local worker/quiesce view
 * before this reset. Clearing the slot therefore never dereferences it. */
static VOID AgxwDisplayReleaseFlipSlot(
    _Inout_ PAGXW_DISPLAY_FLIP_SLOT Slot)
{
    RtlZeroMemory(&Slot->View, sizeof(Slot->View));
    RtlZeroMemory(&Slot->PrimaryAddress, sizeof(Slot->PrimaryAddress));
    Slot->Generation = 0u;
    (VOID)InterlockedExchange(&Slot->Ready, 0);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Slot->Busy, 0);
}

static VOID AgxwDisplayReleaseCompletionSlot(
    _Inout_ PAGXW_DISPLAY_COMPLETION_SLOT Slot)
{
    RtlZeroMemory(&Slot->Completion, sizeof(Slot->Completion));
    Slot->Sequence = 0u;
    (VOID)InterlockedExchange(&Slot->Ready, 0);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Slot->Busy, 0);
}

static VOID AgxwDisplayFreeSurfaceStorage(
    _Inout_ PAGXW_DISPLAY_SCANOUT_SURFACE Surface)
{
    if (Surface->PhysicalPages != NULL) {
        ExFreePoolWithTag(Surface->PhysicalPages, AGXW_POOL_TAG);
    }
    if (Surface->PhysicalReferences != NULL) {
        ExFreePoolWithTag(Surface->PhysicalReferences, AGXW_POOL_TAG);
    }
    RtlZeroMemory(Surface, sizeof(*Surface));
}

static VOID AgxwDisplayReleaseSurfacePages(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DISPLAY_SCANOUT_SURFACE Surface)
{
    HANDLE allocation = Surface->Allocation;

    if (Surface->PhysicalReferenceCount != 0u) {
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&Adapter->DeviceLock);
        AgxwDereferenceDisplayPhysicalPagesLocked(
            Adapter, Surface->PhysicalReferences,
            Surface->PhysicalReferenceCount);
        ExReleasePushLockExclusive(&Adapter->DeviceLock);
        KeLeaveCriticalRegion();
        Surface->PhysicalReferenceCount = 0u;
    }
    Surface->Allocation = NULL;
    Surface->Handle = NULL;
    Surface->InUse = FALSE;
    Surface->CleanupOnly = FALSE;
    if (allocation != NULL) {
        AgxwDereferenceDisplayAllocation(Adapter, allocation);
    }
}

static VOID AgxwDisplayDereferenceV3(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (InterlockedExchange(
            &Adapter->DisplayScanoutInterfaceReferenced, 0) != 0 &&
        Adapter->DisplayScanoutInterface.InterfaceHeader
                .InterfaceDereference != NULL) {
        Adapter->DisplayScanoutInterface.InterfaceHeader
            .InterfaceDereference(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context);
    }
    RtlZeroMemory(&Adapter->DisplayScanoutInterface,
                  sizeof(Adapter->DisplayScanoutInterface));
    RtlZeroMemory(&Adapter->DisplayScanoutCaps,
                  sizeof(Adapter->DisplayScanoutCaps));
}

VOID AgxwInitializeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    ExInitializeWorkItem(&Adapter->DisplayFlipWorkItem,
                         AgxwDisplayFlipWorker, Adapter);
    Adapter->DisplayVsyncTimer = NULL;
    ExInitializeRundownProtection(&Adapter->DisplayVsyncRundown);
    (VOID)InterlockedExchange(
        &Adapter->DisplayVsyncRundownCompleted, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncPeriod100ns, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncRefreshMilliHz, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayVsyncCallbackCount, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayVsyncNotifyCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipPublicationGate,
        AGXW_DISPLAY_PUBLICATION_CLOSED);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutMode, AGXW_DISPLAY_SCANOUT_OFFLINE);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutInterfaceReferenced, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCallbackRegistered, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayPowerWakeTransition, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayCompletionOverflow, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayScanoutMapCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutPresentAttemptCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutPresentSubmittedCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutPresentUncertainCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCompletionCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCompletionCompletedCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCompletionAbandonedCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutRetirementCount, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionEnqueueSequence, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionDequeueSequence, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDisplayedAddress, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayFlipGeneration, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDequeuedGeneration, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipCompletedGeneration, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipLastStatus,
                              (LONG)STATUS_DEVICE_NOT_READY);
    (VOID)InterlockedExchange(&Adapter->DisplayGetOrMapAttemptCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayGetOrMapLastStatus,
                              (LONG)STATUS_NOT_SUPPORTED);
    (VOID)InterlockedExchange(&Adapter->DisplayGetOrMapLastStage,
                              AGXW_DISPLAY_GET_OR_MAP_STAGE_NONE);
    (VOID)InterlockedExchange(&Adapter->DisplayMapScanoutAttemptCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayMapScanoutLastStatus,
                              (LONG)STATUS_NOT_SUPPORTED);
    (VOID)InterlockedExchange(&Adapter->DisplayMapScanoutLastStage,
                              AGXW_DISPLAY_MAP_SCANOUT_STAGE_NONE);
}

NTSTATUS AgxwStartDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    QUERY_INTERFACE query;
    struct apple_display_scanout_caps_v3 observed_caps;
    NTSTATUS status = STATUS_SUCCESS;
    uint64_t active_frame_period_ns;
    uint64_t frame_period_delta_ns;
    uint64_t surface_bytes;
    SIZE_T reference_capacity;
    ULONG index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* A PnP Stop keeps the adapter and this rundown object alive. Only
     * RemoveDevice completes rundown, so warm Start cannot reinitialize it. */
    if (InterlockedCompareExchange(
            &Adapter->DisplayVsyncRundownCompleted, 0, 0) != 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Adapter->Display.ActiveVsyncPeriod100ns == 0u ||
        Adapter->Display.ActiveRefreshMilliHz == 0u ||
        Adapter->Display.ActiveRefreshHz == 0u) {
        return STATUS_GRAPHICS_INVALID_FREQUENCY;
    }
    /* ActiveVsyncPeriod100ns is a 32-bit WDDM timer interval, so promoting
     * before multiplication makes the 100 ns -> ns conversion overflow-safe.
     * DCPEP retains the more precise integer-nanosecond 1/rate period. */
    active_frame_period_ns =
        (uint64_t)Adapter->Display.ActiveVsyncPeriod100ns * UINT64_C(100);
    if (Adapter->DisplayVsyncTimer == NULL) {
        Adapter->DisplayVsyncTimer = ExAllocateTimer(
            AgxwDisplayVsyncTimerCallback, Adapter,
            EX_TIMER_HIGH_RESOLUTION);
        if (Adapter->DisplayVsyncTimer == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayVsyncPeriod100ns,
        (LONG)Adapter->Display.ActiveVsyncPeriod100ns);
    (VOID)InterlockedExchange(
        &Adapter->DisplayVsyncRefreshMilliHz,
        (LONG)Adapter->Display.ActiveRefreshMilliHz);
    if (!Adapter->Display.DcpTakeoverActive) {
        /* Explicit POST-only diagnostic mode. Once DCP takeover is active,
         * failure to negotiate exact v3 retirement is fatal. */
        (VOID)InterlockedExchange(
            &Adapter->DisplayScanoutMode,
            AGXW_DISPLAY_SCANOUT_DIAGNOSTIC_CPU);
        goto OpenPublication;
    }

    RtlZeroMemory(&query, sizeof(query));
    RtlZeroMemory(&Adapter->DisplayScanoutInterface,
                  sizeof(Adapter->DisplayScanoutInterface));
    query.InterfaceType = &AgxwDisplayGpuInterfaceV3Guid;
    query.Size = sizeof(Adapter->DisplayScanoutInterface);
    query.Version = APPLE_DISPLAY_GPU_INTERFACE_VERSION_3;
    query.Interface = (PINTERFACE)&Adapter->DisplayScanoutInterface;
    status = AppleDisplayLibraryQueryInterface(&Adapter->Display, &query);
    if (!NT_SUCCESS(status)) {
        goto DirectFailure;
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutInterfaceReferenced, 1);
    if (Adapter->DisplayScanoutInterface.InterfaceHeader.Size !=
            sizeof(Adapter->DisplayScanoutInterface) ||
        Adapter->DisplayScanoutInterface.InterfaceHeader.Version !=
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_3 ||
        Adapter->DisplayScanoutInterface.QueryScanoutCaps == NULL ||
        Adapter->DisplayScanoutInterface.MapScanout == NULL ||
        Adapter->DisplayScanoutInterface.PresentScanout == NULL ||
        Adapter->DisplayScanoutInterface.UnmapScanout == NULL ||
        Adapter->DisplayScanoutInterface.RegisterPresentCompletion == NULL ||
        Adapter->DisplayScanoutInterface.QuerySurfaceRetired == NULL) {
        status = STATUS_REVISION_MISMATCH;
        goto DirectFailure;
    }
    status = Adapter->DisplayScanoutInterface.QueryScanoutCaps(
        Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
        &Adapter->DisplayScanoutCaps);
    if (!NT_SUCCESS(status)) {
        goto DirectFailure;
    }
    if (Adapter->DisplayScanoutCaps.version !=
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_3 ||
        Adapter->DisplayScanoutCaps.width == 0u ||
        Adapter->DisplayScanoutCaps.height == 0u ||
        Adapter->DisplayScanoutCaps.stride !=
            Adapter->DisplayScanoutCaps.width * 4u ||
        Adapter->DisplayScanoutCaps.format != APPLE_DISPLAY_FMT_BGRA8888 ||
        Adapter->DisplayScanoutCaps.dart_page_size !=
            AGXW_DISPLAY_NATIVE_PAGE_SIZE ||
        Adapter->DisplayScanoutCaps.max_outstanding_presents <
            AGXW_DISPLAY_MAX_OUTSTANDING_PRESENTS) {
        status = STATUS_GRAPHICS_DRIVER_MISMATCH;
        goto DirectFailure;
    }
    frame_period_delta_ns =
        Adapter->DisplayScanoutCaps.frame_period_ns > active_frame_period_ns
            ? Adapter->DisplayScanoutCaps.frame_period_ns -
                  active_frame_period_ns
            : active_frame_period_ns -
                  Adapter->DisplayScanoutCaps.frame_period_ns;
    /* A 100 ns timer interval can represent an exact nanosecond period only
     * to the nearest 100 ns. Require both drivers to describe the same
     * rounded period; 60 Hz and 120 Hz are each 33 ns from that boundary. */
    if (Adapter->DisplayScanoutCaps.frame_period_ns == 0u ||
        frame_period_delta_ns > UINT64_C(50)) {
        status = STATUS_GRAPHICS_DRIVER_MISMATCH;
        goto DirectFailure;
    }
    if (Adapter->DisplayScanoutCaps.completion_source ==
            APPLE_DISPLAY_COMPLETION_NONE &&
        Adapter->DisplayScanoutCaps.retirement_model ==
            APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER) {
        /* A coherent v3 no-completion reply is not a driver-version
         * mismatch. It means direct multi-buffer retirement is unavailable
         * in this firmware epoch. Drop the interface reference before
         * opening publication, retain the observed caps for live diagnostics,
         * and use the already-owned inherited framebuffer as a single stable
         * scanout target. GPU rendering remains native; only the final
         * display transfer is a CPU copy. */
        observed_caps = Adapter->DisplayScanoutCaps;
        AgxwDisplayDereferenceV3(Adapter);
        Adapter->DisplayScanoutCaps = observed_caps;
        (VOID)InterlockedExchange(
            &Adapter->DisplayScanoutMode,
            AGXW_DISPLAY_SCANOUT_DIAGNOSTIC_CPU);
        goto OpenPublication;
    }
    if ((Adapter->DisplayScanoutCaps.completion_source !=
             APPLE_DISPLAY_COMPLETION_DCPEP_D589 &&
         Adapter->DisplayScanoutCaps.completion_source !=
             APPLE_DISPLAY_COMPLETION_DCPEP_POLLED &&
         Adapter->DisplayScanoutCaps.completion_source !=
             APPLE_DISPLAY_COMPLETION_IBOOT_SYNC) ||
        Adapter->DisplayScanoutCaps.retirement_model !=
            APPLE_DISPLAY_RETIREMENT_EXACT_SWAP) {
        /* Never accept a capability pair that promises retirement without a
         * completion source (or vice versa).  Either D589 carrier is a valid
         * source: the message and the retirement it proves are identical, and
         * the display side only reports POLLED after observing one. */
        status = STATUS_GRAPHICS_DRIVER_MISMATCH;
        goto DirectFailure;
    }
    surface_bytes = (uint64_t)Adapter->DisplayScanoutCaps.stride *
                    Adapter->DisplayScanoutCaps.height;
    if (surface_bytes == 0u ||
        surface_bytes > (uint64_t)MAXULONG_PTR -
                            (AGXW_DISPLAY_NATIVE_PAGE_SIZE - 1u)) {
        status = STATUS_INTEGER_OVERFLOW;
        goto DirectFailure;
    }
    reference_capacity = (SIZE_T)(
        (surface_bytes + AGXW_DISPLAY_NATIVE_PAGE_SIZE - 1u) /
        AGXW_DISPLAY_NATIVE_PAGE_SIZE);
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];

        surface->PhysicalReferences = ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            reference_capacity * sizeof(*surface->PhysicalReferences),
            AGXW_POOL_TAG);
        surface->PhysicalPages = ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            reference_capacity * sizeof(*surface->PhysicalPages),
            AGXW_POOL_TAG);
        if (surface->PhysicalReferences == NULL ||
            surface->PhysicalPages == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto DirectFailure;
        }
        surface->PhysicalReferenceCapacity = reference_capacity;
    }
    status = Adapter->DisplayScanoutInterface.RegisterPresentCompletion(
        Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
        AgxwDisplayPresentCompletion, Adapter);
    if (!NT_SUCCESS(status)) {
        goto DirectFailure;
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutCallbackRegistered, 1);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutMode, AGXW_DISPLAY_SCANOUT_DIRECT_V3);

OpenPublication:
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDisplayedAddress,
        Adapter->Display.PostDisplayInfo.PhysicAddress.QuadPart);
    (VOID)InterlockedExchange(
        &Adapter->DisplayPowerWakeTransition, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipLastStatus,
                              (LONG)STATUS_SUCCESS);
    /* VSync is armed only after dxgkrnl explicitly enables the interrupt. */
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipPublicationGate, 0);
    KeMemoryBarrier();
    return STATUS_SUCCESS;

DirectFailure:
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        AgxwDisplayFreeSurfaceStorage(
            &Adapter->DisplayScanoutSurfaces[index]);
    }
    AgxwDisplayDereferenceV3(Adapter);
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutMode, AGXW_DISPLAY_SCANOUT_POISONED);
    return status;
}

NTSTATUS AgxwQuiesceDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG attempt;
    ULONG index;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    if (Adapter->DisplayVsyncTimer != NULL) {
        (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
    }
    /* Do not wait for the periodic DPC here.  StopDevice is invoked under
     * dxgkrnl synchronization, while a DPC that already passed the enabled
     * check can be waiting in DxgkCbSynchronizeExecution.  Waiting for its
     * rundown here deadlocks PnP disable.  The adapter remains allocated and
     * poisoned across the retained stop; RemoveDevice performs the final
     * rundown wait after StopDevice has returned to dxgkrnl. */
    (VOID)InterlockedOr(
        &Adapter->DisplayFlipPublicationGate,
        AGXW_DISPLAY_PUBLICATION_CLOSED);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
    for (attempt = 0u; attempt < AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS;
         attempt++) {
        if ((InterlockedCompareExchange(
                 &Adapter->DisplayFlipPublicationGate, 0, 0) &
             AGXW_DISPLAY_PUBLICATION_COUNT_MASK) == 0) {
            break;
        }
        {
            LARGE_INTEGER interval;

            interval.QuadPart =
                -(LONGLONG)AGXW_DISPLAY_FLIP_DRAIN_MS * 10000;
            (VOID)KeDelayExecutionThread(
                KernelMode, FALSE, &interval);
        }
    }
    if (attempt == AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS) {
        return STATUS_DEVICE_BUSY;
    }

    /* A child-D0 transaction may own the immutable slot snapshot while Stop
     * closes publication.  It observes Stopping/Poisoned and leaves the gate
     * closed; wait for that ownership to drain before releasing any slot. */
    for (attempt = 0u; attempt < AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS;
         attempt++) {
        LARGE_INTEGER interval;

        if (InterlockedCompareExchange(
                &Adapter->DisplayPowerWakeTransition, 0, 0) == 0) {
            break;
        }
        interval.QuadPart =
            -(LONGLONG)AGXW_DISPLAY_FLIP_DRAIN_MS * 10000;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
    if (attempt == AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS) {
        return STATUS_DEVICE_BUSY;
    }

    if (InterlockedCompareExchange(
            &Adapter->DisplayScanoutMode, 0, 0) ==
        AGXW_DISPLAY_SCANOUT_DIRECT_V3) {
        /* Phase one closes Map/Present and establishes the physical D3 +
         * RTKit barrier that resolves even transport-uncertain swaps. */
        status = AppleDisplayLibraryBeginScanoutQuiesce(&Adapter->Display);
        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    for (attempt = 0u; attempt < AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS;
         attempt++) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipWorkQueued, 0, 0) == 0) {
            break;
        }
        {
            LARGE_INTEGER interval;

            interval.QuadPart =
                -(LONGLONG)AGXW_DISPLAY_FLIP_DRAIN_MS * 10000;
            (VOID)KeDelayExecutionThread(
                KernelMode, FALSE, &interval);
        }
    }
    if (attempt == AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS) {
        return STATUS_DEVICE_BUSY;
    }

    /* Any FIFO entry left after the poisoned worker stopped was never
     * presented. Return its DIRQL acquisition reference exactly once. */
    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];
        AGXW_DISPLAY_ALLOCATION_VIEW view;

        if (InterlockedCompareExchange(&slot->Busy, 0, 0) == 0) {
            continue;
        }
        view = slot->View;
        AgxwDisplayReleaseFlipSlot(slot);
        if (view.Allocation != NULL) {
            AgxwDereferenceDisplayAllocation(Adapter, view.Allocation);
        }
    }

    if (InterlockedCompareExchange(
            &Adapter->DisplayScanoutMode, 0, 0) ==
        AGXW_DISPLAY_SCANOUT_DIRECT_V3) {
        for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT;
             index++) {
            PAGXW_DISPLAY_SCANOUT_SURFACE surface =
                &Adapter->DisplayScanoutSurfaces[index];
            uint32_t retired = 0u;

            if (!surface->InUse) {
                continue;
            }
            if (surface->CleanupOnly) {
                /* A partial Map returned a cleanup-only handle that was never
                 * tracked or presentable. The quiesce barrier authorizes its
                 * paired-DART rollback without QuerySurfaceRetired. */
                retired = 1u;
            } else {
                status =
                    Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                        Adapter->DisplayScanoutInterface.InterfaceHeader
                            .Context,
                        surface->Handle, &retired);
                if (!NT_SUCCESS(status) || retired == 0u) {
                    return NT_SUCCESS(status) ? STATUS_DEVICE_BUSY : status;
                }
            }
            status = Adapter->DisplayScanoutInterface.UnmapScanout(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                surface->Handle);
            if (!NT_SUCCESS(status)) {
                return status;
            }
            (VOID)InterlockedIncrement(
                &Adapter->DisplayScanoutRetirementCount);
            AgxwDisplayReleaseSurfacePages(Adapter, surface);
        }
        RtlZeroMemory(&Adapter->DisplayPendingPresent,
                      sizeof(Adapter->DisplayPendingPresent));
        if (InterlockedExchange(
                &Adapter->DisplayScanoutCallbackRegistered, 0) != 0) {
            status =
                Adapter->DisplayScanoutInterface.RegisterPresentCompletion(
                    Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                    NULL, NULL);
            if (!NT_SUCCESS(status)) {
                (VOID)InterlockedExchange(
                    &Adapter->DisplayScanoutCallbackRegistered, 1);
                return status;
            }
        }
        AgxwDisplayDereferenceV3(Adapter);
    }
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        AgxwDisplayFreeSurfaceStorage(
            &Adapter->DisplayScanoutSurfaces[index]);
    }
    for (index = 0u; index < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; index++) {
        AgxwDisplayReleaseCompletionSlot(
            &Adapter->DisplayCompletionSlots[index]);
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutMode, AGXW_DISPLAY_SCANOUT_OFFLINE);
    return STATUS_SUCCESS;
}

VOID AgxwFinalizeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    PEX_TIMER timer;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    timer = Adapter->DisplayVsyncTimer;
    Adapter->DisplayVsyncTimer = NULL;
    if (timer != NULL) {
        /* Remove runs after retained Stop has returned to dxgkrnl, so waiting
         * for a callback already inside the synchronization boundary is safe. */
        (VOID)ExDeleteTimer(timer, TRUE, TRUE, NULL);
    }
    if (InterlockedCompareExchange(
            &Adapter->DisplayVsyncRundownCompleted, 1, 0) == 0) {
        ExWaitForRundownProtectionRelease(
            &Adapter->DisplayVsyncRundown);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwCopyDisplayAllocationToFrameBuffer(
    PAGXW_ADAPTER Adapter,
    const AGXW_DISPLAY_ALLOCATION_VIEW *View,
    PHYSICAL_ADDRESS PrimaryAddress)
{
    uint64_t required;
    NTSTATUS status = STATUS_SUCCESS;

    if (Adapter == NULL || View == NULL || View->Allocation == NULL ||
        PrimaryAddress.QuadPart < 0 ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    ExAcquireFastMutex(&Adapter->Display.DcpRuntimeLock);
    if (Adapter->Stopping || !Adapter->DisplayStarted ||
        !Adapter->Display.Started || Adapter->Display.FrameBuffer.base == NULL ||
        Adapter->Display.FrameBuffer.width != View->Width ||
        Adapter->Display.FrameBuffer.height != View->Height ||
        (View->Format != D3DDDIFMT_A8R8G8B8 &&
         View->Format != D3DDDIFMT_X8R8G8B8)) {
        /* X8R8G8B8 and A8R8G8B8 are byte-identical BGRA for a scanout blit;
         * accept both so a DMM-canonicalized X8R8G8B8 primary (see the widened
         * AppleDisplaySourceModeMatches) is copied instead of freezing the
         * display. */
        status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        goto Exit;
    }
    required = (uint64_t)Adapter->Display.FrameBuffer.stride *
               Adapter->Display.FrameBuffer.height;
    if (required == 0u || required > View->Size ||
        required > (uint64_t)MAXULONG_PTR) {
        status = STATUS_INVALID_BUFFER_SIZE;
        goto Exit;
    }
    if (!AgxwCopyApertureAllocationToBufferLocked(
            Adapter, View->Allocation,
            (uint64_t)PrimaryAddress.QuadPart,
            Adapter->Display.FrameBuffer.base, (SIZE_T)required)) {
        status = (NTSTATUS)InterlockedCompareExchange(
            &Adapter->DisplayCompatibilityCopyLastStatus, 0, 0);
        if (NT_SUCCESS(status) || status == STATUS_PENDING)
            status = STATUS_DEVICE_NOT_READY;
        goto Exit;
    }

Exit:
    ExReleaseFastMutex(&Adapter->Display.DcpRuntimeLock);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    return status;
}

typedef struct _AGXW_DISPLAY_VSYNC_NOTIFY {
    PAGXW_ADAPTER Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    BOOLEAN Notified;
} AGXW_DISPLAY_VSYNC_NOTIFY, *PAGXW_DISPLAY_VSYNC_NOTIFY;

static BOOLEAN AgxwDisplayNotifyVsyncSynchronized(_In_ PVOID Context)
{
    PAGXW_DISPLAY_VSYNC_NOTIFY notify =
        (PAGXW_DISPLAY_VSYNC_NOTIFY)Context;

    if (notify == NULL || notify->Adapter == NULL ||
        notify->Adapter->DxgkInterface.DxgkCbNotifyInterrupt == NULL ||
        notify->Adapter->DxgkInterface.DxgkCbQueueDpc == NULL) {
        return FALSE;
    }
    notify->Adapter->DxgkInterface.DxgkCbNotifyInterrupt(
        notify->Adapter->DxgkInterface.DeviceHandle, &notify->Data);
    (void)AgxwCompletionQueueDpc(notify->Adapter);
    notify->Notified = TRUE;
    return TRUE;
}

static VOID AgxwDisplayVsyncTimerCallback(
    _In_ PEX_TIMER Timer, _In_opt_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_DISPLAY_VSYNC_NOTIFY notify;
    BOOLEAN callbackResult = FALSE;

    AGXW_UNUSED(Timer);
    if (adapter == NULL ||
        !ExAcquireRundownProtection(&adapter->DisplayVsyncRundown)) {
        return;
    }
    (VOID)InterlockedIncrement64(&adapter->DisplayVsyncCallbackCount);
    if (InterlockedCompareExchange(
            &adapter->DisplayVsyncEnabled, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &adapter->DisplayFlipPoisoned, 0, 0) != 0 ||
        !adapter->DisplayStarted || !adapter->Started ||
        adapter->DxgkInterfaceSize < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbSynchronizeExecution) ||
        adapter->DxgkInterface.DxgkCbSynchronizeExecution == NULL ||
        adapter->DxgkInterface.DxgkCbNotifyInterrupt == NULL ||
        adapter->DxgkInterface.DxgkCbQueueDpc == NULL) {
        ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
        return;
    }
    RtlZeroMemory(&notify, sizeof(notify));
    notify.Adapter = adapter;
    notify.Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
    notify.Data.CrtcVsync.VidPnTargetId =
        APPLE_DISPLAY_VIDPN_TARGET_ID;
    notify.Data.CrtcVsync.PhysicalAddress.QuadPart =
        InterlockedCompareExchange64(
            &adapter->DisplayFlipDisplayedAddress, 0, 0);
    (VOID)adapter->DxgkInterface.DxgkCbSynchronizeExecution(
        adapter->DxgkInterface.DeviceHandle,
        AgxwDisplayNotifyVsyncSynchronized, &notify, 0u,
        &callbackResult);
    if (notify.Notified) {
        (VOID)InterlockedIncrement64(&adapter->DisplayVsyncNotifyCount);
    }
    ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
}

_Use_decl_annotations_
NTSTATUS AgxwControlDisplayVsync(
    PAGXW_ADAPTER Adapter, DXGK_INTERRUPT_TYPE InterruptType,
    BOOLEAN EnableInterrupt)
{
    LONG period100ns;

    if (Adapter == NULL ||
        InterruptType != DXGK_INTERRUPT_CRTC_VSYNC) {
        return STATUS_NOT_IMPLEMENTED;
    }
    if (EnableInterrupt) {
        if (!Adapter->DisplayStarted ||
            InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncRundownCompleted, 0, 0) != 0 ||
            Adapter->DisplayVsyncTimer == NULL) {
            return STATUS_DEVICE_NOT_READY;
        }
        period100ns = InterlockedCompareExchange(
            &Adapter->DisplayVsyncPeriod100ns, 0, 0);
        if (period100ns <= 0) {
            return STATUS_GRAPHICS_INVALID_FREQUENCY;
        }
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 1);
        (VOID)ExSetTimer(Adapter->DisplayVsyncTimer,
                         -(LONGLONG)period100ns,
                         (LONGLONG)period100ns, NULL);
    } else {
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
        if (Adapter->DisplayVsyncTimer != NULL) {
            (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS AgxwGetScanLine(
    const HANDLE hAdapter, DXGKARG_GETSCANLINE *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Args == NULL ||
        Args->VidPnTargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * DCP exposes completed swaps but no raster scan counter or periodic
     * hardware vblank edge.  Do not invent a scan position from wall-clock
     * time: it would have no phase relationship with the panel.  The working
     * UTM/virtio full-WDDM implementation uses the same representation for a
     * scanout engine without a per-line model: always in vblank, line zero.
     * This tells legacy present-statistics callers that there is no active
     * scan interval to wait out.  The independently synchronized CRTC_VSYNC
     * timer remains the source of WDDM refresh notifications.
     *
     * Target dxgkrnl also requires GetScanLine and ControlInterrupt to be
     * registered as an all-or-neither pair.  Keeping this callback next to
     * AgxwControlDisplayVsync makes that display contract explicit.
     */
    Args->InVerticalBlank = TRUE;
    Args->ScanLine = 0u;
    return STATUS_SUCCESS;
}

static PAGXW_DISPLAY_FLIP_SLOT AgxwDisplayTakeNextFlip(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_FLIP_SLOT oldest = NULL;
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];

        if (InterlockedCompareExchange(&slot->Busy, 0, 0) == 0 ||
            InterlockedCompareExchange(&slot->Ready, 0, 0) !=
                AGXW_DISPLAY_FLIP_READY ||
            slot->Generation == 0u) {
            continue;
        }
        if (oldest == NULL || slot->Generation < oldest->Generation) {
            oldest = slot;
        }
    }
    return oldest;
}

static PAGXW_DISPLAY_COMPLETION_SLOT AgxwDisplayTakeNextCompletion(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_COMPLETION_SLOT oldest = NULL;
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_COMPLETION_SLOT slot =
            &Adapter->DisplayCompletionSlots[index];

        if (InterlockedCompareExchange(&slot->Busy, 0, 0) == 0 ||
            slot->Sequence == 0u) {
            continue;
        }
        if (oldest == NULL || slot->Sequence < oldest->Sequence) {
            oldest = slot;
        }
    }
    if (oldest == NULL ||
        InterlockedCompareExchange(&oldest->Ready, 0, 0) == 0) {
        return NULL;
    }
    return oldest;
}

static BOOLEAN AgxwDisplayHasReadyFlip(_In_ PAGXW_ADAPTER Adapter)
{
    /* Deferred generations are ordered for child-D0 replay, but must not
     * prevent a newer READY SetAddress (which already returned SUCCESS) from
     * receiving its bounded inherited-framebuffer compatibility completion. */
    return AgxwDisplayTakeNextFlip(Adapter) != NULL;
}

static BOOLEAN AgxwDisplayHasReadyCompletion(_In_ PAGXW_ADAPTER Adapter)
{
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; index++) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayCompletionSlots[index].Ready, 0, 0) != 0) {
            return TRUE;
        }
    }
    return FALSE;
}

/* The v3 callback is nonpaged, reentrant, and lock-free. It never invokes the
 * interface; it only publishes one immutable event and asks dxgkrnl for the
 * ordinary adapter DPC, which in turn queues the PASSIVE worker. */
static VOID AgxwDisplayPresentCompletion(
    _In_opt_ PVOID Context,
    _In_ const struct apple_display_present_completion *Completion)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    PAGXW_DISPLAY_COMPLETION_SLOT slot;

    if (adapter == NULL || Completion == NULL) {
        return;
    }
    slot = AgxwDisplayReserveCompletionSlot(adapter);
    if (slot == NULL) {
        (VOID)InterlockedExchange(&adapter->DisplayCompletionOverflow, 1);
        (VOID)InterlockedExchange(&adapter->DisplayFlipPoisoned, 1);
        return;
    }
    slot->Sequence = (ULONG64)InterlockedIncrement64(
        &adapter->DisplayCompletionEnqueueSequence);
    slot->Completion = *Completion;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, AGXW_DISPLAY_FLIP_READY);
    (void)AgxwCompletionQueueDpc(adapter);
}

static NTSTATUS AgxwDisplayEvictRetiredSurface(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Outptr_ PAGXW_DISPLAY_SCANOUT_SURFACE *SurfaceOut)
{
    PAGXW_DISPLAY_SCANOUT_SURFACE oldest = NULL;
    ULONG index;

    *SurfaceOut = NULL;
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];

        if (!surface->InUse) {
            *SurfaceOut = surface;
            return STATUS_SUCCESS;
        }
        if (InterlockedCompareExchange(
                &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
            Adapter->DisplayPendingPresent.Surface == surface) {
            continue;
        }
        if (oldest == NULL ||
            surface->LastUseGeneration < oldest->LastUseGeneration) {
            oldest = surface;
        }
    }
    while (oldest != NULL) {
        uint32_t retired = 0u;
        NTSTATUS status;

        if (oldest->CleanupOnly) {
            retired = 1u;
        } else {
            status = Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                oldest->Handle, &retired);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
        if (retired != 0u) {
            status = Adapter->DisplayScanoutInterface.UnmapScanout(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                oldest->Handle);
            if (!NT_SUCCESS(status)) {
                return status;
            }
            (VOID)InterlockedIncrement(
                &Adapter->DisplayScanoutRetirementCount);
            AgxwDisplayReleaseSurfacePages(Adapter, oldest);
            *SurfaceOut = oldest;
            return STATUS_SUCCESS;
        }
        /* Exact retirement refused the least-recently-used surface. Search
         * the remaining cache entries without ever unmapping an active one. */
        {
            PAGXW_DISPLAY_SCANOUT_SURFACE next = NULL;

            for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT;
                 index++) {
                PAGXW_DISPLAY_SCANOUT_SURFACE candidate =
                    &Adapter->DisplayScanoutSurfaces[index];

                if (!candidate->InUse || candidate == oldest ||
                    (InterlockedCompareExchange(
                         &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
                     Adapter->DisplayPendingPresent.Surface == candidate) ||
                    candidate->LastUseGeneration <=
                        oldest->LastUseGeneration) {
                    continue;
                }
                if (next == NULL || candidate->LastUseGeneration <
                                        next->LastUseGeneration) {
                    next = candidate;
                }
            }
            oldest = next;
        }
    }
    return STATUS_DEVICE_BUSY;
}

static NTSTATUS AgxwDisplayGetOrMapResult(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ NTSTATUS Status,
    _In_ enum agxw_display_get_or_map_stage Stage)
{
    (VOID)InterlockedExchange(
        &Adapter->DisplayGetOrMapLastStage, (LONG)Stage);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Adapter->DisplayGetOrMapLastStatus, (LONG)Status);
    return Status;
}

static VOID AgxwDisplayMapScanoutResult(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ NTSTATUS Status,
    _In_ enum agxw_display_map_scanout_stage Stage)
{
    (VOID)InterlockedExchange(
        &Adapter->DisplayMapScanoutLastStage, (LONG)Stage);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Adapter->DisplayMapScanoutLastStatus, (LONG)Status);
}

static NTSTATUS AgxwDisplayGetOrMapSurface(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DISPLAY_ALLOCATION_VIEW View,
    _In_ PHYSICAL_ADDRESS PrimaryAddress,
    _In_ ULONG64 Generation,
    _Outptr_ PAGXW_DISPLAY_SCANOUT_SURFACE *SurfaceOut)
{
    PAGXW_DISPLAY_SCANOUT_SURFACE surface;
    uint64_t length;
    SIZE_T reference_count = 0u;
    SIZE_T index;
    NTSTATUS status;

    *SurfaceOut = NULL;
    (VOID)InterlockedIncrement(&Adapter->DisplayGetOrMapAttemptCount);
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING, AGXW_DISPLAY_GET_OR_MAP_STAGE_ENTRY);
    length = (uint64_t)Adapter->DisplayScanoutCaps.stride *
             Adapter->DisplayScanoutCaps.height;
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING,
        AGXW_DISPLAY_GET_OR_MAP_STAGE_VALIDATE_VIEW);
    if (PrimaryAddress.QuadPart < 0 ||
        View->Width != Adapter->DisplayScanoutCaps.width ||
        View->Height != Adapter->DisplayScanoutCaps.height ||
        (View->Format != D3DDDIFMT_A8R8G8B8 &&
         View->Format != D3DDDIFMT_X8R8G8B8) ||
        length == 0u || length > View->Size) {
        return AgxwDisplayGetOrMapResult(
            Adapter, STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE,
            AGXW_DISPLAY_GET_OR_MAP_STAGE_VALIDATE_VIEW);
    }
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        surface = &Adapter->DisplayScanoutSurfaces[index];
        if (surface->InUse && !surface->CleanupOnly &&
            surface->Allocation == View->Allocation &&
            surface->PrimaryAddress.QuadPart == PrimaryAddress.QuadPart) {
            surface->LastUseGeneration = Generation;
            /* A cache hit skips MapScanout, which is the point -- but a
             * fallback-backed surface is scanned out of driver-owned pages
             * that only got the primary's contents at map time.  Without this
             * the panel would keep showing the frame that was current when the
             * surface was first mapped. */
            if (surface->FallbackBacked) {
                NTSTATUS resync = AgxwResyncDisplayFallbackBacking(
                    Adapter, surface->Allocation);
                (VOID)InterlockedIncrement(
                    &Adapter->DisplayFallbackResyncCount);
                if (!NT_SUCCESS(resync)) {
                    (VOID)InterlockedIncrement(
                        &Adapter->DisplayFallbackResyncFailures);
                    return AgxwDisplayGetOrMapResult(
                        Adapter, resync,
                        AGXW_DISPLAY_GET_OR_MAP_STAGE_CACHE_HIT);
                }
            }
            *SurfaceOut = surface;
            return AgxwDisplayGetOrMapResult(
                Adapter, STATUS_SUCCESS,
                AGXW_DISPLAY_GET_OR_MAP_STAGE_CACHE_HIT);
        }
    }
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING, AGXW_DISPLAY_GET_OR_MAP_STAGE_EVICT);
    status = AgxwDisplayEvictRetiredSurface(Adapter, &surface);
    if (!NT_SUCCESS(status)) {
        return AgxwDisplayGetOrMapResult(
            Adapter, status, AGXW_DISPLAY_GET_OR_MAP_STAGE_EVICT);
    }
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING,
        AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES);
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    status = AgxwReferenceDisplayPhysicalPagesLocked(
        Adapter, View->Allocation, (uint64_t)PrimaryAddress.QuadPart,
        (SIZE_T)length, surface->PhysicalReferences,
        surface->PhysicalReferenceCapacity, &reference_count);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(status)) {
        return AgxwDisplayGetOrMapResult(
            Adapter, status,
            AGXW_DISPLAY_GET_OR_MAP_STAGE_REFERENCE_PAGES);
    }
    surface->PhysicalReferenceCount = reference_count;
    surface->FallbackBacked = FALSE;
    for (index = 0u; index < reference_count; index++) {
        surface->PhysicalPages[index] =
            surface->PhysicalReferences[index].PhysicalAddress;
        if (surface->PhysicalReferences[index].Fallback != 0u)
            surface->FallbackBacked = TRUE;
    }
    (VOID)AgxwDisplayGetOrMapResult(
        Adapter, STATUS_PENDING,
        AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT);
    (VOID)InterlockedIncrement(&Adapter->DisplayMapScanoutAttemptCount);
    AgxwDisplayMapScanoutResult(
        Adapter, STATUS_PENDING, AGXW_DISPLAY_MAP_SCANOUT_STAGE_CALL);
    status = Adapter->DisplayScanoutInterface.MapScanout(
        Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
        surface->PhysicalPages, (uint32_t)reference_count,
        View->Width, View->Height, Adapter->DisplayScanoutCaps.stride,
        APPLE_DISPLAY_FMT_BGRA8888, &surface->Handle, &surface->Dva);
    AgxwDisplayMapScanoutResult(
        Adapter, status,
        NT_SUCCESS(status)
            ? AGXW_DISPLAY_MAP_SCANOUT_STAGE_COMPLETE
            : (surface->Handle != NULL
                   ? AGXW_DISPLAY_MAP_SCANOUT_STAGE_CLEANUP_ONLY
                   : AGXW_DISPLAY_MAP_SCANOUT_STAGE_RETURNED));
    if (!NT_SUCCESS(status) && surface->Handle == NULL) {
        AgxwDisplayReleaseSurfacePages(Adapter, surface);
        return AgxwDisplayGetOrMapResult(
            Adapter, status, AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT);
    }
    surface->InUse = TRUE;
    surface->CleanupOnly = !NT_SUCCESS(status);
    surface->Allocation = View->Allocation;
    surface->PrimaryAddress = PrimaryAddress;
    surface->Size = length;
    surface->Width = View->Width;
    surface->Height = View->Height;
    surface->Stride = Adapter->DisplayScanoutCaps.stride;
    surface->Format = View->Format;
    surface->LastUseGeneration = Generation;
    View->Allocation = NULL; /* transfer the DIRQL allocation reference */
    if (!NT_SUCCESS(status)) {
        return AgxwDisplayGetOrMapResult(
            Adapter, status, AGXW_DISPLAY_GET_OR_MAP_STAGE_MAP_SCANOUT);
    }
    (VOID)InterlockedIncrement(&Adapter->DisplayScanoutMapCount);
    *SurfaceOut = surface;
    return AgxwDisplayGetOrMapResult(
        Adapter, STATUS_SUCCESS, AGXW_DISPLAY_GET_OR_MAP_STAGE_COMPLETE);
}

static BOOLEAN AgxwDisplayDrainOneCompletion(_Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_COMPLETION_SLOT slot =
        AgxwDisplayTakeNextCompletion(Adapter);

    if (slot == NULL) {
        return FALSE;
    }
    if (InterlockedCompareExchange(
            &Adapter->DisplayPendingPresent.InUse, 0, 0) == 0 ||
        Adapter->DisplayPendingPresent.SwapId !=
            slot->Completion.swap_id) {
        /* An uncorrelated terminal event must never release any surface. */
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
        (VOID)InterlockedExchange(
            &Adapter->DisplayFlipLastStatus,
            (LONG)STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE);
    } else if (slot->Completion.status ==
               APPLE_DISPLAY_PRESENT_COMPLETED) {
        LONG64 completedGeneration = InterlockedCompareExchange64(
            &Adapter->DisplayFlipCompletedGeneration, 0, 0);

        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCount);
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCompletedCount);
        if ((LONG64)Adapter->DisplayPendingPresent.Generation >
            completedGeneration) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipCompletedGeneration,
                (LONG64)Adapter->DisplayPendingPresent.Generation);
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipDisplayedAddress,
                Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart);
        }
        (VOID)InterlockedExchange(
            &Adapter->DisplayPendingPresent.InUse, 0);
        RtlZeroMemory(&Adapter->DisplayPendingPresent,
                      sizeof(Adapter->DisplayPendingPresent));
    } else if (slot->Completion.status ==
               APPLE_DISPLAY_PRESENT_ABANDONED) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            Adapter->DisplayPendingPresent.Surface;
        AGXW_DISPLAY_ALLOCATION_VIEW compatibilityView;
        NTSTATUS compatibilityStatus;

        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCount);
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionAbandonedCount);
        /* A408 rejection is definitive: firmware will never produce D589 for
         * this swap.  SetAddress nevertheless already returned SUCCESS, so
         * finish that exact accepted generation through the inherited
         * framebuffer while the pending surface still retains the allocation
         * reference.  Do not synthesize a display-protocol completion; only
         * the successful bounded copy may advance the logical CRTC. */
        RtlZeroMemory(&compatibilityView, sizeof(compatibilityView));
        if (surface == NULL || !surface->InUse || surface->CleanupOnly ||
            surface->Allocation == NULL ||
            surface->PrimaryAddress.QuadPart !=
                Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart) {
            compatibilityStatus = STATUS_INVALID_DEVICE_STATE;
        } else {
            compatibilityView.Allocation = surface->Allocation;
            compatibilityView.Size = surface->Size;
            compatibilityView.Width = surface->Width;
            compatibilityView.Height = surface->Height;
            compatibilityView.Format = surface->Format;
            compatibilityStatus = AgxwCopyDisplayAllocationToFrameBuffer(
                Adapter, &compatibilityView,
                Adapter->DisplayPendingPresent.PrimaryAddress);
        }
        if (NT_SUCCESS(compatibilityStatus)) {
            LONG64 completedGeneration = InterlockedCompareExchange64(
                &Adapter->DisplayFlipCompletedGeneration, 0, 0);

            if ((LONG64)Adapter->DisplayPendingPresent.Generation >
                completedGeneration) {
                (VOID)InterlockedExchange64(
                    &Adapter->DisplayFlipCompletedGeneration,
                    (LONG64)Adapter->DisplayPendingPresent.Generation);
                (VOID)InterlockedExchange64(
                    &Adapter->DisplayFlipDisplayedAddress,
                    Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart);
            }
            (VOID)InterlockedExchange(
                &Adapter->DisplayFlipLastStatus, (LONG)STATUS_SUCCESS);
        } else {
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
            (VOID)InterlockedExchange(
                &Adapter->DisplayFlipLastStatus,
                (LONG)compatibilityStatus);
        }
        (VOID)InterlockedExchange(
            &Adapter->DisplayPendingPresent.InUse, 0);
        RtlZeroMemory(&Adapter->DisplayPendingPresent,
                      sizeof(Adapter->DisplayPendingPresent));
    } else {
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
        (VOID)InterlockedExchange(
            &Adapter->DisplayFlipLastStatus,
            (LONG)STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE);
    }
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionDequeueSequence, (LONG64)slot->Sequence);
    AgxwDisplayReleaseCompletionSlot(slot);
    return TRUE;
}

/* A successful child D0 makes only the newest accepted SetAddress relevant
 * to physical scanout.  Older generations may already have advanced the
 * logical CRTC through the inherited compatibility copy; replaying them on
 * DCP would visibly regress the desktop and the completion generation.  The
 * PASSIVE worker is the sole consumer, so it can retire those FIFO references
 * exactly once while leaving their cached surfaces for ordinary exact
 * retirement. */
static VOID AgxwDisplayCoalescePowerWake(_Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_FLIP_SLOT newest = NULL;
    ULONG64 newestGeneration = 0u;
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];
        LONG state = InterlockedCompareExchange(&slot->Ready, 0, 0);

        if (InterlockedCompareExchange(&slot->Busy, 0, 0) == 0 ||
            slot->Generation == 0u ||
            (state != AGXW_DISPLAY_FLIP_READY &&
             state != AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED)) {
            continue;
        }
        if (newest == NULL || slot->Generation > newestGeneration) {
            newest = slot;
            newestGeneration = slot->Generation;
        }
    }
    if (newest == NULL) {
        return;
    }
    for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
        PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];
        AGXW_DISPLAY_ALLOCATION_VIEW view;
        LONG state;

        if (slot == newest ||
            InterlockedCompareExchange(&slot->Busy, 0, 0) == 0) {
            continue;
        }
        state = InterlockedCompareExchange(&slot->Ready, 0, 0);
        if (state != AGXW_DISPLAY_FLIP_READY &&
            state != AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED) {
            continue;
        }
        view = slot->View;
        AgxwDisplayReleaseFlipSlot(slot);
        if (view.Allocation != NULL) {
            AgxwDereferenceDisplayAllocation(Adapter, view.Allocation);
        }
    }
    (VOID)InterlockedExchange(
        &newest->Ready, AGXW_DISPLAY_FLIP_READY);
}

/* MapScanout transfers the SetAddress allocation reference into the cached
 * surface.  An occluded Present must keep both that cache ownership and one
 * independent FIFO ownership: otherwise Stop/Remove can either double-drop
 * the transferred reference or evict the only object that makes the retry
 * valid.  Cache-hit retries already arrive with the FIFO reference and do not
 * acquire another one. */
static BOOLEAN AgxwDisplayDeferOccludedFlip(
    _Inout_ PAGXW_ADAPTER Adapter,
    _Inout_ PAGXW_DISPLAY_FLIP_SLOT Slot,
    _Inout_ PAGXW_DISPLAY_ALLOCATION_VIEW View,
    _In_ PHYSICAL_ADDRESS PrimaryAddress,
    _In_ ULONG64 Generation,
    _In_ PAGXW_DISPLAY_SCANOUT_SURFACE Surface)
{
    AGXW_DISPLAY_ALLOCATION_VIEW retryView;

    if (Adapter == NULL || Slot == NULL || View == NULL ||
        Surface == NULL || !Surface->InUse || Surface->CleanupOnly ||
        Surface->Allocation == NULL) {
        return FALSE;
    }
    if (View->Allocation == NULL) {
        if (!AgxwReferenceDisplayAllocation(
                Adapter, Surface->Allocation, &retryView)) {
            return FALSE;
        }
        *View = retryView;
    }
    if (View->Allocation != Surface->Allocation ||
        View->Size != Surface->Size || View->Width != Surface->Width ||
        View->Height != Surface->Height || View->Format != Surface->Format ||
        PrimaryAddress.QuadPart != Surface->PrimaryAddress.QuadPart) {
        return FALSE;
    }

    Slot->View = *View;
    Slot->PrimaryAddress = PrimaryAddress;
    Slot->Generation = Generation;
    View->Allocation = NULL; /* transfer the one FIFO retry reference */
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Slot->Ready, AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED);
    return TRUE;
}

static VOID AgxwDisplayFlipWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return;
    }
    for (;;) {
        PAGXW_DISPLAY_FLIP_SLOT slot;
        AGXW_DISPLAY_ALLOCATION_VIEW view;
        PHYSICAL_ADDRESS address;
        ULONG64 generation;
        BOOLEAN deferred = FALSE;
        NTSTATUS status;

        while (AgxwDisplayDrainOneCompletion(adapter)) {
            /* Drain exact terminal events before starting another present. */
        }
        if (InterlockedCompareExchange(
                &adapter->DisplayFlipPoisoned, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &adapter->DisplayPowerWakeTransition, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &adapter->DisplayCompletionOverflow, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &adapter->DisplayPendingPresent.InUse, 0, 0) != 0) {
            break;
        }
        slot = AgxwDisplayTakeNextFlip(adapter);
        if (slot == NULL) {
            break;
        }
        view = slot->View;
        address = slot->PrimaryAddress;
        generation = slot->Generation;
        (VOID)InterlockedExchange64(
            &adapter->DisplayFlipDequeuedGeneration, (LONG64)generation);

        if (InterlockedCompareExchange(
                &adapter->DisplayScanoutMode, 0, 0) ==
            AGXW_DISPLAY_SCANOUT_DIAGNOSTIC_CPU) {
            status = AgxwCopyDisplayAllocationToFrameBuffer(
                adapter, &view, address);
            if (NT_SUCCESS(status)) {
                (VOID)InterlockedExchange64(
                    &adapter->DisplayFlipCompletedGeneration,
                    (LONG64)generation);
                (VOID)InterlockedExchange64(
                    &adapter->DisplayFlipDisplayedAddress,
                    address.QuadPart);
            }
        } else {
            PAGXW_DISPLAY_SCANOUT_SURFACE surface = NULL;
            uint32_t swap_id = 0u;

            status = AgxwDisplayGetOrMapSurface(
                adapter, &view, address, generation, &surface);
            if (NT_SUCCESS(status)) {
                (VOID)InterlockedIncrement(
                    &adapter->DisplayScanoutPresentAttemptCount);
                status = adapter->DisplayScanoutInterface.PresentScanout(
                    adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                    surface->Handle, &swap_id);
                if (swap_id != 0u) {
                    (VOID)InterlockedIncrement(
                        &adapter->DisplayScanoutPresentSubmittedCount);
                    if (!NT_SUCCESS(status)) {
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutPresentUncertainCount);
                    }
                    adapter->DisplayPendingPresent.SwapId = swap_id;
                    adapter->DisplayPendingPresent.Surface = surface;
                    adapter->DisplayPendingPresent.PrimaryAddress = address;
                    adapter->DisplayPendingPresent.Generation = generation;
                    KeMemoryBarrier();
                    (VOID)InterlockedExchange(
                        &adapter->DisplayPendingPresent.InUse, 1);
                    /*
                     * IBOOT_SYNC has no asynchronous completion to wait for.
                     * PresentScanout returned only after DCP acknowledged the
                     * surface change over a blocking EPIC command, so the
                     * present is already complete and must be retired here --
                     * the same thing the DIAGNOSTIC_CPU branch above does on a
                     * successful copy.
                     *
                     * Without this the CRTC stream never advances: the first
                     * flip is dequeued and never completed, dxgkrnl never
                     * retires it, no second SetVidPnSourceAddress is ever
                     * issued, and the panel holds whatever that one flip left.
                     * That is exactly the presents=1/1 completions=0 signature
                     * measured on 0.1.318.
                     */
                    if (NT_SUCCESS(status) &&
                        adapter->DisplayScanoutCaps.completion_source ==
                            APPLE_DISPLAY_COMPLETION_IBOOT_SYNC) {
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutCompletionCount);
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutCompletionCompletedCount);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayFlipCompletedGeneration,
                            (LONG64)generation);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayFlipDisplayedAddress,
                            address.QuadPart);
                        (VOID)InterlockedExchange(
                            &adapter->DisplayPendingPresent.InUse, 0);
                        RtlZeroMemory(&adapter->DisplayPendingPresent,
                                      sizeof(adapter->DisplayPendingPresent));
                    }
                } else if (NT_SUCCESS(status)) {
                    status = STATUS_DEVICE_PROTOCOL_ERROR;
                    (VOID)InterlockedExchange(
                        &adapter->DisplayFlipPoisoned, 1);
                } else if (status == STATUS_GRAPHICS_PRESENT_OCCLUDED &&
                           AgxwDisplayDeferOccludedFlip(
                               adapter, slot, &view, address, generation,
                               surface)) {
                    LONG64 completedGeneration =
                        InterlockedCompareExchange64(
                            &adapter->DisplayFlipCompletedGeneration, 0, 0);

                    /* SetAddress already returned SUCCESS.  While Windows
                     * intentionally keeps the child in D3, publish this one
                     * generation through the inherited framebuffer so the
                     * synchronized CRTC stream truthfully advances instead
                     * of timing out.  This is a bounded full-primary copy; it
                     * does not power the panel or consume the deferred direct
                     * present.  Child D0 must still retry the same slot so
                     * later CDD writes are scanned directly even if no new
                     * SetAddress arrives. */
                    if (completedGeneration < (LONG64)generation) {
                        AGXW_DISPLAY_ALLOCATION_VIEW compatibilityView =
                            slot->View;
                        NTSTATUS compatibilityStatus =
                            AgxwCopyDisplayAllocationToFrameBuffer(
                                adapter, &compatibilityView, address);

                        if (NT_SUCCESS(compatibilityStatus)) {
                            (VOID)InterlockedExchange64(
                                &adapter->DisplayFlipCompletedGeneration,
                                (LONG64)generation);
                            (VOID)InterlockedExchange64(
                                &adapter->DisplayFlipDisplayedAddress,
                                address.QuadPart);
                        }
                    }
                    deferred = TRUE;
                }
            }
        }
        (VOID)InterlockedExchange(
            &adapter->DisplayFlipLastStatus, (LONG)status);
        if (deferred) {
            /* DEFERRED_OCCLUDED is invisible to the ordinary queue helper,
             * but a later SetAddress is still runnable and needs its own
             * compatibility completion.  Keep draining READY generations;
             * successful child D0 drains this worker, coalesces the complete
             * slot set, and promotes only its newest exact generation. */
            continue;
        }
        AgxwDisplayReleaseFlipSlot(slot);
        if (view.Allocation != NULL) {
            AgxwDereferenceDisplayAllocation(adapter, view.Allocation);
        }
    }
    (VOID)InterlockedExchange(&adapter->DisplayFlipWorkQueued, 0);
    KeMemoryBarrier();
    /* Close the producer race around WorkQueued: a SetAddress/DPC that
     * published while this worker was active could not queue another item. */
    AgxwQueueDisplayFlipWorker(adapter);
}

VOID AgxwQueueDisplayFlipWorker(_Inout_ PAGXW_ADAPTER Adapter)
{
    BOOLEAN pending;

    if (Adapter == NULL || InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->DisplayPowerWakeTransition, 0, 0) != 0) {
        return;
    }
    pending = AgxwDisplayHasReadyCompletion(Adapter) ||
        (InterlockedCompareExchange(
             &Adapter->DisplayPendingPresent.InUse, 0, 0) == 0 &&
         AgxwDisplayHasReadyFlip(Adapter));
    if (pending && InterlockedCompareExchange(
            &Adapter->DisplayFlipWorkQueued, 1, 0) == 0) {
        KeMemoryBarrier();
        if (InterlockedCompareExchange(
                &Adapter->DisplayPowerWakeTransition, 0, 0) != 0) {
            /* Close the gate-vs-CAS race: Begin may have observed zero only
             * after this producer's first gate read.  Cancel publication
             * before ExQueueWorkItem so the transition drain has a stable
             * zero and no latent worker can appear after panel power-on. */
            (VOID)InterlockedExchange(
                &Adapter->DisplayFlipWorkQueued, 0);
            return;
        }
        ExQueueWorkItem(&Adapter->DisplayFlipWorkItem,
                        CriticalWorkQueue);
    }
}

NTSTATUS AgxwBeginDisplayPowerWakeTransition(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    ULONG attempt;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Adapter->Stopping || InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (InterlockedCompareExchange(
            &Adapter->DisplayPowerWakeTransition, 1, 0) != 0) {
        return STATUS_DEVICE_BUSY;
    }
    KeMemoryBarrier();
    if (Adapter->Stopping || InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayPowerWakeTransition, 0);
        return STATUS_DEVICE_NOT_READY;
    }
    for (attempt = 0u; attempt < AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS;
         attempt++) {
        LARGE_INTEGER interval;

        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipWorkQueued, 0, 0) == 0) {
            if (Adapter->Stopping || InterlockedCompareExchange(
                    &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
                (VOID)InterlockedExchange(
                    &Adapter->DisplayPowerWakeTransition, 0);
                return STATUS_DEVICE_NOT_READY;
            }
            return STATUS_SUCCESS;
        }
        interval.QuadPart =
            -(LONGLONG)AGXW_DISPLAY_FLIP_DRAIN_MS * 10000;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
    (VOID)InterlockedExchange(&Adapter->DisplayPowerWakeTransition, 0);
    KeMemoryBarrier();
    AgxwQueueDisplayFlipWorker(Adapter);
    return STATUS_DEVICE_BUSY;
}

NTSTATUS AgxwEndDisplayPowerWakeTransition(
    _Inout_ PAGXW_ADAPTER Adapter, BOOLEAN PromoteNewest)
{
    LONG publicationState = 0;
    ULONG attempt;

    if (Adapter == NULL || InterlockedCompareExchange(
            &Adapter->DisplayPowerWakeTransition, 0, 0) == 0) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (PromoteNewest) {
        /* Begin drained the sole consumer before AppleDisplay changed panel
         * power. SetAddress may have published while that call ran, so close
         * the DIRQL publication gate briefly and drain every producer before
         * the two-pass newest-selection/release transaction. */
        publicationState = InterlockedOr(
            &Adapter->DisplayFlipPublicationGate,
            AGXW_DISPLAY_PUBLICATION_CLOSED);
        if ((publicationState & AGXW_DISPLAY_PUBLICATION_CLOSED) != 0) {
            /* Another owner (normally Stop) already closed publication. Do
             * not reopen its gate or run against a mutable/tearing-down slot
             * set after physical D0. */
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
        for (attempt = 0u;
             attempt < AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS; attempt++) {
            LARGE_INTEGER interval;

            if ((InterlockedCompareExchange(
                     &Adapter->DisplayFlipPublicationGate, 0, 0) &
                 AGXW_DISPLAY_PUBLICATION_COUNT_MASK) == 0) {
                break;
            }
            interval.QuadPart =
                -(LONGLONG)AGXW_DISPLAY_FLIP_DRAIN_MS * 10000;
            (VOID)KeDelayExecutionThread(
                KernelMode, FALSE, &interval);
        }
        if (attempt == AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS ||
            InterlockedCompareExchange(
                &Adapter->DisplayFlipWorkQueued, 0, 0) != 0) {
            /* Keep publication closed if a producer failed to drain: clearing
             * its counted gate would corrupt the later Leave operation. The
             * physically powered panel remains fail-closed rather than
             * presenting from an unstable newest-generation snapshot. */
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
        if (Adapter->Stopping || InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            /* Stop owns the already-closed publication gate and waits for
             * this transition below. Leave its slots untouched. */
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
        AgxwDisplayCoalescePowerWake(Adapter);
        if (Adapter->Stopping || InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            /* Quiesce cannot release slots until Transition reaches zero, so
             * a Stop racing the bounded coalesce is serialized. Never reopen
             * the publication gate after Stop has claimed it. */
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
    }
    if (PromoteNewest) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipPublicationGate, 0,
                AGXW_DISPLAY_PUBLICATION_CLOSED) !=
            AGXW_DISPLAY_PUBLICATION_CLOSED) {
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            return STATUS_DEVICE_BUSY;
        }
        KeMemoryBarrier();
        if (Adapter->Stopping || InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            /* Stop raced the owned reopen. Restore CLOSED before releasing
             * transition ownership; Quiesce drains any producer that entered
             * during this bounded window. */
            (VOID)InterlockedOr(
                &Adapter->DisplayFlipPublicationGate,
                AGXW_DISPLAY_PUBLICATION_CLOSED);
            (VOID)InterlockedExchange(
                &Adapter->DisplayPowerWakeTransition, 0);
            KeMemoryBarrier();
            return STATUS_DEVICE_BUSY;
        }
    }
    (VOID)InterlockedExchange(&Adapter->DisplayPowerWakeTransition, 0);
    KeMemoryBarrier();
    AgxwQueueDisplayFlipWorker(Adapter);
    return STATUS_SUCCESS;
}

enum agxw_set_address_reject_reason {
    AGXW_SET_ADDRESS_ACCEPTED = 0,
    AGXW_SET_ADDRESS_NULL_ARGS = 1,
    AGXW_SET_ADDRESS_SOURCE = 2,
    AGXW_SET_ADDRESS_NULL_ALLOCATION = 3,
    AGXW_SET_ADDRESS_FLAGS = 4,
    AGXW_SET_ADDRESS_FLIP_MODE = 5,
    AGXW_SET_ADDRESS_PRIVATE_DATA = 6,
    AGXW_SET_ADDRESS_NO_DPC = 7,
    AGXW_SET_ADDRESS_DISPLAY_STOPPED = 8,
    AGXW_SET_ADDRESS_PUBLICATION_CLOSED = 9,
    AGXW_SET_ADDRESS_POISONED = 10,
    AGXW_SET_ADDRESS_NO_SLOT = 11,
    AGXW_SET_ADDRESS_ALLOCATION = 12
};

static VOID AgxwTraceSetAddressEntry(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_opt_ const DXGKARG_SETVIDPNSOURCEADDRESS *Args)
{
    ULONG64 allocation = 0u;
    ULONG64 primary_address = 0u;

    if (Adapter == NULL)
        return;
    if (Args != NULL) {
        allocation = (ULONG64)(ULONG_PTR)Args->hAllocation;
        primary_address = (ULONG64)Args->PrimaryAddress.QuadPart;
    }
    (VOID)InterlockedIncrement(&Adapter->SetAddressTrace.SetAddressCalls);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressStatus,
                              (LONG)STATUS_PENDING);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressRejectReason,
        (LONG)AGXW_SET_ADDRESS_NULL_ARGS);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressIrql,
                              (LONG)KeGetCurrentIrql());
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressSourceId,
                              Args != NULL ? (LONG)Args->VidPnSourceId : -1);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressAllocationNull,
        Args == NULL || Args->hAllocation == NULL ? 1 : 0);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressAllocationLow,
                              (LONG)(UINT32)allocation);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressAllocationHigh,
                              (LONG)(UINT32)(allocation >> 32));
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressPrimarySegment,
        Args != NULL ? (LONG)Args->PrimarySegment : -1);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressPrimaryAddressLow,
        (LONG)(UINT32)primary_address);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressPrimaryAddressHigh,
        (LONG)(UINT32)(primary_address >> 32));
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressContextCount,
                              Args != NULL ? (LONG)Args->ContextCount : -1);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressFlags,
                              Args != NULL ? (LONG)Args->Flags.Value : -1);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressPrivateSize,
                              Args != NULL ?
                                  (LONG)Args->DriverPrivateDataSize : -1);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressPrivateNull,
                              Args == NULL ||
                                  Args->pDriverPrivateData == NULL ? 1 : 0);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressDisplayStarted,
                              Adapter->DisplayStarted ? 1 : 0);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressQueueDpcPresent,
                              Adapter->DxgkInterface.DxgkCbQueueDpc != NULL ? 1 : 0);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressPublicationEntered, 0);
    (VOID)InterlockedExchange(&Adapter->SetAddressTrace.SetAddressPoisoned,
                              InterlockedCompareExchange(
                                  &Adapter->DisplayFlipPoisoned, 0, 0) != 0 ? 1 : 0);
    (VOID)InterlockedExchange(
        &Adapter->SetAddressTrace.SetAddressAllocationReferenced, 0);
}

static NTSTATUS AgxwTraceSetAddressResult(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ NTSTATUS Status,
    _In_ enum agxw_set_address_reject_reason Reason)
{
    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->SetAddressTrace.SetAddressStatus, (LONG)Status);
        (VOID)InterlockedExchange(
            &Adapter->SetAddressTrace.SetAddressRejectReason,
            (LONG)Reason);
        AgxwWriteSetAddressTrace(Adapter);
    }
    return Status;
}

_Use_decl_annotations_
NTSTATUS AgxwSetVidPnSourceAddress(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESS *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    PAGXW_DISPLAY_FLIP_SLOT slot;
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    LONG64 generation;

    if (adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    AgxwTraceSetAddressEntry(adapter, Args);
    if (Args == NULL)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_NULL_ARGS);
    if (Args->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_SOURCE);
    if (Args->hAllocation == NULL)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER,
            AGXW_SET_ADDRESS_NULL_ALLOCATION);
    if ((Args->Flags.Value & ~AGXW_DISPLAY_FLIP_FLAG_MASK) != 0u)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_FLAGS);
    if (Args->Flags.FlipImmediate && Args->Flags.FlipOnNextVSync)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_FLIP_MODE);
    if (Args->DriverPrivateDataSize != 0u ||
        Args->pDriverPrivateData != NULL)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_PRIVATE_DATA);
    if (adapter->DxgkInterface.DxgkCbQueueDpc == NULL)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_NO_DPC);
    if (!adapter->DisplayStarted)
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_DISPLAY_STOPPED);
    if (!AgxwDisplayPublicationEnter(adapter)) {
        return AgxwTraceSetAddressResult(
            adapter, STATUS_DEVICE_NOT_READY,
            AGXW_SET_ADDRESS_PUBLICATION_CLOSED);
    }
    (VOID)InterlockedExchange(
        &adapter->SetAddressTrace.SetAddressPublicationEntered, 1);
    if (InterlockedCompareExchange(
            &adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        (VOID)InterlockedExchange(
            &adapter->SetAddressTrace.SetAddressPoisoned, 1);
        AgxwDisplayPublicationLeave(adapter);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_DEVICE_NOT_READY, AGXW_SET_ADDRESS_POISONED);
    }
    slot = AgxwDisplayReserveFlipSlot(adapter);
    if (slot == NULL) {
        AgxwDisplayPublicationLeave(adapter);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_DEVICE_BUSY, AGXW_SET_ADDRESS_NO_SLOT);
    }
    if (!AgxwReferenceDisplayAllocation(
            adapter, Args->hAllocation, &view)) {
        AgxwDisplayReleaseFlipSlot(slot);
        AgxwDisplayPublicationLeave(adapter);
        return AgxwTraceSetAddressResult(
            adapter, STATUS_INVALID_PARAMETER, AGXW_SET_ADDRESS_ALLOCATION);
    }
    (VOID)InterlockedExchange(
        &adapter->SetAddressTrace.SetAddressAllocationReferenced, 1);
    generation = InterlockedIncrement64(&adapter->DisplayFlipGeneration);
    if (generation <= 0) {
        (VOID)InterlockedExchange64(
            &adapter->DisplayFlipGeneration, 1);
        generation = 1;
    }
    slot->View = view;
    slot->PrimaryAddress = Args->PrimaryAddress;
    slot->Generation = (ULONG64)generation;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, 1);
    AgxwDisplayPublicationLeave(adapter);
    (void)AgxwCompletionQueueDpc(adapter);
    return AgxwTraceSetAddressResult(
        adapter, STATUS_SUCCESS, AGXW_SET_ADDRESS_ACCEPTED);
}
