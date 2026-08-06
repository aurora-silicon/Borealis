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
 * child (internal panel, always connected), one VidPN source and target
 * with exactly one mode (the inherited geometry), copy dirty rectangles
 * into the scanout on PresentDisplayOnly, and hand the framebuffer back in
 * StopDeviceAndReleasePostDisplayOwnership. A resource-backed instance can
 * additionally opt into the polling DCP b1 path with the device software-key
 * DWORD Parameters\\EnableDcpTakeover=1. That hardware-validation path wakes
 * RTKit, selects a firmware-reported mode, re-publishes the inherited surface,
 * and handles power transitions; the packaged default remains POST-only.
 */

#include "AppleDisplay.h"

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

/* {B5E8A7C4-3D41-4A08-9C56-7E014414D15F}.  Keep byte-identical to the
 * public declaration in AppleDisplayGpuInterface.h. */
static const GUID GUID_APPLE_DISPLAY_GPU_INTERFACE =
    APPLE_DISPLAY_GPU_INTERFACE_V1_GUID_INITIALIZER;

/* {72F0F898-E20D-495D-8A4F-6A5C9F5B1651}. Version 2 is intentionally a
 * distinct interface identity; the v1 structure is never extended in place. */
static const GUID GUID_APPLE_DISPLAY_GPU_INTERFACE_V2 =
    APPLE_DISPLAY_GPU_INTERFACE_V2_GUID_INITIALIZER;

/* ---- helpers ---- */

static PAPPLE_DISPLAY_DEVICE AppleDisplayFromContext(VOID *MiniportDeviceContext)
{
    return (PAPPLE_DISPLAY_DEVICE)MiniportDeviceContext;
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

static BOOLEAN AppleDisplayDcpTakeoverEnabled(
    PAPPLE_DISPLAY_DEVICE Device)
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
     * The gate lives in the Parameters SUBKEY of the driver software key,
     * because that is where the INF's `HKR, Parameters, EnableDcpTakeover`
     * puts it and what the README documents.
     *
     * This previously queried the value at the ROOT of the software key,
     * which no INF or document ever writes. The default therefore came out
     * right for the wrong reason -- the value was simply never found, so the
     * takeover stayed off -- while the documented way to TURN IT ON could
     * never have worked. That is the expensive kind of wrong: setting the
     * documented key, booting, and seeing no DCP activity looks exactly like
     * "the DCP path is broken" rather than "the knob was never read".
     * tests/test_apple_display_takeover_gate.py now pins the two locations
     * together.
     */
    RtlInitUnicodeString(&ValueName, L"EnableDcpTakeover");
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
    if ((!Device->DcpPlatform.Rtkit.IbootReady || Crashed) &&
        (Device->DcpPlatform.Rtkit.Booted ||
         Device->DcpPlatform.Rtkit.Transport.rtkit.booted)) {
        Status = AppleDisplayRtkitPlatformQuiesce(
            &Device->DcpPlatform.Rtkit);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    if (!Device->DcpPlatform.Rtkit.IbootReady || Crashed) {
        Status = AppleDisplayRtkitPlatformBoot(&Device->DcpPlatform.Rtkit);
    } else if (!Device->DcpPlatform.Rtkit.PanelPowered) {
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
        return STATUS_SUCCESS;
    }
    /* Black the fallback before publishing it so an external-to-inherited
     * transition cannot briefly expose stale desktop pixels. */
    Status = AppleDisplayBlackInheritedFrameBuffer(Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (Device->ScanoutState.active_handle != NULL) {
        if (!Device->DcpTakeoverActive ||
            !Device->DcpPlatform.InheritedFramebufferReady) {
            return STATUS_DEVICE_NOT_READY;
        }
        Status = AppleDisplayRtkitPlatformPublishSurface(
            &Device->DcpPlatform.Rtkit,
            Device->DcpPlatform.InheritedFramebufferDva,
            Device->FrameBuffer.stride, Device->FrameBuffer.width,
            Device->FrameBuffer.height);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    }
    Device->SourceVisible = FALSE;
    return STATUS_SUCCESS;
}

/* ---- device lifecycle ---- */

static NTSTATUS AppleDisplayAddDevice(_In_ const PDEVICE_OBJECT PhysicalDeviceObject,
                                      _Outptr_ PVOID *MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device;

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
    RtlZeroMemory(Device, sizeof(*Device));
    Device->PhysicalDeviceObject = PhysicalDeviceObject;
    ExInitializeFastMutex(&Device->DcpRuntimeLock);
    InitializeListHead(&Device->ScanoutList);
    asi_disp_scanout_state_init(&Device->ScanoutState);
    Device->AdapterPowerState = PowerDeviceD0;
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

    UNREFERENCED_PARAMETER(DxgkStartInfo);

    if (Device == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    AppleDisplayInitializeStartTelemetry(Device);
    Device->PostDisplayOwned = FALSE;
    Device->InheritedFallbackActive = FALSE;
    RtlZeroMemory(&Device->PostDisplayInfo,
                  sizeof(Device->PostDisplayInfo));
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_ENTERED, STATUS_PENDING, TRUE);

    /* The same context can be restarted after StopDevice. Publish an offline
     * state before rebuilding the platform so retained interface clients fail
     * closed instead of observing a half-prepared firmware epoch. */
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!IsListEmpty(&Device->ScanoutList)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_ENTERED,
            STATUS_DEVICE_BUSY, TRUE);
        return STATUS_DEVICE_BUSY;
    }
    Device->Started = FALSE;
    Device->DcpTakeoverActive = FALSE;
    asi_disp_scanout_state_restore_inherited(&Device->ScanoutState);
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    Device->DxgkInterface = *DxgkInterface;
    Status = DxgkInterface->DxgkCbGetDeviceInformation(DxgkInterface->DeviceHandle,
                                                       &Device->DeviceInfo);
    Device->StartTelemetry.device_info_status = (int32_t)Status;
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_DEVICE_INFO,
        NT_SUCCESS(Status) ? STATUS_PENDING : Status, !NT_SUCCESS(Status));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = AppleDisplayDcpPlatformPrepare(
        Device->DeviceInfo.TranslatedResourceList, &Device->DcpPlatform);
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
    AcquireStatus = DxgkInterface->DxgkCbAcquirePostDisplayOwnership(
        DxgkInterface->DeviceHandle, &Device->PostDisplayInfo);
    Device->StartTelemetry.acquire_post_status = (int32_t)AcquireStatus;
    if (NT_SUCCESS(AcquireStatus) && Device->PostDisplayInfo.Width != 0) {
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
        Status = AppleDisplayRtkitPlatformBoot(&Device->DcpPlatform.Rtkit);
        if (NT_SUCCESS(Status)) {
            TakeoverActive = TRUE;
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
                       "quiescing and returning to POST-only scanout\n",
                       Device->DcpPlatform.Rtkit.BootStage, Status);
            ReleaseStatus =
                AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
            if (!NT_SUCCESS(ReleaseStatus)) {
                DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                           "AppleDisplay: DCP takeover cleanup failed "
                           "status=%x\n",
                           ReleaseStatus);
                AppleDisplayUnmapFrameBuffer(Device);
                return ReleaseStatus;
            }
        }
    } else if (Device->DcpPlatform.Present) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
                   "AppleDisplay: DCP takeover disabled or retained surface "
                   "unavailable; POST-only scanout remains active\n");
    }

    /* A 120 Hz VidPN is truthful only after the DCP path has both selected
     * the native timing and completed the dcpep timestamp handshake.  The
     * POST-only and dcpep-fallback paths retain the firmware's 60 Hz mode. */
    RefreshHz = (TakeoverActive && Device->DcpPlatform.Rtkit.DcpepReady &&
                 asi_disp_fb_is_j414s_native(
                     Device->PostDisplayInfo.Width,
                     Device->PostDisplayInfo.Height,
                     Device->PostDisplayInfo.Pitch))
                    ? ASI_DISP_J414S_REFRESH_HZ
                    : 60u;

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
        AppleDisplayUnmapFrameBuffer(Device);
        (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }
    if (asi_disp_timing_mu_rb(Device->PostDisplayInfo.Width,
                                Device->PostDisplayInfo.Height,
                                RefreshHz,
                                &Device->NativeTiming) != ASI_DISP_OK) {
        AppleDisplayPublishStartTelemetry(
            Device, APPLE_DISPLAY_START_STAGE_TIMING,
            STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE, TRUE);
        AppleDisplayUnmapFrameBuffer(Device);
        (void)AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
    }

    Device->SourceVisible = FALSE;
    Device->Committed = FALSE;
    Device->FullscreenPresentPending = FALSE;
    InterlockedExchange(&Device->CurrentRotation,
                        (LONG)D3DKMDT_VPPR_IDENTITY);
    Device->AdapterPowerState = PowerDeviceD0;
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    Device->DcpTakeoverActive = TakeoverActive;
    Device->Started = TRUE;
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL,
               "AppleDisplay: started POST framebuffer pa=%llx "
               "%lux%lu pitch=%lu format=%u\n",
               Device->PostDisplayInfo.PhysicAddress.QuadPart,
               Device->PostDisplayInfo.Width, Device->PostDisplayInfo.Height,
               Device->PostDisplayInfo.Pitch, Device->PostDisplayInfo.ColorFormat);
    *NumberOfVideoPresentSources = APPLE_DISPLAY_VIDPN_SOURCE_COUNT;
    *NumberOfChildren = APPLE_DISPLAY_CHILD_COUNT;
    AppleDisplayPublishStartTelemetry(
        Device, APPLE_DISPLAY_START_STAGE_COMPLETE, STATUS_SUCCESS, TRUE);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayStopDevice(_In_ const PVOID MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    NTSTATUS Status;

    if (Device == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!IsListEmpty(&Device->ScanoutList)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: refusing StopDevice with mapped v2 "
                   "scanout surfaces\n");
        return STATUS_DEVICE_BUSY;
    }
    Status = AppleDisplayRestoreInheritedForHandoffLocked(Device);
    if (!NT_SUCCESS(Status)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
    if (Device->FrameBuffer.base != NULL) {
        Device->SourceVisible = FALSE;
        Status = AppleDisplayBlackInheritedFrameBuffer(Device);
        if (!NT_SUCCESS(Status)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return Status;
        }
        Device->SourceVisible = TRUE;
    }
    Status = AppleDisplayDcpPlatformRelease(&Device->DcpPlatform);
    if (NT_SUCCESS(Status)) {
        Device->DcpTakeoverActive = FALSE;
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
    AppleDisplayUnmapFrameBuffer(Device);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayStopDeviceAndReleasePostDisplayOwnership(
    _In_ PVOID MiniportDeviceContext, _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);

    if (Device == NULL || DisplayInfo == NULL ||
        TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!IsListEmpty(&Device->ScanoutList)) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_BUSY;
    }
    if (!NT_SUCCESS(AppleDisplayRestoreInheritedForHandoffLocked(Device))) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_BUSY;
    }
    /* Fill before advertising visibility and before quiescing/releasing the
     * controller.  The next owner must inherit a powered, visible, linear
     * black surface rather than stale desktop contents. */
    if (Device->FrameBuffer.base != NULL) {
        NTSTATUS BlackStatus;

        Device->SourceVisible = FALSE;
        BlackStatus = AppleDisplayBlackInheritedFrameBuffer(Device);
        if (!NT_SUCCESS(BlackStatus)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return BlackStatus;
        }
        Device->SourceVisible = TRUE;
    }
    if (!NT_SUCCESS(AppleDisplayDcpPlatformRelease(&Device->DcpPlatform))) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_BUSY;
    }
    Device->DcpTakeoverActive = FALSE;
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
    AppleDisplayUnmapFrameBuffer(Device);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayRemoveDevice(_In_ const PVOID MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);

    if (Device != NULL) {
        if (InterlockedCompareExchange(&Device->InterfaceReferenceCount, 0, 0) !=
            0) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: refusing RemoveDevice with %ld active "
                       "GPU interface references\n",
                       Device->InterfaceReferenceCount);
            return STATUS_DEVICE_BUSY;
        }
        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        if (!IsListEmpty(&Device->ScanoutList)) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: refusing RemoveDevice with mapped v2 "
                       "scanout surfaces\n");
            return STATUS_DEVICE_BUSY;
        }
        if (!NT_SUCCESS(
                AppleDisplayRestoreInheritedForHandoffLocked(Device))) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return STATUS_DEVICE_BUSY;
        }
        if (!NT_SUCCESS(AppleDisplayDcpPlatformRelease(
                &Device->DcpPlatform))) {
            ExReleaseFastMutex(&Device->DcpRuntimeLock);
            return STATUS_DEVICE_BUSY;
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        AppleDisplayUnmapFrameBuffer(Device);
        ExFreePoolWithTag(Device, APPLE_DISPLAY_POOL_TAG);
    }
    return STATUS_SUCCESS;
}

/* ---- children / monitor ---- */

static NTSTATUS AppleDisplayQueryChildRelations(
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
    ChildRelations[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology =
        D3DKMDT_VOT_INTERNAL;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness =
        D3DKMDT_MOA_NONE;
    ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    ChildRelations[0].AcpiUid = 0;
    ChildRelations[0].ChildUid = APPLE_DISPLAY_CHILD_UID;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayQueryChildStatus(_In_ const PVOID MiniportDeviceContext,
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
        BOOLEAN Started;

        ExAcquireFastMutex(&Device->DcpRuntimeLock);
        Started = Device->Started;
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        /* The panel is physically fixed, but an inactive miniport no longer
         * owns a child. This also closes the queued PnP query race described
         * by Microsoft's KMDOD reference implementation. */
        ChildStatus->HotPlug.Connected = Started;
        return STATUS_SUCCESS;
    }
    case StatusRotation:
        return STATUS_INVALID_PARAMETER; /* D3DKMDT_MOA_NONE */
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS AppleDisplayQueryDeviceDescriptor(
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
        Caps->MaxPointerWidth = 0;  /* no hardware cursor: software pointer */
        Caps->MaxPointerHeight = 0;
        Caps->PointerCaps.Value = 0;
        Caps->SupportNonVGA = TRUE; /* no VGA on this platform, ever */
        Caps->SupportSmoothRotation = TRUE;
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* ---- VidPN: one source, one target, one mode ---- */

static VOID AppleDisplayFillSignalInfo(const PAPPLE_DISPLAY_DEVICE Device,
                                       D3DKMDT_VIDEO_SIGNAL_INFO *Signal)
{
    const struct asi_disp_timing *T = &Device->NativeTiming;
    uint32_t Htotal = (uint32_t)T->hactive + T->hblank;
    uint32_t Vtotal = (uint32_t)T->vactive + T->vblank;
    uint32_t PixelHz = T->pclk_10khz * 10000u;

    RtlZeroMemory(Signal, sizeof(*Signal));
    Signal->VideoStandard = D3DKMDT_VSS_OTHER;
    Signal->TotalSize.cx = (LONG)Htotal;
    Signal->TotalSize.cy = (LONG)Vtotal;
    Signal->ActiveSize.cx = (LONG)T->hactive;
    Signal->ActiveSize.cy = (LONG)T->vactive;
    Signal->VSyncFreq.Numerator = PixelHz;
    Signal->VSyncFreq.Denominator = Htotal * Vtotal;
    Signal->HSyncFreq.Numerator = PixelHz;
    Signal->HSyncFreq.Denominator = Htotal;
    Signal->PixelRate = PixelHz;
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
    return Format->PrimSurfSize.cx == Device->FrameBuffer.width &&
           Format->PrimSurfSize.cy == Device->FrameBuffer.height &&
           Format->VisibleRegionSize.cx == Device->FrameBuffer.width &&
           Format->VisibleRegionSize.cy == Device->FrameBuffer.height &&
           Format->Stride == Device->FrameBuffer.stride &&
           Format->PixelFormat == D3DDDIFMT_A8R8G8B8 &&
           (Format->ColorBasis == D3DKMDT_CB_SCRGB ||
            Format->ColorBasis == D3DKMDT_CB_UNINITIALIZED) &&
           Format->PixelValueAccessMode == D3DKMDT_PVAM_DIRECT;
}

static BOOLEAN AppleDisplayTargetModeMatches(
    const PAPPLE_DISPLAY_DEVICE Device,
    const D3DKMDT_VIDPN_TARGET_MODE *Mode)
{
    D3DKMDT_VIDEO_SIGNAL_INFO Expected;
    const D3DKMDT_VIDEO_SIGNAL_INFO *Signal;

    if (Mode == NULL) {
        return FALSE;
    }
    AppleDisplayFillSignalInfo(Device, &Expected);
    Signal = &Mode->VideoSignalInfo;
    return Signal->VideoStandard == Expected.VideoStandard &&
           Signal->TotalSize.cx == Expected.TotalSize.cx &&
           Signal->TotalSize.cy == Expected.TotalSize.cy &&
           Signal->ActiveSize.cx == Expected.ActiveSize.cx &&
           Signal->ActiveSize.cy == Expected.ActiveSize.cy &&
           Signal->VSyncFreq.Numerator == Expected.VSyncFreq.Numerator &&
           Signal->VSyncFreq.Denominator == Expected.VSyncFreq.Denominator &&
           Signal->HSyncFreq.Numerator == Expected.HSyncFreq.Numerator &&
           Signal->HSyncFreq.Denominator == Expected.HSyncFreq.Denominator &&
           Signal->PixelRate == Expected.PixelRate &&
           Signal->ScanLineOrdering == Expected.ScanLineOrdering;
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
    RotationOk = Path->ContentTransformation.Rotation == D3DKMDT_VPPR_IDENTITY ||
                 Path->ContentTransformation.Rotation == D3DKMDT_VPPR_ROTATE90 ||
                 Path->ContentTransformation.Rotation == D3DKMDT_VPPR_ROTATE180 ||
                 Path->ContentTransformation.Rotation == D3DKMDT_VPPR_ROTATE270 ||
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
    BOOLEAN *Matches)
{
    D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceInterface = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *SourceMode = NULL;
    D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetInterface = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *TargetMode = NULL;
    NTSTATUS Status;
    NTSTATUS ReleaseStatus;

    if (Matches == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *Matches = FALSE;

    Status = VidPnInterface->pfnAcquireSourceModeSet(
        VidPn, APPLE_DISPLAY_VIDPN_SOURCE_ID, &hSourceModeSet,
        &SourceInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = SourceInterface->pfnAcquirePinnedModeInfo(hSourceModeSet,
                                                       &SourceMode);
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
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayIsSupportedVidPn(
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
                &ModesMatch);
            if (!NT_SUCCESS(Status)) {
                pIsSupportedVidPn->IsVidPnSupported = FALSE;
                return Status;
            }
            pIsSupportedVidPn->IsVidPnSupported = ModesMatch;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AppleDisplayRecommendFunctionalVidPn(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_RECOMMENDFUNCTIONALVIDPN *const pRecommendFunctionalVidPn)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pRecommendFunctionalVidPn);
    /* Let dxgkrnl construct the VidPN from our monitor modes. */
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}

static NTSTATUS AppleDisplayAddSingleSourceMode(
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
    }
    return Status;
}

static NTSTATUS AppleDisplayAddSingleTargetMode(
    const PAPPLE_DISPLAY_DEVICE Device,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ModeSetInterface,
    D3DKMDT_HVIDPNTARGETMODESET hModeSet)
{
    D3DKMDT_VIDPN_TARGET_MODE *Mode;
    NTSTATUS Status;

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
    return Status;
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

static NTSTATUS AppleDisplayEnumVidPnCofuncModality(
    _In_ const HANDLE hAdapter,
    _In_ const DXGKARG_ENUMVIDPNCOFUNCMODALITY *const pEnumCofuncModality)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext((PVOID)hAdapter);
    const DXGK_VIDPN_INTERFACE *VidPnInterface;
    D3DKMDT_HVIDPNTOPOLOGY hTopology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface;
    const D3DKMDT_VIDPN_PRESENT_PATH *Path;
    NTSTATUS Status;

    if (Device == NULL || pEnumCofuncModality == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = Device->DxgkInterface.DxgkCbQueryVidPnInterface(
        pEnumCofuncModality->hConstrainingVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = VidPnInterface->pfnGetTopology(pEnumCofuncModality->hConstrainingVidPn,
                                            &hTopology, &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    for (Status = TopologyInterface->pfnAcquireFirstPathInfo(hTopology, &Path);
         Status == STATUS_SUCCESS;) {
        const D3DKMDT_VIDPN_PRESENT_PATH *NextPath = NULL;

        Status = AppleDisplayValidatePath(Path, TRUE);
        if (!NT_SUCCESS(Status)) {
            goto ReleasePath;
        }

        /* Source: pin our single mode if this path's source is not the
         * enumeration pivot and has no pinned mode yet. */
        {
            D3DKMDT_HVIDPNSOURCEMODESET hSourceModeSet;
            const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface;
            const D3DKMDT_VIDPN_SOURCE_MODE *PinnedMode = NULL;

            Status = VidPnInterface->pfnAcquireSourceModeSet(
                pEnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
                &hSourceModeSet, &SourceModeSetInterface);
            if (!NT_SUCCESS(Status)) {
                goto ReleasePath;
            }
            Status = SourceModeSetInterface->pfnAcquirePinnedModeInfo(hSourceModeSet,
                                                                      &PinnedMode);
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNSOURCE &&
                  pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                      Path->VidPnSourceId)) {
                D3DKMDT_HVIDPNSOURCEMODESET hNewModeSet;
                const DXGK_VIDPNSOURCEMODESET_INTERFACE *NewModeSetInterface;
                NTSTATUS ReleaseStatus;
                BOOLEAN NewModeSetOwned = TRUE;

                Status = VidPnInterface->pfnReleaseSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hSourceModeSet);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                Status = VidPnInterface->pfnCreateNewSourceModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
                    &hNewModeSet, &NewModeSetInterface);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                Status = AppleDisplayAddSingleSourceMode(Device, NewModeSetInterface,
                                                         hNewModeSet);
                if (NT_SUCCESS(Status)) {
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
                    NTSTATUS ReleaseStatus =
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
        }

        /* Target: same, for the target mode set. */
        {
            D3DKMDT_HVIDPNTARGETMODESET hTargetModeSet;
            const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface;
            const D3DKMDT_VIDPN_TARGET_MODE *PinnedMode = NULL;

            Status = VidPnInterface->pfnAcquireTargetModeSet(
                pEnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                &hTargetModeSet, &TargetModeSetInterface);
            if (!NT_SUCCESS(Status)) {
                goto ReleasePath;
            }
            Status = TargetModeSetInterface->pfnAcquirePinnedModeInfo(hTargetModeSet,
                                                                      &PinnedMode);
            if (NT_SUCCESS(Status) && PinnedMode == NULL &&
                !(pEnumCofuncModality->EnumPivotType ==
                      D3DKMDT_EPT_VIDPNTARGET &&
                  pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                      Path->VidPnTargetId)) {
                D3DKMDT_HVIDPNTARGETMODESET hNewModeSet;
                const DXGK_VIDPNTARGETMODESET_INTERFACE *NewModeSetInterface;
                NTSTATUS ReleaseStatus;
                BOOLEAN NewModeSetOwned = TRUE;

                Status = VidPnInterface->pfnReleaseTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, hTargetModeSet);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                Status = VidPnInterface->pfnCreateNewTargetModeSet(
                    pEnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                    &hNewModeSet, &NewModeSetInterface);
                if (!NT_SUCCESS(Status)) {
                    goto ReleasePath;
                }
                Status = AppleDisplayAddSingleTargetMode(Device, NewModeSetInterface,
                                                         hNewModeSet);
                if (NT_SUCCESS(Status)) {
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
                    NTSTATUS ReleaseStatus =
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
        }

        /* Scaling stays identity; software rotation supports every quarter
         * turn. The pivot's support set is the
         * one set DMM guarantees not to invalidate, so never rewrite it. */
        if ((Path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED &&
             !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_SCALING &&
               pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                   Path->VidPnSourceId &&
               pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                   Path->VidPnTargetId)) ||
            (Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED &&
             !(pEnumCofuncModality->EnumPivotType == D3DKMDT_EPT_ROTATION &&
               pEnumCofuncModality->EnumPivot.VidPnSourceId ==
                   Path->VidPnSourceId &&
               pEnumCofuncModality->EnumPivot.VidPnTargetId ==
                   Path->VidPnTargetId))) {
            D3DKMDT_VIDPN_PRESENT_PATH ModifiedPath = *Path;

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
                ModifiedPath.ContentTransformation.RotationSupport.Identity = 1;
                ModifiedPath.ContentTransformation.RotationSupport.Rotate90 = 1;
                ModifiedPath.ContentTransformation.RotationSupport.Rotate180 = 1;
                ModifiedPath.ContentTransformation.RotationSupport.Rotate270 = 1;
                ModifiedPath.ContentTransformation.RotationSupport.Offset0 = 1;
            }
            Status = TopologyInterface->pfnUpdatePathSupportInfo(hTopology,
                                                                 &ModifiedPath);
            if (!NT_SUCCESS(Status)) {
                goto ReleasePath;
            }
        }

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

static NTSTATUS AppleDisplayCommitVidPn(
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
        if (!Device->Started || Device->FrameBuffer.base == NULL) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            Device->CommittedSourceId = APPLE_DISPLAY_VIDPN_SOURCE_ID;
            InterlockedExchange(&Device->CurrentRotation, (LONG)Rotation);
            Device->Committed = TRUE;
            /* The first frame (and every new orientation below) must rebuild
             * the complete physical image; move/dirty deltas describe the
             * old orientation and are not sufficient by themselves. */
            Device->FullscreenPresentPending = TRUE;
        }
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
    }
    return Status;
}

static NTSTATUS AppleDisplayUpdateActiveVidPnPresentPath(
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

static NTSTATUS AppleDisplayRecommendMonitorModes(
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
    Status = Interface->pfnCreateNewModeInfo(
        pRecommendMonitorModes->hMonitorSourceModeSet, &Mode);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    AppleDisplayFillSignalInfo(Device, &Mode->VideoSignalInfo);
    Mode->Origin = D3DKMDT_MCO_DRIVER;
    Mode->Preference = D3DKMDT_MP_PREFERRED;
    Mode->ColorBasis = D3DKMDT_CB_SRGB;
    Mode->ColorCoeffDynamicRanges.FirstChannel = 8;
    Mode->ColorCoeffDynamicRanges.SecondChannel = 8;
    Mode->ColorCoeffDynamicRanges.ThirdChannel = 8;
    Mode->ColorCoeffDynamicRanges.FourthChannel = 8;

    Status = Interface->pfnAddMode(pRecommendMonitorModes->hMonitorSourceModeSet,
                                   Mode);
    if (!NT_SUCCESS(Status)) {
        (VOID)Interface->pfnReleaseModeInfo(
            pRecommendMonitorModes->hMonitorSourceModeSet, Mode);
        if (Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            Status = STATUS_SUCCESS; /* the EDID already described it */
        }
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
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || Device->FrameBuffer.base == NULL) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_DEVICE_NOT_READY;
    }
    {
        NTSTATUS Status = AppleDisplaySetSourceVisibilityLocked(
            Device, pSetVidPnSourceVisibility->Visible);

        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return Status;
    }
}

static NTSTATUS AppleDisplayQueryVidPnHWCapability(
    _In_ const HANDLE hAdapter, _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY *pVidPnHWCaps)
{
    if (AppleDisplayFromContext((PVOID)hAdapter) == NULL ||
        pVidPnHWCaps == NULL ||
        pVidPnHWCaps->SourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID ||
        pVidPnHWCaps->TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(&pVidPnHWCaps->VidPnHWCaps,
                  sizeof(pVidPnHWCaps->VidPnHWCaps));
    pVidPnHWCaps->VidPnHWCaps.DriverRotation = 1;
    return STATUS_SUCCESS;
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

    if (Device == NULL || pPresentDisplayOnly == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    ExAcquireFastMutex(&Device->DcpRuntimeLock);
    if (!Device->Started || !Device->Committed || !Device->SourceVisible ||
        Device->FrameBuffer.base == NULL ||
        pPresentDisplayOnly->VidPnSourceId != Device->CommittedSourceId) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
        return STATUS_SUCCESS; /* nothing displayable; do not fail presents */
    }
    if (pPresentDisplayOnly->BytesPerPixel != 4) {
        ExReleaseFastMutex(&Device->DcpRuntimeLock);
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
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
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
static BOOLEAN AppleDisplayInterruptRoutine(_In_ const PVOID MiniportDeviceContext,
                                            _In_ ULONG MessageNumber)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    PAPPLE_DISPLAY_RTKIT_PLATFORM Rtkit;
    uint32_t Drained = 0;
    BOOLEAN MorePending;
    enum asi_disp_isr_action Action;

    UNREFERENCED_PARAMETER(MessageNumber);
    if (Device == NULL || !Device->DcpPlatform.InterruptsReady) {
        return FALSE;
    }
    Rtkit = &Device->DcpPlatform.Rtkit;
    if (Rtkit->MailboxRegisters == NULL) {
        return FALSE;
    }
    Device->IsrEntries++;

    while (Drained < ASI_DISP_ISR_DRAIN_BUDGET) {
        uint64_t Payload;
        uint32_t Endpoint;

        if (!AppleDisplayRtkitPlatformIsrPeek(Rtkit)) {
            break;
        }
        AppleDisplayRtkitPlatformIsrReceive(Rtkit, &Payload, &Endpoint);
        /* The slot must be visible before the index that publishes it. */
        (VOID)asi_disp_isr_ring_push(&Device->IsrRing, Payload, Endpoint);
        KeMemoryBarrier();
        Drained++;
    }
    MorePending = AppleDisplayRtkitPlatformIsrPeek(Rtkit);
    Action = asi_disp_isr_classify(Drained, MorePending != FALSE);
    if (Action == ASI_DISP_ISR_NOT_OURS) {
        Device->IsrEntriesNotOurs++;
        return FALSE;
    }
    Device->DxgkInterface.DxgkCbQueueDpc(Device->DxgkInterface.DeviceHandle);
    return TRUE;
}

/*
 * Drains what the ISR captured. Runs at DISPATCH_LEVEL, so it may not touch
 * the polling dcpep runtime -- that path takes a fast mutex and issues bounded
 * waits at PASSIVE_LEVEL. Decoding a captured message into a swap completion
 * therefore belongs here only once the runtime has a DISPATCH-safe entry
 * point; until then the DPC accounts for the traffic and leaves it, which is
 * honest and cannot deadlock. See docs/j414s-display-driver.md SS7 for what
 * still has to be proven before this path carries D589.
 */
static VOID AppleDisplayDpcRoutine(_In_ const PVOID MiniportDeviceContext)
{
    PAPPLE_DISPLAY_DEVICE Device =
        AppleDisplayFromContext((PVOID)MiniportDeviceContext);
    struct asi_disp_isr_message Message;

    if (Device == NULL) {
        return;
    }
    while (asi_disp_isr_ring_pop(&Device->IsrRing, &Message)) {
        Device->IsrMessagesObserved++;
        Device->IsrLastEndpoint = Message.endpoint;
    }
    Device->DxgkInterface.DxgkCbNotifyDpc(Device->DxgkInterface.DeviceHandle);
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
    BOOLEAN Crashed;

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
    if (!Device->Started) {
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
        if (NT_SUCCESS(Status) && DevicePowerState == PowerDeviceD0 &&
            !WasPowered) {
            /* A real off->on transition republishes the boot/inherited
             * surface. A redundant D0 does not, so it must preserve the
             * current external-active ownership. */
            asi_disp_scanout_state_restore_inherited(
                &Device->ScanoutState);
        }
        goto Exit;
    }
    if (DevicePowerState == PowerDeviceD0) {
        Crashed = AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit);
        if (Device->DcpPlatform.Rtkit.IbootReady && !Crashed) {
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
        }
        Status = AppleDisplayRtkitPlatformBoot(&Device->DcpPlatform.Rtkit);
        if (!NT_SUCCESS(Status)) {
            DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                       "AppleDisplay: DCP resume failed stage=%lu status=%x\n",
                       Device->DcpPlatform.Rtkit.BootStage, Status);
        } else {
            /* Boot always republishes the boot/inherited surface. */
            asi_disp_scanout_state_restore_inherited(
                &Device->ScanoutState);
        }
        goto Exit;
    }

    if (!Device->DcpPlatform.Rtkit.Booted &&
        !Device->DcpPlatform.Rtkit.Transport.rtkit.booted) {
        goto Exit;
    }

    PowerStatus = STATUS_SUCCESS;
    if (Device->DcpPlatform.Rtkit.IbootReady) {
        PowerStatus = AppleDisplayRtkitPlatformSetPanelPower(
            &Device->DcpPlatform.Rtkit, FALSE);
    }
    QuiesceStatus =
        AppleDisplayRtkitPlatformQuiesce(&Device->DcpPlatform.Rtkit);
    if (!NT_SUCCESS(QuiesceStatus)) {
        Status = QuiesceStatus;
        goto Exit;
    }
    if (NT_SUCCESS(PowerStatus)) {
        /* Only a successful panel power-off followed by transport quiesce is
         * a conservative retirement barrier without flip-complete IRQs. */
        asi_disp_scanout_state_retire_all(&Device->ScanoutState);
    }
    Status = PowerStatus;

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
    ExReleaseFastMutex(&Device->DcpRuntimeLock);
    return Status;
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
     * v2 consumer must restore inherited scanout before a deliberate reset. */
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
}

static VOID AppleDisplayUnload(VOID)
{
}

static VOID AppleDisplayInterfaceReference(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);

    if (Device != NULL) {
        (VOID)InterlockedIncrement(&Device->InterfaceReferenceCount);
    }
}

static VOID AppleDisplayInterfaceDereference(_In_ PVOID Context)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(Context);
    LONG Count;

    if (Device == NULL) {
        return;
    }
    Count = InterlockedDecrement(&Device->InterfaceReferenceCount);
    if (Count < 0) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "AppleDisplay: GPU interface reference underflow\n");
        (VOID)InterlockedExchange(&Device->InterfaceReferenceCount, 0);
    }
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
    if (!Device->Started || Device->FrameBuffer.base == NULL) {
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
    if (!Device->Started || Device->FrameBuffer.base == NULL) {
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

static NTSTATUS AppleDisplayMapScanout(
    _In_ PVOID Context,
    _In_reads_(PageCount) const uint64_t *PhysicalPageAddresses,
    _In_ uint32_t PageCount, _In_ uint32_t Width, _In_ uint32_t Height,
    _In_ uint32_t Stride, _In_ uint32_t Format,
    _Out_ APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle,
    _Out_ uint64_t *OutDva)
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
    if (!Device->Started || !Device->DcpTakeoverActive ||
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
        Scanout->Width = Width;
        Scanout->Height = Height;
        Scanout->Stride = Stride;
        Scanout->Format = Format;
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
    if (!Device->Started || !Device->DcpTakeoverActive ||
        !Device->DcpPlatform.Rtkit.IbootReady) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentExit;
    }
    if (AppleDisplayRtkitPlatformHasCrashed(
            &Device->DcpPlatform.Rtkit)) {
        Status = STATUS_DEVICE_HARDWARE_ERROR;
        goto PresentExit;
    }
    if (Handle != NULL &&
        (!Device->Committed || !Device->SourceVisible)) {
        Status = STATUS_DEVICE_NOT_READY;
        goto PresentExit;
    }
    if (Handle == NULL) {
        if (!Device->DcpPlatform.InheritedFramebufferReady) {
            Status = STATUS_DEVICE_NOT_READY;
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
    Status = AppleDisplayRtkitPlatformPublishSurface(
        &Device->DcpPlatform.Rtkit, Dva, Stride, Width, Height);
    if (NT_SUCCESS(Status)) {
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
    return Status;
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
    if (asi_disp_scanout_state_can_unmap(
            &Device->ScanoutState, Scanout,
            Scanout->LastPresentedEpoch) !=
        ASI_DISP_SCANOUT_STATE_OK) {
        Status = STATUS_DEVICE_BUSY;
        goto UnmapExit;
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

static NTSTATUS AppleDisplayQueryInterface(_In_ const PVOID MiniportDeviceContext,
                                           _In_ PQUERY_INTERFACE QueryInterface)
{
    PAPPLE_DISPLAY_DEVICE Device = AppleDisplayFromContext(MiniportDeviceContext);
    PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1 InterfaceV1;
    PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2 InterfaceV2;

    if (Device == NULL || QueryInterface == NULL ||
        QueryInterface->InterfaceType == NULL ||
        QueryInterface->Interface == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_GPU_INTERFACE_V2,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Version < APPLE_DISPLAY_GPU_INTERFACE_VERSION_2) {
            return STATUS_NOT_SUPPORTED;
        }
        if (QueryInterface->Size < sizeof(*InterfaceV2)) {
            return STATUS_BUFFER_TOO_SMALL;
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
        AppleDisplayInterfaceReference(Device);
        return STATUS_SUCCESS;
    }
    if (RtlCompareMemory(QueryInterface->InterfaceType,
                         &GUID_APPLE_DISPLAY_GPU_INTERFACE,
                         sizeof(GUID)) == sizeof(GUID)) {
        if (QueryInterface->Version < APPLE_DISPLAY_GPU_INTERFACE_VERSION_1) {
            return STATUS_NOT_SUPPORTED;
        }
        if (QueryInterface->Size < sizeof(*InterfaceV1)) {
            return STATUS_BUFFER_TOO_SMALL;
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
        AppleDisplayInterfaceReference(Device);
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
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
    UNREFERENCED_PARAMETER(hAdapter);
    if (pSetPointerPosition == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Software cursor (MaxPointerWidth/Height = 0): dxgkrnl composites the
     * pointer into presents; position updates need no action. */
    if (pSetPointerPosition->VidPnSourceId != APPLE_DISPLAY_VIDPN_SOURCE_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    return pSetPointerPosition->Flags.Visible ? STATUS_NOT_SUPPORTED
                                               : STATUS_SUCCESS;
}

static NTSTATUS AppleDisplaySetPointerShape(
    _In_ const HANDLE hAdapter, _In_ const DXGKARG_SETPOINTERSHAPE *pSetPointerShape)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(pSetPointerShape);
    return STATUS_NOT_SUPPORTED; /* no hardware cursor */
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
