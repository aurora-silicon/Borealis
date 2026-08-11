/* SPDX-License-Identifier: MIT */
/*
 * Full-WDDM scanout bridge.
 *
 * AppleDisplay remains the one DCP/VidPN implementation.  This file owns the
 * piece a KMDOD never needed: converting SetVidPnSourceAddress's VidMm
 * allocation into pixels on the inherited panel surface.  The first correct
 * rung is an allocation-free deferred CPU copy.  It is deliberately slower
 * than direct DART scanout, but preserves the WDDM flip lifetime and makes the
 * one-adapter DWM path testable before D589 retirement is promoted to the
 * direct-scanout ABI.
 */

#include "AppleAgxWddm.h"

#define AGXW_DISPLAY_FLIP_FLAG_MASK UINT32_C(0x00000067)
#define AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS 200u
#define AGXW_DISPLAY_FLIP_DRAIN_MS 1
#define AGXW_DISPLAY_VSYNC_PERIOD_MS 17
#define AGXW_DISPLAY_VSYNC_DUE_100NS 166667ll

static VOID AgxwDisplayFlipWorker(_In_ PVOID Context);
static VOID AgxwDisplayVsyncTimerDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);

/* SetVidPnSourceAddress may run in dxgkrnl's MMIO-flip synchronization at
 * DIRQL. A normal KSPIN_LOCK is capped at DISPATCH_LEVEL, so the publication
 * slot uses a tiny interlocked lock containing only fixed-size assignments.
 * No callback, allocation, wait, or pageable access occurs while held. */
static VOID AgxwDisplayPublishLock(_Inout_ PAGXW_ADAPTER Adapter)
{
    while (InterlockedCompareExchange(
               &Adapter->DisplayFlipPublishLock, 1, 0) != 0) {
        YieldProcessor();
    }
    KeMemoryBarrier();
}

static VOID AgxwDisplayPublishUnlock(_Inout_ PAGXW_ADAPTER Adapter)
{
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPublishLock, 0);
}

VOID AgxwInitializeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    ExInitializeWorkItem(&Adapter->DisplayFlipWorkItem,
                         AgxwDisplayFlipWorker, Adapter);
    KeInitializeTimerEx(&Adapter->DisplayVsyncTimer, NotificationTimer);
    KeInitializeDpc(&Adapter->DisplayVsyncTimerDpc,
                    AgxwDisplayVsyncTimerDpc, Adapter);
    ExInitializeRundownProtection(&Adapter->DisplayVsyncRundown);
    (VOID)InterlockedExchange(
        &Adapter->DisplayVsyncRundownCompleted, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDisplayedAddress, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipLastStatus,
                              (LONG)STATUS_DEVICE_NOT_READY);
}

VOID AgxwStartDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL) {
        return;
    }
    /* A PnP Stop keeps the adapter and this rundown object alive.  Only
     * RemoveDevice completes rundown, so a warm Start must never reinitialize
     * it while a prior timer DPC may still be returning. */
    if (InterlockedCompareExchange(
            &Adapter->DisplayVsyncRundownCompleted, 0, 0) != 0) {
        return;
    }
    (VOID)InterlockedExchange64(
        &Adapter->DisplayFlipDisplayedAddress,
        Adapter->Display.PostDisplayInfo.PhysicAddress.QuadPart);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 0);
    (VOID)InterlockedExchange(&Adapter->DisplayFlipLastStatus,
                              (LONG)STATUS_SUCCESS);
    /* Prime the flip machinery but do NOT arm the CRTC_VSYNC timer here.
     * Reporting DXGK_INTERRUPT_CRTC_VSYNC before dxgkrnl has enabled the
     * interrupt via DxgkDdiControlInterrupt feeds vblank notifications for a
     * source dxgkrnl has not activated -- carrying a present address it never
     * assigned -- which at best is ignored and at worst retires buffers against
     * a phantom cadence.  AgxwControlDisplayVsync(enable) arms the periodic
     * timer when dxgkrnl actually requests vblank. */
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    KeMemoryBarrier();
}

NTSTATUS AgxwQuiesceDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    AGXW_DISPLAY_ALLOCATION_VIEW pending;
    ULONG attempt;

    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&pending, sizeof(pending));
    (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
    (VOID)KeCancelTimer(&Adapter->DisplayVsyncTimer);
    (VOID)KeRemoveQueueDpc(&Adapter->DisplayVsyncTimerDpc);
    /* Do not wait for the periodic DPC here.  StopDevice is invoked under
     * dxgkrnl synchronization, while a DPC that already passed the enabled
     * check can be waiting in DxgkCbSynchronizeExecution.  Waiting for its
     * rundown here deadlocks PnP disable.  The adapter remains allocated and
     * poisoned across the retained stop; RemoveDevice performs the final
     * rundown wait after StopDevice has returned to dxgkrnl. */
    (VOID)InterlockedExchange(&Adapter->DisplayFlipPoisoned, 1);
    KeMemoryBarrier();
    AgxwDisplayPublishLock(Adapter);
    pending = Adapter->DisplayFlipPendingView;
    RtlZeroMemory(&Adapter->DisplayFlipPendingView,
                  sizeof(Adapter->DisplayFlipPendingView));
    AgxwDisplayPublishUnlock(Adapter);
    if (pending.Allocation != NULL) {
        AgxwDereferenceDisplayAllocation(
            Adapter, pending.Allocation);
    }
    for (attempt = 0u; attempt < AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS;
         attempt++) {
        if (InterlockedCompareExchange(
                &Adapter->DisplayFlipWorkQueued, 0, 0) == 0) {
            return STATUS_SUCCESS;
        }
        {
            LARGE_INTEGER interval;

            interval.QuadPart =
                -(LONGLONG)AGXW_DISPLAY_FLIP_DRAIN_MS * 10000;
            (VOID)KeDelayExecutionThread(
                KernelMode, FALSE, &interval);
        }
    }
    return STATUS_DEVICE_BUSY;
}

VOID AgxwFinalizeDisplayFlip(_Inout_ PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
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
    const AGXW_DISPLAY_ALLOCATION_VIEW *View)
{
    uint64_t required;
    SIZE_T requiredPages;
    SIZE_T firstOffset = MAXULONG_PTR;
    SIZE_T copiedPages = 0u;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG index;

    if (Adapter == NULL || View == NULL || View->Allocation == NULL ||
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
    /* The AGX leaf points at the native 16-KiB shadow, not at VidMm's four
     * arbitrary host PFNs. Prefer that authoritative image after a GPU flip;
     * the aperture copy below remains the CPU-only/fallback path. */
    if (AgxwCopyAllocationShadowToBufferLocked(
            Adapter, View->Allocation,
            Adapter->Display.FrameBuffer.base, (SIZE_T)required)) {
        KeMemoryBarrier();
        goto Exit;
    }
    requiredPages = ((SIZE_T)required + PAGE_SIZE - 1u) / PAGE_SIZE;
    for (index = 0u; index < Adapter->ApertureMappingCapacity; index++) {
        PAGXW_APERTURE_MAPPING mapping =
            &Adapter->ApertureMappings[index];

        if (mapping->InUse && !mapping->Dummy &&
            mapping->Allocation == View->Allocation &&
            mapping->NumberOfPages != 0u &&
            mapping->OffsetInPages < firstOffset) {
            firstOffset = mapping->OffsetInPages;
        }
    }
    if (firstOffset == MAXULONG_PTR) {
        status = STATUS_DEVICE_NOT_READY;
        goto Exit;
    }
    while (copiedPages < requiredPages) {
        PAGXW_APERTURE_MAPPING found = NULL;
        SIZE_T absolutePage = firstOffset + copiedPages;
        SIZE_T relativePage;
        SIZE_T pages;
        PVOID cpuBase;
        SIZE_T bytes;

        for (index = 0u; index < Adapter->ApertureMappingCapacity;
             index++) {
            PAGXW_APERTURE_MAPPING mapping =
                &Adapter->ApertureMappings[index];

            if (!mapping->InUse || mapping->Dummy ||
                mapping->Allocation != View->Allocation ||
                absolutePage < mapping->OffsetInPages ||
                absolutePage - mapping->OffsetInPages >=
                    mapping->NumberOfPages) {
                continue;
            }
            found = mapping;
            break;
        }
        if (found == NULL || found->Mdl == NULL) {
            status = STATUS_DEVICE_NOT_READY;
            goto Exit;
        }
        relativePage = absolutePage - found->OffsetInPages;
        pages = found->NumberOfPages - relativePage;
        if (pages > requiredPages - copiedPages) {
            pages = requiredPages - copiedPages;
        }
        cpuBase = found->CpuAddress;
        if (cpuBase == NULL) {
            cpuBase = MmGetSystemAddressForMdlSafe(
                found->Mdl, NormalPagePriority | MdlMappingNoExecute);
            if (cpuBase == NULL) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                goto Exit;
            }
            cpuBase = (PUCHAR)cpuBase - MmGetMdlByteOffset(found->Mdl);
        }
        bytes = pages * PAGE_SIZE;
        if (bytes > (SIZE_T)required - copiedPages * PAGE_SIZE) {
            bytes = (SIZE_T)required - copiedPages * PAGE_SIZE;
        }
        RtlCopyMemory(
            (PUCHAR)Adapter->Display.FrameBuffer.base +
                copiedPages * PAGE_SIZE,
            (PUCHAR)cpuBase +
                ((SIZE_T)found->MdlOffset + relativePage) * PAGE_SIZE,
            bytes);
        copiedPages += pages;
    }
    KeMemoryBarrier();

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
    notify->Adapter->DxgkInterface.DxgkCbQueueDpc(
        notify->Adapter->DxgkInterface.DeviceHandle);
    notify->Notified = TRUE;
    return TRUE;
}

static VOID AgxwDisplayVsyncTimerDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)DeferredContext;
    AGXW_DISPLAY_VSYNC_NOTIFY notify;
    BOOLEAN callbackResult = FALSE;

    AGXW_UNUSED(Dpc);
    AGXW_UNUSED(SystemArgument1);
    AGXW_UNUSED(SystemArgument2);
    if (adapter == NULL ||
        !ExAcquireRundownProtection(&adapter->DisplayVsyncRundown)) {
        return;
    }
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
    ExReleaseRundownProtection(&adapter->DisplayVsyncRundown);
}

_Use_decl_annotations_
NTSTATUS AgxwControlDisplayVsync(
    PAGXW_ADAPTER Adapter, DXGK_INTERRUPT_TYPE InterruptType,
    BOOLEAN EnableInterrupt)
{
    LARGE_INTEGER due;

    if (Adapter == NULL ||
        InterruptType != DXGK_INTERRUPT_CRTC_VSYNC) {
        return STATUS_NOT_IMPLEMENTED;
    }
    if (EnableInterrupt) {
        if (!Adapter->DisplayStarted ||
            InterlockedCompareExchange(
                &Adapter->DisplayFlipPoisoned, 0, 0) != 0 ||
            InterlockedCompareExchange(
                &Adapter->DisplayVsyncRundownCompleted, 0, 0) != 0) {
            return STATUS_DEVICE_NOT_READY;
        }
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 1);
        due.QuadPart = -AGXW_DISPLAY_VSYNC_DUE_100NS;
        (VOID)KeSetTimerEx(&Adapter->DisplayVsyncTimer, due,
                           AGXW_DISPLAY_VSYNC_PERIOD_MS,
                           &Adapter->DisplayVsyncTimerDpc);
    } else {
        (VOID)InterlockedExchange(&Adapter->DisplayVsyncEnabled, 0);
        (VOID)KeCancelTimer(&Adapter->DisplayVsyncTimer);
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

static VOID AgxwDisplayFlipWorker(_In_ PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return;
    }
    for (;;) {
        AGXW_DISPLAY_ALLOCATION_VIEW view;
        PHYSICAL_ADDRESS address;
        ULONG generation;
        NTSTATUS status;

        RtlZeroMemory(&view, sizeof(view));
        RtlZeroMemory(&address, sizeof(address));
        generation = 0u;
        AgxwDisplayPublishLock(adapter);
        if (adapter->DisplayFlipPendingView.Allocation != NULL) {
            view = adapter->DisplayFlipPendingView;
            address = adapter->DisplayFlipPendingAddress;
            generation =
                (ULONG)InterlockedCompareExchange(
                    &adapter->DisplayFlipGeneration, 0, 0);
            RtlZeroMemory(&adapter->DisplayFlipPendingView,
                          sizeof(adapter->DisplayFlipPendingView));
        } else {
            (VOID)InterlockedExchange(
                &adapter->DisplayFlipWorkQueued, 0);
        }
        AgxwDisplayPublishUnlock(adapter);
        if (view.Allocation == NULL) {
            return;
        }
        if (InterlockedCompareExchange(
                &adapter->DisplayFlipPoisoned, 0, 0) != 0) {
            status = STATUS_DEVICE_NOT_READY;
        } else {
            status = AgxwCopyDisplayAllocationToFrameBuffer(
                adapter, &view);
        }
        (VOID)InterlockedExchange(
            &adapter->DisplayFlipLastStatus, (LONG)status);
        if (NT_SUCCESS(status)) {
            (VOID)InterlockedExchange(
                &adapter->DisplayFlipCompletedGeneration,
                (LONG)generation);
            /* Publish only after the pixels are visible in the inherited
             * surface. The periodic CRTC tick reports this exact address;
             * reporting the pending address directly from this PASSIVE
             * worker would both violate the interrupt callback IRQL contract
             * and let dxgkrnl retire a buffer before the display cadence. */
            (VOID)InterlockedExchange64(
                &adapter->DisplayFlipDisplayedAddress,
                address.QuadPart);
        } else {
            /* A failed scanout copy is a DISPLAY problem -- poison only the
             * flip path, never adapter-wide VidMm paging.  Setting
             * PagingPoisoned here would convert a cosmetic flip failure into a
             * whole-adapter wedge. */
            (VOID)InterlockedExchange(
                &adapter->DisplayFlipPoisoned, 1);
        }
        AgxwDereferenceDisplayAllocation(adapter, view.Allocation);
    }
}

VOID AgxwQueueDisplayFlipWorker(_Inout_ PAGXW_ADAPTER Adapter)
{
    BOOLEAN pending;

    if (Adapter == NULL || InterlockedCompareExchange(
            &Adapter->DisplayFlipPoisoned, 0, 0) != 0) {
        return;
    }
    AgxwDisplayPublishLock(Adapter);
    pending = Adapter->DisplayFlipPendingView.Allocation != NULL;
    AgxwDisplayPublishUnlock(Adapter);
    if (pending && InterlockedCompareExchange(
            &Adapter->DisplayFlipWorkQueued, 1, 0) == 0) {
        ExQueueWorkItem(&Adapter->DisplayFlipWorkItem,
                        CriticalWorkQueue);
    }
}

_Use_decl_annotations_
NTSTATUS AgxwSetVidPnSourceAddress(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEADDRESS *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    AGXW_DISPLAY_ALLOCATION_VIEW view;
    AGXW_DISPLAY_ALLOCATION_VIEW displaced;
    LONG generation;

    if (adapter == NULL || Args == NULL ||
        Args->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        Args->hAllocation == NULL ||
        Args->PrimarySegment != AGXW_SEGMENT_APERTURE ||
        (Args->Flags.Value & ~AGXW_DISPLAY_FLIP_FLAG_MASK) != 0u ||
        (Args->Flags.FlipImmediate && Args->Flags.FlipOnNextVSync) ||
        Args->DriverPrivateDataSize != 0u ||
        Args->pDriverPrivateData != NULL ||
        adapter->DxgkInterface.DxgkCbQueueDpc == NULL ||
        InterlockedCompareExchange(
            &adapter->DisplayFlipPoisoned, 0, 0) != 0 ||
        !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!AgxwReferenceDisplayAllocation(
            adapter, Args->hAllocation, &view)) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&displaced, sizeof(displaced));
    generation = InterlockedIncrement(&adapter->DisplayFlipGeneration);
    if (generation <= 0) {
        (VOID)InterlockedExchange(
            &adapter->DisplayFlipGeneration, 1);
        generation = 1;
    }
    AgxwDisplayPublishLock(adapter);
    displaced = adapter->DisplayFlipPendingView;
    adapter->DisplayFlipPendingView = view;
    adapter->DisplayFlipPendingAddress = Args->PrimaryAddress;
    AgxwDisplayPublishUnlock(adapter);
    if (displaced.Allocation != NULL) {
        AgxwDereferenceDisplayAllocation(
            adapter, displaced.Allocation);
    }
    adapter->DxgkInterface.DxgkCbQueueDpc(
        adapter->DxgkInterface.DeviceHandle);
    return STATUS_SUCCESS;
}
