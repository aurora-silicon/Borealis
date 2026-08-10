/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DriverEntry, the DXGK DDI table, and adapter lifecycle.
 *
 * PROOF LEVEL: this compiles against the pinned WDK. It has NEVER been loaded
 * by dxgkrnl. Every DDI below that is not implemented returns
 * STATUS_NOT_IMPLEMENTED; none of them pretend to succeed.
 *
 * See ../README.md for the architecture decision and ../CONTRACT.md for the
 * kernel<->userspace ABI this driver will implement.
 */

#include "AppleAgxWddm.h"

#define AGXW_MAILBOX_RING_TAG 'RMWA'
#define AGXW_APPLICATION_RING_TAG 'AMWA'
#define AGXW_PAGING_DIAGNOSTICS_TAG 'DPWA'
#define AGXW_DMA_STOP_POLL_LIMIT 2000u
#define AGXW_DMA_STOP_POLL_STALL_US 50u

_Static_assert(AGXW_HW_STAGE_COUNT == AGXW_FULL_START_STAGE_COUNT,
               "FULL-start telemetry stage table drift");

static BOOLEAN AgxwQuiesceGpuDmaFailStop(PAGXW_ADAPTER Adapter);

static BOOLEAN AgxwMailboxRingPush(PAGXW_ADAPTER Adapter,
                                   const struct ntasi_asc_message *Message)
{
    LONG tail = Adapter->MailboxRingTail;
    LONG head = Adapter->MailboxRingHead;
    LONG next = (tail + 1) % (LONG)AGXW_MAILBOX_RING_CAPACITY;

    if (next == head) {
        return FALSE;
    }
    Adapter->MailboxRing[tail] = *Message;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->MailboxRingTail, next);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN AgxwMailboxRingPop(PAGXW_ADAPTER Adapter,
                           struct ntasi_asc_message *Message)
{
    LONG head;
    LONG tail;

    if (Adapter == NULL || Message == NULL || Adapter->MailboxRing == NULL) {
        return FALSE;
    }
    head = Adapter->MailboxRingHead;
    tail = Adapter->MailboxRingTail;
    if (head == tail) {
        return FALSE;
    }
    KeMemoryBarrier();
    *Message = Adapter->MailboxRing[head];
    (VOID)InterlockedExchange(
        &Adapter->MailboxRingHead,
        (head + 1) % (LONG)AGXW_MAILBOX_RING_CAPACITY);
    return TRUE;
}

static BOOLEAN AgxwApplicationRingPush(
    PAGXW_ADAPTER Adapter, const struct ntasi_asc_message *Message)
{
    LONG tail = Adapter->ApplicationRingTail;
    LONG head = Adapter->ApplicationRingHead;
    LONG next = (tail + 1) % (LONG)AGXW_APPLICATION_RING_CAPACITY;

    if (next == head || Adapter->ApplicationRing == NULL) {
        return FALSE;
    }
    Adapter->ApplicationRing[tail] = *Message;
    KeMemoryBarrier();
    (VOID)InterlockedExchange(&Adapter->ApplicationRingTail, next);
    return TRUE;
}

static VOID AgxwMailboxWorker(PVOID Context)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)Context;

    if (adapter == NULL) {
        return;
    }
drain_again:
    if (InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &adapter->MailboxBootPolling, 0, 0) != 0 ||
        !adapter->FirmwareBooted || !adapter->RtkitInitialized ||
        !adapter->AscCpuStarted ||
        adapter->FirmwareState.transition_active != 0u) {
        /* The synchronous RTKit boot owns HELLO and the complete EP0
         * handshake. In particular, never service a pre-boot replay if a
         * future interrupt-lifecycle change places one in the ring:
         * ntasi_rtkit_runtime_service() accepts HELLO and discards it, while
         * ntasi_rtkit_runtime_boot() then waits forever for the message that
         * was just consumed. */
        (VOID)InterlockedExchange(&adapter->MailboxWorkQueued, 0);
        return;
    }
    if (InterlockedCompareExchange(
            &adapter->MailboxOverflow, 0, 0) != 0) {
        (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 1);
    }

    while (adapter->MailboxRingHead != adapter->MailboxRingTail &&
           InterlockedCompareExchange(
               &adapter->MailboxPoisoned, 0, 0) == 0 &&
           InterlockedCompareExchange(
               &adapter->MailboxQuiescing, 0, 0) == 0) {
        struct ntasi_asc_message application_message;
        int result = ntasi_agx_rtkit_transport_service(
            &adapter->RtkitTransportState, &application_message);

        if (result == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            if (!AgxwApplicationRingPush(adapter, &application_message)) {
                (VOID)InterlockedExchange(&adapter->MailboxOverflow, 1);
                (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 1);
            }
        } else if (result != NTASI_RTKIT_RUNTIME_OK &&
                   result != NTASI_RTKIT_RUNTIME_NO_MESSAGE) {
            (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 1);
        } else if (result == NTASI_RTKIT_RUNTIME_NO_MESSAGE) {
            break;
        }
    }
    if (InterlockedCompareExchange(
            &adapter->MailboxPoisoned, 0, 0) != 0) {
        adapter->FirmwareBooted = FALSE;
    } else {
        NTSTATUS completion_status =
            AgxwCompletionDrainApplicationRing(adapter);

        if (completion_status != STATUS_SUCCESS &&
            completion_status != STATUS_RETRY) {
            (void)InterlockedExchange(&adapter->MailboxPoisoned, 1);
            adapter->FirmwareBooted = FALSE;
        }
    }
    (VOID)InterlockedExchange(&adapter->MailboxWorkQueued, 0);
    KeMemoryBarrier();
    if (adapter->MailboxRingHead != adapter->MailboxRingTail &&
        adapter->FirmwareBooted && adapter->RtkitInitialized &&
        adapter->AscCpuStarted &&
        InterlockedCompareExchange(
            &adapter->MailboxBootPolling, 0, 0) == 0 &&
        adapter->FirmwareState.transition_active == 0u &&
        InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &adapter->MailboxWorkQueued, 1, 0) == 0) {
        /* Keep ownership in this invocation until a stable-empty handoff.
         * Requeueing the same WORK_QUEUE_ITEM before its callback returns is
         * illegal and can corrupt the executive work-list linkage. */
        goto drain_again;
    }
    if (adapter->ApplicationRingHead != adapter->ApplicationRingTail &&
        adapter->FirmwareBooted &&
        InterlockedCompareExchange(
            &adapter->MailboxPoisoned, 0, 0) == 0) {
        /* A synchronize callback can transiently fail. The application
         * message and queue outcome remain owned; ask dxgkrnl for another DPC
         * only after releasing this WORK_QUEUE_ITEM instance. */
        (void)AgxwCompletionQueueDpc(adapter);
    }
}

_Use_decl_annotations_
VOID AgxwMailboxQueueWorker(PAGXW_ADAPTER Adapter)
{
    if (Adapter == NULL || Adapter->MailboxRing == NULL ||
        InterlockedCompareExchange(
            &Adapter->MailboxQuiescing, 0, 0) != 0) {
        return;
    }
    if (InterlockedCompareExchange(
            &Adapter->MailboxWorkQueued, 1, 0) == 0) {
        ExQueueWorkItem(&Adapter->MailboxWorkItem, DelayedWorkQueue);
    }
}

/*
 * IRQL / PAGEABILITY CONTRACT -- do not weaken this without reading the note.
 *
 * This file deliberately declares NO `#pragma alloc_text(PAGE, ...)` and calls
 * NO `PAGED_CODE()`. Everything lands in .text, which is non-paged.
 *
 * That is not an oversight and it is not merely conservative. Several DXGK DDIs
 * are called at DISPATCH_LEVEL or above -- DxgkDdiPatch, DxgkDdiSubmitCommand,
 * DxgkDdiBuildPagingBuffer, DxgkDdiPreemptCommand, the ISR and the DPC -- and
 * a page fault above APC_LEVEL is bugcheck D1 (DRIVER_IRQL_NOT_LESS_OR_EQUAL).
 * The UTM/virtio-gpu WDDM miniport shipped that exact bug and had to fix it, so
 * it is a paid-for lesson rather than a hypothetical.
 *
 * The trap is that marking code pageable LOOKS like good practice and costs
 * nothing until the machine bugchecks under memory pressure -- which is to say,
 * on someone else's machine, months later. If pageability is ever wanted here,
 * it must be argued per-function against the documented IRQL of that specific
 * DDI, never applied file-wide.
 */

/* ---------------------------------------------------------------------------
 * Adapter lifecycle
 * ------------------------------------------------------------------------- */

_Use_decl_annotations_
static NTSTATUS AgxwAddDevice(const PDEVICE_OBJECT PhysicalDeviceObject,
                              PVOID *MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter;
    NTSTATUS status;

    if (PhysicalDeviceObject == NULL || MiniportDeviceContext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    adapter = (PAGXW_ADAPTER)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(AGXW_ADAPTER), AGXW_POOL_TAG);
    if (adapter == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(adapter, sizeof(*adapter));
    status = AppleDisplayLibraryInitializeEmbedded(
        &adapter->Display, sizeof(adapter->Display),
        FIELD_OFFSET(APPLE_DISPLAY_DEVICE, Started),
        FIELD_OFFSET(APPLE_DISPLAY_DEVICE,
                     EmbeddedResourceInventoryReady),
        PhysicalDeviceObject);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
        return status;
    }
    adapter->DisplayInitialized = TRUE;
    AgxwInitializeDisplayFlip(adapter);
    /* Publish a usable VidMm topology from the first capability query.  This
     * field previously remained zero from the allocation above, causing both
     * DRIVERCAPS and QUERYSEGMENT4 to advertise a zero-byte aperture. */
    adapter->ApertureSegmentSize =
        (SIZE_T)AGXW_APERTURE_SEGMENT_SIZE;
    adapter->MailboxRing = (struct ntasi_asc_message *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        AGXW_MAILBOX_RING_CAPACITY * sizeof(*adapter->MailboxRing),
        AGXW_MAILBOX_RING_TAG);
    adapter->ApplicationRing =
        (struct ntasi_asc_message *)ExAllocatePool2(
            POOL_FLAG_NON_PAGED,
            AGXW_APPLICATION_RING_CAPACITY *
                sizeof(*adapter->ApplicationRing),
            AGXW_APPLICATION_RING_TAG);
    if (adapter->MailboxRing == NULL || adapter->ApplicationRing == NULL) {
        if (adapter->ApplicationRing != NULL) {
            ExFreePoolWithTag(adapter->ApplicationRing,
                              AGXW_APPLICATION_RING_TAG);
        }
        if (adapter->MailboxRing != NULL) {
            ExFreePoolWithTag(adapter->MailboxRing,
                              AGXW_MAILBOX_RING_TAG);
        }
        (VOID)AppleDisplayLibraryRemoveEmbedded(&adapter->Display);
        ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ExInitializeWorkItem(&adapter->MailboxWorkItem,
                         AgxwMailboxWorker, adapter);
    adapter->PhysicalDeviceObject = PhysicalDeviceObject;
    AgxwInitializeDisplayAllocationTrace(adapter);
    ExInitializePushLock(&adapter->DeviceLock);
    KeInitializeSpinLock(&adapter->LegacySchedulerLock);
    AgxwCompletionInitializeDeferred(adapter);
    agxw_completion_store_init(&adapter->CompletionStore);
    agxw_hardware_state_init(&adapter->HardwareState);
    agxw_vm_table_init(&adapter->VmTable);
    agxw_context_table_init(&adapter->ContextTable);
    status = AgxwInitializePagingState(adapter);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(adapter->ApplicationRing,
                          AGXW_APPLICATION_RING_TAG);
        ExFreePoolWithTag(adapter->MailboxRing,
                          AGXW_MAILBOX_RING_TAG);
        (VOID)AppleDisplayLibraryRemoveEmbedded(&adapter->Display);
        ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
        return status;
    }
    status = AgxwInitializeQueueBackend(adapter);
    if (!NT_SUCCESS(status)) {
        AgxwDestroyPagingState(adapter);
        ExFreePoolWithTag(adapter->ApplicationRing,
                          AGXW_APPLICATION_RING_TAG);
        ExFreePoolWithTag(adapter->MailboxRing,
                          AGXW_MAILBOX_RING_TAG);
        (VOID)AppleDisplayLibraryRemoveEmbedded(&adapter->Display);
        ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
        return status;
    }
    AgxwInitializeUserUat(adapter);
    AgxwInitializeContext0(adapter);
    AgxwInitializeFirmwareHandoff(adapter);
    AgxwInitializeHardwareBackend(adapter);

    /* Identity is fixed at compile time for this target; the measured values
     * replace the pinned ones once the identity registers have been read in
     * StartDevice. Publishing it here means KMTQAITYPE_UMDRIVERPRIVATE has a
     * truthful answer even if firmware boot later fails. */
    adapter->Identity.magic = AGXW_ADAPTER_IDENTITY_MAGIC;
    adapter->Identity.version = AGXW_ADAPTER_IDENTITY_VERSION;
    adapter->Identity.struct_size = sizeof(struct agxw_adapter_identity);
    adapter->Identity.chip_id = AGXW_J414S_CHIP_ID;
    adapter->Identity.gpu_generation = AGXW_J414S_GPU_GENERATION;
    adapter->Identity.gpu_variant = AGXW_J414S_GPU_VARIANT;
    adapter->Identity.gpu_revision = AGXW_J414S_GPU_REVISION;
    adapter->Identity.contract_version = AGXW_CONTRACT_VERSION;
    adapter->Identity.params_blob_size = AGXW_PARAMS_GLOBAL_SIZE;

    *MiniportDeviceContext = adapter;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwHardwareStatusToNtStatus(
    int status,
    const struct agxw_hardware_state *state)
{
    switch (status) {
    case AGXW_HW_OK:
        return STATUS_SUCCESS;
    case AGXW_HW_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case AGXW_HW_ERR_BACKEND_UNAVAILABLE:
        return STATUS_NOT_SUPPORTED;
    case AGXW_HW_ERR_STATE:
        return STATUS_INVALID_DEVICE_STATE;
    case AGXW_HW_ERR_START:
    case AGXW_HW_ERR_ROLLBACK:
    case AGXW_HW_ERR_STOP:
        if (state != NULL && !NT_SUCCESS((NTSTATUS)state->backend_status)) {
            return (NTSTATUS)state->backend_status;
        }
        return STATUS_UNSUCCESSFUL;
    default:
        return STATUS_DRIVER_INTERNAL_ERROR;
    }
}

/*
 * Finish the hardware half of a prior PnP stop.
 *
 * StopDevice is called while dxgkrnl still owns its system devices and
 * contexts, so it may only establish the no-DMA boundary and retain all
 * persistent backing.  By the following StartDevice, dxgkrnl has closed the
 * device/VM layer.  Only then is it legal to run the normal reverse hardware
 * transaction (which frees RTKit/initdata/UAT state) before starting a fresh
 * firmware lifetime.  Process objects and VidMm's CPU page-table shadows are
 * deliberately allowed to survive; later CreateDevice rebinds their roots.
 */
static NTSTATUS AgxwFinalizePnpRetainedStop(PAGXW_ADAPTER Adapter)
{
    int result;
    BOOLEAN busy;

    if (Adapter == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Adapter->PnpRetainedStop)
        return STATUS_SUCCESS;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchange(&Adapter->TdrDmaQuiesced, 0, 0) == 0 ||
        InterlockedCompareExchange(&Adapter->TdrDeferredAbandon, 0, 0) != 0)
        return STATUS_DEVICE_BUSY;

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    busy = Adapter->VmTable.live_count != 0u ||
           Adapter->ContextTable.live_count != 0u ||
           Adapter->UserUat.live_count != 0u;
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (busy)
        return STATUS_DEVICE_BUSY;

    result = agxw_hardware_stop(&Adapter->HardwareState,
                                &Adapter->HardwareOps);
    if (result != AGXW_HW_OK)
        return AgxwHardwareStatusToNtStatus(
            result, &Adapter->HardwareState);

    Adapter->HardwarePrepared = FALSE;
    Adapter->FirmwareBooted = FALSE;
    Adapter->PnpRetainedStop = FALSE;
    (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 0);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwStartDevice(const PVOID MiniportDeviceContext,
                                DXGK_START_INFO *DxgkStartInfo,
                                DXGKRNL_INTERFACE *DxgkInterface,
                                PULONG NumberOfVideoPresentSources,
                                PULONG NumberOfChildren)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL || DxgkStartInfo == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    adapter->DxgkStartInfo = *DxgkStartInfo;

    /*
     * COPY ONLY `Size` BYTES OF DXGKRNL_INTERFACE -- never sizeof().
     *
     * dxgkrnl does not necessarily hand back the same version of
     * DXGKRNL_INTERFACE the driver compiled against. A `*DxgkInterface`
     * struct-copy reads sizeof(DXGKRNL_INTERFACE) bytes out of a buffer that
     * may be SMALLER, i.e. past the end of a system allocation. The
     * virtio-gpu miniport shipped exactly that and crashed on it
     * (reference-utm-neptune-kmd 9165e960, then b56826bc for the
     * larger-than-expected case).
     *
     * Degrading to the smaller of the two is safe in both directions because
     * DXGKRNL_INTERFACE only ever appends: a shorter one means the tail
     * callbacks are absent, which we must then not call, and a longer one
     * means there are callbacks we do not know about, which we will not call
     * anyway. Everything we do use must be null-checked before use rather
     * than assumed present.
     */
    RtlZeroMemory(&adapter->DxgkInterface, sizeof(adapter->DxgkInterface));
    {
        ULONG copy = DxgkInterface->Size;

        if (copy > sizeof(adapter->DxgkInterface)) {
            copy = sizeof(adapter->DxgkInterface);
        }
        if (copy < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DeviceHandle)) {
            /* Too small to contain even the adapter handle: we cannot call
             * anything back, so there is no safe way to continue. */
            return STATUS_REVISION_MISMATCH;
        }
        RtlCopyMemory(&adapter->DxgkInterface, DxgkInterface, copy);
        adapter->DxgkInterfaceSize = copy;
    }

    /*
     * RENDER-ONLY. Zero sources, zero children.
     *
     * This is the load-bearing consequence of the architecture decision
     * (../README.md SS4): drivers/AppleDisplay keeps the panel and the POST
     * display ownership it takes via DxgkCbAcquirePostDisplayOwnership
     * (AppleDisplay.c:509). We never call that callback, never implement a
     * VidPN DDI, and can never take the desktop down by failing to drive a
     * display we do not own.
     */
    *NumberOfVideoPresentSources = 0;
    *NumberOfChildren = 0;

    /*
     * Start mode is read from the device's driver key and defaults to
     * DISABLED. Everything below is gated on the resolved policy rather than
     * on ad-hoc conditions, so a capability this driver has not positively
     * granted itself cannot be reached.
     */
    adapter->StartMode = AgxwReadStartMode(adapter->PhysicalDeviceObject);
    if (agxw_start_policy_for_mode(adapter->StartMode, &adapter->StartPolicy) != 0) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    agxw_probe_init(&adapter->Probe, adapter->StartMode);

    /* A PnP restart reaches StartDevice on the same adapter object.  Retire
     * the physically stopped old firmware lifetime before any new policy can
     * publish an adapter or touch hardware. */
    {
        NTSTATUS retainedStatus =
            AgxwFinalizePnpRetainedStop(adapter);

        if (!NT_SUCCESS(retainedStatus))
            return retainedStatus;
    }

    if (adapter->StartPolicy.touch_hardware) {
        int result;
        NTSTATUS startStatus;
        NTSTATUS displayStatus;
        ULONG displaySources = 0u;
        ULONG displayChildren = 0u;
        int32_t telemetryBackendStatus;
        int32_t telemetryStartBackendStatus;
        struct agxw_full_start_result fullStartResult;

        /*
         * FULL MODE. agxw_hardware_start preflights the complete backend before
         * callback zero, then executes the AppleAgxGpu-proven order and rolls
         * back in reverse. The resource/carveout/aperture/interrupt/PMGR/ASC/
         * context-0/RTKit/initdata/firmware transaction is complete. Every
         * callback is preflighted before callback zero, and each failure
         * retains or reverses its exact ownership prefix.
         */
        RtlZeroMemory(&adapter->AscBootTrace,
                      sizeof(adapter->AscBootTrace));
        result = agxw_hardware_start(&adapter->HardwareState,
                                     &adapter->HardwareOps);
        startStatus = AgxwHardwareStatusToNtStatus(
            result, &adapter->HardwareState);
        if (adapter->FirmwareBootTrace.valid != 0u) {
            const struct agxw_firmware_state *firmware =
                &adapter->FirmwareState;

            adapter->FirmwareBootTrace.platform_status =
                firmware->platform_status;
            adapter->FirmwareBootTrace.release_status =
                firmware->release_status;
            adapter->FirmwareBootTrace.firmware_flags =
                ((uint32_t)firmware->initdata_ready << 0) |
                ((uint32_t)firmware->heaps_ready << 1) |
                ((uint32_t)firmware->rtkit_booted << 2) |
                ((uint32_t)firmware->power_auto_enabled << 3) |
                ((uint32_t)firmware->firmware_endpoint_started << 4) |
                ((uint32_t)firmware->doorbell_endpoint_started << 5) |
                ((uint32_t)firmware->init_published << 6) |
                ((uint32_t)firmware->device_control_sent << 7) |
                ((uint32_t)firmware->kick_firmware_sent << 8) |
                ((uint32_t)firmware->power_committed << 9) |
                ((uint32_t)firmware->started << 10) |
                ((uint32_t)firmware->transition_active << 11) |
                ((uint32_t)firmware->recovery_required << 12);
            AgxwWriteFirmwareBootTrace(
                adapter->PhysicalDeviceObject,
                &adapter->FirmwareBootTrace);
        }
        if (adapter->AscBootTrace.valid != 0u) {
            /* Sampling occurred while the hardware transaction owned its
             * mappings. Persist only now, after start/rollback returned, so
             * registry I/O cannot reenter an MMIO recovery callback. */
            AgxwWriteAscBootTrace(
                adapter->PhysicalDeviceObject,
                &adapter->AscBootTrace);
        }
        telemetryBackendStatus = adapter->HardwareState.backend_status;
        telemetryStartBackendStatus =
            adapter->HardwareState.start_backend_status;
        /* The final stage uses ACQUIRE_RETAINED as an outer ownership signal.
         * Preserve the useful nested failure instead: FirmwareState keeps the
         * original platform callback NTSTATUS and the cleanup/quiesce NTSTATUS
         * that forced retention. The mask still unambiguously records that the
         * failed firmware stage remains owned. */
        if (adapter->HardwareState.failed_stage ==
                AGXW_HW_STAGE_FIRMWARE_HANDOFF &&
            adapter->HardwareState.backend_status ==
                AGXW_HW_BACKEND_ACQUIRE_RETAINED) {
            telemetryBackendStatus =
                adapter->FirmwareState.release_status;
            telemetryStartBackendStatus =
                adapter->FirmwareState.platform_status;
        }
        if (result != AGXW_HW_OK) {
            agxw_full_start_result_capture(
                &fullStartResult, (int32_t)result,
                adapter->HardwareState.failed_stage,
                adapter->HardwareState.acquired_mask,
                telemetryBackendStatus,
                telemetryStartBackendStatus,
                (int32_t)startStatus);
            AgxwWriteFirstFullStartResult(adapter->PhysicalDeviceObject,
                                          &fullStartResult);
            return startStatus;
        }

        /* A render-only AGX FDO plus a separate KMDOD was proven unusable:
         * LogonUI selected AGX while DWM remained on WARP.  FULL mode is now
         * one adapter.  The same translated resource transaction must carry
         * the exact six DCP windows plus the live POST framebuffer, then the
         * embedded AppleDisplay state machine acquires the panel and exposes
         * its one source/child.  No second hardware consumer exists. */
        if (!adapter->ResourceInventory.unified_display_present) {
            displayStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            displayStatus = AppleDisplayLibrarySetResourceInventory(
                &adapter->Display, &adapter->ResourceInventory.display);
        }
        AgxwWriteAdmissionTrace(
            adapter->PhysicalDeviceObject,
            AGXW_ADMISSION_DISPLAY_RESOURCE,
            adapter->Display.EmbeddedResourceInventoryReady ? 1u : 0u,
            displayStatus,
            adapter->ResourceInventory.unified_display_present,
            adapter->ResourceInventory.display.boot_framebuffer_present
                ? 1u
                : 0u,
            adapter->Display.Started ? 1u : 0u);
        if (NT_SUCCESS(displayStatus)) {
            displayStatus = AppleDisplayLibraryStartDevice(
                &adapter->Display, &adapter->DxgkStartInfo,
                &adapter->DxgkInterface, &displaySources,
                &displayChildren);
            /* Persist the embedded display's own last completed stage before
             * rollback can release its mappings and erase the evidence. The
             * original AppleDisplay hardware-key telemetry is intentionally
             * independent; this adapter-software-key breadcrumb is the one
             * unified WDDM failure record that deployment tooling can always
             * resolve dynamically. */
            AgxwWriteAdmissionTrace(
                adapter->PhysicalDeviceObject,
                AGXW_ADMISSION_DISPLAY_START,
                adapter->Display.StartTelemetry.stage,
                displayStatus,
                (UINT32)adapter->Display.StartTelemetry.device_info_status,
                (UINT32)adapter->Display.StartTelemetry.dcp_prepare_status,
                (UINT32)adapter->Display.StartTelemetry.acquire_post_status);
        }
        if (NT_SUCCESS(displayStatus) &&
            (displaySources != APPLE_DISPLAY_VIDPN_SOURCE_COUNT ||
             displayChildren != APPLE_DISPLAY_CHILD_COUNT)) {
            displayStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (!NT_SUCCESS(displayStatus)) {
            DXGK_DISPLAY_INFORMATION displayInfo;
            int stopResult;

            RtlZeroMemory(&displayInfo, sizeof(displayInfo));
            (VOID)AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership(
                &adapter->Display, APPLE_DISPLAY_VIDPN_TARGET_ID,
                &displayInfo);
            stopResult = agxw_hardware_stop(&adapter->HardwareState,
                                            &adapter->HardwareOps);
            if (stopResult != AGXW_HW_OK) {
                startStatus = AgxwHardwareStatusToNtStatus(
                    stopResult, &adapter->HardwareState);
            } else {
                startStatus = displayStatus;
            }
            adapter->DisplayStarted = FALSE;
            adapter->FirmwareBooted = FALSE;
            adapter->HardwarePrepared = FALSE;
            agxw_full_start_result_capture(
                &fullStartResult, (int32_t)stopResult,
                adapter->HardwareState.failed_stage,
                adapter->HardwareState.acquired_mask,
                (int32_t)displayStatus,
                telemetryStartBackendStatus,
                (int32_t)startStatus);
            AgxwWriteFirstFullStartResult(adapter->PhysicalDeviceObject,
                                          &fullStartResult);
            return startStatus;
        }

        adapter->HardwarePrepared = TRUE;
        adapter->FirmwareBooted = TRUE;
        adapter->DisplayStarted = TRUE;
        (VOID)InterlockedExchange(&adapter->PagingPoisoned, 0);
        (VOID)InterlockedExchange(&adapter->CompletionPoisoned, 0);
        (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 0);
        (VOID)InterlockedExchange(&adapter->MailboxQuiescing, 0);
        (VOID)InterlockedExchange(&adapter->TdrDeferredAbandon, 0);
        (VOID)InterlockedExchange(&adapter->TdrDmaQuiesced, 0);
        AgxwStartDisplayFlip(adapter);
        adapter->Started = TRUE;
        *NumberOfVideoPresentSources = displaySources;
        *NumberOfChildren = displayChildren;
        AgxwEnableQueueBackend(adapter);
        adapter->Probe.start_completed = 1;
        agxw_full_start_result_capture(
            &fullStartResult, (int32_t)AGXW_HW_OK,
            AGXW_FULL_START_NO_STAGE,
            adapter->HardwareState.acquired_mask,
            (int32_t)STATUS_SUCCESS,
            (int32_t)STATUS_SUCCESS,
            (int32_t)STATUS_SUCCESS);
        AgxwWriteFirstFullStartResult(adapter->PhysicalDeviceObject,
                                      &fullStartResult);
        AgxwWriteProbeResult(adapter->PhysicalDeviceObject, &adapter->Probe);
        return STATUS_SUCCESS;
    }

    if (!adapter->StartPolicy.publish_adapter) {
        /* Disabled and unknown modes remain the default fail-closed path. */
        return STATUS_NOT_IMPLEMENTED;
    }

    /*
     * CAPS-PROBE MODE. Deliberately inert: no MMIO is mapped, no interrupt is
     * connected, no DPC is queued, no firmware is touched. The adapter exists
     * only so dxgkrnl will ask it capability questions, which is the one thing
     * we want measured (core/agxw_startmode.h explains why).
     */
    adapter->Started = TRUE;
    adapter->Probe.start_completed = 1;
    AgxwWriteProbeResult(adapter->PhysicalDeviceObject, &adapter->Probe);
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwStopGpuDevice(PAGXW_ADAPTER adapter)
{
    uint32_t attempt;

    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&adapter->DeviceLock);
    if (adapter->PnpRetainedStop) {
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        return STATUS_SUCCESS;
    }
    if (adapter->Stopping) {
        ExReleasePushLockExclusive(&adapter->DeviceLock);
        KeLeaveCriticalRegion();
        return STATUS_DEVICE_BUSY;
    }
    adapter->Stopping = TRUE;
    ExReleasePushLockExclusive(&adapter->DeviceLock);
    KeLeaveCriticalRegion();

    {
        NTSTATUS displayFlipStatus =
            AgxwQuiesceDisplayFlip(adapter);

        if (!NT_SUCCESS(displayFlipStatus)) {
            adapter->Stopping = FALSE;
            return displayFlipStatus;
        }
    }

    if (adapter->HardwareState.acquired_mask != 0u) {
        /* Do not free a single persistent allocation here.  Windows invokes
         * StopDevice before it destroys system contexts/VMs; the former
         * live-count refusal deadlocked pnputil, devcon and even shutdown.
         * Establish the same verified physical STOP used by TDR, retrying
         * once only when a synchronized notification owner was unwinding. */
        for (attempt = 0u; attempt < 2u; attempt++) {
            if (!AgxwQuiesceGpuDmaFailStop(adapter)) {
                adapter->Stopping = FALSE;
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
            if (InterlockedCompareExchange(
                    &adapter->TdrDeferredAbandon, 0, 0) == 0)
                break;
            if (attempt == 0u) {
                LARGE_INTEGER delay;

                delay.QuadPart = -10000ll; /* one millisecond */
                (VOID)KeDelayExecutionThread(
                    KernelMode, FALSE, &delay);
            }
        }
        if (InterlockedCompareExchange(
                &adapter->TdrDeferredAbandon, 0, 0) != 0) {
            adapter->Stopping = FALSE;
            return STATUS_DEVICE_BUSY;
        }
        adapter->PnpRetainedStop = TRUE;
    }

    adapter->FirmwareBooted = FALSE;
    adapter->Started = FALSE;
    (VOID)InterlockedExchange(&adapter->MailboxQuiescing, 1);
    adapter->Stopping = FALSE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwStopDevice(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    NTSTATUS status;

    status = AgxwStopGpuDevice(adapter);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (adapter != NULL && adapter->DisplayStarted) {
        status = AppleDisplayLibraryStopDevice(&adapter->Display);
        if (!NT_SUCCESS(status)) {
            return status;
        }
        adapter->DisplayStarted = FALSE;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwRemoveDevice(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    {
        NTSTATUS status = AgxwStopDevice(adapter);

        if (!NT_SUCCESS(status)) {
            return status;
        }
    }
    {
        NTSTATUS status = AgxwFinalizePnpRetainedStop(adapter);

        if (!NT_SUCCESS(status))
            return status;
    }
    AgxwCompletionCancelDeferred(adapter);
    AgxwDestroyQueueBackend(adapter);
    AgxwDestroyPagingState(adapter);
    AgxwFinalizeDisplayFlip(adapter);
    {
        NTSTATUS displayStatus =
            AppleDisplayLibraryRemoveEmbedded(&adapter->Display);

        if (!NT_SUCCESS(displayStatus)) {
            return displayStatus;
        }
        adapter->DisplayInitialized = FALSE;
    }
    ExFreePoolWithTag(adapter->ApplicationRing, AGXW_APPLICATION_RING_TAG);
    ExFreePoolWithTag(adapter->MailboxRing, AGXW_MAILBOX_RING_TAG);
    ExFreePoolWithTag(adapter, AGXW_POOL_TAG);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AgxwUnload(VOID)
{
}

_Use_decl_annotations_
static NTSTATUS AgxwDispatchIoRequest(const PVOID MiniportDeviceContext,
                                      ULONG VidPnSourceId,
                                      PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    AGXW_UNUSED(MiniportDeviceContext);
    AGXW_UNUSED(VidPnSourceId);
    AGXW_UNUSED(VideoRequestPacket);
    /* Legacy VIDEO_REQUEST_PACKET path. Not used by WDDM 2.x miniports. */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static BOOLEAN AgxwInterruptRoutine(const PVOID MiniportDeviceContext,
                                    ULONG MessageNumber)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    uint32_t count;
    BOOLEAN claimed = FALSE;

    if (adapter == NULL) {
        return FALSE;
    }
    if (adapter->DisplayStarted &&
        AppleDisplayLibraryInterruptRoutine(
            &adapter->Display, MessageNumber)) {
        claimed = TRUE;
    }
    if (MessageNumber != 0u ||
        adapter->MailboxRing == NULL || !adapter->FirmwareBooted ||
        !adapter->RtkitInitialized || !adapter->AscCpuStarted ||
        InterlockedCompareExchange(
            &adapter->MailboxBootPolling, 0, 0) != 0 ||
        adapter->FirmwareState.transition_active != 0u ||
        InterlockedCompareExchange(
            &adapter->MailboxQuiescing, 0, 0) != 0) {
        /* Match AppleAgxGpu's ownership boundary: before boot completes the
         * bounded synchronous poll is the sole I2A consumer.  Draining HELLO
         * here and replaying it through the ordinary worker loses it because
         * service() is not the boot handshake state machine. */
        return claimed;
    }
    for (count = 0; count < AGXW_MAILBOX_DRAIN_LIMIT; count++) {
        struct ntasi_asc_message message;

        if (!AgxwMailboxReceiveRaw(adapter, &message)) {
            break;
        }
        claimed = TRUE;
        if (InterlockedCompareExchange(
                &adapter->MailboxPoisoned, 0, 0) != 0) {
            continue;
        }
        if (!AgxwMailboxRingPush(adapter, &message)) {
            (VOID)InterlockedExchange(&adapter->MailboxOverflow, 1);
            (VOID)InterlockedExchange(&adapter->MailboxPoisoned, 1);
            break;
        }
    }
    if (claimed && adapter->DxgkInterfaceSize >=
            RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbQueueDpc) &&
        adapter->DxgkInterface.DxgkCbQueueDpc != NULL) {
        adapter->DxgkInterface.DxgkCbQueueDpc(
            adapter->DxgkInterface.DeviceHandle);
    }
    return claimed;
}

_Use_decl_annotations_
static VOID AgxwDpcRoutine(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL) {
        return;
    }
    AgxwCompletionRetryLegacyNotification(adapter);
    AgxwCompletionRetryPreemptNotification(adapter);
    AgxwMailboxQueueWorker(adapter);
    if (adapter->DisplayStarted) {
        AppleDisplayLibraryDpcRoutine(&adapter->Display);
        AgxwQueueDisplayFlipWorker(adapter);
    }
    if (adapter->DxgkInterfaceSize >=
            RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbNotifyDpc) &&
        adapter->DxgkInterface.DxgkCbNotifyDpc != NULL) {
        adapter->DxgkInterface.DxgkCbNotifyDpc(
            adapter->DxgkInterface.DeviceHandle);
    }
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryChildRelations(const PVOID MiniportDeviceContext,
                                        DXGK_CHILD_DESCRIPTOR *ChildRelations,
                                        ULONG ChildRelationsSize)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->DisplayStarted) {
        return STATUS_SUCCESS;
    }
    return AppleDisplayLibraryQueryChildRelations(
        &adapter->Display, ChildRelations, ChildRelationsSize);
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryChildStatus(const PVOID MiniportDeviceContext,
                                     PDXGK_CHILD_STATUS ChildStatus,
                                     BOOLEAN NonDestructiveOnly)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryQueryChildStatus(
        &adapter->Display, ChildStatus, NonDestructiveOnly);
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryDeviceDescriptor(const PVOID MiniportDeviceContext,
                                          ULONG ChildUid,
                                          PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_MONITOR_NO_DESCRIPTOR;
    }
    return AppleDisplayLibraryQueryDeviceDescriptor(
        &adapter->Display, ChildUid, DeviceDescriptor);
}

static NTSTATUS AgxwSetPointerPosition(
    const HANDLE hAdapter,
    const DXGKARG_SETPOINTERPOSITION *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibrarySetPointerPosition(&adapter->Display, Args);
}

static NTSTATUS AgxwSetPointerShape(
    const HANDLE hAdapter,
    const DXGKARG_SETPOINTERSHAPE *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibrarySetPointerShape(&adapter->Display, Args);
}

static NTSTATUS AgxwIsSupportedVidPn(
    const HANDLE hAdapter, DXGKARG_ISSUPPORTEDVIDPN *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryIsSupportedVidPn(&adapter->Display, Args);
}

static NTSTATUS AgxwRecommendFunctionalVidPn(
    const HANDLE hAdapter,
    const DXGKARG_RECOMMENDFUNCTIONALVIDPN *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryRecommendFunctionalVidPn(
        &adapter->Display, Args);
}

static NTSTATUS AgxwEnumVidPnCofuncModality(
    const HANDLE hAdapter,
    const DXGKARG_ENUMVIDPNCOFUNCMODALITY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryEnumVidPnCofuncModality(
        &adapter->Display, Args);
}

static NTSTATUS AgxwSetVidPnSourceVisibility(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEVISIBILITY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibrarySetVidPnSourceVisibility(
        &adapter->Display, Args);
}

static NTSTATUS AgxwCommitVidPn(
    const HANDLE hAdapter, const DXGKARG_COMMITVIDPN *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryCommitVidPn(&adapter->Display, Args);
}

static NTSTATUS AgxwUpdateActiveVidPnPresentPath(
    const HANDLE hAdapter,
    const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryUpdateActiveVidPnPresentPath(
        &adapter->Display, Args);
}

static NTSTATUS AgxwRecommendMonitorModes(
    const HANDLE hAdapter,
    const DXGKARG_RECOMMENDMONITORMODES *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryRecommendMonitorModes(
        &adapter->Display, Args);
}

static NTSTATUS AgxwQueryVidPnHWCapability(
    const HANDLE hAdapter, DXGKARG_QUERYVIDPNHWCAPABILITY *Args)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibraryQueryVidPnHWCapability(
        &adapter->Display, Args);
}

static NTSTATUS AgxwSystemDisplayEnable(
    PVOID MiniportDeviceContext,
    D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
    PUINT Width, PUINT Height, D3DDDIFORMAT *ColorFormat)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter == NULL || !adapter->DisplayStarted) {
        return STATUS_INVALID_PARAMETER;
    }
    return AppleDisplayLibrarySystemDisplayEnable(
        &adapter->Display, TargetId, Flags, Width, Height, ColorFormat);
}

static VOID AgxwSystemDisplayWrite(
    PVOID MiniportDeviceContext, PVOID Source,
    UINT SourceWidth, UINT SourceHeight, UINT SourceStride,
    UINT PositionX, UINT PositionY)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter != NULL && adapter->DisplayStarted) {
        AppleDisplayLibrarySystemDisplayWrite(
            &adapter->Display, Source, SourceWidth, SourceHeight,
            SourceStride, PositionX, PositionY);
    }
}

/*
 * Establish the WDDM TDR no-DMA postcondition without releasing a single
 * VidMm allocation, UAT leaf, persistent queue heap, or initdata page. The
 * poison flags close every producer before DeviceLock waits for an in-progress
 * submit transaction. We terminalize its queue records and stop the firmware
 * worker before touching the ASC transport. Only after physical STOP proof do
 * we abandon the old scheduler epoch and retire its transient submit backing.
 *
 * RTKit quiesce is attempted for the clean protocol transition, but verified
 * ASC STOP is the final ownership boundary. A wedged firmware endpoint can
 * make the first operation fail; it cannot prevent the AP from asserting STOP
 * and reading the independent CPU-status register back. The caller must not
 * return STATUS_SUCCESS if this helper returns FALSE.
 */
static BOOLEAN AgxwQuiesceGpuDmaFailStop(PAGXW_ADAPTER Adapter)
{
    uint32_t attempt;
    BOOLEAN workerIdle;
    BOOLEAN ascInitialized;
    NTSTATUS abandonStatus = STATUS_SUCCESS;

    if (Adapter == NULL) {
        return TRUE;
    }

    (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 0);
    (VOID)InterlockedExchange(&Adapter->PagingPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->CompletionPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->MailboxPoisoned, 1);
    (VOID)InterlockedExchange(&Adapter->MailboxQuiescing, 1);
    KeMemoryBarrier();

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    Adapter->FirmwareBooted = FALSE;
    Adapter->FirmwareState.recovery_required = 1u;
    (VOID)AgxwQueueCompletionFailAllLocked(
        Adapter, NTASI_AGX_QUEUE_FAULT_RESET);
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();

    /* A worker may already have passed its entry gate. It is allocation-free
     * and bounded; wait only for ownership of the preallocated work item, not
     * for an unbounded executive event. */
    for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
        if (InterlockedCompareExchange(
                &Adapter->MailboxWorkQueued, 0, 0) == 0) {
            break;
        }
        KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
    }
    workerIdle = InterlockedCompareExchange(
        &Adapter->MailboxWorkQueued, 0, 0) == 0;

    ascInitialized = Adapter->AscCpuStarted || Adapter->RtkitInitialized;
    if (workerIdle && Adapter->RtkitInitialized &&
        Adapter->RtkitTransportState.rtkit.booted) {
        /* This does not call transport_release(): retained RTKit buffers and
         * all higher firmware backing remain owned for StopDevice. */
        (VOID)ntasi_rtkit_runtime_quiesce(
            &Adapter->RtkitTransportState.rtkit);
    }

    if (ascInitialized) {
        ntasi_asc_cpu_stop(&Adapter->AscTransport);
        for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
            if (!ntasi_asc_cpu_running(&Adapter->AscTransport)) {
                break;
            }
            KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
        }
        /* AppleAscCore intentionally defines CPU_STATUS as diagnostic-only:
         * its STOPPED/RUNNING encoding is not a proven control contract on
         * J414s. CPU_CONTROL.START is the request register used by m1n1,
         * Linux apple.c, and ntasi_asc_cpu_stop_bounded(). A final independent
         * START-clear readback is therefore the durable physical-stop proof. */
        if (ntasi_asc_cpu_running(&Adapter->AscTransport))
            return FALSE;
        Adapter->AscCpuStarted = FALSE;
    }
    (VOID)InterlockedExchange(&Adapter->TdrDmaQuiesced, 1);

    if (Adapter->RtkitInitialized) {
        /* CPU STOP is the proof that firmware has relinquished every shared
         * buffer. Record that ownership fact but deliberately do not release
         * any buffer here. */
        (VOID)ntasi_agx_rtkit_transport_mark_firmware_quiesced(
            &Adapter->RtkitTransportState);
        Adapter->RtkitTransportState.rtkit.booted = false;
    }

    /* MailboxQuiescing closed every new drain/publication attempt. Physical
     * ASC STOP is the actual no-DMA proof. Scheduler notification drains may
     * synchronously call ResetFromTimeout from DxgkCbNotifyInterrupt, and a
     * submission publication can still be unwinding after its accepted send.
     * Neither software owner may turn a proven hardware stop into VIDEO_TDR_
     * FAILURE: retain all completion/backing ledgers, leave every producer
     * poisoned, and defer logical abandonment until those owners unwind. */
    for (attempt = 0u; attempt < AGXW_DMA_STOP_POLL_LIMIT; attempt++) {
        if (InterlockedCompareExchange(
                &Adapter->SubmissionPublicationInFlight, 0, 0) == 0) {
            break;
        }
        KeStallExecutionProcessor(AGXW_DMA_STOP_POLL_STALL_US);
    }
    if (InterlockedCompareExchange(
            &Adapter->SubmissionPublicationInFlight, 0, 0) != 0) {
        (VOID)InterlockedExchange(&Adapter->TdrDeferredAbandon, 1);
        KeMemoryBarrier();
        return TRUE;
    }

    if (InterlockedCompareExchange(
            &Adapter->CompletionNotificationDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->ApplicationCompletionDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->LegacySchedulerDrainOwner, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Adapter->PreemptNotificationDrainOwner, 0, 0) != 0) {
        (VOID)InterlockedExchange(&Adapter->TdrDeferredAbandon, 1);
        KeMemoryBarrier();
        return TRUE;
    }
    (VOID)InterlockedExchange(&Adapter->TdrDeferredAbandon, 0);

    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&Adapter->DeviceLock);
    if (Adapter->InitdataPublished) {
        /* No scheduler notification occurs here: TDR owns and discards the
         * old fence epoch. The completion layer consumes failed outcomes,
         * releases pending_submissions, and retires only per-submit backing.
         * Persistent VidMm/UAT/queue/context/VM allocations remain live. */
        abandonStatus =
            AgxwCompletionAbandonAfterDmaStopLocked(Adapter);
    } else if (InterlockedCompareExchange(
                   &Adapter->AcceptedSubmissionCount, 0, 0) != 0) {
        abandonStatus = STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (NT_SUCCESS(abandonStatus)) {
        Adapter->InitdataPublished = FALSE;
        (VOID)InterlockedExchange(&Adapter->MailboxRingHead, 0);
        (VOID)InterlockedExchange(&Adapter->MailboxRingTail, 0);
        (VOID)InterlockedExchange(&Adapter->ApplicationRingHead, 0);
        (VOID)InterlockedExchange(&Adapter->ApplicationRingTail, 0);
    }
    ExReleasePushLockExclusive(&Adapter->DeviceLock);
    KeLeaveCriticalRegion();
    if (!NT_SUCCESS(abandonStatus)) {
        /* The ledger is retry-retained by every failing abandon primitive.
         * ASC STOP has already made it impossible for firmware to observe
         * that retained state, so fail-stop remains established even when
         * bookkeeping cannot be retired in this callback. */
        (VOID)InterlockedExchange(&Adapter->TdrDeferredAbandon, 1);
        KeMemoryBarrier();
        return TRUE;
    }
    KeMemoryBarrier();
    return TRUE;
}

static VOID AgxwPersistTdrPagingDiagnostics(PAGXW_ADAPTER Adapter)
{
    struct agxw_paging_diagnostics *diagnostics;

    if (Adapter == NULL || Adapter->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    diagnostics = ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*diagnostics),
        AGXW_PAGING_DIAGNOSTICS_TAG);
    if (diagnostics == NULL) {
        return;
    }
    AgxwCapturePagingDiagnostics(Adapter, diagnostics);
    AgxwWritePagingDiagnostics(
        Adapter->PhysicalDeviceObject, diagnostics);
    ExFreePoolWithTag(diagnostics, AGXW_PAGING_DIAGNOSTICS_TAG);
}

_Use_decl_annotations_
static NTSTATUS AgxwSetPowerState(const PVOID MiniportDeviceContext,
                                  ULONG DeviceUid, DEVICE_POWER_STATE DevicePowerState,
                                  POWER_ACTION ActionType)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    NTSTATUS displayStatus;

    /* This render-only adapter publishes no child power devices. D0 is
     * therefore bookkeeping only while the adapter is live. A lower adapter
     * D-state is different: firmware must not be left able to DMA while the
     * platform gates GPX/AFR/GFX. Until retained-state wake is implemented,
     * use the same permanent fail-stop as TDR. The adapter stays allocated and
     * a later StopDevice owns ordinary reverse-order teardown. */
    if (adapter != NULL && DeviceUid == DISPLAY_ADAPTER_HW_ID &&
        DevicePowerState != PowerDeviceD0) {
        if (!AgxwQuiesceGpuDmaFailStop(adapter)) {
            KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)adapter,
                         (ULONG_PTR)DevicePowerState, 0u, 0u);
        }
    }
    if (adapter != NULL && adapter->DisplayStarted) {
        displayStatus = AppleDisplayLibrarySetPowerState(
            &adapter->Display, DeviceUid, DevicePowerState, ActionType);
        if (!NT_SUCCESS(displayStatus)) {
            return displayStatus;
        }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwNotifyAcpiEvent(const PVOID MiniportDeviceContext,
                                    DXGK_EVENT_TYPE EventType, ULONG Event,
                                    PVOID Argument, PULONG AcpiFlags)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter != NULL && adapter->DisplayStarted) {
        return AppleDisplayLibraryNotifyAcpiEvent(
            &adapter->Display, EventType, Event, Argument, AcpiFlags);
    }
    if (AcpiFlags != NULL) {
        *AcpiFlags = 0;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AgxwResetDevice(const PVOID MiniportDeviceContext)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter != NULL && adapter->DisplayStarted) {
        AppleDisplayLibraryResetDevice(&adapter->Display);
    }
    /* Called at bugcheck time. Must not allocate, must not wait. */
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryInterface(const PVOID MiniportDeviceContext,
                                   PQUERY_INTERFACE QueryInterface)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;

    if (adapter != NULL && adapter->DisplayStarted) {
        return AppleDisplayLibraryQueryInterface(
            &adapter->Display, QueryInterface);
    }
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
static VOID AgxwControlEtwLogging(BOOLEAN Enable, ULONG Flags, UCHAR Level)
{
    AGXW_UNUSED(Enable);
    AGXW_UNUSED(Flags);
    AGXW_UNUSED(Level);
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryAdapterInfoDdi(const HANDLE hAdapter,
                                        const DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || pQueryAdapterInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started ||
        adapter->StartPolicy.answer_capability_queries == 0u) {
        return STATUS_DEVICE_NOT_READY;
    }
    return AgxwQueryAdapterInfo(adapter, pQueryAdapterInfo);
}

static NTSTATUS AgxwStandardAllocationGeometry(
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *Args,
    uint64_t *AllocationSize,
    UINT *Width,
    UINT *Height,
    D3DDDIFORMAT *Format)
{
    UINT width;
    UINT height;
    UINT *pitchOut = NULL;
    uint64_t pitch;
    uint64_t rows;
    BOOLEAN crossAdapter = FALSE;

    switch (Args->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
        if (Args->pCreateSharedPrimarySurfaceData == NULL) {
            return STATUS_NO_MEMORY;
        }
        width = Args->pCreateSharedPrimarySurfaceData->Width;
        height = Args->pCreateSharedPrimarySurfaceData->Height;
        *Format = Args->pCreateSharedPrimarySurfaceData->Format;
        break;
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
        if (Args->pCreateShadowSurfaceData == NULL) {
            return STATUS_NO_MEMORY;
        }
        width = Args->pCreateShadowSurfaceData->Width;
        height = Args->pCreateShadowSurfaceData->Height;
        *Format = Args->pCreateShadowSurfaceData->Format;
        pitchOut = &Args->pCreateShadowSurfaceData->Pitch;
        break;
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
        if (Args->pCreateStagingSurfaceData == NULL) {
            return STATUS_NO_MEMORY;
        }
        width = Args->pCreateStagingSurfaceData->Width;
        height = Args->pCreateStagingSurfaceData->Height;
        *Format = D3DDDIFMT_X8R8G8B8;
        pitchOut = &Args->pCreateStagingSurfaceData->Pitch;
        break;
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
        if (Args->pCreateGdiSurfaceData == NULL) {
            return STATUS_NO_MEMORY;
        }
        width = Args->pCreateGdiSurfaceData->Width;
        height = Args->pCreateGdiSurfaceData->Height;
        *Format = Args->pCreateGdiSurfaceData->Format;
        pitchOut = &Args->pCreateGdiSurfaceData->Pitch;
        crossAdapter =
            Args->pCreateGdiSurfaceData->Type ==
                D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER ||
            Args->pCreateGdiSurfaceData->Type ==
                D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE_CROSSADAPTER;
        if (crossAdapter &&
            Args->pCreateGdiSurfaceData->Format == D3DDDIFMT_UNKNOWN) {
            /* A D3D12 cross-adapter heap is described as a byte buffer. */
            if (width == 0u) {
                return STATUS_NO_MEMORY;
            }
            *pitchOut = width;
            *AllocationSize = (uint64_t)width;
            *Width = width;
            *Height = 1u;
            return STATUS_SUCCESS;
        }
        break;
    default:
        /* GETSTANDARDALLOCATIONDRIVERDATA documents only SUCCESS and
         * NO_MEMORY.  WDDM 2.0 has no other standard allocation shape that
         * this driver can safely translate into its private contract. */
        return STATUS_NO_MEMORY;
    }

    /* AppleDisplay's proven linear scanout contract is BGRA32 with stride
     * width*4.  The same layout is used for lockable shadow/staging/GDI
     * allocations so that a later Present copy has no format-dependent pitch
     * conversion. */
    pitch = (uint64_t)width * UINT64_C(4);
    rows = (uint64_t)height;
    if (crossAdapter) {
        /* Cross-adapter textures use the runtime-defined 128-byte pitch and
         * four-row height alignment. */
        pitch = (pitch + UINT64_C(127)) & ~UINT64_C(127);
        rows = (rows + UINT64_C(3)) & ~UINT64_C(3);
    }
    if (width == 0u || height == 0u || pitch > MAXULONG ||
        pitch > UINT64_MAX / rows) {
        return STATUS_NO_MEMORY;
    }
    *AllocationSize = pitch * rows;
    *Width = width;
    *Height = height;
    if (pitchOut != NULL) {
        *pitchOut = (UINT)pitch;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwGetStandardAllocationDriverDataImpl(
    const HANDLE hAdapter,
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pGetStandardAllocationDriverData)
{
    struct agxw_resource_private *resourcePrivate;
    struct agxw_alloc_private *allocationPrivate;
    UINT suppliedAllocationSize;
    UINT suppliedResourceSize;
    uint64_t allocationSize;
    uint64_t standardDescriptor;
    UINT width;
    UINT height;
    D3DDDIFORMAT format;
    NTSTATUS status;

    if (hAdapter == NULL || pGetStandardAllocationDriverData == NULL ||
        pGetStandardAllocationDriverData->PhysicalAdapterIndex != 0u) {
        /* This callback's documented failure is STATUS_NO_MEMORY; do not leak
         * an undocumented validation status through dxgkrnl's trusted call. */
        return STATUS_NO_MEMORY;
    }

    suppliedAllocationSize =
        pGetStandardAllocationDriverData->AllocationPrivateDriverDataSize;
    suppliedResourceSize =
        pGetStandardAllocationDriverData->ResourcePrivateDriverDataSize;
    pGetStandardAllocationDriverData->AllocationPrivateDriverDataSize =
        (UINT)sizeof(struct agxw_alloc_private);
    pGetStandardAllocationDriverData->ResourcePrivateDriverDataSize =
        (UINT)sizeof(struct agxw_resource_private);

    /* The first call is a size query.  Per the WDK contract it must not mutate
     * the standard-allocation union during this phase. */
    if (pGetStandardAllocationDriverData->pAllocationPrivateDriverData == NULL &&
        pGetStandardAllocationDriverData->pResourcePrivateDriverData == NULL) {
        return STATUS_SUCCESS;
    }
    if ((pGetStandardAllocationDriverData->pAllocationPrivateDriverData != NULL &&
         suppliedAllocationSize < sizeof(struct agxw_alloc_private)) ||
        (pGetStandardAllocationDriverData->pResourcePrivateDriverData != NULL &&
         suppliedResourceSize < sizeof(struct agxw_resource_private))) {
        return STATUS_NO_MEMORY;
    }

    status = AgxwStandardAllocationGeometry(
        pGetStandardAllocationDriverData, &allocationSize, &width, &height,
        &format);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (agxw_standard_desc_pack(width, height, (uint32_t)format,
                                &standardDescriptor) != 0) {
        return STATUS_NO_MEMORY;
    }

    if (pGetStandardAllocationDriverData->pResourcePrivateDriverData != NULL) {
        resourcePrivate = (struct agxw_resource_private *)
            pGetStandardAllocationDriverData->pResourcePrivateDriverData;
        RtlZeroMemory(resourcePrivate, sizeof(*resourcePrivate));
        resourcePrivate->version = AGXW_RESOURCE_PRIVATE_VERSION;
        resourcePrivate->struct_size = (uint32_t)sizeof(*resourcePrivate);
        resourcePrivate->allocation_count =
            AGXW_MAX_ALLOCATIONS_PER_RESOURCE;
    }
    if (pGetStandardAllocationDriverData->pAllocationPrivateDriverData != NULL) {
        allocationPrivate = (struct agxw_alloc_private *)
            pGetStandardAllocationDriverData->pAllocationPrivateDriverData;
        RtlZeroMemory(allocationPrivate, sizeof(*allocationPrivate));
        allocationPrivate->version = AGXW_ALLOC_PRIVATE_VERSION;
        allocationPrivate->struct_size =
            (uint32_t)sizeof(*allocationPrivate);
        allocationPrivate->size = allocationSize;
        allocationPrivate->flags =
            AGXW_ALLOC_WRITEBACK | AGXW_ALLOC_SHAREABLE;
        allocationPrivate->align_log2 = AGXW_PAGE_BITS;
        allocationPrivate->reserved = standardDescriptor;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwGetStandardAllocationDriverData(
    const HANDLE hAdapter,
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *pGetStandardAllocationDriverData)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    UINT32 pointerMask = 0u;
    UINT32 suppliedSizes = 0u;
    UINT32 returnedSizes = 0u;
    UINT32 allocationType = MAXULONG;
    NTSTATUS status;

    if (pGetStandardAllocationDriverData != NULL) {
        if (pGetStandardAllocationDriverData->pAllocationPrivateDriverData !=
            NULL) {
            pointerMask |= 1u;
        }
        if (pGetStandardAllocationDriverData->pResourcePrivateDriverData !=
            NULL) {
            pointerMask |= 2u;
        }
        allocationType =
            (UINT32)pGetStandardAllocationDriverData->StandardAllocationType;
        suppliedSizes =
            (pGetStandardAllocationDriverData
                 ->AllocationPrivateDriverDataSize & UINT32_C(0xffff)) |
            ((pGetStandardAllocationDriverData
                  ->ResourcePrivateDriverDataSize & UINT32_C(0xffff)) << 16);
    }

    status = AgxwGetStandardAllocationDriverDataImpl(
        hAdapter, pGetStandardAllocationDriverData);

    if (pGetStandardAllocationDriverData != NULL) {
        returnedSizes =
            (pGetStandardAllocationDriverData
                 ->AllocationPrivateDriverDataSize & UINT32_C(0xffff)) |
            ((pGetStandardAllocationDriverData
                  ->ResourcePrivateDriverDataSize & UINT32_C(0xffff)) << 16);
    }
    if (adapter != NULL && adapter->PhysicalDeviceObject != NULL) {
        (VOID)InterlockedIncrement(
            &adapter->DisplayAllocationTrace.StandardCalls);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardStatus, (LONG)status);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardType,
            (LONG)allocationType);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardPointerMask,
            (LONG)pointerMask);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardSuppliedSizes,
            (LONG)suppliedSizes);
        (VOID)InterlockedExchange(
            &adapter->DisplayAllocationTrace.StandardReturnedSizes,
            (LONG)returnedSizes);
        AgxwWriteDisplayAllocationTrace(adapter);
        AgxwWriteAdmissionTrace(
            adapter->PhysicalDeviceObject,
            AGXW_ADMISSION_STANDARD_ALLOCATION, pointerMask, status,
            allocationType, suppliedSizes, returnedSizes);
    }
    return status;
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryDependentEngineGroup(
    const HANDLE hAdapter,
    DXGKARG_QUERYDEPENDENTENGINEGROUP *pQueryDependentEngineGroup)
{
    /* The current WDDM contract includes the node being reset in this mask.
     * This adapter has exactly one node, so every valid query returns bit 0.
     * Keep the DDI's mandatory-success boundary even for a defensive malformed
     * query; dxgkrnl owns the input and a stale sample's zero mask is not a
     * safer fallback than the complete one-node reset group. */
    AGXW_UNUSED(hAdapter);
    if (pQueryDependentEngineGroup != NULL) {
        pQueryDependentEngineGroup->DependentNodeOrdinalMask =
            UINT32_C(1) << AGXW_NODE_3D;
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwCalibrateGpuClock(
    const HANDLE hAdapter,
    UINT32 NodeOrdinal,
    UINT32 EngineOrdinal,
    DXGKARG_CALIBRATEGPUCLOCK *pClockCalibration)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(NodeOrdinal);
    AGXW_UNUSED(EngineOrdinal);
    AGXW_UNUSED(pClockCalibration);
    /* Firmware does not yet export an AGX timestamp counter.  Substituting QPC
     * would claim a clock domain the history buffer does not actually use. */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwFormatHistoryBuffer(
    const HANDLE hContext,
    DXGKARG_FORMATHISTORYBUFFER *pFormatData)
{
    AGXW_UNUSED(hContext);
    AGXW_UNUSED(pFormatData);
    /* No unformatted AGX timestamp payload is emitted yet.  The non-NULL DDI
     * is required by the render table; failure is explicit and matches the
     * official compute sample until hardware timestamps are implemented. */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static VOID AgxwSetStablePowerState(
    const HANDLE hAdapter,
    const DXGKARG_SETSTABLEPOWERSTATE *pArgs)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pArgs);
    /* Stable-power measurement is advisory and the DDI cannot report failure.
     * PMGR remains at its existing committed operating point. */
}

_Use_decl_annotations_
static NTSTATUS AgxwControlInterrupt(
    const HANDLE hAdapter,
    DXGK_INTERRUPT_TYPE InterruptType,
    BOOLEAN EnableInterrupt)
{
    return AgxwControlDisplayVsync(
        (PAGXW_ADAPTER)hAdapter, InterruptType, EnableInterrupt);
}

_Use_decl_annotations_
static NTSTATUS AgxwEscapeDdi(const HANDLE hAdapter,
                              const DXGKARG_ESCAPE *pEscape)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter == NULL || pEscape == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!adapter->Started || adapter->StartPolicy.answer_escapes == 0u) {
        return STATUS_NOT_SUPPORTED;
    }
    return AgxwEscape(adapter, pEscape);
}

_Use_decl_annotations_
static NTSTATUS AgxwCollectDbgInfo(HANDLE hAdapter,
                                   const DXGKARG_COLLECTDBGINFO *pCollectDbgInfo)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pCollectDbgInfo);
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwGetNodeMetadata(const PVOID hAdapter, UINT NodeOrdinal,
                                    DXGKARG_GETNODEMETADATA *pGetNodeMetadata)
{
    if (pGetNodeMetadata == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    AGXW_UNUSED(hAdapter);

    /* One node, ordinal 0, 3D and compute together -- because AGX sequences
     * VDM and CDM as sub-queues inside a single command queue via
     * drm_asahi_cmd_header's vdm_barrier/cdm_barrier. Splitting them into two
     * WDDM nodes would hand the OS scheduler an ordering the AGX firmware
     * already owns. See CONTRACT.md SS5.3. */
    if (NodeOrdinal != AGXW_NODE_3D) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(pGetNodeMetadata, sizeof(*pGetNodeMetadata));
    pGetNodeMetadata->EngineType = DXGK_ENGINE_TYPE_3D;
    pGetNodeMetadata->GpuMmuSupported = TRUE;
    pGetNodeMetadata->IoMmuSupported = FALSE;
    RtlCopyMemory(pGetNodeMetadata->FriendlyName, L"AGX 3D/Compute",
                  sizeof(L"AGX 3D/Compute"));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwQueryEngineStatus(const PVOID hAdapter,
                                      DXGKARG_QUERYENGINESTATUS *pQueryEngineStatus)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;
    BOOLEAN responsive = FALSE;

    if (adapter != NULL && adapter->Started && !adapter->Stopping &&
        adapter->HardwarePrepared && adapter->FirmwareBooted &&
        adapter->RtkitInitialized && adapter->AscCpuStarted &&
        adapter->FirmwareState.recovery_required == 0u &&
        InterlockedCompareExchange(
            &adapter->PagingPoisoned, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &adapter->CompletionPoisoned, 0, 0) == 0 &&
        InterlockedCompareExchange(
            &adapter->MailboxPoisoned, 0, 0) == 0) {
        responsive = TRUE;
    }
    if (pQueryEngineStatus != NULL) {
        pQueryEngineStatus->EngineStatus.Responsive = responsive;
    }
    /* dxgkrnl consumes Responsive as the result. Failing this DDI turns an
     * observed hang into a fatal miniport contract violation. */
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwResetEngine(const PVOID hAdapter,
                                DXGKARG_RESETENGINE *pResetEngine)
{
    AGXW_UNUSED(hAdapter);
    AGXW_UNUSED(pResetEngine);
    /*
     * SEAM (Stage 5): TDR. agx-recovery-core already implements the AGX
     * fault/timeout halt-resume sequence and the RecoverChannel handshake
     * (recovery.c, 370 lines, host-tested). Until it is wired, returning
     * NOT_IMPLEMENTED means a hang escalates to adapter reset rather than
     * being silently "recovered" -- which is the honest failure.
     */
    return STATUS_NOT_IMPLEMENTED;
}

_Use_decl_annotations_
static NTSTATUS AgxwResetFromTimeout(const HANDLE hAdapter)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    if (adapter != NULL && !AgxwQuiesceGpuDmaFailStop(adapter)) {
        /* Returning an error makes dxgkrnl bugcheck anyway. If neither the
         * bounded RTKit transition nor verified ASC STOP can establish the
         * mandatory no-DMA postcondition, stop here without falsely reporting
         * a reset while the coprocessor can still access system memory. */
        KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)adapter, 0u, 0u, 0u);
    }
    AgxwPersistTdrPagingDiagnostics(adapter);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwRestartFromTimeout(const HANDLE hAdapter)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)hAdapter;

    /* There is not yet a retained-initdata restart transaction. Keep this
     * adapter fail-stopped instead of tearing down live VidMm allocations or
     * pretending the firmware was rebooted. PnP StopDevice performs the only
     * legal backing teardown. */
    if (adapter != NULL && !AgxwQuiesceGpuDmaFailStop(adapter)) {
        KeBugCheckEx(VIDEO_TDR_FAILURE, (ULONG_PTR)adapter, 1u, 0u, 0u);
    }
    AgxwPersistTdrPagingDiagnostics(adapter);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AgxwStopDeviceAndReleasePostDisplayOwnership(
    PVOID MiniportDeviceContext, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    PAGXW_ADAPTER adapter = (PAGXW_ADAPTER)MiniportDeviceContext;
    NTSTATUS status;

    if (adapter == NULL || DisplayInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    status = AgxwStopGpuDevice(adapter);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    if (!adapter->DisplayStarted) {
        RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
        return STATUS_SUCCESS;
    }
    status = AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership(
        &adapter->Display, TargetId, DisplayInfo);
    if (NT_SUCCESS(status)) {
        adapter->DisplayStarted = FALSE;
    }
    return status;
}

/* ---------------------------------------------------------------------------
 * DriverEntry
 * ------------------------------------------------------------------------- */

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    DRIVER_INITIALIZATION_DATA init;

    if (DriverObject == NULL || RegistryPath == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    /*
     * NX POOL -- this call is what makes /DPOOL_NX_OPTIN mean anything.
     *
     * Defining POOL_NX_OPTIN alone does NOTHING. It only remaps the legacy
     * ExAllocatePoolWithTag family's NonPagedPool to NonPagedPoolNx, and only
     * once ExInitializeDriverRuntime(DrvRtPoolNxOptIn) has run. A build that
     * defines the macro without this call carries a define that reads like
     * protection while providing none -- which is worse than omitting it,
     * because the next reader believes the property holds. Task #12 caught
     * exactly that here.
     *
     * This call is defence in depth for allocations made by WDK header inlines
     * we do not control. Our OWN code is held to ExAllocatePool2 by
     * tests/check-kernel-safety.py, which is the structural guarantee; a
     * source-scan cannot see inside a header inline, so both are needed and
     * neither is redundant.
     *
     * Must be the first thing DriverEntry does: allocations before it are not
     * covered.
     */
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    RtlZeroMemory(&init, sizeof(init));

    /* AppleAgxWddm.h pins this macro before the WDK headers are included, so
     * both this value and DRIVER_INITIALIZATION_DATA's conditional layout are
     * the WDDM 2.0 interface we actually implement. */
    init.Version = DXGKDDI_INTERFACE_VERSION;

    /* --- lifecycle and PnP --- */
    init.DxgkDdiAddDevice = AgxwAddDevice;
    init.DxgkDdiStartDevice = AgxwStartDevice;
    init.DxgkDdiStopDevice = AgxwStopDevice;
    init.DxgkDdiRemoveDevice = AgxwRemoveDevice;
    init.DxgkDdiUnload = AgxwUnload;
    init.DxgkDdiDispatchIoRequest = AgxwDispatchIoRequest;
    init.DxgkDdiInterruptRoutine = AgxwInterruptRoutine;
    init.DxgkDdiDpcRoutine = AgxwDpcRoutine;
    init.DxgkDdiQueryChildRelations = AgxwQueryChildRelations;
    init.DxgkDdiQueryChildStatus = AgxwQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = AgxwQueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = AgxwSetPowerState;
    init.DxgkDdiNotifyAcpiEvent = AgxwNotifyAcpiEvent;
    init.DxgkDdiResetDevice = AgxwResetDevice;
    init.DxgkDdiQueryInterface = AgxwQueryInterface;
    init.DxgkDdiControlEtwLogging = AgxwControlEtwLogging;
    init.DxgkDdiQueryAdapterInfo = AgxwQueryAdapterInfoDdi;
    init.DxgkDdiEscape = AgxwEscapeDdi;
    init.DxgkDdiCollectDbgInfo = AgxwCollectDbgInfo;
    init.DxgkDdiGetScanLine = AgxwGetScanLine;
    init.DxgkDdiControlInterrupt = AgxwControlInterrupt;
    init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        AgxwStopDeviceAndReleasePostDisplayOwnership;
    init.DxgkDdiSetPointerPosition = AgxwSetPointerPosition;
    init.DxgkDdiSetPointerShape = AgxwSetPointerShape;
    init.DxgkDdiIsSupportedVidPn = AgxwIsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn = AgxwRecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality = AgxwEnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceAddress = AgxwSetVidPnSourceAddress;
    init.DxgkDdiSetVidPnSourceVisibility =
        AgxwSetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn = AgxwCommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath =
        AgxwUpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes = AgxwRecommendMonitorModes;
    init.DxgkDdiQueryVidPnHWCapability = AgxwQueryVidPnHWCapability;
    init.DxgkDdiSystemDisplayEnable = AgxwSystemDisplayEnable;
    init.DxgkDdiSystemDisplayWrite = AgxwSystemDisplayWrite;

    /* --- device and context --- */
    init.DxgkDdiCreateDevice = AgxwCreateDevice;
    init.DxgkDdiDestroyDevice = AgxwDestroyDevice;
    init.DxgkDdiCreateContext = AgxwCreateContext;
    init.DxgkDdiDestroyContext = AgxwDestroyContext;
    init.DxgkDdiCreateProcess = AgxwCreateProcess;
    init.DxgkDdiDestroyProcess = AgxwDestroyProcess;
    init.DxgkDdiGetRootPageTableSize = AgxwGetRootPageTableSize;
    init.DxgkDdiSetRootPageTable = AgxwSetRootPageTable;

    /* --- memory manager --- */
    init.DxgkDdiCreateAllocation = AgxwCreateAllocation;
    init.DxgkDdiDestroyAllocation = AgxwDestroyAllocation;
    /* Standard and cross-adapter resources retain exact linear geometry so
     * dxgkrnl can validate/open them before the Stage-4 AppleDisplay bridge
     * consumes the same allocation. */
    init.DxgkDdiDescribeAllocation = AgxwDescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData =
        AgxwGetStandardAllocationDriverData;
    init.DxgkDdiBuildPagingBuffer = AgxwBuildPagingBuffer;
    init.DxgkDdiOpenAllocation = AgxwOpenAllocation;
    init.DxgkDdiCloseAllocation = AgxwCloseAllocation;

    /* --- execution --- */
    init.DxgkDdiPatch = AgxwPatch;
    init.DxgkDdiSubmitCommand = AgxwSubmitCommand;
    init.DxgkDdiSubmitCommandVirtual = AgxwSubmitCommandVirtual;
    init.DxgkDdiPreemptCommand = AgxwPreemptCommand;
    init.DxgkDdiRender = AgxwRender;
    init.DxgkDdiPresent = AgxwPresent;
    init.DxgkDdiQueryCurrentFence = AgxwQueryCurrentFence;

    /* --- scheduling, nodes, TDR --- */
    init.DxgkDdiGetNodeMetadata = AgxwGetNodeMetadata;
    init.DxgkDdiQueryEngineStatus = AgxwQueryEngineStatus;
    init.DxgkDdiQueryDependentEngineGroup =
        AgxwQueryDependentEngineGroup;
    init.DxgkDdiResetEngine = AgxwResetEngine;
    init.DxgkDdiResetFromTimeout = AgxwResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = AgxwRestartFromTimeout;
    init.DxgkDdiCalibrateGpuClock = AgxwCalibrateGpuClock;
    init.DxgkDdiFormatHistoryBuffer = AgxwFormatHistoryBuffer;
    init.DxgkDdiSetStablePowerState = AgxwSetStablePowerState;

    /*
     * Deliberately left NULL by the RtlZeroMemory above:
     *
     *  - Direct DART scanout is a later optimization of the registered
     *    SetVidPnSourceAddress path. Its current implementation copies the
     *    resident linear primary into the inherited framebuffer, then reports
     *    CRTC_VSYNC with the exact PrimaryAddress. That is slower but keeps
     *    the WDDM flip/retirement contract truthful for first deployment.
     *  - SetPalette -- the only advertised source mode is 32-bpp.
     *  - The overlay and multi-plane-overlay family -- display-side.
     *  - CreateHwContext / CreateHwQueue / SubmitCommandToHwQueue (WDDM 2.2
     *    hardware queues). See CONTRACT.md SS7.2.5: attractive for AGX, whose
     *    submission really is a ring plus a doorbell, but the current
     *    submission path is a kernel transaction with rollback semantics that
     *    cannot be driven from userspace. Stage 5.
     *  - The WDDM 3.x native-fence, doorbell, live-migration and dirty-tracking
     *    families. We report WDDM 2.0.
     */

    return DxgkInitialize(DriverObject, RegistryPath, &init);
}
