/* SPDX-License-Identifier: MIT */
/*
 * AppleDisplay WDDM 1.2 display-only miniport (KMDOD).
 *
 * STATUS: hardware reached a 0.3.7 problem-43 StartDevice failure. The exact
 * v3 postmortem remains pending; separate-adapter POST ownership is the
 * leading source-audit hypothesis. The 0.3.9 retained-DART fallback and
 * durable telemetry compile and are host-tested; hardware proof is pending.
 *
 * Behavioral contract, in one paragraph: at StartDevice we acquire the POST
 * display or uniquely rediscover the linear BGRA32 framebuffer from the
 * paired retained DCP/DISP DART roots, fail closed if its geometry is not
 * internally consistent (asi_disp_fb_validate), map it write-combined,
 * and synthesize the same APP1414 EDID the firmware publishes
 * (host-tested byte-identical, AppleDisplayEdidCore).  We then expose one
 * always-connected internal-panel child, one VidPN source and target with exactly
 * one mode (the inherited geometry), copy dirty rectangles
 * into the scanout on PresentDisplayOnly, and hand the framebuffer back in
 * StopDeviceAndReleasePostDisplayOwnership. A resource-backed instance can
 * additionally opt into the polling DCP b1 path with the device software-key
 * DWORD Parameters\\EnableDcpTakeover=1. That hardware-validation path wakes
 * RTKit, selects a firmware-reported mode, re-publishes the inherited surface,
 * and handles power transitions; the packaged default remains POST-only.
 */

#include "AppleDisplay.h"
#include "AppleDisplayCursorCore.h"
#include "AppleDisplayTransactionCore.h"
#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)
#include "AppleDisplayLibrary.h"
#endif

/* ---- forward declarations (DXGK DDI set for a KMDOD) ---- */

static DXGKDDI_ADD_DEVICE AppleDisplayAddDevice;
static DXGKDDI_START_DEVICE AppleDisplayStartDevice;
static DXGKDDI_STOP_DEVICE AppleDisplayStopDevice;
static DXGKDDI_REMOVE_DEVICE AppleDisplayRemoveDevice;
static DXGKDDI_DISPATCH_IO_REQUEST AppleDisplayDispatchIoRequest;
static DXGKDDI_INTERRUPT_ROUTINE AppleDisplayInterruptRoutine;
static DXGKDDI_DPC_ROUTINE AppleDisplayDpcRoutine;
static DXGKDDI_QUERY_CHILD_RELATIONS AppleDisplayQueryChildRelations;
static DXGKDDI_QUERY_CHILD_STATUS AppleDisplayQueryChildStatus;
static DXGKDDI_QUERY_DEVICE_DESCRIPTOR AppleDisplayQueryDeviceDescriptor;
static DXGKDDI_SET_POWER_STATE AppleDisplaySetPowerState;
static DXGKDDI_NOTIFY_ACPI_EVENT AppleDisplayNotifyAcpiEvent;
static DXGKDDI_RESET_DEVICE AppleDisplayResetDevice;
static DXGKDDI_UNLOAD AppleDisplayUnload;
static DXGKDDI_QUERY_INTERFACE AppleDisplayQueryInterface;
static DXGKDDI_CONTROL_ETW_LOGGING AppleDisplayControlEtwLogging;
static DXGKDDI_QUERYADAPTERINFO AppleDisplayQueryAdapterInfo;
static DXGKDDI_SETPOINTERPOSITION AppleDisplaySetPointerPosition;
static DXGKDDI_SETPOINTERSHAPE AppleDisplaySetPointerShape;
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
static NTSTATUS AppleDisplayAllocateCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
#endif
static NTSTATUS AppleDisplayReleaseCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static NTSTATUS AppleDisplayReplayCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayCursorFirmwareStateLostLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN ProvenQuiesced);
static DXGKDDI_ESCAPE AppleDisplayEscape;
static DXGKDDI_COLLECTDBGINFO AppleDisplayCollectDbgInfo;
static DXGKDDI_ISSUPPORTEDVIDPN AppleDisplayIsSupportedVidPn;
static DXGKDDI_RECOMMENDFUNCTIONALVIDPN AppleDisplayRecommendFunctionalVidPn;
static DXGKDDI_ENUMVIDPNCOFUNCMODALITY AppleDisplayEnumVidPnCofuncModality;
static DXGKDDI_SETVIDPNSOURCEVISIBILITY AppleDisplaySetVidPnSourceVisibility;
static DXGKDDI_COMMITVIDPN AppleDisplayCommitVidPn;
static DXGKDDI_UPDATEACTIVEVIDPNPRESENTPATH AppleDisplayUpdateActiveVidPnPresentPath;
static DXGKDDI_RECOMMENDMONITORMODES AppleDisplayRecommendMonitorModes;
static DXGKDDI_QUERYVIDPNHWCAPABILITY AppleDisplayQueryVidPnHWCapability;
static DXGKDDI_PRESENTDISPLAYONLY AppleDisplayPresentDisplayOnly;
static DXGKDDI_STOP_DEVICE_AND_RELEASE_POST_DISPLAY_OWNERSHIP
    AppleDisplayStopDeviceAndReleasePostDisplayOwnership;
static DXGKDDI_SYSTEM_DISPLAY_ENABLE AppleDisplaySystemDisplayEnable;
static DXGKDDI_SYSTEM_DISPLAY_WRITE AppleDisplaySystemDisplayWrite;

static VOID AppleDisplayChildConnectTimerDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2);
static NTSTATUS AppleDisplayRingWorkerInitialize(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayQueueRingWorker(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ ULONG WakeSource);
static VOID AppleDisplayRingWorker(_In_ PVOID Context);
static VOID AppleDisplayQueueRingWorkerLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayPumpCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayCursorWorker(_In_ PVOID Context);
static VOID AppleDisplayScheduleCursor(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ uint64_t Now100ns);
static NTSTATUS AppleDisplayCursorWorkerInitialize(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayCursorWorkerTeardown(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayCancelDcpepWatchdog(VOID);
static VOID AppleDisplayRingWorkerTeardown(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayArmIsrRingInternal(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN Arm);
static NTSTATUS AppleDisplayStopAsyncConsumers(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static BOOLEAN AppleDisplayReleaseAsyncOwner(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static NTSTATUS AppleDisplayBeginScanoutQuiesce(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static BOOLEAN AppleDisplayInterfaceTryReference(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayInterfaceOpenAdmission(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static LONG AppleDisplayInterfaceCloseAdmission(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static LONG AppleDisplayInterfaceReferenceCount(
    _In_ PAPPLE_DISPLAY_DEVICE Device);

/* {B5E8A7C4-3D41-4A08-9C56-7E014414D15F}.  Keep byte-identical to the
 * public declaration in AppleDisplayGpuInterface.h. */
static const GUID GUID_APPLE_DISPLAY_GPU_INTERFACE =
    APPLE_DISPLAY_GPU_INTERFACE_V1_GUID_INITIALIZER;

/* {72F0F898-E20D-495D-8A4F-6A5C9F5B1651}. Version 2 is intentionally a
 * distinct interface identity; the v1 structure is never extended in place. */
static const GUID GUID_APPLE_DISPLAY_GPU_INTERFACE_V2 =
    APPLE_DISPLAY_GPU_INTERFACE_V2_GUID_INITIALIZER;
static const GUID GUID_APPLE_DISPLAY_GPU_INTERFACE_V3 =
    APPLE_DISPLAY_GPU_INTERFACE_V3_GUID_INITIALIZER;

/* Motion reuses the active image. Shape changes rotate across three mapped
 * images and wait rather than overwrite one still named by DCP. */
#define APPLE_DISPLAY_CURSOR_BUFFER_COUNT 3u
#define APPLE_DISPLAY_CURSOR_SHADOW_COUNT 2u
#define APPLE_DISPLAY_CURSOR_NO_INDEX ((ULONG)~0u)
#define APPLE_DISPLAY_CURSOR_PAGES_PER_BUFFER                         \
    (ASI_DISP_CURSOR_BUFFER_SIZE / NTASI_DART_PAGE_SIZE)
_Static_assert(ASI_DISP_CURSOR_BUFFER_SIZE % NTASI_DART_PAGE_SIZE == 0u,
               "cursor surface must cover whole DART pages");
_Static_assert(APPLE_DISPLAY_CURSOR_BUFFER_COUNT <= 64u,
               "cursor ownership bitmap cannot represent every buffer");
typedef struct _APPLE_DISPLAY_CURSOR_BUFFER {
    VOID *CpuAddress;
    uint64_t PhysicalAddress;
    uint64_t ShapeGeneration;
    struct asi_disp_scanout_mapping Mapping;
} APPLE_DISPLAY_CURSOR_BUFFER;

typedef struct _APPLE_DISPLAY_CURSOR_SHADOW {
    VOID *CpuAddress;
    struct asi_disp_cursor_shape Shape;
} APPLE_DISPLAY_CURSOR_SHADOW;

typedef struct _APPLE_DISPLAY_CURSOR_CONTEXT {
    PAPPLE_DISPLAY_DEVICE Owner;
    VOID *RawAllocation;
    SIZE_T RawAllocationSize;
    VOID *ShadowAllocation;
    APPLE_DISPLAY_CURSOR_BUFFER Buffers[APPLE_DISPLAY_CURSOR_BUFFER_COUNT];
    APPLE_DISPLAY_CURSOR_SHADOW Shadows[APPLE_DISPLAY_CURSOR_SHADOW_COUNT];
    struct asi_disp_cursor_shape Shape;
    struct asi_disp_cursor_rects Rects;
    ULONG ActiveBuffer;
    ULONG DesiredShadow;
    ULONG WorkerShadow;
    INT X;
    INT Y;
    uint64_t DesiredGeneration;
    uint64_t PublishedGeneration;
    uint64_t SubmittedGeneration;
    uint64_t ObservedAcceptedGeneration;
    uint64_t RejectedGeneration;
    uint64_t ShapeGeneration;
    uint64_t PublishedShapeGeneration;
    uint64_t LastAttemptTime100ns;
    uint64_t LastPublishTime100ns;
    BOOLEAN Allocated;
    BOOLEAN CapabilityReady;
    BOOLEAN AdmissionOpen;
    BOOLEAN ImmediateWorkQueued;
    BOOLEAN TimerArmed;
    BOOLEAN ActiveBufferValid;
    BOOLEAN ShapeValid;
    struct asi_disp_cursor_visibility Visibility;
    BOOLEAN Uncertain;
} APPLE_DISPLAY_CURSOR_CONTEXT, *PAPPLE_DISPLAY_CURSOR_CONTEXT;

/* AppleDisplay's hardware contract is exactly one integrated DCP/panel and
 * one VidPN source. Keep the cursor state out of APPLE_DISPLAY_DEVICE because
 * that structure is embedded in AGXW_ADAPTER's crash-dump ABI. Each binary
 * (standalone KMDOD or embedded full miniport) has one independently owned
 * context; Owner prevents a second device from aliasing it. */
static APPLE_DISPLAY_CURSOR_CONTEXT AppleDisplayCursor;
static KSPIN_LOCK AppleDisplayCursorLock;
/* Shape DDIs are normally serialized by dxgkrnl, but keep staging correct even
 * if a caller violates that assumption. Position never waits on this lock. */
static EX_PUSH_LOCK AppleDisplayCursorShapeLock;
static EX_RUNDOWN_REF AppleDisplayCursorDdiRundown;
/* 0 = never initialized, 1 = open, 2 = rundown completed. */
static volatile LONG AppleDisplayCursorDdiRundownState;

#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
static NTSTATUS AppleDisplaySelectCursorBufferLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor,
    _In_ ULONG CurrentBuffer,
    _Out_ ULONG *BufferIndex);
#endif

static PAPPLE_DISPLAY_CURSOR_CONTEXT AppleDisplayCursorForDevice(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayCursor.Owner == Device ? &AppleDisplayCursor : NULL;
}

static uint64_t AppleDisplayCursorNextGenerationLocked(
    _Inout_ PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor)
{
    Cursor->DesiredGeneration++;
    if (Cursor->DesiredGeneration == 0u)
        Cursor->DesiredGeneration++;
    return Cursor->DesiredGeneration;
}

static BOOLEAN AppleDisplayCursorDdiAcquire(
    _In_ PAPPLE_DISPLAY_DEVICE Device,
    _Outptr_ PAPPLE_DISPLAY_CURSOR_CONTEXT *CursorOut)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;
    BOOLEAN Ready;

    if (Device == NULL || CursorOut == NULL ||
        InterlockedCompareExchange(
            &AppleDisplayCursorDdiRundownState, 0, 0) != 1 ||
        !ExAcquireRundownProtection(&AppleDisplayCursorDdiRundown)) {
        return FALSE;
    }
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    Ready = Cursor != NULL && Cursor->Allocated &&
            Cursor->CapabilityReady && Cursor->AdmissionOpen;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    if (!Ready) {
        ExReleaseRundownProtection(&AppleDisplayCursorDdiRundown);
        return FALSE;
    }
    *CursorOut = Cursor;
    return TRUE;
}

static VOID AppleDisplayCursorDdiRelease(VOID)
{
    ExReleaseRundownProtection(&AppleDisplayCursorDdiRundown);
}

static VOID AppleDisplayCursorCloseAdmissionLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL) {
        Cursor->AdmissionOpen = FALSE;
        Cursor->CapabilityReady = FALSE;
        Cursor->ImmediateWorkQueued = FALSE;
        Cursor->TimerArmed = FALSE;
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    if (InterlockedCompareExchange(
            &AppleDisplayCursorDdiRundownState, 2, 1) == 1) {
        ExWaitForRundownProtectionRelease(&AppleDisplayCursorDdiRundown);
    }
}

static VOID AppleDisplayCursorFirmwareStateLostLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN ProvenQuiesced)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL) {
        asi_disp_cursor_visibility_lose_firmware_state(&Cursor->Visibility);
        if (Cursor->ShapeValid)
            (VOID)AppleDisplayCursorNextGenerationLocked(Cursor);
        if (ProvenQuiesced)
            Cursor->Uncertain = FALSE;
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
}

/* Mark retained WDDM intent dirty for the paced PASSIVE worker. Lifecycle
 * paths never publish a cursor transaction recursively while holding their
 * primary display operation. */
static NTSTATUS AppleDisplayReplayCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL && Cursor->Allocated && Cursor->ShapeValid &&
        Cursor->AdmissionOpen) {
        (VOID)AppleDisplayCursorNextGenerationLocked(Cursor);
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
    return STATUS_SUCCESS;
}
/* dispmprt declares the standard GUID through DEFINE_GUID, which requires
 * uuid.lib or one translation unit with INITGUID.  The freestanding miniport
 * intentionally links neither, so keep a private byte-identical constant. */
static const GUID GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE = {
    0xFDE5BBA4u, 0xB3F9u, 0x46FBu,
    {0xBDu, 0xAAu, 0x07u, 0x28u, 0xCEu, 0x31u, 0x00u, 0xB4u}
};

/* GUID_DEVINTERFACE_BRIGHTNESS_2 / _3.  The brightness DDI is versioned by
 * INTERFACE GUID, not only by QUERY_INTERFACE.Version: Windows asks for _3,
 * then _2, then the v1 GUID above.  Matching only the v1 GUID means the modern
 * queries never reach the handler at all -- they fall through to the trailing
 * STATUS_NOT_SUPPORTED -- and the OS ends up with no brightness control even
 * though every v2/v3 entry point is implemented. */
static const GUID GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE_2 = {
    0x148A3C98u, 0x0ECDu, 0x465Au,
    {0xB6u, 0x34u, 0xB0u, 0x5Fu, 0x19u, 0x5Fu, 0x77u, 0x39u}
};

static const GUID GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE_3 = {
    0x197A4A6Eu, 0x0391u, 0x4322u,
    {0x96u, 0xEAu, 0xC2u, 0x76u, 0x0Fu, 0x88u, 0x1Du, 0x3Au}
};

#define APPLE_DISPLAY_CALLBACK_CLOSED ((LONG)0x80000000u)
#define APPLE_DISPLAY_CALLBACK_INFLIGHT_MASK ((LONG)0x7fffffffu)
#define APPLE_DISPLAY_INTERFACE_CLOSED ((LONG)0x80000000u)
#define APPLE_DISPLAY_INTERFACE_REFERENCE_MASK ((LONG)0x7fffffffu)

static VOID AppleDisplayRtkitSwapEvent(
    _In_opt_ PVOID Context,
    _In_ const struct asi_disp_swap_event *Event);
static VOID AppleDisplayDrainPresentCallbacks(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static VOID AppleDisplayProbeSwapCompletion(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device);
static NTSTATUS AppleDisplayGetPossibleBrightness(
    _In_ PVOID Context, _In_ ULONG BufferSize, _Out_ PUCHAR LevelCount,
    _Out_writes_bytes_to_(BufferSize, *LevelCount) PUCHAR BrightnessLevels);
static NTSTATUS AppleDisplaySetBrightness(
    _In_ PVOID Context, _In_ UCHAR Brightness);
static NTSTATUS AppleDisplayGetBrightness(
    _In_ PVOID Context, _Out_ PUCHAR Brightness);

/* DXGK_BRIGHTNESS_INTERFACE_2 / _3.  Windows drives the brightness slider
 * through these; a miniport that answers only version 1 is queried once,
 * refused, and left with no OS brightness control. */
static NTSTATUS AppleDisplayGetBrightnessCaps(
    _In_ PVOID Context, _Out_ DXGK_BRIGHTNESS_CAPS *BrightnessCaps);
static NTSTATUS AppleDisplaySetBrightnessState(
    _In_ PVOID Context, _In_ DXGK_BRIGHTNESS_STATE *BrightnessState);
static NTSTATUS AppleDisplaySetBacklightOptimization(
    _In_ PVOID Context, _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level);
static NTSTATUS AppleDisplayGetBacklightReduction(
    _In_ PVOID Context, _Out_ DXGK_BACKLIGHT_INFO *BacklightInfo);
static NTSTATUS AppleDisplaySetBrightness3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _In_ PDXGK_BRIGHTNESS_SET_IN pIn);
static NTSTATUS AppleDisplayGetBrightness3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_OUT pOut);
static NTSTATUS AppleDisplayGetBrightnessCaps3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ DXGK_BRIGHTNESS_CAPS *pBrightnessCaps);
static NTSTATUS AppleDisplayGetNitRanges(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_NIT_RANGES_OUT pOut);
static NTSTATUS AppleDisplaySetBacklightOptimization3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level);

#define APPLE_DISPLAY_CHILD_CONNECT_OFFLINE 0
#define APPLE_DISPLAY_CHILD_CONNECT_WAIT_INITIAL_QUERY 1
#define APPLE_DISPLAY_CHILD_CONNECT_TIMER_ARMED 2
#define APPLE_DISPLAY_CHILD_CONNECT_ANNOUNCING 3
#define APPLE_DISPLAY_CHILD_CONNECT_CONNECTED 4
#define APPLE_DISPLAY_CHILD_CONNECT_FAILED 5
#define APPLE_DISPLAY_CHILD_CONNECT_DELAY_100NS (1000ll * 10000ll)

/* ---- helpers ---- */

static PAPPLE_DISPLAY_DEVICE AppleDisplayFromContext(VOID *MiniportDeviceContext)
{
    return (PAPPLE_DISPLAY_DEVICE)MiniportDeviceContext;
}

static BOOLEAN AppleDisplayPresentCallbackAcquire(
    PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Gate;

    for (;;) {
        Gate = InterlockedCompareExchange(&Device->PresentCallbackGate, 0, 0);
        if ((Gate & APPLE_DISPLAY_CALLBACK_CLOSED) != 0 ||
            (Gate & APPLE_DISPLAY_CALLBACK_INFLIGHT_MASK) ==
                APPLE_DISPLAY_CALLBACK_INFLIGHT_MASK) {
            return FALSE;
        }
        if (InterlockedCompareExchange(&Device->PresentCallbackGate,
                                       Gate + 1, Gate) == Gate) {
            return TRUE;
        }
    }
}

static VOID AppleDisplayPresentCallbackRelease(
    PAPPLE_DISPLAY_DEVICE Device)
{
    (VOID)InterlockedDecrement(&Device->PresentCallbackGate);
}

static VOID AppleDisplayClosePresentCallback(
    PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Gate;
    LARGE_INTEGER Delay;

    for (;;) {
        Gate = InterlockedCompareExchange(&Device->PresentCallbackGate, 0, 0);
        if ((Gate & APPLE_DISPLAY_CALLBACK_CLOSED) != 0)
            break;
        if (InterlockedCompareExchange(
                &Device->PresentCallbackGate,
                Gate | APPLE_DISPLAY_CALLBACK_CLOSED, Gate) == Gate) {
            break;
        }
    }
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&Device->PresentCallback, NULL);
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&Device->PresentCallbackContext, NULL);
    Delay.QuadPart = -10000; /* one millisecond; unregister is PASSIVE-only */
    while ((InterlockedCompareExchange(&Device->PresentCallbackGate, 0, 0) &
            APPLE_DISPLAY_CALLBACK_INFLIGHT_MASK) != 0) {
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
}

static VOID AppleDisplayRtkitSwapEvent(
    _In_opt_ PVOID Context,
    _In_ const struct asi_disp_swap_event *Event)
{
    PAPPLE_DISPLAY_DEVICE Device = Context;
    struct apple_display_present_completion Completion;
    KIRQL OldIrql;

    if (Device == NULL || Event == NULL) {
        return;
    }
    if (InterlockedCompareExchangePointer(
            (PVOID volatile *)&Device->PresentCallback, NULL, NULL) == NULL) {
        AppleDisplayDirectV3RecordPresentEventDrop(
            APPLE_DISPLAY_PRESENT_EVENT_DROP_NO_CALLBACK);
        return;
    }
    RtlZeroMemory(&Completion, sizeof(Completion));
    /* The RTKit layer resolves DCP's internal id before this callback and
     * suppresses every non-V3 transaction. */
    Completion.swap_id = Event->swap_id;
    Completion.status = Event->outcome == ASI_DISP_SWAP_OUTCOME_COMPLETED
                            ? APPLE_DISPLAY_PRESENT_COMPLETED
                            : APPLE_DISPLAY_PRESENT_ABANDONED;
    Completion.reason = Event->reason;
    /* SwapCore's estimate is on the interrupt-time nanosecond timebase, not
     * QPC.  Zero is the ABI's honest "unavailable" value until the display
     * side publishes a characterized conversion. */
    Completion.flip_timestamp_qpc = 0;
    Completion.completion_generation = Event->completion_generation;

    KeAcquireSpinLock(&Device->PresentEventLock, &OldIrql);
    if (Device->PresentEventCount < ASI_DISP_SWAP_MAX_TRACKED) {
        Device->PresentEvents[Device->PresentEventTail] = Completion;
        Device->PresentEventTail =
            (Device->PresentEventTail + 1u) % ASI_DISP_SWAP_MAX_TRACKED;
        Device->PresentEventCount++;
        KeReleaseSpinLock(&Device->PresentEventLock, OldIrql);
        AppleDisplayDirectV3RecordPresentEventEnqueue();
        return;
    }
    KeReleaseSpinLock(&Device->PresentEventLock, OldIrql);
    AppleDisplayDirectV3RecordPresentEventDrop(
        APPLE_DISPLAY_PRESENT_EVENT_DROP_QUEUE_FULL);
}

static VOID AppleDisplayDrainPresentCallbacks(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    struct apple_display_present_completion Completion;
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback;
    PVOID CallbackContext;
    KIRQL OldIrql;
    BOOLEAN HaveEvent;

    if (Device == NULL)
        return;
    do {
        HaveEvent = FALSE;
        KeAcquireSpinLock(&Device->PresentEventLock, &OldIrql);
        if (Device->PresentEventCount != 0) {
            Completion = Device->PresentEvents[Device->PresentEventHead];
            Device->PresentEventHead =
                (Device->PresentEventHead + 1u) % ASI_DISP_SWAP_MAX_TRACKED;
            Device->PresentEventCount--;
            HaveEvent = TRUE;
        }
        KeReleaseSpinLock(&Device->PresentEventLock, OldIrql);
        if (!HaveEvent)
            break;
        if (!AppleDisplayPresentCallbackAcquire(Device))
            continue;
        Callback = (APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK)
            InterlockedCompareExchangePointer(
                (PVOID volatile *)&Device->PresentCallback, NULL, NULL);
        CallbackContext = InterlockedCompareExchangePointer(
            (PVOID volatile *)&Device->PresentCallbackContext, NULL, NULL);
        if (Callback != NULL)
            Callback(CallbackContext, &Completion);
        AppleDisplayPresentCallbackRelease(Device);
    } while (TRUE);
}

/*
 * Map the inherited framebuffer.  The POST path reports the physical
 * address m1n1 wrote into boot-args video.base (iBoot's /vram carveout);
 * the DXGK_DISPLAY_INFORMATION Pitch/Width/Height come from the Mu GOP.
 * Fail closed on any inconsistency -- a wrong mapping here would scribble
 * on live scanout or on foreign memory.
 */
static NTSTATUS AppleDisplayMapFrameBuffer(PAPPLE_DISPLAY_DEVICE Device)
{
    const DXGK_DISPLAY_INFORMATION *Info = &Device->PostDisplayInfo;
    uint64_t Length64;
    SIZE_T Length;

    if (asi_disp_fb_validate(Info->Width, Info->Height, Info->Pitch, 0) !=
        ASI_DISP_OK) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (!asi_disp_fb_is_j414s_native(Info->Width, Info->Height,
                                       Info->Pitch)) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (Info->PhysicAddress.QuadPart <= 0) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    /* BGRA32 only in rung (a).  m1n1 always converts the panel to a BGRA
     * surface before handoff (m1n1 src/display.c:663-670), so any other
     * format here means the preboot contract was broken -- fail closed
     * rather than guess. */
    if (Info->ColorFormat != D3DDDIFMT_A8R8G8B8 &&
        Info->ColorFormat != D3DDDIFMT_X8R8G8B8) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }

    Length64 = (uint64_t)Info->Pitch * Info->Height;
    if (Length64 > (uint64_t)MAXULONG_PTR ||
        (uint64_t)Info->PhysicAddress.QuadPart > UINT64_MAX - Length64) {
        return STATUS_INTEGER_OVERFLOW;
    }
    Length = (SIZE_T)Length64;
    Device->FrameBufferVa = MmMapIoSpaceEx(Info->PhysicAddress, Length,
                                           PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (Device->FrameBufferVa == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Device->FrameBufferLength = Length;
    Device->FrameBuffer.base = (uint8_t *)Device->FrameBufferVa;
    Device->FrameBuffer.width = Info->Width;
    Device->FrameBuffer.height = Info->Height;
    Device->FrameBuffer.stride = Info->Pitch;
    return STATUS_SUCCESS;
}

static VOID AppleDisplayUnmapFrameBuffer(PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device->FrameBufferVa != NULL) {
        MmUnmapIoSpace(Device->FrameBufferVa, Device->FrameBufferLength);
        Device->FrameBufferVa = NULL;
        Device->FrameBufferLength = 0;
        Device->FrameBuffer.base = NULL;
    }
}

/* WDDM 1.2 PnP start/stop requires the active scanout to contain black
 * pixels while source visibility is false and before POST ownership is
 * released.  This driver has no hardware blanking plane in the inherited
 * path, so clearing the complete linear framebuffer is the only truthful
 * implementation.  Callers must hold DcpRuntimeLock once Started is true. */
static NTSTATUS AppleDisplayBlackInheritedFrameBuffer(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    struct asi_disp_prect All;

    if (Device == NULL || Device->FrameBuffer.base == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    All.left = 0;
    All.top = 0;
    All.right = (int32_t)Device->FrameBuffer.width;
    All.bottom = (int32_t)Device->FrameBuffer.height;
    if (asi_disp_present_fill(
            &Device->FrameBuffer, &All, 0xFF000000u) != ASI_DISP_OK) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static BOOLEAN AppleDisplayParameterEnabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name)
{
    UCHAR Buffer[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) +
                 sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Value =
        (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    ULONG ResultLength = 0;
    ULONG Enabled = 0;
    NTSTATUS Status;

    /*
     * Release gates live in the Parameters SUBKEY of the driver software key,
     * matching the INF's `HKR, Parameters, ...` declarations.
     *
     * This previously queried the value at the ROOT of the software key,
     * which no INF or document ever writes. The default therefore came out
     * right for the wrong reason -- the value was simply never found, so the
     * takeover stayed off -- while the documented way to TURN IT ON could
     * never have worked. That is the expensive kind of wrong: setting the
     * documented key, booting, and seeing no DCP activity looks exactly like
     * "the DCP path is broken" rather than "the knob was never read".
     */
    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        Name == NULL) {
        return FALSE;
    }
    RtlInitUnicodeString(&ValueName, Name);
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &Key);
    if (!NT_SUCCESS(Status)) {
        return FALSE;
    }
    {
        UNICODE_STRING SubKeyName;
        OBJECT_ATTRIBUTES Attributes;
        HANDLE ParametersKey = NULL;

        RtlInitUnicodeString(&SubKeyName, L"Parameters");
        InitializeObjectAttributes(&Attributes, &SubKeyName,
                                   OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                                   Key, NULL);
        Status = ZwOpenKey(&ParametersKey, KEY_QUERY_VALUE, &Attributes);
        ZwClose(Key);
        if (!NT_SUCCESS(Status)) {
            return FALSE;
        }
        Status = ZwQueryValueKey(ParametersKey, &ValueName,
                                 KeyValuePartialInformation, Buffer,
                                 sizeof(Buffer), &ResultLength);
        ZwClose(ParametersKey);
    }
    if (!NT_SUCCESS(Status) || Value->Type != REG_DWORD ||
        Value->DataLength != sizeof(Enabled) ||
        ResultLength > sizeof(Buffer)) {
        return FALSE;
    }
    RtlCopyMemory(&Enabled, Value->Data, sizeof(Enabled));
    return Enabled == 1u;
}

static BOOLEAN AppleDisplayDcpTakeoverEnabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayParameterEnabled(Device, L"EnableDcpTakeover");
}

/* Independent fail-closed release gate.  DCP takeover can therefore be
 * validated at 60/120 Hz without Monitor.sys learning that brightness exists
 * or issuing any A408 brightness-only transactions. */
/* TRUE only when the value exists AND is zero.  A missing value, an
 * unreadable key or a wrong type all mean "not disabled". */
static BOOLEAN AppleDisplayParameterDisabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name)
{
    UCHAR Buffer[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) +
                 sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Value =
        (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    UNICODE_STRING ValueName;
    UNICODE_STRING SubKeyName;
    OBJECT_ATTRIBUTES Attributes;
    HANDLE Key = NULL;
    HANDLE ParametersKey = NULL;
    ULONG ResultLength = 0;
    BOOLEAN Disabled = FALSE;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        Name == NULL) {
        return FALSE;
    }
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_READ, &Key);
    if (!NT_SUCCESS(Status))
        return FALSE;
    RtlInitUnicodeString(&SubKeyName, L"Parameters");
    InitializeObjectAttributes(&Attributes, &SubKeyName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               Key, NULL);
    Status = ZwOpenKey(&ParametersKey, KEY_QUERY_VALUE, &Attributes);
    if (NT_SUCCESS(Status)) {
        RtlInitUnicodeString(&ValueName, Name);
        Status = ZwQueryValueKey(ParametersKey, &ValueName,
                                 KeyValuePartialInformation, Value,
                                 sizeof(Buffer), &ResultLength);
        if (NT_SUCCESS(Status) && Value->Type == REG_DWORD &&
            Value->DataLength == sizeof(ULONG)) {
            ULONG Raw = 0;

            RtlCopyMemory(&Raw, Value->Data, sizeof(Raw));
            Disabled = (Raw == 0u);
        }
        ZwClose(ParametersKey);
    }
    ZwClose(Key);
    return Disabled;
}

static BOOLEAN AppleDisplayFixed120Enabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    /* 120 Hz is the production IOMFB rate.  An explicit zero keeps the 60 Hz
     * fallback available for a hardware bisect.  Missing or malformed values
     * must not turn an upgraded package back into 60 Hz merely because SetupAPI
     * retained an older device software key. */
    return !AppleDisplayParameterDisabled(Device, L"EnableFixed120Hz");
}

static BOOLEAN AppleDisplayBrightnessV1Enabled(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    /* Brightness is ON unless the value is explicitly zero.
     *
     * It used to be fail-closed behind `EnableBrightnessV1`, which cannot be
     * relied on: SetupAPI does NOT re-apply an INF AddReg to a device software
     * key that already exists, so shipping the value in the INF left the key
     * missing on every upgraded machine (measured on 0.1.397: the older
     * EnableDcpTakeover=1 was present in Parameters while the newly added
     * EnableBrightnessV1 simply was not). The gate then failed closed and every
     * SetBrightness returned STATUS_DEVICE_NOT_READY, while Windows cheerfully
     * echoed new percentages back through WMI -- brightness looked implemented
     * and did nothing.
     *
     * The milestone this gate protected has been reached, so the default is now
     * enabled; setting the value to 0 still disables it for a bisect. */
    return !AppleDisplayParameterDisabled(Device, L"EnableBrightnessV1");
}

/*
 * DCP client-mode selector: 0 = IBOOT (default, the proven endpoint-0x23
 * path), 1 = IOMFB (the full first_client_open bring-up so dcpep D589 can be
 * delivered).  Read fresh from the device driver key at StartDevice, never
 * cached across boots, so the two modes are selectable per boot without
 * reinstalling the driver.
 *
 * This reads the ROOT of the driver software key via PLUGPLAY_REGKEY_DRIVER,
 * exactly where the INF's `HKR,, AppleDisplayDcpClientMode` AddReg writes it
 * and exactly the idiom AgxwReadStartMode uses (km/AppleAgxWddmProbe.c:25),
 * NOT the Parameters subkey the release gates above use.  Any read failure,
 * wrong type, wrong length, or any value other than 1 resolves to IBOOT: a
 * driver that cannot read its own configuration must not guess into a bring-up
 * that could brick the only working display.
 */
static enum apple_display_dcp_client_mode AppleDisplayDcpClientMode(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    UCHAR Buffer[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) +
                 sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION Value =
        (PKEY_VALUE_PARTIAL_INFORMATION)Buffer;
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    ULONG ResultLength = 0;
    ULONG Raw = 0;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL) {
        return APPLE_DISPLAY_DCP_CLIENT_IBOOT;
    }
    Status = IoOpenDeviceRegistryKey(Device->PhysicalDeviceObject,
                                     PLUGPLAY_REGKEY_DRIVER, KEY_READ, &Key);
    if (!NT_SUCCESS(Status)) {
        return APPLE_DISPLAY_DCP_CLIENT_IBOOT;
    }
    RtlInitUnicodeString(&ValueName, L"AppleDisplayDcpClientMode");
    RtlZeroMemory(Buffer, sizeof(Buffer));
    Status = ZwQueryValueKey(Key, &ValueName, KeyValuePartialInformation,
                             Buffer, sizeof(Buffer), &ResultLength);
    ZwClose(Key);
    if (!NT_SUCCESS(Status) || Value->Type != REG_DWORD ||
        Value->DataLength != sizeof(Raw) || ResultLength > sizeof(Buffer)) {
        /* A REG_SZ "1" is not a mode selection; reading it as a DWORD would
         * be reading whatever followed it. */
        return APPLE_DISPLAY_DCP_CLIENT_IBOOT;
    }
    RtlCopyMemory(&Raw, Value->Data, sizeof(Raw));
    return Raw == 1u ? APPLE_DISPLAY_DCP_CLIENT_IOMFB
                     : APPLE_DISPLAY_DCP_CLIENT_IBOOT;
}

static VOID AppleDisplayPublishStartTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ enum apple_display_start_stage Stage, _In_ NTSTATUS TerminalStatus,
    _In_ BOOLEAN Flush)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL) {
        return;
    }
    Device->StartTelemetry.stage = (uint32_t)Stage;
    Device->StartTelemetry.terminal_status = (int32_t)TerminalStatus;
    Device->StartTelemetry.flags &=
        APPLE_DISPLAY_START_FLAG_START_WROTE_PIXELS;
    if (Device->PostDisplayOwned) {
        Device->StartTelemetry.flags |=
            APPLE_DISPLAY_START_FLAG_POST_OWNED;
    }
    if (Device->InheritedFallbackActive) {
        Device->StartTelemetry.flags |=
            APPLE_DISPLAY_START_FLAG_FALLBACK_ACTIVE;
    }
    Device->StartTelemetry.physical_address =
        (uint64_t)Device->PostDisplayInfo.PhysicAddress.QuadPart;
    Device->StartTelemetry.width = Device->PostDisplayInfo.Width;
    Device->StartTelemetry.height = Device->PostDisplayInfo.Height;
    Device->StartTelemetry.pitch = Device->PostDisplayInfo.Pitch;
    Device->StartTelemetry.color_format =
        (uint32_t)Device->PostDisplayInfo.ColorFormat;
    Device->StartTelemetry.target_id = Device->PostDisplayInfo.TargetId;
    Device->StartTelemetry.acpi_id = Device->PostDisplayInfo.AcpiId;
    /* v2: DCP takeover evidence, refreshed on every publish. */
    Device->StartTelemetry.dcp_boot_stage =
        Device->DcpPlatform.Rtkit.BootStage;
    Device->StartTelemetry.dcp_takeover_active =
        Device->DcpTakeoverActive ? 1u : 0u;
    Device->StartTelemetry.dcp_rtkit_crashed =
        AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit)
            ? 1u : 0u;
    Device->StartTelemetry.dcp_panel_powered =
        Device->DcpPlatform.Rtkit.PanelPowered ? 1u : 0u;
    Device->StartTelemetry.dcp_timing_count =
        Device->DcpPlatform.Rtkit.TimingCount;
    Device->StartTelemetry.dcpep_callbacks_seen =
        Device->DcpPlatform.Rtkit.Dcpep.callbacks_seen;
    Device->StartTelemetry.dcpep_callbacks_declined =
        Device->DcpPlatform.Rtkit.Dcpep.callbacks_declined;
    RtlCopyMemory(&Device->StartTelemetry.dcpep_last_declined_tag,
                  Device->DcpPlatform.Rtkit.Dcpep.last_declined_tag,
                  sizeof(Device->StartTelemetry.dcpep_last_declined_tag));
    Device->StartTelemetry.swaps_submitted =
        Device->DcpPlatform.Rtkit.Swap.submitted_count;
    Device->StartTelemetry.swaps_completed =
        Device->DcpPlatform.Rtkit.Swap.completed_count;
    Device->StartTelemetry.swap_complete_input_size =
        Device->DcpPlatform.Rtkit.SwapCompleteInputSize;
    Device->StartTelemetry.swap_complete_layout =
        Device->DcpPlatform.Rtkit.SwapCompleteLayout;
    Device->StartTelemetry.dcpep_ready =
        Device->DcpPlatform.Rtkit.DcpepReady ? 1u : 0u;
    /* v6: IOMFB client-mode evidence, refreshed on every publish. */
    Device->StartTelemetry.dcp_client_mode =
        (uint32_t)Device->DcpPlatform.Rtkit.DcpClientMode;
    Device->StartTelemetry.iomfb_client_open =
        Device->DcpPlatform.Rtkit.IomfbClientOpen ? 1u : 0u;
    Device->StartTelemetry.iomfb_open_status =
        Device->DcpPlatform.Rtkit.Iomfb.open_attempted
            ? Device->DcpPlatform.Rtkit.Iomfb.open_status
            : APPLE_DISPLAY_IOMFB_OPEN_NOT_ATTEMPTED;
    Device->StartTelemetry.iomfb_open_step =
        Device->DcpPlatform.Rtkit.Iomfb.open_step;
    Device->StartTelemetry.iomfb_boot1_status =
        Device->DcpPlatform.Rtkit.Iomfb.boot1_seen
            ? Device->DcpPlatform.Rtkit.Iomfb.boot1_status
            : APPLE_DISPLAY_IOMFB_OPEN_NOT_ATTEMPTED;
    Device->StartTelemetry.iomfb_storm_handled =
        Device->DcpPlatform.Rtkit.Iomfb.callbacks_handled;
    Device->StartTelemetry.iomfb_storm_unknown =
        Device->DcpPlatform.Rtkit.Iomfb.callbacks_unknown;
    Device->StartTelemetry.iomfb_last_unknown_id =
        Device->DcpPlatform.Rtkit.Iomfb.last_unknown_id;
    if (Device->DcpPlatform.Present) {
        Device->StartTelemetry.dcpep_init_status =
            (int32_t)Device->DcpPlatform.Rtkit.DcpepInitStatus;
        if (Device->DcpPlatform.Rtkit.Dcpep.init_set_shmem_payload != 0) {
            Device->StartTelemetry.dcpep_core_status =
                Device->DcpPlatform.Rtkit.Dcpep.init_core_status;
            Device->StartTelemetry.dcpep_init_poll_count =
                Device->DcpPlatform.Rtkit.Dcpep.init_poll_count;
            Device->StartTelemetry.dcpep_init_elapsed_us =
                Device->DcpPlatform.Rtkit.Dcpep.init_elapsed_us;
            Device->StartTelemetry.dcpep_shmem_dva =
                Device->DcpPlatform.Rtkit.Dcpep.init_shmem_dva;
            Device->StartTelemetry.dcpep_set_shmem_payload =
                Device->DcpPlatform.Rtkit.Dcpep.init_set_shmem_payload;
            Device->StartTelemetry.dcpep_first_payload =
                Device->DcpPlatform.Rtkit.Dcpep.init_first_payload;
            Device->StartTelemetry.dcpep_last_payload =
                Device->DcpPlatform.Rtkit.Dcpep.init_last_payload;
            Device->StartTelemetry.dcpep_init_message_count =
                Device->DcpPlatform.Rtkit.Dcpep.init_message_count;
            Device->StartTelemetry.dcpep_init_ignored_count =
                Device->DcpPlatform.Rtkit.Dcpep.init_ignored_messages;
        }
    }

    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) {
        return;
    }
    RtlInitUnicodeString(&ValueName,
                         APPLE_DISPLAY_START_TELEMETRY_VALUE);
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_BINARY,
                           &Device->StartTelemetry,
                           (ULONG)sizeof(Device->StartTelemetry));
    if (Flush && NT_SUCCESS(Status)) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

/* ---- runtime (present/visibility) telemetry ---- */

static VOID AppleDisplayInitializeRuntimeTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    RtlZeroMemory(&Device->RuntimeTelemetry,
                  sizeof(Device->RuntimeTelemetry));
    Device->RuntimeTelemetry.signature =
        APPLE_DISPLAY_RUNTIME_TELEMETRY_SIGNATURE;
    Device->RuntimeTelemetry.version =
        APPLE_DISPLAY_RUNTIME_TELEMETRY_VERSION;
    Device->RuntimeTelemetry.size =
        (uint32_t)sizeof(Device->RuntimeTelemetry);
    Device->RuntimeTelemetry.last_brightness_status =
        (int32_t)STATUS_NOT_SUPPORTED;
}

/* Mirror the VidPN state the drop gate actually tests, so every snapshot
 * carries it.  Caller holds DcpRuntimeLock. */
static VOID AppleDisplayRuntimeTelemetrySyncLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    Device->RuntimeTelemetry.committed = Device->Committed ? 1u : 0u;
    Device->RuntimeTelemetry.committed_source_id =
        (uint32_t)Device->CommittedSourceId;
    Device->RuntimeTelemetry.source_visible =
        Device->SourceVisible ? 1u : 0u;
    Device->RuntimeTelemetry.desired_brightness_percent =
        Device->DesiredBrightnessPercent;
    Device->RuntimeTelemetry.desired_brightness_nits =
        Device->DesiredBrightnessNits;
    Device->RuntimeTelemetry.desired_brightness_dac =
        Device->DesiredBrightnessDac;
    Device->RuntimeTelemetry.applied_brightness_percent =
        Device->AppliedBrightnessPercent;
    Device->RuntimeTelemetry.applied_brightness_nits =
        Device->AppliedBrightnessNits;
    Device->RuntimeTelemetry.applied_brightness_dac =
        Device->AppliedBrightnessDac;
    Device->RuntimeTelemetry.brightness_update_pending =
        Device->BrightnessUpdatePending ? 1u : 0u;
}

/* Brightness rides every A408 surface transaction.  Keep the device and
 * transport copies dirty together; only the exact accepted/completed A408
 * path in RtkitPlatform is allowed to clear the transport copy. */
static VOID AppleDisplayBrightnessMarkPendingLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    Device->DcpPlatform.Rtkit.BrightnessDac =
        Device->DesiredBrightnessDac;
    Device->DcpPlatform.Rtkit.BrightnessUpdatePending = TRUE;
    Device->BrightnessUpdatePending = TRUE;
}

/* Caller holds DcpRuntimeLock after a successful surface transaction. */
static VOID AppleDisplayBrightnessRecordAcceptedLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (!Device->BrightnessUpdatePending ||
        Device->DcpPlatform.Rtkit.BrightnessUpdatePending) {
        return;
    }
    Device->AppliedBrightnessPercent = Device->DesiredBrightnessPercent;
    Device->AppliedBrightnessNits = Device->DesiredBrightnessNits;
    Device->AppliedBrightnessDac = Device->DesiredBrightnessDac;
    Device->BrightnessUpdatePending = FALSE;
    Device->RuntimeTelemetry.brightness_apply_count++;
}

/* Best-effort replay used by SetBrightness and D0.  A busy A408 leaves both
 * dirty bits set, and the next ordinary present carries the same desired DAC
 * and advances applied state only after that transaction is accepted. */
static NTSTATUS AppleDisplayBrightnessApplyDesiredLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    NTSTATUS Status;

    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->BrightnessInterfaceEnabled) {
        return STATUS_DEVICE_NOT_READY;
    }
    AppleDisplayBrightnessMarkPendingLocked(Device);
    Status = AppleDisplayRtkitPlatformApplyBrightness(
        &Device->DcpPlatform.Rtkit, Device->DesiredBrightnessDac);
    AppleDisplayQueueRingWorkerLocked(Device);
    if (NT_SUCCESS(Status))
        AppleDisplayBrightnessRecordAcceptedLocked(Device);
    return Status;
}

/* Take the publishable snapshot.  Caller holds DcpRuntimeLock; the registry
 * write itself must happen OUTSIDE the lock (a fast mutex raises to
 * APC_LEVEL and Zw registry calls require PASSIVE_LEVEL). */
static VOID AppleDisplayRuntimeTelemetrySnapshotLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _Out_ struct apple_display_runtime_telemetry_v1 *Snapshot)
{
    AppleDisplayRuntimeTelemetrySyncLocked(Device);
    Device->RuntimeTelemetry.publish_count++;
    *Snapshot = Device->RuntimeTelemetry;
}

static VOID AppleDisplayPublishRuntimeTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct apple_display_runtime_telemetry_v1 *Snapshot,
    _In_ BOOLEAN Flush)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) {
        InterlockedIncrement(
            (volatile LONG *)&Device->RuntimeTelemetry.publish_failures);
        return;
    }
    RtlInitUnicodeString(&ValueName,
                         APPLE_DISPLAY_RUNTIME_TELEMETRY_VALUE);
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_BINARY,
                           (PVOID)Snapshot, (ULONG)sizeof(*Snapshot));
    if (!NT_SUCCESS(Status)) {
        InterlockedIncrement(
            (volatile LONG *)&Device->RuntimeTelemetry.publish_failures);
    } else if (Flush) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

static NTSTATUS AppleDisplayWriteDiagBinary(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name,
    _In_reads_bytes_(Size) const VOID *Data, _In_ ULONG Size,
    _In_ BOOLEAN Flush)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        Data == NULL || Size == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    RtlInitUnicodeString(&ValueName, Name);
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_BINARY, (PVOID)Data, Size);
    if (Flush && NT_SUCCESS(Status)) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
    return Status;
}

/* This miniport supports one fixed internal-panel adapter.  Keep the
 * diagnostic-only once-per-start gates out of APPLE_DISPLAY_DEVICE: that
 * object is embedded inside AGXW_ADAPTER and its size is a crash-dump ABI. */
static volatile LONG AppleDisplaySourceModeCensusPublished = 0;
static volatile LONG AppleDisplayTargetModeCensusPublished = 0;

static VOID AppleDisplayInitializeModeSetCensusEpoch(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    struct apple_display_source_mode_census_v1 Source;
    struct apple_display_target_mode_census_v1 Target;

    RtlZeroMemory(&Source, sizeof(Source));
    Source.signature = APPLE_DISPLAY_SOURCE_MODE_CENSUS_SIGNATURE;
    Source.version = APPLE_DISPLAY_MODE_SET_CENSUS_VERSION;
    Source.size = (uint32_t)sizeof(Source);
    RtlZeroMemory(&Target, sizeof(Target));
    Target.signature = APPLE_DISPLAY_TARGET_MODE_CENSUS_SIGNATURE;
    Target.version = APPLE_DISPLAY_MODE_SET_CENSUS_VERSION;
    Target.size = (uint32_t)sizeof(Target);
    (VOID)InterlockedExchange(&AppleDisplaySourceModeCensusPublished, 0);
    (VOID)InterlockedExchange(&AppleDisplayTargetModeCensusPublished, 0);

    /* Replace any previous StartDevice epoch's evidence before DMM begins.
     * A later first rejected set overwrites and flushes these empty records. */
    (VOID)AppleDisplayWriteDiagBinary(
        Device, APPLE_DISPLAY_SOURCE_MODE_CENSUS_VALUE, &Source,
        (ULONG)sizeof(Source), FALSE);
    (VOID)AppleDisplayWriteDiagBinary(
        Device, APPLE_DISPLAY_TARGET_MODE_CENSUS_VALUE, &Target,
        (ULONG)sizeof(Target), FALSE);
}

/* Record one DMM/monitor-probe event and publish the snapshot.  Counter and
 * LastStatus point INTO Device->RuntimeTelemetry (stable addresses); they are
 * only dereferenced under the lock.  Unflushed: these matter while the
 * machine is up and reachable, and the flushed visibility/commit events
 * bound the loss window if it is not. */
static VOID AppleDisplayRuntimeRecordDmm(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _Inout_ uint32_t *Counter,
    _Out_opt_ int32_t *LastStatus, _In_ NTSTATUS Status)
{
    struct apple_display_runtime_telemetry_v1 Snapshot;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    (*Counter)++;
    if (LastStatus != NULL) {
        *LastStatus = (int32_t)Status;
    }
    Device->RuntimeTelemetry.sampled |= APPLE_DISPLAY_RUNTIME_SAMPLED_DMM;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, FALSE);
}

/* ---- cofunctionality diagnostics ----
 *
 * Raw, unmasked DMM evidence as individual REG_DWORD values under the
 * device's Device Parameters key.  These supplement the versioned ADRT ABI.
 * These exist because the 0.1.158 boot proved the DMM pivot loop is
 * invariant to every signal this driver publishes: the next round of
 * evidence must therefore come from what dxgkrnl HOLDS (the pinned modes
 * it desires, the monitor set monitor.sys actually built), not from what
 * we publish. */
static VOID AppleDisplayWriteDiagValue(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_z_ PCWSTR Name, _In_ ULONG Value,
    _In_ BOOLEAN Flush)
{
    UNICODE_STRING ValueName;
    HANDLE Key = NULL;
    NTSTATUS Status;

    if (Device == NULL || Device->PhysicalDeviceObject == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    Status = IoOpenDeviceRegistryKey(
        Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DEVICE,
        KEY_SET_VALUE, &Key);
    if (!NT_SUCCESS(Status)) {
        return;
    }
    RtlInitUnicodeString(&ValueName, Name);
    Status = ZwSetValueKey(Key, &ValueName, 0, REG_DWORD, &Value,
                           (ULONG)sizeof(Value));
    if (Flush && NT_SUCCESS(Status)) {
        (void)ZwFlushKey(Key);
    }
    ZwClose(Key);
}

/*
 * IOMFB bring-up breadcrumb sink.  Written and FLUSHED immediately BEFORE
 * each chain step is issued, so a bring-up that never returns still names
 * the dying call on the next boot:
 *
 *   AgxDiagIomfbOpenStep : 1 A401 start_signal (the boot-callback storm),
 *                          2 A426, 3 A449, 4 A456 first_client_open,
 *                          5 A411, 6 chain completed.
 *   AgxDiagIomfbBoot1Step: nested D120 chain inside step 1 -- 1 A373,
 *                          2 A445, 3 A029, 4 A466, 5 A000, 6 A463,
 *                          7 nested chain completed.
 *
 * Both are reset to 0 at every StartDevice before the knob decides, so a
 * stale record from an earlier boot can never masquerade as this boot's
 * (the dump-telemetry stale-record trap).  IRQL guard: the writer skips
 * silently above PASSIVE_LEVEL, which sacrifices breadcrumbs only on the
 * rare APC-level handoff-restore reboot, never correctness.
 */
#if AGXW_ENABLE_IOMFB_CLIENT
static VOID AppleDisplayIomfbBreadcrumbSink(_In_opt_ PVOID Context,
                                            _In_ uint32_t Chain,
                                            _In_ uint32_t Step)
{
    PAPPLE_DISPLAY_DEVICE Device = Context;

    if (Device == NULL) {
        return;
    }
    AppleDisplayWriteDiagValue(
        Device,
        Chain == ASI_DCP_IOMFB_NOTE_BOOT1 ? L"AgxDiagIomfbBoot1Step"
                                          : L"AgxDiagIomfbOpenStep",
        Step, TRUE);
}
#endif /* AGXW_ENABLE_IOMFB_CLIENT */

static VOID AppleDisplayInitializeStartTelemetry(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    RtlZeroMemory(&Device->StartTelemetry,
                  sizeof(Device->StartTelemetry));
    Device->StartTelemetry.signature =
        APPLE_DISPLAY_START_TELEMETRY_SIGNATURE;
    Device->StartTelemetry.version =
        APPLE_DISPLAY_START_TELEMETRY_VERSION;
    Device->StartTelemetry.size =
        (uint32_t)sizeof(Device->StartTelemetry);
    Device->StartTelemetry.terminal_status = (int32_t)STATUS_PENDING;
    Device->StartTelemetry.device_info_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcp_prepare_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.acquire_post_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.retained_discovery_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.framebuffer_map_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.initial_black_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dart_adopt_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcp_takeover_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcp_cleanup_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcpep_init_status =
        (int32_t)STATUS_NOT_SUPPORTED;
    Device->StartTelemetry.dcpep_core_status =
        APPLE_DISPLAY_DCPEP_CORE_NOT_ATTEMPTED;
}

/* Caller holds DcpRuntimeLock and has already rejected live v2 mappings.
 * BasicDisplay/next-owner handoff must never inherit a powered-off panel or
 * a half-booted firmware epoch. Boot and SetPanelPower both republish the
 * configured inherited surface before RTKit is quiesced for release. */
static NTSTATUS AppleDisplayRestoreInheritedForHandoffLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    NTSTATUS Status;
    BOOLEAN Crashed;

    if (!Device->DcpTakeoverActive) {
        return STATUS_SUCCESS;
    }
    Crashed = AppleDisplayRtkitPlatformHasCrashed(
        &Device->DcpPlatform.Rtkit);
    if (!Device->DcpPlatform.Rtkit.QuiesceComplete) {
        Status = AppleDisplayRtkitPlatformQuiesce(
            &Device->DcpPlatform.Rtkit);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    if (!Device->DcpPlatform.Rtkit.IbootReady || Crashed) {
        /* Re-read the knob for this recovery re-boot too, so the mode is
         * never cached across a boot boundary.  The breadcrumb sink is
         * installed as well, though at APC_LEVEL (this path holds the fast
         * mutex) its writes skip silently -- the deadline still bounds the
         * bring-up. */
        Device->DcpPlatform.Rtkit.DcpClientMode =
            AppleDisplayDcpClientMode(Device);
#if AGXW_ENABLE_IOMFB_CLIENT
        Device->DcpPlatform.Rtkit.IomfbBreadcrumb =
            AppleDisplayIomfbBreadcrumbSink;
        Device->DcpPlatform.Rtkit.IomfbBreadcrumbContext = Device;
#endif
        Status = AppleDisplayRtkitPlatformBoot(
            &Device->DcpPlatform.Rtkit,
            AppleDisplayFixed120Enabled(Device));
    } else if (!Device->DcpPlatform.Rtkit.PanelPowered ||
               !Device->DcpPlatform.Rtkit.SurfacePublished) {
        Status = AppleDisplayRtkitPlatformSetPanelPower(
            &Device->DcpPlatform.Rtkit, TRUE);
    } else {
        Status = STATUS_SUCCESS;
    }
    if (NT_SUCCESS(Status)) {
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    }
    return Status;
}

/* Caller holds DcpRuntimeLock and has already closed new scanout admission.
 * Powering the panel off before RTKit quiesce is the physical retirement proof
 * for accepted cursor pages and every transaction whose D589/D592 was lost.
 * The later handoff boot republishes only the driver-owned inherited surface. */
static NTSTATUS AppleDisplayEnsureRetirementBarrierLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ BOOLEAN AllowFailedStartStop)
{
    NTSTATUS Status;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!Device->DcpTakeoverActive)
        return STATUS_SUCCESS;
    if (Device->ScanoutQuiesced &&
        Device->DcpPlatform.Rtkit.QuiesceComplete)
        return STATUS_SUCCESS;
    if (!Device->DcpPlatform.Rtkit.Initialized)
        return STATUS_DEVICE_BUSY;
    /* Quiesce owns the full partial-Boot decision. Before POWER it can release
     * an unbooted transport directly. After a possibly accepted POWER=TRUE it
     * uses the AFK service gate to obtain an acknowledged OFF barrier. Keeping
     * those cases in one state machine avoids rejecting a retry merely because
     * Boot never reached IbootReady or even the RTKit booted boundary. */
    if (!Device->DcpPlatform.Rtkit.QuiesceComplete) {
        Status = AllowFailedStartStop
                     ? AppleDisplayRtkitPlatformQuiesceFailedStart(
                           &Device->DcpPlatform.Rtkit)
                     : AppleDisplayRtkitPlatformQuiesce(
                           &Device->DcpPlatform.Rtkit);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    if (!Device->DcpPlatform.Rtkit.QuiesceComplete ||
        Device->DcpPlatform.Rtkit.Swap.quiesced == 0u)
        return STATUS_DEVICE_BUSY;
    asi_disp_scanout_state_retire_all(&Device->ScanoutState);
    Device->ScanoutQuiesced = TRUE;
    return STATUS_SUCCESS;
}

/* Caller holds DcpRuntimeLock with ScanoutQuiescing already sticky. The first
 * quiesce retires every external page. The handoff boot then publishes the
 * inherited surface, and the final quiesce stops all firmware and MMIO users
 * while the display engine continues scanning that surface. */
static NTSTATUS AppleDisplayPrepareFinalHandoffLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ BOOLEAN BlackInherited,
    _In_ BOOLEAN AllowFailedStartStop)
{
    BOOLEAN HandoffCommitted;
    BOOLEAN HadTakeover;
    NTSTATUS Status;

    HadTakeover = Device->DcpTakeoverActive;
    /* ScanoutQuiesced is set by the first panel-off barrier and is not reset
     * until a new Start epoch. Combined with takeover ownership being cleared,
     * it records that a prior attempt already published the inherited surface
     * and entered the final handoff quiesce. */
    HandoffCommitted = !HadTakeover && Device->ScanoutQuiesced &&
                       Device->DcpPlatform.Rtkit.Initialized &&
                       !Device->DcpPlatform.Rtkit.QuiesceComplete;
    Status = AppleDisplayEnsureRetirementBarrierLocked(
        Device, AllowFailedStartStop);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = AppleDisplayReleaseCursorLocked(Device);
    if (!NT_SUCCESS(Status))
        return Status;
    if (BlackInherited && Device->FrameBuffer.base != NULL) {
        Device->SourceVisible = FALSE;
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    Status = AppleDisplayRestoreInheritedForHandoffLocked(Device);
    if (!NT_SUCCESS(Status))
        return Status;
    /* The inherited surface is now the physical owner. Commit that handoff
     * before the final quiesce, because the transport may stop successfully
     * and still retain DART cleanup after an invalidate failure. A retry must
     * resume cleanup through PlatformRelease, not try to boot the stopped DCP
     * merely to recreate a retirement barrier that already completed. */
    Device->DcpTakeoverActive = FALSE;
    if ((HadTakeover || HandoffCommitted) &&
        !Device->DcpPlatform.Rtkit.QuiesceComplete) {
        Status = AppleDisplayRtkitPlatformQuiesceForHandoff(
            &Device->DcpPlatform.Rtkit);
        if (!NT_SUCCESS(Status))
            return Status;
    }
    if (BlackInherited && Device->FrameBuffer.base != NULL)
        Device->SourceVisible = TRUE;
    return STATUS_SUCCESS;
}

/* StartDevice has already closed external admission. A failed or incomplete
 * takeover must restore the inherited surface before releasing DCP, DART, or
 * the async reader. The ownership latch and handoff phase remain intact on
 * every failure so the next Start/Stop/Remove call resumes the same cleanup. */
static NTSTATUS AppleDisplayCleanupStartTakeover(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    NTSTATUS Status;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    if (!IsListEmpty(&Device->ScanoutList) ||
        Device->ScanoutState.active_handle != NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayPrepareFinalHandoffLocked(
        Device, FALSE, TRUE);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (!NT_SUCCESS(Status))
        return Status;

    Status = AppleDisplayStopAsyncConsumers(Device);
    if (!NT_SUCCESS(Status))
        return Status;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (NT_SUCCESS(Status))
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return Status;
}

/* Caller holds DcpRuntimeLock. Visibility is a hardware truth, not just a
 * WDDM bookkeeping bit: an external v2 surface must stop scanning before a
 * source can become invisible. The inherited surface is always the safe
 * restoration target, and black pixels are the only POST-only blanking
 * mechanism. */
static NTSTATUS AppleDisplaySetSourceVisibilityLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN Visible)
{
    NTSTATUS Status;

    Visible = Visible != FALSE ? TRUE : FALSE;
    if (Visible) {
        if (!Device->Committed ||
            Device->AdapterPowerState != PowerDeviceD0) {
            return STATUS_DEVICE_NOT_READY;
        }
        if (Device->DcpTakeoverActive) {
            if (AppleDisplayRtkitPlatformHasCrashed(
                    &Device->DcpPlatform.Rtkit)) {
                return STATUS_DEVICE_HARDWARE_ERROR;
            }
            /* Source scanning state is distinct from target power. A
             * PathPoweredOff commit can legitimately be followed by
             * visibility/presents while the panel stays off; child D0 will
             * republish the configured surface. */
            if (!Device->DcpPlatform.Rtkit.IbootReady) {
                return STATUS_DEVICE_NOT_READY;
            }
        }
        if (!Device->SourceVisible) {
            /* Hidden-source presents are intentionally dropped after the
             * physical surface is blacked. The first present after a show
             * must therefore rebuild the entire image; its dirty/move list
             * is only a delta against pixels we no longer retain. */
            Device->FullscreenPresentPending = TRUE;
        }
        Device->SourceVisible = TRUE;
        return AppleDisplayReplayCursorLocked(Device);
    }
    /* Visibility FALSE is an ownership handoff. Publish the driver-owned
     * inherited surface before allowing dxgkrnl to retire the withdrawn user
     * primary, then record the source hidden. Returning success while leaving
     * the old primary active violates the DDI and strands its scanout refs.
     *
     * Do NOT black it on the way. Blacking here is what makes a taskbar flyout
     * darken the whole panel: Windows hides the source while Search or Start is
     * up, we hand the panel a zeroed framebuffer, and presents are refused
     * further down (STATUS_DEVICE_NOT_READY while !SourceVisible), so the
     * screen stays dark for exactly as long as the flyout is open. Search holds
     * the source hidden throughout, which is why it never rendered once; Start
     * is intermittent because whether it hides the source depends on how it
     * opens.
     *
     * The handoff itself is still required and still happens -- the inherited
     * surface is published below, so the withdrawn primary's scanout refs are
     * released exactly as the DDI demands. Only the erase is dropped, so the
     * panel keeps the last image it was given instead of going black. This is
     * the same correction as StopDevice in 0.1.755: on this platform nothing
     * else is bound to the head, so erasing the framebuffer does not hand the
     * screen over, it destroys it. */
    if (Device->ScanoutState.active_handle != NULL) {
        if (!Device->DcpTakeoverActive ||
            !Device->DcpPlatform.InheritedFramebufferReady) {
            return STATUS_DEVICE_NOT_READY;
        }
        Status = AppleDisplayRtkitPlatformPublishVisibilitySurface(
            &Device->DcpPlatform.Rtkit,
            Device->DcpPlatform.InheritedFramebufferDva,
            Device->FrameBuffer.stride, Device->FrameBuffer.width,
            Device->FrameBuffer.height);
        AppleDisplayQueueRingWorkerLocked(Device);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        AppleDisplayBrightnessRecordAcceptedLocked(Device);
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    }
    Device->SourceVisible = FALSE;
    return AppleDisplayReplayCursorLocked(Device);
}

/* ---- device lifecycle ---- */

static VOID AppleDisplayChildConnectTimerDpc(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2)
{
    PAPPLE_DISPLAY_DEVICE Device =
        (PAPPLE_DISPLAY_DEVICE)DeferredContext;
    DXGK_CHILD_STATUS ChildStatus;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    if (Device == NULL ||
        !ExAcquireRundownProtection(&Device->ChildConnectRundown)) {
        return;
    }
    if (InterlockedCompareExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_ANNOUNCING,
            APPLE_DISPLAY_CHILD_CONNECT_TIMER_ARMED) !=
        APPLE_DISPLAY_CHILD_CONNECT_TIMER_ARMED) {
        ExReleaseRundownProtection(&Device->ChildConnectRundown);
        return;
    }
    if (!Device->Started ||
        Device->DxgkInterface.Size < RTL_SIZEOF_THROUGH_FIELD(
            DXGKRNL_INTERFACE, DxgkCbIndicateChildStatus) ||
        Device->DxgkInterface.DeviceHandle == NULL ||
        Device->DxgkInterface.DxgkCbIndicateChildStatus == NULL) {
        (VOID)InterlockedExchange(
            &Device->ChildConnectLastStatus,
            (LONG)STATUS_DEVICE_NOT_READY);
        (VOID)InterlockedExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_FAILED);
        ExReleaseRundownProtection(&Device->ChildConnectRundown);
        return;
    }

    RtlZeroMemory(&ChildStatus, sizeof(ChildStatus));
    ChildStatus.Type = StatusConnection;
    ChildStatus.ChildUid = APPLE_DISPLAY_CHILD_UID;
    ChildStatus.HotPlug.Connected = TRUE;
    /* Publish the new truth before calling dxgkrnl.  The callback may
     * synchronously query the child and must receive the same answer. */
    (VOID)InterlockedExchange(&Device->ChildConnected, 1);
    Status = Device->DxgkInterface.DxgkCbIndicateChildStatus(
        Device->DxgkInterface.DeviceHandle, &ChildStatus);
    (VOID)InterlockedExchange(
        &Device->ChildConnectLastStatus, (LONG)Status);
    if (NT_SUCCESS(Status)) {
        (VOID)InterlockedExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_CONNECTED);
    } else {
        (VOID)InterlockedExchange(&Device->ChildConnected, 0);
        (VOID)InterlockedExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_FAILED);
    }
    ExReleaseRundownProtection(&Device->ChildConnectRundown);
}

static VOID AppleDisplayQuiesceChildConnect(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL) {
        return;
    }
    (VOID)InterlockedExchange(
        &Device->ChildConnectState,
        APPLE_DISPLAY_CHILD_CONNECT_OFFLINE);
    (VOID)InterlockedExchange(&Device->ChildConnected, 0);
    (VOID)KeCancelTimer(&Device->ChildConnectTimer);
    (VOID)KeRemoveQueueDpc(&Device->ChildConnectTimerDpc);
    if (InterlockedCompareExchange(
            &Device->ChildConnectRundownCompleted, 1, 0) == 0) {
        ExWaitForRundownProtectionRelease(&Device->ChildConnectRundown);
    }
    /* A DPC that had already transitioned to ANNOUNCING can publish its
     * callback result after the first OFFLINE writes.  Rundown completion is
     * the point after which the teardown postcondition can be made final. */
    (VOID)InterlockedExchange(
        &Device->ChildConnectState,
        APPLE_DISPLAY_CHILD_CONNECT_OFFLINE);
    (VOID)InterlockedExchange(&Device->ChildConnected, 0);
    (VOID)InterlockedExchange(
        &Device->ChildConnectLastStatus,
        (LONG)STATUS_DEVICE_NOT_READY);
}

static NTSTATUS AppleDisplayInitializeDeviceStorage(
    _Out_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    if (Device == NULL || PhysicalDeviceObject == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Device, sizeof(*Device));
    (VOID)InterlockedExchange(
        &Device->InterfaceReferenceCount,
        APPLE_DISPLAY_INTERFACE_CLOSED);
    Device->PhysicalDeviceObject = PhysicalDeviceObject;
    ExInitializeFastMutex(&Device->DcpRuntimeLock);
    if (InterlockedCompareExchange(
            &AppleDisplayCursorDdiRundownState, 0, 0) == 0 &&
        AppleDisplayCursor.Owner == NULL) {
        KeInitializeSpinLock(&AppleDisplayCursorLock);
    }
    InitializeListHead(&Device->ScanoutList);
    asi_disp_scanout_state_init(&Device->ScanoutState);
    KeInitializeSpinLock(&Device->PresentEventLock);
    (VOID)InterlockedExchange(&Device->PresentCallbackGate,
                              APPLE_DISPLAY_CALLBACK_CLOSED);
    KeInitializeTimerEx(&Device->ChildConnectTimer, NotificationTimer);
    KeInitializeDpc(&Device->ChildConnectTimerDpc,
                    AppleDisplayChildConnectTimerDpc, Device);
    ExInitializeRundownProtection(&Device->ChildConnectRundown);
    (VOID)InterlockedExchange(
        &Device->ChildConnectRundownCompleted, 0);
    (VOID)InterlockedExchange(
        &Device->ChildConnectState,
        APPLE_DISPLAY_CHILD_CONNECT_OFFLINE);
    (VOID)InterlockedExchange(&Device->ChildConnected, 0);
    (VOID)InterlockedExchange(
        &Device->ChildConnectLastStatus,
        (LONG)STATUS_DEVICE_NOT_READY);
    Device->AdapterPowerState = PowerDeviceD0;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayAddDevice(_In_ const PDEVICE_OBJECT PhysicalDeviceObject,
                                      _Outptr_ PVOID *MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device;
    NTSTATUS Status;

    if (PhysicalDeviceObject == NULL || MiniportDeviceContext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Device = (PAPPLE_DISPLAY_DEVICE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*Device), APPLE_DISPLAY_POOL_TAG);
    if (Device == NULL) {
        return STATUS_NO_MEMORY;
    }
    /* ExAllocatePool2 deliberately returns uninitialized storage.  Every
     * lifecycle and fail-closed decision below depends on NULL/FALSE being
     * the initial state, especially FrameBufferVa and PostDisplayOwned. */
    Status = AppleDisplayInitializeDeviceStorage(Device,
                                                 PhysicalDeviceObject);
    if (!NT_SUCCESS(Status)) {
        ExFreePoolWithTag(Device, APPLE_DISPLAY_POOL_TAG);
        return Status;
    }
    *MiniportDeviceContext = Device;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayStartDevice(_In_ const PVOID MiniportDeviceContext,
                                        _In_ PDXGK_START_INFO DxgkStartInfo,
                                        _In_ PDXGKRNL_INTERFACE DxgkInterface,
                                        _Out_ PULONG NumberOfVideoPresentSources,
                                        _Out_ PULONG NumberOfChildren)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    NTSTATUS Status;
    NTSTATUS AcquireStatus;
    PHYSICAL_ADDRESS RetainedPhysical;
    uint64_t RetainedDva = 0;
    uint64_t RetainedLength = 0;
    uint32_t RefreshHz;
    BOOLEAN TakeoverActive = FALSE;
    BOOLEAN AllowFailedStartStop;
    BOOLEAN Fixed120Enabled;
    BOOLEAN BrightnessV1Enabled;

    UNREFERENCED_PARAMETER(DxgkStartInfo);

    if (Device == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (Device->Started && !Device->ScanoutQuiescing) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayInitializeStartTelemetry(Device);

    /* Complete any retained Stop or failed-Start teardown before resetting
     * per-start state. This is the same ordered phase machine as StopDevice:
     * close publication, restore inherited scanout, drain all async readers,
     * then retry the idempotent platform release. */
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayClosePresentCallback(Device);

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    /* Only an incomplete Start owns the narrow failed-Start physical-stop
     * escape. A live prior epoch that is retrying normal Stop cleanup must
     * preserve its stronger panel-off retirement requirement. */
    AllowFailedStartStop = Device->Started ? FALSE : TRUE;
    if (!IsListEmpty(&Device->ScanoutList) ||
        Device->ScanoutState.active_handle != NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED,
            STATUS_DEVICE_BUSY, TRUE);
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayPrepareFinalHandoffLocked(
        Device, FALSE, AllowFailedStartStop);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (!NT_SUCCESS(Status)) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED, Status, TRUE);
        return Status;
    }
    Status = AppleDisplayStopAsyncConsumers(Device);
    if (!NT_SUCCESS(Status)) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED, Status, TRUE);
        return Status;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (NT_SUCCESS(Status)) {
        Device->Started = FALSE;
        Device->DcpTakeoverActive = FALSE;
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (!NT_SUCCESS(Status)) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED, Status, TRUE);
        return Status;
    }
    AppleDisplayUnmapFrameBuffer(Device);
    Status = AppleDisplayRingWorkerInitialize(Device);
    if (!NT_SUCCESS(Status)) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED, Status, TRUE);
        return Status;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = FALSE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);

    Fixed120Enabled = AppleDisplayFixed120Enabled(Device);
    /* Runtime counters are per-start: a StopDevice -> StartDevice cycle
     * must not carry stale present/visibility history into the new epoch. */
    AppleDisplayInitializeRuntimeTelemetry(Device);
    AppleDisplayInitializeModeSetCensusEpoch(Device);
    BrightnessV1Enabled = AppleDisplayBrightnessV1Enabled(Device);
    Device->BrightnessMaximumNits = ASI_DISP_J414S_MAX_SDR_NITS;
    Device->DesiredBrightnessNits = ASI_DISP_BRIGHTNESS_DEFAULT_NITS;
    Device->DesiredBrightnessDac = ASI_DISP_BRIGHTNESS_DEFAULT_DAC;
    if (asi_disp_brightness_nits_to_percent(
            Device->DesiredBrightnessNits, Device->BrightnessMaximumNits,
            &Device->DesiredBrightnessPercent) !=
        ASI_DISP_BRIGHTNESS_OK) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Device->AppliedBrightnessPercent = Device->DesiredBrightnessPercent;
    Device->AppliedBrightnessNits = Device->DesiredBrightnessNits;
    Device->AppliedBrightnessDac = Device->DesiredBrightnessDac;
    Device->BrightnessV1Configured = BrightnessV1Enabled;
    Device->BrightnessInterfaceEnabled = FALSE;
    Device->BrightnessUpdatePending = FALSE;
    Device->PostDisplayOwned = FALSE;
    Device->InheritedFallbackActive = FALSE;
    Device->ActiveRefreshHz = 0;
    Device->ActiveRefreshMilliHz = 0;
    Device->ActiveVsyncPeriod100ns = 0;
    Device->ActiveDcpTimingFps16_16 = 0;
    Device->ActiveFixed120Enabled = FALSE;
    Device->D589CompletionProven = FALSE;
    (VOID)InterlockedExchange(&Device->RefreshResumeSuccessCount, 0);
    (VOID)InterlockedExchange(&Device->RefreshResumeRateMismatchCount, 0);
    (VOID)InterlockedExchange(&Device->RefreshResumeLastStatus,
                              (LONG)STATUS_NOT_SUPPORTED);
    (VOID)InterlockedExchange(&Device->RefreshResumeSelectedFps16_16, 0);
    RtlZeroMemory(&Device->PostDisplayInfo,
                  sizeof(Device->PostDisplayInfo));
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_ENTERED, STATUS_PENDING, TRUE);

    Device->DxgkInterface = *DxgkInterface;
    /* Disarmed until the boot handshake is done. That handshake is a sequence
     * of synchronous request/reply exchanges driven from PASSIVE, and it owns
     * the FIFO for its duration. */
    AppleDisplayDcpepRingAttach(NULL);
    if (Device->EmbeddedResourceInventoryReady) {
        /* The unified AppleAgxWddm owner has already called
         * DxgkCbGetDeviceInformation and validated/copied the complete
         * translated-resource inventory before touching AGX hardware.
         * Reissuing that callback from the embedded display consumer is not
         * only redundant: target dxgkrnl 26200 rejects the second invocation
         * during the same StartDevice transaction with
         * STATUS_INVALID_PARAMETER. The embedded path consumes only the
         * normalized inventory below, so the outer owner remains the sole
         * callback consumer. */
        RtlZeroMemory(&Device->DeviceInfo, sizeof(Device->DeviceInfo));
        Status = STATUS_SUCCESS;
    } else {
        Status = DxgkInterface->DxgkCbGetDeviceInformation(
            DxgkInterface->DeviceHandle, &Device->DeviceInfo);
    }
    Device->StartTelemetry.device_info_status = (int32_t)Status;
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_DEVICE_INFO,
        NT_SUCCESS(Status) ? STATUS_PENDING : Status, !NT_SUCCESS(Status));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    if (Device->EmbeddedResourceInventoryReady) {
        Status = AppleDisplayDcpPlatformPrepareInventory(
            &Device->EmbeddedResourceInventory, &Device->DcpPlatform);
    } else {
        Status = AppleDisplayDcpPlatformPrepare(
            Device->DeviceInfo.TranslatedResourceList,
            &Device->DcpPlatform);
    }
    Device->StartTelemetry.dcp_prepare_status = (int32_t)Status;
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_DCP_PREPARE,
        (NT_SUCCESS(Status) || Status == STATUS_NOT_FOUND) ? STATUS_PENDING
                                                           : Status,
        (!NT_SUCCESS(Status) && Status != STATUS_NOT_FOUND));
    if (Status == STATUS_NOT_FOUND) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: resourceless inherited-framebuffer rung\n");
    } else if (!NT_SUCCESS(Status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: invalid J414s DCP resource inventory "
                   "status=%x\n",
                   Status);
        return Status;
    } else {
        AppleDisplayRtkitPlatformSetSwapEventCallback(
            &Device->DcpPlatform.Rtkit, AppleDisplayRtkitSwapEvent, Device);
        Device->ScanoutQuiescing = FALSE;
        Device->ScanoutQuiesced = FALSE;
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: mapped J414s DCP resources "
                   "(transport=polling, irq-resources=%s), "
                   "DART5 root=%llx DART0 root=%llx pa-width=%u/%u\n",
                   Device->DcpPlatform.InterruptsReady ? "validated-unused" :
                                                         "absent",
                   Device->DcpPlatform.DcpDart.Snapshot.root_physical,
                   Device->DcpPlatform.ScanoutDart.Snapshot.root_physical,
                   (ULONG)Device->DcpPlatform.DcpDart.Snapshot.pa_width,
                   (ULONG)Device->DcpPlatform.ScanoutDart.Snapshot.pa_width);
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: ASC CPU inherited %s; RTKit callbacks "
                   "initialized without wake traffic\n",
                   Device->DcpPlatform.Rtkit.CpuWasRunning ? "running" :
                                                              "stopped");
    }

    /*
     * Take over the boot display.  On this platform the boot display is the
     * Mu GOP framebuffer (SimpleFbDxe one-mode GOP over m1n1's boot-args
     * video rewrite).  If the callback fails -- FIRST-HARDWARE-RUN RISK:
     * whether dxgkrnl grants POST ownership to an ACPI-enumerated adapter
     * that is not ROOT\BasicDisplay is exactly what the first boot must
     * prove -- we fail StartDevice cleanly, BasicDisplay keeps the panel,
     * and the system keeps its working display (do-not-regress rule).
     */
    /*
     * Acquire the boot (POST) display for the seamless handoff.  0.1.186 proved
     * on hardware that POST ownership is IRRELEVANT to the 0x113: skipping it
     * (source=RETAINED_DART, framebuffer mapped, geometry correct) STILL
     * bugchecked, because the "live path" dxgkrnl checks is the source0->target0
     * binding it builds for any connected monitor, not a POST/commit flag.  So we
     * keep the normal POST handoff; the real fix is SupportSmoothRotation=FALSE
     * (see DRIVERCAPS), which stops dxgkrnl seeding Offset0 so the fatal rotation
     * setter is never called at all.
     */
    AcquireStatus = DxgkInterface->DxgkCbAcquirePostDisplayOwnership(
        DxgkInterface->DeviceHandle, &Device->PostDisplayInfo);
    Device->StartTelemetry.acquire_post_status = (int32_t)AcquireStatus;
    if (NT_SUCCESS(AcquireStatus) && Device->PostDisplayInfo.Width != 0) {
        if (Device->DcpPlatform.Inventory.boot_framebuffer_present &&
            !asi_disp_boot_framebuffer_matches(
                &Device->DcpPlatform.Inventory,
                (uint64_t)Device->PostDisplayInfo.PhysicAddress.QuadPart,
                Device->PostDisplayInfo.Pitch,
                Device->PostDisplayInfo.Height)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: POST framebuffer does not match "
                       "firmware ownership resource pa=%llx pitch=%lu "
                       "height=%lu resource=%llx/+%llx\n",
                       Device->PostDisplayInfo.PhysicAddress.QuadPart,
                       Device->PostDisplayInfo.Pitch,
                       Device->PostDisplayInfo.Height,
                       Device->DcpPlatform.Inventory.boot_framebuffer.start,
                       Device->DcpPlatform.Inventory.boot_framebuffer.length);
            (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_POST_ACQUIRE,
                STATUS_DEVICE_CONFIGURATION_ERROR, TRUE);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Device->PostDisplayOwned = TRUE;
        Device->StartTelemetry.source = APPLE_DISPLAY_START_SOURCE_POST;
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_POST_ACQUIRE,
            STATUS_PENDING, TRUE);
    } else if (Device->DcpPlatform.Present) {
        /* WDDM says a driver must initialize its display when POST acquire
         * fails. On J414s the one current scanout is recoverable without a
         * guessed address: m1n1 retained the same physically contiguous
         * framebuffer at the same DVA in DCP SID5 and DISP0 SID0. Accept
         * exactly one common run large enough for the pinned mode. */
        Status = AppleDisplayDcpPlatformDiscoverInheritedFramebuffer(
            &Device->DcpPlatform, ASI_DISP_J414S_FB_SIZE,
            &RetainedPhysical, &RetainedDva, &RetainedLength);
        Device->StartTelemetry.retained_discovery_status = (int32_t)Status;
        Device->StartTelemetry.retained_device_address = RetainedDva;
        Device->StartTelemetry.retained_mapped_length = RetainedLength;
        if (NT_SUCCESS(Status)) {
            RtlZeroMemory(&Device->PostDisplayInfo,
                          sizeof(Device->PostDisplayInfo));
            Device->PostDisplayInfo.Width = ASI_DISP_J414S_WIDTH;
            Device->PostDisplayInfo.Height = ASI_DISP_J414S_HEIGHT;
            Device->PostDisplayInfo.Pitch = ASI_DISP_J414S_STRIDE;
            Device->PostDisplayInfo.ColorFormat = D3DDDIFMT_A8R8G8B8;
            Device->PostDisplayInfo.PhysicAddress = RetainedPhysical;
            Device->PostDisplayInfo.TargetId = D3DDDI_ID_UNINITIALIZED;
            Device->PostDisplayInfo.AcpiId = 0;
            Device->InheritedFallbackActive = TRUE;
            Device->StartTelemetry.source =
                APPLE_DISPLAY_START_SOURCE_RETAINED_DART;
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_RETAINED_DISCOVERY,
                STATUS_PENDING, TRUE);
        }
    } else {
        Status = STATUS_NOT_FOUND;
        Device->StartTelemetry.retained_discovery_status = (int32_t)Status;
    }
    if (!Device->PostDisplayOwned && !Device->InheritedFallbackActive) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: AcquirePostDisplayOwnership FAILED "
                   "status=%x width=%lu; retained fallback status=%x; "
                   "leaving BasicDisplay\n",
                   AcquireStatus, Device->PostDisplayInfo.Width, Status);
        (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_RETAINED_DISCOVERY,
            STATUS_UNSUCCESSFUL, TRUE);
        return STATUS_UNSUCCESSFUL;
    }

    Status = AppleDisplayMapFrameBuffer(Device);
    Device->StartTelemetry.framebuffer_map_status = (int32_t)Status;
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_FRAMEBUFFER_MAP,
        NT_SUCCESS(Status) ? STATUS_PENDING : Status, !NT_SUCCESS(Status));
    if (!NT_SUCCESS(Status)) {
        /* Ownership was acquired even though start cannot continue.  Keep
         * that fact until dxgkrnl calls the release DDI so it receives the
         * exact POST geometry instead of a false headless record. */
        (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
        return Status;
    }
    /* A successful WDDM 1.2 PnP start must keep sync running while exposing
     * black pixels until dxgkrnl makes the first source visible.  Set the
     * software truth before clearing so no callback can infer visibility
     * from stale state on a StopDevice -> StartDevice restart. */
    Device->SourceVisible = FALSE;
    if (Device->PostDisplayOwned) {
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        Device->StartTelemetry.initial_black_status = (int32_t)Status;
        if (NT_SUCCESS(Status)) {
            Device->StartTelemetry.flags |=
                APPLE_DISPLAY_START_FLAG_START_WROTE_PIXELS;
        }
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_INITIAL_BLACK,
            NT_SUCCESS(Status) ? STATUS_PENDING : Status,
            !NT_SUCCESS(Status));
        if (!NT_SUCCESS(Status)) {
            AppleDisplayUnmapFrameBuffer(Device);
            (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
            return Status;
        }
    } else {
        /* BasicDisplay can still be presenting while dxgkrnl completes the
         * separate-adapter transition. Merely map and validate at start;
         * the first OS visibility/commit path is the ownership boundary for
         * pixel writes on this fallback. */
        Device->StartTelemetry.initial_black_status =
            (int32_t)STATUS_NOT_SUPPORTED;
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_INITIAL_BLACK,
            STATUS_PENDING, TRUE);
    }
    if (Device->DcpPlatform.Present) {
        Status = AppleDisplayDcpPlatformAdoptInheritedFramebuffer(
            &Device->DcpPlatform, Device->PostDisplayInfo.PhysicAddress,
            Device->FrameBufferLength, Device->PostDisplayInfo.Pitch,
            Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height);
        Device->StartTelemetry.dart_adopt_status = (int32_t)Status;
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_DART_ADOPT,
            STATUS_PENDING, FALSE);
        if (NT_SUCCESS(Status)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplay: retained framebuffer DVA=%llx "
                       "agrees on DART5/DART0\n",
                       Device->DcpPlatform.InheritedFramebufferDva);
        } else {
            /* Rung (a) does not need DCP access. Keep the inherited CPU-copy
             * display alive and leave live RTKit activation disabled. */
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
                       "AppleDisplay: retained framebuffer DVA unavailable "
                       "status=%x; keeping POST-only path\n",
                       Status);
        }
    }
    if (Device->DcpPlatform.InheritedFramebufferReady &&
        AppleDisplayDcpTakeoverEnabled(Device)) {
        /* Read the client-mode knob fresh every StartDevice so IBOOT/IOMFB is
         * selectable per boot without reinstalling.  Default IBOOT keeps the
         * proven completion path; the boot below never touches IOMFB code
         * unless this resolves to IOMFB. */
        Device->DcpPlatform.Rtkit.DcpClientMode =
            AppleDisplayDcpClientMode(Device);
#if AGXW_ENABLE_IOMFB_CLIENT
        Device->DcpPlatform.Rtkit.IomfbBreadcrumb =
            AppleDisplayIomfbBreadcrumbSink;
        Device->DcpPlatform.Rtkit.IomfbBreadcrumbContext = Device;
        /* Reset the per-boot breadcrumbs BEFORE the boot so a step read
         * later is provably from THIS boot, then flush the pair. */
        AppleDisplayWriteDiagValue(Device, L"AgxDiagIomfbOpenStep", 0,
                                   FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagIomfbBoot1Step", 0,
                                   TRUE);
#endif
        /* Boot can change panel power or mode before it returns an error.
         * Publish rollback ownership first, under the same runtime lock as
         * the firmware transaction. Only the inherited-handoff state machine
         * may clear this latch. */
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->DcpTakeoverActive = TRUE;
        Status = AppleDisplayRtkitPlatformBoot(
            &Device->DcpPlatform.Rtkit, Fixed120Enabled);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        /* Bring-up outcome, durable even when a later start stage fails:
         * with the breadcrumbs above, one boot distinguishes "died at step
         * N" (BringUpFailed absent/0 and OpenStep short of 6) from "failed
         * at step N and fell back" (BringUpFailed 1) from "completed"
         * (OpenStep 6, ClientOpen 1). */
#if AGXW_ENABLE_IOMFB_CLIENT
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbBringUpFailed",
            Device->DcpPlatform.Rtkit.IomfbBringUpFailed ? 1u : 0u, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbOpenStatus",
            (ULONG)Device->DcpPlatform.Rtkit.Iomfb.open_status, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbOpenElapsedMs",
            Device->DcpPlatform.Rtkit.IomfbOpenElapsedMs, FALSE);
        /* Boot1Status is the FIRST failing nested-call status inside the
         * D120 chain (or OK).  Together with DeadlineHits it separates the
         * failure classes one boot apart: Boot1Status=-222 with
         * DeadlineHits=1 was the never-sent A373 (rejected argument, only
         * the outer A401 ever waited); a genuine wire hang at step N reads
         * DeadlineHits=2 (the nested call AND A401 both abandoned). */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbBoot1Status",
            (ULONG)Device->DcpPlatform.Rtkit.Iomfb.boot1_status, FALSE);
        /* How much of the boot storm arrived and whether any callback was
         * declined: CallbacksSeen=1 means DCP went silent right after D120;
         * Declined>0 names an unmodelled/failed callback as the stall. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbCallbacksSeen",
            Device->DcpPlatform.Rtkit.Dcpep.callbacks_seen, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbCallbacksDeclined",
            Device->DcpPlatform.Rtkit.Dcpep.callbacks_declined, FALSE);
        /* The FIRST declined callback's tag, packed little-endian so the
         * DWORD's bytes read in order: "D201" stores as 0x31303244 ('D'=44h
         * at byte 0).  Zero = nothing was declined. */
        {
            const char *DeclinedTag =
                Device->DcpPlatform.Rtkit.Dcpep.last_declined_tag;

            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbLastDeclinedTag",
                (ULONG)(UCHAR)DeclinedTag[0] |
                    ((ULONG)(UCHAR)DeclinedTag[1] << 8) |
                    ((ULONG)(UCHAR)DeclinedTag[2] << 16) |
                    ((ULONG)(UCHAR)DeclinedTag[3] << 24),
                FALSE);
        }
        /* 1 = disp0 stream 4 was adopted and D201 map_piodma is live;
         * 0 = the stream was not adoptable and D201 still rejects. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbPiodmaReady",
            Device->DcpPlatform.Rtkit.PiodmaMapDart != NULL ? 1u : 0u,
            FALSE);
        /* D201 traffic: Requests>0 with Rejects=0 proves the piodma path
         * served the storm; Rejects>0 means the DART-level map failed (or
         * the stream was never adopted).  NOTE a rejected D201 replies
         * EINVAL and counts as HANDLED, never as a declined callback. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbPiodmaRequests",
            Device->DcpPlatform.Rtkit.Iomfb.piodma_requests, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbPiodmaRejects",
            Device->DcpPlatform.Rtkit.Iomfb.piodma_rejects, FALSE);
        /* Decline taxonomy.  UnknownCbs counts UNHANDLED outcomes: a
         * D-tag the client does not model OR a modelled callback whose
         * payload/region was undersized (LastUnknownCbId, NUMERIC id, names
         * the first).  HandlerFailures counts a modelled handler returning
         * an ERROR -- in practice a nested call from inside the handler
         * failing, so D120 (numeric 120) appearing in LastFailedCbId is
         * the boot_1 chain reporting a DOWNSTREAM failure, not a defect in
         * D120 handling itself (0.1.332 misread this as a payload-size
         * mismatch on boot_1; both fields are numeric ids, never packed
         * ASCII). */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbUnknownCbs",
            Device->DcpPlatform.Rtkit.Iomfb.callbacks_unknown, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbLastUnknownCbId",
            Device->DcpPlatform.Rtkit.Iomfb.last_unknown_id, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbHandlerFailures",
            Device->DcpPlatform.Rtkit.Iomfb.size_mismatches, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbLastFailedCbId",
            Device->DcpPlatform.Rtkit.Iomfb.last_mismatch_id, FALSE);
        /* The optional system-endpoint (0x20) bring-up: 0 = up and
         * draining; 0xC00000BB (NOT_SUPPORTED) = never attempted;
         * RxDrained counts EPIC messages the firmware actually sent on it
         * (its "system"/"powerlog-service" announcements above all). */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbSystemEp",
            (ULONG)Device->DcpPlatform.Rtkit.SystemEpStatus, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbSystemRxDrained",
            Device->DcpPlatform.Rtkit.SystemRxDrained, FALSE);
        /* Application words from endpoints the dcpep wait dropped, and the
         * first such endpoint: nonzero here names coprocessor traffic this
         * driver is not answering during the bring-up. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbForeignMsgs",
            Device->DcpPlatform.Rtkit.Dcpep.foreign_messages, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbFirstForeignEp",
            Device->DcpPlatform.Rtkit.Dcpep.first_foreign_endpoint, FALSE);
        /* The last eight inbound callback tags, packed little-endian like
         * LastDeclinedTag.  Slot index = (arrival number) % 8, so with
         * CallbacksSeen the storm's TAIL is reconstructable: the newest
         * entry is slot (CallbacksSeen - 1) % 8 and older entries precede
         * it cyclically.  This is what names the last thing DCP said
         * before a firmware-side stall. */
        {
            ULONG RingIndex;
            static const PCWSTR RingNames[ASI_DCP_DCPEP_CB_RING] = {
                L"AgxDiagIomfbCbRing0", L"AgxDiagIomfbCbRing1",
                L"AgxDiagIomfbCbRing2", L"AgxDiagIomfbCbRing3",
                L"AgxDiagIomfbCbRing4", L"AgxDiagIomfbCbRing5",
                L"AgxDiagIomfbCbRing6", L"AgxDiagIomfbCbRing7",
            };

            for (RingIndex = 0; RingIndex < ASI_DCP_DCPEP_CB_RING;
                 RingIndex++) {
                const char *RingTag =
                    Device->DcpPlatform.Rtkit.Dcpep.cb_tag_ring[RingIndex];

                AppleDisplayWriteDiagValue(
                    Device, RingNames[RingIndex],
                    (ULONG)(UCHAR)RingTag[0] |
                        ((ULONG)(UCHAR)RingTag[1] << 8) |
                        ((ULONG)(UCHAR)RingTag[2] << 16) |
                        ((ULONG)(UCHAR)RingTag[3] << 24),
                    FALSE);
            }
        }
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagIomfbDeadlineHits",
            Device->DcpPlatform.Rtkit.Dcpep.deadline_abandoned_calls, FALSE);
        {
            struct apple_display_iomfb_mode_diagnostics Mode;

            AppleDisplayRtkitIomfbModeDiagnosticsRead(
                &Device->DcpPlatform.Rtkit, &Mode);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingCatalogStatus",
                (ULONG)Mode.catalog_status, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingCatalogCallbacks",
                Mode.catalog_callbacks, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingCatalogReceived",
                Mode.catalog_received, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingCatalogComplete",
                Mode.catalog_complete, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingModesSeen",
                Mode.modes_seen, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbTimingModesRejected",
                Mode.modes_rejected, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb60TimingId",
                Mode.hz60_timing_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb60ColorId",
                Mode.hz60_color_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb60Fps16_16",
                Mode.hz60_fps_16_16, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb60UseTimestamps",
                Mode.hz60_use_timestamps, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb120TimingId",
                Mode.hz120_timing_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb120ColorId",
                Mode.hz120_color_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb120Fps16_16",
                Mode.hz120_fps_16_16, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfb120UseTimestamps",
                Mode.hz120_use_timestamps, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbSelectedTimingId",
                Mode.selected_timing_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbSelectedColorId",
                Mode.selected_color_id, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbSelectedFps16_16",
                Mode.selected_fps_16_16, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbSelectedUseTimestamps",
                Mode.selected_use_timestamps, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412Attempted",
                Mode.a412_attempted, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412CoreStatus",
                (ULONG)Mode.a412_core_status, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412NtStatus",
                (ULONG)Mode.a412_status, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412FirmwareResult",
                Mode.a412_firmware_result, FALSE);
            AppleDisplayWriteDiagValue(
                Device, L"AgxDiagIomfbA412ElapsedMs",
                Mode.a412_elapsed_ms, TRUE);
        }
#endif
        Device->StartTelemetry.dcp_takeover_status = (int32_t)Status;
        AppleDisplayWriteDiagValue(Device, L"AgxDiagTakeoverStep",
                                   AppleDisplayRtkitTakeoverStepRead(), TRUE);
        if (NT_SUCCESS(Status)) {
            TakeoverActive = TRUE;
            /* Boot can advance through several firmware stages after the
             * pre-call DART_ADOPT snapshot.  Flush the post-call state so a
             * later start failure does not erase the successful takeover
             * boundary either. */
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_DART_ADOPT,
                STATUS_PENDING, TRUE);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                       "AppleDisplay: DCP takeover active hpd=%u "
                       "timings=%lu colors=%lu\n",
                       Device->DcpPlatform.Rtkit.Hpd,
                       Device->DcpPlatform.Rtkit.TimingCount,
                       Device->DcpPlatform.Rtkit.ColorCount);
        } else {
            NTSTATUS ReleaseStatus;

            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: opt-in DCP takeover failed stage=%lu "
                       "status=%x; "
                       "recovering inherited scanout\n",
                       Device->DcpPlatform.Rtkit.BootStage, Status);
            ReleaseStatus = AppleDisplayCleanupStartTakeover(Device);
            Device->StartTelemetry.dcp_cleanup_status =
                (int32_t)ReleaseStatus;
            /* v2 returned a failed cleanup here while the durable record
             * still said DART_ADOPT/STATUS_PENDING.  Publish both raw
             * results before deciding whether the safe POST-only fallback
             * can continue. */
            AppleDisplayPublishStartTelemetry(
                Device, APPLE_DISPLAY_START_STAGE_DART_ADOPT,
                NT_SUCCESS(ReleaseStatus) ? STATUS_PENDING : ReleaseStatus,
                TRUE);
            if (!NT_SUCCESS(ReleaseStatus)) {
                DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                           "AppleDisplay: DCP takeover cleanup failed "
                           "status=%x\n",
                           ReleaseStatus);
                return ReleaseStatus;
            }
            /* Cleanup closed the async epoch before releasing its platform.
             * A successful POST-only fallback is a new, independent epoch. */
            ReleaseStatus = AppleDisplayRingWorkerInitialize(Device);
            if (!NT_SUCCESS(ReleaseStatus)) {
                Device->StartTelemetry.dcp_cleanup_status =
                    (int32_t)ReleaseStatus;
                return ReleaseStatus;
            }
            ExAcquireFastMutex(&Device->DcpRuntimeLock);
            if (Device->DcpTakeoverActive ||
                Device->ScanoutState.active_handle != NULL) {
                ExReleaseFastMutex(&Device->DcpRuntimeLock);
                return STATUS_DEVICE_BUSY;
            }
            Device->ScanoutQuiesced = FALSE;
            Device->ScanoutQuiescing = FALSE;
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
        }
    } else if (Device->DcpPlatform.Present) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: DCP takeover disabled or retained surface "
                   "unavailable; POST-only scanout remains active\n");
    }

    /* The firmware EDID remains byte-exact at 60 Hz.  WDDM publishes the
     * driver-origin 120 Hz mode only after IOMFB first_client_open succeeds.
     * That client session is what lets A408 carry Asahi's required non-zero
     * timestamps and D589 retire the swap.  A live dcpep transport alone is
     * insufficient and must stay on the 60 Hz fallback. */
    if (asi_disp_j414s_select_fixed_refresh(
            TakeoverActive != FALSE,
            TakeoverActive && Device->DcpPlatform.Rtkit.IomfbClientOpen,
            Fixed120Enabled != FALSE,
            Device->DcpPlatform.Rtkit.SelectedTimingFps16_16,
            &RefreshHz) != ASI_DISP_OK) {
        NTSTATUS ReleaseStatus;

        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_TIMING,
            STATUS_GRAPHICS_INVALID_FREQUENCY, TRUE);
        ReleaseStatus = AppleDisplayCleanupStartTakeover(Device);
        if (NT_SUCCESS(ReleaseStatus))
            AppleDisplayUnmapFrameBuffer(Device);
        return NT_SUCCESS(ReleaseStatus)
                   ? STATUS_GRAPHICS_INVALID_FREQUENCY
                   : ReleaseStatus;
    }

    /*
     * Advertise the same EDID the firmware publishes so the monitor keeps
     * the DISPLAY\APP1414 identity (AppleDisplayEdidCore is host-tested
     * byte-identical to Mu SimpleFbBuildEdid).  If the inherited geometry
     * is not the pinned J414s native one we still build an EDID for the
     * actual geometry -- identity constants stay, only the DTD differs.
     */
    if (asi_disp_edid_build(
            Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
            ASI_DISP_J414S_WIDTH_MM, ASI_DISP_J414S_HEIGHT_MM,
            Device->Edid) != ASI_DISP_OK) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_EDID,
            STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE, TRUE);
        Status = AppleDisplayCleanupStartTakeover(Device);
        if (NT_SUCCESS(Status))
            AppleDisplayUnmapFrameBuffer(Device);
        return NT_SUCCESS(Status)
                   ? STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE
                   : Status;
    }
    if (asi_disp_timing_j414s_fixed(RefreshHz,
                                    &Device->NativeTiming) != ASI_DISP_OK ||
        asi_disp_fixed_refresh_period_100ns(
            RefreshHz, &Device->ActiveVsyncPeriod100ns) != ASI_DISP_OK) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_TIMING,
            STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE, TRUE);
        Status = AppleDisplayCleanupStartTakeover(Device);
        if (NT_SUCCESS(Status))
            AppleDisplayUnmapFrameBuffer(Device);
        return NT_SUCCESS(Status)
                   ? STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE
                   : Status;
    }
    Device->ActiveRefreshMilliHz = RefreshHz * 1000u;
    Device->ActiveRefreshHz = RefreshHz;
    Device->ActiveDcpTimingFps16_16 =
        TakeoverActive
            ? Device->DcpPlatform.Rtkit.SelectedTimingFps16_16
            : 0u;
    Device->ActiveFixed120Enabled =
        RefreshHz == ASI_DISP_J414S_REFRESH_HZ;
    AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpClientMode",
                               (ULONG)Device->DcpPlatform.Rtkit.DcpClientMode,
                               FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagIomfbClientOpen",
        Device->DcpPlatform.Rtkit.IomfbClientOpen ? 1u : 0u, FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagFixed120Enabled",
                               Device->ActiveFixed120Enabled ? 1u : 0u,
                               FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagRefreshHz",
                               Device->ActiveRefreshHz, FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagRefreshMilliHz",
                               Device->ActiveRefreshMilliHz, FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpTimingFps",
                               Device->ActiveDcpTimingFps16_16, FALSE);
    {
        uint32_t ProbeHighestFps = 0u;
        uint32_t ProbeHighestW = 0u;
        uint32_t ProbeHighestH = 0u;
        uint32_t ProbeNativeFps = 0u;

        AppleDisplayRtkitTimingProbeRead(&ProbeHighestFps, &ProbeHighestW,
                                         &ProbeHighestH, &ProbeNativeFps);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpProbeHighestFps",
                                   ProbeHighestFps, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpProbeHighestW",
                                   ProbeHighestW, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpProbeHighestH",
                                   ProbeHighestH, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDcpProbeNativeFps",
                                   ProbeNativeFps, FALSE);
    }
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagDcpTimingCount",
        Device->DcpPlatform.Rtkit.TimingCount, FALSE);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagVsyncPeriod100ns",
                               Device->ActiveVsyncPeriod100ns, TRUE);

    Device->SourceVisible = FALSE;
    Device->Committed = FALSE;
    Device->FullscreenPresentPending = FALSE;
    InterlockedExchange(&Device->CurrentRotation,
                        (LONG)D3DKMDT_VPPR_IDENTITY);
    Device->AdapterPowerState = PowerDeviceD0;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->DcpTakeoverActive = TakeoverActive;
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    if (TakeoverActive && Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        Status = AppleDisplayAllocateCursorLocked(Device);
        if (!NT_SUCCESS(Status)) {
            NTSTATUS CleanupStatus;

            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            CleanupStatus = AppleDisplayCleanupStartTakeover(Device);
            if (NT_SUCCESS(CleanupStatus))
                AppleDisplayUnmapFrameBuffer(Device);
            return NT_SUCCESS(CleanupStatus) ? Status : CleanupStatus;
        }
    }
#endif
    /* Latched once, so it must not depend on a transient readiness bit:
     * DcpepReady can still be false at StartDevice and become true moments
     * later, and the stale FALSE then refused brightness for the whole boot.
     * Ownership (takeover) and policy are the durable facts; every apply path
     * re-checks DcpepReady/IbootReady/PanelPowered itself and caches when the
     * firmware epoch is down. */
    Device->BrightnessInterfaceEnabled =
        TakeoverActive && BrightnessV1Enabled;
    if (Device->BrightnessInterfaceEnabled)
        AppleDisplayBrightnessMarkPendingLocked(Device);
    Device->Started = TRUE;
    AppleDisplayInterfaceOpenAdmission(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayProbeSwapCompletion(Device);
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    {
        PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor =
            AppleDisplayCursorForDevice(Device);
        KIRQL OldIrql;

        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        if (Cursor != NULL && Cursor->Allocated &&
            Device->D589CompletionProven) {
            Cursor->CapabilityReady = TRUE;
            Cursor->AdmissionOpen = TRUE;
        }
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
#endif
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: started POST framebuffer pa=%llx "
               "%lux%lu pitch=%lu format=%u\n",
               Device->PostDisplayInfo.PhysicAddress.QuadPart,
               Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
               Device->PostDisplayInfo.Pitch, Device->PostDisplayInfo.ColorFormat);
    *NumberOfVideoPresentSources = APPLE_DISPLAY_VIDPN_SOURCE_COUNT;
    *NumberOfChildren = APPLE_DISPLAY_CHILD_COUNT;
    if (InterlockedCompareExchange(
            &Device->ChildConnectRundownCompleted, 0, 0) != 0) {
        ExReInitializeRundownProtection(&Device->ChildConnectRundown);
        (VOID)InterlockedExchange(
            &Device->ChildConnectRundownCompleted, 0);
    }
    /* Start CONNECTED, because QueryChildRelations reports
     * HpdAwarenessAlwaysConnected.
     *
     * These two have to agree and for a long time they did not. The deferred
     * announce (WAIT_INITIAL_QUERY -> TIMER_ARMED on the first
     * StatusConnection query -> ChildConnectTimerDpc ->
     * DxgkCbIndicateChildStatus) was written for HpdAwarenessInterruptible,
     * where dxgkrnl polls the child and that first query is guaranteed. Under
     * AlwaysConnected dxgkrnl is told the panel can never be absent, so it
     * need never ask -- and measured 2026-08-18 on 0.1.529 it never did:
     * AgxDiagChildConnectState stayed 1 (WAIT_INITIAL_QUERY) for the life of
     * the boot, AgxDiagChildConnected stayed 0 and AgxDiagMonitorAddSkipped
     * was 1. With no connected child there is no monitor and no desktop, so
     * LogonUI never handed off and the interactive session never started at
     * all -- disabling the GPU devnode made explorer.exe appear instantly.
     * That is a standoff, not a livelock: we waited for dxgkrnl, dxgkrnl had
     * been told it had nothing to wait for.
     *
     * The panel is soldered to the board, which is the whole justification for
     * AlwaysConnected, so CONNECTED is simply the truth at StartDevice. The
     * timer/DPC path is left intact: QueryChildStatus still arms it if a query
     * does arrive, and it is idempotent, so this does not resurrect the
     * 0.1.354 DMM livelock (that came from Interruptible + an unarmed timer,
     * not from being connected early). */
    (VOID)InterlockedExchange(&Device->ChildConnected, 1);
    (VOID)InterlockedExchange(
        &Device->ChildConnectLastStatus, (LONG)STATUS_SUCCESS);
    (VOID)InterlockedExchange(
        &Device->ChildConnectState,
        APPLE_DISPLAY_CHILD_CONNECT_CONNECTED);
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_COMPLETE, STATUS_SUCCESS, TRUE);
    if (!Device->EmbeddedSuppressNotifyDpc)
        AppleDisplayArmIsrRingInternal(Device, TRUE);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayStopDevice(_In_ const PVOID MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    NTSTATUS Status;

    if (Device == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    /* Close every path that can publish new device-backed ownership before
     * waiting for callbacks or inspecting the scanout list. The gate remains
     * closed after a retryable failure, so the set cannot refill underneath
     * the next StopDevice attempt. */
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayClosePresentCallback(Device);

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!IsListEmpty(&Device->ScanoutList)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: refusing StopDevice with mapped v2 "
                   "scanout surfaces\n");
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayPrepareFinalHandoffLocked(
        Device, FALSE, FALSE);
    if (!NT_SUCCESS(Status)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
    /* Do NOT black the panel on StopDevice.
     *
     * On a normal PC a stopping display miniport hands the head to Basic
     * Display, which keeps drawing. Nothing does that here: this is a unified
     * GPU-and-display miniport on ACPI\NTAS0024, and when it stops there is no
     * other driver bound to that node. So blanking the inherited framebuffer
     * does not hand the screen over, it destroys it -- the panel stays black
     * until something re-starts the devnode, which is exactly what a user sees
     * as "the display never came back".
     *
     * The inherited surface has already been restored for handoff just above,
     * so leaving it alone means the firmware keeps scanning the last frame the
     * desktop composed. A stale frame is strictly better than no frame: it is
     * the user's own desktop on their own machine, and the alternative is an
     * unusable screen.
     *
     * SourceVisible still goes false, because dxgkrnl must be told the source
     * is gone whether or not the pixels remain lit. */
    if (Device->FrameBuffer.base != NULL) {
        Device->SourceVisible = FALSE;
    }
    /* Handoff is complete. From this point a retry owns only idempotent
     * platform/DART release and must not reboot DCP or admit another DDI. */
    Device->BrightnessInterfaceEnabled = FALSE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);

    /* The final firmware quiesce above makes the FIFO finite. Close the ISR,
     * timer, DPC, and PASSIVE reader before releasing any MMIO or DART state. */
    Status = AppleDisplayStopAsyncConsumers(Device);
    if (!NT_SUCCESS(Status))
        return Status;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (NT_SUCCESS(Status)) {
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
        /* Publish offline state before dropping the mutex. Present and GPU
         * interface clients take the same lock, so none can race the MMIO
         * unmap below after observing Started=TRUE. */
        Device->Started = FALSE;
        Device->PostDisplayOwned = FALSE;
        Device->InheritedFallbackActive = FALSE;
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    AppleDisplayQuiesceChildConnect(Device);
    AppleDisplayUnmapFrameBuffer(Device);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayStopDeviceAndReleasePostDisplayOwnership(
    _In_ PVOID MiniportDeviceContext, _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    NTSTATUS Status;

    if (Device == NULL || DisplayInfo == NULL ||
        TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayClosePresentCallback(Device);

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!IsListEmpty(&Device->ScanoutList)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayPrepareFinalHandoffLocked(
        Device, TRUE, FALSE);
    if (!NT_SUCCESS(Status)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
    Device->BrightnessInterfaceEnabled = FALSE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);

    Status = AppleDisplayStopAsyncConsumers(Device);
    if (!NT_SUCCESS(Status))
        return Status;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (!NT_SUCCESS(Status)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
    asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    /* Hand back the inherited physical address, geometry, and format.  The
     * TargetId returned by AcquirePostDisplayOwnership is explicitly allowed
     * to be uninitialized at boot; WDDM requires this callback to publish the
     * active target passed by dxgkrnl instead. */
    /* A failed StartDevice can have already released its CPU mapping.  POST
     * ownership and the acquired display record remain valid independently
     * until this callback hands them back to dxgkrnl. */
    if (Device->PostDisplayOwned || Device->InheritedFallbackActive) {
        *DisplayInfo = Device->PostDisplayInfo;
        DisplayInfo->TargetId = TargetId;
        DisplayInfo->AcpiId = APPLE_DISPLAY_CHILD_UID;
    } else {
        /* The OS may call this DDI even when the driver never acquired POST
         * ownership.  Return a defined headless record, not stale storage. */
        RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
    }
    Device->PostDisplayOwned = FALSE;
    Device->InheritedFallbackActive = FALSE;
    Device->Started = FALSE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayQuiesceChildConnect(Device);
    AppleDisplayUnmapFrameBuffer(Device);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayRemoveDeviceCommon(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ BOOLEAN FreeStorage)
{
    if (Device != NULL) {
        NTSTATUS Status;
        LONG InterfaceReferences;

        if (KeGetCurrentIrql() != PASSIVE_LEVEL)
            return STATUS_INVALID_DEVICE_STATE;

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->ScanoutQuiescing = TRUE;
        AppleDisplayCursorCloseAdmissionLocked(Device);
        (VOID)AppleDisplayInterfaceCloseAdmission(Device);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayClosePresentCallback(Device);

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        InterfaceReferences = AppleDisplayInterfaceReferenceCount(Device);
        if (InterfaceReferences != 0) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: refusing RemoveDevice with %ld active "
                       "GPU interface references\n",
                       InterfaceReferences);
            return STATUS_DEVICE_BUSY;
        }
        if (!IsListEmpty(&Device->ScanoutList)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: refusing RemoveDevice with mapped v2 "
                       "scanout surfaces\n");
            return STATUS_DEVICE_BUSY;
        }
        Status = AppleDisplayPrepareFinalHandoffLocked(
            Device, FALSE, FALSE);
        if (!NT_SUCCESS(Status)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return Status;
        }
        Device->BrightnessInterfaceEnabled = FALSE;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);

        Status = AppleDisplayStopAsyncConsumers(Device);
        if (!NT_SUCCESS(Status))
            return Status;

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
        if (!NT_SUCCESS(Status)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return Status;
        }
        Device->Started = FALSE;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayQuiesceChildConnect(Device);
        AppleDisplayUnmapFrameBuffer(Device);
        if (!AppleDisplayReleaseAsyncOwner(Device))
            return STATUS_DEVICE_BUSY;
        if (FreeStorage) {
            ExFreePoolWithTag(Device, APPLE_DISPLAY_POOL_TAG);
        } else {
            RtlZeroMemory(Device, sizeof(*Device));
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayRemoveDevice(_In_ const PVOID MiniportDeviceContext)
{
    return AppleDisplayRemoveDeviceCommon(
        AppleDisplayFromContext(MiniportDeviceContext), TRUE);
}

/* ---- children / monitor ---- */

static NTSTATUS AppleDisplayQueryChildRelationsInner(
    _In_ const PVOID MiniportDeviceContext,
    _Inout_updates_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
    _In_ ULONG ChildRelationsSize)
{
    /* dxgkrnl passes an array sized NumberOfChildren + 1 (zero-terminated). */
    if (AppleDisplayFromContext((PVOID)MiniportDeviceContext) == NULL ||
        ChildRelations == NULL ||
        ChildRelationsSize <
            (APPLE_DISPLAY_CHILD_COUNT + 1) * sizeof(DXGK_CHILD_DESCRIPTOR)) {
        return STATUS_INVALID_PARAMETER;
    }

    /* The final descriptor is the required zero terminator.  Do not rely on
     * dxgkrnl having cleared caller-owned storage. */
    RtlZeroMemory(ChildRelations, ChildRelationsSize);
    ChildRelations[0].ChildDeviceType = TypeVideoOutput;
    /* The panel is physically fixed, but reporting AlwaysConnected forces
     * dxgkrnl to treat the child as live before the display mode manager has
     * settled, and DMM then livelocks re-running cofunc modality instead of
     * making the source visible.  Measured 0.1.354: IsSupportedVidPn x31,
     * EnumVidPnCofuncModality x28, CommitVidPn x1 SUCCEEDED, but
     * SetVidPnSourceVisibility x47 (on x2, off x45) with source_visible=0 and
     * "no present has entered the DDI at all since StartDevice" -- DWM rebuilt
     * its swapchain ~0.75x/s forever because the source was never visible.
     * Interruptible lets us withhold the connect until the initial child query
     * has been answered and then announce it once via DxgkCbIndicateChildStatus
     * (see the ChildConnect state machine), which is the sequence that settles
     * DMM. */
    /* RE-TESTING AlwaysConnected (0.1.404).
     *
     * The deferred-connect sequence above settles DMM, but on the AGX profile
     * it still ends with a desktop that never appears: dxgkrnl commits a
     * one-path VidPn, then calls SetVidPnSourceVisibility off x6 / on x0,
     * issues no flip, and no primary is ever created -- while the SAME display
     * code in the display-only profile reaches visibility on x4, 18 presents
     * and a lock screen on the panel.  The desktop is attached from the
     * children that are CONNECTED at enumeration time, and a child that
     * announces itself only afterwards may never trigger that attachment. */
    ChildRelations[0].ChildCapabilities.HpdAwareness =
        HpdAwarenessAlwaysConnected;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology =
        D3DKMDT_VOT_INTERNAL;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness =
        D3DKMDT_MOA_NONE;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    ChildRelations[0].AcpiUid = 0;
    ChildRelations[0].ChildUid = APPLE_DISPLAY_CHILD_UID;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayQueryChildStatusInner(_In_ const PVOID MiniportDeviceContext,
                                             _Inout_ PDXGK_CHILD_STATUS ChildStatus,
                                             _In_ BOOLEAN NonDestructiveOnly)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);

    UNREFERENCED_PARAMETER(NonDestructiveOnly);

    if (Device == NULL || ChildStatus == NULL ||
        ChildStatus->ChildUid != APPLE_DISPLAY_CHILD_UID) {
        return STATUS_INVALID_PARAMETER;
    }
    switch (ChildStatus->Type) {
    case StatusConnection: {
        LONG Connected;

        /* Arm the deferred announce exactly once, on the first connection
         * query after StartDevice.  This KeSetTimer call was missing entirely,
         * so ChildConnectTimerDpc -- which owns the only
         * DxgkCbIndicateChildStatus call in this driver -- could never run. */
        if (InterlockedCompareExchange(
                &Device->ChildConnectState,
                APPLE_DISPLAY_CHILD_CONNECT_TIMER_ARMED,
                APPLE_DISPLAY_CHILD_CONNECT_WAIT_INITIAL_QUERY) ==
            APPLE_DISPLAY_CHILD_CONNECT_WAIT_INITIAL_QUERY) {
            LARGE_INTEGER Due;

            Due.QuadPart = -(LONGLONG)APPLE_DISPLAY_CHILD_CONNECT_DELAY_100NS;
            (VOID)KeSetTimer(&Device->ChildConnectTimer, Due,
                             &Device->ChildConnectTimerDpc);
        }
        Connected = InterlockedCompareExchange(
            &Device->ChildConnected, 0, 0);

        /* Answer CONNECTED from the very first query: the panel is soldered to
         * the board and is never absent, so reporting it as disconnected is
         * false in the one direction that matters.  The deferred announce above
         * is left armed so the state machine and its telemetry still run. */
        (VOID)Connected;
        ChildStatus->HotPlug.Connected = TRUE;
        return STATUS_SUCCESS;
    }
    case StatusRotation:
        return STATUS_INVALID_PARAMETER; /* D3DKMDT_MOA_NONE */
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS AppleDisplayQueryDeviceDescriptorInner(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG ChildUid,
    _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    ULONG Remaining;

    if (Device == NULL || DeviceDescriptor == NULL ||
        ChildUid != APPLE_DISPLAY_CHILD_UID ||
        DeviceDescriptor->DescriptorBuffer == NULL ||
        DeviceDescriptor->DescriptorLength == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    /* One EDID block; no extensions (byte 126 == 0, host-tested). */
    if (DeviceDescriptor->DescriptorOffset >= ASI_DISP_EDID_SIZE) {
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    Remaining = ASI_DISP_EDID_SIZE - DeviceDescriptor->DescriptorOffset;
    if (Remaining > DeviceDescriptor->DescriptorLength) {
        Remaining = DeviceDescriptor->DescriptorLength;
    }
    RtlCopyMemory(DeviceDescriptor->DescriptorBuffer,
                  Device->Edid + DeviceDescriptor->DescriptorOffset, Remaining);
    DeviceDescriptor->DescriptorLength = Remaining;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

/* ---- adapter info ---- */

static NTSTATUS AppleDisplayQueryAdapterInfo(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);

    if (Device == NULL || pQueryAdapterInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (pQueryAdapterInfo->Type) {
    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS *Caps = (DXGK_DRIVERCAPS *)pQueryAdapterInfo->pOutputData;

        if (Caps == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        if (pQueryAdapterInfo->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        RtlZeroMemory(Caps, sizeof(*Caps));
        Caps->WDDMVersion = DXGKDDI_WDDMv1_2;
        Caps->HighestAcceptableAddress.QuadPart = -1;
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
        KIRQL OldIrql;

        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        {
            PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor =
                AppleDisplayCursorForDevice(Device);

            if (Cursor != NULL && Cursor->Allocated &&
                Cursor->CapabilityReady && Cursor->AdmissionOpen) {
                Caps->MaxPointerWidth = ASI_DISP_CURSOR_MAX_WIDTH;
                Caps->MaxPointerHeight = ASI_DISP_CURSOR_MAX_HEIGHT;
                Caps->PointerCaps.Color = 1;
            }
        }
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
#endif
        Caps->SupportNonVGA = TRUE; /* no VGA on this platform, ever */
        /* SupportSmoothRotation=TRUE restored in 0.1.190 (matches viogpu and the
         * converging 0.1.178/179).  0.1.188 set it FALSE on the theory it seeded
         * the path's Offset0; hardware refuted that -- the NO_PIVOT enum default
         * stayed 0x11, and FALSE instead created a driver-says-no-rotation vs
         * path-has-rotation contradiction that made DMM re-enumerate 25x harder.
         * dxgkrnl seeds Offset0 from its own WDDM-2.0 default regardless; we clear
         * it with the Identity pfnUpdatePathSupportInfo call, which is now safe
         * because the child-connection deferral keeps the path non-live during
         * that call. */
        Caps->SupportSmoothRotation = TRUE;
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* ---- VidPN: one source, one target, one mode ---- */

static ULONG AppleDisplayGcdUlong(ULONG A, ULONG B)
{
    while (B != 0u) {
        ULONG Remainder = A % B;

        A = B;
        B = Remainder;
    }
    return A;
}

static VOID AppleDisplayFillSignalInfo(const PAPPLE_DISPLAY_DEVICE Device,
                                       D3DKMDT_VIDEO_SIGNAL_INFO *Signal)
{
    const struct asi_disp_timing *T = &Device->NativeTiming;
    ULONGLONG pixelRate;
    ULONG htotal;
    ULONG vtotal;
    ULONG hsyncNumerator;
    ULONG hsyncDenominator;
    ULONG vsyncNumerator;
    ULONG vsyncDenominator;
    ULONG divisor;

    /* Publish the fixed DCP raster as the sole driver-origin target signal.
     * DMM pairs
     * target modes with monitor modes during BML functionalization.  A former
     * synthetic zero-blanking target had the right active geometry but did not
     * match monitor.sys's authoritative preferred EDID mode, leaving the only
     * target associated with a nonpreferred monitor mode and repeatedly
     * exhausting BML's candidate search. NativeTiming retains Mu's proven
     * reduced-blanking geometry while the driver-origin pixel rate is the exact
     * fixed 60/120 product. The EDID remains its byte-exact 60 Hz compatibility
     * block and RecommendMonitorModes supplies this identical driver signal.
     * Reduce both frequency ratios to canonical form. No hardware is programmed
     * from this description; DCP already owns this raster. */
    RtlZeroMemory(Signal, sizeof(*Signal));
    htotal = (ULONG)T->hactive + (ULONG)T->hblank;
    vtotal = (ULONG)T->vactive + (ULONG)T->vblank;
    /* Preserve the proven 60 Hz fallback byte-for-byte with monitor.sys's EDID
     * mode. The opt-in 120 driver-origin mode has no EDID representation, so
     * publish an internally exact raster whose ratio reduces to 120/1. */
    pixelRate = Device->ActiveRefreshHz == ASI_DISP_J414S_REFRESH_HZ
                    ? (ULONGLONG)htotal * vtotal *
                          ASI_DISP_J414S_REFRESH_HZ
                    : (ULONGLONG)T->pclk_10khz * 10000ull;
    hsyncNumerator = (ULONG)pixelRate;
    hsyncDenominator = htotal;
    divisor = AppleDisplayGcdUlong(hsyncNumerator, hsyncDenominator);
    hsyncNumerator /= divisor;
    hsyncDenominator /= divisor;
    vsyncNumerator = (ULONG)pixelRate;
    vsyncDenominator = htotal * vtotal;
    divisor = AppleDisplayGcdUlong(vsyncNumerator, vsyncDenominator);
    vsyncNumerator /= divisor;
    vsyncDenominator /= divisor;

    Signal->VideoStandard = D3DKMDT_VSS_OTHER;
    Signal->TotalSize.cx = (LONG)htotal;
    Signal->TotalSize.cy = (LONG)vtotal;
    Signal->ActiveSize.cx = (LONG)T->hactive;
    Signal->ActiveSize.cy = (LONG)T->vactive;
    Signal->VSyncFreq.Numerator = vsyncNumerator;
    Signal->VSyncFreq.Denominator = vsyncDenominator;
    Signal->HSyncFreq.Numerator = hsyncNumerator;
    Signal->HSyncFreq.Denominator = hsyncDenominator;
    Signal->PixelRate = pixelRate;
    Signal->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static BOOLEAN AppleDisplaySourceModeMatches(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_SOURCE_MODE *Mode)
{
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *Format;

    if (Mode == NULL || Mode->Type != D3DKMDT_RMT_GRAPHICS) {
        return FALSE;
    }
    Format = &Mode->Format.Graphics;
    /* DMM owns the constraining mode set and can canonicalize the pixel format
     * and color basis independently.  In particular, the live WDDM 2.0 CCD
     * solver supplies A8R8G8B8/sRGB and X8R8G8B8/scRGB representations even
     * though the driver's seed set uses A8/scRGB and X8/sRGB.  Both channel
     * layouts and both RGB bases are realizable by this byte-preserving
     * scanout path, so rejecting those DMM-owned cross-products makes every
     * five-pivot round replace both mode sets and prevents BML convergence.
     *
     * UNINITIALIZED is the legal undetermined color-basis representation.
     * Likewise, DMM may leave Stride zero or choose a larger CPU-copy pitch;
     * neither changes the color/rendering modality. */
    return Format->PrimSurfSize.cx == Device->FrameBuffer.width &&
           Format->PrimSurfSize.cy == Device->FrameBuffer.height &&
           Format->VisibleRegionSize.cx == Device->FrameBuffer.width &&
           Format->VisibleRegionSize.cy == Device->FrameBuffer.height &&
           (Format->Stride == 0 ||
            Format->Stride >= Device->FrameBuffer.width * 4) &&
           (Format->PixelFormat == D3DDDIFMT_A8R8G8B8 ||
            Format->PixelFormat == D3DDDIFMT_X8R8G8B8) &&
           (Format->ColorBasis == D3DKMDT_CB_SCRGB ||
            Format->ColorBasis == D3DKMDT_CB_SRGB ||
            Format->ColorBasis == D3DKMDT_CB_UNINITIALIZED) &&
           Format->PixelValueAccessMode == D3DKMDT_PVAM_DIRECT;
}

static BOOLEAN AppleDisplaySignalInfosEqual(
    const D3DKMDT_VIDEO_SIGNAL_INFO *Signal,
    const D3DKMDT_VIDEO_SIGNAL_INFO *Expected)
{
    return Signal->VideoStandard == Expected->VideoStandard &&
           Signal->TotalSize.cx == Expected->TotalSize.cx &&
           Signal->TotalSize.cy == Expected->TotalSize.cy &&
           Signal->ActiveSize.cx == Expected->ActiveSize.cx &&
           Signal->ActiveSize.cy == Expected->ActiveSize.cy &&
           Signal->VSyncFreq.Numerator == Expected->VSyncFreq.Numerator &&
           Signal->VSyncFreq.Denominator == Expected->VSyncFreq.Denominator &&
           Signal->HSyncFreq.Numerator == Expected->HSyncFreq.Numerator &&
           Signal->HSyncFreq.Denominator == Expected->HSyncFreq.Denominator &&
           Signal->PixelRate == Expected->PixelRate &&
           Signal->ScanLineOrdering == Expected->ScanLineOrdering;
}

/* Census of the monitor source mode set as monitor.sys actually built it,
 * taken at the only moment the driver holds its handle.  Captures the set
 * size, how many member signals equal our published target signal, and the
 * preferred mode's canonical field encoding -- the representation dxgkrnl
 * pairs against, which no amount of publishing on our side can reveal. */
static VOID AppleDisplayDiagCensusMonitorModes(
    _In_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const DXGK_MONITORSOURCEMODESET_INTERFACE *Interface,
    _In_ D3DKMDT_HMONITORSOURCEMODESET hModeSet)
{
    D3DKMDT_VIDEO_SIGNAL_INFO Ours;
    const D3DKMDT_MONITOR_SOURCE_MODE *Mode = NULL;
    const D3DKMDT_MONITOR_SOURCE_MODE *Preferred = NULL;
    SIZE_T NumModes = 0;
    ULONG MatchCount = 0;
    NTSTATUS Status;

    AppleDisplayFillSignalInfo(Device, &Ours);
    if (NT_SUCCESS(Interface->pfnGetNumModes(hModeSet, &NumModes))) {
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorModeCount",
                                   (ULONG)NumModes, FALSE);
    }
    for (Status = Interface->pfnAcquireFirstModeInfo(hModeSet, &Mode);
         Status == STATUS_SUCCESS && Mode != NULL;) {
        const D3DKMDT_MONITOR_SOURCE_MODE *Next = NULL;

        if (AppleDisplaySignalInfosEqual(&Mode->VideoSignalInfo, &Ours)) {
            MatchCount++;
        }
        Status = Interface->pfnAcquireNextModeInfo(hModeSet, Mode, &Next);
        (VOID)Interface->pfnReleaseModeInfo(hModeSet, Mode);
        Mode = Next;
    }
    AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorMatchCount",
                               MatchCount, FALSE);
    Status = Interface->pfnAcquirePreferredModeInfo(hModeSet, &Preferred);
    AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefAcquireStatus",
                               (ULONG)Status, !NT_SUCCESS(Status));
    if (NT_SUCCESS(Status) && Preferred != NULL) {
        const D3DKMDT_VIDEO_SIGNAL_INFO *S = &Preferred->VideoSignalInfo;

        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefVideoStandard",
                                   (ULONG)S->VideoStandard, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefTotalCx",
                                   (ULONG)S->TotalSize.cx, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefTotalCy",
                                   (ULONG)S->TotalSize.cy, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefActiveCx",
                                   (ULONG)S->ActiveSize.cx, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefActiveCy",
                                   (ULONG)S->ActiveSize.cy, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefVSyncNum",
                                   S->VSyncFreq.Numerator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefVSyncDen",
                                   S->VSyncFreq.Denominator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefHSyncNum",
                                   S->HSyncFreq.Numerator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefHSyncDen",
                                   S->HSyncFreq.Denominator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefPixelRate",
                                   (ULONG)S->PixelRate, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonPrefScanLine",
                                   (ULONG)S->ScanLineOrdering, TRUE);
        (VOID)Interface->pfnReleaseModeInfo(hModeSet, Preferred);
    }
}

/* Diagnostic-only reconstruction of the legacy BasicDisplay target shape.
 * Full WDDM2 rejects this shape at pfnAddMode, so it must never participate in
 * target-mode validation or cofunctional publication. */
static VOID AppleDisplayFillNotSpecifiedSignalInfo(
    const PAPPLE_DISPLAY_DEVICE Device, D3DKMDT_VIDEO_SIGNAL_INFO *Signal)
{
    const struct asi_disp_timing *T = &Device->NativeTiming;

    RtlZeroMemory(Signal, sizeof(*Signal));
    Signal->VideoStandard = D3DKMDT_VSS_OTHER;
    Signal->TotalSize.cx = (LONG)D3DKMDT_DIMENSION_NOTSPECIFIED;
    Signal->TotalSize.cy = (LONG)D3DKMDT_DIMENSION_NOTSPECIFIED;
    Signal->ActiveSize.cx = (LONG)T->hactive;
    Signal->ActiveSize.cy = (LONG)T->vactive;
    Signal->VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Signal->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static BOOLEAN AppleDisplayTargetModeMatches(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_TARGET_MODE *Mode)
{
    D3DKMDT_VIDEO_SIGNAL_INFO Expected;

    if (Mode == NULL) {
        return FALSE;
    }
    /* The driver cannot add the legacy NOTSPECIFIED signal through pfnAddMode
     * on this WDDM2 path, but DMM can and does supply that representation in a
     * constraining mode set.  It describes the same fixed panel active area
     * and leaves timing selection to the already-running DCP raster.  Treat it
     * as a valid DMM-owned constraint so a nonempty compatible set is kept;
     * AppleDisplayAddSingleTargetMode still publishes only the fully specified
     * driver-origin signal when the set is genuinely empty. */
    AppleDisplayFillSignalInfo(Device, &Expected);
    if (AppleDisplaySignalInfosEqual(&Mode->VideoSignalInfo, &Expected)) {
        return TRUE;
    }
    AppleDisplayFillNotSpecifiedSignalInfo(Device, &Expected);
    return AppleDisplaySignalInfosEqual(&Mode->VideoSignalInfo, &Expected);
}

static VOID AppleDisplayPackSourceModeFields(
    _In_ const D3DKMDT_VIDPN_SOURCE_MODE *Mode,
    _Out_ struct apple_display_source_mode_fields_v1 *Fields)
{
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *Format;

    RtlZeroMemory(Fields, sizeof(*Fields));
    Fields->id = (uint32_t)Mode->Id;
    Fields->type = (uint32_t)Mode->Type;
    if (Mode->Type != D3DKMDT_RMT_GRAPHICS) {
        return;
    }
    Format = &Mode->Format.Graphics;
    Fields->primary_cx = (uint32_t)Format->PrimSurfSize.cx;
    Fields->primary_cy = (uint32_t)Format->PrimSurfSize.cy;
    Fields->visible_cx = (uint32_t)Format->VisibleRegionSize.cx;
    Fields->visible_cy = (uint32_t)Format->VisibleRegionSize.cy;
    Fields->stride = (uint32_t)Format->Stride;
    Fields->pixel_format = (uint32_t)Format->PixelFormat;
    Fields->color_basis = (uint32_t)Format->ColorBasis;
    Fields->access_mode = (uint32_t)Format->PixelValueAccessMode;
}

static VOID AppleDisplayPackTargetModeFields(
    _In_ const D3DKMDT_VIDPN_TARGET_MODE *Mode,
    _Out_ struct apple_display_target_mode_fields_v1 *Fields)
{
    const D3DKMDT_VIDEO_SIGNAL_INFO *Signal = &Mode->VideoSignalInfo;
    uint64_t PixelRate = (uint64_t)Signal->PixelRate;

    Fields->id = (uint32_t)Mode->Id;
    Fields->video_standard = (uint32_t)Signal->VideoStandard;
    Fields->total_cx = (uint32_t)Signal->TotalSize.cx;
    Fields->total_cy = (uint32_t)Signal->TotalSize.cy;
    Fields->active_cx = (uint32_t)Signal->ActiveSize.cx;
    Fields->active_cy = (uint32_t)Signal->ActiveSize.cy;
    Fields->vsync_numerator = (uint32_t)Signal->VSyncFreq.Numerator;
    Fields->vsync_denominator = (uint32_t)Signal->VSyncFreq.Denominator;
    Fields->hsync_numerator = (uint32_t)Signal->HSyncFreq.Numerator;
    Fields->hsync_denominator = (uint32_t)Signal->HSyncFreq.Denominator;
    Fields->pixel_rate_low = (uint32_t)PixelRate;
    Fields->pixel_rate_high = (uint32_t)(PixelRate >> 32);
    Fields->scanline_ordering =
        (uint32_t)Signal->AdditionalSignalInfo.ScanLineOrdering;
    Fields->vsync_divider =
        (uint32_t)Signal->AdditionalSignalInfo.VSyncFreqDivider;
    Fields->signal_reserved =
        (uint32_t)Signal->AdditionalSignalInfo.Reserved;
    Fields->additional_signal_info_value =
        Fields->scanline_ordering |
        (Fields->vsync_divider << 3) |
        (Fields->signal_reserved << 9);
    Fields->preference = (uint32_t)Mode->Preference;
}

static VOID AppleDisplayPackSignalFields(
    _In_ const D3DKMDT_VIDEO_SIGNAL_INFO *Signal,
    _Out_ struct apple_display_target_mode_fields_v1 *Fields)
{
    D3DKMDT_VIDPN_TARGET_MODE Mode;

    RtlZeroMemory(&Mode, sizeof(Mode));
    Mode.VideoSignalInfo = *Signal;
    AppleDisplayPackTargetModeFields(&Mode, Fields);
}

static VOID AppleDisplayInitializeSourceModeCensus(
    _Out_ struct apple_display_source_mode_census_v1 *Census)
{
    RtlZeroMemory(Census, sizeof(*Census));
    Census->signature = APPLE_DISPLAY_SOURCE_MODE_CENSUS_SIGNATURE;
    Census->version = APPLE_DISPLAY_MODE_SET_CENSUS_VERSION;
    Census->size = (uint32_t)sizeof(*Census);
}

static VOID AppleDisplayInitializeTargetModeCensus(
    _Out_ struct apple_display_target_mode_census_v1 *Census)
{
    RtlZeroMemory(Census, sizeof(*Census));
    Census->signature = APPLE_DISPLAY_TARGET_MODE_CENSUS_SIGNATURE;
    Census->version = APPLE_DISPLAY_MODE_SET_CENSUS_VERSION;
    Census->size = (uint32_t)sizeof(*Census);
}

static VOID AppleDisplayRecordSourceModeCensus(
    _Inout_ struct apple_display_source_mode_census_v1 *Census,
    _In_ const struct apple_display_source_mode_fields_v1 *Fields,
    _In_ const struct apple_display_source_mode_expectation_v1 *Expected,
    _In_ BOOLEAN Matches)
{
    uint32_t Mismatch =
        apple_display_source_mode_mismatch_v1(Fields, Expected);

    Census->total_modes++;
    if (Matches) {
        Census->matched_modes++;
        return;
    }
    Census->rejected_modes++;
    Census->rejected_mismatch_mask_or |= Mismatch;
    if (Census->rejected_modes != 1) {
        return;
    }
    Census->first_rejected_mismatch_mask = Mismatch;
    Census->first_rejected_id = Fields->id;
    Census->first_rejected_type = Fields->type;
    Census->first_rejected_primary_cx = Fields->primary_cx;
    Census->first_rejected_primary_cy = Fields->primary_cy;
    Census->first_rejected_visible_cx = Fields->visible_cx;
    Census->first_rejected_visible_cy = Fields->visible_cy;
    Census->first_rejected_stride = Fields->stride;
    Census->first_rejected_pixel_format = Fields->pixel_format;
    Census->first_rejected_color_basis = Fields->color_basis;
    Census->first_rejected_access_mode = Fields->access_mode;
}

static VOID AppleDisplayRecordTargetModeCensus(
    _Inout_ struct apple_display_target_mode_census_v1 *Census,
    _In_ const struct apple_display_target_mode_fields_v1 *Fields,
    _In_ const struct apple_display_target_mode_fields_v1 *Exact,
    _In_ const struct apple_display_target_mode_fields_v1 *Legacy,
    _In_ BOOLEAN Matches)
{
    uint32_t ExactMismatch =
        apple_display_target_mode_mismatch_v1(Fields, Exact);
    uint32_t LegacyMismatch =
        apple_display_target_mode_mismatch_v1(Fields, Legacy);

    Census->total_modes++;
    if (Matches) {
        Census->matched_modes++;
        return;
    }
    Census->rejected_modes++;
    Census->rejected_exact_mismatch_mask_or |= ExactMismatch;
    Census->rejected_legacy_mismatch_mask_or |= LegacyMismatch;
    if (Census->rejected_modes != 1) {
        return;
    }
    Census->first_rejected_exact_mismatch_mask = ExactMismatch;
    Census->first_rejected_legacy_mismatch_mask = LegacyMismatch;
    Census->first_rejected_id = Fields->id;
    Census->first_rejected_video_standard = Fields->video_standard;
    Census->first_rejected_total_cx = Fields->total_cx;
    Census->first_rejected_total_cy = Fields->total_cy;
    Census->first_rejected_active_cx = Fields->active_cx;
    Census->first_rejected_active_cy = Fields->active_cy;
    Census->first_rejected_vsync_numerator = Fields->vsync_numerator;
    Census->first_rejected_vsync_denominator = Fields->vsync_denominator;
    Census->first_rejected_hsync_numerator = Fields->hsync_numerator;
    Census->first_rejected_hsync_denominator = Fields->hsync_denominator;
    Census->first_rejected_pixel_rate_low = Fields->pixel_rate_low;
    Census->first_rejected_pixel_rate_high = Fields->pixel_rate_high;
    Census->first_rejected_additional_signal_info_value =
        Fields->additional_signal_info_value;
    Census->first_rejected_scanline_ordering = Fields->scanline_ordering;
    Census->first_rejected_vsync_divider = Fields->vsync_divider;
    Census->first_rejected_signal_reserved = Fields->signal_reserved;
    Census->first_rejected_preference = Fields->preference;
}

static VOID AppleDisplayPublishSourceModeCensus(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct apple_display_source_mode_census_v1 *Census)
{
    NTSTATUS Status;

    if (Census->rejected_modes == 0 ||
        InterlockedCompareExchange(
            &AppleDisplaySourceModeCensusPublished, 1, 0) != 0) {
        return;
    }
    Status = AppleDisplayWriteDiagBinary(
        Device, APPLE_DISPLAY_SOURCE_MODE_CENSUS_VALUE, Census,
        (ULONG)sizeof(*Census), TRUE);
    if (!NT_SUCCESS(Status)) {
        (VOID)InterlockedExchange(&AppleDisplaySourceModeCensusPublished, 0);
    }
}

static VOID AppleDisplayPublishTargetModeCensus(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct apple_display_target_mode_census_v1 *Census)
{
    NTSTATUS Status;

    if (Census->rejected_modes == 0 ||
        InterlockedCompareExchange(
            &AppleDisplayTargetModeCensusPublished, 1, 0) != 0) {
        return;
    }
    Status = AppleDisplayWriteDiagBinary(
        Device, APPLE_DISPLAY_TARGET_MODE_CENSUS_VALUE, Census,
        (ULONG)sizeof(*Census), TRUE);
    if (!NT_SUCCESS(Status)) {
        (VOID)InterlockedExchange(&AppleDisplayTargetModeCensusPublished, 0);
    }
}

static NTSTATUS AppleDisplayValidatePath(
    const D3DKMDT_VIDPN_PRESENT_PATH *Path, BOOLEAN AllowUnpinned)
{
    BOOLEAN ScalingOk;
    BOOLEAN RotationOk;

    if (Path == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Path->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    }
    if (Path->VidPnTargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    }
    /* KMDOD has no programmable LUT.  UpdateActiveVidPnPresentPath is still
     * mandatory, but it must reject rather than silently ignore a nondefault
     * gamma ramp. */
    if (Path->GammaRamp.Type != D3DDDI_GAMMARAMP_DEFAULT) {
        return STATUS_GRAPHICS_GAMMA_RAMP_NOT_SUPPORTED;
    }
    if (Path->VidPnTargetColorBasis != D3DKMDT_CB_SCRGB &&
        Path->VidPnTargetColorBasis != D3DKMDT_CB_UNINITIALIZED) {
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    ScalingOk = Path->ContentTransformation.Scaling == D3DKMDT_VPPS_IDENTITY ||
                Path->ContentTransformation.Scaling == D3DKMDT_VPPS_CENTERED ||
                Path->ContentTransformation.Scaling == D3DKMDT_VPPS_NOTSPECIFIED ||
                Path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNINITIALIZED ||
                (AllowUnpinned && Path->ContentTransformation.Scaling ==
                                      D3DKMDT_VPPS_UNPINNED);
    /* Identity only, matching the RotationSupport the cofunctional
     * enumeration advertises.  Accepting Rotate90/270 here while never
     * publishing a transposed source mode told DMM rotated VidPNs were
     * supported when no mode set could ever realize them. */
    RotationOk = Path->ContentTransformation.Rotation == D3DKMDT_VPPR_IDENTITY ||
                 Path->ContentTransformation.Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
                 Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNINITIALIZED ||
                 (AllowUnpinned && Path->ContentTransformation.Rotation ==
                                       D3DKMDT_VPPR_UNPINNED);
    return ScalingOk && RotationOk
               ? STATUS_SUCCESS
               : STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
}

static BOOLEAN AppleDisplayPathMatches(
    const D3DKMDT_VIDPN_PRESENT_PATH *Path, BOOLEAN AllowUnpinned)
{
    return NT_SUCCESS(AppleDisplayValidatePath(Path, AllowUnpinned));
}

static enum asi_disp_rotation AppleDisplayCoreRotation(
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation)
{
    switch (Rotation) {
    case D3DKMDT_VPPR_ROTATE90:
        return ASI_DISP_ROTATE_90;
    case D3DKMDT_VPPR_ROTATE180:
        return ASI_DISP_ROTATE_180;
    case D3DKMDT_VPPR_ROTATE270:
        return ASI_DISP_ROTATE_270;
    default:
        return ASI_DISP_ROTATE_IDENTITY;
    }
}

static NTSTATUS AppleDisplayPinnedModesMatch(
    const PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPN_INTERFACE *VidPnInterface, D3DKMDT_HVIDPN VidPn,
    BOOLEAN *Matches, BOOLEAN *BothPinned)
{
    D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceInterface = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *SourceMode = NULL;
    D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetInterface = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *TargetMode = NULL;
    BOOLEAN HadSourcePin = FALSE;
    BOOLEAN HadTargetPin = FALSE;
    NTSTATUS Status;
    NTSTATUS ReleaseStatus;

    if (Matches == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Matches = FALSE;
    if (BothPinned != NULL) {
        *BothPinned = FALSE;
    }

    Status = VidPnInterface->pfnAcquireSourceModeSet(
        VidPn, APPLE_DISPLAY_VIDPN_SOURCE_ID, &hSourceModeSet,
        &SourceInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = SourceInterface->pfnAcquirePinnedModeInfo(hSourceModeSet,
                                                       &SourceMode);
    HadSourcePin = (BOOLEAN)(NT_SUCCESS(Status) && SourceMode != NULL);
    if (NT_SUCCESS(Status) && SourceMode != NULL) {
        /* dxgkrnl's DESIRED pinned source mode: 1 = ours, 2 = foreign.
         * Written only when a pinned mode exists, so a later unpinned
         * probe never erases the evidence. */
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagDesiredSrcPinned",
            AppleDisplaySourceModeMatches(Device, SourceMode) ? 1u : 2u,
            FALSE);
    }
    if (NT_SUCCESS(Status) && SourceMode != NULL &&
        !AppleDisplaySourceModeMatches(Device, SourceMode)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (SourceMode != NULL) {
        ReleaseStatus = SourceInterface->pfnReleaseModeInfo(hSourceModeSet,
                                                            SourceMode);
        if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
            Status = ReleaseStatus;
        }
    }
    ReleaseStatus = VidPnInterface->pfnReleaseSourceModeSet(VidPn,
                                                            hSourceModeSet);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
    if (Status == STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = VidPnInterface->pfnAcquireTargetModeSet(
        VidPn, APPLE_DISPLAY_VIDPN_TARGET_ID, &hTargetModeSet,
        &TargetInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = TargetInterface->pfnAcquirePinnedModeInfo(hTargetModeSet,
                                                       &TargetMode);
    HadTargetPin = (BOOLEAN)(NT_SUCCESS(Status) && TargetMode != NULL);
    if (NT_SUCCESS(Status) && TargetMode != NULL) {
        /* dxgkrnl's DESIRED pinned target mode -- the strongest available
         * probe of a stale CCD-database restore.  Shape: 1 = our explicit
         * signal, 2 = the legacy NOTSPECIFIED shape (a mode this driver
         * can no longer publish through pfnAddMode), 3 = foreign.  The raw
         * fields identify exactly what dxgkrnl wants pinned. */
        const D3DKMDT_VIDEO_SIGNAL_INFO *S = &TargetMode->VideoSignalInfo;
        D3DKMDT_VIDEO_SIGNAL_INFO Expected;
        ULONG Shape;

        AppleDisplayFillSignalInfo(Device, &Expected);
        if (AppleDisplaySignalInfosEqual(S, &Expected)) {
            Shape = 1u;
        } else {
            AppleDisplayFillNotSpecifiedSignalInfo(Device, &Expected);
            Shape = AppleDisplaySignalInfosEqual(S, &Expected) ? 2u : 3u;
        }
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtPinned",
                                   Shape, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtTotalCx",
                                   (ULONG)S->TotalSize.cx, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtTotalCy",
                                   (ULONG)S->TotalSize.cy, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtActiveCx",
                                   (ULONG)S->ActiveSize.cx, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtActiveCy",
                                   (ULONG)S->ActiveSize.cy, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtVSyncNum",
                                   S->VSyncFreq.Numerator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtVSyncDen",
                                   S->VSyncFreq.Denominator, FALSE);
        AppleDisplayWriteDiagValue(Device, L"AgxDiagDesiredTgtPixelRate",
                                   (ULONG)S->PixelRate, TRUE);
    }
    if (NT_SUCCESS(Status) && TargetMode != NULL &&
        !AppleDisplayTargetModeMatches(Device, TargetMode)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
    }
    if (TargetMode != NULL) {
        ReleaseStatus = TargetInterface->pfnReleaseModeInfo(hTargetModeSet,
                                                            TargetMode);
        if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
            Status = ReleaseStatus;
        }
    }
    ReleaseStatus = VidPnInterface->pfnReleaseTargetModeSet(VidPn,
                                                            hTargetModeSet);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
    if (Status == STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    *Matches = TRUE;
    /* Fully pinned iff BOTH a source and a target pinned mode were present (and,
     * since we reached here, both matched ours).  A topology-only or half-pinned
     * probe VidPn is NOT fully pinned even though *Matches is vacuously TRUE --
     * the IsSupportedVidPn seamless-commit gate must only fire on the fully
     * pinned boot VidPn. */
    if (BothPinned != NULL) {
        *BothPinned = (BOOLEAN)(HadSourcePin && HadTargetPin);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayIsSupportedVidPnInner(
    _In_ const HANDLE hAdapter, _Inout_ DXGKARG_ISSUPPORTEDVIDPN *pIsSupportedVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_VIDPN_INTERFACE *VidPnInterface;
    D3DKMDT_HVIDPNTOPOLOGY hTopology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface;
    SIZE_T NumPaths;
    NTSTATUS Status;

    if (Device == NULL || pIsSupportedVidPn == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    pIsSupportedVidPn->IsVidPnSupported = FALSE;
    if (pIsSupportedVidPn->hDesiredVidPn == 0) {
        /* The null VidPN (display off) is always supported. */
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }

    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        pIsSupportedVidPn->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = VidPnInterface->pfnGetTopology(pIsSupportedVidPn->hDesiredVidPn,
                                            &hTopology, &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = TopologyInterface->pfnGetNumPaths(hTopology, &NumPaths);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NumPaths == 0) {
        pIsSupportedVidPn->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    if (NumPaths == 1) {
        const D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
        BOOLEAN ModesMatch = FALSE;
        BOOLEAN BothPinned = FALSE;

        Status = TopologyInterface->pfnAcquireFirstPathInfo(hTopology, &Path);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        pIsSupportedVidPn->IsVidPnSupported =
            AppleDisplayPathMatches(Path, TRUE);
        Status = TopologyInterface->pfnReleasePathInfo(hTopology, Path);
        if (!NT_SUCCESS(Status)) {
            pIsSupportedVidPn->IsVidPnSupported = FALSE;
            return Status;
        }
        if (pIsSupportedVidPn->IsVidPnSupported) {
            Status = AppleDisplayPinnedModesMatch(
                Device, VidPnInterface, pIsSupportedVidPn->hDesiredVidPn,
                &ModesMatch, &BothPinned);
            if (!NT_SUCCESS(Status)) {
                pIsSupportedVidPn->IsVidPnSupported = FALSE;
                return Status;
            }
            pIsSupportedVidPn->IsVidPnSupported = ModesMatch;
        }

        (void)BothPinned;

        /* 0.1.207: the 0.1.201-0.1.206 IsSupportedVidPn "refuse the boot VidPn"
         * gate is REMOVED.  Its whole purpose was to force cofunc-first so our
         * rotation NARROWING (which CLEARED Offset0) would land non-live.  We no
         * longer clear Offset0 -- we report the correct realizable mask 0x11
         * (Identity|Offset0) which is BENIGN on a live path AND committable -- so
         * seamless-commit is fine and the refusal is obsolete (it was, in fact,
         * what blocked the commit -> the 0.1.204 black).  Answer IsSupportedVidPn
         * naturally now. */
    }
    return STATUS_SUCCESS;
}

/* Defined below; RecommendFunctionalVidPn builds and pins the native VidPN from
 * the same source and target modes the cofunctional enumeration publishes. */
static NTSTATUS AppleDisplayAddSourceModes(
    const PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet);
static NTSTATUS AppleDisplayAddSingleTargetMode(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet);
static NTSTATUS AppleDisplaySourceModeSetNeedsRebuild(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet,
    BOOLEAN *NeedsRebuild);
static NTSTATUS AppleDisplayTargetModeSetNeedsRebuild(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet,
    BOOLEAN *NeedsRebuild);
static BOOLEAN AppleDisplaySourceModeSetWasConsumed(NTSTATUS Status);
static BOOLEAN AppleDisplayTargetModeSetWasConsumed(NTSTATUS Status);

/* 0.1.193 experiment gate: NO_RECOMMENDED was REFUTED on hardware (0.1.193 still
 * bugchecked 0x113 -- denying the recommendation did NOT stop the boot-commit,
     * confirming the live-path binding comes from DMM pinning a native mode, not
 * RecommendFunctionalVidPn).  Back to 0 = build+pin (the stable path). */
static volatile LONG AppleDisplayRecommendNoFunctionalVidPn = 0;

static NTSTATUS AppleDisplayRecommendFunctionalVidPn(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_RECOMMENDFUNCTIONALVIDPN *const pRecommendFunctionalVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    D3DKMDT_HVIDPN hVidPn;
    const DXGK_VIDPN_INTERFACE *VidPnInterface = NULL;
    D3DKMDT_HVIDPNTOPOLOGY hTopology = 0;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface = NULL;
    D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
    D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface = NULL;
    D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *AddedSource = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *AddedTarget = NULL;
    D3DKMDT_VIDEO_PRESENT_SOURCE_MODE_ID SourceModeId;
    D3DKMDT_VIDEO_PRESENT_TARGET_MODE_ID TargetModeId;
    BOOLEAN sourceSetOwned = FALSE;
    BOOLEAN targetSetOwned = FALSE;
    NTSTATUS Status;

    if (Device == NULL || pRecommendFunctionalVidPn == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    hVidPn = pRecommendFunctionalVidPn->hRecommendedFunctionalVidPn;

    /* 0.1.193 EXPERIMENT (RE step 5): return NO_RECOMMENDED so we hand dxgkrnl
     * NO committable functional VidPn.  Hypothesis: the boot-commit that makes
     * source0 "live" at the first cofunc enum (and makes the Identity update
     * fatal) is dxgkrnl building an active VidPn at start; denying it a
     * recommendation may keep the active VidPn empty during the initial DMM
     * negotiation, so the restored Identity pfnUpdatePathSupportInfo call clears
     * Offset0 non-live -> DMM converges -> OUR CommitVidPn.  If instead this just
     * makes dxgkrnl abandon the target (headless/black) or the path is still
     * live (0x113), the hypothesis is refuted and RecommendFunctionalVidPn must
     * build+pin (the code below, kept reachable via the volatile gate). */
    if (AppleDisplayRecommendNoFunctionalVidPn != 0) {
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }

    /* DMM's own cofunctional search could not pair our native modes into a
     * committable VidPN, so when dxgkrnl falls back to asking the driver to
     * build one we must actually build it -- returning NO_RECOMMENDED here is
     * the terminal "this target can display nothing", after which dxgkrnl
     * abandons the target and simulates the headless WinDisc source.  Construct
     * the one path source0 -> target0 and PIN the first native source mode and
     * the single target mode (from the same helpers cofunc uses, so the pair
     * matches IsSupportedVidPn/CommitVidPn exactly). */
    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        hVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = VidPnInterface->pfnGetTopology(hVidPn, &hTopology,
                                            &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }

    /* ---- present path source0 -> target0 ---- */
    Status = TopologyInterface->pfnCreateNewPathInfo(hTopology, &Path);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Path->VidPnSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
    Path->VidPnTargetId = APPLE_DISPLAY_VIDPN_TARGET_ID;
    Path->ImportanceOrdinal = D3DKMDT_VPPI_PRIMARY;
    Path->ContentTransformation.Scaling = D3DKMDT_VPPS_IDENTITY;
    Path->ContentTransformation.ScalingSupport.Identity = 1;
    Path->ContentTransformation.Rotation = D3DKMDT_VPPR_IDENTITY;
    /* Identity uses the paired content/offset support bits in dxgkrnl's BML
     * contract.  This initializes a newly created non-live path; it is not the
     * forbidden live-path pfnUpdatePathSupportInfo mutation. */
    Path->ContentTransformation.RotationSupport.Identity = 1;
    Path->ContentTransformation.RotationSupport.Offset0 = 1;
    Path->VidPnTargetColorBasis = D3DKMDT_CB_SCRGB;
    Path->VidPnTargetColorCoeffDynamicRanges.FirstChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.SecondChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.ThirdChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.FourthChannel = 0;
    Path->Content = D3DKMDT_VPPC_GRAPHICS;
    Path->CopyProtection.CopyProtectionType = D3DKMDT_VPPMT_NOPROTECTION;
    Path->CopyProtection.CopyProtectionSupport.NoProtection = 1;
    Path->GammaRamp.Type = D3DDDI_GAMMARAMP_DEFAULT;
    Path->GammaRamp.DataSize = 0;
    Status = TopologyInterface->pfnAddPath(hTopology, Path);
    if (!NT_SUCCESS(Status)) {
        (VOID)TopologyInterface->pfnReleasePathInfo(hTopology, Path);
        goto Done;
    }
    Path = NULL; /* the topology owns it now */

    /* ---- source mode set: add our native mode + pin ---- */
    Status = VidPnInterface->pfnCreateNewSourceModeSet(
        hVidPn, APPLE_DISPLAY_VIDPN_SOURCE_ID, &hSourceModeSet,
        &SourceModeSetInterface);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    sourceSetOwned = TRUE;
    Status = AppleDisplayAddSourceModes(Device, SourceModeSetInterface,
                                        hSourceModeSet);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = SourceModeSetInterface->pfnAcquireFirstModeInfo(hSourceModeSet,
                                                             &AddedSource);
    if (!NT_SUCCESS(Status) || AddedSource == NULL) {
        if (NT_SUCCESS(Status)) {
            Status = STATUS_UNSUCCESSFUL;
        }
        goto Done;
    }
    SourceModeId = AddedSource->Id;
    (VOID)SourceModeSetInterface->pfnReleaseModeInfo(hSourceModeSet, AddedSource);
    AddedSource = NULL;
    Status = SourceModeSetInterface->pfnPinMode(hSourceModeSet, SourceModeId);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = VidPnInterface->pfnAssignSourceModeSet(
        hVidPn, APPLE_DISPLAY_VIDPN_SOURCE_ID, hSourceModeSet);
    if (AppleDisplaySourceModeSetWasConsumed(Status)) {
        sourceSetOwned = FALSE;
    }
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }

    /* ---- target mode set: add our native mode + pin ---- */
    Status = VidPnInterface->pfnCreateNewTargetModeSet(
        hVidPn, APPLE_DISPLAY_VIDPN_TARGET_ID, &hTargetModeSet,
        &TargetModeSetInterface);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    targetSetOwned = TRUE;
    Status = AppleDisplayAddSingleTargetMode(Device, TargetModeSetInterface,
                                             hTargetModeSet);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = TargetModeSetInterface->pfnAcquireFirstModeInfo(hTargetModeSet,
                                                             &AddedTarget);
    if (!NT_SUCCESS(Status) || AddedTarget == NULL) {
        if (NT_SUCCESS(Status)) {
            Status = STATUS_UNSUCCESSFUL;
        }
        goto Done;
    }
    TargetModeId = AddedTarget->Id;
    (VOID)TargetModeSetInterface->pfnReleaseModeInfo(hTargetModeSet, AddedTarget);
    AddedTarget = NULL;
    Status = TargetModeSetInterface->pfnPinMode(hTargetModeSet, TargetModeId);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = VidPnInterface->pfnAssignTargetModeSet(
        hVidPn, APPLE_DISPLAY_VIDPN_TARGET_ID, hTargetModeSet);
    if (AppleDisplayTargetModeSetWasConsumed(Status)) {
        targetSetOwned = FALSE;
    }
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }

    Status = STATUS_SUCCESS;

Done:
    if (sourceSetOwned && VidPnInterface != NULL) {
        (VOID)VidPnInterface->pfnReleaseSourceModeSet(hVidPn, hSourceModeSet);
    }
    if (targetSetOwned && VidPnInterface != NULL) {
        (VOID)VidPnInterface->pfnReleaseTargetModeSet(hVidPn, hTargetModeSet);
    }
    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.recommend_functional_calls,
            &Device->RuntimeTelemetry.last_recommend_functional_status,
            Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayAddSourceModes(
    const PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet)
{
    D3DKMDT_VIDPN_SOURCE_MODE *Mode;
    NTSTATUS Status;

    Status = ModeSetInterface->pfnCreateNewModeInfo(hModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Mode->Type = D3DKMDT_RMT_GRAPHICS;
    Mode->Format.Graphics.PrimSurfSize.cx = (LONG)Device->FrameBuffer.width;
    Mode->Format.Graphics.PrimSurfSize.cy = (LONG)Device->FrameBuffer.height;
    Mode->Format.Graphics.VisibleRegionSize = Mode->Format.Graphics.PrimSurfSize;
    Mode->Format.Graphics.Stride = Device->FrameBuffer.stride;
    Mode->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
    Mode->Format.Graphics.ColorBasis = D3DKMDT_CB_SCRGB;
    Mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

    Status = ModeSetInterface->pfnAddMode(hModeSet, Mode);
    if (!NT_SUCCESS(Status)) {
        (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
        return Status;
    }

    /* DMM canonicalizes the desktop primary to X8R8G8B8/sRGB on this OS.
     * SourceModeMatches accepts that valid pin, so every non-source pivot must
     * publish the same concrete counterpart or the source mode set cannot
     * converge.  Keep the A8/scRGB display-only mode above as the first mode
     * used by RecommendFunctionalVidPn. */
    Status = ModeSetInterface->pfnCreateNewModeInfo(hModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Mode->Type = D3DKMDT_RMT_GRAPHICS;
    Mode->Format.Graphics.PrimSurfSize.cx = (LONG)Device->FrameBuffer.width;
    Mode->Format.Graphics.PrimSurfSize.cy = (LONG)Device->FrameBuffer.height;
    Mode->Format.Graphics.VisibleRegionSize = Mode->Format.Graphics.PrimSurfSize;
    Mode->Format.Graphics.Stride = Device->FrameBuffer.stride;
    Mode->Format.Graphics.PixelFormat = D3DDDIFMT_X8R8G8B8;
    Mode->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
    Mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

    Status = ModeSetInterface->pfnAddMode(hModeSet, Mode);
    if (!NT_SUCCESS(Status)) {
        (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
    }
    return Status;
}

static NTSTATUS AppleDisplayAddSingleTargetMode(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet)
{
    D3DKMDT_VIDPN_TARGET_MODE *Mode;
    NTSTATUS Status;

    /* Full WDDM2 rejects the BasicDisplay/KMDOD NOTSPECIFIED target shape
     * with STATUS_GRAPHICS_INVALID_FREQUENCY even when it is the only mode in
     * the set.  Publish exactly one explicit mode carrying the proven
     * UTM/Vc4 synthetic signal (see AppleDisplayFillSignalInfo);
     * RecommendMonitorModes adds the identical signal, so the
     * (target, monitor) pair DMM pins always exists.  The EDID keeps the
     * monitor identity and is deliberately not the source of this
     * signal. */
    Status = ModeSetInterface->pfnCreateNewModeInfo(hModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    AppleDisplayFillSignalInfo(Device, &Mode->VideoSignalInfo);
    Mode->Preference = D3DKMDT_MP_PREFERRED;
    Status = ModeSetInterface->pfnAddMode(hModeSet, Mode);
    if (!NT_SUCCESS(Status)) {
        (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
    }
    /* Raw pfnAddMode status, before the ALREADY_IN_MODESET normalization
     * on return. */
    AppleDisplayWriteDiagValue(Device, L"AgxDiagTargetAddStatus",
                               (ULONG)Status, FALSE);

    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->RuntimeTelemetry.target_native_add_status =
            (int32_t)Status;
        Device->RuntimeTelemetry.target_fallback_add_status =
            (int32_t)STATUS_NOT_SUPPORTED;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
    }
    return Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET
               ? STATUS_SUCCESS
               : Status;
}

/* An unpinned set is a constraint supplied by DMM, not an empty request.  DMM
 * may deliberately narrow our source alternatives while solving another
 * pivot.  Replacing an already-compatible set creates fresh mode identities
 * and widens that constraint again, which restarts basic-mode-list
 * functionalization indefinitely.  Preserve every nonempty set whose members
 * are already usable; rebuild only an empty set or one containing a foreign
 * mode. */
static NTSTATUS AppleDisplaySourceModeSetNeedsRebuild(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNSOURCEMODESET hModeSet,
    BOOLEAN *NeedsRebuild)
{
    const D3DKMDT_VIDPN_SOURCE_MODE *Mode = NULL;
    struct apple_display_source_mode_census_v1 Census;
    struct apple_display_source_mode_expectation_v1 Expected;
    NTSTATUS Status;

    if (Device == NULL || ModeSetInterface == NULL || NeedsRebuild == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleDisplayInitializeSourceModeCensus(&Census);
    RtlZeroMemory(&Expected, sizeof(Expected));
    Expected.graphics_type = (uint32_t)D3DKMDT_RMT_GRAPHICS;
    Expected.width = Device->FrameBuffer.width;
    Expected.height = Device->FrameBuffer.height;
    Expected.minimum_stride = Device->FrameBuffer.width * 4;
    Expected.pixel_format_a8 = (uint32_t)D3DDDIFMT_A8R8G8B8;
    Expected.pixel_format_x8 = (uint32_t)D3DDDIFMT_X8R8G8B8;
    Expected.color_basis_scrgb = (uint32_t)D3DKMDT_CB_SCRGB;
    Expected.color_basis_srgb = (uint32_t)D3DKMDT_CB_SRGB;
    Expected.color_basis_uninitialized =
        (uint32_t)D3DKMDT_CB_UNINITIALIZED;
    Expected.direct_access_mode = (uint32_t)D3DKMDT_PVAM_DIRECT;
    *NeedsRebuild = TRUE;
    Status = ModeSetInterface->pfnAcquireFirstModeInfo(hModeSet, &Mode);
    if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ||
        (NT_SUCCESS(Status) && Mode == NULL)) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *NeedsRebuild = FALSE;
    for (;;) {
        const D3DKMDT_VIDPN_SOURCE_MODE *Next = NULL;
        struct apple_display_source_mode_fields_v1 Fields;
        BOOLEAN Matches;
        NTSTATUS ReleaseStatus;

        Matches = AppleDisplaySourceModeMatches(Device, Mode);
        AppleDisplayPackSourceModeFields(Mode, &Fields);
        AppleDisplayRecordSourceModeCensus(
            &Census, &Fields, &Expected, Matches);
        if (!Matches) {
            *NeedsRebuild = TRUE;
        }
        Status = ModeSetInterface->pfnAcquireNextModeInfo(hModeSet, Mode, &Next);
        ReleaseStatus = ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
        Mode = NULL;
        if (!NT_SUCCESS(ReleaseStatus)) {
            if (Next != NULL) {
                (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Next);
            }
            AppleDisplayPublishSourceModeCensus(Device, &Census);
            return ReleaseStatus;
        }
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            AppleDisplayPublishSourceModeCensus(Device, &Census);
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(Status)) {
            AppleDisplayPublishSourceModeCensus(Device, &Census);
            return Status;
        }
        if (Next == NULL) {
            AppleDisplayPublishSourceModeCensus(Device, &Census);
            return STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET;
        }
        Mode = Next;
    }
}

static NTSTATUS AppleDisplayTargetModeSetNeedsRebuild(
    PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet,
    BOOLEAN *NeedsRebuild)
{
    const D3DKMDT_VIDPN_TARGET_MODE *Mode = NULL;
    struct apple_display_target_mode_census_v1 Census;
    struct apple_display_target_mode_fields_v1 Exact;
    struct apple_display_target_mode_fields_v1 Legacy;
    D3DKMDT_VIDEO_SIGNAL_INFO Signal;
    NTSTATUS Status;

    if (Device == NULL || ModeSetInterface == NULL || NeedsRebuild == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleDisplayInitializeTargetModeCensus(&Census);
    AppleDisplayFillSignalInfo(Device, &Signal);
    AppleDisplayPackSignalFields(&Signal, &Exact);
    AppleDisplayFillNotSpecifiedSignalInfo(Device, &Signal);
    AppleDisplayPackSignalFields(&Signal, &Legacy);
    *NeedsRebuild = TRUE;
    Status = ModeSetInterface->pfnAcquireFirstModeInfo(hModeSet, &Mode);
    if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ||
        (NT_SUCCESS(Status) && Mode == NULL)) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *NeedsRebuild = FALSE;
    for (;;) {
        const D3DKMDT_VIDPN_TARGET_MODE *Next = NULL;
        struct apple_display_target_mode_fields_v1 Fields;
        BOOLEAN Matches;
        NTSTATUS ReleaseStatus;

        Matches = AppleDisplayTargetModeMatches(Device, Mode);
        AppleDisplayPackTargetModeFields(Mode, &Fields);
        AppleDisplayRecordTargetModeCensus(
            &Census, &Fields, &Exact, &Legacy, Matches);
        if (!Matches) {
            *NeedsRebuild = TRUE;
        }
        Status = ModeSetInterface->pfnAcquireNextModeInfo(hModeSet, Mode, &Next);
        ReleaseStatus = ModeSetInterface->pfnReleaseModeInfo(hModeSet, Mode);
        Mode = NULL;
        if (!NT_SUCCESS(ReleaseStatus)) {
            if (Next != NULL) {
                (VOID)ModeSetInterface->pfnReleaseModeInfo(hModeSet, Next);
            }
            AppleDisplayPublishTargetModeCensus(Device, &Census);
            return ReleaseStatus;
        }
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            AppleDisplayPublishTargetModeCensus(Device, &Census);
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(Status)) {
            AppleDisplayPublishTargetModeCensus(Device, &Census);
            return Status;
        }
        if (Next == NULL) {
            AppleDisplayPublishTargetModeCensus(Device, &Census);
            return STATUS_GRAPHICS_INVALID_VIDPN_TARGETMODESET;
        }
        Mode = Next;
    }
}

/* pfnAssign{Source,Target}ModeSet consumes the new mode-set handle after it
 * has validated the three identity arguments, even when assignment then
 * fails (for example because a pinned mode would be removed). It leaves the
 * handle owned by the caller only for the documented invalid-identity
 * failures. Keeping this distinction explicit prevents a DMM-owned handle
 * from being released twice on an error path. */
static BOOLEAN AppleDisplaySourceModeSetWasConsumed(NTSTATUS Status)
{
    return Status != STATUS_GRAPHICS_INVALID_VIDPN &&
           Status != STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE &&
           Status != STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET;
}

static BOOLEAN AppleDisplayTargetModeSetWasConsumed(NTSTATUS Status)
{
    return Status != STATUS_GRAPHICS_INVALID_VIDPN &&
           Status != STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET &&
           Status != STATUS_GRAPHICS_INVALID_VIDPN_TARGETMODESET;
}

typedef struct _APPLE_DISPLAY_ENUM_DIAGNOSTICS {
    uint32_t PivotType;
    uint32_t PivotSourceId;
    uint32_t PivotTargetId;
    uint32_t PathsSeen;
    uint32_t LastPathSourceId;
    uint32_t LastPathTargetId;
    uint32_t SourcePinnedSeen;
    uint32_t SourceUnpinnedSeen;
    uint32_t SourceRebuilds;
    uint32_t TargetPinnedSeen;
    uint32_t TargetUnpinnedSeen;
    uint32_t TargetRebuilds;
    uint32_t PathUpdates;
    uint32_t LastScaling;
    uint32_t LastScalingSupportBefore;
    uint32_t LastScalingSupportAfter;
    uint32_t LastRotation;
    uint32_t LastRotationSupportBefore;
    uint32_t LastRotationSupportAfter;
    uint32_t LastTargetColorBasis;
} APPLE_DISPLAY_ENUM_DIAGNOSTICS;

static uint32_t AppleDisplayScalingSupportMask(
    _In_ const D3DKMDT_VIDPN_PRESENT_PATH_SCALING_SUPPORT *Support)
{
    return ((uint32_t)Support->Identity << 0) |
           ((uint32_t)Support->Centered << 1) |
           ((uint32_t)Support->Stretched << 2) |
           ((uint32_t)Support->AspectRatioCenteredMax << 3) |
           ((uint32_t)Support->Custom << 4);
}

static uint32_t AppleDisplayRotationSupportMask(
    _In_ const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION_SUPPORT *Support)
{
    return ((uint32_t)Support->Identity << 0) |
           ((uint32_t)Support->Rotate90 << 1) |
           ((uint32_t)Support->Rotate180 << 2) |
           ((uint32_t)Support->Rotate270 << 3) |
           ((uint32_t)Support->Offset0 << 4) |
           ((uint32_t)Support->Offset90 << 5) |
           ((uint32_t)Support->Offset180 << 6) |
           ((uint32_t)Support->Offset270 << 7);
}

static NTSTATUS AppleDisplayEnumVidPnCofuncModalityInner(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const pEnumCofuncModality,
    _Out_ uint32_t *FailStep,
    _Out_ APPLE_DISPLAY_ENUM_DIAGNOSTICS *Diagnostics)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_VIDPN_INTERFACE *VidPnInterface;
    D3DKMDT_HVIDPNTOPOLOGY hTopology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface;
    const D3DKMDT_VIDPN_PRESENT_PATH *Path;
    NTSTATUS Status;

    /* FailStep names the call that is ABOUT to run; on a failure return it
     * therefore names the call that produced the status.  Costs nothing on
     * success and converts one status into a located status. */
    *FailStep = APPLE_DISPLAY_ENUM_STEP_NONE;
    if (Device == NULL || pEnumCofuncModality == NULL ||
        Diagnostics == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(Diagnostics, sizeof(*Diagnostics));
    Diagnostics->PivotType = (uint32_t)pEnumCofuncModality->EnumPivotType;
    Diagnostics->PivotSourceId = UINT32_MAX;
    Diagnostics->PivotTargetId = UINT32_MAX;
    switch (pEnumCofuncModality->EnumPivotType) {
    case D3DKMDT_EPT_VIDPNSOURCE:
        Diagnostics->PivotSourceId =
            (uint32_t)pEnumCofuncModality->EnumPivot.VidPnSourceId;
        break;
    case D3DKMDT_EPT_VIDPNTARGET:
        Diagnostics->PivotTargetId =
            (uint32_t)pEnumCofuncModality->EnumPivot.VidPnTargetId;
        break;
    case D3DKMDT_EPT_SCALING:
    case D3DKMDT_EPT_ROTATION:
        Diagnostics->PivotSourceId =
            (uint32_t)pEnumCofuncModality->EnumPivot.VidPnSourceId;
        Diagnostics->PivotTargetId =
            (uint32_t)pEnumCofuncModality->EnumPivot.VidPnTargetId;
        break;
    default:
        break;
    }
    *FailStep = APPLE_DISPLAY_ENUM_STEP_QUERY_VIDPN_INTERFACE;
    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        pEnumCofuncModality->hConstrainingVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *FailStep = APPLE_DISPLAY_ENUM_STEP_GET_TOPOLOGY;
    Status = VidPnInterface->pfnGetTopology(pEnumCofuncModality->hConstrainingVidPn,
                                            &hTopology, &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    for (Status = TopologyInterface->pfnAcquireFirstPathInfo(hTopology, &Path);
         Status == STATUS_SUCCESS;) {
        const D3DKMDT_VIDPN_PRESENT_PATH *NextPath = NULL;
        Diagnostics->PathsSeen++;
        Diagnostics->LastPathSourceId = (uint32_t)Path->VidPnSourceId;
        Diagnostics->LastPathTargetId = (uint32_t)Path->VidPnTargetId;
        Diagnostics->LastScaling =
            (uint32_t)Path->ContentTransformation.Scaling;
        Diagnostics->LastScalingSupportBefore =
            AppleDisplayScalingSupportMask(
                &Path->ContentTransformation.ScalingSupport);
        Diagnostics->LastScalingSupportAfter =
            Diagnostics->LastScalingSupportBefore;
        Diagnostics->LastRotation =
            (uint32_t)Path->ContentTransformation.Rotation;
        Diagnostics->LastRotationSupportBefore =
            AppleDisplayRotationSupportMask(
                &Path->ContentTransformation.RotationSupport);
        Diagnostics->LastRotationSupportAfter =
            Diagnostics->LastRotationSupportBefore;
        Diagnostics->LastTargetColorBasis =
            (uint32_t)Path->VidPnTargetColorBasis;

        /* 0.1.189 DIAGNOSTIC: record the rotation/scaling support DMM presents
         * on this path, keyed by pivot type, so the NO_PIVOT key reflects the
         * TRUE seeded default rather than a rotation-pivot's test value.  Packed:
         * [0:7] rot_supp_before, [8:15] scal_supp_before, [16:23] pivot type,
         * [24:31] path Rotation.  The livelock keeps Windows up, so these are
         * read live over SSH -- no flush.  Settles whether SupportSmoothRotation=
         * FALSE actually removed Offset0 (bit4) from the default. */
        {
            ULONG DbgPacked =
                (Diagnostics->LastRotationSupportBefore & 0xffu) |
                ((Diagnostics->LastScalingSupportBefore & 0xffu) << 8) |
                (((uint32_t)pEnumCofuncModality->EnumPivotType & 0xffu) << 16) |
                ((Diagnostics->LastRotation & 0xffu) << 24);
            PCWSTR DbgKey;
            switch (pEnumCofuncModality->EnumPivotType) {
            case D3DKMDT_EPT_VIDPNSOURCE: DbgKey = L"AgxDbgCofuncSrc"; break;
            case D3DKMDT_EPT_VIDPNTARGET: DbgKey = L"AgxDbgCofuncTgt"; break;
            case D3DKMDT_EPT_SCALING:     DbgKey = L"AgxDbgCofuncScal"; break;
            case D3DKMDT_EPT_ROTATION:    DbgKey = L"AgxDbgCofuncRot"; break;
            default:                      DbgKey = L"AgxDbgCofuncNoPiv"; break;
            }
            AppleDisplayWriteDiagValue(Device, DbgKey, DbgPacked, FALSE);
        }

        *FailStep = APPLE_DISPLAY_ENUM_STEP_VALIDATE_PATH;
        Status = AppleDisplayValidatePath(Path, TRUE);
        if (!NT_SUCCESS(Status)) {
            goto ReleasePath;
        }

        /* Source: publish the native cofunctional modes if this path's source
         * is not the enumeration pivot and has no pinned mode yet. */
        {
            D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet;
            const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface;
            const D3DKMDT_VIDPN_SOURCE_MODE *PinnedMode = NULL;

            *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_ACQUIRE;
            Status = VidPnInterface->pfnAcquireSourceModeSet(
                pEnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
                &hSourceModeSet, &SourceModeSetInterface);
            if (!NT_SUCCESS(Status)) {
                goto ReleasePath;
            }
            *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_PINNED_QUERY;
            Status = SourceModeSetInterface->pfnAcquirePinnedModeInfo(hSourceModeSet,
                                                                      &PinnedMode);
            if (NT_SUCCESS(Status)) {
                if (PinnedMode != NULL) {
                    Diagnostics->SourcePinnedSeen++;
                } else {
                    Diagnostics->SourceUnpinnedSeen++;
                }
            }
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNSOURCE &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId)) {
                BOOLEAN NeedsRebuild;

                *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_PINNED_QUERY;
                Status = AppleDisplaySourceModeSetNeedsRebuild(
                    Device, SourceModeSetInterface, hSourceModeSet,
                    &NeedsRebuild);
                if (!NT_SUCCESS(Status)) {
                    (VOID)VidPnInterface->pfnReleaseSourceModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        hSourceModeSet);
                    goto ReleasePath;
                }
                if (!NeedsRebuild) {
                    Status = VidPnInterface->pfnReleaseSourceModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        hSourceModeSet);
                    if (!NT_SUCCESS(Status)) {
                        goto ReleasePath;
                    }
                    Status = STATUS_SUCCESS;
                    goto SourceModeSetDone;
                }
            }
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNSOURCE &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId)) {
                D3DKMDT_HVIDPNSOURCEMODESET hNewModeSet;
                const DXGK_VIDPNSOURCEMODESET_INTERFACE *NewModeSetInterface;
                NTSTATUS ReleaseStatus;
                BOOLEAN NewModeSetOwned = TRUE;

                Diagnostics->SourceRebuilds++;

                *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_RELEASE_OLD;
                Status = VidPnInterface->pfnReleaseSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hSourceModeSet);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_CREATE;
                Status = VidPnInterface->pfnCreateNewSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
                    &hNewModeSet, &NewModeSetInterface);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_ADD_MODE;
                Status = AppleDisplayAddSourceModes(Device, NewModeSetInterface,
                                                    hNewModeSet);
                if (NT_SUCCESS(Status)) {
                    *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_ASSIGN;
                    Status = VidPnInterface->pfnAssignSourceModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        Path->VidPnSourceId, hNewModeSet);
                    if (AppleDisplaySourceModeSetWasConsumed(Status)) {
                        NewModeSetOwned = FALSE;
                    }
                }
                if (NewModeSetOwned) {
                    ReleaseStatus = VidPnInterface->pfnReleaseSourceModeSet(
                        pEnumCofuncModality->hConstrainingVidPn, hNewModeSet);
                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
            } else {
                if (PinnedMode != NULL) {
                    NTSTATUS ReleaseStatus =
                        SourceModeSetInterface->pfnReleaseModeInfo(
                            hSourceModeSet, PinnedMode);

                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                {
                    NTSTATUS ReleaseStatus;

                    *FailStep = APPLE_DISPLAY_ENUM_STEP_SOURCE_RELEASE;
                    ReleaseStatus =
                        VidPnInterface->pfnReleaseSourceModeSet(
                            pEnumCofuncModality->hConstrainingVidPn,
                            hSourceModeSet);

                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                Status = STATUS_SUCCESS;
            }
SourceModeSetDone:
            ;
        }

        /* Target: same, for the target mode set. */
        {
            D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet;
            const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface;
            const D3DKMDT_VIDPN_TARGET_MODE *PinnedMode = NULL;

            *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_ACQUIRE;
            Status = VidPnInterface->pfnAcquireTargetModeSet(
                pEnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                &hTargetModeSet, &TargetModeSetInterface);
            if (!NT_SUCCESS(Status)) {
                goto ReleasePath;
            }
            *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_PINNED_QUERY;
            Status = TargetModeSetInterface->pfnAcquirePinnedModeInfo(hTargetModeSet,
                                                                      &PinnedMode);
            if (NT_SUCCESS(Status)) {
                if (PinnedMode != NULL) {
                    Diagnostics->TargetPinnedSeen++;
                } else {
                    Diagnostics->TargetUnpinnedSeen++;
                }
            }
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNTARGET &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                BOOLEAN NeedsRebuild;

                *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_PINNED_QUERY;
                Status = AppleDisplayTargetModeSetNeedsRebuild(
                    Device, TargetModeSetInterface, hTargetModeSet,
                    &NeedsRebuild);
                if (!NT_SUCCESS(Status)) {
                    (VOID)VidPnInterface->pfnReleaseTargetModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        hTargetModeSet);
                    goto ReleasePath;
                }
                if (!NeedsRebuild) {
                    Status = VidPnInterface->pfnReleaseTargetModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        hTargetModeSet);
                    if (!NT_SUCCESS(Status)) {
                        goto ReleasePath;
                    }
                    Status = STATUS_SUCCESS;
                    goto TargetModeSetDone;
                }
            }
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNTARGET &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                D3DKMDT_HVIDPNTARGETMODESET hNewModeSet;
                const DXGK_VIDPNTARGETMODESET_INTERFACE *NewModeSetInterface;
                NTSTATUS ReleaseStatus;
                BOOLEAN NewModeSetOwned = TRUE;

                Diagnostics->TargetRebuilds++;

                *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_RELEASE_OLD;
                Status = VidPnInterface->pfnReleaseTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hTargetModeSet);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_CREATE;
                Status = VidPnInterface->pfnCreateNewTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                    &hNewModeSet, &NewModeSetInterface);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_ADD_MODE;
                Status = AppleDisplayAddSingleTargetMode(Device, NewModeSetInterface,
                                                         hNewModeSet);
                if (NT_SUCCESS(Status)) {
                    *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_ASSIGN;
                    Status = VidPnInterface->pfnAssignTargetModeSet(
                        pEnumCofuncModality->hConstrainingVidPn,
                        Path->VidPnTargetId, hNewModeSet);
                    if (AppleDisplayTargetModeSetWasConsumed(Status)) {
                        NewModeSetOwned = FALSE;
                    }
                }
                if (NewModeSetOwned) {
                    ReleaseStatus = VidPnInterface->pfnReleaseTargetModeSet(
                        pEnumCofuncModality->hConstrainingVidPn, hNewModeSet);
                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
            } else {
                if (PinnedMode != NULL) {
                    NTSTATUS ReleaseStatus =
                        TargetModeSetInterface->pfnReleaseModeInfo(
                            hTargetModeSet, PinnedMode);

                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                {
                    NTSTATUS ReleaseStatus;

                    *FailStep = APPLE_DISPLAY_ENUM_STEP_TARGET_RELEASE;
                    ReleaseStatus =
                        VidPnInterface->pfnReleaseTargetModeSet(
                            pEnumCofuncModality->hConstrainingVidPn,
                            hTargetModeSet);

                    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
                        Status = ReleaseStatus;
                    }
                }
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                Status = STATUS_SUCCESS;
            }
TargetModeSetDone:
            ;
        }

        /* Determine the path's transform SUPPORT for the non-pivot dimensions.
         * During the first five-pivot pre-commit round, reproduce the measured
         * 0.1.201 converging contract: Identity-only scaling and rotation, with
         * a support update on every pivot.  After that round, retain DMM's
         * Identity-only scaling and safe Identity|Offset0 rotation fixed point.
         *
         * In 0.1.208 the no-pivot path repeatedly arrived with scaling support
         * 0x1 while the other pivots arrived with 0x3.  Advertising Centered on
         * the no-pivot pass therefore changed 0x1 -> 0x3 once per five-pivot
         * round, and BML restarted functionalization indefinitely.  Preserve
         * DMM's Identity-only fixed point instead.  The Identity|Offset0
         * rotation mask is the realizable WDDM 2.0 pair for the unrotated panel:
         * each content-rotation bit must have its matching offset-rotation bit.
         *
         * Update only the non-pivot dimension, only when modified.  Do NOT
         * write color basis / copy protection: the reference never does and
         * CommitVidPn accepts an UNINITIALIZED path color basis (0.1.175 proved
         * that write non-persisting and unnecessary). */
        {
            D3DKMDT_VIDPN_PRESENT_PATH ModifiedPath = *Path;
            BOOLEAN SupportFieldsChanged = FALSE;

            if (ModifiedPath.ContentTransformation.Scaling ==
                    D3DKMDT_VPPS_UNPINNED &&
                !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_SCALING &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                RtlZeroMemory(
                    &ModifiedPath.ContentTransformation.ScalingSupport,
                    sizeof(ModifiedPath.ContentTransformation.ScalingSupport));
                ModifiedPath.ContentTransformation.ScalingSupport.Identity = 1;
                Diagnostics->LastScalingSupportAfter =
                    AppleDisplayScalingSupportMask(
                        &ModifiedPath.ContentTransformation.ScalingSupport);
                if (Diagnostics->LastScalingSupportAfter !=
                    Diagnostics->LastScalingSupportBefore) {
                    SupportFieldsChanged = TRUE;
                }
            }
            if (ModifiedPath.ContentTransformation.Rotation ==
                    D3DKMDT_VPPR_UNPINNED &&
                !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_ROTATION &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                RtlZeroMemory(
                    &ModifiedPath.ContentTransformation.RotationSupport,
                    sizeof(ModifiedPath.ContentTransformation.RotationSupport));
                /* 0.1.205 KERNEL-vs-USER LIVENESS DISTINGUISHER.  Complete matrix
                 * (all hardware-proven): clear Offset0 (0x1) -> DMM FINALIZES/
                 * renders but 0x113s if the path is LIVE; keep Offset0 (0x11) ->
                 * NEVER 0x113 but DMM won't finalize -> black (0.1.204).  So no
                 * single mask works: convergence needs Offset0 cleared, and that
                 * is fatal only on a live path.  The hv-stacks show the fatal
                 * cofunc is ALWAYS the win32k SetVidPnSourceOwner path (a USER
                 * syscall: KiSystemServiceException -> win32k -> dxgkrnl -> us) on
                 * the already-committed live path, whereas the BOOT negotiation
                 * that actually converges+renders (0.1.200) runs in dxgkrnl's
                 * KERNEL init/PnP context (no user syscall frame).  ExGetPrevious
                 * Mode() distinguishes them: KernelMode == boot negotiation (non-
                 * live) -> clear Offset0 (0x1) so DMM finalizes -> render; UserMode
                 * == win32k re-config (live) -> keep Offset0 (0x11, benign) so we
                 * never bugcheck.  Scaling stays narrowed to Identity in both. */
                /* 0.1.207 CORRECT CONTRACT (dxgkrnl public-symbol RE): DMM's
                 * BmlIsSupportedPathRotation (dxgkrnl 0x245a50) deems a rotation R
                 * realizable IFF BOTH its content-rotation bit AND its offset-
                 * rotation bit are set.  For the default un-rotated desktop
                 * (D3DKMDT_VPPR_IDENTITY) that is bit0 (Identity, content) AND bit4
                 * (Offset0, offset) -> mask 0x11 is the exact committable response.
                 * KEEP Offset0 (clearing it => the fatal LIVE-path guard in
                 * DMMVIDPNPRESENTPATH::SetRotationSupport @0x24888 -> 0x113).  Do
                 * NOT advertise Rotate90/180/270 (bits1-3) without their Offset90/
                 * 180/270 (bits5-7): a content bit without its offset bit is
                 * UNREALIZABLE and DMM rejects the whole set -> black (that was
                 * 0.1.206's 0x1F).  dxgkrnl SEEDS Offset0 for every WDDM 2.0 path
                 * and force-re-sets it if a driver omits it, so 0x11 is exactly
                 * what a correct WDDM 2.0 driver reports for an identity-only
                 * panel: realizable AND never trips the guard, on any liveness. */
                ModifiedPath.ContentTransformation.RotationSupport.Identity = 1;
                ModifiedPath.ContentTransformation.RotationSupport.Offset0 = 1;
                Diagnostics->LastRotationSupportAfter =
                    AppleDisplayRotationSupportMask(
                        &ModifiedPath.ContentTransformation.RotationSupport);
                if (Diagnostics->LastRotationSupportAfter !=
                    Diagnostics->LastRotationSupportBefore) {
                    SupportFieldsChanged = TRUE;
                }
            }
            /* Publish only an actual support change.  pfnUpdatePathSupportInfo
             * mutates the constraining VidPN even when the support bytes are
             * unchanged.  Hardware telemetry on 0.1.268 proved that repeatedly
             * writing the already-stable 0x1/0x11 masks restarted BML on every
             * pivot (718 successful enums, 572 no-op updates), after a valid
             * CommitVidPn and visibility-on had already succeeded.  Initial
             * determination still calls the setter whenever either incoming
             * mask differs; a fixed-point enumeration is now read-only. */
            /* PathEverLive gate, finally wired (2026-08-19). AppleDisplay.h
             * documents pfnUpdatePathSupportInfo as FATAL once the path is
             * live -- dxgkrnl bugchecks 0x113/0x1c on any call to a live path
             * -- and names PathEverLive as the gate that fixes it. The flag
             * was written in three places and READ NOWHERE, so the only thing
             * standing between us and that bugcheck was the "did the mask
             * actually change" check, which this file's own comment at ~3999
             * records DMM defeating by presenting 0x3 on some pivots and 0x1
             * on others. Exclusive fullscreen is exactly the live-path
             * re-enumeration this guards. */
            if (SupportFieldsChanged && !Device->PathEverLive) {
                *FailStep = APPLE_DISPLAY_ENUM_STEP_PATH_UPDATE;
                Diagnostics->PathUpdates++;
                Status = TopologyInterface->pfnUpdatePathSupportInfo(
                    hTopology, &ModifiedPath);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
            }
        }

        *FailStep = APPLE_DISPLAY_ENUM_STEP_PATH_NEXT;
        Status = TopologyInterface->pfnAcquireNextPathInfo(
            hTopology, Path, &NextPath);
        {
            NTSTATUS ReleaseStatus =
                TopologyInterface->pfnReleasePathInfo(hTopology, Path);

            if (!NT_SUCCESS(ReleaseStatus)) {
                if (NextPath != NULL) {
                    (VOID)TopologyInterface->pfnReleasePathInfo(
                        hTopology, NextPath);
                }
                return ReleaseStatus;
            }
        }
        Path = NextPath;
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            Status = STATUS_SUCCESS;
            break;
        }
    }
    if (Status == STATUS_GRAPHICS_DATASET_IS_EMPTY ||
        Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
        Status = STATUS_SUCCESS;
    }
    return Status;

ReleasePath:
    (VOID)TopologyInterface->pfnReleasePathInfo(hTopology, Path);
    return Status;
}

static NTSTATUS AppleDisplayCommitVidPnInner(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_COMMITVIDPN *const pCommitVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_VIDPN_INTERFACE *VidPnInterface;
    D3DKMDT_HVIDPNTOPOLOGY hTopology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface;
    D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *PinnedSourceMode = NULL;
    D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *PinnedTargetMode = NULL;
    const D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
    SIZE_T NumPaths;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation = D3DKMDT_VPPR_IDENTITY;
    NTSTATUS Status;
    NTSTATUS ReleaseStatus;

    if (Device == NULL || pCommitVidPn == NULL ||
        (pCommitVidPn->AffectedVidPnSourceId !=
             APPLE_DISPLAY_VIDPN_SOURCE_ID &&
         pCommitVidPn->AffectedVidPnSourceId != D3DDDI_ID_ALL)) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        pCommitVidPn->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = VidPnInterface->pfnGetTopology(pCommitVidPn->hFunctionalVidPn,
                                            &hTopology, &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = TopologyInterface->pfnGetNumPaths(hTopology, &NumPaths);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NumPaths == 0) {
        /* Display released: stop any v2 scanout before publishing the
         * uncommitted state. */
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        if (!Device->Started || Device->FrameBuffer.base == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Status = AppleDisplaySetSourceVisibilityLocked(Device, FALSE);
        }
        if (NT_SUCCESS(Status)) {
            Device->Committed = FALSE;
            Device->FullscreenPresentPending = FALSE;
            InterlockedExchange(&Device->CurrentRotation,
                                (LONG)D3DKMDT_VPPR_IDENTITY);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
    if (NumPaths != 1) {
        return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    }

    Status = VidPnInterface->pfnAcquireSourceModeSet(
        pCommitVidPn->hFunctionalVidPn,
        APPLE_DISPLAY_VIDPN_SOURCE_ID, &hSourceModeSet,
        &SourceModeSetInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = SourceModeSetInterface->pfnAcquirePinnedModeInfo(
        hSourceModeSet, &PinnedSourceMode);
    if (!NT_SUCCESS(Status)) {
        goto ReleaseSourceModeSet;
    }
    if (PinnedSourceMode == NULL ||
        !AppleDisplaySourceModeMatches(Device, PinnedSourceMode)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        goto ReleasePinnedSourceMode;
    }

    Status = VidPnInterface->pfnAcquireTargetModeSet(
        pCommitVidPn->hFunctionalVidPn,
        APPLE_DISPLAY_VIDPN_TARGET_ID, &hTargetModeSet,
        &TargetModeSetInterface);
    if (!NT_SUCCESS(Status)) {
        goto ReleasePinnedSourceMode;
    }
    Status = TargetModeSetInterface->pfnAcquirePinnedModeInfo(
        hTargetModeSet, &PinnedTargetMode);
    if (!NT_SUCCESS(Status)) {
        goto ReleaseTargetModeSet;
    }
    if (PinnedTargetMode == NULL ||
        !AppleDisplayTargetModeMatches(Device, PinnedTargetMode)) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
        goto ReleasePinnedTargetMode;
    }

    Status = TopologyInterface->pfnAcquirePathInfo(
        hTopology, APPLE_DISPLAY_VIDPN_SOURCE_ID,
        APPLE_DISPLAY_VIDPN_TARGET_ID, &Path);
    if (!NT_SUCCESS(Status)) {
        goto ReleasePinnedTargetMode;
    }
    Status = AppleDisplayValidatePath(Path, FALSE);
    if (!NT_SUCCESS(Status)) {
        goto ReleasePath;
    }
    Rotation = Path->ContentTransformation.Rotation;
    if (Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
        Rotation == D3DKMDT_VPPR_UNINITIALIZED) {
        Rotation = D3DKMDT_VPPR_IDENTITY;
    }

    /*
     * There is exactly one mode we can ever display.  No hardware is
     * programmed here: the DCP scanout is immutable in rung (a).  Commit
     * is accepted iff both pinned modes and the path match the inherited
     * geometry/timing; dxgkrnl normally offers only modes we enumerated, so
     * these are consistency assertions rather than hardware decisions.
     */
    Status = STATUS_SUCCESS;

ReleasePath:
    ReleaseStatus = TopologyInterface->pfnReleasePathInfo(hTopology, Path);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
ReleasePinnedTargetMode:
    if (PinnedTargetMode != NULL) {
        ReleaseStatus = TargetModeSetInterface->pfnReleaseModeInfo(
            hTargetModeSet, PinnedTargetMode);
        if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
            Status = ReleaseStatus;
        }
    }
ReleaseTargetModeSet:
    ReleaseStatus = VidPnInterface->pfnReleaseTargetModeSet(
        pCommitVidPn->hFunctionalVidPn, hTargetModeSet);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
ReleasePinnedSourceMode:
    if (PinnedSourceMode != NULL) {
        ReleaseStatus = SourceModeSetInterface->pfnReleaseModeInfo(
            hSourceModeSet, PinnedSourceMode);
        if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
            Status = ReleaseStatus;
        }
    }
ReleaseSourceModeSet:
    ReleaseStatus = VidPnInterface->pfnReleaseSourceModeSet(
        pCommitVidPn->hFunctionalVidPn, hSourceModeSet);
    if (NT_SUCCESS(Status) && !NT_SUCCESS(ReleaseStatus)) {
        Status = ReleaseStatus;
    }
    if (NT_SUCCESS(Status)) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        /* The pinned modes and path validated above: dxgkrnl will now treat
         * source0/target0 as a LIVE committed path, so the cofunc rotation
         * setter becomes fatal on any subsequent pfnUpdatePathSupportInfo.
         * Arm the gate HERE, before the framebuffer check -- an embedded
         * AppleAgxWddm commit can validate the path with a NULL library
         * framebuffer, and that exact gap left 0.1.181's HasEverCommitted
         * FALSE and let the post-commit re-enum bugcheck. */
        Device->PathEverLive = TRUE;
        /* 0.1.196 FLUSHED: proves whether OUR CommitVidPn ran (and thus set
         * PathEverLive) before the crash -- distinguishes "we committed+rendered
         * then re-enum crashed" from "dxgkrnl boot-committed+rendered, our commit
         * never ran". */
        AppleDisplayWriteDiagValue(Device, L"AgxDbgOurCommit", 1u, TRUE);
        if (!Device->Started || Device->FrameBuffer.base == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Device->CommittedSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
            InterlockedExchange(&Device->CurrentRotation, (LONG)Rotation);
            Device->Committed = TRUE;
            Device->HasEverCommitted = TRUE;
            /* The first frame (and every new orientation below) must rebuild
             * the complete physical image; move/dirty deltas describe the
             * old orientation and are not sufficient by themselves. */
            Device->FullscreenPresentPending = TRUE;
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
    }
    return Status;
}

static NTSTATUS AppleDisplayUpdateActiveVidPnPresentPathInner(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *const pUpdateActiveVidPnPresentPath)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const D3DKMDT_VIDPN_PRESENT_PATH *Path;

    if (Device == NULL ||
        pUpdateActiveVidPnPresentPath == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Path = &pUpdateActiveVidPnPresentPath->VidPnPresentPathInfo;
    {
        NTSTATUS Status = AppleDisplayValidatePath(Path, FALSE);

        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    /* dxgkrnl only updates an ACTIVE path -- another unambiguous liveness
     * signal for the cofunc gate. */
    Device->PathEverLive = TRUE;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || !Device->Committed) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Path->ContentTransformation.Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
        Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNINITIALIZED) {
        InterlockedExchange(&Device->CurrentRotation,
                            (LONG)D3DKMDT_VPPR_IDENTITY);
    } else {
        InterlockedExchange(&Device->CurrentRotation,
                            (LONG)Path->ContentTransformation.Rotation);
    }
    Device->FullscreenPresentPending = TRUE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayRecommendMonitorModesInner(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_RECOMMENDMONITORMODES *const pRecommendMonitorModes)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_MONITORSOURCEMODESET_INTERFACE *Interface;
    D3DKMDT_MONITOR_SOURCE_MODE *Mode;
    NTSTATUS Status;

    if (Device == NULL || pRecommendMonitorModes == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pRecommendMonitorModes->VideoPresentTargetId !=
            APPLE_DISPLAY_VIDPN_TARGET_ID ||
        pRecommendMonitorModes->pMonitorSourceModeSetInterface == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Interface = pRecommendMonitorModes->pMonitorSourceModeSetInterface;

    /* At the production 60-Hz rate monitor.sys already owns the exact EDID
     * mode.  Adding a second byte-identical DRIVER/PREFERRED entry does not
     * deduplicate on this OS: .268/.269 telemetry measured two monitor modes
     * and two exact matches, followed by endless source/target mode-set
     * reconstruction even after path-support updates were eliminated.  Leave
     * the canonical EDID candidate as the single 60-Hz mode.  The opt-in
     * 120-Hz timing is not present in the EDID and still requires the driver
     * mode below. */
    if (!Device->ActiveFixed120Enabled) {
        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddSkipped", 1u,
                                   FALSE);
        AppleDisplayDiagCensusMonitorModes(
            Device, Interface,
            pRecommendMonitorModes->hMonitorSourceModeSet);
        return STATUS_SUCCESS;
    }
    AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddSkipped", 0u, FALSE);
    Status = Interface->pfnCreateNewModeInfo(
        pRecommendMonitorModes->hMonitorSourceModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    AppleDisplayFillSignalInfo(Device, &Mode->VideoSignalInfo);
    Mode->Origin = D3DKMDT_MCO_DRIVER;
    /* This is the fixed DCP/WDDM raster. At 60 Hz monitor.sys may already own
     * the byte-identical EDID mode; at 120 Hz this driver-origin entry is the
     * authoritative preferred mode. */
    Mode->Preference = D3DKMDT_MP_PREFERRED;
    Mode->ColorBasis = D3DKMDT_CB_SRGB;
    Mode->ColorCoeffDynamicRanges.FirstChannel = 8;
    Mode->ColorCoeffDynamicRanges.SecondChannel = 8;
    Mode->ColorCoeffDynamicRanges.ThirdChannel = 8;
    Mode->ColorCoeffDynamicRanges.FourthChannel = 0;

    Status = Interface->pfnAddMode(pRecommendMonitorModes->hMonitorSourceModeSet,
                                   Mode);
    /* Raw pfnAddMode status.  The ALREADY_IN_MODESET normalization below
     * has hidden on every boot so far whether monitor.sys absorbed this
     * mode into an EDID-derived one. */
    AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddStatus",
                               (ULONG)Status, FALSE);
    if (!NT_SUCCESS(Status)) {
        (VOID)Interface->pfnReleaseModeInfo(
            pRecommendMonitorModes->hMonitorSourceModeSet, Mode);
        if (Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            Status = STATUS_SUCCESS; /* the EDID already described it */
        }
    }
    AppleDisplayDiagCensusMonitorModes(
        Device, Interface, pRecommendMonitorModes->hMonitorSourceModeSet);
    return Status;
}

/* ---- runtime-telemetry DDI wrappers ----
 *
 * Thin wrappers so every DMM/monitor-probe call and its result is durably
 * countable.  The 2026-08-06 dark panel (start COMPLETE, DWM and LogonUI
 * compositing, framebuffer all-zero) is undiagnosable without exactly this:
 * whether dxgkrnl ever probed the child, built a VidPN, committed it, and
 * turned visibility on -- each is a separate link and each gets its own
 * counter, so one registry read names the first broken one. */

static NTSTATUS AppleDisplayQueryChildRelations(
    _In_ const PVOID MiniportDeviceContext,
    _Inout_updates_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
    _In_ ULONG ChildRelationsSize)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    NTSTATUS Status = AppleDisplayQueryChildRelationsInner(
        MiniportDeviceContext, ChildRelations, ChildRelationsSize);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.query_child_relations_calls,
            NULL, Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayQueryChildStatus(_In_ const PVOID MiniportDeviceContext,
                                             _Inout_ PDXGK_CHILD_STATUS ChildStatus,
                                             _In_ BOOLEAN NonDestructiveOnly)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    NTSTATUS Status = AppleDisplayQueryChildStatusInner(
        MiniportDeviceContext, ChildStatus, NonDestructiveOnly);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.query_child_status_calls,
            NULL, Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayQueryDeviceDescriptor(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG ChildUid,
    _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    NTSTATUS Status = AppleDisplayQueryDeviceDescriptorInner(
        MiniportDeviceContext, ChildUid, DeviceDescriptor);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.query_device_descriptor_calls,
            &Device->RuntimeTelemetry.last_query_device_descriptor_status,
            Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayIsSupportedVidPn(
    _In_ const HANDLE hAdapter, _Inout_ DXGKARG_ISSUPPORTEDVIDPN *pIsSupportedVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    NTSTATUS Status =
        AppleDisplayIsSupportedVidPnInner(hAdapter, pIsSupportedVidPn);

    if (Device != NULL) {
        if (NT_SUCCESS(Status) && pIsSupportedVidPn != NULL &&
            !pIsSupportedVidPn->IsVidPnSupported &&
            KeGetCurrentIrql() == PASSIVE_LEVEL) {
            ExAcquireFastMutex(&Device->DcpRuntimeLock);
            Device->RuntimeTelemetry.is_supported_vidpn_no++;
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
        }
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.is_supported_vidpn_calls,
            &Device->RuntimeTelemetry.last_is_supported_vidpn_status, Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayEnumVidPnCofuncModality(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const pEnumCofuncModality)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    uint32_t FailStep = APPLE_DISPLAY_ENUM_STEP_NONE;
    APPLE_DISPLAY_ENUM_DIAGNOSTICS Diagnostics;
    NTSTATUS Status;

    RtlZeroMemory(&Diagnostics, sizeof(Diagnostics));
    Diagnostics.PivotSourceId = UINT32_MAX;
    Diagnostics.PivotTargetId = UINT32_MAX;
    Status = AppleDisplayEnumVidPnCofuncModalityInner(
        hAdapter, pEnumCofuncModality, &FailStep, &Diagnostics);

    if (Device != NULL) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            ExAcquireFastMutex(&Device->DcpRuntimeLock);
            if (!NT_SUCCESS(Status)) {
                Device->RuntimeTelemetry.enum_cofunc_fail_step = FailStep;
                Device->RuntimeTelemetry.enum_cofunc_fail_substatus =
                    (int32_t)Status;
            }
            switch (Diagnostics.PivotType) {
            case D3DKMDT_EPT_UNINITIALIZED:
                Device->RuntimeTelemetry.enum_pivot_uninitialized_calls++;
                break;
            case D3DKMDT_EPT_VIDPNSOURCE:
                Device->RuntimeTelemetry.enum_pivot_source_calls++;
                break;
            case D3DKMDT_EPT_VIDPNTARGET:
                Device->RuntimeTelemetry.enum_pivot_target_calls++;
                break;
            case D3DKMDT_EPT_SCALING:
                Device->RuntimeTelemetry.enum_pivot_scaling_calls++;
                break;
            case D3DKMDT_EPT_ROTATION:
                Device->RuntimeTelemetry.enum_pivot_rotation_calls++;
                break;
            case D3DKMDT_EPT_NOPIVOT:
                Device->RuntimeTelemetry.enum_pivot_no_pivot_calls++;
                break;
            default:
                break;
            }
            Device->RuntimeTelemetry.enum_last_pivot_type =
                Diagnostics.PivotType;
            Device->RuntimeTelemetry.enum_last_pivot_source_id =
                Diagnostics.PivotSourceId;
            Device->RuntimeTelemetry.enum_last_pivot_target_id =
                Diagnostics.PivotTargetId;
            Device->RuntimeTelemetry.enum_paths_seen += Diagnostics.PathsSeen;
            Device->RuntimeTelemetry.enum_last_path_source_id =
                Diagnostics.LastPathSourceId;
            Device->RuntimeTelemetry.enum_last_path_target_id =
                Diagnostics.LastPathTargetId;
            Device->RuntimeTelemetry.enum_source_pinned_seen +=
                Diagnostics.SourcePinnedSeen;
            Device->RuntimeTelemetry.enum_source_unpinned_seen +=
                Diagnostics.SourceUnpinnedSeen;
            Device->RuntimeTelemetry.enum_source_rebuilds +=
                Diagnostics.SourceRebuilds;
            Device->RuntimeTelemetry.enum_target_pinned_seen +=
                Diagnostics.TargetPinnedSeen;
            Device->RuntimeTelemetry.enum_target_unpinned_seen +=
                Diagnostics.TargetUnpinnedSeen;
            Device->RuntimeTelemetry.enum_target_rebuilds +=
                Diagnostics.TargetRebuilds;
            Device->RuntimeTelemetry.enum_path_updates +=
                Diagnostics.PathUpdates;
            Device->RuntimeTelemetry.enum_last_scaling =
                Diagnostics.LastScaling;
            Device->RuntimeTelemetry.enum_last_scaling_support_before =
                Diagnostics.LastScalingSupportBefore;
            Device->RuntimeTelemetry.enum_last_scaling_support_after =
                Diagnostics.LastScalingSupportAfter;
            Device->RuntimeTelemetry.enum_last_rotation =
                Diagnostics.LastRotation;
            Device->RuntimeTelemetry.enum_last_rotation_support_before =
                Diagnostics.LastRotationSupportBefore;
            Device->RuntimeTelemetry.enum_last_rotation_support_after =
                Diagnostics.LastRotationSupportAfter;
            Device->RuntimeTelemetry.enum_last_target_color_basis =
                Diagnostics.LastTargetColorBasis;
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
        }
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.enum_cofunc_calls,
            &Device->RuntimeTelemetry.last_enum_cofunc_status, Status);
        /* Do not synchronously flush the registry from this callback.  A DMM
         * retry loop can call it thousands of times; forcing a hive flush on
         * every pivot materially stalls display bring-up and was never a valid
         * commit/liveness oracle.  RuntimeRecordDmm's unflushed snapshot is
         * sufficient for live diagnostics, while commit/visibility snapshots
         * retain their own durable publication. */
    }
    return Status;
}

static NTSTATUS AppleDisplayUpdateActiveVidPnPresentPath(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *const pUpdateActiveVidPnPresentPath)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    NTSTATUS Status = AppleDisplayUpdateActiveVidPnPresentPathInner(
        hAdapter, pUpdateActiveVidPnPresentPath);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.update_active_path_calls,
            &Device->RuntimeTelemetry.last_update_active_path_status, Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayRecommendMonitorModes(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_RECOMMENDMONITORMODES *const pRecommendMonitorModes)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    NTSTATUS Status = AppleDisplayRecommendMonitorModesInner(
        hAdapter, pRecommendMonitorModes);

    if (Device != NULL) {
        AppleDisplayRuntimeRecordDmm(
            Device, &Device->RuntimeTelemetry.recommend_monitor_modes_calls,
            &Device->RuntimeTelemetry.last_recommend_monitor_modes_status,
            Status);
    }
    return Status;
}

static NTSTATUS AppleDisplayCommitVidPn(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_COMMITVIDPN *const pCommitVidPn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    NTSTATUS Status = AppleDisplayCommitVidPnInner(hAdapter, pCommitVidPn);

    if (Device != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        struct apple_display_runtime_telemetry_v1 Snapshot;

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->RuntimeTelemetry.commit_calls++;
        if (!NT_SUCCESS(Status)) {
            Device->RuntimeTelemetry.commit_failures++;
        }
        Device->RuntimeTelemetry.last_commit_status = (int32_t)Status;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_COMMIT;
        AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        /* Commits are the gate presents die on; each one is worth a flush. */
        AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
    }
    return Status;
}

static NTSTATUS AppleDisplaySetVidPnSourceVisibility(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_SETVIDPNSOURCEVISIBILITY *pSetVidPnSourceVisibility)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);

    if (Device == NULL || pSetVidPnSourceVisibility == NULL ||
        (pSetVidPnSourceVisibility->VidPnSourceId !=
             APPLE_DISPLAY_VIDPN_SOURCE_ID &&
         pSetVidPnSourceVisibility->VidPnSourceId != D3DDDI_ID_ALL)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    /* Publish the deferred child-connect outcome from here.
     *
     * The announcement runs in a timer DPC at DISPATCH_LEVEL, which cannot
     * touch the registry, so its result was invisible.  This DDI is called at
     * PASSIVE_LEVEL and repeatedly AFTER the DPC would have fired, which makes
     * it the cheapest place to surface whether dxgkrnl was ever told the panel
     * is connected.  It matters: dxgkrnl has only ever asked to HIDE this
     * source (visibility on=0 / off=6), which is what it does when no target is
     * connected -- and a source that is never shown never scans out. */
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagChildConnectState",
        (ULONG)InterlockedCompareExchange(
            &Device->ChildConnectState, 0, 0), FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagChildConnectStatus",
        (ULONG)InterlockedCompareExchange(
            &Device->ChildConnectLastStatus, 0, 0), FALSE);
    AppleDisplayWriteDiagValue(
        Device, L"AgxDiagChildConnected",
        (ULONG)InterlockedCompareExchange(
            &Device->ChildConnected, 0, 0), FALSE);
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    {
        struct apple_display_runtime_telemetry_v1 Snapshot;
        NTSTATUS Status;

        /* Visible=TRUE is an unambiguous "path is live" signal; arm the gate
         * before the framebuffer check for the same reason as CommitVidPn. */
        if (pSetVidPnSourceVisibility->Visible) {
            Device->PathEverLive = TRUE;
        }
        if (!Device->Started || Device->FrameBuffer.base == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Status = AppleDisplaySetSourceVisibilityLocked(
                Device, pSetVidPnSourceVisibility->Visible);
        }
        Device->RuntimeTelemetry.visibility_calls++;
        if (pSetVidPnSourceVisibility->Visible) {
            Device->RuntimeTelemetry.visibility_on_calls++;
        } else {
            Device->RuntimeTelemetry.visibility_off_calls++;
        }
        Device->RuntimeTelemetry.last_visibility_value =
            pSetVidPnSourceVisibility->Visible ? 1u : 0u;
        Device->RuntimeTelemetry.last_visibility_status = (int32_t)Status;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_VISIBILITY;
        AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        /* Visibility transitions are the single most decisive runtime event
         * for a dark panel; publish each one durably. */
        AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
        return Status;
    }
}

static NTSTATUS AppleDisplayQueryVidPnHWCapability(
    _In_ const HANDLE hAdapter, _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY *pVidPnHWCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    struct apple_display_runtime_telemetry_v1 Snapshot;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Device == NULL || pVidPnHWCaps == NULL ||
        pVidPnHWCaps->SourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        pVidPnHWCaps->TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        Status = STATUS_INVALID_PARAMETER;
    } else {
        RtlZeroMemory(&pVidPnHWCaps->VidPnHWCaps,
                      sizeof(pVidPnHWCaps->VidPnHWCaps));
        /* DriverRotation = 0 (0.1.188): consistent with SupportSmoothRotation=
         * FALSE -- this fixed panel does no driver-managed rotation.  This DDI is
         * not the seed source (dxgkrnl never queried it during the cofunc loop,
         * measured query_hwcap=0; the DRIVERCAPS SupportSmoothRotation bit is what
         * seeds Offset0), but advertising 0 here removes the last rotation signal
         * so no code path can reintroduce it. */
        pVidPnHWCaps->VidPnHWCaps.DriverRotation = 0;
        /* KMDOD presents BGRA scanout while the monitor mode is sRGB and the
         * VidPN source/target path is scRGB.  Both Microsoft's display-only
         * samples and the proven UTM/Neptune implementation advertise this
         * conversion capability.  Without it DMM cannot functionalize that
         * otherwise valid color-basis transition and SetDisplayConfig stops
         * before CommitVidPn. */
        pVidPnHWCaps->VidPnHWCaps.DriverColorConvert = 1;
    }

    if (Device != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Device->RuntimeTelemetry.query_vidpn_hwcap_calls++;
        Device->RuntimeTelemetry.last_query_vidpn_hwcap_status =
            (int32_t)Status;
        if (pVidPnHWCaps != NULL) {
            Device->RuntimeTelemetry.last_query_vidpn_hwcap_source_id =
                (uint32_t)pVidPnHWCaps->SourceId;
            Device->RuntimeTelemetry.last_query_vidpn_hwcap_target_id =
                (uint32_t)pVidPnHWCaps->TargetId;
            if (NT_SUCCESS(Status)) {
                Device->RuntimeTelemetry.last_query_vidpn_hwcap_rotation =
                    pVidPnHWCaps->VidPnHWCaps.DriverRotation;
                Device->RuntimeTelemetry
                    .last_query_vidpn_hwcap_color_convert =
                    pVidPnHWCaps->VidPnHWCaps.DriverColorConvert;
            }
        }
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_DMM;
        AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, FALSE);
    }
    return Status;
}

/* ---- present ---- */

static NTSTATUS AppleDisplayPresentDisplayOnly(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_PRESENT_DISPLAYONLY *pPresentDisplayOnly)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    struct asi_disp_surface Source;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;
    enum asi_disp_rotation CoreRotation;
    BOOLEAN FullscreenPresent;
    NTSTATUS Status = STATUS_SUCCESS;
    uint64_t RequestedBytes = 0;
    int32_t LastRectLeft = 0;
    int32_t LastRectTop = 0;
    int32_t LastRectRight = 0;
    int32_t LastRectBottom = 0;

    if (Device == NULL || pPresentDisplayOnly == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.present_calls++;
    if (!Device->Started || !Device->Committed || !Device->SourceVisible ||
        Device->FrameBuffer.base == NULL ||
        pPresentDisplayOnly->VidPnSourceId != Device->CommittedSourceId) {
        struct apple_display_runtime_telemetry_v1 Snapshot;
        uint32_t *Reason;
        BOOLEAN FirstOfReason;
        BOOLEAN Due;

        /* This gate returns STATUS_SUCCESS by WDDM contract, so these
         * counters are the ONLY place a swallowed present is visible.
         * Attribute the first failing condition, in gate order. */
        if (!Device->Started) {
            Reason = &Device->RuntimeTelemetry.present_dropped_not_started;
        } else if (!Device->Committed) {
            Reason = &Device->RuntimeTelemetry.present_dropped_not_committed;
        } else if (!Device->SourceVisible) {
            Reason = &Device->RuntimeTelemetry.present_dropped_not_visible;
        } else if (Device->FrameBuffer.base == NULL) {
            Reason = &Device->RuntimeTelemetry.present_dropped_no_framebuffer;
        } else {
            Reason = &Device->RuntimeTelemetry.present_dropped_wrong_source;
        }
        (*Reason)++;
        Device->RuntimeTelemetry.present_dropped_total++;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_DROP;
        /* First drop of each reason publishes flushed; after that every
         * 128th, unflushed, so a 60-120 Hz drop storm costs about one
         * registry write every one to two seconds. */
        FirstOfReason = (*Reason == 1u);
        Due = FirstOfReason ||
              ((Device->RuntimeTelemetry.present_dropped_total & 127u) == 1u);
        if (Due) {
            AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        if (Due) {
            AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot,
                                                FirstOfReason);
        }
        return STATUS_SUCCESS; /* nothing displayable; do not fail presents */
    }
    if (pPresentDisplayOnly->BytesPerPixel != 4) {
        struct apple_display_runtime_telemetry_v1 Snapshot;
        BOOLEAN Due;

        Device->RuntimeTelemetry.present_rejected_bpp++;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_REJECT;
        Due = (Device->RuntimeTelemetry.present_rejected_bpp == 1u);
        if (Due) {
            AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        if (Due) {
            AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
        }
        return STATUS_INVALID_PARAMETER;
    }

    Rotation = pPresentDisplayOnly->Flags.Rotate
                   ? (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION)
                         InterlockedCompareExchange(&Device->CurrentRotation, 0, 0)
                   : D3DKMDT_VPPR_IDENTITY;
    CoreRotation = AppleDisplayCoreRotation(Rotation);
    FullscreenPresent = Device->FullscreenPresentPending;
    Source.base = (uint8_t *)pPresentDisplayOnly->pSource;
    if (CoreRotation == ASI_DISP_ROTATE_90 ||
        CoreRotation == ASI_DISP_ROTATE_270) {
        Source.width = Device->FrameBuffer.height;
        Source.height = Device->FrameBuffer.width;
    } else {
        Source.width = Device->FrameBuffer.width;
        Source.height = Device->FrameBuffer.height;
    }
    Source.stride = pPresentDisplayOnly->Pitch;

    /*
     * pSource is user-mode memory of the owning process; presents arrive at
     * PASSIVE_LEVEL in that context.  Guard the copy: a fault must fail the
     * present, not the machine.  (Same pattern the BasicDisplay-class
     * sample uses.)
     */
    __try {
        if (FullscreenPresent) {
            struct asi_disp_prect FullRect;

            FullRect.left = 0;
            FullRect.top = 0;
            FullRect.right = (int32_t)Source.width;
            FullRect.bottom = (int32_t)Source.height;
            RequestedBytes =
                (uint64_t)Source.width * (uint64_t)Source.height * 4u;
            LastRectLeft = FullRect.left;
            LastRectTop = FullRect.top;
            LastRectRight = FullRect.right;
            LastRectBottom = FullRect.bottom;
            if (asi_disp_present_copy_rects_rotated(
                    &Device->FrameBuffer, &Source, &FullRect, 1,
                    CoreRotation) != ASI_DISP_OK) {
                Status = STATUS_INVALID_PARAMETER;
            }
        } else if (pPresentDisplayOnly->NumMoves > 0) {
            /* D3DKMT_MOVE_RECT: SourcePoint + DestRect, same layout our
             * move struct models. */
            UINT i;

            for (i = 0; i < pPresentDisplayOnly->NumMoves && NT_SUCCESS(Status);
                 i++) {
                const D3DKMT_MOVE_RECT *Move = &pPresentDisplayOnly->pMoves[i];
                struct asi_disp_move CoreMove;

                CoreMove.src_x = Move->SourcePoint.x;
                CoreMove.src_y = Move->SourcePoint.y;
                CoreMove.dst.left = Move->DestRect.left;
                CoreMove.dst.top = Move->DestRect.top;
                CoreMove.dst.right = Move->DestRect.right;
                CoreMove.dst.bottom = Move->DestRect.bottom;
                {
                    int64_t W = (int64_t)Move->DestRect.right -
                                (int64_t)Move->DestRect.left;
                    int64_t H = (int64_t)Move->DestRect.bottom -
                                (int64_t)Move->DestRect.top;

                    if (W > 0 && H > 0) {
                        RequestedBytes += (uint64_t)W * (uint64_t)H * 4u;
                    }
                }
                LastRectLeft = Move->DestRect.left;
                LastRectTop = Move->DestRect.top;
                LastRectRight = Move->DestRect.right;
                LastRectBottom = Move->DestRect.bottom;
                if (asi_disp_present_move_rects_rotated(
                        &Device->FrameBuffer, &CoreMove, 1,
                        CoreRotation) != ASI_DISP_OK) {
                    Status = STATUS_INVALID_PARAMETER;
                }
            }
        }
        if (!FullscreenPresent && NT_SUCCESS(Status) &&
            pPresentDisplayOnly->NumDirtyRects > 0) {
            UINT i;

            for (i = 0; i < pPresentDisplayOnly->NumDirtyRects && NT_SUCCESS(Status);
                 i++) {
                const RECT *R = &pPresentDisplayOnly->pDirtyRect[i];
                struct asi_disp_prect CoreRect;

                CoreRect.left = R->left;
                CoreRect.top = R->top;
                CoreRect.right = R->right;
                CoreRect.bottom = R->bottom;
                {
                    int64_t W = (int64_t)R->right - (int64_t)R->left;
                    int64_t H = (int64_t)R->bottom - (int64_t)R->top;

                    if (W > 0 && H > 0) {
                        RequestedBytes += (uint64_t)W * (uint64_t)H * 4u;
                    }
                }
                LastRectLeft = R->left;
                LastRectTop = R->top;
                LastRectRight = R->right;
                LastRectBottom = R->bottom;
                if (asi_disp_present_copy_rects_rotated(
                        &Device->FrameBuffer, &Source, &CoreRect, 1,
                        CoreRotation) != ASI_DISP_OK) {
                    Status = STATUS_INVALID_PARAMETER;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Status = STATUS_ACCESS_VIOLATION;
    }
    if (NT_SUCCESS(Status)) {
        if (FullscreenPresent) {
            Device->FullscreenPresentPending = FALSE;
        }
        KeMemoryBarrier();
    }
    {
        struct apple_display_runtime_telemetry_v1 Snapshot;
        BOOLEAN FlushDue;
        BOOLEAN Due;

        Device->RuntimeTelemetry.present_blits++;
        if (!NT_SUCCESS(Status)) {
            Device->RuntimeTelemetry.present_failures++;
        }
        Device->RuntimeTelemetry.last_present_status = (int32_t)Status;
        Device->RuntimeTelemetry.last_present_fullscreen =
            FullscreenPresent ? 1u : 0u;
        Device->RuntimeTelemetry.last_present_dirty_rects =
            (uint32_t)pPresentDisplayOnly->NumDirtyRects;
        Device->RuntimeTelemetry.last_present_moves =
            (uint32_t)pPresentDisplayOnly->NumMoves;
        Device->RuntimeTelemetry.last_present_rect_left = LastRectLeft;
        Device->RuntimeTelemetry.last_present_rect_top = LastRectTop;
        Device->RuntimeTelemetry.last_present_rect_right = LastRectRight;
        Device->RuntimeTelemetry.last_present_rect_bottom = LastRectBottom;
        Device->RuntimeTelemetry.last_present_bytes = RequestedBytes;
        Device->RuntimeTelemetry.bytes_blitted_total += RequestedBytes;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_PRESENT_BLIT;
        /* First executed present and every failure publish flushed; the
         * steady state publishes every 128th, unflushed. */
        FlushDue = (Device->RuntimeTelemetry.present_blits == 1u) ||
                   !NT_SUCCESS(Status);
        Due = FlushDue ||
              ((Device->RuntimeTelemetry.present_blits & 127u) == 1u);
        if (Due) {
            AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        if (Due) {
            AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, FlushDue);
        }
    }
    return Status;
}

/* ---- bugcheck-time display ---- */

static NTSTATUS AppleDisplaySystemDisplayEnable(
    _In_ PVOID MiniportDeviceContext, _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _In_ PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, _Out_ UINT *Width,
    _Out_ UINT *Height, _Out_ D3DDDIFORMAT *ColorFormat)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;

    UNREFERENCED_PARAMETER(Flags);

    if (Device == NULL ||
        (TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID &&
         TargetId != D3DDDI_ID_UNINITIALIZED) ||
        Device->FrameBuffer.base == NULL || Width == NULL || Height == NULL ||
        ColorFormat == NULL) {
        return STATUS_UNSUCCESSFUL;
    }
    /* The bugcheck path cannot issue a polling DCP SET_SURFACE at bugcheck
     * IRQL. Do not falsely advertise that writes to the inherited mapping
     * are visible while a private v2 surface is physically scanning. */
    if (InterlockedCompareExchangePointer(
            (PVOID volatile *)&Device->ScanoutState.active_handle,
            NULL, NULL) != NULL) {
        return STATUS_UNSUCCESSFUL;
    }
    Rotation = (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION)
        InterlockedCompareExchange(&Device->CurrentRotation, 0, 0);
    if (Rotation == D3DKMDT_VPPR_ROTATE90 ||
        Rotation == D3DKMDT_VPPR_ROTATE270) {
        *Width = Device->FrameBuffer.height;
        *Height = Device->FrameBuffer.width;
    } else {
        *Width = Device->FrameBuffer.width;
        *Height = Device->FrameBuffer.height;
    }
    *ColorFormat = Device->PostDisplayInfo.ColorFormat;
    return STATUS_SUCCESS;
}

static VOID AppleDisplaySystemDisplayWrite(_In_ PVOID MiniportDeviceContext,
                                           _In_ PVOID Source, _In_ UINT SourceWidth,
                                           _In_ UINT SourceHeight,
                                           _In_ UINT SourceStride,
                                           _In_ UINT PositionX, _In_ UINT PositionY)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    struct asi_disp_surface Src;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;

    if (Device == NULL || Device->FrameBuffer.base == NULL || Source == NULL) {
        return;
    }
    /* Bugcheck path: no clipping guarantees from the caller; place the
     * source block at (PositionX, PositionY), clipped by the core. */
    Src.base = (uint8_t *)Source;
    Src.width = SourceWidth;
    Src.height = SourceHeight;
    Src.stride = SourceStride;
    if (asi_disp_surface_validate(&Src) != ASI_DISP_OK) {
        return;
    }
    Rotation = (D3DKMDT_VIDPN_PRESENT_PATH_ROTATION)
        InterlockedCompareExchange(&Device->CurrentRotation, 0, 0);
    if (asi_disp_present_copy_block_rotated(
            &Device->FrameBuffer, &Src, PositionX, PositionY,
            AppleDisplayCoreRotation(Rotation)) == ASI_DISP_OK) {
        KeMemoryBarrier();
    }
}

/* ---- boilerplate DDIs ---- */

static NTSTATUS AppleDisplayDispatchIoRequest(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG VidPnSourceId,
    _In_ PVIDEO_REQUEST_PACKET VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    return STATUS_NOT_IMPLEMENTED;
}

/*
 * Inbound DCP mailbox ISR. Runs at DIRQL.
 *
 * The DCP `recv-not-empty` line (AIC 935) is LEVEL triggered and is silenced
 * only by emptying the I2A FIFO -- there is no write-one-to-clear status bit.
 * That makes the previous implementation, which returned FALSE
 * unconditionally, actively dangerous rather than merely inert: had the
 * interrupts ever been published, one inbound DCP message would have asserted
 * the line forever and the HAL would have re-entered this routine at DIRQL
 * until the machine was power-cycled.
 *
 * So the rule is absolute and is enforced by asi_disp_isr_classify: this
 * routine NEVER claims the interrupt without having taken at least one
 * message off the FIFO. Draining is bounded (ASI_DISP_ISR_DRAIN_BUDGET) so it
 * cannot sit at DIRQL indefinitely; if more remains the line stays asserted
 * and the HAL simply calls again, which is correct for a level-triggered
 * source.
 *
 * Unreachable in the shipping configuration: DISP.asl publishes no interrupts
 * unless built with NTASI_ENABLE_DISPLAY_INTERRUPTS, so InterruptsReady is
 * FALSE and this returns FALSE immediately. See
 * docs/j414s-display-driver.md SS7.
 */
/* File scope rather than an APPLE_DISPLAY_DEVICE field: that struct is
 * embedded in AGXW_ADAPTER ahead of every crash-decoder anchor, and one more
 * ULONG moves all of them. One DCP complex, one counter. */
volatile LONG AppleDisplayIsrRingBackpressure;
volatile LONG AppleDisplayIsrGatedEntries;
volatile LONG AppleDisplayIsrGateDiscards;
volatile LONG AppleDisplayIsrGateReason;
volatile LONG64 AppleDisplayIsrGateSinceTime;

#define APPLE_DISPLAY_ISR_ADMISSION_CLOSED ((LONG64)(1ull << 63))
static volatile LONG64 AppleDisplayIsrAdmissionGate =
    APPLE_DISPLAY_ISR_ADMISSION_CLOSED;
static PAPPLE_DISPLAY_DEVICE volatile AppleDisplayAsyncOwner;
static volatile LONG AppleDisplayDpcQueued;

/* EX_RUNDOWN_REF is limited to DISPATCH_LEVEL. The display ISR runs at DIRQL,
 * so its lifetime gate uses only interlocked operations. The high bit closes
 * admission and the remaining bits count ISR calls that may still touch MMIO. */
static BOOLEAN AppleDisplayIsrEnter(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    LONG64 Gate;

    if (Device == NULL ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        return FALSE;
    }
    for (;;) {
        Gate = InterlockedCompareExchange64(
            &AppleDisplayIsrAdmissionGate, 0, 0);
        if ((Gate & APPLE_DISPLAY_ISR_ADMISSION_CLOSED) != 0)
            return FALSE;
        if (InterlockedCompareExchange64(
                &AppleDisplayIsrAdmissionGate, Gate + 1, Gate) == Gate) {
            break;
        }
    }
    if (InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device ||
        (InterlockedCompareExchange64(
             &AppleDisplayIsrAdmissionGate, 0, 0) &
         APPLE_DISPLAY_ISR_ADMISSION_CLOSED) != 0) {
        (VOID)InterlockedDecrement64(&AppleDisplayIsrAdmissionGate);
        return FALSE;
    }
    return TRUE;
}

static VOID AppleDisplayIsrLeave(VOID)
{
    (VOID)InterlockedDecrement64(&AppleDisplayIsrAdmissionGate);
}

static BOOLEAN AppleDisplayInterruptRoutineOwned(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ ULONG MessageNumber)
{
    PAPPLE_DISPLAY_RTKIT_PLATFORM Rtkit;
    uint32_t Drained = 0;
    uint32_t Gate = 0;
    BOOLEAN MorePending;
    enum asi_disp_isr_action Action;

    UNREFERENCED_PARAMETER(MessageNumber);
    Rtkit = &Device->DcpPlatform.Rtkit;

    /* Why a declined DCP interrupt cannot simply return FALSE.
     *
     * Vector 935 is dcp0's ASC recv-not-empty line and it is LEVEL triggered:
     * it stays asserted for exactly as long as the I2A FIFO is non-empty. This
     * routine is the only consumer of that FIFO -- the AGX half skips its own
     * drain entirely when MessageNumber is non-zero -- so a gate that declines
     * the interrupt leaves a line nothing on the machine will ever deassert.
     *
     * Measured on 0.1.772, dead adapter and frozen desktop: ISR entries went
     * 670369 -> 1560505 in 40 s (~22k/s) with claims, mailbox_messages and
     * display_claims all frozen, isr_ring_backpressure=0, and two CPUs parked
     * in HalExtAppleInterruptController.dll right after its AIC_EVENT read.
     * presents=1/1 completions=0: the very first present's A407 reply was
     * sitting in that FIFO the whole time.
     *
     * The gates themselves are legitimate. Until the DCPEP ring is armed the
     * PASSIVE reader owns the FIFO -- that is how the firmware boot handshake
     * runs -- and draining underneath it would eat its replies. What was
     * missing is that nothing BOUNDED them. A gate is only ever correct while
     * its owner is making progress; once the line has been declined tens of
     * thousands of times, the owner is not coming back and the machine is
     * being killed by the refusal. So the gate is honoured, then overridden. */
    if (!Device->DcpPlatform.InterruptsReady) {
        Gate = APPLE_DISPLAY_ISR_GATE_NOT_READY;
    } else if (Rtkit->MailboxRegisters == NULL) {
        Gate = APPLE_DISPLAY_ISR_GATE_NO_REGISTERS;
    } else if (!AppleDisplayDcpepRingIsArmed()) {
        Gate = APPLE_DISPLAY_ISR_GATE_RING_UNARMED;
    }
    if (Gate != 0u) {
        ULONG64 Now = KeQueryInterruptTime();
        ULONG64 Since;

        (VOID)InterlockedExchange(&AppleDisplayIsrGateReason, (LONG)Gate);
        (VOID)InterlockedIncrement(&AppleDisplayIsrGatedEntries);
        /* WALL CLOCK, not a count. 0.1.773 bounded this at 4096 consecutive
         * declines and that broke boot: while the PASSIVE reader legitimately
         * owns the FIFO the line is asserted the whole time, so the ISR is
         * re-entered at tens of thousands per second and blows any count
         * bound in well under a second -- then eats the handshake's own
         * replies and bring-up never finishes.
         *
         * A handshake completes in milliseconds. Only a gate still up seconds
         * later is a livelock. Time is the property that actually separates
         * them; entry count does not. KeQueryInterruptTime is safe at DIRQL
         * and does not depend on the very interrupt that is storming. */
        Since = InterlockedCompareExchange64(
            (volatile LONG64 *)&AppleDisplayIsrGateSinceTime, 0, 0);
        if (Since == 0u) {
            (VOID)InterlockedCompareExchange64(
                (volatile LONG64 *)&AppleDisplayIsrGateSinceTime,
                (LONG64)Now, 0);
            return FALSE;
        }
        if (Rtkit->MailboxRegisters == NULL ||
            Now - Since < APPLE_DISPLAY_ISR_GATE_DRAIN_DELAY_100NS) {
            return FALSE;
        }
        /* Past the threshold the gate has stopped being a handshake and
         * started being a livelock. Drain and discard so the line drops. A
         * discarded reply costs one swap, which the tracker abandons on its
         * deadline; a line nobody deasserts costs the machine. */
        while (Drained < ASI_DISP_ISR_DRAIN_BUDGET &&
               AppleDisplayRtkitPlatformIsrPeek(Rtkit)) {
            uint64_t Payload;
            uint32_t Endpoint;

            AppleDisplayRtkitPlatformIsrReceive(Rtkit, &Payload, &Endpoint);
            (VOID)InterlockedIncrement(&AppleDisplayIsrGateDiscards);
            Drained++;
        }
        return Drained != 0u ? TRUE : FALSE;
    }
    (VOID)InterlockedExchange(&AppleDisplayIsrGatedEntries, 0);
    (VOID)InterlockedExchange64(
        (volatile LONG64 *)&AppleDisplayIsrGateSinceTime, 0);
    Device->IsrEntries++;

    while (Drained < ASI_DISP_ISR_DRAIN_BUDGET) {
        uint64_t Payload;
        uint32_t Endpoint;

        if (!AppleDisplayRtkitPlatformIsrPeek(Rtkit)) {
            break;
        }
        AppleDisplayRtkitPlatformIsrReceive(Rtkit, &Payload, &Endpoint);
        /* Pop FIRST, then find room. The reverse -- check for room and leave a
         * message in the FIFO when the ring is full -- deadlocks the machine.
         *
         * The old comment reasoned that the level line would keep re-entering
         * "after the consumer catches up". The consumer is
         * AppleDisplayRingWorker, a PASSIVE work item. An asserted level line
         * re-enters this routine at DIRQL, and DIRQL starves PASSIVE work, so
         * the consumer never runs, the ring never drains, and the line stays
         * asserted. Once the ring fills, it cannot recover by construction.
         *
         * Measured on 0.1.771: ISR entries=1091373 against claims=777 and
         * display_claims frozen at 31, with mailbox_messages=1115 draining
         * normally on the doorbell path. The DCP line screamed 1.09 million
         * times, the adapter died and the desktop froze. A non-zero
         * MessageNumber also skips the AGX FIFO drain entirely, so this
         * routine is the ONLY thing that can deassert that line.
         *
         * Dropping a message costs at most one lost completion, and the swap
         * tracker already abandons an overdue swap on its deadline
         * (ASI_DISP_SWAP_ABANDON_DEADLINE). A livelocked machine costs
         * everything, and it cannot be measured from inside itself. */
        if (asi_disp_isr_ring_full(&Device->IsrRing)) {
            (VOID)InterlockedIncrement(&AppleDisplayIsrRingBackpressure);
            Drained++;
            continue;
        }
        (VOID)asi_disp_isr_ring_push(&Device->IsrRing, Payload, Endpoint);
        Drained++;
    }
    MorePending = AppleDisplayRtkitPlatformIsrPeek(Rtkit);
    Action = asi_disp_isr_classify(Drained, MorePending != FALSE);
    if (Action == ASI_DISP_ISR_NOT_OURS) {
        Device->IsrEntriesNotOurs++;
        return FALSE;
    }
    if (InterlockedCompareExchange(&AppleDisplayDpcQueued, 1, 0) == 0) {
        /* The unified miniport publishes this request through its scheduler
         * generation after this routine returns. Standalone AppleDisplay has
         * no outer producer, so it queues dxgkrnl directly. */
        if (!Device->EmbeddedSuppressNotifyDpc) {
            Device->DxgkInterface.DxgkCbQueueDpc(
                Device->DxgkInterface.DeviceHandle);
        }
    }
    return TRUE;
}

static BOOLEAN AppleDisplayInterruptRoutine(
    _In_ const PVOID MiniportDeviceContext, _In_ ULONG MessageNumber)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    BOOLEAN Claimed;

    if (!AppleDisplayIsrEnter(Device))
        return FALSE;
    Claimed = AppleDisplayInterruptRoutineOwned(Device, MessageNumber);
    AppleDisplayIsrLeave();
    return Claimed;
}

/*
 * Runs at DISPATCH_LEVEL, so it may not touch the dcpep runtime: that path
 * takes a fast mutex and issues bounded waits at PASSIVE_LEVEL.
 *
 * It therefore does NOT drain the ISR ring. It used to, and that is what broke
 * presents the moment interrupts engaged: the ISR takes messages off the
 * mailbox FIFO, the DPC popped them, counted them and threw them away, so the
 * D589 swap-complete that is a present's only retirement signal was consumed
 * and discarded. Measured on 0.1.729: completion_source=DCPEP_D589,
 * presents=2, completions=0, DISPLAY_FLIP status=STATUS_IO_TIMEOUT.
 *
 * The ring's consumer is the PASSIVE-level dcpep pump, which reads it through
 * the mailbox read ops and feeds it into exactly the decode path the polled
 * source already proved. There must be only ONE consumer: this is a
 * single-producer single-reader ring, and two poppers would steal messages
 * from each other. So the DPC's job here is to wake that consumer, nothing
 * more. This is the same split Asahi uses, where the IRQ hands off to a worker
 * rather than decoding in interrupt context.
 */
/* Ring consumer: the PASSIVE half of Asahi's IRQ-to-worker split.
 *
 * The ISR drains the mailbox into the ring at DIRQL. Something at PASSIVE has
 * to feed those messages into the dcpep runtime so DCP-initiated callbacks --
 * D589 swap-complete above all -- are dispatched. While a present is running
 * its own dcpep traffic does that. This covers every other moment, which is
 * what makes it safe to stop blocking a present on D589.
 *
 * QUEUED FROM THE DPC, ONLY WHEN THE ISR ACTUALLY PUSHED. That distinction is
 * the whole reason this is safe where earlier attempts were not: 0.1.747
 * queued from the vsync tick unconditionally at 60 Hz and starved the critical
 * work queue into hanging the machine, and 0.1.764 kept the 60 Hz cadence but
 * made the work heavy, which starved the AGX completion drain until its ring
 * overflowed (mailbox_overflow=1, FIRMWARE_DOWN at AgxwApplicationRingPush).
 * Work that only exists when a message really arrived cannot do either: no
 * traffic, no worker.
 *
 * At most one instance is queued. A dequeued worker can admit one successor,
 * and DcpRuntimeLock serializes their mailbox reads. File scope is required
 * because APPLE_DISPLAY_DEVICE is embedded in AGXW_ADAPTER ahead of every
 * crash-decoder anchor. */
static WORK_QUEUE_ITEM AppleDisplayRingWorkItem;
static volatile LONG AppleDisplayRingWorkQueued;
static EX_RUNDOWN_REF AppleDisplayRingWorkRundown;
static volatile LONG AppleDisplayRingWorkRundownCompleted;
static PEX_TIMER AppleDisplayDcpepWatchdogTimer;
static volatile LONG AppleDisplayDcpepWatchdogState;

/* Cursor pacing has an independent lifetime and never wakes the mailbox-ring
 * consumer.  One timer represents the next refresh deadline and one reusable
 * work item owns each PASSIVE attempt. */
static WORK_QUEUE_ITEM AppleDisplayCursorWorkItem;
static volatile LONG AppleDisplayCursorWorkQueued;
static EX_RUNDOWN_REF AppleDisplayCursorWorkRundown;
static volatile LONG AppleDisplayCursorWorkRundownCompleted;
static PEX_TIMER AppleDisplayCursorTimer;
/* 0 = absent, 1 = initializing, 2 = open, 3 = closing. */
static volatile LONG AppleDisplayCursorAsyncState;

static BOOLEAN AppleDisplayCursorWorkerEnter(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL ||
        InterlockedCompareExchange(
            &AppleDisplayCursorAsyncState, 0, 0) != 2 ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device ||
        !ExAcquireRundownProtection(&AppleDisplayCursorWorkRundown)) {
        return FALSE;
    }
    if (InterlockedCompareExchange(
            &AppleDisplayCursorAsyncState, 0, 0) != 2 ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return FALSE;
    }
    return TRUE;
}

static VOID AppleDisplayCursorClearImmediateWake(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL)
        Cursor->ImmediateWorkQueued = FALSE;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
}

static BOOLEAN AppleDisplayQueueCursorWorker(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (!AppleDisplayCursorWorkerEnter(Device))
        return FALSE;
    if (!Device->Started || Device->ScanoutQuiescing ||
        InterlockedCompareExchange(
            &AppleDisplayCursorWorkQueued, 1, 0) != 0) {
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return Device->Started && !Device->ScanoutQuiescing;
    }
    ExQueueWorkItem(&AppleDisplayCursorWorkItem, DelayedWorkQueue);
    return TRUE;
}

static VOID AppleDisplayCursorTimerCallback(
    PEX_TIMER Timer, PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = (PAPPLE_DISPLAY_DEVICE)Context;
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;

    UNREFERENCED_PARAMETER(Timer);
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL)
        Cursor->TimerArmed = FALSE;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
}

static NTSTATUS AppleDisplayCursorWorkerInitialize(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    LONG State;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    State = InterlockedCompareExchange(&AppleDisplayCursorAsyncState, 1, 0);
    if (State == 2)
        return STATUS_SUCCESS;
    if (State != 0)
        return STATUS_DEVICE_BUSY;
    if (InterlockedCompareExchange(
            &AppleDisplayCursorWorkRundownCompleted, 0, 0) != 0) {
        ExReInitializeRundownProtection(&AppleDisplayCursorWorkRundown);
        (VOID)InterlockedExchange(
            &AppleDisplayCursorWorkRundownCompleted, 0);
    } else {
        ExInitializeRundownProtection(&AppleDisplayCursorWorkRundown);
    }
    ExInitializeWorkItem(&AppleDisplayCursorWorkItem,
                         AppleDisplayCursorWorker, Device);
    (VOID)InterlockedExchange(&AppleDisplayCursorWorkQueued, 0);
    AppleDisplayCursorTimer = ExAllocateTimer(
        AppleDisplayCursorTimerCallback, Device, EX_TIMER_HIGH_RESOLUTION);
    if (AppleDisplayCursorTimer == NULL) {
        ExWaitForRundownProtectionRelease(&AppleDisplayCursorWorkRundown);
        (VOID)InterlockedExchange(
            &AppleDisplayCursorWorkRundownCompleted, 1);
        (VOID)InterlockedExchange(&AppleDisplayCursorAsyncState, 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    (VOID)InterlockedExchange(&AppleDisplayCursorAsyncState, 2);
    return STATUS_SUCCESS;
}

static VOID AppleDisplayCursorWorkerTeardown(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PEX_TIMER Timer;
    LONG State;

    if (Device == NULL ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        return;
    }
    State = InterlockedCompareExchange(&AppleDisplayCursorAsyncState, 3, 2);
    if (InterlockedCompareExchange(
            &AppleDisplayCursorWorkRundownCompleted, 1, 0) == 0) {
        ExWaitForRundownProtectionRelease(&AppleDisplayCursorWorkRundown);
    }
    if (State == 2 || State == 3) {
        Timer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&AppleDisplayCursorTimer, NULL);
        if (Timer != NULL)
            (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
    }
    (VOID)InterlockedExchange(&AppleDisplayCursorWorkQueued, 0);
    (VOID)InterlockedExchange(&AppleDisplayCursorAsyncState, 0);
}

static VOID AppleDisplayScheduleCursor(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ uint64_t Now100ns)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    PEX_TIMER Timer;
    LARGE_INTEGER Due;
    KIRQL OldIrql;
    uint64_t Elapsed100ns;
    uint64_t Period100ns;
    uint64_t Remaining100ns;
    BOOLEAN QueueNow;
    BOOLEAN ArmTimer;

    if (Device == NULL || !AppleDisplayCursorWorkerEnter(Device))
        return;
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.DcpepReady ||
        !Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return;
    }
    Period100ns = Device->ActiveVsyncPeriod100ns != 0u
                      ? Device->ActiveVsyncPeriod100ns
                      : 166667u;
    QueueNow = FALSE;
    ArmTimer = FALSE;
    Remaining100ns = 0u;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL && Cursor->Allocated && Cursor->AdmissionOpen &&
        Cursor->CapabilityReady && !Cursor->Uncertain &&
        Cursor->DesiredGeneration != Cursor->PublishedGeneration &&
        Cursor->DesiredGeneration != Cursor->RejectedGeneration &&
        !Cursor->ImmediateWorkQueued && !Cursor->TimerArmed) {
        Elapsed100ns = Cursor->LastAttemptTime100ns == 0u
                           ? Period100ns
                           : Now100ns - Cursor->LastAttemptTime100ns;
        if (Elapsed100ns >= Period100ns) {
            Cursor->ImmediateWorkQueued = TRUE;
            QueueNow = TRUE;
        } else {
            Remaining100ns = Period100ns - Elapsed100ns;
            Cursor->TimerArmed = TRUE;
            ArmTimer = TRUE;
        }
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);

    if (QueueNow && !AppleDisplayQueueCursorWorker(Device))
        AppleDisplayCursorClearImmediateWake(Device);
    if (!ArmTimer) {
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return;
    }
    Timer = AppleDisplayCursorTimer;
    if (Timer == NULL || InterlockedCompareExchange(
                             &AppleDisplayCursorAsyncState, 0, 0) != 2) {
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL)
            Cursor->TimerArmed = FALSE;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
        return;
    }
    Due.QuadPart = -(LONGLONG)(Remaining100ns != 0u ? Remaining100ns : 1u);
    (VOID)ExSetTimer(Timer, Due.QuadPart, 0, NULL);
    ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
}

static VOID AppleDisplayDcpepWatchdogCallback(
    PEX_TIMER Timer, PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    AppleDisplayQueueRingWorker(
        (PAPPLE_DISPLAY_DEVICE)Context, APPLE_DISPLAY_RING_WAKE_WATCHDOG);
}

static NTSTATUS AppleDisplayRingWorkerInitialize(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PVOID Owner;
    LONG State;
    NTSTATUS Status;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    Owner = InterlockedCompareExchangePointer(
        (PVOID volatile *)&AppleDisplayAsyncOwner, Device, NULL);
    if (Owner != NULL && Owner != Device)
        return STATUS_DEVICE_BUSY;
    State = InterlockedCompareExchange(
        &AppleDisplayDcpepWatchdogState, 1, 0);
    if (State == 2)
        return STATUS_SUCCESS;
    if (State != 0) {
        return STATUS_DEVICE_BUSY;
    }
    if (InterlockedCompareExchange(
            &AppleDisplayRingWorkRundownCompleted, 0, 0) != 0) {
        ExReInitializeRundownProtection(&AppleDisplayRingWorkRundown);
        (VOID)InterlockedExchange(
            &AppleDisplayRingWorkRundownCompleted, 0);
    } else {
        ExInitializeRundownProtection(&AppleDisplayRingWorkRundown);
    }
    /* A WORK_QUEUE_ITEM is reusable once its callback has been dequeued.
     * Initialize it once per fully drained async epoch so concurrent DPC and
     * watchdog producers only queue it and never rewrite its storage. */
    ExInitializeWorkItem(&AppleDisplayRingWorkItem, AppleDisplayRingWorker,
                         Device);
    (VOID)InterlockedExchange64(
        &AppleDisplayIsrAdmissionGate, APPLE_DISPLAY_ISR_ADMISSION_CLOSED);
    (VOID)InterlockedExchange(&AppleDisplayRingWorkQueued, 0);
    (VOID)InterlockedExchange(&AppleDisplayDpcQueued, 0);
    asi_disp_isr_ring_init(&Device->IsrRing);
    AppleDisplayDcpepWatchdogTimer = ExAllocateTimer(
        AppleDisplayDcpepWatchdogCallback, Device,
        EX_TIMER_HIGH_RESOLUTION);
    if (AppleDisplayDcpepWatchdogTimer == NULL) {
        ExWaitForRundownProtectionRelease(&AppleDisplayRingWorkRundown);
        (VOID)InterlockedExchange(
            &AppleDisplayRingWorkRundownCompleted, 1);
        (VOID)InterlockedExchange(&AppleDisplayDcpepWatchdogState, 0);
        (VOID)InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, Device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    (VOID)InterlockedExchange(&AppleDisplayDcpepWatchdogState, 2);
    Status = AppleDisplayCursorWorkerInitialize(Device);
    if (!NT_SUCCESS(Status)) {
        PEX_TIMER Timer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&AppleDisplayDcpepWatchdogTimer, NULL);

        if (Timer != NULL)
            (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
        if (InterlockedCompareExchange(
                &AppleDisplayRingWorkRundownCompleted, 1, 0) == 0) {
            ExWaitForRundownProtectionRelease(&AppleDisplayRingWorkRundown);
        }
        (VOID)InterlockedExchange(&AppleDisplayDcpepWatchdogState, 0);
        (VOID)InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, Device);
        return Status;
    }
    return STATUS_SUCCESS;
}

static VOID AppleDisplayArmDcpepWatchdogLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    LARGE_INTEGER Due;
    ULONG64 Qpc = 0;
    uint64_t DeadlineUs;
    uint64_t NowUs;
    uint64_t RemainingUs;

    if (Device == NULL ||
        InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) != 2 ||
        AppleDisplayDcpepWatchdogTimer == NULL) {
        return;
    }
    DeadlineUs = asi_dcp_dcpep_runtime_async_deadline_us(
        &Device->DcpPlatform.Rtkit.Dcpep);
    if (DeadlineUs == 0u) {
        (VOID)ExCancelTimer(AppleDisplayDcpepWatchdogTimer, NULL);
        return;
    }
    NowUs = (uint64_t)KeQueryInterruptTimePrecise(&Qpc) / 10u;
    RemainingUs = DeadlineUs > NowUs ? DeadlineUs - NowUs : 1u;
    Due.QuadPart = -(LONGLONG)(RemainingUs * 10u);
    (VOID)ExSetTimer(AppleDisplayDcpepWatchdogTimer, Due.QuadPart, 0, NULL);
}

static VOID AppleDisplayCancelDcpepWatchdog(VOID)
{
    if (InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) == 2 &&
        AppleDisplayDcpepWatchdogTimer != NULL) {
        (VOID)ExCancelTimer(AppleDisplayDcpepWatchdogTimer, NULL);
    }
}

static BOOLEAN AppleDisplayRingConsumerEnter(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL ||
        InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) != 2 ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device ||
        !ExAcquireRundownProtection(&AppleDisplayRingWorkRundown)) {
        return FALSE;
    }
    if (InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) != 2 ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        ExReleaseRundownProtection(&AppleDisplayRingWorkRundown);
        return FALSE;
    }
    return TRUE;
}

static VOID AppleDisplayRingConsumerLeave(VOID)
{
    ExReleaseRundownProtection(&AppleDisplayRingWorkRundown);
}

static VOID AppleDisplayRingWorkerTeardown(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PEX_TIMER Timer;
    LONG State;

    if (Device == NULL ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        return;
    }
    State = InterlockedCompareExchange(
        &AppleDisplayDcpepWatchdogState, 3, 2);
    if (State == 2 || State == 3) {
        Timer = (PEX_TIMER)InterlockedExchangePointer(
            (PVOID volatile *)&AppleDisplayDcpepWatchdogTimer, NULL);
        if (Timer != NULL)
            (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
    }
    if (InterlockedCompareExchange(
            &AppleDisplayRingWorkRundownCompleted, 1, 0) == 0) {
        ExWaitForRundownProtectionRelease(&AppleDisplayRingWorkRundown);
    }
    (VOID)InterlockedExchange(&AppleDisplayDcpepWatchdogState, 0);
}

static VOID AppleDisplayArmIsrRingInternal(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN Arm)
{
    LONG64 Gate;
    LONG64 ClosedGate;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        InterlockedCompareExchangePointer(
            (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL) != Device) {
        return;
    }
    if (Arm) {
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        if (InterlockedCompareExchange(
                &AppleDisplayDcpepWatchdogState, 0, 0) != 2 ||
            !Device->DcpPlatform.InterruptsReady ||
            Device->DcpPlatform.PollingOnly) {
            AppleDisplayDcpepRingAttach(NULL);
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return;
        }
        Gate = InterlockedCompareExchange64(
            &AppleDisplayIsrAdmissionGate, 0, 0);
        if ((Gate & APPLE_DISPLAY_ISR_ADMISSION_CLOSED) == 0) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return;
        }
        if (Gate != APPLE_DISPLAY_ISR_ADMISSION_CLOSED) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return;
        }
        AppleDisplayDcpepRingAttach(&Device->IsrRing);
        if (InterlockedCompareExchange64(
                &AppleDisplayIsrAdmissionGate, 0,
                APPLE_DISPLAY_ISR_ADMISSION_CLOSED) !=
            APPLE_DISPLAY_ISR_ADMISSION_CLOSED) {
            AppleDisplayDcpepRingAttach(NULL);
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return;
    }

    for (;;) {
        Gate = InterlockedCompareExchange64(
            &AppleDisplayIsrAdmissionGate, 0, 0);
        ClosedGate = Gate | APPLE_DISPLAY_ISR_ADMISSION_CLOSED;
        if (InterlockedCompareExchange64(
                &AppleDisplayIsrAdmissionGate, ClosedGate, Gate) == Gate) {
            break;
        }
    }
    while ((InterlockedCompareExchange64(
                &AppleDisplayIsrAdmissionGate, 0, 0) &
            ~APPLE_DISPLAY_ISR_ADMISSION_CLOSED) != 0) {
        LARGE_INTEGER Delay;

        Delay.QuadPart = -1000;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
}

static NTSTATUS AppleDisplayStopAsyncConsumers(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    ULONG Attempt;
    PVOID Owner;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    Owner = InterlockedCompareExchangePointer(
        (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL);
    if (Owner == NULL)
        return STATUS_SUCCESS;
    if (Owner != Device)
        return STATUS_DEVICE_BUSY;
    /* Reject new timer, DPC, and work-item references before closing the ISR.
     * The ring remains attached until every PASSIVE reader has left, so a
     * read32/read64 pair can never switch to the physical FIFO halfway. */
    (VOID)InterlockedCompareExchange(
        &AppleDisplayDcpepWatchdogState, 3, 2);
    AppleDisplayArmIsrRingInternal(Device, FALSE);
    /* DxgkCbQueueDpc coalesces requests, so the ISR publishes at most one
     * queued callback at a time. Wait for that callback to enter and either
     * acquire rundown or reject the closed epoch before the device can be
     * reused at the same address. */
    for (Attempt = 0; Attempt < 10000u; Attempt++) {
        LARGE_INTEGER Delay;

        if (InterlockedCompareExchange(
                &AppleDisplayDpcQueued, 0, 0) == 0) {
            break;
        }
        Delay.QuadPart = -1000;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &Delay);
    }
    if (Attempt == 10000u)
        return STATUS_DEVICE_BUSY;
    AppleDisplayCursorWorkerTeardown(Device);
    AppleDisplayRingWorkerTeardown(Device);
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayDcpepRingAttach(NULL);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    /* ISR, timer, DPC, and PASSIVE worker ownership is closed. No producer can
     * repopulate the software ring before a later Start reinitializes it. */
    asi_disp_isr_ring_init(&Device->IsrRing);
    return STATUS_SUCCESS;
}

static BOOLEAN AppleDisplayReleaseAsyncOwner(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PVOID Owner;

    if (Device == NULL)
        return FALSE;
    Owner = InterlockedCompareExchangePointer(
        (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, NULL);
    if (Owner == NULL)
        return TRUE;
    if (Owner != Device ||
        InterlockedCompareExchange(
            &AppleDisplayDcpepWatchdogState, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &AppleDisplayCursorAsyncState, 0, 0) != 0 ||
        InterlockedCompareExchange(
            &AppleDisplayRingWorkRundownCompleted, 0, 0) == 0 ||
        InterlockedCompareExchange(
            &AppleDisplayCursorWorkRundownCompleted, 0, 0) == 0) {
        return FALSE;
    }
    return InterlockedCompareExchangePointer(
               (PVOID volatile *)&AppleDisplayAsyncOwner, NULL, Device) ==
           Device;
}

/* Fold the newest WDDM cursor intent into at most one DCP transaction per
 * active refresh interval. DcpRuntimeLock is held by the caller; the short
 * cursor spin lock protects only retained CPU state against pointer DDIs. */
static VOID AppleDisplayPumpCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    APPLE_DISPLAY_ACCEPTED_CURSOR Accepted;
    struct asi_disp_cursor_shape Shape;
    struct asi_disp_cursor_rects Rects;
    ULONG CurrentBuffer;
    ULONG BufferIndex;
    ULONG ShadowIndex;
    uint64_t DesiredGeneration;
    uint64_t SubmittedGeneration;
    uint64_t RejectedGeneration;
    uint64_t ShapeGeneration;
    uint64_t PublishedShapeGeneration;
    uint64_t Now100ns;
    uint64_t Period100ns;
    KIRQL OldIrql;
    INT X;
    INT Y;
    BOOLEAN RequestedVisible;
    BOOLEAN HardwareVisible;
    BOOLEAN HardwareWasVisible;
    BOOLEAN ActiveBufferValid;
    BOOLEAN ShapeValid;
    BOOLEAN NeedShapeCopy;
    BOOLEAN Admitted;
    BOOLEAN Pending;
    NTSTATUS Status;

    if (Device == NULL)
        return;
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.DcpepReady ||
        !Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        return;
    }
    if (asi_disp_swap_presents_closed(&Device->DcpPlatform.Rtkit.Swap)) {
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL)
            Cursor->Uncertain = TRUE;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return;
    }

    Now100ns = KeQueryInterruptTime();
    Period100ns = Device->ActiveVsyncPeriod100ns != 0u
                      ? Device->ActiveVsyncPeriod100ns
                      : 166667u;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    SubmittedGeneration = Cursor != NULL ? Cursor->SubmittedGeneration : 0u;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    AppleDisplayRtkitPlatformQueryCursorPublication(
        &Device->DcpPlatform.Rtkit, SubmittedGeneration, &Accepted, &Pending,
        &RejectedGeneration);

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL)
        Cursor->RejectedGeneration = RejectedGeneration;
    if (Cursor != NULL && Accepted.Valid && Accepted.Generation != 0u &&
        Accepted.Generation != Cursor->ObservedAcceptedGeneration) {
        Cursor->ObservedAcceptedGeneration = Accepted.Generation;
        Cursor->PublishedGeneration = Accepted.Generation;
        Cursor->LastPublishTime100ns = Now100ns;
        Cursor->Rects.src_x = Accepted.SrcX;
        Cursor->Rects.src_y = Accepted.SrcY;
        Cursor->Rects.dst_x = Accepted.DstX;
        Cursor->Rects.dst_y = Accepted.DstY;
        Cursor->Rects.width = Accepted.RectWidth;
        Cursor->Rects.height = Accepted.RectHeight;
        asi_disp_cursor_visibility_commit(
            &Cursor->Visibility, Accepted.Visible != FALSE);
        if (Accepted.Visible) {
            BOOLEAN BufferFound = FALSE;

            for (BufferIndex = 0;
                 BufferIndex < APPLE_DISPLAY_CURSOR_BUFFER_COUNT;
                 BufferIndex++) {
                if (Cursor->Buffers[BufferIndex].Mapping.iova !=
                    Accepted.DeviceAddress) {
                    continue;
                }
                Cursor->ActiveBuffer = BufferIndex;
                Cursor->ActiveBufferValid = TRUE;
                Cursor->PublishedShapeGeneration =
                    Cursor->Buffers[BufferIndex].ShapeGeneration;
                BufferFound = TRUE;
                break;
            }
            if (!BufferFound)
                Cursor->Uncertain = TRUE;
        }
    }
    if (Cursor != NULL && Cursor->SubmittedGeneration != 0u &&
        (Cursor->SubmittedGeneration == Accepted.Generation || !Pending)) {
        Cursor->SubmittedGeneration = 0u;
    }
    if (Cursor == NULL || !Cursor->Allocated || !Cursor->AdmissionOpen ||
        !Cursor->CapabilityReady || Cursor->Uncertain ||
        Cursor->DesiredGeneration == Cursor->RejectedGeneration ||
        Cursor->DesiredGeneration == Cursor->PublishedGeneration ||
        (Cursor->LastAttemptTime100ns != 0u &&
         Now100ns - Cursor->LastAttemptTime100ns < Period100ns)) {
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return;
    }
    /* Account the attempt before clipping, buffer selection, or transport
     * admission. Busy/failure paths therefore cannot turn high-rate input into
     * high-rate global-lock workers. */
    Cursor->LastAttemptTime100ns = Now100ns;
    DesiredGeneration = Cursor->DesiredGeneration;
    SubmittedGeneration = Cursor->SubmittedGeneration;
    if (SubmittedGeneration == DesiredGeneration && Pending) {
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return;
    }
    ShapeGeneration = Cursor->ShapeGeneration;
    PublishedShapeGeneration = Cursor->PublishedShapeGeneration;
    Shape = Cursor->Shape;
    ShapeValid = Cursor->ShapeValid;
    X = Cursor->X;
    Y = Cursor->Y;
    RequestedVisible = Cursor->Visibility.requested_visible != 0u;
    HardwareWasVisible = Cursor->Visibility.hardware_visible != 0u;
    ActiveBufferValid = Cursor->ActiveBufferValid;
    CurrentBuffer = ActiveBufferValid
                        ? Cursor->ActiveBuffer
                        : APPLE_DISPLAY_CURSOR_BUFFER_COUNT;
    ShadowIndex = Cursor->DesiredShadow;
    NeedShapeCopy = ShapeValid &&
                    (!ActiveBufferValid ||
                     ShapeGeneration != PublishedShapeGeneration);
    Cursor->WorkerShadow = NeedShapeCopy
                               ? ShadowIndex
                               : APPLE_DISPLAY_CURSOR_NO_INDEX;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);

    RtlZeroMemory(&Rects, sizeof(Rects));
    HardwareVisible = FALSE;
    if (RequestedVisible && ShapeValid && Device->SourceVisible &&
        Device->DcpPlatform.Rtkit.PanelPowered) {
        if (asi_disp_cursor_clip(
                &Shape, X, Y, Device->FrameBuffer.width,
                Device->FrameBuffer.height, &Rects) !=
            ASI_DISP_CURSOR_OK) {
            goto CursorPumpReleaseShadow;
        }
        HardwareVisible = Rects.visible ? TRUE : FALSE;
    }

    /* If firmware is already hidden, invisible intent is purely local. A
     * later show/source replay bumps the generation and copies the newest
     * shape before making the plane visible. */
    if (!HardwareVisible && !HardwareWasVisible &&
        SubmittedGeneration == 0u) {
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL) {
            Cursor->PublishedGeneration = DesiredGeneration;
            Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
        }
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return;
    }

    BufferIndex = CurrentBuffer;
    if (HardwareVisible && NeedShapeCopy) {
        if (ShadowIndex >= APPLE_DISPLAY_CURSOR_SHADOW_COUNT ||
            AppleDisplaySelectCursorBufferLocked(
                Device, &AppleDisplayCursor, CurrentBuffer,
                &BufferIndex) != STATUS_SUCCESS) {
            goto CursorPumpReleaseShadow;
        }
        RtlCopyMemory(
            AppleDisplayCursor.Buffers[BufferIndex].CpuAddress,
            AppleDisplayCursor.Shadows[ShadowIndex].CpuAddress,
            ASI_DISP_CURSOR_BUFFER_SIZE);
        AppleDisplayCursor.Buffers[BufferIndex].ShapeGeneration =
            ShapeGeneration;
        KeMemoryBarrier();
    }
    if (HardwareVisible &&
        BufferIndex >= APPLE_DISPLAY_CURSOR_BUFFER_COUNT) {
        goto CursorPumpReleaseShadow;
    }

    Admitted = FALSE;
    Status = AppleDisplayRtkitPlatformPublishCursor(
        &Device->DcpPlatform.Rtkit, DesiredGeneration, HardwareVisible,
        HardwareVisible
            ? AppleDisplayCursor.Buffers[BufferIndex].Mapping.iova
            : 0u,
        HardwareVisible ? Shape.surface_width : 0u,
        HardwareVisible ? Shape.surface_height : 0u,
        HardwareVisible ? Shape.stride : 0u,
        Rects.src_x, Rects.src_y, Rects.dst_x, Rects.dst_y,
        Rects.width, Rects.height, &Admitted);
    if (NT_SUCCESS(Status) && Admitted)
        AppleDisplayArmDcpepWatchdogLocked(Device);

    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL) {
        Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
        if (NT_SUCCESS(Status) && Admitted) {
            Cursor->SubmittedGeneration = DesiredGeneration;
        } else if (Status == STATUS_IO_TIMEOUT ||
                   Status == STATUS_DEVICE_PROTOCOL_ERROR) {
            Cursor->Uncertain = TRUE;
        }
    }
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    return;

CursorPumpReleaseShadow:
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor != NULL)
        Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
#else
    UNREFERENCED_PARAMETER(Device);
#endif
}

static VOID AppleDisplayCursorWorker(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = (PAPPLE_DISPLAY_DEVICE)Context;
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    uint64_t Now100ns;
    KIRQL OldIrql;

    (VOID)InterlockedExchange(&AppleDisplayCursorWorkQueued, 0);
    AppleDisplayCursorClearImmediateWake(Device);
    Now100ns = KeQueryInterruptTime();
    if (Device->Started && !Device->ScanoutQuiescing &&
        ExTryToAcquireFastMutex(&Device->DcpRuntimeLock)) {
        AppleDisplayPumpCursorLocked(Device);
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
    } else {
        /* Lock contention is one paced attempt, never a reason to wait behind
         * a present or mailbox drain.  The one-shot timer owns the retry. */
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        Cursor = AppleDisplayCursorForDevice(Device);
        if (Cursor != NULL && Cursor->AdmissionOpen)
            Cursor->LastAttemptTime100ns = Now100ns;
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    }
    AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
    ExReleaseRundownProtection(&AppleDisplayCursorWorkRundown);
}

static VOID AppleDisplayRingWorker(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = (PAPPLE_DISPLAY_DEVICE)Context;
    BOOLEAN NeedPhysicalQuiesce = FALSE;
    uint32_t budget;

    /* Published -> actually running.  Taken before the mutex so a wake that
     * was prompt but then queued behind a present is not misattributed. */
    AppleDisplayAccountSwapWait(
        &AppleDisplayRingWorkerWakeTicks, &AppleDisplayRingWorkerWakeCount,
        &AppleDisplayRingWorkerWakeMax, &AppleDisplayRingWorkQueuedQpc);
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    /* This work item has been dequeued. Permit one successor to cover a DPC,
     * watchdog expiry, or command publication that arrives during this run. */
    (VOID)InterlockedExchange(&AppleDisplayRingWorkQueued, 0);
    {
        uint32_t pushed = asi_dcp_dcpep_runtime_outstanding(
            &Device->DcpPlatform.Rtkit.Dcpep);
        /* Refuse only under a BLOCKING call. A blocking call consumes its own
         * ACK inside its wait, so draining underneath it would steal that ACK.
         * A PUSHED call does the opposite: it consumes nothing, and service()
         * here is the only thing that will ever complete it.
         *
         * Testing call_pending == 0 conflated the two and deadlocked the
         * transport. A pushed A408 leaves call_pending at 1 forever, this
         * worker then refused to run, nothing drained the mailbox, and the
         * level-triggered line stayed asserted: measured 948,927 ISR entries
         * against 990 messages, with presents=54/0 and not one frame. */
        BOOLEAN blocking_call_active =
            Device->DcpPlatform.Rtkit.Dcpep.call_pending > pushed;

        if (Device->Started && !Device->ScanoutQuiescing &&
            Device->DcpPlatform.Rtkit.DcpepReady && !blocking_call_active) {
            /* Bounded only against a peer that never stops talking; the normal
             * exit is the first empty poll. service() both dispatches
             * DCP-initiated callbacks and completes pushed calls, which
             * runtime_poll does not do -- poll only handles the callback
             * direction, so a pushed ACK would sit forever. */
            for (budget = 0u; budget < 64u; budget++) {
                int CoreStatus = asi_dcp_dcpep_runtime_service(
                    &Device->DcpPlatform.Rtkit.Dcpep);

                if (CoreStatus == ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE)
                    break;
                if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK) {
                    AppleDisplayRtkitPlatformFailDcpepCommand(
                        &Device->DcpPlatform.Rtkit, CoreStatus);
                    Device->ScanoutQuiescing = TRUE;
                    AppleDisplayCursorCloseAdmissionLocked(Device);
                    NeedPhysicalQuiesce = TRUE;
                    break;
                }
            }
            AppleDisplayArmDcpepWatchdogLocked(Device);
            if (!NeedPhysicalQuiesce && budget == 64u &&
                !asi_disp_isr_ring_empty(&Device->IsrRing)) {
                AppleDisplayQueueRingWorker(
                    Device, APPLE_DISPLAY_RING_WAKE_DPC);
            }
        } else {
            AppleDisplayCancelDcpepWatchdog();
        }
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (NeedPhysicalQuiesce)
        (VOID)AppleDisplayBeginScanoutQuiesce(Device);
    AppleDisplayDrainPresentCallbacks(Device);
    AppleDisplayRingConsumerLeave();
}

static VOID AppleDisplayQueueRingWorker(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ ULONG WakeSource)
{
    if (!AppleDisplayRingConsumerEnter(Device))
        return;
    if (!Device->Started || Device->ScanoutQuiescing ||
        InterlockedCompareExchange(&AppleDisplayRingWorkQueued, 1, 0) != 0) {
        AppleDisplayRingConsumerLeave();
        return;
    }
    /* This work item is the ONLY thing that reads a DCP reply, and it runs on
     * the shared low-priority DelayedWorkQueue.  Every A407 ack, A408 ack and
     * D589 in a present waits out this boundary, so measure it and record who
     * opened it. */
    if (WakeSource < APPLE_DISPLAY_RING_WAKE_SOURCE_COUNT) {
        (VOID)InterlockedIncrement64(
            &AppleDisplayRingWorkerWakeSource[WakeSource]);
    }
    AppleDisplayArmSwapWait(&AppleDisplayRingWorkQueuedQpc);
    /* The queued worker owns the rundown reference acquired above. */
    ExQueueWorkItem(&AppleDisplayRingWorkItem, DelayedWorkQueue);
}

static VOID AppleDisplayQueueRingWorkerLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    AppleDisplayArmDcpepWatchdogLocked(Device);
    AppleDisplayQueueRingWorker(Device, APPLE_DISPLAY_RING_WAKE_PRESENT);
}

static VOID AppleDisplayDpcRoutine(_In_ const PVOID MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    BOOLEAN Entered;

    Entered = AppleDisplayRingConsumerEnter(Device);
    (VOID)InterlockedExchange(&AppleDisplayDpcQueued, 0);
    if (!Entered) {
        return;
    }
    AppleDisplayDcpepPumpWake();
    /* Hand what the ISR captured to a PASSIVE consumer. Only fires when the
     * ISR actually pushed, so an idle desktop queues nothing. */
    if (!asi_disp_isr_ring_empty(&Device->IsrRing))
        AppleDisplayQueueRingWorker(Device, APPLE_DISPLAY_RING_WAKE_DPC);
    AppleDisplayDrainPresentCallbacks(Device);
    if (!Device->EmbeddedSuppressNotifyDpc) {
        Device->DxgkInterface.DxgkCbNotifyDpc(
            Device->DxgkInterface.DeviceHandle);
    }
    AppleDisplayRingConsumerLeave();
}

static NTSTATUS AppleDisplaySetPowerState(_In_ const PVOID MiniportDeviceContext,
                                          _In_ ULONG DeviceUid,
                                          _In_ DEVICE_POWER_STATE DevicePowerState,
                                          _In_ POWER_ACTION ActionType)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    NTSTATUS Status = STATUS_SUCCESS;
    NTSTATUS PowerStatus;
    NTSTATUS QuiesceStatus;
    NTSTATUS BrightnessStatus;
    struct apple_display_runtime_telemetry_v1 BrightnessSnapshot;
    BOOLEAN Crashed;
    BOOLEAN IsResume = FALSE;
    BOOLEAN PublishResumeRate = FALSE;
    BOOLEAN PublishBrightness = FALSE;
    ULONG ResumeSelectedFps = 0;

    UNREFERENCED_PARAMETER(ActionType);

    if (Device == NULL || DevicePowerState < PowerDeviceD0 ||
        DevicePowerState > PowerDeviceD3) {
        return STATUS_INVALID_PARAMETER;
    }
    if (DeviceUid != APPLE_DISPLAY_CHILD_UID &&
        DeviceUid != DISPLAY_ADAPTER_HW_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    /* Dxgkrnl may issue power notifications after StopDevice while another
     * display driver is starting.  An inactive miniport owns no hardware and
     * must not let stale D3 bookkeeping turn that notification into a
     * DEVICE_NOT_READY failure. */
    if (!Device->Started || Device->ScanoutQuiescing) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_SUCCESS;
    }
    if (!Device->DcpTakeoverActive) {
        /* POST-only scanout is self-sustaining and has no power channel. */
        goto Exit;
    }
    if (DeviceUid == APPLE_DISPLAY_CHILD_UID) {
        BOOLEAN WasPowered;

        if (AppleDisplayRtkitPlatformHasCrashed(
                &Device->DcpPlatform.Rtkit)) {
            Status = STATUS_DEVICE_HARDWARE_ERROR;
            goto Exit;
        }
        if (!Device->DcpPlatform.Rtkit.IbootReady) {
            /* Adapter power transitions may quiesce before/after the child
             * notification. Boot restores the panel on the matching D0. */
            goto Exit;
        }
        WasPowered = Device->DcpPlatform.Rtkit.PanelPowered;
        Status = AppleDisplayRtkitPlatformSetPanelPower(
            &Device->DcpPlatform.Rtkit,
            DevicePowerState == PowerDeviceD0 ? TRUE : FALSE);
        if (NT_SUCCESS(Status) &&
            (DevicePowerState != PowerDeviceD0 || !WasPowered)) {
            AppleDisplayCursorFirmwareStateLostLocked(Device, TRUE);
        }
        if (Device->BrightnessInterfaceEnabled && NT_SUCCESS(Status) &&
            WasPowered != Device->DcpPlatform.Rtkit.PanelPowered) {
            AppleDisplayBrightnessMarkPendingLocked(Device);
            Device->RuntimeTelemetry.last_brightness_status =
                (int32_t)STATUS_PENDING;
            Device->RuntimeTelemetry.sampled |=
                APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
            PublishBrightness = TRUE;
        }
        if (NT_SUCCESS(Status) && DevicePowerState == PowerDeviceD0 &&
            !WasPowered) {
            /* A real off->on transition republishes the boot/inherited
             * surface. A redundant D0 does not, so it must preserve the
             * current external-active ownership. */
            asi_disp_scanout_state_restore_inherited(
                &Device->ScanoutState);
            Status = AppleDisplayReplayCursorLocked(Device);
            if (!NT_SUCCESS(Status))
                goto Exit;
        }
        if (Device->BrightnessInterfaceEnabled && NT_SUCCESS(Status) &&
            DevicePowerState == PowerDeviceD0 &&
            Device->DcpPlatform.Rtkit.DcpepReady &&
            (Device->BrightnessUpdatePending ||
             Device->DcpPlatform.Rtkit.BrightnessUpdatePending)) {
            BrightnessStatus =
                AppleDisplayBrightnessApplyDesiredLocked(Device);
            Device->RuntimeTelemetry.last_brightness_status =
                (int32_t)BrightnessStatus;
            Device->RuntimeTelemetry.sampled |=
                APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
            PublishBrightness = TRUE;
        }
        goto Exit;
    }
    if (DevicePowerState == PowerDeviceD0) {
        uint32_t ResolvedRefreshHz = 0;

        IsResume = Device->AdapterPowerState != PowerDeviceD0;
        Crashed = AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit);
        if (Device->DcpPlatform.Rtkit.IbootReady && !Crashed) {
            ResumeSelectedFps =
                Device->DcpPlatform.Rtkit.SelectedTimingFps16_16;
            if (asi_disp_j414s_select_fixed_refresh(
                    TRUE,
                    Device->DcpPlatform.Rtkit.IomfbClientOpen != FALSE,
                    Device->ActiveFixed120Enabled != FALSE,
                    ResumeSelectedFps, &ResolvedRefreshHz) != ASI_DISP_OK ||
                ResolvedRefreshHz != Device->ActiveRefreshHz ||
                ResumeSelectedFps != Device->ActiveDcpTimingFps16_16) {
                Status = STATUS_GRAPHICS_INVALID_FREQUENCY;
                PowerStatus = AppleDisplayRtkitPlatformSetPanelPower(
                    &Device->DcpPlatform.Rtkit, FALSE);
                if (!NT_SUCCESS(PowerStatus)) {
                    Status = PowerStatus;
                } else {
                    QuiesceStatus = AppleDisplayRtkitPlatformQuiesce(
                        &Device->DcpPlatform.Rtkit);
                    if (!NT_SUCCESS(QuiesceStatus)) {
                        Status = QuiesceStatus;
                    } else {
                        AppleDisplayCursorFirmwareStateLostLocked(
                            Device, TRUE);
                    }
                }
                if (IsResume) {
                    (VOID)InterlockedIncrement(
                        &Device->RefreshResumeRateMismatchCount);
                    PublishResumeRate = TRUE;
                }
                goto Exit;
            }
            if (IsResume) {
                (VOID)InterlockedIncrement(
                    &Device->RefreshResumeSuccessCount);
                PublishResumeRate = TRUE;
            }
            if (Device->BrightnessInterfaceEnabled &&
                Device->DcpPlatform.Rtkit.DcpepReady &&
                (Device->BrightnessUpdatePending ||
                 Device->DcpPlatform.Rtkit.BrightnessUpdatePending)) {
                BrightnessStatus =
                    AppleDisplayBrightnessApplyDesiredLocked(Device);
                Device->RuntimeTelemetry.last_brightness_status =
                    (int32_t)BrightnessStatus;
                Device->RuntimeTelemetry.sampled |=
                    APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
                PublishBrightness = TRUE;
            }
            if (IsResume &&
                Device->AdapterPowerState != PowerDeviceD3) {
                Status = AppleDisplayReplayCursorLocked(Device);
            }
            goto Exit;
        }
        if (Device->DcpPlatform.Rtkit.Booted ||
            Device->DcpPlatform.Rtkit.Transport.rtkit.booted) {
            Status = AppleDisplayRtkitPlatformQuiesce(
                &Device->DcpPlatform.Rtkit);
            if (!NT_SUCCESS(Status)) {
                DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                           "AppleDisplay: DCP resume quiesce failed "
                           "crashed=%u status=%x\n",
                           Crashed ? 1u : 0u, Status);
                goto Exit;
            }
            AppleDisplayCursorFirmwareStateLostLocked(Device, TRUE);
        }
        if (Device->BrightnessInterfaceEnabled) {
            AppleDisplayBrightnessMarkPendingLocked(Device);
            Device->RuntimeTelemetry.last_brightness_status =
                (int32_t)STATUS_PENDING;
            Device->RuntimeTelemetry.sampled |=
                APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
            PublishBrightness = TRUE;
        }
        /* Re-read the knob on resume so it is never cached across a boot. */
        Device->DcpPlatform.Rtkit.DcpClientMode =
            AppleDisplayDcpClientMode(Device);
        Status = AppleDisplayRtkitPlatformBoot(
            &Device->DcpPlatform.Rtkit,
            Device->ActiveFixed120Enabled);
        if (!NT_SUCCESS(Status)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: DCP resume failed stage=%lu status=%x\n",
                       Device->DcpPlatform.Rtkit.BootStage, Status);
        } else {
            ResumeSelectedFps =
                Device->DcpPlatform.Rtkit.SelectedTimingFps16_16;
            if (asi_disp_j414s_select_fixed_refresh(
                    TRUE,
                    Device->DcpPlatform.Rtkit.IomfbClientOpen != FALSE,
                    Device->ActiveFixed120Enabled != FALSE,
                    ResumeSelectedFps, &ResolvedRefreshHz) != ASI_DISP_OK ||
                ResolvedRefreshHz != Device->ActiveRefreshHz ||
                ResumeSelectedFps != Device->ActiveDcpTimingFps16_16) {
                NTSTATUS MismatchStatus =
                    STATUS_GRAPHICS_INVALID_FREQUENCY;

                PowerStatus = AppleDisplayRtkitPlatformSetPanelPower(
                    &Device->DcpPlatform.Rtkit, FALSE);
                if (!NT_SUCCESS(PowerStatus)) {
                    Status = PowerStatus;
                } else {
                    QuiesceStatus = AppleDisplayRtkitPlatformQuiesce(
                        &Device->DcpPlatform.Rtkit);
                    if (NT_SUCCESS(QuiesceStatus)) {
                        AppleDisplayCursorFirmwareStateLostLocked(
                            Device, TRUE);
                        Status = MismatchStatus;
                    } else {
                        Status = QuiesceStatus;
                    }
                }
                if (IsResume) {
                    (VOID)InterlockedIncrement(
                        &Device->RefreshResumeRateMismatchCount);
                }
            } else {
                /* Boot always republishes the boot/inherited surface. */
                asi_disp_scanout_state_restore_inherited(
                    &Device->ScanoutState);
                if (Device->BrightnessInterfaceEnabled &&
                    Device->DcpPlatform.Rtkit.DcpepReady) {
                    BrightnessStatus =
                        AppleDisplayBrightnessApplyDesiredLocked(Device);
                    Device->RuntimeTelemetry.last_brightness_status =
                        (int32_t)BrightnessStatus;
                }
                if (Device->AdapterPowerState != PowerDeviceD3)
                    Status = AppleDisplayReplayCursorLocked(Device);
                if (IsResume) {
                    (VOID)InterlockedIncrement(
                        &Device->RefreshResumeSuccessCount);
                }
            }
            if (IsResume)
                PublishResumeRate = TRUE;
        }
        if (IsResume && !NT_SUCCESS(Status))
            PublishResumeRate = TRUE;
        goto Exit;
    }

    if (!Device->DcpPlatform.Rtkit.Booted &&
        !Device->DcpPlatform.Rtkit.Transport.rtkit.booted) {
        if (Device->BrightnessInterfaceEnabled) {
            AppleDisplayBrightnessMarkPendingLocked(Device);
            Device->RuntimeTelemetry.last_brightness_status =
                (int32_t)STATUS_PENDING;
            Device->RuntimeTelemetry.sampled |=
                APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
            PublishBrightness = TRUE;
        }
        goto Exit;
    }

    PowerStatus = STATUS_SUCCESS;
    if (Device->DcpPlatform.Rtkit.IbootReady) {
        PowerStatus = AppleDisplayRtkitPlatformSetPanelPower(
            &Device->DcpPlatform.Rtkit, FALSE);
    }
    if (!NT_SUCCESS(PowerStatus)) {
        Status = PowerStatus;
        goto Exit;
    }
    QuiesceStatus =
        AppleDisplayRtkitPlatformQuiesce(&Device->DcpPlatform.Rtkit);
    if (!NT_SUCCESS(QuiesceStatus)) {
        Status = QuiesceStatus;
        goto Exit;
    }
    AppleDisplayCursorFirmwareStateLostLocked(Device, TRUE);
    /* Only a successful panel power-off followed by transport quiesce is
     * a conservative retirement barrier without flip-complete IRQs. */
    asi_disp_scanout_state_retire_all(&Device->ScanoutState);
    if (Device->BrightnessInterfaceEnabled) {
        AppleDisplayBrightnessMarkPendingLocked(Device);
        Device->RuntimeTelemetry.last_brightness_status =
            (int32_t)STATUS_PENDING;
        Device->RuntimeTelemetry.sampled |=
            APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
        PublishBrightness = TRUE;
    }
    Status = STATUS_SUCCESS;

Exit:
    if (NT_SUCCESS(Status) && DeviceUid == DISPLAY_ADAPTER_HW_ID) {
        if (DevicePowerState == PowerDeviceD0 &&
            Device->AdapterPowerState == PowerDeviceD3) {
            /* WDDM defines every target invisible after D3 resume until the
             * VidPN manager explicitly enables it again. Make the physical
             * scanout match that state, including the POST-only path. */
            Status = AppleDisplaySetSourceVisibilityLocked(Device, FALSE);
        }
        if (NT_SUCCESS(Status)) {
            Device->AdapterPowerState = DevicePowerState;
        }
    }
    if (PublishBrightness)
        AppleDisplayRuntimeTelemetrySnapshotLocked(
            Device, &BrightnessSnapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    if (PublishBrightness)
        AppleDisplayPublishRuntimeTelemetry(
            Device, &BrightnessSnapshot, FALSE);
    if (PublishResumeRate) {
        (VOID)InterlockedExchange(
            &Device->RefreshResumeLastStatus, (LONG)Status);
        (VOID)InterlockedExchange(
            &Device->RefreshResumeSelectedFps16_16,
            (LONG)ResumeSelectedFps);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagRefreshResumeSuccess",
            (ULONG)InterlockedCompareExchange(
                &Device->RefreshResumeSuccessCount, 0, 0), FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagRefreshResumeMismatch",
            (ULONG)InterlockedCompareExchange(
                &Device->RefreshResumeRateMismatchCount, 0, 0), FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagRefreshResumeSelectedFps",
            ResumeSelectedFps, FALSE);
        AppleDisplayWriteDiagValue(
            Device, L"AgxDiagRefreshResumeStatus", (ULONG)Status, TRUE);
    }
    AppleDisplayDrainPresentCallbacks(Device);
    return Status;
}

/* Phase one of display teardown.  It closes new Map/Present calls, obtains
 * the physical panel-off + RTKit barrier, and leaves the paired DART runtime
 * and scanout handles alive so the owner can call UnmapScanout.  The ordinary
 * StopDevice is phase two and continues to require an empty ScanoutList. */
NTSTATUS AppleDisplayBeginScanoutQuiesce(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    NTSTATUS QuiesceStatus = STATUS_SUCCESS;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    Device->ScanoutQuiescing = TRUE;
    AppleDisplayCursorCloseAdmissionLocked(Device);
    (VOID)AppleDisplayInterfaceCloseAdmission(Device);
    if (Device->ScanoutQuiesced &&
        Device->DcpPlatform.Rtkit.QuiesceComplete) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayDrainPresentCallbacks(Device);
        return STATUS_SUCCESS;
    }
    QuiesceStatus = AppleDisplayEnsureRetirementBarrierLocked(
        Device, FALSE);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayDrainPresentCallbacks(Device);
    return QuiesceStatus;
}

static NTSTATUS AppleDisplayNotifyAcpiEvent(_In_ const PVOID MiniportDeviceContext,
                                            _In_ DXGK_EVENT_TYPE EventType,
                                            _In_ ULONG Event, _In_ PVOID Argument,
                                            _Out_ PULONG AcpiFlags)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(EventType);
    UNREFERENCED_PARAMETER(Event);
    UNREFERENCED_PARAMETER(Argument);
    if (AcpiFlags != NULL) {
        *AcpiFlags = 0;
    }
    return STATUS_SUCCESS;
}

static VOID AppleDisplayResetDevice(_In_ const PVOID MiniportDeviceContext)
{
    /* Scanout is self-sustaining. Polling DCP is illegal here; an external
     * v2 consumer must restore inherited scanout before a deliberate reset.
     * A GPU TDR halts AGX, not the independent DCP ASC, so DCP retains any
     * live cursor mapping until PnP stop or adapter D3 obtains its barrier. */
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);

    if (Device != NULL) {
        (VOID)InterlockedExchange(
            &Device->ChildConnectState,
            APPLE_DISPLAY_CHILD_CONNECT_OFFLINE);
        (VOID)InterlockedExchange(&Device->ChildConnected, 0);
        (VOID)KeCancelTimer(&Device->ChildConnectTimer);
        (VOID)KeRemoveQueueDpc(&Device->ChildConnectTimerDpc);
    }
}

static VOID AppleDisplayUnload(VOID)
{
}

/* InterfaceReferenceCount is also the admission gate. The high bit closes
 * new QueryInterface publications; the low bits count every returned or
 * subsequently duplicated interface. Existing holders may add a reference
 * after closure, but Remove cannot free the context until the low bits reach
 * zero. */
static BOOLEAN AppleDisplayInterfaceReferenceInternal(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ BOOLEAN AllowClosed)
{
    LONG Desired;
    LONG Observed;
    LONG References;

    if (Device == NULL)
        return FALSE;
    for (;;) {
        Observed = InterlockedCompareExchange(
            &Device->InterfaceReferenceCount, 0, 0);
        References = Observed & APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
        if ((!AllowClosed &&
             (Observed & APPLE_DISPLAY_INTERFACE_CLOSED) != 0) ||
            (AllowClosed && References == 0 &&
             (Observed & APPLE_DISPLAY_INTERFACE_CLOSED) != 0) ||
            References == APPLE_DISPLAY_INTERFACE_REFERENCE_MASK) {
            return FALSE;
        }
        Desired = (Observed & APPLE_DISPLAY_INTERFACE_CLOSED) |
                  (References + 1);
        if (InterlockedCompareExchange(
                &Device->InterfaceReferenceCount, Desired, Observed) ==
            Observed) {
            return TRUE;
        }
    }
}

static BOOLEAN AppleDisplayInterfaceTryReference(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayInterfaceReferenceInternal(Device, FALSE);
}

static VOID AppleDisplayInterfaceOpenAdmission(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Desired;
    LONG Observed;

    if (Device == NULL)
        return;
    do {
        Observed = InterlockedCompareExchange(
            &Device->InterfaceReferenceCount, 0, 0);
        Desired = Observed & APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
    } while (InterlockedCompareExchange(
                 &Device->InterfaceReferenceCount, Desired, Observed) !=
             Observed);
}

static LONG AppleDisplayInterfaceCloseAdmission(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    LONG Desired;
    LONG Observed;

    if (Device == NULL)
        return 0;
    do {
        Observed = InterlockedCompareExchange(
            &Device->InterfaceReferenceCount, 0, 0);
        Desired = Observed | APPLE_DISPLAY_INTERFACE_CLOSED;
    } while (InterlockedCompareExchange(
                 &Device->InterfaceReferenceCount, Desired, Observed) !=
             Observed);
    return Desired & APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
}

static LONG AppleDisplayInterfaceReferenceCount(
    _In_ PAPPLE_DISPLAY_DEVICE Device)
{
    if (Device == NULL)
        return 0;
    return InterlockedCompareExchange(
               &Device->InterfaceReferenceCount, 0, 0) &
           APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
}

static VOID AppleDisplayInterfaceReference(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (!AppleDisplayInterfaceReferenceInternal(Device, TRUE)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: GPU interface reference overflow\n");
    }
}

static VOID AppleDisplayInterfaceDereference(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    LONG Desired;
    LONG Observed;
    LONG References;

    if (Device == NULL) {
        return;
    }
    for (;;) {
        Observed = InterlockedCompareExchange(
            &Device->InterfaceReferenceCount, 0, 0);
        References = Observed & APPLE_DISPLAY_INTERFACE_REFERENCE_MASK;
        if (References == 0) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: GPU interface reference underflow\n");
            return;
        }
        Desired = (Observed & APPLE_DISPLAY_INTERFACE_CLOSED) |
                  (References - 1);
        if (InterlockedCompareExchange(
                &Device->InterfaceReferenceCount, Desired, Observed) ==
            Observed) {
            return;
        }
    }
}

static NTSTATUS AppleDisplayGetPossibleBrightness(
    _In_ PVOID Context, _In_ ULONG BufferSize, _Out_ PUCHAR LevelCount,
    _Out_writes_bytes_to_(BufferSize, *LevelCount) PUCHAR BrightnessLevels)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    struct apple_display_runtime_telemetry_v1 Snapshot;
    int CoreStatus;
    NTSTATUS Status;

    if (Device == NULL || LevelCount == NULL || BrightnessLevels == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    CoreStatus = asi_disp_brightness_fill_levels(
        BufferSize, LevelCount, BrightnessLevels);
    Status = CoreStatus == ASI_DISP_BRIGHTNESS_OK
                 ? STATUS_SUCCESS
                 : (CoreStatus == ASI_DISP_BRIGHTNESS_ERR_RANGE
                        ? STATUS_BUFFER_TOO_SMALL
                        : STATUS_INVALID_PARAMETER);
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_get_possible_calls++;
    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot,
                                        !NT_SUCCESS(Status));
    return Status;
}

static NTSTATUS AppleDisplaySetBrightness(_In_ PVOID Context,
                                           _In_ UCHAR Brightness)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    struct apple_display_runtime_telemetry_v1 Snapshot;
    uint32_t Nits;
    uint32_t Dac;
    int CoreStatus;
    NTSTATUS Status;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    CoreStatus = asi_disp_brightness_percent_to_dac(
        Brightness, ASI_DISP_J414S_MAX_SDR_NITS, &Nits, &Dac);
    if (CoreStatus != ASI_DISP_BRIGHTNESS_OK)
        return STATUS_INVALID_PARAMETER;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_set_calls++;
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->BrightnessInterfaceEnabled) {
        Status = STATUS_DEVICE_NOT_READY;
    } else {
        Device->DesiredBrightnessPercent = Brightness;
        Device->DesiredBrightnessNits = Nits;
        Device->DesiredBrightnessDac = Dac;
        AppleDisplayBrightnessMarkPendingLocked(Device);
        if (Device->DcpPlatform.Rtkit.DcpepReady &&
            Device->DcpPlatform.Rtkit.IbootReady &&
            Device->DcpPlatform.Rtkit.PanelPowered &&
            !AppleDisplayRtkitPlatformHasCrashed(
                &Device->DcpPlatform.Rtkit)) {
            Status = AppleDisplayBrightnessApplyDesiredLocked(Device);
        } else {
            /* The v1 interface can outlive a D3 firmware epoch.  Accept and
             * cache policy changes while off; D0 replays the exact DAC. */
            Status = STATUS_SUCCESS;
        }
    }
    if (!NT_SUCCESS(Status))
        Device->RuntimeTelemetry.brightness_set_failures++;
    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, TRUE);
    return Status;
}

static NTSTATUS AppleDisplayGetBrightness(_In_ PVOID Context,
                                           _Out_ PUCHAR Brightness)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    struct apple_display_runtime_telemetry_v1 Snapshot;
    NTSTATUS Status;

    if (Device == NULL || Brightness == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_get_calls++;
    /* Never fail a read.  dxgkrnl calls GetBrightness once, immediately after
     * acquiring the interface, to seed its state -- and a single failure there
     * makes it drop brightness for the whole boot (measured: query accepted,
     * GetPossibleBrightness ok, GetBrightness STATUS_DEVICE_NOT_READY, and
     * WmiMonitorBrightness still "Not supported").  A cached level always
     * exists: it is seeded at start and re-applied on every D0, so reporting it
     * is accurate even while the firmware epoch is briefly down. */
    *Brightness = (UCHAR)Device->DesiredBrightnessPercent;
    Status = STATUS_SUCCESS;
    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot, FALSE);
    return Status;
}

/* This adapter enumerates exactly one display child, so a brightness call can
 * only ever be about that panel.  Refusing an unexpected ChildUid would only
 * reintroduce the false negative that kept Windows from exposing brightness. */
#define AGXW_DISPLAY_UNUSED_CHILD(x) ((void)(x))

#define APPLE_DISPLAY_BRIGHTNESS_POLICY_SMOOTH 0x01u
#define APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_SHIFT 1u
#define APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_MASK 0x0eu

/* Why the interface query is NOT gated on panel readiness
 * -------------------------------------------------------
 * dxgkrnl asks for the brightness interface ONCE, early in adapter start, and
 * never retries.  Gating the query on DcpTakeoverActive/DcpepReady/IbootReady
 * therefore loses the race permanently: the query was answered
 * STATUS_DEVICE_NOT_READY and Windows exposed no brightness control for the
 * rest of the boot (WmiMonitorBrightness "Not supported"), even though the
 * panel came up seconds later and the DAC was in fact programmed.
 *
 * Handing out the interface is cheap and reversible; readiness belongs on the
 * individual entry points, which already deal with it -- the setter caches the
 * requested level while the firmware epoch is down and D0 replays the exact
 * DAC word.  Only a crashed RTKit endpoint is refused here, because nothing
 * later can recover from it.
 * ------------------------------------------------------------------------- */

/* ---------------------------------------------------------------------------
 * DXGK_BRIGHTNESS_INTERFACE_2 / _3
 *
 * Version 1 is a percent-indexed legacy interface.  Windows asks for the
 * highest version it knows FIRST and only falls back on STATUS_NOT_SUPPORTED,
 * so a v1-only miniport is refused up front and the OS ends up with no
 * brightness control at all (measured: brightness_interface_queries=1,
 * rejections=1, last_brightness_status=0xC00000BB).
 *
 * v3 is millinit-based, which is what this panel natively wants -- the DCP DAC
 * word is derived from nits, so v3 avoids the percent round-trip entirely and
 * is also the interface HDR brightness is expressed through.
 * ------------------------------------------------------------------------- */

/* Apply an absolute nits level, mirroring the v1 setter's readiness rules. */
static NTSTATUS AppleDisplayBrightnessApplyNitsLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ uint32_t Nits)
{
    uint32_t Percent = 0u;
    uint32_t Dac = 0u;

    if (asi_disp_brightness_nits_to_dac(Nits, &Dac) !=
        ASI_DISP_BRIGHTNESS_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    if (asi_disp_brightness_nits_to_percent(
            Nits, ASI_DISP_J414S_MAX_SDR_NITS, &Percent) !=
        ASI_DISP_BRIGHTNESS_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->BrightnessInterfaceEnabled) {
        return STATUS_DEVICE_NOT_READY;
    }
    Device->DesiredBrightnessPercent = Percent;
    Device->DesiredBrightnessNits = Nits;
    Device->DesiredBrightnessDac = Dac;
    AppleDisplayBrightnessMarkPendingLocked(Device);
    if (Device->DcpPlatform.Rtkit.DcpepReady &&
        Device->DcpPlatform.Rtkit.IbootReady &&
        Device->DcpPlatform.Rtkit.PanelPowered &&
        !AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit)) {
        return AppleDisplayBrightnessApplyDesiredLocked(Device);
    }
    /* Accept and cache while the firmware epoch is down; D0 replays the DAC. */
    return STATUS_SUCCESS;
}

static VOID AppleDisplayBrightnessFillCaps(
    _In_ BOOLEAN Nits, _Out_ DXGK_BRIGHTNESS_CAPS *Caps)
{
    RtlZeroMemory(Caps, sizeof(*Caps));
    /* No ramp engine: a level change is one DAC write, so smooth transitions
     * are not claimed.  No ambient light sensor is wired to this path either,
     * so adaptive brightness stays off.  Only v3 speaks millinits. */
    Caps->SmoothBrightness = 0u;
    Caps->AdaptiveBrightness = 0u;
    Caps->NitsBrightness = Nits ? 1u : 0u;
}

static NTSTATUS AppleDisplayBrightnessRecord(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device, _In_ NTSTATUS Status,
    _In_ BOOLEAN Force)
{
    struct apple_display_runtime_telemetry_v1 Snapshot;

    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot,
                                        Force || !NT_SUCCESS(Status));
    return Status;
}

static NTSTATUS AppleDisplayGetBrightnessCaps(
    _In_ PVOID Context, _Out_ DXGK_BRIGHTNESS_CAPS *BrightnessCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || BrightnessCaps == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleDisplayBrightnessFillCaps(FALSE, BrightnessCaps);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayGetBrightnessCaps3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ DXGK_BRIGHTNESS_CAPS *pBrightnessCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    if (Device == NULL || pBrightnessCaps == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleDisplayBrightnessFillCaps(TRUE, pBrightnessCaps);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplaySetBrightnessState(
    _In_ PVOID Context, _In_ DXGK_BRIGHTNESS_STATE *BrightnessState)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || BrightnessState == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->BrightnessInterfaceEnabled) {
        return AppleDisplayBrightnessRecord(
            Device, STATUS_DEVICE_NOT_READY, TRUE);
    }
    if (BrightnessState->SmoothBrightness)
        Device->BrightnessPolicy |= APPLE_DISPLAY_BRIGHTNESS_POLICY_SMOOTH;
    else
        Device->BrightnessPolicy &=
            (UCHAR)~APPLE_DISPLAY_BRIGHTNESS_POLICY_SMOOTH;
    return AppleDisplayBrightnessRecord(Device, STATUS_SUCCESS, FALSE);
}

static NTSTATUS AppleDisplayBrightnessSetOptimizationCommon(
    _In_ PVOID Context, _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    /* Compare numerically: DxgkBacklightOptimizationEDR only exists when the
     * headers are compiled at DXGKDDI_INTERFACE_VERSION >= WDDM2_2, and an
     * enum-to-enum compare against a lower ceiling is a -Werror diagnostic. */
    if ((ULONG)Level > 4u)
        return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->BrightnessInterfaceEnabled) {
        return AppleDisplayBrightnessRecord(
            Device, STATUS_DEVICE_NOT_READY, TRUE);
    }
    /* Recorded, not acted on: this panel has no driver-side content-adaptive
     * dimming, so every level is honoured as "no reduction" and
     * GetBacklightReduction reports the user setting unchanged.  Accepting the
     * call is required -- refusing it makes Windows treat the whole interface
     * as broken. */
    Device->BrightnessPolicy =
        (UCHAR)((Device->BrightnessPolicy &
                 ~APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_MASK) |
                (((UCHAR)Level << APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_SHIFT) &
                 APPLE_DISPLAY_BRIGHTNESS_POLICY_OPT_MASK));
    return AppleDisplayBrightnessRecord(Device, STATUS_SUCCESS, FALSE);
}

static NTSTATUS AppleDisplaySetBacklightOptimization(
    _In_ PVOID Context, _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    return AppleDisplayBrightnessSetOptimizationCommon(Context, Level);
}

static NTSTATUS AppleDisplaySetBacklightOptimization3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    return AppleDisplayBrightnessSetOptimizationCommon(Context, Level);
}

static NTSTATUS AppleDisplayGetBacklightReduction(
    _In_ PVOID Context, _Out_ DXGK_BACKLIGHT_INFO *BacklightInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    ULONG Index;

    if (Device == NULL || BacklightInfo == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(BacklightInfo, sizeof(*BacklightInfo));
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    /* No reduction is ever applied, so effective == user setting.  Both are
     * expressed in hundredths of a percent. */
    BacklightInfo->BacklightUsersetting =
        (USHORT)(Device->DesiredBrightnessPercent * 100u);
    BacklightInfo->BacklightEffective = BacklightInfo->BacklightUsersetting;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    /* Identity gamma: the ramp is what the OS would have to undo, and this
     * driver reduces nothing. */
    for (Index = 0; Index < 256u; Index++) {
        USHORT Value = (USHORT)((Index << 8) | Index);

        BacklightInfo->GammaRamp.Red[Index] = Value;
        BacklightInfo->GammaRamp.Green[Index] = Value;
        BacklightInfo->GammaRamp.Blue[Index] = Value;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplaySetBrightness3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _In_ PDXGK_BRIGHTNESS_SET_IN pIn)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    uint32_t Nits;
    NTSTATUS Status;

    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    if (Device == NULL || pIn == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Round to the nearest nit; the DAC has no finer resolution and truncating
     * would make the slider drift down one nit per adjustment. */
    Nits = (uint32_t)((pIn->BrightnessMillinits + 500u) / 1000u);
    if (Nits < ASI_DISP_BRIGHTNESS_MIN_NITS)
        Nits = ASI_DISP_BRIGHTNESS_MIN_NITS;
    if (Nits > ASI_DISP_J414S_MAX_SDR_NITS)
        Nits = ASI_DISP_J414S_MAX_SDR_NITS;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_set_calls++;
    Status = AppleDisplayBrightnessApplyNitsLocked(Device, Nits);
    if (!NT_SUCCESS(Status))
        Device->RuntimeTelemetry.brightness_set_failures++;
    return AppleDisplayBrightnessRecord(Device, Status, TRUE);
}

static NTSTATUS AppleDisplayGetBrightness3(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_OUT pOut)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    NTSTATUS Status;

    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    if (Device == NULL || pOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(pOut, sizeof(*pOut));
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_get_calls++;
    /* Same rule as the v1/v2 getter: a read never fails.  No ramp engine, so
     * the applied level is always the target. */
    pOut->CurrentBrightnessMillinits = Device->AppliedBrightnessNits * 1000u;
    pOut->TargetBrightnessMillinits = Device->DesiredBrightnessNits * 1000u;
    Status = STATUS_SUCCESS;
    return AppleDisplayBrightnessRecord(Device, Status, FALSE);
}

static NTSTATUS AppleDisplayGetNitRanges(
    _In_ PVOID Context, _In_ ULONG ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_NIT_RANGES_OUT pOut)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    AGXW_DISPLAY_UNUSED_CHILD(ChildUid);
    if (Device == NULL || pOut == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(pOut, sizeof(*pOut));
    /* One continuous SDR range in 1-nit steps.  A second, brighter range would
     * be how HDR headroom is declared once the panel is driven above SDR. */
    pOut->NormalRangeCount = 1u;
    pOut->RangeCount = 1u;
    pOut->PreferredMaximumBrightness =
        ASI_DISP_J414S_MAX_SDR_NITS * 1000u;
    pOut->SupportedRanges[0].MinimumLevelMillinit =
        ASI_DISP_BRIGHTNESS_MIN_NITS * 1000u;
    pOut->SupportedRanges[0].MaximumLevelMillinit =
        ASI_DISP_J414S_MAX_SDR_NITS * 1000u;
    pOut->SupportedRanges[0].StepSizeMillinit = 1000u;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayQueryScanoutCaps(
    _In_ PVOID Context, _Out_ struct apple_display_scanout_caps *OutCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || OutCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        Device->FrameBuffer.base == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(OutCaps, sizeof(*OutCaps));
    OutCaps->version = APPLE_DISPLAY_GPU_INTERFACE_VERSION_1;
    OutCaps->width = Device->FrameBuffer.width;
    OutCaps->height = Device->FrameBuffer.height;
    OutCaps->stride = Device->FrameBuffer.stride;
    OutCaps->format = APPLE_DISPLAY_FMT_BGRA8888;
    OutCaps->scanout_physical =
        (uint64_t)Device->PostDisplayInfo.PhysicAddress.QuadPart;
    OutCaps->scanout_size = (uint64_t)Device->FrameBufferLength;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static PAPPLE_DISPLAY_SCANOUT AppleDisplayFindScanoutLocked(
    _In_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
    PLIST_ENTRY Entry;

    for (Entry = Device->ScanoutList.Flink;
         Entry != &Device->ScanoutList; Entry = Entry->Flink) {
        PAPPLE_DISPLAY_SCANOUT Scanout = CONTAINING_RECORD(
            Entry, APPLE_DISPLAY_SCANOUT, ListEntry);

        if ((PVOID)Scanout == Handle) {
            return Scanout;
        }
    }
    return NULL;
}

static NTSTATUS AppleDisplayQueryScanoutCapsV2(
    _In_ PVOID Context, _Out_ struct apple_display_scanout_caps_v2 *OutCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL || OutCaps == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        Device->FrameBuffer.base == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(OutCaps, sizeof(*OutCaps));
    OutCaps->version = APPLE_DISPLAY_GPU_INTERFACE_VERSION_2;
    OutCaps->width = Device->FrameBuffer.width;
    OutCaps->height = Device->FrameBuffer.height;
    OutCaps->stride = Device->FrameBuffer.stride;
    OutCaps->format = APPLE_DISPLAY_FMT_BGRA8888;
    OutCaps->dart_page_size = NTASI_DART_PAGE_SIZE;
    OutCaps->supports_surface_switch =
        Device->DcpTakeoverActive &&
        Device->Committed && Device->SourceVisible &&
        Device->DcpPlatform.Rtkit.IbootReady &&
        Device->DcpPlatform.Rtkit.PanelPowered &&
        !AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit) ? 1u : 0u;
    /* Polling SET_SURFACE acceptance is not a display-complete event. */
    OutCaps->supports_present_completion = 0;
    OutCaps->supports_vsync = 0;
    OutCaps->requires_quiesce_for_retirement = 1;
    OutCaps->dva_window_base = APPLE_DISPLAY_DART_IOVA_BASE;
    OutCaps->dva_window_size = APPLE_DISPLAY_DART_IOVA_LENGTH;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayMapScanoutCommon(
    _In_ PVOID Context,
    _In_reads_(PageCount) const uint64_t *PhysicalPageAddresses,
    _In_ uint32_t PageCount, _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint32_t Stride, _In_ uint32_t Format,
    _Out_ APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle,
    _Out_ uint64_t *OutDva, _In_ BOOLEAN TrackV3)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout;
    uint64_t *Pages;
    uint64_t SurfaceLength;
    uint64_t RequiredPages;
    SIZE_T PagesBytes;
    uint32_t Index;
    int CoreStatus;
    NTSTATUS Status;

    if (Device == NULL || PhysicalPageAddresses == NULL || PageCount == 0 ||
        OutHandle == NULL || OutDva == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutHandle = NULL;
    *OutDva = 0;
    if ((SIZE_T)PageCount > MAXULONG_PTR / sizeof(*Pages)) {
        return STATUS_INTEGER_OVERFLOW;
    }
    PagesBytes = (SIZE_T)PageCount * sizeof(*Pages);
    Pages = ExAllocatePool2(POOL_FLAG_NON_PAGED, PagesBytes,
                            APPLE_DISPLAY_SCANOUT_POOL_TAG);
    Scanout = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Scanout),
                              APPLE_DISPLAY_SCANOUT_POOL_TAG);
    if (Pages == NULL || Scanout == NULL) {
        if (Pages != NULL) {
            ExFreePoolWithTag(Pages, APPLE_DISPLAY_SCANOUT_POOL_TAG);
        }
        if (Scanout != NULL) {
            ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
        }
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(Scanout, sizeof(*Scanout));
    __try {
        RtlCopyMemory(Pages, PhysicalPageAddresses, PagesBytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ExFreePoolWithTag(Pages, APPLE_DISPLAY_SCANOUT_POOL_TAG);
        ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
        return GetExceptionCode();
    }
    for (Index = 0; Index < PageCount; Index++) {
        if (Pages[Index] == 0 ||
            (Pages[Index] & (NTASI_DART_PAGE_SIZE - 1u)) != 0) {
            ExFreePoolWithTag(Pages, APPLE_DISPLAY_SCANOUT_POOL_TAG);
            ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
            return STATUS_DATATYPE_MISALIGNMENT;
        }
    }

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.IbootReady) {
        Status = STATUS_DEVICE_NOT_READY;
        goto MapExit;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
        goto MapExit;
    }
    if (Format != APPLE_DISPLAY_FMT_BGRA8888 ||
        Width != Device->FrameBuffer.width ||
        Height != Device->FrameBuffer.height ||
        Stride != Device->FrameBuffer.stride ||
        (uint64_t)Width * 4u != Stride) {
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        goto MapExit;
    }
    SurfaceLength = (uint64_t)Stride * Height;
    RequiredPages =
        (SurfaceLength + NTASI_DART_PAGE_SIZE - 1u) /
        NTASI_DART_PAGE_SIZE;
    if (RequiredPages != PageCount) {
        Status = STATUS_INVALID_BUFFER_SIZE;
        goto MapExit;
    }
    CoreStatus = asi_disp_scanout_map(
        &Device->DcpPlatform.DcpDart.Runtime,
        &Device->DcpPlatform.ScanoutDart.Runtime, Pages, PageCount,
        &Scanout->Mapping);
    if (CoreStatus == ASI_DISP_SCANOUT_MAP_OK) {
        if (TrackV3 && asi_disp_swap_surface_track(
                           &Device->DcpPlatform.Rtkit.Swap,
                           (uint64_t)(ULONG_PTR)Scanout) !=
                           ASI_DISP_SWAP_OK) {
            CoreStatus = asi_disp_scanout_unmap(
                &Device->DcpPlatform.DcpDart.Runtime,
                &Device->DcpPlatform.ScanoutDart.Runtime,
                &Scanout->Mapping);
            if (CoreStatus != ASI_DISP_SCANOUT_MAP_OK &&
                (Scanout->Mapping.dcp_owned != 0 ||
                 Scanout->Mapping.disp_owned != 0)) {
                /* The swap table was full, but a failed DART invalidate still
                 * owns this mapping. Return a cleanup-only handle so the GPU
                 * owner cannot recycle its pages before Unmap retries. */
                InsertTailList(&Device->ScanoutList, &Scanout->ListEntry);
                Scanout->CleanupOnly = TRUE;
                *OutHandle = Scanout;
                *OutDva = Scanout->Mapping.iova;
                Scanout = NULL;
                Status = STATUS_DEVICE_BUSY;
                goto MapExit;
            }
            Status = STATUS_INSUFFICIENT_RESOURCES;
            goto MapExit;
        }
        Scanout->Width = Width;
        Scanout->Height = Height;
        Scanout->Stride = Stride;
        Scanout->Format = Format;
        Scanout->V3Tracked = TrackV3;
        InsertTailList(&Device->ScanoutList, &Scanout->ListEntry);
        *OutHandle = Scanout;
        *OutDva = Scanout->Mapping.iova;
        Scanout = NULL;
        Status = STATUS_SUCCESS;
    } else if (Scanout->Mapping.dcp_owned != 0 ||
               Scanout->Mapping.disp_owned != 0) {
        /* A TLB invalidation failure means ownership remains real even though
         * the surface is not presentable. Return a cleanup-only handle. */
        InsertTailList(&Device->ScanoutList, &Scanout->ListEntry);
        Scanout->CleanupOnly = TRUE;
        *OutHandle = Scanout;
        *OutDva = Scanout->Mapping.iova;
        Scanout = NULL;
        Status = STATUS_DEVICE_BUSY;
    } else if (CoreStatus == ASI_DISP_SCANOUT_MAP_ERR_CAPACITY) {
        Status = STATUS_INSUFFICIENT_RESOURCES;
    } else if (CoreStatus == ASI_DISP_SCANOUT_MAP_ERR_ARGUMENT) {
        Status = STATUS_INVALID_PARAMETER;
    } else {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
    }

MapExit:
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    ExFreePoolWithTag(Pages, APPLE_DISPLAY_SCANOUT_POOL_TAG);
    if (Scanout != NULL) {
        ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
    }
    return Status;
}

static NTSTATUS AppleDisplayMapScanout(
    _In_ PVOID Context,
    _In_reads_(PageCount) const uint64_t *PhysicalPageAddresses,
    _In_ uint32_t PageCount, _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint32_t Stride, _In_ uint32_t Format,
    _Out_ APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle,
    _Out_ uint64_t *OutDva)
{
    return AppleDisplayMapScanoutCommon(
        Context, PhysicalPageAddresses, PageCount, Width, Height, Stride,
        Format, OutHandle, OutDva, FALSE);
}

static NTSTATUS AppleDisplayMapScanoutV3(
    _In_ PVOID Context,
    _In_reads_(PageCount) const uint64_t *PhysicalPageAddresses,
    _In_ uint32_t PageCount, _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint32_t Stride, _In_ uint32_t Format,
    _Out_ APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle,
    _Out_ uint64_t *OutDva)
{
    return AppleDisplayMapScanoutCommon(
        Context, PhysicalPageAddresses, PageCount, Width, Height, Stride,
        Format, OutHandle, OutDva, TRUE);
}

static NTSTATUS AppleDisplayPresentScanout(
    _In_ PVOID Context, _In_opt_ APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout = NULL;
    uint64_t Dva;
    uint32_t Stride;
    uint32_t Width;
    uint32_t Height;
    NTSTATUS Status;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.IbootReady) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentExit;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
        goto PresentExit;
    }
    /* A hidden source reports OCCLUDED, not NOT_READY.
     *
     * Both refuse the present, but they mean different things to the caller
     * and only one of them is true here. NOT_READY says the device cannot
     * present; OCCLUDED says the present had nowhere visible to land, which is
     * exactly the case when Windows has hidden the source for a taskbar
     * flyout. The miniport retires an occluded flip immediately, so dxgkrnl
     * gets its completion and moves on instead of stalling -- that stall is
     * the frozen desktop, and it is why Search never rendered: it holds the
     * source hidden for as long as it is open.
     *
     * 0.1.757 tried to fix the same stall by returning SUCCESS, which strands
     * the caller on a swap id that never completes and TDRs the adapter. This
     * invents no swap: it names the real outcome and lets the miniport retire
     * the flip without one. */
    if (Handle != NULL && !Device->Committed) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentExit;
    }
    if (Handle != NULL && !Device->SourceVisible) {
        Device->FullscreenPresentPending = TRUE;
        Status = STATUS_GRAPHICS_PRESENT_OCCLUDED;
        goto PresentExit;
    }
    if (Handle == NULL) {
        if (!Device->DcpPlatform.InheritedFramebufferReady) {
            Status = STATUS_DEVICE_NOT_READY;
            goto PresentExit;
        }
        /* A NULL scanout is a physical plane-off request from the unified
         * miniport.  DCP has no independent blanking plane, so publishing the
         * inherited DVA without clearing it would expose stale boot/desktop
         * pixels while dxgkrnl is told the plane is disabled. */
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        if (!NT_SUCCESS(Status)) {
            goto PresentExit;
        }
        Dva = Device->DcpPlatform.InheritedFramebufferDva;
        Stride = Device->FrameBuffer.stride;
        Width = Device->FrameBuffer.width;
        Height = Device->FrameBuffer.height;
    } else {
        Scanout = AppleDisplayFindScanoutLocked(Device, Handle);
        if (Scanout == NULL) {
            Status = STATUS_INVALID_HANDLE;
            goto PresentExit;
        }
        if (!Scanout->Mapping.ready || Scanout->Mapping.release_pending ||
            Scanout->Format != APPLE_DISPLAY_FMT_BGRA8888) {
            Status = STATUS_INVALID_DEVICE_STATE;
            goto PresentExit;
        }
        Dva = Scanout->Mapping.iova;
        Stride = Scanout->Stride;
        Width = Scanout->Width;
        Height = Scanout->Height;
    }
    /* Claim this epoch before the command reaches DCP. A lost SET_SURFACE or
     * A408 reply is ambiguous: firmware may already scan the attempted pages,
     * so Unmap must retain them until the panel-off retirement barrier. */
    if (Scanout != NULL &&
        asi_disp_scanout_state_claim(
            &Device->ScanoutState, &Scanout->LastPresentedEpoch) !=
            ASI_DISP_SCANOUT_STATE_OK) {
        Status = STATUS_INVALID_DEVICE_STATE;
        goto PresentExit;
    }
    Status = AppleDisplayRtkitPlatformPublishSurface(
        &Device->DcpPlatform.Rtkit, Dva, Stride, Width, Height);
    AppleDisplayQueueRingWorkerLocked(Device);
    if (NT_SUCCESS(Status)) {
        AppleDisplayBrightnessRecordAcceptedLocked(Device);
        if (Scanout == NULL) {
            asi_disp_scanout_state_restore_inherited(
                &Device->ScanoutState);
        } else {
            (void)asi_disp_scanout_state_activate(
                &Device->ScanoutState, Scanout,
                &Scanout->LastPresentedEpoch);
        }
    }

PresentExit:
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayDrainPresentCallbacks(Device);
    return Status;
}

/*
 * One-shot probe: does this firmware ever emit a D589 swap-complete?
 *
 * The whole display architecture hangs on that one fact, and until now it was
 * unanswerable by construction: QueryScanoutCaps refuses to advertise a
 * completion source without one, so the miniport never selects DIRECT_V3, so
 * PresentScanout is never called, so no A408 is ever submitted, so no D589 can
 * arrive. The counters then read "swaps submitted 0 completed 0", which looks
 * like a delivery failure but is really "nobody ever asked".
 *
 * Break the circle here. A NULL handle republishes the inherited framebuffer
 * that is ALREADY being scanned out, so nothing on screen changes and no DWM
 * allocation is involved; the call then awaits the completion through the
 * existing bounded polling pump. Afterwards swaps_submitted/swaps_completed in
 * the start record answer it outright:
 *
 *   submitted 0            -> the A408 submit itself failed; read the status.
 *   submitted 1 completed 0 -> A408 works, D589 never arrives. Exact-swap
 *                             retirement is unavailable and the flip path must
 *                             retire by vblank cadence and buffer count.
 *   submitted 1 completed 1 -> exact-swap retirement is real; advertise it.
 *
 * Failure is deliberately non-fatal: the driver keeps whatever scanout mode it
 * already had, so a firmware that cannot complete a swap still boots exactly as
 * it does today.
 */
static VOID AppleDisplayProbeSwapCompletion(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    uint32_t swapId = 0;
    NTSTATUS status;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.IbootReady ||
        !Device->DcpPlatform.Rtkit.DcpepReady ||
        !Device->DcpPlatform.Rtkit.IomfbClientOpen ||
        !Device->DcpPlatform.Rtkit.PanelPowered ||
        !Device->DcpPlatform.InheritedFramebufferReady ||
        AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return;
    }
    status = AppleDisplayRtkitPlatformPublishProbeSurfaceV3(
        &Device->DcpPlatform.Rtkit,
        Device->DcpPlatform.InheritedFramebufferDva,
        Device->FrameBuffer.stride, Device->FrameBuffer.width,
        Device->FrameBuffer.height, 0u, &swapId);
    AppleDisplayQueueRingWorkerLocked(Device);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayDrainPresentCallbacks(Device);
    /* The platform returns success only after this exact probe token reaches
     * D589. A global completion count can be stale or belong to another swap. */
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (NT_SUCCESS(status) && Device->Started &&
        !Device->ScanoutQuiescing) {
        asi_disp_swap_set_completion_source(
            &Device->DcpPlatform.Rtkit.Swap, true);
        Device->D589CompletionProven = TRUE;
    }
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_WARNING_LEVEL,
               "AppleDisplay: swap-completion probe swap_id=%u status=%x "
               "submitted=%u completed=%u proven=%u\n",
               swapId, (unsigned)status,
               Device->DcpPlatform.Rtkit.Swap.submitted_count,
               Device->DcpPlatform.Rtkit.Swap.completed_count,
               Device->D589CompletionProven ? 1u : 0u);
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_COMPLETE, STATUS_SUCCESS, TRUE);
}

static NTSTATUS AppleDisplayQueryScanoutCapsV3(
    _In_ PVOID Context, _Out_ struct apple_display_scanout_caps_v3 *OutCaps)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    bool HasCompletion;
    enum asi_disp_swap_retirement Retirement;
    uint32_t CompletionSource;

    if (Device == NULL || OutCaps == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing ||
        Device->FrameBuffer.base == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    RtlZeroMemory(OutCaps, sizeof(*OutCaps));
    asi_disp_swap_caps(&Device->DcpPlatform.Rtkit.Swap, &HasCompletion,
                       &Retirement);
    /*
     * DCPEP readiness proves that synchronous A407/A408 calls work; it does
     * not prove that D589 is deliverable. The swap tracker remains disabled
     * until the exact current-epoch probe completes, and this publication
     * independently rechecks the route and proof so those facts cannot drift.
     *
     * What changed: this gate used to require an interrupt-backed source,
     * because .296/.297 measured A408 switching the physical surface while no
     * D589 was ever observed -- and promising exact retirement without a
     * delivered completion strands a SetAddress generation until
     * VIDEO_TDR_FAILURE.  That reasoning is still exactly right.  But it
     * conflated the promise with its delivery mechanism, and made the flip
     * path unreachable in a way that could not be falsified: the driver would
     * not submit a swap without proven completion, and could not prove
     * completion without submitting one.  0.1.316 broke that circle by
     * probing once at start, and measured submitted=1 completed=0 -- which
     * turned out to be a malformed A408 (the startup-clear surface mask on
     * every swap, primary in the documented-unusable slot 0), not an
     * undeliverable D589.
     *
     * So gate on the measurement instead of the mechanism.  An interrupt is
     * the better carrier and stays preferred; a polled D589 proves precisely
     * the same retirement, with a bounded deadline so a firmware that stops
     * completing degrades to a timeout rather than a hang.  With neither, the
     * coherent NONE+QUIESCE_BARRIER contract is unchanged: GPU rendering stays
     * native and only the final display transfer is a CPU copy.
     */
    if (Device->DcpPlatform.Rtkit.DcpepReady &&
        Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        /* This is the route PublishSurfaceTransaction will use. A live DCPEP
         * client without proof of its exact D589 completion cannot fall back
         * to iBoot, because the probe may have closed the shared swap epoch.
         * Report no direct path and let the GPU use its CPU-copy fallback. */
        if (Device->D589CompletionProven &&
            Device->DcpPlatform.InterruptsReady &&
            !Device->DcpPlatform.PollingOnly) {
            CompletionSource = APPLE_DISPLAY_COMPLETION_DCPEP_D589;
        } else if (Device->D589CompletionProven) {
            CompletionSource = APPLE_DISPLAY_COMPLETION_DCPEP_POLLED;
        } else {
            CompletionSource = APPLE_DISPLAY_COMPLETION_NONE;
            HasCompletion = false;
            Retirement = ASI_DISP_SWAP_RETIREMENT_QUIESCE;
        }
    } else {
        CompletionSource = APPLE_DISPLAY_COMPLETION_NONE;
        HasCompletion = false;
        Retirement = ASI_DISP_SWAP_RETIREMENT_QUIESCE;
    }
    if (!HasCompletion) {
        /* The pair is derived together and may never drift apart. */
        CompletionSource = APPLE_DISPLAY_COMPLETION_NONE;
        Retirement = ASI_DISP_SWAP_RETIREMENT_QUIESCE;
    }
    OutCaps->version = APPLE_DISPLAY_GPU_INTERFACE_VERSION_3;
    OutCaps->width = Device->FrameBuffer.width;
    OutCaps->height = Device->FrameBuffer.height;
    OutCaps->stride = Device->FrameBuffer.stride;
    OutCaps->format = APPLE_DISPLAY_FMT_BGRA8888;
    OutCaps->dart_page_size = NTASI_DART_PAGE_SIZE;
    OutCaps->supports_surface_switch =
        HasCompletion && !asi_disp_swap_presents_closed(
                             &Device->DcpPlatform.Rtkit.Swap) &&
        Device->DcpTakeoverActive && !Device->ScanoutQuiescing &&
        Device->Committed && Device->SourceVisible &&
        Device->DcpPlatform.Rtkit.IbootReady &&
        Device->DcpPlatform.Rtkit.PanelPowered &&
        !AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit)
            ? 1u
            : 0u;
    OutCaps->completion_source = CompletionSource;
    OutCaps->retirement_model =
        Retirement == ASI_DISP_SWAP_RETIREMENT_EXACT
            ? APPLE_DISPLAY_RETIREMENT_EXACT_SWAP
            : APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER;
    OutCaps->supports_vsync = 0;
    OutCaps->completion_max_irql = DISPATCH_LEVEL;
    /* The first consumer must keep one returned-but-uncompleted present in
     * flight. SwapCore tolerates the transient current A408 reservation so it
     * can safely drain the prior D589 reentrantly. */
    OutCaps->max_outstanding_presents = 1;
    OutCaps->frame_period_ns =
        Device->DcpPlatform.Rtkit.Swap.frame_period_ns;
    OutCaps->dva_window_base = APPLE_DISPLAY_DART_IOVA_BASE;
    OutCaps->dva_window_size = APPLE_DISPLAY_DART_IOVA_LENGTH;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayPresentScanoutV3(
    _In_ PVOID Context, _In_opt_ APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    _Out_ uint32_t *OutSwapId)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout = NULL;
    uint64_t Dva;
    uint64_t SurfaceToken;
    uint32_t Stride;
    uint32_t Width;
    uint32_t Height;
    NTSTATUS Status;

    if (Device == NULL || OutSwapId == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutSwapId = 0;
    /* Bracket the two segments that are NOT the DCPEP round trips.
     *
     * PresentScanout is 40.74 ms mean; swap_start and the A408 swap_submit
     * account for 24.51 ms of it, leaving 16.22 ms unexplained -- almost
     * exactly one 16.7 ms frame, so it is not noise. The only two candidates
     * either side of the RPCs are the runtime mutex, if something else holds
     * it, and the callback drain after the release. Measuring both is the only
     * way to know which, and guessing at this present has already cost boots. */
    {
        LONG64 lock_start = KeQueryPerformanceCounter(NULL).QuadPart;

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayAccountSwapPhase(
            &AppleDisplayPresentLockTicks, &AppleDisplayPresentLockCount,
            &AppleDisplayPresentLockMax, lock_start);
    }
    if (!Device->Started || Device->ScanoutQuiescing ||
        !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.IbootReady) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentV3Exit;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(&Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
        goto PresentV3Exit;
    }
    /* Child D3 deliberately leaves takeover, iBoot, the committed VidPN and
     * the mapped v3 surface intact.  Distinguish that lawful ordering window
     * from a corrupt surface: the GPU owner must retain this exact present
     * until the child D0 notification restores inherited scanout, then retry
     * it.  The powered path still runs the complete platform validator below;
     * this gate never wakes the panel against Windows' power policy. */
    if (!Device->DcpPlatform.Rtkit.PanelPowered) {
        Status = STATUS_GRAPHICS_PRESENT_OCCLUDED;
        goto PresentV3Exit;
    }
    /* A hidden source reports OCCLUDED, not NOT_READY.
     *
     * Both refuse the present, but they mean different things to the caller
     * and only one of them is true here. NOT_READY says the device cannot
     * present; OCCLUDED says the present had nowhere visible to land, which is
     * exactly the case when Windows has hidden the source for a taskbar
     * flyout. The miniport retires an occluded flip immediately, so dxgkrnl
     * gets its completion and moves on instead of stalling -- that stall is
     * the frozen desktop, and it is why Search never rendered: it holds the
     * source hidden for as long as it is open.
     *
     * 0.1.757 tried to fix the same stall by returning SUCCESS, which strands
     * the caller on a swap id that never completes and TDRs the adapter. This
     * invents no swap: it names the real outcome and lets the miniport retire
     * the flip without one. */
    if (Handle != NULL && !Device->Committed) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentV3Exit;
    }
    if (Handle != NULL && !Device->SourceVisible) {
        Device->FullscreenPresentPending = TRUE;
        Status = STATUS_GRAPHICS_PRESENT_OCCLUDED;
        goto PresentV3Exit;
    }
    if (Handle == NULL) {
        if (!Device->DcpPlatform.InheritedFramebufferReady) {
            Status = STATUS_DEVICE_NOT_READY;
            goto PresentV3Exit;
        }
        /* NULL is the unified driver's plane-off token.  Clear the retained
         * framebuffer before token 0 is submitted so the physical latch and
         * the later MPO disabled completion describe the same black output. */
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        if (!NT_SUCCESS(Status)) {
            goto PresentV3Exit;
        }
        Dva = Device->DcpPlatform.InheritedFramebufferDva;
        Stride = Device->FrameBuffer.stride;
        Width = Device->FrameBuffer.width;
        Height = Device->FrameBuffer.height;
        SurfaceToken = 0;
    } else {
        Scanout = AppleDisplayFindScanoutLocked(Device, Handle);
        if (Scanout == NULL) {
            Status = STATUS_INVALID_HANDLE;
            goto PresentV3Exit;
        }
        if (!Scanout->V3Tracked || !Scanout->Mapping.ready ||
            Scanout->Mapping.release_pending ||
            Scanout->Format != APPLE_DISPLAY_FMT_BGRA8888) {
            Status = STATUS_INVALID_DEVICE_STATE;
            goto PresentV3Exit;
        }
        Dva = Scanout->Mapping.iova;
        Stride = Scanout->Stride;
        Width = Scanout->Width;
        Height = Scanout->Height;
        SurfaceToken = (uint64_t)(ULONG_PTR)Scanout;
    }
    Status = AppleDisplayRtkitPlatformPublishSurfaceV3(
        &Device->DcpPlatform.Rtkit, Dva, Stride, Width, Height,
        SurfaceToken, OutSwapId);
    AppleDisplayQueueRingWorkerLocked(Device);
    if (NT_SUCCESS(Status))
        AppleDisplayBrightnessRecordAcceptedLocked(Device);

PresentV3Exit:
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    {
        LONG64 drain_start = KeQueryPerformanceCounter(NULL).QuadPart;

        AppleDisplayDrainPresentCallbacks(Device);
        AppleDisplayAccountSwapPhase(
            &AppleDisplayPresentDrainTicks, &AppleDisplayPresentDrainCount,
            &AppleDisplayPresentDrainMax, drain_start);
    }
    return Status;
}

static NTSTATUS AppleDisplayRegisterPresentCompletion(
    _In_ PVOID Context,
    _In_opt_ APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback,
    _In_opt_ PVOID CallbackContext)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    KIRQL OldIrql;

    if (Device == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    AppleDisplayClosePresentCallback(Device);
    KeAcquireSpinLock(&Device->PresentEventLock, &OldIrql);
    Device->PresentEventHead = 0;
    Device->PresentEventTail = 0;
    Device->PresentEventCount = 0;
    KeReleaseSpinLock(&Device->PresentEventLock, OldIrql);
    if (Callback == NULL)
        return STATUS_SUCCESS;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->ScanoutQuiescing) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&Device->PresentCallbackContext, CallbackContext);
    (VOID)InterlockedExchangePointer(
        (PVOID volatile *)&Device->PresentCallback, (PVOID)Callback);
    (VOID)InterlockedExchange(&Device->PresentCallbackGate, 0);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayQuerySurfaceRetired(
    _In_ PVOID Context, _In_ APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    _Out_ uint32_t *OutRetired)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout;

    if (Device == NULL || Handle == NULL || OutRetired == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutRetired = 0;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Scanout = AppleDisplayFindScanoutLocked(Device, Handle);
    if (Scanout == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_INVALID_HANDLE;
    }
    if (Scanout->CleanupOnly) {
        *OutRetired = 1u;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_SUCCESS;
    }
    if (!Scanout->V3Tracked) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_INVALID_DEVICE_STATE;
    }
    *OutRetired =
        asi_disp_swap_surface_retired(
            &Device->DcpPlatform.Rtkit.Swap,
            (uint64_t)(ULONG_PTR)Scanout) &&
                !AppleDisplayRtkitPlatformSurfaceClaimed(
                    &Device->DcpPlatform.Rtkit,
                    (uint64_t)(ULONG_PTR)Scanout)
                      ? 1u
                      : 0u;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayUnmapScanout(
    _In_ PVOID Context, _In_ APPLE_DISPLAY_SCANOUT_HANDLE Handle)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    PAPPLE_DISPLAY_SCANOUT Scanout;
    int CoreStatus;
    NTSTATUS Status;

    if (Device == NULL || Handle == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Scanout = AppleDisplayFindScanoutLocked(Device, Handle);
    if (Scanout == NULL) {
        Status = STATUS_INVALID_HANDLE;
        goto UnmapExit;
    }
    if (!Scanout->CleanupOnly &&
        ((Scanout->V3Tracked &&
          (!asi_disp_swap_surface_retired(
               &Device->DcpPlatform.Rtkit.Swap,
               (uint64_t)(ULONG_PTR)Scanout) ||
           AppleDisplayRtkitPlatformSurfaceClaimed(
               &Device->DcpPlatform.Rtkit,
               (uint64_t)(ULONG_PTR)Scanout))) ||
         (!Scanout->V3Tracked &&
          asi_disp_scanout_state_can_unmap(
              &Device->ScanoutState, Scanout,
              Scanout->LastPresentedEpoch) !=
              ASI_DISP_SCANOUT_STATE_OK))) {
        Status = STATUS_DEVICE_BUSY;
        goto UnmapExit;
    }
    /* Forget exact-retirement bookkeeping before destroying the physical
     * mapping. If the later DART invalidate fails, CleanupOnly preserves the
     * handle for an idempotent unmap retry without resurrecting the tracker. */
    if (Scanout->V3Tracked) {
        CoreStatus = asi_disp_swap_surface_forget(
            &Device->DcpPlatform.Rtkit.Swap,
            (uint64_t)(ULONG_PTR)Scanout);
        if (CoreStatus != ASI_DISP_SWAP_OK) {
            Status = STATUS_DEVICE_BUSY;
            goto UnmapExit;
        }
        Scanout->V3Tracked = FALSE;
        Scanout->CleanupOnly = TRUE;
    }
    CoreStatus = asi_disp_scanout_unmap(
        &Device->DcpPlatform.DcpDart.Runtime,
        &Device->DcpPlatform.ScanoutDart.Runtime, &Scanout->Mapping);
    if (CoreStatus != ASI_DISP_SCANOUT_MAP_OK) {
        Status = CoreStatus == ASI_DISP_SCANOUT_MAP_ERR_RELEASE
                     ? STATUS_DEVICE_BUSY
                     : STATUS_DEVICE_HARDWARE_ERROR;
        goto UnmapExit;
    }
    RemoveEntryList(&Scanout->ListEntry);
    ExFreePoolWithTag(Scanout, APPLE_DISPLAY_SCANOUT_POOL_TAG);
    Status = STATUS_SUCCESS;

UnmapExit:
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return Status;
}

static NTSTATUS AppleDisplayQueryBrightnessInterface(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _Inout_ PQUERY_INTERFACE QueryInterface,
    _In_ USHORT GuidVersion)
{
    PDXGK_BRIGHTNESS_INTERFACE Interface;
    PDXGK_BRIGHTNESS_INTERFACE_2 Interface2;
    PDXGK_BRIGHTNESS_INTERFACE_3 Interface3;
    struct apple_display_runtime_telemetry_v1 Snapshot;
    SIZE_T Required;
    NTSTATUS Status;

    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->RuntimeTelemetry.brightness_interface_queries++;
    /* The GUID selects the family.  Some callers leave Version at 0 or at the
     * family version; trust the GUID and only let Version override when it
     * names a family we implement. */
    if (QueryInterface->Version < DXGK_BRIGHTNESS_INTERFACE_VERSION_1 ||
        QueryInterface->Version > DXGK_BRIGHTNESS_INTERFACE_VERSION_3)
        QueryInterface->Version = GuidVersion;
    switch (QueryInterface->Version) {
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_1:
        Required = sizeof(*Interface);
        break;
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_2:
        Required = sizeof(*Interface2);
        break;
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_3:
        Required = sizeof(*Interface3);
        break;
    default:
        Required = 0u;
        break;
    }
    /* Deliberately NOT gated on DeviceUid.  This adapter enumerates exactly one
     * display child, so there is no second panel a brightness query could be
     * meant for, and refusing an unexpected UID can only produce a false
     * negative -- which is what it did: every v2/v3 query was answered
     * STATUS_NOT_SUPPORTED and Windows exposed no brightness control at all
     * (WmiMonitorBrightness "Not supported"). */
    if (Required == 0u) {
        /* An unknown FUTURE version.  Windows walks versions downward, so this
         * refusal is how it learns to ask for one we do implement. */
        Status = STATUS_NOT_SUPPORTED;
    } else if (QueryInterface->Size < Required) {
        Status = STATUS_BUFFER_TOO_SMALL;
    } else if (AppleDisplayRtkitPlatformHasCrashed(
                   &Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_NOT_READY;
    } else if (QueryInterface->Version ==
               DXGK_BRIGHTNESS_INTERFACE_VERSION_3) {
        Interface3 = (PDXGK_BRIGHTNESS_INTERFACE_3)QueryInterface->Interface;
        RtlZeroMemory(Interface3, sizeof(*Interface3));
        Interface3->Size = (USHORT)sizeof(*Interface3);
        Interface3->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_3;
        Interface3->Context = Device;
        Interface3->InterfaceReference = AppleDisplayInterfaceReference;
        Interface3->InterfaceDereference = AppleDisplayInterfaceDereference;
        Interface3->SetBrightness = AppleDisplaySetBrightness3;
        Interface3->GetBrightness = AppleDisplayGetBrightness3;
        Interface3->GetBrightnessCaps = AppleDisplayGetBrightnessCaps3;
        Interface3->GetNitRanges = AppleDisplayGetNitRanges;
        Interface3->SetBacklightOptimization =
            AppleDisplaySetBacklightOptimization3;
        Status = STATUS_SUCCESS;
    } else if (QueryInterface->Version ==
               DXGK_BRIGHTNESS_INTERFACE_VERSION_2) {
        Interface2 = (PDXGK_BRIGHTNESS_INTERFACE_2)QueryInterface->Interface;
        RtlZeroMemory(Interface2, sizeof(*Interface2));
        Interface2->Size = (USHORT)sizeof(*Interface2);
        Interface2->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_2;
        Interface2->Context = Device;
        Interface2->InterfaceReference = AppleDisplayInterfaceReference;
        Interface2->InterfaceDereference = AppleDisplayInterfaceDereference;
        Interface2->GetPossibleBrightness =
            AppleDisplayGetPossibleBrightness;
        Interface2->SetBrightness = AppleDisplaySetBrightness;
        Interface2->GetBrightness = AppleDisplayGetBrightness;
        Interface2->GetBrightnessCaps = AppleDisplayGetBrightnessCaps;
        Interface2->SetBrightnessState = AppleDisplaySetBrightnessState;
        Interface2->SetBacklightOptimization =
            AppleDisplaySetBacklightOptimization;
        Interface2->GetBacklightReduction =
            AppleDisplayGetBacklightReduction;
        Status = STATUS_SUCCESS;
    } else {
        Interface = (PDXGK_BRIGHTNESS_INTERFACE)QueryInterface->Interface;
        RtlZeroMemory(Interface, sizeof(*Interface));
        Interface->Size = (USHORT)sizeof(*Interface);
        Interface->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_1;
        Interface->Context = Device;
        Interface->InterfaceReference = AppleDisplayInterfaceReference;
        Interface->InterfaceDereference = AppleDisplayInterfaceDereference;
        Interface->GetPossibleBrightness =
            AppleDisplayGetPossibleBrightness;
        Interface->SetBrightness = AppleDisplaySetBrightness;
        Interface->GetBrightness = AppleDisplayGetBrightness;
        Status = STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status))
        Device->RuntimeTelemetry.brightness_interface_rejections++;
    Device->RuntimeTelemetry.last_brightness_status = (int32_t)Status;
    Device->RuntimeTelemetry.sampled |=
        APPLE_DISPLAY_RUNTIME_SAMPLED_BRIGHTNESS;
    AppleDisplayRuntimeTelemetrySnapshotLocked(Device, &Snapshot);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    AppleDisplayPublishRuntimeTelemetry(Device, &Snapshot,
                                        !NT_SUCCESS(Status));
    return Status;
}

static NTSTATUS AppleDisplayQueryInterface(_In_ const PVOID MiniportDeviceContext,
                                           _In_ PQUERY_INTERFACE QueryInterface)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1 InterfaceV1;
    PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2 InterfaceV2;
    PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3 InterfaceV3;
    NTSTATUS Status;

    if (Device == NULL || QueryInterface == NULL ||
        QueryInterface->InterfaceType == NULL ||
        QueryInterface->Interface == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    /* This temporary reference linearizes QueryInterface against Stop/Remove.
     * A successful query transfers it to the returned interface; every other
     * exit releases it. */
    if (!AppleDisplayInterfaceTryReference(Device))
        return STATUS_DEVICE_NOT_READY;

    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE,
                         sizeof(GUID)) == sizeof(GUID)) {
        Status = AppleDisplayQueryBrightnessInterface(
            Device, QueryInterface, DXGK_BRIGHTNESS_INTERFACE_VERSION_1);
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE_2,
                         sizeof(GUID)) == sizeof(GUID)) {
        Status = AppleDisplayQueryBrightnessInterface(
            Device, QueryInterface, DXGK_BRIGHTNESS_INTERFACE_VERSION_2);
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE_3,
                         sizeof(GUID)) == sizeof(GUID)) {
        Status = AppleDisplayQueryBrightnessInterface(
            Device, QueryInterface, DXGK_BRIGHTNESS_INTERFACE_VERSION_3);
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_GPU_INTERFACE_V3,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Version < APPLE_DISPLAY_GPU_INTERFACE_VERSION_3) {
            Status = STATUS_NOT_SUPPORTED;
            goto QueryInterfaceExit;
        }
        if (QueryInterface->Size < sizeof(*InterfaceV3)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            goto QueryInterfaceExit;
        }
        InterfaceV3 = (PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3)
            QueryInterface->Interface;
        RtlZeroMemory(InterfaceV3, sizeof(*InterfaceV3));
        InterfaceV3->InterfaceHeader.Size = sizeof(*InterfaceV3);
        InterfaceV3->InterfaceHeader.Version =
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_3;
        InterfaceV3->InterfaceHeader.Context = Device;
        InterfaceV3->InterfaceHeader.InterfaceReference =
            AppleDisplayInterfaceReference;
        InterfaceV3->InterfaceHeader.InterfaceDereference =
            AppleDisplayInterfaceDereference;
        InterfaceV3->QueryScanoutCaps = AppleDisplayQueryScanoutCapsV3;
        InterfaceV3->MapScanout = AppleDisplayMapScanoutV3;
        InterfaceV3->PresentScanout = AppleDisplayPresentScanoutV3;
        InterfaceV3->UnmapScanout = AppleDisplayUnmapScanout;
        InterfaceV3->RegisterPresentCompletion =
            AppleDisplayRegisterPresentCompletion;
        InterfaceV3->QuerySurfaceRetired = AppleDisplayQuerySurfaceRetired;
        Status = STATUS_SUCCESS;
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_GPU_INTERFACE_V2,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Version < APPLE_DISPLAY_GPU_INTERFACE_VERSION_2) {
            Status = STATUS_NOT_SUPPORTED;
            goto QueryInterfaceExit;
        }
        if (QueryInterface->Size < sizeof(*InterfaceV2)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            goto QueryInterfaceExit;
        }
        InterfaceV2 = (PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2)
            QueryInterface->Interface;
        RtlZeroMemory(InterfaceV2, sizeof(*InterfaceV2));
        InterfaceV2->InterfaceHeader.Size = sizeof(*InterfaceV2);
        InterfaceV2->InterfaceHeader.Version =
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_2;
        InterfaceV2->InterfaceHeader.Context = Device;
        InterfaceV2->InterfaceHeader.InterfaceReference =
            AppleDisplayInterfaceReference;
        InterfaceV2->InterfaceHeader.InterfaceDereference =
            AppleDisplayInterfaceDereference;
        InterfaceV2->QueryScanoutCaps = AppleDisplayQueryScanoutCapsV2;
        InterfaceV2->MapScanout = AppleDisplayMapScanout;
        InterfaceV2->PresentScanout = AppleDisplayPresentScanout;
        InterfaceV2->UnmapScanout = AppleDisplayUnmapScanout;
        Status = STATUS_SUCCESS;
        goto QueryInterfaceExit;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_GPU_INTERFACE,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Version < APPLE_DISPLAY_GPU_INTERFACE_VERSION_1) {
            Status = STATUS_NOT_SUPPORTED;
            goto QueryInterfaceExit;
        }
        if (QueryInterface->Size < sizeof(*InterfaceV1)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            goto QueryInterfaceExit;
        }
        InterfaceV1 = (PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1)
            QueryInterface->Interface;
        RtlZeroMemory(InterfaceV1, sizeof(*InterfaceV1));
        InterfaceV1->InterfaceHeader.Size = sizeof(*InterfaceV1);
        InterfaceV1->InterfaceHeader.Version =
            APPLE_DISPLAY_GPU_INTERFACE_VERSION_1;
        InterfaceV1->InterfaceHeader.Context = Device;
        InterfaceV1->InterfaceHeader.InterfaceReference =
            AppleDisplayInterfaceReference;
        InterfaceV1->InterfaceHeader.InterfaceDereference =
            AppleDisplayInterfaceDereference;
        InterfaceV1->QueryScanoutCaps = AppleDisplayQueryScanoutCaps;
        Status = STATUS_SUCCESS;
        goto QueryInterfaceExit;
    }
    Status = STATUS_NOT_SUPPORTED;

QueryInterfaceExit:
    if (!NT_SUCCESS(Status))
        AppleDisplayInterfaceDereference(Device);
    return Status;
}

static VOID AppleDisplayControlEtwLogging(_In_ BOOLEAN Enable, _In_ ULONG Flags,
                                          _In_ UCHAR Level)
{
    UNREFERENCED_PARAMETER(Enable);
    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(Level);
}

static NTSTATUS AppleDisplaySetPointerPosition(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_SETPOINTERPOSITION *pSetPointerPosition)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    struct asi_disp_cursor_position_policy Policy;
    KIRQL OldIrql;
    BOOLEAN Changed;
    NTSTATUS Status;
    int CoreStatus;
#endif

    if (Device == NULL || pSetPointerPosition == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pSetPointerPosition->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID) {
        return STATUS_INVALID_PARAMETER;
    }
#if !APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    return pSetPointerPosition->Flags.Visible ? STATUS_UNSUCCESSFUL
                                              : STATUS_SUCCESS;
#else
    /* WDDM permits this DDI to run concurrently with every miniport DDI.
     * Validate and retain only the latest intent here; DCP publication belongs
     * exclusively to the coalesced PASSIVE worker. */
    CoreStatus = asi_disp_cursor_position_policy(
        Device->Committed != FALSE,
        pSetPointerPosition->Flags.Visible != 0u,
        pSetPointerPosition->Flags.Procedural != 0u,
        pSetPointerPosition->Flags.Reserved, &Policy);
    if (CoreStatus != ASI_DISP_CURSOR_OK) {
        return CoreStatus == ASI_DISP_CURSOR_ERR_FORMAT
                   ? STATUS_NOT_SUPPORTED
                   : STATUS_INVALID_PARAMETER;
    }
    if (!Policy.apply)
        return STATUS_SUCCESS;
    if (!AppleDisplayCursorDdiAcquire(Device, &Cursor))
        return pSetPointerPosition->Flags.Visible
                   ? STATUS_DEVICE_NOT_READY
                   : STATUS_SUCCESS;

    Changed = FALSE;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    if (Cursor->Visibility.requested_visible !=
        (pSetPointerPosition->Flags.Visible != 0u)) {
        asi_disp_cursor_visibility_request(
            &Cursor->Visibility,
            pSetPointerPosition->Flags.Visible != 0u);
        Changed = TRUE;
    }
    /* X/Y are unspecified on a hide notification and must remain intact. */
    if (Policy.update_position &&
        (Cursor->X != pSetPointerPosition->X ||
         Cursor->Y != pSetPointerPosition->Y)) {
        Cursor->X = pSetPointerPosition->X;
        Cursor->Y = pSetPointerPosition->Y;
        Changed = TRUE;
    }
    if (Changed)
        (VOID)AppleDisplayCursorNextGenerationLocked(Cursor);
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    if (Changed)
        AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
    Status = STATUS_SUCCESS;
    AppleDisplayCursorDdiRelease();
    return Status;
#endif
}

#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
static NTSTATUS AppleDisplayAllocateCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    PHYSICAL_ADDRESS Lowest;
    PHYSICAL_ADDRESS Highest;
    PHYSICAL_ADDRESS Boundary;
    PHYSICAL_ADDRESS RawPhysical;
    uint64_t AlignedPhysical;
    SIZE_T Offset;
    SIZE_T RawSize;
    VOID *Raw;
    VOID *Shadow;
    ULONG Index;
    int CoreStatus;

    if (!Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.DcpepReady ||
        !Device->DcpPlatform.Rtkit.IomfbClientOpen) {
        return STATUS_NOT_SUPPORTED;
    }
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor == NULL) {
        if (AppleDisplayCursor.Owner != NULL)
            return STATUS_DEVICE_BUSY;
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        AppleDisplayCursor.Owner = Device;
        Cursor = &AppleDisplayCursor;
    }
    if (Cursor->Allocated)
        return STATUS_SUCCESS;
    /* A failed rollback can leave one or both DART mappings and their backing
     * allocation owned even though the cursor never became publishable. Only
     * the retirement-barrier release path may consume that retained state. */
    if (Cursor->RawAllocation != NULL || Cursor->ShadowAllocation != NULL ||
        Cursor->Uncertain)
        return STATUS_DEVICE_BUSY;
    RawSize = APPLE_DISPLAY_CURSOR_BUFFER_COUNT *
                  ASI_DISP_CURSOR_BUFFER_SIZE +
              (NTASI_DART_PAGE_SIZE - 1u);
    Lowest.QuadPart = 0;
    Highest.QuadPart = MAXLONGLONG;
    Boundary.QuadPart = 0;
    Raw = MmAllocateContiguousMemorySpecifyCache(
        RawSize, Lowest, Highest, Boundary, MmNonCached);
    if (Raw == NULL) {
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        return STATUS_NO_MEMORY;
    }
    RawPhysical = MmGetPhysicalAddress(Raw);
    if (RawPhysical.QuadPart < 0) {
        MmFreeContiguousMemory(Raw);
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Shadow = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        APPLE_DISPLAY_CURSOR_SHADOW_COUNT * ASI_DISP_CURSOR_BUFFER_SIZE,
        APPLE_DISPLAY_POOL_TAG);
    if (Shadow == NULL) {
        MmFreeContiguousMemory(Raw);
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        return STATUS_NO_MEMORY;
    }
    RtlZeroMemory(
        Shadow,
        APPLE_DISPLAY_CURSOR_SHADOW_COUNT * ASI_DISP_CURSOR_BUFFER_SIZE);
    Offset = (SIZE_T)((NTASI_DART_PAGE_SIZE -
                       ((uint64_t)RawPhysical.QuadPart &
                        (NTASI_DART_PAGE_SIZE - 1u))) &
                      (NTASI_DART_PAGE_SIZE - 1u));
    AlignedPhysical = (uint64_t)RawPhysical.QuadPart + Offset;
    Cursor->RawAllocation = Raw;
    Cursor->RawAllocationSize = RawSize;
    Cursor->ShadowAllocation = Shadow;
    for (Index = 0; Index < APPLE_DISPLAY_CURSOR_SHADOW_COUNT; Index++) {
        Cursor->Shadows[Index].CpuAddress =
            (uint8_t *)Shadow +
            (SIZE_T)Index * ASI_DISP_CURSOR_BUFFER_SIZE;
    }
    for (Index = 0; Index < APPLE_DISPLAY_CURSOR_BUFFER_COUNT; Index++) {
        uint64_t Pages[APPLE_DISPLAY_CURSOR_PAGES_PER_BUFFER];
        uint64_t BufferPhysical =
            AlignedPhysical +
            (uint64_t)Index * ASI_DISP_CURSOR_BUFFER_SIZE;
        ULONG PageIndex;

        Cursor->Buffers[Index].CpuAddress =
            (uint8_t *)Raw + Offset +
            (SIZE_T)Index * ASI_DISP_CURSOR_BUFFER_SIZE;
        Cursor->Buffers[Index].PhysicalAddress = BufferPhysical;
        for (PageIndex = 0;
             PageIndex < APPLE_DISPLAY_CURSOR_PAGES_PER_BUFFER;
             PageIndex++) {
            Pages[PageIndex] =
                BufferPhysical +
                (uint64_t)PageIndex * NTASI_DART_PAGE_SIZE;
        }
        CoreStatus = asi_disp_scanout_map(
            &Device->DcpPlatform.DcpDart.Runtime,
            &Device->DcpPlatform.ScanoutDart.Runtime, Pages,
            APPLE_DISPLAY_CURSOR_PAGES_PER_BUFFER,
            &Cursor->Buffers[Index].Mapping);
        if (CoreStatus != ASI_DISP_SCANOUT_MAP_OK) {
            ULONG CleanupIndex;

            for (CleanupIndex = 0; CleanupIndex <= Index; CleanupIndex++) {
                if (Cursor->Buffers[CleanupIndex].Mapping.dcp_owned == 0u &&
                    Cursor->Buffers[CleanupIndex].Mapping.disp_owned == 0u)
                    continue;
                if (asi_disp_scanout_unmap(
                        &Device->DcpPlatform.DcpDart.Runtime,
                        &Device->DcpPlatform.ScanoutDart.Runtime,
                        &Cursor->Buffers[CleanupIndex].Mapping) !=
                    ASI_DISP_SCANOUT_MAP_OK) {
                    Cursor->Uncertain = TRUE;
                    return STATUS_DEVICE_BUSY;
                }
            }
            MmFreeContiguousMemory(Cursor->RawAllocation);
            ExFreePoolWithTag(Cursor->ShadowAllocation,
                              APPLE_DISPLAY_POOL_TAG);
            RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
            return STATUS_NO_MEMORY;
        }
        RtlZeroMemory(Cursor->Buffers[Index].CpuAddress,
                      ASI_DISP_CURSOR_BUFFER_SIZE);
    }
    if (InterlockedCompareExchange(
            &AppleDisplayCursorDdiRundownState, 0, 0) == 2) {
        ExReInitializeRundownProtection(&AppleDisplayCursorDdiRundown);
    } else if (InterlockedCompareExchange(
                   &AppleDisplayCursorDdiRundownState, 0, 0) == 0) {
        ExInitializeRundownProtection(&AppleDisplayCursorDdiRundown);
    } else {
        return STATUS_DEVICE_BUSY;
    }
    Cursor->Allocated = TRUE;
    Cursor->ActiveBuffer = 0u;
    Cursor->ActiveBufferValid = FALSE;
    Cursor->DesiredShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
    Cursor->WorkerShadow = APPLE_DISPLAY_CURSOR_NO_INDEX;
    (VOID)InterlockedExchange(&AppleDisplayCursorDdiRundownState, 1);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplaySelectCursorBufferLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor,
    _In_ ULONG CurrentBuffer,
    _Out_ ULONG *BufferIndex)
{
    uint64_t ClaimedMask = 0u;
    uint32_t CoreBuffer;
    ULONG Offset;
    int CoreStatus;

    if (Device == NULL || Cursor == NULL || BufferIndex == NULL ||
        !Cursor->Allocated || CurrentBuffer > APPLE_DISPLAY_CURSOR_BUFFER_COUNT) {
        return STATUS_INVALID_PARAMETER;
    }
    for (Offset = 0; Offset < APPLE_DISPLAY_CURSOR_BUFFER_COUNT; Offset++) {
        if (AppleDisplayRtkitPlatformCursorClaimed(
                &Device->DcpPlatform.Rtkit,
                Cursor->Buffers[Offset].Mapping.iova)) {
            ClaimedMask |= UINT64_C(1) << Offset;
        }
    }
    CoreStatus = asi_disp_cursor_select_buffer(
        APPLE_DISPLAY_CURSOR_BUFFER_COUNT, (uint32_t)CurrentBuffer, ClaimedMask,
        &CoreBuffer);
    if (CoreStatus != ASI_DISP_CURSOR_OK) {
        return CoreStatus == ASI_DISP_CURSOR_ERR_BUSY
                   ? STATUS_DEVICE_BUSY
                   : STATUS_INVALID_PARAMETER;
    }
    *BufferIndex = (ULONG)CoreBuffer;
    return STATUS_SUCCESS;
}
#endif

static NTSTATUS AppleDisplayReleaseCursorLocked(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    VOID *RawAllocation;
    VOID *ShadowAllocation;
    KIRQL OldIrql;
    ULONG Index;
    int CoreStatus;

    if (Device == NULL)
        return STATUS_INVALID_PARAMETER;
    Cursor = AppleDisplayCursorForDevice(Device);
    if (Cursor == NULL)
        return STATUS_SUCCESS;
    /* Pointer DDIs never acquire DcpRuntimeLock, so closing their independent
     * rundown while holding it cannot invert a lock order. No CPU shadow or
     * DART image is freed until every DDI that could name it has returned. */
    AppleDisplayCursorCloseAdmissionLocked(Device);
    if (Cursor->RawAllocation == NULL) {
        if (Cursor->ShadowAllocation != NULL)
            ExFreePoolWithTag(Cursor->ShadowAllocation,
                              APPLE_DISPLAY_POOL_TAG);
        KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
        RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        return STATUS_SUCCESS;
    }
    /* The generic stop phase must establish this proof even when no cursor was
     * ever allocated. Never make cursor release the operation that powers off
     * or stops DCP; it only consumes the already-established barrier. */
    if (Device->DcpTakeoverActive &&
        Device->DcpPlatform.Rtkit.Swap.quiesced == 0u)
        return STATUS_DEVICE_BUSY;
    asi_disp_cursor_visibility_commit(&Cursor->Visibility, false);
    for (Index = 0; Index < APPLE_DISPLAY_CURSOR_BUFFER_COUNT; Index++) {
        if (Cursor->Buffers[Index].Mapping.dcp_owned == 0u &&
            Cursor->Buffers[Index].Mapping.disp_owned == 0u) {
            continue;
        }
        CoreStatus = asi_disp_scanout_unmap(
            &Device->DcpPlatform.DcpDart.Runtime,
            &Device->DcpPlatform.ScanoutDart.Runtime,
            &Cursor->Buffers[Index].Mapping);
        if (CoreStatus != ASI_DISP_SCANOUT_MAP_OK)
            return STATUS_DEVICE_BUSY;
    }
    RawAllocation = Cursor->RawAllocation;
    ShadowAllocation = Cursor->ShadowAllocation;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    RtlZeroMemory(&AppleDisplayCursor, sizeof(AppleDisplayCursor));
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    MmFreeContiguousMemory(RawAllocation);
    if (ShadowAllocation != NULL)
        ExFreePoolWithTag(ShadowAllocation, APPLE_DISPLAY_POOL_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplaySetPointerShape(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_SETPOINTERSHAPE *pSetPointerShape)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    struct asi_disp_cursor_shape NewShape;
    VOID *ShadowAddress;
    ULONG ShadowIndex;
    KIRQL OldIrql;
    NTSTATUS Status;
    int CoreStatus;
#endif

    if (Device == NULL || pSetPointerShape == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pSetPointerShape->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID)
        return STATUS_INVALID_PARAMETER;
#if !APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    return STATUS_NOT_IMPLEMENTED;
#else
    /* DCP's blend surface consumes premultiplied 32-bpp ARGB only. Never
     * claim monochrome or XOR/masked cursors that this path cannot express. */
    if (pSetPointerShape->Flags.Value != 0x2u)
        return STATUS_NOT_SUPPORTED;
    if (!Device->Committed)
        return STATUS_SUCCESS;
    if (!AppleDisplayCursorDdiAcquire(Device, &Cursor))
        return STATUS_DEVICE_NOT_READY;
    KeEnterCriticalRegion();
    ExAcquirePushLockExclusive(&AppleDisplayCursorShapeLock);

    /* The caller owns pPixels only for this call. Copy it into a CPU-only
     * shadow that no DCP transaction can name; the worker later rotates that
     * snapshot into an unclaimed mapped image. */
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    if (Cursor->WorkerShadow < APPLE_DISPLAY_CURSOR_SHADOW_COUNT) {
        ShadowIndex = Cursor->WorkerShadow == 0u ? 1u : 0u;
    } else {
        ShadowIndex = Cursor->DesiredShadow == 0u ? 1u : 0u;
    }
    ShadowAddress = Cursor->Shadows[ShadowIndex].CpuAddress;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    __try {
        CoreStatus = asi_disp_cursor_copy_argb(
            pSetPointerShape->pPixels, pSetPointerShape->Width,
            pSetPointerShape->Height, pSetPointerShape->Pitch,
            pSetPointerShape->XHot, pSetPointerShape->YHot,
            ShadowAddress,
            ASI_DISP_CURSOR_BUFFER_SIZE, &NewShape);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Status = GetExceptionCode();
        ExReleasePushLockExclusive(&AppleDisplayCursorShapeLock);
        KeLeaveCriticalRegion();
        AppleDisplayCursorDdiRelease();
        return Status;
    }
    if (CoreStatus != ASI_DISP_CURSOR_OK) {
        Status = CoreStatus == ASI_DISP_CURSOR_ERR_FORMAT
                     ? STATUS_NOT_SUPPORTED
                     : STATUS_INVALID_PARAMETER;
        ExReleasePushLockExclusive(&AppleDisplayCursorShapeLock);
        KeLeaveCriticalRegion();
        AppleDisplayCursorDdiRelease();
        return Status;
    }
    KeMemoryBarrier();
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    if (!Cursor->AdmissionOpen || !Cursor->Allocated) {
        KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
        ExReleasePushLockExclusive(&AppleDisplayCursorShapeLock);
        KeLeaveCriticalRegion();
        AppleDisplayCursorDdiRelease();
        return STATUS_DEVICE_NOT_READY;
    }
    Cursor->Shadows[ShadowIndex].Shape = NewShape;
    Cursor->Shape = NewShape;
    Cursor->DesiredShadow = ShadowIndex;
    Cursor->ShapeValid = TRUE;
    Cursor->ShapeGeneration++;
    if (Cursor->ShapeGeneration == 0u)
        Cursor->ShapeGeneration++;
    (VOID)AppleDisplayCursorNextGenerationLocked(Cursor);
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    ExReleasePushLockExclusive(&AppleDisplayCursorShapeLock);
    KeLeaveCriticalRegion();
    AppleDisplayScheduleCursor(Device, KeQueryInterruptTime());
    Status = STATUS_SUCCESS;
    AppleDisplayCursorDdiRelease();
    return Status;
#endif
}

static VOID AppleDisplayCaptureDebugSnapshot(
    _In_ PAPPLE_DISPLAY_DEVICE Device, _In_ ULONG Reason,
    _Out_ PAPPLE_DISPLAY_DEBUG_SNAPSHOT Snapshot)
{
    PLIST_ENTRY Entry;

    RtlZeroMemory(Snapshot, sizeof(*Snapshot));
    Snapshot->signature = APPLE_DISPLAY_DEBUG_SIGNATURE;
    Snapshot->version = APPLE_DISPLAY_DEBUG_VERSION;
    Snapshot->size = (uint32_t)sizeof(*Snapshot);
    Snapshot->reason = Reason;
    /* Diagnostics must not wait behind a stuck polling firmware call. A
     * valid header with runtime_lock_acquired=0 is itself a hang signature. */
    if (!ExTryToAcquireFastMutex(&Device->DcpRuntimeLock)) {
        return;
    }
    Snapshot->runtime_lock_acquired = 1;
    Snapshot->started = Device->Started ? 1u : 0u;
    /* v2 reports effective inherited-display ownership. The appended
     * retained_fallback_active field distinguishes callback acquisition
     * from a validated DART-based initialization. */
    Snapshot->post_display_owned =
        (Device->PostDisplayOwned || Device->InheritedFallbackActive) ? 1u : 0u;
    Snapshot->dcp_present = Device->DcpPlatform.Present ? 1u : 0u;
    Snapshot->dcp_takeover_active = Device->DcpTakeoverActive ? 1u : 0u;
    Snapshot->inherited_framebuffer_ready =
        Device->DcpPlatform.InheritedFramebufferReady ? 1u : 0u;
    Snapshot->iboot_ready =
        Device->DcpPlatform.Rtkit.IbootReady ? 1u : 0u;
    Snapshot->panel_powered =
        Device->DcpPlatform.Rtkit.PanelPowered ? 1u : 0u;
    Snapshot->rtkit_crashed =
        AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit) ? 1u : 0u;
    Snapshot->boot_stage = Device->DcpPlatform.Rtkit.BootStage;
    Snapshot->timing_count = Device->DcpPlatform.Rtkit.TimingCount;
    Snapshot->color_count = Device->DcpPlatform.Rtkit.ColorCount;
    for (Entry = Device->ScanoutList.Flink;
         Entry != &Device->ScanoutList; Entry = Entry->Flink) {
        Snapshot->mapped_scanout_count++;
    }
    Snapshot->external_scanout_active =
        Device->ScanoutState.active_handle != NULL ? 1u : 0u;
    Snapshot->scanout_ownership_epoch =
        Device->ScanoutState.ownership_epoch;
    Snapshot->post_framebuffer_physical =
        (uint64_t)Device->PostDisplayInfo.PhysicAddress.QuadPart;
    Snapshot->inherited_framebuffer_dva =
        Device->DcpPlatform.InheritedFramebufferDva;
    Snapshot->dcp_dart_root_physical =
        Device->DcpPlatform.DcpDart.Snapshot.root_physical;
    Snapshot->scanout_dart_root_physical =
        Device->DcpPlatform.ScanoutDart.Snapshot.root_physical;
    Snapshot->retained_fallback_active =
        Device->InheritedFallbackActive ? 1u : 0u;
    Snapshot->start_source = Device->StartTelemetry.source;
    Snapshot->swap_complete_input_size =
        Device->DcpPlatform.Rtkit.SwapCompleteInputSize;
    Snapshot->swap_complete_layout =
        Device->DcpPlatform.Rtkit.SwapCompleteLayout;
    Snapshot->swaps_submitted = Device->DcpPlatform.Rtkit.Swap.submitted_count;
    Snapshot->swaps_completed = Device->DcpPlatform.Rtkit.Swap.completed_count;
    Snapshot->swaps_abandoned = Device->DcpPlatform.Rtkit.Swap.abandoned_count;
    Snapshot->swap_phase_resyncs = Device->DcpPlatform.Rtkit.Swap.resync_count;
    Snapshot->dcpep_callbacks_seen =
        Device->DcpPlatform.Rtkit.Dcpep.callbacks_seen;
    Snapshot->dcpep_callbacks_declined =
        Device->DcpPlatform.Rtkit.Dcpep.callbacks_declined;
    Snapshot->isr_entries = Device->IsrEntries;
    Snapshot->isr_entries_not_ours = Device->IsrEntriesNotOurs;
    Snapshot->isr_messages = Device->IsrMessagesObserved;
    Snapshot->isr_dropped = Device->IsrRing.dropped;
    Snapshot->brightness_v1_configured =
        Device->BrightnessV1Configured ? 1u : 0u;
    Snapshot->brightness_interface_enabled =
        Device->BrightnessInterfaceEnabled ? 1u : 0u;
    Snapshot->brightness_maximum_nits = Device->BrightnessMaximumNits;
    Snapshot->desired_brightness_percent =
        Device->DesiredBrightnessPercent;
    Snapshot->desired_brightness_nits = Device->DesiredBrightnessNits;
    Snapshot->desired_brightness_dac = Device->DesiredBrightnessDac;
    Snapshot->applied_brightness_percent =
        Device->AppliedBrightnessPercent;
    Snapshot->applied_brightness_nits = Device->AppliedBrightnessNits;
    Snapshot->applied_brightness_dac = Device->AppliedBrightnessDac;
    Snapshot->brightness_update_pending =
        Device->BrightnessUpdatePending ? 1u : 0u;
    Snapshot->brightness_interface_queries =
        Device->RuntimeTelemetry.brightness_interface_queries;
    Snapshot->brightness_interface_rejections =
        Device->RuntimeTelemetry.brightness_interface_rejections;
    Snapshot->brightness_get_possible_calls =
        Device->RuntimeTelemetry.brightness_get_possible_calls;
    Snapshot->brightness_get_calls =
        Device->RuntimeTelemetry.brightness_get_calls;
    Snapshot->brightness_set_calls =
        Device->RuntimeTelemetry.brightness_set_calls;
    Snapshot->brightness_set_failures =
        Device->RuntimeTelemetry.brightness_set_failures;
    Snapshot->last_brightness_status =
        Device->RuntimeTelemetry.last_brightness_status;
    Snapshot->brightness_apply_count =
        Device->RuntimeTelemetry.brightness_apply_count;
    RtlCopyMemory(&Snapshot->dcpep_last_declined_tag,
                  Device->DcpPlatform.Rtkit.Dcpep.last_declined_tag,
                  sizeof(Snapshot->dcpep_last_declined_tag));
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
}

static NTSTATUS AppleDisplayEscape(_In_ const HANDLE hAdapter,
                                   _In_ const DXGKARG_ESCAPE *pEscape)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    struct apple_display_escape_v1 Request;
    struct apple_display_escape_v1 Response;

    if (Device == NULL || pEscape == NULL ||
        pEscape->pPrivateDriverData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (pEscape->PrivateDriverDataSize < sizeof(Request)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    __try {
        RtlCopyMemory(&Request, pEscape->pPrivateDriverData, sizeof(Request));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    if (Request.signature != APPLE_DISPLAY_ESCAPE_SIGNATURE ||
        Request.version != APPLE_DISPLAY_ESCAPE_VERSION ||
        Request.size != (uint32_t)sizeof(Request) ||
        Request.operation != APPLE_DISPLAY_ESCAPE_QUERY_SNAPSHOT) {
        return STATUS_NOT_SUPPORTED;
    }
    RtlZeroMemory(&Response, sizeof(Response));
    Response.signature = APPLE_DISPLAY_ESCAPE_SIGNATURE;
    Response.version = APPLE_DISPLAY_ESCAPE_VERSION;
    Response.size = (uint32_t)sizeof(Response);
    Response.operation = APPLE_DISPLAY_ESCAPE_QUERY_SNAPSHOT;
    AppleDisplayCaptureDebugSnapshot(Device, 0, &Response.snapshot);
    __try {
        RtlCopyMemory(pEscape->pPrivateDriverData, &Response,
                      sizeof(Response));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayCollectDbgInfo(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_COLLECTDBGINFO *pCollectDbgInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    PAPPLE_DISPLAY_DEBUG_SNAPSHOT Snapshot;

    if (Device == NULL || pCollectDbgInfo == NULL ||
        pCollectDbgInfo->pBuffer == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (pCollectDbgInfo->BufferSize < sizeof(*Snapshot)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    Snapshot = (PAPPLE_DISPLAY_DEBUG_SNAPSHOT)pCollectDbgInfo->pBuffer;
    if (pCollectDbgInfo->pExtension != NULL) {
        RtlZeroMemory(pCollectDbgInfo->pExtension,
                      sizeof(*pCollectDbgInfo->pExtension));
    }
    AppleDisplayCaptureDebugSnapshot(Device, pCollectDbgInfo->Reason,
                                     Snapshot);
    return STATUS_SUCCESS;
}

/* ---- embedded full-miniport library surface ---- */

#if defined(APPLE_DISPLAY_EMBEDDED_LIBRARY)

NTSTATUS AppleDisplayLibraryInitializeEmbedded(
    _Out_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ SIZE_T DeviceSize,
    _In_ SIZE_T StartedOffset,
    _In_ SIZE_T InventoryReadyOffset,
    _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    /* Fail before touching caller-owned storage if any translation unit was
     * built against a different WDK interface layout.  The size catches tail
     * growth; the two offsets catch a same-sized but differently arranged
     * structure before SetResourceInventory can read a foreign Started bit. */
    if (DeviceSize != sizeof(*Device) ||
        StartedOffset != FIELD_OFFSET(APPLE_DISPLAY_DEVICE, Started) ||
        InventoryReadyOffset != FIELD_OFFSET(
                                    APPLE_DISPLAY_DEVICE,
                                    EmbeddedResourceInventoryReady)) {
        return STATUS_REVISION_MISMATCH;
    }
    NTSTATUS Status = AppleDisplayInitializeDeviceStorage(
        Device, PhysicalDeviceObject);

    if (NT_SUCCESS(Status)) {
        Device->EmbeddedSuppressNotifyDpc = TRUE;
    }
    return Status;
}

NTSTATUS AppleDisplayLibraryRemoveEmbedded(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayRemoveDeviceCommon(Device, FALSE);
}

NTSTATUS AppleDisplayLibraryBeginScanoutQuiesce(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device)
{
    return AppleDisplayBeginScanoutQuiesce(Device);
}

NTSTATUS AppleDisplayLibrarySetResourceInventory(
    _Inout_ PAPPLE_DISPLAY_DEVICE Device,
    _In_ const struct asi_disp_dcp_resource_inventory *Inventory)
{
    struct asi_disp_dcp_memory_resource
        memory[ASI_DISP_DCP_MEMORY_RESOURCE_COUNT];
    struct asi_disp_dcp_resource_inventory validated;
    uint32_t interrupts[ASI_DISP_DCP_INTERRUPT_COUNT];
    size_t memory_count = ASI_DISP_DCP_RESOURCE_COUNT;
    size_t interrupt_count;
    size_t index;

    if (Device == NULL || Inventory == NULL || Device->Started) {
        return STATUS_INVALID_PARAMETER;
    }
    for (index = 0u; index < ASI_DISP_DCP_RESOURCE_COUNT; index++) {
        memory[index] = Inventory->memory[index];
    }
    if (Inventory->boot_framebuffer_present) {
        memory[memory_count++] = Inventory->boot_framebuffer;
    }
    /* Rebuild the granted vectors densely. Inventory->interrupts[] is indexed
     * by ROLE, so a 935-only grant leaves slots 0..3 zero; copying five slots
     * verbatim fed {0,0,0,0,935} back in and the by-value match rejected the
     * zeros. */
    interrupt_count = asi_disp_dcp_resources_granted_interrupts(
        Inventory, interrupts, ARRAYSIZE(interrupts));
    if (asi_disp_dcp_resources_validate(
            memory, memory_count, interrupts, interrupt_count,
            &validated) != ASI_DISP_DCP_RESOURCE_OK ||
        !validated.boot_framebuffer_present) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Device->EmbeddedResourceInventory = validated;
    Device->EmbeddedResourceInventoryReady = TRUE;
    return STATUS_SUCCESS;
}

/*
 * Hand the hardware I2A FIFO to the ISR, or take it back.
 *
 * This is deliberately NOT called from AppleDisplayStartDevice. The owning
 * miniport's interrupt routine only begins forwarding to ours once IT marks
 * the display started, and that happens after our start returns. Arming any
 * earlier leaves a window where this side is ring-only and nothing is pushing:
 * measured on 0.1.732, AppleDisplayProbeSwapCompletion runs in exactly that
 * window, starved, and the whole devnode failed with STATUS_DEVICE_NOT_READY
 * and CM_PROB_FAILED_POST_START.
 *
 * Disarming is equally load bearing on teardown, so the reader takes the FIFO
 * back the moment the ISR stops being called.
 */
VOID AppleDisplayLibraryObserveIsrDelivery(VOID)
{
    AppleDisplayDcpepRingObserveDelivery();
}

VOID AppleDisplayLibraryArmIsrRing(const PVOID Context, BOOLEAN Arm)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device == NULL)
        return;
    AppleDisplayArmIsrRingInternal(Device, Arm);
}

#define APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(Name, Target, Params, Args) \
    NTSTATUS Name Params { return Target Args; }

APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryStartDevice, AppleDisplayStartDevice,
    (const PVOID Context, PDXGK_START_INFO StartInfo,
     PDXGKRNL_INTERFACE Interface, PULONG Sources, PULONG Children),
    (Context, StartInfo, Interface, Sources, Children))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryStopDevice, AppleDisplayStopDevice,
    (const PVOID Context), (Context))

BOOLEAN AppleDisplayLibraryInterruptRoutine(
    const PVOID Context, ULONG MessageNumber)
{
    return AppleDisplayInterruptRoutine(Context, MessageNumber);
}

VOID AppleDisplayLibraryDpcRoutine(const PVOID Context)
{
    AppleDisplayDpcRoutine(Context);
}

APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryChildRelations, AppleDisplayQueryChildRelations,
    (const PVOID Context, PDXGK_CHILD_DESCRIPTOR Relations, ULONG Size),
    (Context, Relations, Size))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryChildStatus, AppleDisplayQueryChildStatus,
    (const PVOID Context, PDXGK_CHILD_STATUS Status,
     BOOLEAN NonDestructiveOnly),
    (Context, Status, NonDestructiveOnly))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryDeviceDescriptor,
    AppleDisplayQueryDeviceDescriptor,
    (const PVOID Context, ULONG ChildUid,
     PDXGK_DEVICE_DESCRIPTOR Descriptor),
    (Context, ChildUid, Descriptor))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySetPowerState, AppleDisplaySetPowerState,
    (const PVOID Context, ULONG DeviceUid,
     DEVICE_POWER_STATE DevicePowerState, POWER_ACTION ActionType),
    (Context, DeviceUid, DevicePowerState, ActionType))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryNotifyAcpiEvent, AppleDisplayNotifyAcpiEvent,
    (const PVOID Context, DXGK_EVENT_TYPE EventType, ULONG Event,
     PVOID Argument, PULONG AcpiFlags),
    (Context, EventType, Event, Argument, AcpiFlags))

VOID AppleDisplayLibraryGetVSyncFrequency(
    const PVOID Context, UINT *Numerator, UINT *Denominator)
{
    const PAPPLE_DISPLAY_DEVICE Device = (const PAPPLE_DISPLAY_DEVICE)Context;
    D3DKMDT_VIDEO_SIGNAL_INFO signal;

    if (Numerator == NULL || Denominator == NULL)
        return;
    /* Legal, if imprecise, answer if we are asked before the device exists. */
    *Numerator = ASI_DISP_J414S_FALLBACK_REFRESH_HZ;
    *Denominator = 1u;
    if (Device == NULL)
        return;
    RtlZeroMemory(&signal, sizeof(signal));
    AppleDisplayFillSignalInfo(Device, &signal);
    if (signal.VSyncFreq.Numerator == 0u || signal.VSyncFreq.Denominator == 0u)
        return;
    *Numerator = signal.VSyncFreq.Numerator;
    *Denominator = signal.VSyncFreq.Denominator;
}

BOOLEAN AppleDisplayLibraryHardwareCursorReady(_In_ const PVOID Context)
{
#if !APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    UNREFERENCED_PARAMETER(Context);
    return FALSE;
#else
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)Context);
    PAPPLE_DISPLAY_CURSOR_CONTEXT Cursor;
    KIRQL OldIrql;
    BOOLEAN Ready;

    if (Device == NULL || KeGetCurrentIrql() > DISPATCH_LEVEL)
        return FALSE;
    KeAcquireSpinLock(&AppleDisplayCursorLock, &OldIrql);
    Cursor = AppleDisplayCursorForDevice(Device);
    Ready = Cursor != NULL && Cursor->Allocated &&
            Cursor->CapabilityReady && Cursor->AdmissionOpen;
    KeReleaseSpinLock(&AppleDisplayCursorLock, OldIrql);
    return Ready;
#endif
}

VOID AppleDisplayLibraryResetDevice(const PVOID Context)
{
    AppleDisplayResetDevice(Context);
}

APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryInterface, AppleDisplayQueryInterface,
    (const PVOID Context, PQUERY_INTERFACE QueryInterface),
    (Context, QueryInterface))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySetPointerPosition, AppleDisplaySetPointerPosition,
    (const HANDLE Context, const DXGKARG_SETPOINTERPOSITION *Position),
    (Context, Position))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySetPointerShape, AppleDisplaySetPointerShape,
    (const HANDLE Context, const DXGKARG_SETPOINTERSHAPE *Shape),
    (Context, Shape))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryIsSupportedVidPn, AppleDisplayIsSupportedVidPn,
    (const HANDLE Context, DXGKARG_ISSUPPORTEDVIDPN *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryRecommendFunctionalVidPn,
    AppleDisplayRecommendFunctionalVidPn,
    (const HANDLE Context,
     const DXGKARG_RECOMMENDFUNCTIONALVIDPN *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryEnumVidPnCofuncModality,
    AppleDisplayEnumVidPnCofuncModality,
    (const HANDLE Context,
     const DXGKARG_ENUMVIDPNCOFUNCMODALITY *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySetVidPnSourceVisibility,
    AppleDisplaySetVidPnSourceVisibility,
    (const HANDLE Context,
     const DXGKARG_SETVIDPNSOURCEVISIBILITY *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryCommitVidPn, AppleDisplayCommitVidPn,
    (const HANDLE Context, const DXGKARG_COMMITVIDPN *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryUpdateActiveVidPnPresentPath,
    AppleDisplayUpdateActiveVidPnPresentPath,
    (const HANDLE Context,
     const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryRecommendMonitorModes,
    AppleDisplayRecommendMonitorModes,
    (const HANDLE Context, const DXGKARG_RECOMMENDMONITORMODES *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryQueryVidPnHWCapability,
    AppleDisplayQueryVidPnHWCapability,
    (const HANDLE Context, DXGKARG_QUERYVIDPNHWCAPABILITY *Args),
    (Context, Args))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership,
    AppleDisplayStopDeviceAndReleasePostDisplayOwnership,
    (PVOID Context, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
     PDXGK_DISPLAY_INFORMATION DisplayInfo),
    (Context, TargetId, DisplayInfo))
APPLE_DISPLAY_LIBRARY_FORWARD_STATUS(
    AppleDisplayLibrarySystemDisplayEnable, AppleDisplaySystemDisplayEnable,
    (PVOID Context, D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
     PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags, PUINT Width, PUINT Height,
     D3DDDIFORMAT *ColorFormat),
    (Context, TargetId, Flags, Width, Height, ColorFormat))

VOID AppleDisplayLibrarySystemDisplayWrite(
    PVOID Context, PVOID Source, UINT SourceWidth, UINT SourceHeight,
    UINT SourceStride, UINT PositionX, UINT PositionY)
{
    AppleDisplaySystemDisplayWrite(Context, Source, SourceWidth,
                                   SourceHeight, SourceStride,
                                   PositionX, PositionY);
}

#undef APPLE_DISPLAY_LIBRARY_FORWARD_STATUS

#else

/* ---- entry ---- */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject,
                     _In_ PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA InitialData;

    /*
     * FIRST STATEMENT, deliberately: this must run before any allocation the
     * driver can possibly make.
     *
     * POOL_NX_OPTIN is defined by the build, but the define alone does
     * nothing -- it only rewrites the legacy ExAllocatePoolWithTag family,
     * and even then only if this call has already set the runtime flag. This
     * driver allocates exclusively through ExAllocatePool2 with explicit
     * POOL_FLAG_NON_PAGED, so nothing in OUR source needs it.
     *
     * It is here for the allocations we do not write: WDK header inlines can
     * allocate on our behalf, and tests/check-kernel-safety.py cannot see
     * inside them because they are not in our source. The scan secures the
     * code we write; this call secures the code we compile against. Task #10
     * found this half after this driver's build-time guard found the other.
     */
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);

    if (DriverObject == NULL || RegistryPath == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&InitialData, sizeof(InitialData));
    /* KMDDOD_INITIALIZATION_DATA requires the functional-interface version
     * from the active WDK, independently of the WDDM 1.2 capability this
     * display-only driver reports through DXGK_DRIVERCAPS. */
    InitialData.Version = DXGKDDI_INTERFACE_VERSION;

    InitialData.DxgkDdiAddDevice = AppleDisplayAddDevice;
    InitialData.DxgkDdiStartDevice = AppleDisplayStartDevice;
    InitialData.DxgkDdiStopDevice = AppleDisplayStopDevice;
    InitialData.DxgkDdiRemoveDevice = AppleDisplayRemoveDevice;
    InitialData.DxgkDdiDispatchIoRequest = AppleDisplayDispatchIoRequest;
    InitialData.DxgkDdiInterruptRoutine = AppleDisplayInterruptRoutine;
    InitialData.DxgkDdiDpcRoutine = AppleDisplayDpcRoutine;
    InitialData.DxgkDdiQueryChildRelations = AppleDisplayQueryChildRelations;
    InitialData.DxgkDdiQueryChildStatus = AppleDisplayQueryChildStatus;
    InitialData.DxgkDdiQueryDeviceDescriptor = AppleDisplayQueryDeviceDescriptor;
    InitialData.DxgkDdiSetPowerState = AppleDisplaySetPowerState;
    InitialData.DxgkDdiNotifyAcpiEvent = AppleDisplayNotifyAcpiEvent;
    InitialData.DxgkDdiResetDevice = AppleDisplayResetDevice;
    InitialData.DxgkDdiUnload = AppleDisplayUnload;
    InitialData.DxgkDdiQueryInterface = AppleDisplayQueryInterface;
    InitialData.DxgkDdiControlEtwLogging = AppleDisplayControlEtwLogging;
    InitialData.DxgkDdiQueryAdapterInfo = AppleDisplayQueryAdapterInfo;
    /* No palette callback: the only advertised source mode is 32-bpp. */
    InitialData.DxgkDdiSetPointerPosition = AppleDisplaySetPointerPosition;
    InitialData.DxgkDdiSetPointerShape = AppleDisplaySetPointerShape;
    InitialData.DxgkDdiEscape = AppleDisplayEscape;
    InitialData.DxgkDdiCollectDbgInfo = AppleDisplayCollectDbgInfo;
    InitialData.DxgkDdiIsSupportedVidPn = AppleDisplayIsSupportedVidPn;
    InitialData.DxgkDdiRecommendFunctionalVidPn = AppleDisplayRecommendFunctionalVidPn;
    InitialData.DxgkDdiEnumVidPnCofuncModality = AppleDisplayEnumVidPnCofuncModality;
    InitialData.DxgkDdiSetVidPnSourceVisibility =
        AppleDisplaySetVidPnSourceVisibility;
    InitialData.DxgkDdiCommitVidPn = AppleDisplayCommitVidPn;
    InitialData.DxgkDdiUpdateActiveVidPnPresentPath =
        AppleDisplayUpdateActiveVidPnPresentPath;
    InitialData.DxgkDdiRecommendMonitorModes = AppleDisplayRecommendMonitorModes;
    /*
     * No VSync control, and the reason is the hardware, not the KMDDOD
     * contract. The earlier claim here -- that a display-only driver is
     * forbidden these DDIs -- was wrong, and checking the pinned WDK settles
     * it: KMDDOD_INITIALIZATION_DATA carries DxgkDdiControlInterrupt directly
     * under the comment "New DDI for HW VSync", alongside DxgkDdiGetScanLine
     * (Include/10.0.26100.0/km/dispmprt.h:3078-3105), and
     * DXGK_INTERRUPT_DISPLAYONLY_VSYNC = 5 exists for exactly this
     * (shared/d3dkmddi.h:695). A KMDOD may report hardware VSync.
     *
     * It stays NULL because there is nothing to report. This hardware raises
     * no periodic display interrupt for anyone: the T6020 DCP device-tree
     * node has no interrupts property at all, only a mailbox, and Asahi's
     * driver registers no enable_vblank and never calls drm_vblank_init. The
     * only completion signal is the one-shot dcpep D589 callback -- see
     * docs/j414s-display-driver.md SS4 and the commentary on
     * ASI_DCPEP_CB_SWAP_COMPLETE_ID in
     * drivers/AppleDcp/AppleDcpDcpepCore.h. Advertising ControlInterrupt
     * without a source would promise dxgkrnl a periodic edge that never
     * arrives.
     *
     * If a periodic report is ever manufactured from those one-shot
     * completions, DXGK_INTERRUPT_DISPLAYONLY_VSYNC is the right notification
     * (it carries only a VidPnTargetId, d3dkmddi.h:1036-1039) rather than the
     * CRTC variant, whose PhysicalAddress presupposes an OS-supplied scanout
     * address this inherited framebuffer does not have. The phase model such
     * a report would need, and its failure modes, are implemented and
     * host-tested in AppleDisplaySwapCore.c.
     */
    InitialData.DxgkDdiQueryVidPnHWCapability = AppleDisplayQueryVidPnHWCapability;
    InitialData.DxgkDdiPresentDisplayOnly = AppleDisplayPresentDisplayOnly;
    InitialData.DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        AppleDisplayStopDeviceAndReleasePostDisplayOwnership;
    InitialData.DxgkDdiSystemDisplayEnable = AppleDisplaySystemDisplayEnable;
    InitialData.DxgkDdiSystemDisplayWrite = AppleDisplaySystemDisplayWrite;

    return DxgkInitializeDisplayOnlyDriver(DriverObject, RegistryPath, &InitialData);
}

#endif /* APPLE_DISPLAY_EMBEDDED_LIBRARY */
