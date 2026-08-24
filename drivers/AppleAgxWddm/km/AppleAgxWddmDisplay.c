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

#define AGXW_ARM64_CNTPCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 1)

/* Why the display flip path was poisoned.  Once poisoned, every flip and the
 * vsync control refuse, the VidPn source is never shown again and the
 * compositor never presents -- a black desktop with no other error anywhere.
 * RESET is the initializer's deliberate "not ready yet"; a LATER value means a
 * real failure overwrote it (last write wins). */
#define AGXW_FLIP_POISON_RESET          1u
#define AGXW_FLIP_POISON_STOP           2u
#define AGXW_FLIP_POISON_NO_SLOT        3u
#define AGXW_FLIP_POISON_UNCORRELATED   4u
#define AGXW_FLIP_POISON_INCOMPAT       5u
#define AGXW_FLIP_POISON_NOT_COMPLETED  6u
#define AGXW_FLIP_POISON_OTHER          9u


/* DXGK_SETVIDPNSOURCEADDRESS_FLAGS this driver will act on: ModeChange,
 * FlipImmediate, FlipOnNextVSync, SharedPrimaryTransition,
 * IndependentFlipExclusive -- and, from WDDM 2.1, MoveFlip (0x80).
 *
 * MoveFlip had no bit at all below 2.1, so raising the pin made a flag the OS
 * may now set arrive at a path that refuses every unrecognised bit.  Leaving
 * it out would fail those presents with AGXW_SET_ADDRESS_FLAGS, and a failed
 * present here is a black desktop with no other error -- the exact regression
 * shape this file already documents.  Acting on it is also correct rather than
 * merely safe: MoveFlip says the content is unchanged and only its address or
 * position moved, and the only thing this driver's flip does is re-point DCP
 * at the supplied PrimaryAddress.  There is a single full-screen plane whose
 * position cannot vary, so "move" and "flip" are the same operation here. */
/* MEASURED 2026-08-19: this mask was derived from the WDK's INLINE HEX COMMENTS
 * in d3dkmddi.h, which are stale from FlipStereoPreferRight onward (the header
 * labels both stereo fields 0x10, so every later bit's comment is off by one).
 * By DECLARATION ORDER the real bit positions are:
 *   0 ModeChange, 1 FlipImmediate, 2 FlipOnNextVSync, 3 FlipStereo,
 *   4 FlipStereoTemporaryMono, 5 FlipStereoPreferRight,
 *   6 SharedPrimaryTransition, 7 IndependentFlipExclusive, 8 MoveFlip.
 * So MoveFlip is 0x100 and the old 0xe7 rejected it outright, failing any flip
 * dxgkrnl tagged as a move. Admitting it is safe for the reason above: there is
 * one full-screen plane whose position cannot vary, so move and flip are the
 * same operation here. */
#define AGXW_DISPLAY_FLIP_FLAG_MASK UINT32_C(0x000001e7)
/* FlipImmediate (bit 1) and FlipOnNextVSync (bit 2). An address-set carrying
 * either follows an actual present, so its buffer holds composed pixels.
 * Everything else in the mask -- ModeChange, SharedPrimaryTransition,
 * IndependentFlipExclusive, MoveFlip -- is an ownership or topology
 * transition that promises nothing about content. */
#define AGXW_DISPLAY_FLIP_FLAG_CONTENT_PROMISED UINT32_C(0x00000006)
#define AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS 200u
#define AGXW_DISPLAY_FLIP_DRAIN_MS 1
#define AGXW_DISPLAY_PUBLICATION_CLOSED ((LONG)0x80000000u)
#define AGXW_DISPLAY_PUBLICATION_COUNT_MASK ((LONG)0x7fffffffu)
#define AGXW_DISPLAY_NATIVE_PAGE_SIZE UINT64_C(16384)
/* How many flip-worker passes a never-written primary may hold the panel on
 * its previous frame before it is published anyway.
 *
 * This is a PASS COUNT and must stay one. It was briefly a two-second
 * interrupt-time deadline, on the reasoning that a pass count has no fixed
 * relationship to how long a first render takes. That reasoning was right and
 * the change was still wrong: holding does not park the worker, it breaks the
 * dequeue loop and the worker re-arms immediately, so the pass count was also
 * the only thing bounding the spin. On a two-second deadline the worker span
 * 90,121 times per episode instead of 8 -- measured on 0.1.715 as
 * DISPLAY_FIRST_FRAME held=90121 against held=16 on 0.1.714 -- which starved
 * the completion path badly enough to poison paging, and a poisoned firmware
 * gates the ISR so the level-triggered mailbox FIFO never drains: 1,573,520
 * interrupt entries against 244 claims, and a desktop that never drew LogonUI.
 *
 * Bounding the hold by TIME needs the worker to actually sleep for that time
 * first. Until it does, passes are the honest bound. */
#define AGXW_DISPLAY_FIRST_FRAME_HOLD_TICKS 8u

#define AGXW_DISPLAY_MAX_OUTSTANDING_PRESENTS 1u

static const GUID AgxwDisplayGpuInterfaceV3Guid =
    APPLE_DISPLAY_GPU_INTERFACE_V3_GUID_INITIALIZER;

static VOID AgxwDisplayFlipWorker(_In_ PVOID Context);
static VOID AgxwDisplayResyncWorker(_In_ PVOID Context);
static VOID AgxwDisplayPresentCompletion(
    _In_opt_ PVOID Context,
    _In_ const struct apple_display_present_completion *Completion);
static VOID AgxwDisplayVsyncTimerCallback(
    _In_ PEX_TIMER Timer, _In_opt_ PVOID Context);
static VOID AgxwDisplayVsyncWorker(_In_ PVOID Context);
static NTSTATUS AgxwSetVidPnSourceAddressInternal(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const DXGKARG_SETVIDPNSOURCEADDRESS *Args,
    _In_opt_ const AGXW_DISPLAY_MPO_STATE *MpoState);
static NTSTATUS AgxwDisplayQueueMpoPlaneDisable(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_MPO_STATE *MpoState);

static VOID AgxwDisplayRecordScanoutEvent(
    _Inout_ PAGXW_ADAPTER Adapter, uint32_t Phase, ULONG64 Generation,
    _In_opt_ HANDLE Allocation, PHYSICAL_ADDRESS PrimaryAddress,
    uint64_t ScanoutPa, uint32_t ReferenceKind)
{
    LONG serial;
    struct agxw_scanout_event *event;
    uint64_t allocation = (uint64_t)(ULONG_PTR)Allocation;

    serial = InterlockedIncrement(&Adapter->ScanoutEventCount);
    if (serial <= 0) {
        (void)InterlockedExchange(&Adapter->ScanoutEventCount, 1);
        serial = 1;
    }
    event = &Adapter->ScanoutEvents[
        ((uint32_t)serial - 1u) % AGXW_SCANOUT_EVENT_RING_COUNT];
    event->serial = 0u;
    event->phase = Phase;
    event->flip_generation_low = (uint32_t)Generation;
    event->flip_generation_high = (uint32_t)(Generation >> 32);
    event->allocation_low = (uint32_t)allocation;
    event->allocation_high = (uint32_t)(allocation >> 32);
    event->primary_address_low = (uint32_t)PrimaryAddress.QuadPart;
    event->primary_address_high =
        (uint32_t)((uint64_t)PrimaryAddress.QuadPart >> 32);
    event->scanout_pa_low = (uint32_t)ScanoutPa;
    event->scanout_pa_high = (uint32_t)(ScanoutPa >> 32);
    event->reference_kind = ReferenceKind;
    KeMemoryBarrier();
    (void)InterlockedExchange((volatile LONG *)&event->serial, serial);
}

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
            /* The moment this flip became the driver's problem.  Stamped on
             * reservation rather than on publication so every producer --
             * SetAddress, the MPO plane-off, the blt requeue -- is covered by
             * one site; publication follows within a few hundred cycles. */
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipSlotQueueQpc[index],
                KeQueryPerformanceCounter(NULL).QuadPart);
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
    ExInitializeWorkItem(&Adapter->DisplayResyncWorkItem,
                         AgxwDisplayResyncWorker, Adapter);
    ExInitializeWorkItem(&Adapter->DisplayVsyncWorkItem,
                         AgxwDisplayVsyncWorker, Adapter);
    (VOID)InterlockedExchange(&Adapter->DisplayResyncWorkQueued, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncWorkQueued, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayRetirementReapRequested, 0);
    Adapter->DisplayVsyncTimer = NULL;
    ExInitializeRundownProtection(&Adapter->DisplayVsyncRundown);
    (VOID)InterlockedExchange(
        &Adapter->DisplayVsyncRundownCompleted, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayMpoActiveWriter, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayMpoActiveSequence, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayMpo3CompletionPending, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayMpo3PendingPresentId, 0);
    RtlZeroMemory(Adapter->DisplayMpoFlipStates,
                  sizeof(Adapter->DisplayMpoFlipStates));
    RtlZeroMemory(&Adapter->DisplayPendingMpoState,
                  sizeof(Adapter->DisplayPendingMpoState));
    RtlZeroMemory(&Adapter->DisplayActiveMpoState,
                  sizeof(Adapter->DisplayActiveMpoState));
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
    (VOID)InterlockedExchange(&Adapter->DisplayOccludedStatusCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedImmediateRetireCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedDeferAttemptCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedDeferSuccessCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedDeferFailureCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedRetryReferenceAcquiredCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedRetryReferenceValidationReleasedCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayOccludedRetryReferenceAcquiredTransferredCount, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionEnqueueSequence, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionDequeueSequence, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayCallbackEntryCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCallbackEntryPendingCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCallbackEntryNoPendingCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayCallbackDropCount, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayCompletionMatchCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionNoPendingCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionTokenMismatchCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionFirstMismatchReason, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionFirstExpectedToken, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayCompletionFirstReceivedToken, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionFirstPendingFlipGeneration, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayCompletionFirstReceivedCompletionGeneration, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayPendingDiagToken, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayPendingDiagGeneration, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayPendingDiagStartQpc, 0);
    /* Disarm every present-stage boundary.  A warm Start must not close a
     * stage that a previous epoch opened; the accumulated ticks are kept so a
     * restart does not erase evidence. */
    {
        ULONG resetIndex;

        for (resetIndex = 0u; resetIndex < AGXW_DISPLAY_FLIP_SLOT_COUNT;
             resetIndex++) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipSlotQueueQpc[resetIndex], 0);
        }
        for (resetIndex = 0u;
             resetIndex < AGXW_DISPLAY_COMPLETION_SLOT_COUNT; resetIndex++) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayCompletionSlotEnqueueQpc[resetIndex], 0);
        }
    }
    (VOID)InterlockedExchange64(&Adapter->PresentArmQueueQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->PresentArmPresentReturnQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->PresentArmRetireQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->PresentArmRetireVsyncBase, 0);
    (VOID)InterlockedExchange64(&Adapter->PresentArmNotifyQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayFlipWorkerQueueQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayVsyncWorkerQueueQpc, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayDpcRequestQpc, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayWorkerLastBreakReason,
        AGXW_DISPLAY_WORKER_BREAK_NONE);
    RtlZeroMemory(
        (PVOID)Adapter->DisplayWorkerBreakCount,
        sizeof(Adapter->DisplayWorkerBreakCount));
    (VOID)InterlockedExchange64(
        &Adapter->DisplaySetAddressAcceptedGeneration, 0);
    (VOID)InterlockedExchange(
        &Adapter->VidPnVisibilityTransitionCount, 0);
    (VOID)InterlockedExchange(
        &Adapter->VidPnVisibilityDuplicateCount, 0);
    (VOID)InterlockedExchange(&Adapter->VidPnVisibilityEventCount, 0);
    (VOID)InterlockedExchange(&Adapter->VidPnVisibilityStateValid, 0);
    RtlZeroMemory(
        Adapter->VidPnVisibilityEvents,
        sizeof(Adapter->VidPnVisibilityEvents));
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDisplayedAddress, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipDisplayedAddressValid, 0);
    (VOID)InterlockedExchange64(&Adapter->DisplayFlipGeneration, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDequeuedGeneration, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipCompletedGeneration, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                              (LONG)AGXW_FLIP_POISON_RESET);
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
            AGXW_DISPLAY_SCANOUT_UNAVAILABLE);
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
            AGXW_DISPLAY_SCANOUT_UNAVAILABLE);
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
    /* The flip cookie is NOT seeded from the POST framebuffer.
     *
     * Those are two different address spaces and mixing them is the whole bug.
     * PostDisplayInfo.PhysicAddress is a CPU physical address; the cookie
     * dxgkrnl retires a legacy flip against is the PrimaryAddress it handed to
     * DxgkDdiSetVidPnSourceAddress, which for our aperture segment is a
     * segment offset. Seeding the CPU PA meant every vsync before the first
     * managed completion reported an address dxgkrnl had never issued, so the
     * flip it was waiting on could not retire and it gave up on vsync
     * entirely: measured 568 CRTC_VSYNC disables against 0 retirements.
     *
     * Until dxgkrnl supplies one there IS no cookie, and saying so is the
     * honest answer. DisplayFlipReportedScanoutPa keeps the POST address,
     * because that one really is a physical address and the resync path wants
     * it. */
    (VOID)InterlockedExchange64(&Adapter->DisplayFlipDisplayedAddress, 0);
    (VOID)InterlockedExchange(
        &Adapter->DisplayFlipDisplayedAddressValid, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipReportedScanoutPa,
        Adapter->Display.PostDisplayInfo.PhysicAddress.QuadPart);
    (VOID)InterlockedExchange(
        &Adapter->DisplayPowerWakeTransition, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipLastStatus,
                              (LONG)STATUS_SUCCESS);
    /* VSync is armed only after dxgkrnl explicitly enables the interrupt. */
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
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
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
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
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                              (LONG)AGXW_FLIP_POISON_STOP);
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
/*
 * Is DCP currently scanning THIS allocation's own pages?
 *
 * When it is, the full-frame copy into Adapter->Display.FrameBuffer.base is
 * pure waste: that framebuffer is the inherited boot buffer, and
 * AppleDisplayPresentScanoutV3 re-pointed DCP at the mapped surface's IOVA the
 * moment the first MapScanout succeeded.  Measured: one MapScanout followed by
 * 56 cache hits (get_or_map stage CACHE_HIT / STATUS_SUCCESS), while
 * DISPLAY_COMPAT_COPY still ran 71 times at 23,756,544 bytes each -- 1.7 GB of
 * memcpy per twenty seconds painting a buffer nothing displays.  It also tears
 * by construction, because it writes with no vblank fence.
 *
 * Answering TRUE requires positive evidence, not the absence of failure: the
 * scanout mode must be DIRECT_V3, the flip path must not be poisoned, and some
 * live surface must name this exact allocation.  Anything else -- a poisoned
 * flip, a mode set, a power transition, an allocation we never mapped --
 * answers FALSE and the copy runs, so the fallback is automatic and no stale
 * frame can outlive one present.
 */
BOOLEAN AgxwDisplayScanoutIsLiveForAllocation(
    PAGXW_ADAPTER Adapter, HANDLE Allocation)
{
    ULONG index;
    ULONG disable = 0;

    if (Adapter == NULL || Allocation == NULL)
        return FALSE;
    if (InterlockedCompareExchange(&Adapter->DisplayScanoutMode, 0, 0) !=
        AGXW_DISPLAY_SCANOUT_DIRECT_V3)
        return FALSE;
    if (InterlockedCompareExchange(&Adapter->DisplayFlipPoisoned, 0, 0) != 0)
        return FALSE;
    /* Hard kill switch, same shape as AgxwSuppressVsync: set to 1 to restore
     * the unconditional copy without redeploying a driver.  Read from the
     * PASSIVE_LEVEL snapshot -- this path runs per present. */
    disable = (ULONG)InterlockedCompareExchange(
        &Adapter->TunableDisableCopyElision, 0, 0);
    if (disable != 0u)
        return FALSE;
    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        const AGXW_DISPLAY_SCANOUT_SURFACE *surface =
            &Adapter->DisplayScanoutSurfaces[index];

        if (surface->InUse && !surface->CleanupOnly &&
            surface->Allocation == Allocation)
            return TRUE;
    }
    return FALSE;
}


typedef struct _AGXW_DISPLAY_VSYNC_NOTIFY {
    PAGXW_ADAPTER Adapter;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO MpoInfo;
    DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2 MpoInfo2;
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
    notify->Notified = TRUE;
    return TRUE;
}

static PAGXW_DISPLAY_MPO_STATE AgxwDisplayMpoStateForSlot(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ PAGXW_DISPLAY_FLIP_SLOT Slot)
{
    ULONG_PTR index;

    if (Adapter == NULL || Slot == NULL ||
        Slot < &Adapter->DisplayFlipSlots[0] ||
        Slot >= &Adapter->DisplayFlipSlots[AGXW_DISPLAY_FLIP_SLOT_COUNT]) {
        return NULL;
    }
    index = (ULONG_PTR)(Slot - &Adapter->DisplayFlipSlots[0]);
    return &Adapter->DisplayMpoFlipStates[index];
}

static VOID AgxwDisplayPublishActiveMpoState(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_MPO_STATE *State)
{
    while (InterlockedCompareExchange(
               &Adapter->DisplayMpoActiveWriter, 1, 0) != 0) {
        YieldProcessor();
    }
    (VOID)InterlockedIncrement(&Adapter->DisplayMpoActiveSequence);
    KeMemoryBarrier();
    Adapter->DisplayActiveMpoState = *State;
    KeMemoryBarrier();
    (VOID)InterlockedIncrement(&Adapter->DisplayMpoActiveSequence);
    (VOID)InterlockedExchange(&Adapter->DisplayMpoActiveWriter, 0);
}

static BOOLEAN AgxwDisplayReadActiveMpoState(
    _In_ PAGXW_ADAPTER Adapter,
    _Out_ PAGXW_DISPLAY_MPO_STATE State)
{
    ULONG attempt;

    for (attempt = 0u; attempt < 4u; attempt++) {
        LONG before = InterlockedCompareExchange(
            &Adapter->DisplayMpoActiveSequence, 0, 0);
        LONG after;

        if ((before & 1) != 0)
            continue;
        KeMemoryBarrier();
        *State = Adapter->DisplayActiveMpoState;
        KeMemoryBarrier();
        after = InterlockedCompareExchange(
            &Adapter->DisplayMpoActiveSequence, 0, 0);
        if (before == after && (after & 1) == 0)
            return TRUE;
    }
    RtlZeroMemory(State, sizeof(*State));
    return FALSE;
}

/* Close the retirement stage: the completion drain latched a cookie, and this
 * is the moment dxgkrnl was actually handed it.  Also arms the turnaround
 * stage, which ends at the next SetVidPnSourceAddress. */
static VOID AgxwDisplayAccountRetirementPublished(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ LONG64 NotifyQpc)
{
    LONG64 armed = InterlockedExchange64(&Adapter->PresentArmRetireQpc, 0);
    LONG64 base;
    LONG64 ticks;

    if (armed <= 0) {
        return;
    }
    AgxwDisplayAccountWait(
        &Adapter->PresentStageRetireTicks,
        &Adapter->PresentStageRetireCount,
        &Adapter->PresentStageRetireMaxTicks, armed, NotifyQpc);
    /* How many synthesized vblanks the retirement sat through.  One is the
     * floor for a free-running timer; more than one means ticks were
     * coalesced or refused. */
    base = InterlockedExchange64(&Adapter->PresentArmRetireVsyncBase, 0);
    ticks = InterlockedCompareExchange64(
        &Adapter->DisplayVsyncCallbackCount, 0, 0);
    if (ticks >= base) {
        (VOID)InterlockedExchangeAdd64(
            &Adapter->PresentStageRetireVsyncTicks, ticks - base);
    }
    (VOID)InterlockedExchange64(&Adapter->PresentArmNotifyQpc, NotifyQpc);
}

static BOOLEAN AgxwDisplayNotifyMpo3PresentId(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ ULONG64 PresentId)
{
    AGXW_DISPLAY_VSYNC_NOTIFY notify;
    uint64_t counter_ns = 0u;
    BOOLEAN callback_result = FALSE;
    NTSTATUS status;

    if (PresentId == 0u ||
        InterlockedCompareExchange(
            &Adapter->DisplayVsyncMpo2Enabled, 0, 0) == 0) {
        return FALSE;
    }
    RtlZeroMemory(&notify, sizeof(notify));
    notify.Adapter = Adapter;
    notify.MpoInfo2.LayerIndex = 0u;
    notify.MpoInfo2.PresentId = PresentId;
    notify.MpoInfo2.Flags.Value = 0u;
    if (ntasi_agx_t6020_ticks_to_ns(
            (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0),
            &counter_ns) != NTASI_AGX_TIME_OK) {
        return FALSE;
    }
    notify.Data.InterruptType =
        DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId =
        APPLE_DISPLAY_VIDPN_TARGET_ID;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2
        .MultiPlaneOverlayVsyncInfoCount = 1u;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2
        .pMultiPlaneOverlayVsyncInfo = &notify.MpoInfo2;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2.PhysicalAdapterMask = 1u;
    notify.Data.Flags.ValidPhysicalAdapterMask = 1u;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2.GpuFrequency =
        AGXW_GPU_TIMESTAMP_FREQUENCY_HZ;
    notify.Data.CrtcVsyncWithMultiPlaneOverlay2.GpuClockCounter =
        counter_ns;
    status = AgxwSynchronizeDxgkInterrupt(
        Adapter, AgxwDisplayNotifyVsyncSynchronized, &notify, 0u,
        &callback_result);
    if (!NT_SUCCESS(status) || !callback_result || !notify.Notified) {
        (VOID)InterlockedIncrement(
            &Adapter->DisplayMpoTypedNotifyFailureCount);
        return FALSE;
    }
    (VOID)AgxwCompletionQueueDpc(Adapter);
    (VOID)InterlockedIncrement(&Adapter->DisplayMpoTypedNotifyCount);
    AgxwDisplayAccountRetirementPublished(
        Adapter, KeQueryPerformanceCounter(NULL).QuadPart);
    return TRUE;
}

static VOID AgxwDisplayPublishLatchedMpoState(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_MPO_STATE *State)
{
    AgxwDisplayPublishActiveMpoState(Adapter, State);
    if (State->Kind != AGXW_DISPLAY_MPO_NONE && !State->Enabled) {
        /* The inherited surface has physically latched.  Do not let the
         * resync path resurrect the retired user primary after plane-off. */
        (VOID)InterlockedExchangePointer(
            (PVOID volatile *)&Adapter->DisplayResyncAllocation, NULL);
        (VOID)InterlockedExchange64(&Adapter->DisplayResyncAddress, 0);
    }
    if (State->Kind == AGXW_DISPLAY_MPO3 && State->PresentId != 0u &&
        !AgxwDisplayNotifyMpo3PresentId(Adapter, State->PresentId)) {
        (VOID)InterlockedExchange64(
            &Adapter->DisplayMpo3PendingPresentId,
            (LONG64)State->PresentId);
        KeMemoryBarrier();
        (VOID)InterlockedExchange(
            &Adapter->DisplayMpo3CompletionPending, 1);
    }
}

/* Refresh a fallback-backed scanout surface from the primary, on vsync.
 *
 * A section-backed primary cannot be scanned out directly, so the driver
 * substitutes its own 16 KiB-contiguous pages and copies the primary into them
 * at map time.  That copy is refreshed only on a flip cache-hit, and the
 * design assumed blts would drive those flips (AgxwDisplayQueueFlipForBlt).
 *
 * Measured 2026-08-19 on a live desktop: no blt ever arrives.  CDD_PRESENT
 * entry=0 and FLIP_PRESENT entry=0, so DxgkDdiPresent is never entered at all,
 * while SCANOUT_BACKING reports fallback_backed=1 resync=0.  The panel is
 * frozen on whatever the primary held at map time, which is black, and stays
 * there no matter what the desktop draws.  DWM, explorer and ordinary GUI apps
 * all run, the source is visible, and vsync ticks at 60 Hz.
 *
 * Driving the same re-present from vsync closes it without inventing a new
 * scanout path: the flip worker calls AgxwDisplayGetOrMapSurface, hits the
 * surface cache, and the cache-hit branch already performs exactly this
 * refresh before re-presenting.
 *
 * The copy is 23.7 MB, so doing it every vsync would cost about 1.4 GB/s of
 * memcpy.  Divide it down instead.  This is a correctness floor, not the final
 * design: a primary the panel can scan out directly needs no copy at all.
 */
#define AGXW_DISPLAY_RESYNC_VSYNC_DIVISOR 6u /* ~10 Hz at 60 Hz vsync */

/* OFF. Enabling this livelocked the guest before it ever reached a desktop.
 *
 * MEASURED 0.1.589 (the first build where the resync actually ran -- 0.1.588
 * bailed at reason 4 because DisplayResyncAddress did not exist yet): the
 * guest never reached ssh and the clock watchdog eventually halted it. Most
 * CPUs sat in KiIpiWaitForRequestBarrier under KiSweepDcacheBySetWay, reached
 * from MiCopyPage and MiWaitForInPageComplete, with the rest spinning in
 * MiSpinForProtoPoolLock under MmQueryVirtualMemory.
 *
 * The cause is the work this queues. AgxwDisplayQueueFlipForBlt lands in
 * AgxwDisplayGetOrMapSurface's cache-hit branch, which calls
 * AgxwResyncDisplayFallbackBacking -- and that takes AgxwMemoryLock, the
 * driver's GLOBAL memory lock, and holds it across a 23.7 MB copy. That is
 * tolerable on an occasional flip cache-hit. At 10 Hz from a system worker
 * thread it is ~237 MB/s of memcpy under the device-wide lock, starting the
 * instant vsync and a source address exist -- which is early boot, when MM is
 * at its busiest. The whole system livelocks.
 *
 * Re-enabling this needs a design that does NOT hold AgxwMemoryLock across the
 * copy and does not re-copy an unchanged 23.7 MB surface at all. Leave it off
 * until then: with it off the driver boots in ~32 s as 0.1.588 did. */
#define AGXW_DISPLAY_RESYNC_ENABLED 0

/* The vsync timer runs at DISPATCH_LEVEL and AgxwDisplayQueueFlipForBlt walks
 * down to AgxwReferenceDisplayAllocation, which takes DeviceLock as a pushlock
 * and therefore requires APC_LEVEL or below.  Calling it straight from the
 * timer bugchecked the guest with 0x1E KMODE_EXCEPTION_NOT_HANDLED on the
 * first two boots that carried it, reproducibly, even on the no-GPU profile
 * where the display half still runs.  ExQueueWorkItem is callable at
 * DISPATCH_LEVEL, so hand the work to a PASSIVE worker and keep the timer
 * doing nothing but arithmetic. */
/* The address the vsync resync should re-present.  Prefer the one captured
 * alongside the allocation in DxgkDdiSetVidPnSourceAddress; fall back to the
 * last address a present actually put on the panel.  Measured on 0.1.588:
 * with only the fallback available the resync bailed with reason 4 forever,
 * because DisplayFlipDisplayedAddress is seeded at publication from
 * Display.PostDisplayInfo.PhysicAddress and thereafter only moved by a present
 * completion -- and this desktop never presents. */
static LONG64 AgxwDisplayResyncAddress(_In_ PAGXW_ADAPTER Adapter)
{
    LONG64 address = InterlockedCompareExchange64(
        &Adapter->DisplayResyncAddress, 0, 0);
    if (address != 0)
        return address;
    /* Gate on the flag, not on the value. The first primary sits at aperture
     * offset 0, so "== 0" means "displayed at offset 0" just as often as it
     * means "nothing displayed". */
    if (InterlockedCompareExchange(
            &Adapter->DisplayFlipDisplayedAddressValid, 0, 0) == 0)
        return 0;
    return InterlockedCompareExchange64(
        &Adapter->DisplayFlipDisplayedAddress, 0, 0);
}

static VOID AgxwDisplayResyncWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    HANDLE allocation;
    PHYSICAL_ADDRESS address;

    if (adapter == NULL)
        return;
    allocation = (HANDLE)InterlockedCompareExchangePointer(
        (PVOID volatile *)&adapter->DisplayResyncAllocation, NULL, NULL);
    address.QuadPart = AgxwDisplayResyncAddress(adapter);
    if (allocation != NULL && address.QuadPart != 0) {
        (VOID)InterlockedExchange(&adapter->DisplayResyncBailReason, 0);
        (VOID)InterlockedIncrement(&adapter->DisplayResyncFlipQueuedCount);
        (VOID)AgxwDisplayQueueFlipForBlt(adapter, allocation, address);
    }
    (VOID)InterlockedExchange(&adapter->DisplayResyncWorkQueued, 0);
}

static VOID AgxwDisplayResyncFallbackScanout(PAGXW_ADAPTER Adapter)
{
    LONG64 count;

    if (!AGXW_DISPLAY_RESYNC_ENABLED) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 6);
        return;
    }
    if (InterlockedCompareExchange(
            &Adapter->DisplayScanoutFallbackBacked, 0, 0) == 0) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 1);
        return;
    }
    count = InterlockedCompareExchange64(
        &Adapter->DisplayVsyncCallbackCount, 0, 0);
    if ((count % (LONG64)AGXW_DISPLAY_RESYNC_VSYNC_DIVISOR) != 0)
        return;
    if (InterlockedCompareExchangePointer(
            (PVOID volatile *)&Adapter->DisplayResyncAllocation,
            NULL, NULL) == NULL) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 3);
        return;
    }
    if (AgxwDisplayResyncAddress(Adapter) == 0) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 4);
        return;
    }
    /* One worker outstanding at a time.  A refresh that is still running has
     * newer contents than the one this tick would have asked for anyway. */
    if (InterlockedCompareExchange(
            &Adapter->DisplayResyncWorkQueued, 1, 0) != 0) {
        (VOID)InterlockedExchange(&Adapter->DisplayResyncBailReason, 5);
        return;
    }
    ExQueueWorkItem(&Adapter->DisplayResyncWorkItem, DelayedWorkQueue);
}

static BOOLEAN AgxwDisplayVsyncCanNotify(_In_ PAGXW_ADAPTER Adapter)
{
    return Adapter != NULL &&
        InterlockedCompareExchange(
            &Adapter->DisplayVsyncEnabled, 0, 0) != 0 &&
        InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) == 0 &&
        Adapter->DisplayStarted && Adapter->Started &&
        Adapter->DxgkInterfaceSize >= RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbSynchronizeExecution) &&
        Adapter->DxgkInterface.DxgkCbSynchronizeExecution != NULL &&
        Adapter->DxgkInterface.DxgkCbNotifyInterrupt != NULL &&
        Adapter->DxgkInterface.DxgkCbQueueDpc != NULL;
}

static VOID AgxwDisplayVsyncWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    AGXW_DISPLAY_VSYNC_NOTIFY notify;
    AGXW_DISPLAY_MPO_STATE mpo_state;
    BOOLEAN callbackResult = FALSE;
    NTSTATUS synchronizeStatus = STATUS_UNSUCCESSFUL;

    if (adapter == NULL)
        return;

    /* Timer DPC published this work item -> a CriticalWorkQueue thread ran it.
     * A synthesized vblank is only as punctual as this wake. */
    AgxwDisplayAccountWait(
        &adapter->PresentWakeVsyncWorkerTicks,
        &adapter->PresentWakeVsyncWorkerCount,
        &adapter->PresentWakeVsyncWorkerMaxTicks,
        InterlockedExchange64(&adapter->DisplayVsyncWorkerQueueQpc, 0),
        KeQueryPerformanceCounter(NULL).QuadPart);

    if (AgxwDisplayVsyncCanNotify(adapter)) {
        /* Report the interrupt type that can retire the flip actually
         * outstanding, not the richest type dxgkrnl happens to have enabled.
         *
         * dxgkrnl subscribes to these three independently, and it had enabled
         * the legacy CRTC_VSYNC most recently (control_interrupt_last_type 3,
         * enable 1).  The old order tested MPO2 first and, with no MPO3
         * completion to report, published
         * CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 carrying
         * MultiPlaneOverlayVsyncInfoCount = 0: a payload that names no retired
         * PresentId and no PhysicalAddress.  Every flip this driver makes
         * arrives through the LEGACY SetVidPnSourceAddress DDI -- measured on
         * 0.1.710, mpo_check 0, mpo_set_address 0 and mpo3_completed 0 against
         * 1113 accepted flips -- and a legacy flip is retired only by the
         * PhysicalAddress cookie on DXGK_INTERRUPT_CRTC_VSYNC.  dxgkrnl was
         * therefore told a vblank had happened 88,157 times and was never once
         * told which buffer had reached the panel.
         *
         * A present with no retirement datum can only complete by timeout.
         * Measured on 0.1.710: 1,100 accepted flip presents in 1,470 s is
         * 1.336 s each, about 80 vsync periods.  That is a timeout cadence,
         * not a damage cadence, and it is why the desktop composites below
         * 1 fps while the driver's own flip queue sits idle and drained.
         *
         * Most specific first.  An MPO3 flip is retired by its PresentId, so
         * report that whenever one is pending.  Otherwise report the legacy
         * cookie whenever dxgkrnl subscribed to it.  The bare zero-plane MPO2
         * tick survives only for the case where legacy is NOT enabled, so a
         * subscriber still learns the vblank occurred. */
        RtlZeroMemory(&notify, sizeof(notify));
        notify.Adapter = adapter;
        if (InterlockedCompareExchange(
                &adapter->DisplayVsyncMpo2Enabled, 0, 0) != 0 &&
            InterlockedCompareExchange(
                &adapter->DisplayMpo3CompletionPending, 0, 0) != 0) {
            ULONG64 present_id =
                (ULONG64)InterlockedCompareExchange64(
                    &adapter->DisplayMpo3PendingPresentId, 0, 0);

            if (AgxwDisplayNotifyMpo3PresentId(adapter, present_id)) {
                (VOID)InterlockedExchange(
                    &adapter->DisplayMpo3CompletionPending, 0);
                (VOID)InterlockedIncrement64(
                    &adapter->DisplayVsyncNotifyMpo2Count);
            }
            goto WorkerDone;
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayVsyncLegacyEnabled, 0, 0) != 0) {
            notify.Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
            notify.Data.CrtcVsync.VidPnTargetId =
                APPLE_DISPLAY_VIDPN_TARGET_ID;
            /* This is the exact segment cookie dxgkrnl supplied, not DCP's
             * CPU physical page.  Managed completions replace the inherited
             * POST seed with DisplayPendingPresent.PrimaryAddress, which is
             * verbatim the Args->PrimaryAddress of the flip that DCP has now
             * confirmed on the panel. */
            notify.Data.CrtcVsync.PhysicalAddress.QuadPart =
                InterlockedCompareExchange64(
                    &adapter->DisplayFlipDisplayedAddress, 0, 0);
            (VOID)InterlockedExchange64(
                &adapter->DisplayVsyncLastReportedAddress,
                notify.Data.CrtcVsync.PhysicalAddress.QuadPart);
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyLegacyCount);
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayVsyncMpo2Enabled, 0, 0) != 0) {
            uint64_t counter_ns = 0u;

            if (ntasi_agx_t6020_ticks_to_ns(
                    (uint64_t)_ReadStatusReg(AGXW_ARM64_CNTPCT_EL0),
                    &counter_ns) != NTASI_AGX_TIME_OK) {
                goto WorkerDone;
            }
            notify.Data.InterruptType =
                DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId =
                APPLE_DISPLAY_VIDPN_TARGET_ID;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2
                .PhysicalAdapterMask = 1u;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2
                .MultiPlaneOverlayVsyncInfoCount = 0u;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2
                .pMultiPlaneOverlayVsyncInfo = NULL;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2.GpuFrequency =
                AGXW_GPU_TIMESTAMP_FREQUENCY_HZ;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay2.GpuClockCounter =
                counter_ns;
            notify.Data.Flags.ValidPhysicalAdapterMask = 1u;
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyMpo2Count);
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayVsyncMpoEnabled, 0, 0) != 0) {
            notify.Data.InterruptType =
                DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay.VidPnTargetId =
                APPLE_DISPLAY_VIDPN_TARGET_ID;
            notify.Data.CrtcVsyncWithMultiPlaneOverlay
                .PhysicalAdapterMask = 1u;
            notify.Data.Flags.ValidPhysicalAdapterMask = 1u;
            if (AgxwDisplayReadActiveMpoState(adapter, &mpo_state) &&
                mpo_state.Kind == AGXW_DISPLAY_MPO_BASE) {
                notify.MpoInfo.LayerIndex = 0u;
                notify.MpoInfo.Enabled = mpo_state.Enabled;
                notify.MpoInfo.PhysicalAddress.QuadPart =
                    mpo_state.Enabled
                        ? InterlockedCompareExchange64(
                              &adapter->DisplayFlipDisplayedAddress, 0, 0)
                        : 0;
                notify.MpoInfo.PlaneAttributes =
                    mpo_state.BaseAttributes;
                notify.Data.CrtcVsyncWithMultiPlaneOverlay
                    .MultiPlaneOverlayVsyncInfoCount = 1u;
                notify.Data.CrtcVsyncWithMultiPlaneOverlay
                    .pMultiPlaneOverlayVsyncInfo = &notify.MpoInfo;
            }
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyMpoCount);
        } else {
            notify.Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
            notify.Data.CrtcVsync.VidPnTargetId =
                APPLE_DISPLAY_VIDPN_TARGET_ID;
            notify.Data.CrtcVsync.PhysicalAddress.QuadPart =
                InterlockedCompareExchange64(
                    &adapter->DisplayFlipDisplayedAddress, 0, 0);
            (VOID)InterlockedExchange64(
                &adapter->DisplayVsyncLastReportedAddress,
                notify.Data.CrtcVsync.PhysicalAddress.QuadPart);
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyLegacyCount);
        }
        {
            LONG64 notifyStart = KeQueryPerformanceCounter(NULL).QuadPart;
            LONG64 notifyEnd;

            synchronizeStatus = AgxwSynchronizeDxgkInterrupt(
                adapter, AgxwDisplayNotifyVsyncSynchronized, &notify, 0u,
                &callbackResult);
            notifyEnd = KeQueryPerformanceCounter(NULL).QuadPart;
            AgxwDisplayAccountWait(
                &adapter->PresentVsyncNotifyTicks,
                &adapter->PresentVsyncNotifyCostCount,
                &adapter->PresentVsyncNotifyMaxTicks,
                notifyStart, notifyEnd);
            /* AgxwSynchronizeDxgkInterrupt only TRIES the mutex, so a lost
             * race publishes nothing at all and the outstanding retirement
             * waits another whole vblank.  Count that explicitly. */
            if (!NT_SUCCESS(synchronizeStatus)) {
                (VOID)InterlockedIncrement64(
                    &adapter->PresentVsyncSynchronizeBusy);
            } else if (callbackResult && notify.Notified) {
                AgxwDisplayAccountRetirementPublished(adapter, notifyEnd);
            }
        }
        if (NT_SUCCESS(synchronizeStatus) && callbackResult &&
            notify.Notified) {
            /* DxgkCbQueueDpc is legal at any IRQL, but do not request it
             * inside the synchronized DIRQL callback.  Two consecutive
             * 0.1.627 boots failed with ATTEMPTED_SWITCH_FROM_DPC (0xB8):
             * the original System worker's saved stack contained this
             * synchronize callback and the return from DxgkCbQueueDpc.
             * Publishing the interrupt remains serialized at DIRQL; asking
             * for its matching DPC after SynchronizeExecution has completely
             * unwound prevents dxgkrnl from trying to dispatch a thread from
             * inside that raised-IRQL boundary. */
            (VOID)AgxwCompletionQueueDpc(adapter);
            (VOID)InterlockedIncrement64(
                &adapter->DisplayVsyncNotifyCount);
        }
    }

WorkerDone:
    (VOID)InterlockedExchange(&adapter->DisplayVsyncWorkQueued, 0);
    /* The timer transferred this rundown reference when it queued us.  This
     * release is the callback's final adapter access: RemoveDevice may free
     * the adapter as soon as the rundown count reaches zero. */
    ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
}

static VOID AgxwDisplayVsyncTimerCallback(
    _In_ PEX_TIMER Timer, _In_opt_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    AGXW_UNUSED(Timer);
    if (adapter == NULL ||
        !ExAcquireRundownProtection(&adapter->DisplayVsyncRundown)) {
        return;
    }
    (VOID)InterlockedIncrement64(&adapter->DisplayVsyncCallbackCount);
    AgxwDisplayResyncFallbackScanout(adapter);
    if (!AgxwDisplayVsyncCanNotify(adapter)) {
        ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
        return;
    }
    if (InterlockedCompareExchange(
            &adapter->DisplayVsyncWorkQueued, 1, 0) != 0) {
        /* The previous worker has not run yet, so this vblank publishes
         * nothing.  An outstanding retirement pays a whole extra period. */
        (VOID)InterlockedIncrement64(&adapter->PresentVsyncTickCoalesced);
        ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
        return;
    }
    (VOID)InterlockedExchange64(
        &adapter->DisplayVsyncWorkerQueueQpc,
        KeQueryPerformanceCounter(NULL).QuadPart);

    /* Never enter dxgkrnl's interrupt-synchronization boundary from this
     * timer DPC.  The PASSIVE worker owns both that operation and the rundown
     * reference acquired above; coalescing means at most one worker exists. */
    ExQueueWorkItem(&adapter->DisplayVsyncWorkItem, CriticalWorkQueue);
}

_Use_decl_annotations_
NTSTATUS AgxwControlDisplayVsync(
    PAGXW_ADAPTER Adapter, DXGK_INTERRUPT_TYPE InterruptType,
    BOOLEAN EnableInterrupt)
{
    LONG period100ns;
    ULONG suppress = 0;

    /* Evidence first, decisions second: the synthesized CRTC_VSYNC timer is
     * this adapter's ONLY interrupt-shaped display event, so a boot that goes
     * globally quiet must be able to show, from its dump alone, whether
     * dxgkrnl disarmed it (VsyncDisableCount) or asked for a type this driver
     * refuses (RefusedCount + LastType -- CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY
     * being the expected offender once any MPO plane is accepted).  Cheap
     * interlocked scalars; DxgkDdiControlInterrupt runs at DISPATCH_LEVEL. */
    if (Adapter != NULL) {
        (VOID)InterlockedExchange(
            &Adapter->ControlInterruptLastType, (LONG)InterruptType);
        (VOID)InterlockedExchange(
            &Adapter->ControlInterruptLastEnable,
            EnableInterrupt ? 1 : 0);
        if (!EnableInterrupt &&
            InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
            (VOID)InterlockedIncrement(
                &Adapter->ControlInterruptVsyncDisableCount);
        }
    }

    /*
     * Stability experiment knob: AgxwSuppressVsync=1 refuses to arm the VSync
     * timer.
     *
     * A GPU-active session ends in IRQL_UNEXPECTED_VALUE (0xC8, all parameters
     * zero) and does so SOONER the more display work runs -- measured 45s with
     * a compositing desktop against 80-120s without. The only thing on the
     * display path with a fixed high rate is this timer: 1209 notifications in
     * roughly twenty seconds (60Hz, period_100ns=166667), each one raising to
     * DIRQL through DxgkCbSynchronizeExecution to call DxgkCbNotifyInterrupt.
     * That is the load-bearing candidate, and this knob is how the experiment
     * gets run without disturbing anything else.
     *
     * Suppressing it stalls a compositor that waits on vblank, so it is a
     * diagnostic, not a fix, and it defaults to off.
     */
    /* DxgkDdiControlInterrupt runs at DISPATCH_LEVEL; the snapshot is what
     * makes this knob legal to consult here at all. */
    if (Adapter != NULL && EnableInterrupt &&
        (suppress = (ULONG)InterlockedCompareExchange(
             &Adapter->TunableSuppressVsync, 0, 0)) != 0u) {
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncLegacyEnabled, 0);
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpoEnabled, 0);
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncMpo2Enabled, 0);
        /*
         * CANCEL, do not merely decline to arm.  ExSetTimer below creates a
         * PERIODIC timer, which keeps firing until ExCancelTimer regardless of
         * DisplayVsyncEnabled, so refusing a later enable did nothing once
         * anything had armed it: measured 2026-08-18 with the knob set, the
         * timer's own callback counter (DisplayVsyncCallbackCount, bumped in
         * AgxwDisplayVsyncTimerCallback) kept climbing 0x360 -> 0x5e9.
         *
         * The knob was therefore a no-op, and every earlier result attributed
         * to it -- including "45s compositing vs 80-120s idle" -- was measured
         * with the timer still running and has to be re-taken.
         */
        if (Adapter->DisplayVsyncTimer != NULL) {
            (VOID)ExCancelTimer(Adapter->DisplayVsyncTimer, NULL);
        }
        return STATUS_SUCCESS;
    }

    if (Adapter == NULL ||
        (InterruptType != DXGK_INTERRUPT_CRTC_VSYNC &&
         InterruptType !=
             DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY &&
         InterruptType !=
             DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2)) {
        if (Adapter != NULL) {
            (VOID)InterlockedIncrement(
                &Adapter->ControlInterruptRefusedCount);
        }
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
        if (InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncLegacyEnabled, 1);
        } else if (InterruptType ==
                   DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncMpoEnabled, 1);
        } else {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncMpo2Enabled, 1);
        }
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 1);
        (VOID)ExSetTimer(Adapter->DisplayVsyncTimer,
                         -(LONGLONG)period100ns,
                         (LONGLONG)period100ns, NULL);
    } else {
        if (InterruptType == DXGK_INTERRUPT_CRTC_VSYNC) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncLegacyEnabled, 0);
        } else if (InterruptType ==
                   DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY) {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncMpoEnabled, 0);
        } else {
            (VOID)InterlockedExchange(
                &Adapter->DisplayVsyncMpo2Enabled, 0);
        }
        LONG any_enabled =
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncLegacyEnabled, 0, 0) |
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncMpoEnabled, 0, 0) |
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncMpo2Enabled, 0, 0);

        (VOID)InterlockedExchange(
            &Adapter->DisplayVsyncEnabled, any_enabled != 0 ? 1 : 0);
        if (any_enabled == 0 && Adapter->DisplayVsyncTimer != NULL) {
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
    BOOLEAN diagnosticsEnabled;
    LONG pendingAtEntry = 0;

    if (adapter == NULL) {
        return;
    }
    diagnosticsEnabled = AgxwDiagnosticsCountersEnabled(adapter);
    if (diagnosticsEnabled) {
        pendingAtEntry = InterlockedCompareExchange(
            &adapter->DisplayPendingPresent.InUse, 0, 0);
        (VOID)InterlockedIncrement(&adapter->DisplayCallbackEntryCount);
        if (pendingAtEntry != 0) {
            (VOID)InterlockedIncrement(
                &adapter->DisplayCallbackEntryPendingCount);
        } else {
            (VOID)InterlockedIncrement(
                &adapter->DisplayCallbackEntryNoPendingCount);
        }
    }
    if (Completion == NULL) {
        if (diagnosticsEnabled) {
            (VOID)InterlockedIncrement(&adapter->DisplayCallbackDropCount);
        }
        return;
    }
    slot = AgxwDisplayReserveCompletionSlot(adapter);
    if (slot == NULL) {
        if (diagnosticsEnabled) {
            (VOID)InterlockedIncrement(&adapter->DisplayCallbackDropCount);
        }
        (VOID)InterlockedExchange(&adapter->DisplayCompletionOverflow, 1);
        (VOID)InterlockedExchange(&adapter->DisplayFlipPoisoned, 1);
        (VOID)InterlockedExchange(&adapter->DisplayFlipPoisonReason,
                                  (LONG)AGXW_FLIP_POISON_NO_SLOT);
        return;
    }
    slot->Sequence = (ULONG64)InterlockedIncrement64(
        &adapter->DisplayCompletionEnqueueSequence);
    slot->Completion = *Completion;
    {
        LONG64 now = KeQueryPerformanceCounter(NULL).QuadPart;

        (VOID)InterlockedExchange64(
            &adapter->DisplayCompletionSlotEnqueueQpc[
                (ULONG)(slot - &adapter->DisplayCompletionSlots[0])],
            now);
        /* PresentScanout returned -> this terminal event arrived.  The entire
         * A407/A408/D589 chain, including every ISR, DPC and work-item hop
         * inside the display transport, is inside this one number. */
        AgxwDisplayAccountWait(
            &adapter->PresentStageDcpTicks,
            &adapter->PresentStageDcpCount,
            &adapter->PresentStageDcpMaxTicks,
            InterlockedExchange64(
                &adapter->PresentArmPresentReturnQpc, 0),
            now);
    }
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, AGXW_DISPLAY_FLIP_READY);
    /* This callback publishes only private flip-retirement work.  The
     * PASSIVE worker sends any later MPO/VSync interrupt and queues that
     * interrupt's matching scheduler DPC itself. */
    (void)AgxwCompletionQueueServiceDpc(adapter);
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

/* Retire cached surfaces whose runtime allocation handle is already dead.
 *
 * The eight-entry cache intentionally keeps a live swap chain mapped so a
 * normal X,Y,Z -> Y,Z,X rotation is allocation-free. It must not keep an
 * obsolete chain after dxgkrnl destroys those allocations, however. A display
 * reference makes DestroyAllocation defer the backing teardown; if the cache
 * waits until it is full before checking exact DCP retirement, each compositor
 * chain transition pins another three fullscreen noncached primaries.
 *
 * This runs only in the sole PASSIVE display worker. DestroyPending is the
 * lifetime discriminator: live swap-chain surfaces remain cached, while a
 * dead surface is unmapped only after AppleDisplay proves that exact v3 token
 * retired. The display reference keeps Allocation valid through the test and
 * UnmapScanout. Reaping happens only after every surface/page reference drops.
 */
static VOID AgxwDisplayReapDestroyedRetiredSurfaces(
    _Inout_ PAGXW_ADAPTER Adapter)
{
    BOOLEAN released = FALSE;
    ULONG index;

    for (index = 0u; index < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; index++) {
        PAGXW_DISPLAY_SCANOUT_SURFACE surface =
            &Adapter->DisplayScanoutSurfaces[index];
        HANDLE allocation;
        uint32_t retired = 0u;
        NTSTATUS status;

        if (!surface->InUse ||
            (InterlockedCompareExchange(
                 &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&
             Adapter->DisplayPendingPresent.Surface == surface)) {
            continue;
        }
        allocation = surface->Allocation;
        if (allocation == NULL ||
            !AgxwDisplayAllocationDestroyPending(Adapter, allocation)) {
            continue;
        }
        if (surface->CleanupOnly) {
            retired = 1u;
        } else {
            status = Adapter->DisplayScanoutInterface.QuerySurfaceRetired(
                Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
                surface->Handle, &retired);
            if (!NT_SUCCESS(status)) {
                continue;
            }
        }
        if (retired == 0u) {
            continue;
        }
        status = Adapter->DisplayScanoutInterface.UnmapScanout(
            Adapter->DisplayScanoutInterface.InterfaceHeader.Context,
            surface->Handle);
        if (!NT_SUCCESS(status)) {
            continue;
        }
        if (InterlockedCompareExchangePointer(
                (PVOID volatile *)&Adapter->DisplayResyncAllocation,
                NULL, allocation) == allocation) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayResyncAddress, 0);
        }
        if (InterlockedCompareExchangePointer(
                (PVOID volatile *)&Adapter->DisplayBltFlipPendingAllocation,
                NULL, allocation) == allocation) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayBltFlipPendingAddress, 0);
        }
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutRetirementCount);
        AgxwDisplayReleaseSurfacePages(Adapter, surface);
        released = TRUE;
    }
    if (released) {
        AgxwReapPendingDestroyAllocations(Adapter);
    }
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
            (VOID)InterlockedExchange(
                &Adapter->DisplayScanoutFallbackBacked,
                surface->FallbackBacked ? 1 : 0);
            (VOID)InterlockedExchange(
                &Adapter->DisplayScanoutReferenceKind,
                surface->PhysicalReferenceCount != 0u
                    ? surface->PhysicalReferences[0].Fallback
                    : AGXW_DISPLAY_REFERENCE_APERTURE);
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
            /* The vsync resync needs an allocation handle it can re-present.
             * Capture it wherever a surface is actually resolved rather than
             * only on the flip-completion path, which may not run. */
            (VOID)InterlockedExchangePointer(
                (PVOID volatile *)&Adapter->DisplayResyncAllocation,
                surface->Allocation);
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
    (VOID)InterlockedExchange(
        &Adapter->DisplayScanoutReferenceKind,
        reference_count != 0u
            ? surface->PhysicalReferences[0].Fallback
            : AGXW_DISPLAY_REFERENCE_APERTURE);
    for (index = 0u; index < reference_count; index++) {
        surface->PhysicalPages[index] =
            surface->PhysicalReferences[index].PhysicalAddress;
        if (surface->PhysicalReferences[index].Fallback ==
                AGXW_DISPLAY_REFERENCE_FALLBACK) {
            surface->FallbackBacked = TRUE;
            (VOID)InterlockedExchange(
                &Adapter->DisplayScanoutFallbackBacked, 1);
        }
    }
    if (!surface->FallbackBacked) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayScanoutFallbackBacked, 0);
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
    /* The pitch DCP is now actually scanning.  Cheap scalar latch so a dump
     * can compare it against the tight width*4 pitch the adopted-scanout
     * contract requires without instrumenting the display transport. */
    if (AgxwDiagnosticsCountersEnabled(Adapter)) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayScanoutLastStride,
            (LONG)Adapter->DisplayScanoutCaps.stride);
    }
    *SurfaceOut = surface;
    return AgxwDisplayGetOrMapResult(
        Adapter, STATUS_SUCCESS, AGXW_DISPLAY_GET_OR_MAP_STAGE_COMPLETE);
}

static VOID AgxwDisplayRecordCompletionMismatch(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ enum agxw_display_completion_mismatch_reason Reason,
    _In_ uint32_t ExpectedToken,
    _In_ ULONG64 ExpectedGeneration,
    _In_ const struct apple_display_present_completion *Completion)
{
    if (!AgxwDiagnosticsCountersEnabled(Adapter) || Completion == NULL)
        return;

    if (Reason == AGXW_DISPLAY_COMPLETION_MISMATCH_NO_PENDING) {
        (VOID)InterlockedIncrement(
            &Adapter->DisplayCompletionNoPendingCount);
    } else if (Reason == AGXW_DISPLAY_COMPLETION_MISMATCH_TOKEN) {
        (VOID)InterlockedIncrement(
            &Adapter->DisplayCompletionTokenMismatchCount);
    }

    /* The PASSIVE display worker is the sole drain owner.  Publish reason
     * last so a concurrent QueryAdapterInfo either sees no first mismatch or
     * the complete expected/received record, never a half-written one. */
    if (InterlockedCompareExchange(
            &Adapter->DisplayCompletionFirstMismatchReason, 0, 0) ==
        AGXW_DISPLAY_COMPLETION_MISMATCH_NONE) {
        (VOID)InterlockedExchange(
            &Adapter->DisplayCompletionFirstExpectedToken,
            (LONG)ExpectedToken);
        (VOID)InterlockedExchange(
            &Adapter->DisplayCompletionFirstReceivedToken,
            (LONG)Completion->swap_id);
        (VOID)InterlockedExchange64(
            &Adapter->DisplayCompletionFirstPendingFlipGeneration,
            (LONG64)ExpectedGeneration);
        (VOID)InterlockedExchange64(
            &Adapter->DisplayCompletionFirstReceivedCompletionGeneration,
            (LONG64)Completion->completion_generation);
        KeMemoryBarrier();
        (VOID)InterlockedCompareExchange(
            &Adapter->DisplayCompletionFirstMismatchReason,
            (LONG)Reason,
            AGXW_DISPLAY_COMPLETION_MISMATCH_NONE);
    }
}

static BOOLEAN AgxwDisplayDrainOneCompletion(_Inout_ PAGXW_ADAPTER Adapter)
{
    PAGXW_DISPLAY_COMPLETION_SLOT slot =
        AgxwDisplayTakeNextCompletion(Adapter);
    LONG pendingInUse;
    uint32_t expectedToken = 0u;
    ULONG64 expectedGeneration = 0u;
    LONG64 drainQpc;

    if (slot == NULL) {
        return FALSE;
    }
    drainQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    /* Terminal event published -> the sole PASSIVE drain owner ran.  One
     * dxgkrnl DPC hop plus one CriticalWorkQueue thread wake. */
    AgxwDisplayAccountWait(
        &Adapter->PresentStageDrainTicks,
        &Adapter->PresentStageDrainCount,
        &Adapter->PresentStageDrainMaxTicks,
        InterlockedExchange64(
            &Adapter->DisplayCompletionSlotEnqueueQpc[
                (ULONG)(slot - &Adapter->DisplayCompletionSlots[0])],
            0),
        drainQpc);
    pendingInUse = InterlockedCompareExchange(
        &Adapter->DisplayPendingPresent.InUse, 0, 0);
    if (pendingInUse != 0) {
        expectedToken = Adapter->DisplayPendingPresent.SwapId;
        expectedGeneration = Adapter->DisplayPendingPresent.Generation;
    }
    if (pendingInUse == 0 || expectedToken != slot->Completion.swap_id) {
        enum agxw_display_completion_mismatch_reason mismatchReason =
            pendingInUse == 0
                ? AGXW_DISPLAY_COMPLETION_MISMATCH_NO_PENDING
                : AGXW_DISPLAY_COMPLETION_MISMATCH_TOKEN;

        AgxwDisplayRecordCompletionMismatch(
            Adapter, mismatchReason, expectedToken, expectedGeneration,
            &slot->Completion);
        /* An uncorrelated terminal event must never release any surface --
         * but it must not kill the display either.
         *
         * DCP delivers completions this driver did not originate: swaps issued
         * before takeover (the boot spinner), and late or duplicate terminal
         * events for a present already retired. Poisoning here was fatal and
         * silent: once poisoned every flip and the vsync control refuse, the
         * VidPn source is never shown again, and the compositor therefore
         * never presents at all -- a black desktop with no error reported
         * anywhere else. Measured: two completions correlated, the third did
         * not, and the desktop never came back (FLIP_POISON reason=4 with
         * DISPLAY_FLIP stuck at generation 2).
         *
         * Dropping the event is the conservative action: no surface is
         * released and no state advances, so a genuinely broken stream still
         * shows up as a stalled flip generation instead of a dead adapter. */
        (VOID)InterlockedIncrement(&Adapter->DisplayUncorrelatedCompletions);
    } else if (slot->Completion.status ==
               APPLE_DISPLAY_PRESENT_COMPLETED) {
        LONG64 completedGeneration = InterlockedCompareExchange64(
            &Adapter->DisplayFlipCompletedGeneration, 0, 0);

        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayCompletionMatchCount);
        }
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCount);
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCompletedCount);
        if ((LONG64)Adapter->DisplayPendingPresent.Generation >
            completedGeneration) {
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipCompletedGeneration,
                (LONG64)Adapter->DisplayPendingPresent.Generation);
            /* A ZERO PrimaryAddress is not a surface, so it must never become
             * the retirement cookie.
             *
             * DisplayFlipDisplayedAddress is what DxgkDdiNotifyInterrupt hands
             * dxgkrnl as DXGK_INTERRUPT_CRTC_VSYNC PhysicalAddress, and a
             * legacy flip is retired ONLY by matching that cookie. Zero matches
             * nothing, so every outstanding flip stops retiring, DWM's present
             * queue never drains, and DWM stops submitting entirely.
             *
             * Captured 0.1.776 with the Start menu open: SET_ADDRESS went
             * flags=0x04 primary=0x2d60000 -> flags=0x01 primary=0x0,
             * DISPLAY_FIRST_FRAME forced went 32 -> 78 (46 forced publications
             * of that zero primary), VSYNC_NOTIFY reported_address became
             * 0x0 while notify kept climbing 5740 -> 14280, and FLIP_PRESENT
             * froze at 255 for the entire time the flyout was up. The panel was
             * not black -- it held the last real frame -- which is exactly what
             * a stalled retirement looks like from the user's side.
             *
             * The panel is still scanning out whatever the last real
             * publication put there, so the honest cookie is the one already
             * recorded. Leave it, and leave Valid alone with it. */
            if (((ULONG)InterlockedCompareExchange(
                     &Adapter->DisplayPendingPresentSetAddressFlags, 0, 0) &
                 AGXW_DISPLAY_FLIP_FLAG_CONTENT_PROMISED) != 0u) {
                (VOID)InterlockedExchange64(
                    &Adapter->DisplayFlipDisplayedAddress,
                    Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart);
                (VOID)InterlockedExchange(
                    &Adapter->DisplayFlipDisplayedAddressValid, 1);
            } else {
                (VOID)InterlockedIncrement64(
                    &Adapter->DisplayFlipZeroCookieRefusals);
            }
            (VOID)InterlockedExchange64(
                &Adapter->DisplayFlipReportedScanoutPa,
                Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart);
            /* The retirement cookie is now latched, but dxgkrnl has NOT been
             * told: for a legacy flip that only happens on the next tick of
             * the free-running vsync timer.  Arm the stage here and close it
             * where the notification is actually published. */
            (VOID)InterlockedExchange64(
                &Adapter->PresentArmRetireVsyncBase,
                InterlockedCompareExchange64(
                    &Adapter->DisplayVsyncCallbackCount, 0, 0));
            (VOID)InterlockedExchange64(
                &Adapter->PresentArmRetireQpc, drainQpc);
            AgxwDisplayPublishLatchedMpoState(
                Adapter, &Adapter->DisplayPendingMpoState);
        }
        (VOID)InterlockedExchange(
            &Adapter->DisplayPendingPresent.InUse, 0);
        RtlZeroMemory(&Adapter->DisplayPendingPresent,
                      sizeof(Adapter->DisplayPendingPresent));
        RtlZeroMemory(&Adapter->DisplayPendingMpoState,
                      sizeof(Adapter->DisplayPendingMpoState));
    } else if (slot->Completion.status ==
               APPLE_DISPLAY_PRESENT_ABANDONED) {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayCompletionMatchCount);
        }
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionCount);
        (VOID)InterlockedIncrement(
            &Adapter->DisplayScanoutCompletionAbandonedCount);
        /* There is no CPU fallback any more.  Finishing a firmware-rejected
         * swap by hand meant writing a full frame into the inherited
         * framebuffer while DCP scanned something else, which advanced the
         * logical CRTC on a frame the panel never showed.  A rejected swap is
         * a failed swap; report it as one. */
        (VOID)InterlockedIncrement(&Adapter->DisplayCompatCopySkippedCount);
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                  (LONG)AGXW_FLIP_POISON_INCOMPAT);
        (VOID)InterlockedExchange(
            &Adapter->DisplayFlipLastStatus,
            (LONG)STATUS_INVALID_DEVICE_STATE);
        (VOID)InterlockedExchange(
            &Adapter->DisplayPendingPresent.InUse, 0);
        RtlZeroMemory(&Adapter->DisplayPendingPresent,
                      sizeof(Adapter->DisplayPendingPresent));
        RtlZeroMemory(&Adapter->DisplayPendingMpoState,
                      sizeof(Adapter->DisplayPendingMpoState));
    } else {
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayCompletionMatchCount);
        }
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
        (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                  (LONG)AGXW_FLIP_POISON_NOT_COMPLETED);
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
    PAGXW_DISPLAY_ALLOCATION_VIEW transferView = View;
    BOOLEAN retryReferenceAcquired = FALSE;

    if (Adapter == NULL || Slot == NULL || View == NULL ||
        Surface == NULL || !Surface->InUse || Surface->CleanupOnly ||
        Surface->Allocation == NULL) {
        return FALSE;
    }
    RtlZeroMemory(&retryView, sizeof(retryView));
    if (View->Allocation == NULL) {
        if (!AgxwReferenceDisplayAllocation(
                Adapter, Surface->Allocation, &retryView)) {
            return FALSE;
        }
        if (AgxwDiagnosticsCountersEnabled(Adapter)) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplayOccludedRetryReferenceAcquiredCount);
        }
        transferView = &retryView;
        retryReferenceAcquired = TRUE;
    }
    if (transferView->Allocation != Surface->Allocation ||
        transferView->Size != Surface->Size ||
        transferView->Width != Surface->Width ||
        transferView->Height != Surface->Height ||
        transferView->Format != Surface->Format ||
        PrimaryAddress.QuadPart != Surface->PrimaryAddress.QuadPart) {
        if (retryReferenceAcquired && retryView.Allocation != NULL) {
            AgxwDereferenceDisplayAllocation(
                Adapter, retryView.Allocation);
            if (AgxwDiagnosticsCountersEnabled(Adapter)) {
                (VOID)InterlockedIncrement(
                    &Adapter->DisplayOccludedRetryReferenceValidationReleasedCount);
            }
        }
        return FALSE;
    }

    Slot->View = *transferView;
    Slot->PrimaryAddress = PrimaryAddress;
    Slot->Generation = Generation;
    /* Transfer exactly one FIFO retry reference. This clears the worker's
     * local owner when present, or the helper's newly acquired owner when the
     * caller's view is empty. */
    transferView->Allocation = NULL;
    if (retryReferenceAcquired &&
        AgxwDiagnosticsCountersEnabled(Adapter)) {
        (VOID)InterlockedIncrement(
            &Adapter->DisplayOccludedRetryReferenceAcquiredTransferredCount);
    }
    KeMemoryBarrier();
    (VOID)InterlockedExchange(
        &Slot->Ready, AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED);
    return TRUE;
}

static VOID AgxwDisplayRecordWorkerBreak(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ enum agxw_display_worker_break_reason Reason)
{
    if (!AgxwDiagnosticsCountersEnabled(Adapter) ||
        Reason <= AGXW_DISPLAY_WORKER_BREAK_NONE ||
        Reason >= AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT) {
        return;
    }
    (VOID)InterlockedExchange(
        &Adapter->DisplayWorkerLastBreakReason, (LONG)Reason);
    (VOID)InterlockedIncrement(&Adapter->DisplayWorkerBreakCount[Reason]);
}

static VOID AgxwDisplayFlipWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;
    HANDLE gpu_write_blocked_allocation = NULL;

    if (adapter == NULL) {
        return;
    }
    /* Work item published -> a CriticalWorkQueue thread actually ran it.  Both
     * the flip start and the completion drain pay this wake. */
    AgxwDisplayAccountWait(
        &adapter->PresentWakeFlipWorkerTicks,
        &adapter->PresentWakeFlipWorkerCount,
        &adapter->PresentWakeFlipWorkerMaxTicks,
        InterlockedExchange64(&adapter->DisplayFlipWorkerQueueQpc, 0),
        KeQueryPerformanceCounter(NULL).QuadPart);
    for (;;) {
        PAGXW_DISPLAY_FLIP_SLOT slot;
        AGXW_DISPLAY_ALLOCATION_VIEW view;
        AGXW_DISPLAY_MPO_STATE mpo_state;
        PAGXW_DISPLAY_MPO_STATE slot_mpo_state;
        PHYSICAL_ADDRESS address;
        ULONG set_address_flags = 0u;
        BOOLEAN seed_candidate = FALSE;
        ULONG64 generation;
        BOOLEAN deferred = FALSE;
        LONG64 presentReturnQpc = 0;
        LONG64 dequeueQpc = 0;
        NTSTATUS status;
        enum agxw_display_worker_break_reason breakReason =
            AGXW_DISPLAY_WORKER_BREAK_NONE;

        while (AgxwDisplayDrainOneCompletion(adapter)) {
            /* Drain exact terminal events before starting another present. */
        }
        (VOID)InterlockedExchange(
            &adapter->DisplayRetirementReapRequested, 0);
        AgxwDisplayReapDestroyedRetiredSurfaces(adapter);
        if (InterlockedCompareExchange(
                &adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            breakReason = InterlockedCompareExchange(
                              &adapter->DisplayCompletionOverflow, 0, 0) != 0
                              ? AGXW_DISPLAY_WORKER_BREAK_COMPLETION_OVERFLOW
                              : AGXW_DISPLAY_WORKER_BREAK_POISONED;
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayPowerWakeTransition, 0, 0) != 0) {
            breakReason = AGXW_DISPLAY_WORKER_BREAK_POWER_WAKE;
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayCompletionOverflow, 0, 0) != 0) {
            breakReason = AGXW_DISPLAY_WORKER_BREAK_COMPLETION_OVERFLOW;
        } else if (InterlockedCompareExchange(
                       &adapter->DisplayPendingPresent.InUse, 0, 0) != 0) {
            breakReason = AGXW_DISPLAY_WORKER_BREAK_PENDING_PRESENT;
        }
        if (breakReason != AGXW_DISPLAY_WORKER_BREAK_NONE) {
            AgxwDisplayRecordWorkerBreak(adapter, breakReason);
            break;
        }
        /* There is only one retained MPO3 completion slot.  Do not consume
         * another physical flip until the exact completed PresentId has been
         * reported to dxgkrnl; otherwise a transient synchronized-notify
         * failure could silently overwrite the retirement dependency. */
        if (InterlockedCompareExchange(
                &adapter->DisplayMpo3CompletionPending, 0, 0) != 0) {
            AgxwDisplayRecordWorkerBreak(
                adapter, AGXW_DISPLAY_WORKER_BREAK_MPO_COMPLETION);
            break;
        }
        slot = AgxwDisplayTakeNextFlip(adapter);
        if (slot == NULL) {
            AgxwDisplayRecordWorkerBreak(
                adapter, AGXW_DISPLAY_WORKER_BREAK_NO_READY_SLOT);
            break;
        }
        dequeueQpc = KeQueryPerformanceCounter(NULL).QuadPart;
        /* Slot published by SetVidPnSourceAddress -> dequeued here.  One
         * DxgkCbQueueDpc hop plus one work-item thread wake. */
        AgxwDisplayAccountWait(
            &adapter->PresentStageQueueTicks,
            &adapter->PresentStageQueueCount,
            &adapter->PresentStageQueueMaxTicks,
            InterlockedExchange64(
                &adapter->DisplayFlipSlotQueueQpc[
                    (ULONG)(slot - &adapter->DisplayFlipSlots[0])], 0),
            dequeueQpc);
        view = slot->View;
        address = slot->PrimaryAddress;
        set_address_flags = adapter->DisplayFlipSlotSetAddressFlags[
            (ULONG)(slot - &adapter->DisplayFlipSlots[0])];
        generation = slot->Generation;
        RtlZeroMemory(&mpo_state, sizeof(mpo_state));
        slot_mpo_state = AgxwDisplayMpoStateForSlot(adapter, slot);
        if (slot_mpo_state != NULL)
            mpo_state = *slot_mpo_state;

        /* Triton renders through a nested Honeykrisp runtime device, while
         * DXGI queues Present through the outer runtime device. A CPU fence
         * between those devices is neither required nor reliable: the KMD
         * already owns the exact backing-page write lifetime. Leave the slot
         * READY until completion clears gpu_dirty, then let the completion
         * path wake this worker. */
        if (mpo_state.Kind == AGXW_DISPLAY_MPO_NONE || mpo_state.Enabled) {
            KeEnterCriticalRegion();
            ExAcquirePushLockExclusive(&adapter->DeviceLock);
            if (AgxwDisplayAllocationGpuWritePendingLocked(
                    adapter, view.Allocation)) {
                gpu_write_blocked_allocation = view.Allocation;
            } else if (AgxwDisplayAllocationNeverWrittenLocked(
                           adapter, view.Allocation) &&
                       InterlockedCompareExchange64(
                           &adapter->DisplayFlipCompletedGeneration,
                           0, 0) != 0) {
                /* The named primary has never held a completed GPU write, and
                 * something correct is already on the panel.
                 *
                 * AgxwBackingPoolLeaseLocked zeroes every new lease, so a
                 * primary created for a new swapchain is black until its first
                 * render retires.  The pending-write check above cannot see
                 * this: nothing is in flight into a buffer nobody has drawn
                 * into yet.  Publishing it puts a fully black frame on the
                 * panel, which is exactly what opening an app looked like --
                 * measured 0.1.712 with SCANOUT_FULL byte_or=0x00
                 * nonzero_pages=0/1450 while the flip completed normally, and
                 * measured again on 0.1.696 during a Notepad open.
                 *
                 * Hold the flip instead.  The panel keeps the previous, correct
                 * frame and this flip completes as soon as the first real
                 * render retires; the worker already re-arms on that edge, so
                 * no new wake path is needed.  This publishes strictly LATER,
                 * never earlier, so no cache maintenance is skipped and no
                 * fence is exposed before its bytes are visible.
                 *
                 * Bounded, because a legitimately black primary is legal: a
                 * lock screen or a blanked desktop must not wedge the panel
                 * forever. */
                /* Hold on the PROMISE, not on a clock.
                 *
                 * A never-written primary named by an address-set that carries
                 * no content promise must never reach DCP: dxgkrnl is
                 * transferring scanout ownership to a freshly created,
                 * zero-filled chain member, and DWM -- being damage-driven --
                 * will not compose into it until the next damage event. That is
                 * seconds away when the desktop is otherwise static, which is
                 * exactly the reported symptom: the panel blanks on app open
                 * and returns the moment the user touches anything.
                 *
                 * No timeout can fix that, and 0.1.713 through 0.1.715 proved
                 * it: every bound simply chose how long the panel showed black
                 * before showing it anyway (held=192 forced=24 with
                 * SCANOUT_FULL byte_or=0x00 across all 1450 pages). So this
                 * case has no bound at all. The panel keeps the previous
                 * surface, which the surface cache still holds mapped, until
                 * the first completed GPU write lands. Allocation destruction
                 * and VidPn teardown release it, not wall time.
                 *
                 * A never-written primary named by a real FlipImmediate or
                 * FlipOnNextVSync address-set is a different claim: dxgkrnl
                 * says a present happened, so content is expected and a
                 * driver-side disagreement must stay bounded. That keeps the
                 * pass budget. */
                /* BOUNDED, and it must stay bounded until holding actually
                 * PARKS this worker.
                 *
                 * Holding does not park anything: it breaks the dequeue loop
                 * and the worker is re-invoked immediately from the scheduler
                 * DPC's pass loop, so whatever bounds the hold is also the only
                 * thing bounding the spin. 0.1.715 learned this with a
                 * two-second deadline (held=90121) and 0.1.717 learned it again
                 * with no bound at all (held=1138296, forced=0) -- both starved
                 * completion into poisoning paging, and a poisoned firmware
                 * gates the ISR so the level-triggered mailbox FIFO never
                 * drained.
                 *
                 * The semantics below are still right: an address-set with no
                 * content promise should hold indefinitely, because DWM is
                 * damage-driven and will not compose into a freshly zeroed
                 * chain member until the next damage. Implementing that needs
                 * the worker to stop re-evaluating a held generation until a
                 * GPU write actually completes -- a real park, not a break. The
                 * flags are recorded and carried for that work; until it
                 * exists, both cases share the pass budget. */
                seed_candidate = TRUE;
                if (InterlockedIncrement(
                        &adapter->DisplayFirstFrameHoldPasses) <=
                    (LONG)AGXW_DISPLAY_FIRST_FRAME_HOLD_TICKS) {
                    gpu_write_blocked_allocation = view.Allocation;
                    (VOID)InterlockedIncrement64(
                        &adapter->DisplayFirstFrameHeldCount);
                } else {
                    /* Budget spent: publish anyway, and RESET so the next
                     * never-written primary gets its own hold budget.  Leaving
                     * the counter latched above the bound would make the very
                     * first forced publication disable the gate for the rest
                     * of the boot -- every later app open would blank again,
                     * and the counters would still look like the gate was
                     * working. */
                    (VOID)InterlockedExchange(
                        &adapter->DisplayFirstFrameHoldPasses, 0);
                    (VOID)InterlockedIncrement64(
                        &adapter->DisplayFirstFrameForcedCount);
                }
            } else {
                (VOID)InterlockedExchange(
                    &adapter->DisplayFirstFrameHoldPasses, 0);
            }
            ExReleasePushLockExclusive(&adapter->DeviceLock);
            KeLeaveCriticalRegion();
        }
        if (gpu_write_blocked_allocation != NULL) {
            AgxwDisplayRecordWorkerBreak(
                adapter, AGXW_DISPLAY_WORKER_BREAK_GPU_WRITE_PENDING);
            break;
        }

        (VOID)InterlockedExchange64(
            &adapter->DisplayFlipDequeuedGeneration, (LONG64)generation);

        if (InterlockedCompareExchange(
                &adapter->DisplayScanoutMode, 0, 0) ==
            AGXW_DISPLAY_SCANOUT_UNAVAILABLE) {
            /* DIAGNOSTIC_CPU was the full-frame CPU copy, and that is gone.
             * Refuse rather than silently presenting nothing: a mode that
             * cannot put a pixel on the panel must not report success. */
            status = STATUS_NOT_SUPPORTED;
            (VOID)InterlockedIncrement(
                &adapter->DisplayCompatCopySkippedCount);
        } else {
            PAGXW_DISPLAY_SCANOUT_SURFACE surface = NULL;
            uint32_t swap_id = 0u;

            if (mpo_state.Kind != AGXW_DISPLAY_MPO_NONE &&
                !mpo_state.Enabled) {
                status = STATUS_SUCCESS;
            } else {
                status = AgxwDisplayGetOrMapSurface(
                    adapter, &view, address, generation, &surface);
            }
            /* Seed a never-written primary from what the panel is already
             * showing, so a content-free ownership transition publishes a
             * truthful frame instead of a zeroed one.
             *
             * Off by default. See TunableDisplaySeedPolicy for why this is a
             * knob and not a behaviour: a production miniport does not seed,
             * and whether this removes the blank tells us which defect we
             * actually have. */
            if (NT_SUCCESS(status) && surface != NULL &&
                seed_candidate &&
                InterlockedCompareExchange(
                    &adapter->TunableDisplaySeedPolicy, 0, 0) != 0) {
                PAGXW_DISPLAY_SCANOUT_SURFACE displayed = NULL;
                ULONG scan;

                /* Pick the seed source by GENERATION, not by matching the
                 * displayed ADDRESS.
                 *
                 * Matching the address is what made seeding dead code. An
                 * APERTURE segment is addressed from zero, so dxgkrnl
                 * legitimately flips the primary to offset 0x0 -- traced live
                 * while the Start menu was open: SET_ADDRESS primary=0x0
                 * flags=4 (FlipOnNextVSync). DisplayFlipDisplayedAddress then
                 * holds 0, no cached surface carries PrimaryAddress 0, the
                 * search finds nothing, and the never-written primary is
                 * published zero-filled. That is the blank, and the counters
                 * show it exactly: DISPLAY_FIRST_FRAME went held 80 -> 288 and
                 * forced 10 -> 36 across one episode, twenty-six black frames,
                 * while DISPLAY_SEED stayed at seeds=1 for the whole boot.
                 *
                 * The most recently completed surface is what the panel is
                 * actually showing, and its generation says so without
                 * reference to any address. Zero is a real offset here; it must
                 * never be read as "nothing". */
                for (scan = 0u;
                     scan < AGXW_DISPLAY_SCANOUT_SURFACE_COUNT; scan++) {
                    PAGXW_DISPLAY_SCANOUT_SURFACE candidate =
                        &adapter->DisplayScanoutSurfaces[scan];

                    if (candidate->InUse && !candidate->CleanupOnly &&
                        candidate != surface &&
                        candidate->PhysicalPages != NULL &&
                        candidate->PhysicalReferenceCount ==
                            surface->PhysicalReferenceCount &&
                        (displayed == NULL ||
                         candidate->LastUseGeneration >
                             displayed->LastUseGeneration)) {
                        displayed = candidate;
                    }
                }
                if (displayed != NULL &&
                    surface->PhysicalPages != NULL &&
                    surface->PhysicalReferenceCount != 0u) {
                    NTSTATUS seed;

                    KeEnterCriticalRegion();
                    ExAcquirePushLockExclusive(&adapter->DeviceLock);
                    seed = AgxwDisplaySeedScanoutPagesLocked(
                        adapter, displayed->PhysicalPages,
                        surface->PhysicalPages,
                        surface->PhysicalReferenceCount, FALSE);
                    ExReleasePushLockExclusive(&adapter->DeviceLock);
                    KeLeaveCriticalRegion();
                    if (!NT_SUCCESS(seed)) {
                        (VOID)InterlockedIncrement64(
                            &adapter->DisplaySeedFailureCount);
                    }
                }
            }
            if (NT_SUCCESS(status)) {
                uint64_t scanout_pa =
                    (surface != NULL && surface->PhysicalPages != NULL &&
                     surface->PhysicalReferenceCount != 0u)
                        ? surface->PhysicalPages[0]
                        : 0u;
                uint32_t reference_kind =
                    (surface != NULL &&
                     surface->PhysicalReferenceCount != 0u)
                        ? surface->PhysicalReferences[0].Fallback
                        : AGXW_DISPLAY_REFERENCE_APERTURE;

                AgxwDisplayRecordScanoutEvent(
                    adapter, AGXW_SCANOUT_EVENT_PRESENTED, generation,
                    surface != NULL ? surface->Allocation : NULL, address,
                    scanout_pa, reference_kind);
                (VOID)InterlockedIncrement(
                    &adapter->DisplayScanoutPresentAttemptCount);
                {
                    LARGE_INTEGER present_start =
                        KeQueryPerformanceCounter(NULL);
                    LARGE_INTEGER present_end;
                    LONG64 present_delta;

                    /* Dequeue -> the DCP call.  Surface cache lookup, and on a
                     * fallback-backed primary the whole per-present copy. */
                    AgxwDisplayAccountWait(
                        &adapter->PresentStageMapTicks,
                        &adapter->PresentStageMapCount,
                        &adapter->PresentStageMapMaxTicks,
                        dequeueQpc, present_start.QuadPart);
                    status =
                        adapter->DisplayScanoutInterface.PresentScanout(
                            adapter->DisplayScanoutInterface
                                .InterfaceHeader.Context,
                            (mpo_state.Kind != AGXW_DISPLAY_MPO_NONE &&
                             !mpo_state.Enabled)
                                ? NULL
                                : surface->Handle,
                            &swap_id);
                    present_end = KeQueryPerformanceCounter(NULL);
                    presentReturnQpc = present_end.QuadPart;
                    present_delta =
                        present_end.QuadPart - present_start.QuadPart;
                    if (present_delta > 0) {
                        LONG64 previous_max;

                        (VOID)InterlockedExchangeAdd64(
                            &adapter->DisplayPresentScanoutTicks,
                            present_delta);
                        (VOID)InterlockedIncrement64(
                            &adapter->DisplayPresentScanoutCount);
                        do {
                            previous_max = InterlockedCompareExchange64(
                                &adapter->DisplayPresentScanoutMaxTicks,
                                0, 0);
                            if (present_delta <= previous_max)
                                break;
                        } while (InterlockedCompareExchange64(
                                     &adapter->DisplayPresentScanoutMaxTicks,
                                     present_delta, previous_max) !=
                                 previous_max);
                    }
                }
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
                    (VOID)InterlockedExchange(
                        &adapter->DisplayPendingPresentSetAddressFlags,
                        (LONG)set_address_flags);
                    /* The physical base DCP is actually scanning for this
                     * present -- what dxgkrnl must be handed at vsync to
                     * retire the flip.  Captured by value here. */
                    adapter->DisplayPendingScanoutBasePa =
                        (surface != NULL &&
                         surface->PhysicalPages != NULL &&
                         surface->PhysicalReferenceCount != 0u)
                            ? surface->PhysicalPages[0]
                            : 0u;
                    adapter->DisplayPendingPresent.Generation = generation;
                    adapter->DisplayPendingMpoState = mpo_state;
                    /* Arm the asynchronous tail: everything from here to the
                     * present completion callback belongs to DCP transport. */
                    (VOID)InterlockedExchange64(
                        &adapter->PresentArmPresentReturnQpc,
                        presentReturnQpc);
                    if (AgxwDiagnosticsCountersEnabled(adapter)) {
                        (VOID)InterlockedExchange(
                            &adapter->DisplayPendingDiagToken,
                            (LONG)swap_id);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayPendingDiagGeneration,
                            (LONG64)generation);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayPendingDiagStartQpc,
                            presentReturnQpc);
                    }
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
                            &adapter->DisplayFlipDisplayedAddressValid, 1);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayFlipReportedScanoutPa,
                            address.QuadPart);
                        AgxwDisplayPublishLatchedMpoState(
                            adapter, &mpo_state);
                        /* Remember what is on the panel so the vsync resync
                         * can re-present the same allocation without walking
                         * the surface cache at DISPATCH_LEVEL.
                         *
                         * Never store NULL here.  This used to write the
                         * pending surface unconditionally, so a completion
                         * that arrived with no pending surface CLEARED a
                         * handle the other capture sites had already taken --
                         * and nothing put it back, because the cache-hit
                         * capture only runs when a present arrives and the
                         * resync exists precisely because presents never
                         * arrive.  Measured on 0.1.587 as DISPLAY_RESYNC
                         * queued=0 bail=3 (no allocation captured) while
                         * SCANOUT_BACKING reported fallback_backed=1 and
                         * FLIP_ALLOC 3024x1964 was captured. */
                        if (adapter->DisplayPendingPresent.Surface != NULL) {
                            (VOID)InterlockedExchangePointer(
                                (PVOID volatile *)
                                    &adapter->DisplayResyncAllocation,
                                adapter->DisplayPendingPresent.Surface
                                    ->Allocation);
                        }
                        (VOID)InterlockedExchange(
                            &adapter->DisplayPendingPresent.InUse, 0);
                        RtlZeroMemory(&adapter->DisplayPendingPresent,
                                      sizeof(adapter->DisplayPendingPresent));
                        RtlZeroMemory(&adapter->DisplayPendingMpoState,
                                      sizeof(adapter->DisplayPendingMpoState));
                    }
                } else if (NT_SUCCESS(status)) {
                    status = STATUS_DEVICE_PROTOCOL_ERROR;
                    (VOID)InterlockedExchange(
                        &adapter->DisplayFlipPoisoned, 1);
                } else if (status == STATUS_GRAPHICS_PRESENT_OCCLUDED) {
                    LONG64 completedGeneration =
                        InterlockedCompareExchange64(
                            &adapter->DisplayFlipCompletedGeneration, 0, 0);

                    if (AgxwDiagnosticsCountersEnabled(adapter)) {
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayOccludedStatusCount);
                    }

                    /* SetAddress already returned SUCCESS.  While Windows
                     * intentionally keeps the child in D3, publish this one
                     * generation through the inherited framebuffer so the
                     * synchronized CRTC stream truthfully advances instead
                     * of timing out -- but publishing it cost a full-frame CPU
                     * copy into a buffer the panel was not scanning, so the
                     * generation is simply left unadvanced now.  Child D0 must
                     * still retry the same slot so later CDD writes are
                     * scanned directly even if no new SetAddress arrives. */
                    if (completedGeneration < (LONG64)generation) {
                        if (AgxwDiagnosticsCountersEnabled(adapter)) {
                            (VOID)InterlockedIncrement(
                                &adapter->DisplayOccludedImmediateRetireCount);
                        }
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayCompatCopySkippedCount);
                        /* RETIRE the occluded flip instead of leaving the
                         * generation unadvanced.
                         *
                         * The reasoning above was written when publishing a
                         * generation cost a full-frame CPU copy into a buffer
                         * the panel was not scanning, so leaving it unadvanced
                         * was the cheaper of two bad options. DIRECT_V3 has no
                         * copy: advancing costs nothing now.
                         *
                         * Leaving it unadvanced is what freezes the desktop.
                         * dxgkrnl holds an outstanding flip that never retires,
                         * stops issuing SetVidPnSourceAddress, and the panel
                         * sits on its last frame until the source comes back --
                         * measured as a hard freeze for as long as Search is
                         * open, because Search keeps the source hidden.
                         *
                         * Retiring is truthful. The flip IS finished: it had
                         * nowhere visible to land and never will, so there is
                         * nothing left to wait for. No swap is invented, which
                         * is what made 0.1.757's SUCCESS return strand the
                         * caller and TDR the adapter. The displayed address is
                         * deliberately NOT touched, because nothing new
                         * reached the panel and the retirement cookie must
                         * keep naming what is actually on it. */
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutCompletionCount);
                        (VOID)InterlockedIncrement(
                            &adapter->DisplayScanoutCompletionCompletedCount);
                        (VOID)InterlockedExchange64(
                            &adapter->DisplayFlipCompletedGeneration,
                            (LONG64)generation);
                        /* Retired, so it is NOT deferred.
                         *
                         * Deferring keeps the slot and makes the worker
                         * `continue` onto the same generation again. Combined
                         * with the retirement above that is a loop: the flip is
                         * complete and still queued, so it is re-processed
                         * forever. 0.1.759 shipped exactly that and turned an
                         * intermittent flyout freeze into a reliable one.
                         *
                         * A retired flip has to leave the queue like any other
                         * completed flip: fall through, release the slot, drop
                         * the allocation reference. Deferral is only for a flip
                         * that still has to be retried later. */
                        deferred = FALSE;
                    } else {
                        if (AgxwDiagnosticsCountersEnabled(adapter)) {
                            (VOID)InterlockedIncrement(
                                &adapter->DisplayOccludedDeferAttemptCount);
                        }
                        if (AgxwDisplayDeferOccludedFlip(
                                adapter, slot, &view, address, generation,
                                surface)) {
                            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                                (VOID)InterlockedIncrement(
                                    &adapter->DisplayOccludedDeferSuccessCount);
                            }
                            deferred = TRUE;
                        } else {
                            if (AgxwDiagnosticsCountersEnabled(adapter)) {
                                (VOID)InterlockedIncrement(
                                    &adapter->DisplayOccludedDeferFailureCount);
                            }
                        }
                    }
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
        /* The current slot is now genuinely free.  A queue-full CDD retry
         * performed before AgxwDisplayReleaseFlipSlot was guaranteed to see
         * all slots busy again, relatch itself, and then remain stranded once
         * this worker went idle.  Take the last-writer-wins request only after
         * releasing the slot so an idle desktop's final copied frame is
         * always publishable.  A concurrent newer CDD request either wins
         * this exchange or occupies another slot; both outcomes preserve the
         * newest available frame. */
        {
            HANDLE pending = (HANDLE)InterlockedExchangePointer(
                (PVOID volatile *)&adapter->DisplayBltFlipPendingAllocation,
                NULL);

            if (pending != NULL) {
                PHYSICAL_ADDRESS pending_address;

                pending_address.QuadPart = InterlockedCompareExchange64(
                    &adapter->DisplayBltFlipPendingAddress, 0, 0);
                (VOID)InterlockedIncrement(
                    &adapter->DisplayBltFlipRequeueCount);
                (void)AgxwDisplayQueueFlipForBlt(
                    adapter, pending, pending_address);
            }
        }
    }
    (VOID)InterlockedExchange(&adapter->DisplayFlipWorkQueued, 0);
    KeMemoryBarrier();
    /* Close the producer race around WorkQueued: a SetAddress/DPC that
     * published while this worker was active could not queue another item. */
    if (gpu_write_blocked_allocation != NULL) {
        BOOLEAN still_pending;

        /* Completion can race the WorkQueued clear: if it finalized before
         * the clear, its wake observed this worker as active. Recheck after
         * publication so either this side or the completion side queues the
         * now-runnable flip, with no polling loop while the write is live. */
        KeEnterCriticalRegion();
        ExAcquirePushLockExclusive(&adapter->DeviceLock);
        still_pending = AgxwDisplayAllocationGpuWritePendingLocked(
            adapter, gpu_write_blocked_allocation);
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        if (!still_pending)
            AgxwQueueDisplayFlipWorker(adapter);
    } else {
        AgxwQueueDisplayFlipWorker(adapter);
    }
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
        InterlockedCompareExchange(
            &Adapter->DisplayRetirementReapRequested, 0, 0) != 0 ||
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
        (VOID)InterlockedExchange64(
            &Adapter->DisplayFlipWorkerQueueQpc,
            KeQueryPerformanceCounter(NULL).QuadPart);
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
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                      (LONG)AGXW_FLIP_POISON_OTHER);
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
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                      (LONG)AGXW_FLIP_POISON_OTHER);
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
            (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisonReason,
                                      (LONG)AGXW_FLIP_POISON_OTHER);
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
    (VOID)InterlockedExchange(&Adapter->FlipAllocWidth, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocHeight, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocFormat, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocSizeLow, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocSizeHigh, 0);
    (VOID)InterlockedExchange(&Adapter->FlipAllocShadowPages, 0);
}

/* SetVidPnSourceAddress is callable at DISPATCH_LEVEL.  Its diagnostics must
 * never acquire DeviceLock: a contended executive pushlock waits and bugchecks
 * 0xB8 from dxgkrnl's DPC.  AgxwReferenceDisplayAllocation has already taken a
 * lock-free interlocked lifetime reference and copied this immutable shape, so
 * publish that same accepted view instead of looking the handle up again. */
static VOID AgxwTraceSetAddressAllocationView(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ const AGXW_DISPLAY_ALLOCATION_VIEW *View)
{
    if (Adapter == NULL || View == NULL)
        return;
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocWidth, (LONG)View->Width);
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocHeight, (LONG)View->Height);
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocFormat, (LONG)View->Format);
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocSizeLow, (LONG)(UINT32)View->Size);
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocSizeHigh, (LONG)(UINT32)(View->Size >> 32));
    (VOID)InterlockedExchange(
        &Adapter->FlipAllocShadowPages, (LONG)View->ShadowPageCount);
}

static NTSTATUS AgxwTraceSetAddressResult(
    _Inout_ PAGXW_ADAPTER Adapter,
    _In_ NTSTATUS Status,
    _In_ enum agxw_set_address_reject_reason Reason)
{
    if (Adapter != NULL) {
        if (Reason == AGXW_SET_ADDRESS_ACCEPTED) {
            (VOID)InterlockedIncrement(
                &Adapter->DisplaySetAddressAcceptedCount);
        } else {
            (VOID)InterlockedIncrement(
                &Adapter->DisplaySetAddressRejectedCount);
        }
        (VOID)InterlockedExchange(
            &Adapter->SetAddressTrace.SetAddressStatus, (LONG)Status);
        (VOID)InterlockedExchange(
            &Adapter->SetAddressTrace.SetAddressRejectReason,
            (LONG)Reason);
        AgxwWriteSetAddressTrace(
            Adapter,
            NT_SUCCESS(Status) ? AGXW_DIAG_PERSIST_SUCCESS
                               : AGXW_DIAG_PERSIST_FAILURE);
    }
    return Status;
}

_Use_decl_annotations_
/* -------------------------------------------------------------------------
 * Multi-plane overlay -- the minimum that makes DWM flip instead of blt.
 *
 * DWM builds a BLT-model swapchain on this adapter (measured: three back
 * buffers created with pPrimaryDesc == NULL plus a separate primary,
 * pfnRotateResourceIdentities never called once, DXGI DDI SetDisplayMode used,
 * and every present arriving as DxgkDdiPresent Blt -- CDD_PRESENT blt=69 with
 * FLIP_PRESENT entry=0).  That happens even though the adapter already reports
 * SupportDirectFlip, FlipCaps.FlipIndependent and DdiPresentForIFlip, and the
 * runtime never once calls the UMD's CheckDirectFlipSupport -- so the refusal
 * is made above the user-mode driver, from adapter capability alone.  The one
 * capability still missing is multi-plane overlay, which is the path modern
 * DWM uses to put its composition surface on screen.
 *
 * This is deliberately the SMALLEST honest MPO: exactly one RGB plane (DWM's
 * own primary), no scaling, no rotation, no YUV, no post-composition.  Anything
 * else is refused, so the runtime can only ever hand us the one configuration
 * the DCP scanout path already implements -- pointing the panel at a different
 * allocation, which is precisely what DxgkDdiSetVidPnSourceAddress does today.
 * The flip itself therefore reuses that exact queue rather than adding a second
 * scanout mechanism.
 * ------------------------------------------------------------------------- */

/* MPO3 -- the WDDM 2.1 revision of the pair above.  DRIVER_INITIALIZATION_DATA
 * only has members to hold these from _WDDM2_1 onwards, which is the whole
 * reason AGXW_DDI_INTERFACE_VERSION is 0x6003 and not 0x5023. */
static BOOLEAN AgxwMpoRectIsFullMode(
    _In_ PAGXW_ADAPTER Adapter, _In_ const RECT *Rect)
{
    return Rect != NULL && Rect->left == 0 && Rect->top == 0 &&
        Rect->right == (LONG)Adapter->DisplayScanoutCaps.width &&
        Rect->bottom == (LONG)Adapter->DisplayScanoutCaps.height &&
        Rect->right > Rect->left && Rect->bottom > Rect->top;
}

static BOOLEAN AgxwMpoAllocationIsScanoutCompatible(
    _Inout_ PAGXW_ADAPTER Adapter, _In_ HANDLE Allocation)
{
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    BOOLEAN compatible;

    if (Allocation == NULL ||
        !AgxwReferenceDisplayAllocation(Adapter, Allocation, &view)) {
        return FALSE;
    }
    compatible =
        view.Width == Adapter->DisplayScanoutCaps.width &&
        view.Height == Adapter->DisplayScanoutCaps.height &&
        (view.Format == D3DDDIFMT_A8R8G8B8 ||
         view.Format == D3DDDIFMT_X8R8G8B8);
    AgxwDereferenceDisplayAllocation(Adapter, view.Allocation);
    return compatible;
}

static BOOLEAN AgxwMpo3AttributesSupported(
    _In_ PAGXW_ADAPTER Adapter,
    _In_ const DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES3 *Attributes)
{
    return Attributes != NULL && Attributes->Flags.Value == 0u &&
        Attributes->Rotation == D3DDDI_ROTATION_IDENTITY &&
        Attributes->Blend.Value == 0u &&
        Attributes->ColorSpaceType ==
            D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 &&
        AgxwMpoRectIsFullMode(Adapter, &Attributes->SrcRect) &&
        AgxwMpoRectIsFullMode(Adapter, &Attributes->DstRect) &&
        AgxwMpoRectIsFullMode(Adapter, &Attributes->ClipRect);
}

/* Plane-off is a physical scanout transition, not VidPN source withdrawal.
 * Queue it through the same PASSIVE DCP FIFO as an enabled flip so the old
 * user allocation remains pinned until inherited scanout actually latches,
 * and only then retire the MPO3 PresentId.  This producer has the same DIRQL
 * constraints as SetVidPnSourceAddress: fixed storage and interlocks only. */
static NTSTATUS AgxwDisplayQueueMpoPlaneDisable(
    PAGXW_ADAPTER Adapter, const AGXW_DISPLAY_MPO_STATE *MpoState)
{
    PAGXW_DISPLAY_FLIP_SLOT slot;
    PAGXW_DISPLAY_MPO_STATE slot_state;
    LONG64 generation;

    if (Adapter == NULL || MpoState == NULL || MpoState->Enabled ||
        MpoState->Kind == AGXW_DISPLAY_MPO_NONE ||
        Adapter->DxgkInterface.DxgkCbQueueDpc == NULL ||
        !Adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwDisplayPublicationEnter(Adapter))
        return STATUS_DEVICE_NOT_READY;
    if (InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        AgxwDisplayPublicationLeave(Adapter);
        return STATUS_DEVICE_NOT_READY;
    }
    slot = AgxwDisplayReserveFlipSlot(Adapter);
    if (slot == NULL) {
        AgxwDisplayPublicationLeave(Adapter);
        return STATUS_DEVICE_BUSY;
    }
    generation = InterlockedIncrement64(&Adapter->DisplayFlipGeneration);
    if (generation <= 0) {
        (VOID)InterlockedExchange64(&Adapter->DisplayFlipGeneration, 1);
        generation = 1;
    }
    RtlZeroMemory(&slot->View, sizeof(slot->View));
    slot->PrimaryAddress.QuadPart = 0;
    slot->Generation = (ULONG64)generation;
    slot_state = AgxwDisplayMpoStateForSlot(Adapter, slot);
    if (slot_state == NULL) {
        AgxwDisplayReleaseFlipSlot(slot);
        AgxwDisplayPublicationLeave(Adapter);
        return STATUS_INVALID_DEVICE_STATE;
    }
    *slot_state = *MpoState;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, AGXW_DISPLAY_FLIP_READY);
    AgxwDisplayPublicationLeave(Adapter);
    /* Slot publication is service demand, not a scheduler interrupt. */
    (VOID)AgxwCompletionQueueServiceDpc(Adapter);
    return STATUS_SUCCESS;
}

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
/* DxgkDdiGetMultiPlaneOverlayCaps is 2.2, not 2.1: at 0x6003 dxgkrnl learns
 * the same facts from DXGK_DRIVERCAPS::SupportMultiPlaneOverlay plus the
 * per-configuration answers CheckMultiPlaneOverlaySupport3 gives below. */
NTSTATUS AgxwGetMultiPlaneOverlayCaps(
    const HANDLE hAdapter,
    DXGKARG_GETMULTIPLANEOVERLAYCAPS *Caps)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Caps == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Caps->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->MpoCapsQueryCount);
    /* One plane, and that plane IS the DWM primary.  Claiming more would
     * invite a composition this driver cannot honour: DCP scanout retargets
     * which allocation the panel reads, it does not blend or scale planes. */
    Caps->MaxPlanes = 1;
    Caps->MaxRGBPlanes = 1;
    Caps->MaxYUVPlanes = 0;
    Caps->OverlayCaps.Value = 0;
    /* The PASSIVE DCP worker completes on the physical latch; it is not an
     * immediate-MPO engine. Rotation, filtering and stretch remain absent. */
    Caps->MaxStretchFactor = 1.0f;
    Caps->MaxShrinkFactor = 1.0f;
    return STATUS_SUCCESS;
}

/* Post-composition is rotation/stretch applied to the composed result.  The
 * DCP scanout path retargets which allocation the panel reads and does nothing
 * else, so the only honest factors are 1.0 in both directions -- which is what
 * "no post-composition" is spelled as here, because the DDI has no boolean. */
NTSTATUS AgxwGetPostCompositionCaps(
    CONST HANDLE hAdapter,
    DXGKARG_GETPOSTCOMPOSITIONCAPS *Caps)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Caps == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Caps->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID)
        return STATUS_INVALID_PARAMETER;
    Caps->MaxStretchFactor = 1.0f;
    Caps->MaxShrinkFactor = 1.0f;
    return STATUS_SUCCESS;
}
#endif /* DXGKDDI_INTERFACE_VERSION_WDDM2_2 */

NTSTATUS AgxwCheckMultiPlaneOverlaySupport3(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT3 *Check)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_MULTIPLANE_OVERLAY_PLANE_WITH_SOURCE2 *plane;

    if (adapter == NULL || Check == NULL)
        return STATUS_INVALID_PARAMETER;
    Check->Supported = FALSE;
    RtlZeroMemory(&Check->ReturnInfo, sizeof(Check->ReturnInfo));
    (VOID)InterlockedIncrement(&adapter->MpoCheckCount);
    if (Check->PlaneCount != 1u || Check->ppPlanes == NULL ||
        Check->ppPlanes[0] == NULL) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 1);
        return STATUS_SUCCESS;
    }
    /* Post-composition is rotation/scaling of the composed result. Refuse it
     * rather than ignoring it: a wrong answer here reaches the user as a
     * rotated or stretched desktop, not as an error. */
    if (Check->PostCompositionCount != 0u) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 2);
        return STATUS_SUCCESS;
    }
    plane = Check->ppPlanes[0];
    if (plane->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        plane->LayerIndex != 0u) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 3);
        return STATUS_SUCCESS;
    }
    if (!AgxwMpo3AttributesSupported(adapter, &plane->PlaneAttributes) ||
        !AgxwMpoAllocationIsScanoutCompatible(
            adapter, plane->hAllocation)) {
        Check->ReturnInfo.FailingPlane = 0u;
        Check->ReturnInfo.TryAgain = 0u;
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 6);
        return STATUS_SUCCESS;
    }
    Check->Supported = TRUE;
    (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 0);
    (VOID)InterlockedIncrement(&adapter->MpoCheckSupportedCount);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay3(
    const HANDLE hAdapter,
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    DXGK_MULTIPLANE_OVERLAY_PLANE3 *plane;
    const DXGK_PRIMARYCONTEXTDATA *context;
    DXGKARG_SETVIDPNSOURCEADDRESS legacy;
    AGXW_DISPLAY_MPO_STATE mpo_state;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    /* PrePresentNeeded is an OUT bit that asks dxgkrnl to call back before the
     * present.  Nothing here needs one, and the caller's structure is not
     * guaranteed zeroed, so state it rather than inherit it. */
    Args->OutputFlags.Value = 0u;
    if (Args->PlaneCount == 0u)
        return STATUS_SUCCESS;
    (VOID)InterlockedIncrement(&adapter->MpoSetAddressCount);
    if (Args->PlaneCount != 1u || Args->ppPlanes == NULL ||
        Args->ppPlanes[0] == NULL)
        return STATUS_INVALID_PARAMETER;
    /* CheckMultiPlaneOverlaySupport3 refuses every configuration that carries
     * post-composition, so receiving one means the OS is presenting something
     * it was told this driver cannot do.  Refuse instead of ignoring: post
     * composition is rotation and stretch of the composed result, and silently
     * dropping it puts an unrotated, unscaled desktop on the panel -- a wrong
     * picture the user sees, not an error anyone can find. */
    if (Args->pPostComposition != NULL)
        return STATUS_INVALID_PARAMETER;
    plane = Args->ppPlanes[0];
    plane->OutputFlags.Value = 0u;
    if (Args->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        plane->LayerIndex != 0u ||
        (plane->InputFlags.Value & ~UINT32_C(0x0000001d)) != 0u ||
        plane->InputFlags.FlipImmediate ||
        !AgxwMpo3AttributesSupported(adapter, &plane->PlaneAttributes)) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&mpo_state, sizeof(mpo_state));
    mpo_state.Kind = AGXW_DISPLAY_MPO3;
    mpo_state.Enabled = plane->InputFlags.Enabled ? TRUE : FALSE;
    mpo_state.PresentId = plane->PresentId;
    if (!plane->InputFlags.Enabled) {
        return AgxwDisplayQueueMpoPlaneDisable(adapter, &mpo_state);
    }
    if (plane->ContextCount == 0u || plane->ppContextData == NULL ||
        plane->ppContextData[0] == NULL)
        return STATUS_INVALID_PARAMETER;
    context = plane->ppContextData[0];
    if (!AgxwMpoAllocationIsScanoutCompatible(
            adapter, context->hAllocation))
        return STATUS_INVALID_PARAMETER;

    /* Reuse the one scanout mechanism this driver has.  An MPO plane names the
     * same two things the legacy DDI does -- an allocation and the address the
     * panel should read -- so translate rather than duplicate: every fix to the
     * flip queue, the occlusion deferral and the DCP handshake then applies to
     * both entry points automatically. */
    RtlZeroMemory(&legacy, sizeof(legacy));
    legacy.VidPnSourceId = Args->VidPnSourceId;
    legacy.PrimaryAddress = context->SegmentAddress;
    legacy.hAllocation = context->hAllocation;
    legacy.PrimarySegment = context->SegmentId;
    legacy.Duration = Args->Duration;
    legacy.Flags.FlipOnNextVSync = plane->InputFlags.FlipOnNextVSync;
    return AgxwSetVidPnSourceAddressInternal(
        adapter, &legacy, &mpo_state);
}

/* This callback is requested only when a type-10 completion sets
 * PostPresentNeeded.  The one-plane path always reports that bit clear, so the
 * callback is registered defensively but is not part of normal retirement. */
NTSTATUS AgxwPostMultiPlaneOverlayPresent(
    CONST HANDLE hAdapter,
    CONST DXGKARG_POSTMULTIPLANEOVERLAYPRESENT *PostPresent)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || PostPresent == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->MpoPostPresentCount);
    /* One panel, one plane. A present naming any other target or layer did not
     * come from the configuration CheckMultiPlaneOverlaySupport3 accepted, so
     * record it instead of silently treating it as ours. */
    if (PostPresent->VidPnTargetId != APPLE_DISPLAY_VIDPN_TARGET_ID ||
        PostPresent->LayerIndex != 0u) {
        (VOID)InterlockedIncrement(&adapter->MpoPostPresentRejectCount);
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

/* ControlModeBehavior lets the OS ask for two mode-enumeration policies:
 * PrioritizeHDR (rank HDR-capable modes first) and ColorimetricControl (let
 * the OS drive the wire colorimetry rather than the driver).  This driver
 * exposes neither: the mode list comes from the panel's fixed timing set and
 * colorimetry is owned end-to-end by DCP, which we do not reprogram.
 *
 * The contract is that Satisfied and NotSatisfied together account for every
 * requested bit, so the honest answer is Satisfied = 0 and NotSatisfied =
 * Request.  Reporting a request as satisfied when nothing changed would make
 * the OS enumerate modes expecting an HDR-first ordering it never gets, and
 * that surfaces to the user as a display that silently refuses HDR content
 * rather than as an error.  STATUS_SUCCESS is still correct -- the call was
 * serviced; the answer is simply "no". */
NTSTATUS AgxwControlModeBehavior(
    CONST HANDLE hAdapter,
    DXGKARG_CONTROLMODEBEHAVIOR *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->ControlModeBehaviorCount);
    (VOID)InterlockedExchange(&adapter->ControlModeBehaviorLastRequest,
                              (LONG)Args->Request.Value);
    Args->Satisfied.Value = 0u;
    Args->NotSatisfied.Value = Args->Request.Value;
    return STATUS_SUCCESS;
}

/* UpdateMonitorLinkInfo reports STATIC per-monitor link capabilities. The OS
 * supplies UsageHints (its own overrides, e.g. "this target is a head-mounted
 * display") as input and the driver fills Capabilities.
 *
 * Every bit in DXGK_MONITORLINKINFO_CAPABILITIES is a claim about the wire
 * between us and the panel -- stereo, wide/high colour space -- and the link
 * here is an internal eDP owned by DCP. This driver never programs the wire
 * format, so it cannot honour a mode the OS would only enumerate because we
 * claimed one of these. Leaving Capabilities exactly as the OS supplied it
 * (which is zero) is therefore the accurate report, not a placeholder: the
 * driver adds no capability beyond what the panel's mode list already implies.
 * UsageHints is an input and is deliberately left untouched.
 *
 * The target check is not defensive noise -- with a single fixed panel there
 * is exactly one legal target, and a call naming another one means the VidPn
 * topology this driver reported and the one dxgkrnl is acting on have
 * diverged, which is worth counting rather than answering. */
NTSTATUS AgxwUpdateMonitorLinkInfo(
    CONST HANDLE hAdapter,
    DXGKARG_UPDATEMONITORLINKINFO *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->UpdateMonitorLinkInfoCount);
    if (Args->VideoPresentTargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        (VOID)InterlockedIncrement(
            &adapter->UpdateMonitorLinkInfoRejectCount);
        return STATUS_INVALID_PARAMETER;
    }
    Args->MonitorLinkInfo.Capabilities.Value = 0u;
    return STATUS_SUCCESS;
}

/* Re-present the primary to DCP after a blt.
 *
 * Under AGXW_DISPLAY_SCANOUT_DIRECT_V3 the panel reads the surface handed to
 * PresentScanout, and for a section-backed primary that surface is
 * driver-owned pages which only receive the primary's bytes at map time and on
 * flip cache-hits (see the FallbackBacked branch in
 * AgxwDisplayGetOrMapSurface).  DWM presents by BLT, which by design never
 * changes the primary address, so dxgkrnl calls DxgkDdiSetVidPnSourceAddress
 * exactly twice -- at mode set -- and never again.  Every executed blt after
 * that lands in memory DCP does not read, and the panel stays frozen on the
 * frame that was current when the surface was first mapped.  Measured across
 * many boots: CDD_PRESENT executed=54..69 of 54..69 with DISPLAY_SCANOUT
 * presents=2/2 and a visibly stale panel.
 *
 * Queueing a flip of the SAME allocation is what closes it: the flip worker
 * calls AgxwDisplayGetOrMapSurface, which hits the surface cache, and the
 * cache-hit path already performs exactly the refresh this needs before
 * re-presenting.  No new scanout mechanism, and the occlusion deferral, the
 * generation bookkeeping and the DCP completion handshake are all the ones
 * already in use. */
NTSTATUS AgxwDisplayQueueFlipForBlt(
    PAGXW_ADAPTER Adapter, HANDLE Allocation,
    PHYSICAL_ADDRESS PrimaryAddress)
{
    PAGXW_DISPLAY_FLIP_SLOT slot;
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    LONG64 generation;

    if (Adapter == NULL || Allocation == NULL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(
            &Adapter->DisplayScanoutMode, 0, 0) !=
        AGXW_DISPLAY_SCANOUT_DIRECT_V3)
        return STATUS_NOT_SUPPORTED;
    if (InterlockedCompareExchange(&Adapter->DisplayFlipPoisoned, 0, 0) != 0)
        return STATUS_DEVICE_NOT_READY;
    /* A blt-driven re-present is an optimisation of an already-successful
     * present: never fail the present because the queue is momentarily full,
     * the next blt will carry the newer frame anyway. */
    slot = AgxwDisplayReserveFlipSlot(Adapter);
    if (slot == NULL) {
        /*
         * "The next blt will carry the newer frame" is true only while blts
         * keep coming.  A desktop goes idle: the LAST blt before it settles is
         * the one that matters, and dropping that one leaves the panel on the
         * previous frame forever with every counter green.  Measured 34 of 59
         * blt-driven flips dropped here.
         *
         * Latch the newest request instead (last writer wins -- an older
         * pending frame is worthless once a newer one exists) and let the flip
         * worker re-queue it as soon as a slot frees.
         */
        (VOID)InterlockedIncrement(&Adapter->DisplayBltFlipNoSlotCount);
        (VOID)InterlockedExchange64(
            &Adapter->DisplayBltFlipPendingAddress, PrimaryAddress.QuadPart);
        (VOID)InterlockedExchangePointer(
            (PVOID volatile *)&Adapter->DisplayBltFlipPendingAllocation,
            Allocation);
        return STATUS_SUCCESS;
    }
    RtlZeroMemory(&view, sizeof(view));
    if (!AgxwReferenceDisplayAllocation(Adapter, Allocation, &view)) {
        AgxwDisplayReleaseFlipSlot(slot);
        (VOID)InterlockedIncrement(&Adapter->DisplayBltFlipRefusedCount);
        return STATUS_SUCCESS;
    }
    generation = InterlockedIncrement64(&Adapter->DisplayFlipGeneration);
    if (generation <= 0) {
        (VOID)InterlockedExchange64(&Adapter->DisplayFlipGeneration, 1);
        generation = 1;
    }
    slot->View = view;
    slot->PrimaryAddress = PrimaryAddress;
    slot->Generation = (ULONG64)generation;
    {
        PAGXW_DISPLAY_MPO_STATE mpo_state =
            AgxwDisplayMpoStateForSlot(Adapter, slot);

        if (mpo_state != NULL)
            RtlZeroMemory(mpo_state, sizeof(*mpo_state));
    }
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, 1);
    (VOID)InterlockedIncrement(&Adapter->DisplayBltFlipQueuedCount);
    /* Slot publication is service demand, not a scheduler interrupt. */
    (void)AgxwCompletionQueueServiceDpc(Adapter);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwCheckMultiPlaneOverlaySupport2(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT2 *Check)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_MULTIPLANE_OVERLAY_PLANE_WITH_SOURCE *plane;

    if (adapter == NULL || Check == NULL)
        return STATUS_INVALID_PARAMETER;
    Check->Supported = FALSE;
    RtlZeroMemory(&Check->ReturnInfo, sizeof(Check->ReturnInfo));
    (VOID)InterlockedIncrement(&adapter->MpoCheckCount);
    if (Check->PlaneCount != 1u || Check->pPlanes == NULL) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 1);
        return STATUS_SUCCESS;
    }
    plane = &Check->pPlanes[0];
    if (plane->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        plane->LayerIndex != 0u) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 3);
        return STATUS_SUCCESS;
    }
    Check->Supported = TRUE;
    (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 0);
    (VOID)InterlockedIncrement(&adapter->MpoCheckSupportedCount);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay2(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY2 *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_MULTIPLANE_OVERLAY_PLANE2 *plane;
    DXGKARG_SETVIDPNSOURCEADDRESS legacy;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    (VOID)InterlockedIncrement(&adapter->MpoSetAddressCount);
    if (Args->PlaneCount != 1u || Args->pPlanes == NULL)
        return STATUS_INVALID_PARAMETER;
    plane = &Args->pPlanes[0];
    if (!plane->Enabled || plane->hAllocation == NULL)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&legacy, sizeof(legacy));
    legacy.VidPnSourceId = Args->VidPnSourceId;
    legacy.PrimaryAddress = plane->AllocationAddress;
    legacy.hAllocation = plane->hAllocation;
    legacy.PrimarySegment = plane->AllocationSegment;
    legacy.Duration = Args->Duration;
    legacy.Flags = Args->Flags;
    return AgxwSetVidPnSourceAddress(hAdapter, &legacy);
}

/* BASE (WDDM 2.1-visible) revision of the MPO pair.
 *
 * This driver reports DXGKDDI_INTERFACE_VERSION 0x6003 and
 * SupportMultiPlaneOverlay = TRUE, but registered only the *2 and *3 DDI
 * revisions -- and MEASURED (0.1.590, live desktop): mpo_check_count stayed 0,
 * meaning NO MPO revision was ever consulted, while every DWM present arrived
 * as a CDD blt (CDD_PRESENT blt=N, FLIP_PRESENT entry=0).  The two slots a
 * 0x6003 DRIVER_INITIALIZATION_DATA exposes below those revisions --
 * DxgkDdiCheckMultiPlaneOverlaySupport and
 * DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay -- were left NULL, so the
 * adapter claimed MPO while every MPO entry point reachable at the reported
 * DDI version was absent.  Registering the base pair removes that
 * contradiction in the direction the cap already points.
 *
 * Policy matches the rev-2/rev-3 wrappers: exactly one full-screen, unrotated,
 * unstretched, opaque RGB plane, translated onto the one scanout mechanism
 * this driver has (the legacy SetVidPnSourceAddress flip queue).  WDDM 2.1
 * has no GetMultiPlaneOverlayCaps, so this Check IS the entire policy gate:
 * anything the DCP retarget path cannot honour is refused here, which
 * degrades to the blt path DWM uses today rather than to a wrong picture.
 * MpoCheckLastReject: 1=shape, 3=wrong source/target, 4=flip-or-rotation,
 * 5=not the full mode / stretched, 6=video-format/stereo/YCbCr/blend. */
NTSTATUS AgxwCheckMultiPlaneOverlaySupport(
    const HANDLE hAdapter,
    DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT *Check)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_CHECK_MULTIPLANE_OVERLAY_SUPPORT_PLANE *plane;
    const DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES *attributes;
    LONG mode_width;
    LONG mode_height;

    if (adapter == NULL || Check == NULL)
        return STATUS_INVALID_PARAMETER;
    Check->Supported = FALSE;
    RtlZeroMemory(&Check->ReturnInfo, sizeof(Check->ReturnInfo));
    (VOID)InterlockedIncrement(&adapter->MpoCheckCount);
    if (AgxwDiagnosticsCountersEnabled(adapter))
        (VOID)InterlockedIncrement(&adapter->MpoCheck21Count);
    /* The old policy gate existed because accepted MPO frames had no typed
     * retirement interrupt.  The base path now carries exact plane state to
     * type-7 VSync, so refusing it here would recreate the caps/DDI
     * contradiction this implementation removes. */
    if (Check->PlaneCount != 1u || Check->pPlanes == NULL) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 1);
        return STATUS_SUCCESS;
    }
    plane = &Check->pPlanes[0];
    if (plane->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 3);
        return STATUS_SUCCESS;
    }
    if (!AgxwMpoAllocationIsScanoutCompatible(
            adapter, plane->hAllocation)) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 6);
        return STATUS_SUCCESS;
    }
    attributes = &plane->PlaneAttributes;
    /* DCP retargets which allocation the panel reads; it does not mirror,
     * rotate, scale, deinterlace or blend. */
    if (attributes->Flags.Value != 0u ||
        attributes->Rotation != D3DDDI_ROTATION_IDENTITY) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 4);
        return STATUS_SUCCESS;
    }
    mode_width = (LONG)adapter->DisplayScanoutCaps.width;
    mode_height = (LONG)adapter->DisplayScanoutCaps.height;
    if (mode_width == 0 || mode_height == 0 ||
        attributes->SrcRect.left != 0 || attributes->SrcRect.top != 0 ||
        attributes->SrcRect.right != mode_width ||
        attributes->SrcRect.bottom != mode_height ||
        attributes->DstRect.left != 0 || attributes->DstRect.top != 0 ||
        attributes->DstRect.right != mode_width ||
        attributes->DstRect.bottom != mode_height ||
        attributes->ClipRect.left != 0 || attributes->ClipRect.top != 0 ||
        attributes->ClipRect.right != mode_width ||
        attributes->ClipRect.bottom != mode_height) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 5);
        return STATUS_SUCCESS;
    }
    if (attributes->VideoFrameFormat !=
            DXGK_MULTIPLANE_OVERLAY_VIDEO_FRAME_FORMAT_PROGRESSIVE ||
        attributes->YCbCrFlags.Value != 0u ||
        attributes->StereoFormat !=
            DXGK_MULTIPLANE_OVERLAY_STEREO_FORMAT_MONO ||
        attributes->StereoFlipMode !=
            DXGK_MULTIPLANE_OVERLAY_STEREO_FLIP_NONE ||
        attributes->Blend.Value != 0u) {
        (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 6);
        return STATUS_SUCCESS;
    }
    Check->Supported = TRUE;
    (VOID)InterlockedExchange(&adapter->MpoCheckLastReject, 0);
    (VOID)InterlockedIncrement(&adapter->MpoCheckSupportedCount);
    return STATUS_SUCCESS;
}

NTSTATUS AgxwSetVidPnSourceAddressWithMultiPlaneOverlay(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    const DXGK_MULTIPLANE_OVERLAY_PLANE *plane;
    DXGKARG_SETVIDPNSOURCEADDRESS legacy;
    AGXW_DISPLAY_MPO_STATE mpo_state;

    if (adapter == NULL || Args == NULL)
        return STATUS_INVALID_PARAMETER;
    if (Args->PlaneCount == 0u)
        return STATUS_SUCCESS;
    (VOID)InterlockedIncrement(&adapter->MpoSetAddressCount);
    if (AgxwDiagnosticsCountersEnabled(adapter))
        (VOID)InterlockedIncrement(&adapter->MpoSetAddress21Count);
    if (Args->PlaneCount != 1u || Args->pPlanes == NULL)
        return STATUS_INVALID_PARAMETER;
    plane = &Args->pPlanes[0];
    RtlZeroMemory(&mpo_state, sizeof(mpo_state));
    mpo_state.Kind = AGXW_DISPLAY_MPO_BASE;
    mpo_state.Enabled = plane->Enabled;
    mpo_state.BaseAttributes = plane->PlaneAttributes;
    if (!plane->Enabled) {
        return AgxwDisplayQueueMpoPlaneDisable(adapter, &mpo_state);
    }
    if (plane->hAllocation == NULL)
        return STATUS_INVALID_PARAMETER;
    /* Same translation as the *2 wrapper: an MPO plane names an allocation
     * and the address the panel should read, which is exactly the legacy
     * DDI's contract, so every fix to the flip queue, occlusion deferral and
     * DCP handshake applies to this entry point automatically. */
    RtlZeroMemory(&legacy, sizeof(legacy));
    legacy.VidPnSourceId = Args->VidPnSourceId;
    legacy.PrimaryAddress = plane->AllocationAddress;
    legacy.hAllocation = plane->hAllocation;
    legacy.PrimarySegment = plane->AllocationSegment;
    legacy.Duration = Args->Duration;
    legacy.Flags = Args->Flags;
    return AgxwSetVidPnSourceAddressInternal(
        adapter, &legacy, &mpo_state);
}

static NTSTATUS AgxwSetVidPnSourceAddressInternal(
    PAGXW_ADAPTER adapter,
    const DXGKARG_SETVIDPNSOURCEADDRESS *Args,
    const AGXW_DISPLAY_MPO_STATE *MpoState)
{
    PAGXW_DISPLAY_FLIP_SLOT slot;
    PAGXW_DISPLAY_MPO_STATE slot_mpo_state;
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
    AgxwTraceSetAddressAllocationView(adapter, &view);
    /* Capture the primary here too, not only on the present and completion
     * paths.  dxgkrnl programs the source address even for a desktop that
     * never presents, so for the case the vsync resync was written to rescue
     * -- source visible, DxgkDdiPresent never entered -- this is the only
     * capture that ever runs.  AgxwDisplayQueueFlipForBlt re-references the
     * handle before use, so a handle that has since been destroyed is
     * refused rather than dereferenced. */
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&adapter->DisplayResyncAllocation,
        Args->hAllocation);
    (VOID)InterlockedExchange64(
        &adapter->DisplayResyncAddress, Args->PrimaryAddress.QuadPart);
    generation = InterlockedIncrement64(&adapter->DisplayFlipGeneration);
    if (generation <= 0) {
        (VOID)InterlockedExchange64(
            &adapter->DisplayFlipGeneration, 1);
        generation = 1;
    }
    slot->View = view;
    adapter->DisplayFlipSlotSetAddressFlags[
        (ULONG)(slot - &adapter->DisplayFlipSlots[0])] = Args->Flags.Value;
    slot->PrimaryAddress = Args->PrimaryAddress;
    slot->Generation = (ULONG64)generation;
    slot_mpo_state = AgxwDisplayMpoStateForSlot(adapter, slot);
    if (slot_mpo_state != NULL) {
        if (MpoState != NULL)
            *slot_mpo_state = *MpoState;
        else
            RtlZeroMemory(slot_mpo_state, sizeof(*slot_mpo_state));
    }
    AgxwDisplayRecordScanoutEvent(
        adapter, AGXW_SCANOUT_EVENT_QUEUED, (ULONG64)generation,
        view.Allocation, Args->PrimaryAddress, 0u,
        AGXW_DISPLAY_REFERENCE_APERTURE);
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&slot->Ready, 1);
    {
        LONG64 publishQpc = KeQueryPerformanceCounter(NULL).QuadPart;
        LONG64 previousPublishQpc;

        /* dxgkrnl was told the previous flip retired -> it asked for the next
         * one.  This is DWM/dxgkrnl/app turnaround, entirely outside the
         * driver, and it closes the round trip. */
        AgxwDisplayAccountWait(
            &adapter->PresentStageTurnaroundTicks,
            &adapter->PresentStageTurnaroundCount,
            &adapter->PresentStageTurnaroundMaxTicks,
            InterlockedExchange64(&adapter->PresentArmNotifyQpc, 0),
            publishQpc);
        previousPublishQpc = InterlockedExchange64(
            &adapter->PresentArmQueueQpc, publishQpc);
        AgxwDisplayAccountWait(
            &adapter->PresentRoundTripTicks,
            &adapter->PresentRoundTripCount,
            &adapter->PresentRoundTripMaxTicks,
            previousPublishQpc, publishQpc);
    }
    (VOID)InterlockedExchange64(
        &adapter->DisplaySetAddressAcceptedGeneration, generation);
    AgxwDisplayPublicationLeave(adapter);
    /* Slot publication is service demand, not a scheduler interrupt. */
    (void)AgxwCompletionQueueServiceDpc(adapter);
    return AgxwTraceSetAddressResult(
        adapter, STATUS_SUCCESS, AGXW_SET_ADDRESS_ACCEPTED);
}

NTSTATUS AgxwSetVidPnSourceAddress(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESS *Args)
{
    return AgxwSetVidPnSourceAddressInternal(
        (PAGXW_ADAPTER)hAdapter, Args, NULL);
}
