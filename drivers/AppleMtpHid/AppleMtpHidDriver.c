/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * KMDF/VHF client for a prebooted Apple MTP helper connected through one
 * DockChannel FIFO. ACPI owns discovery and resource translation; this file
 * contains no J414s physical addresses and does not boot ASC/MTP firmware.
 */

#include "AppleMtpHidDriver.h"

#include <gpio.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>

#ifndef APPLE_MTP_HID_ENABLE_DIAGNOSTICS
#define APPLE_MTP_HID_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_MTP_HID_ENABLE_DIAGNOSTICS
#define MTP_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                              \
               "AppleMtpHid: " _format, __VA_ARGS__))
#else
#define MTP_LOG(_level, _format, ...) do { } while (0)
#endif

typedef enum _APPLE_MTP_VHF_OPERATION_KIND {
    AppleMtpVhfGetFeature = 1,
    AppleMtpVhfSetFeature,
    AppleMtpVhfWriteReport
} APPLE_MTP_VHF_OPERATION_KIND;

static ULONG
AppleMtpReadParameterUlong(
    WDFKEY Key,
    PCWSTR Name,
    ULONG DefaultValue
    )
{
    UNICODE_STRING valueName;
    ULONG value;

    RtlInitUnicodeString(&valueName, Name);
    if (!NT_SUCCESS(WdfRegistryQueryULong(Key, &valueName, &value)))
        return DefaultValue;
    return value;
}

static void
AppleMtpLoadSettings(
    WDFDRIVER Driver,
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    WDFKEY key = NULL;
    ULONG maxTimeMs;
    ULONG maxDistance;
    ULONG operationTimeoutMs;

    Context->TapToClickFallback = TRUE;
    Context->ButtonDisabled = FALSE;
    Context->TapMaxTime100us =
        (USHORT)(APPLE_MTP_HID_TAP_MAX_TIME_MS_DEFAULT * 10U);
    Context->TapMaxDistanceRaw =
        (USHORT)APPLE_MTP_HID_TAP_MAX_DISTANCE_DEFAULT;
    Context->OperationTimeoutMs =
        APPLE_MTP_HID_OPERATION_TIMEOUT_MS_DEFAULT;
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;

    Context->TapToClickFallback = AppleMtpReadParameterUlong(
        key, L"TapToClickFallback", 1U) != 0U;
    Context->ButtonDisabled = AppleMtpReadParameterUlong(
        key, L"ButtonDisabled", 0U) != 0U;
    maxTimeMs = AppleMtpReadParameterUlong(
        key, L"TapMaxTimeMs", APPLE_MTP_HID_TAP_MAX_TIME_MS_DEFAULT);
    maxDistance = AppleMtpReadParameterUlong(
        key, L"TapMaxDistanceRaw", APPLE_MTP_HID_TAP_MAX_DISTANCE_DEFAULT);
    operationTimeoutMs = AppleMtpReadParameterUlong(
        key, L"OperationTimeoutMs",
        APPLE_MTP_HID_OPERATION_TIMEOUT_MS_DEFAULT);
    if (maxTimeMs >= 50U && maxTimeMs <= 1000U)
        Context->TapMaxTime100us = (USHORT)(maxTimeMs * 10U);
    if (maxDistance >= 1U && maxDistance <= 4096U)
        Context->TapMaxDistanceRaw = (USHORT)maxDistance;
    if (operationTimeoutMs >= APPLE_MTP_HID_OPERATION_TIMEOUT_MS_MIN &&
        operationTimeoutMs <= APPLE_MTP_HID_OPERATION_TIMEOUT_MS_MAX)
        Context->OperationTimeoutMs = operationTimeoutMs;
    WdfRegistryClose(key);
}

static ULONGLONG
AppleMtpOperationDeadline(
    const APPLE_MTP_DEVICE_CONTEXT *Context
    )
{
    return KeQueryInterruptTime() +
        (ULONGLONG)Context->OperationTimeoutMs * 10000ULL;
}

static BOOLEAN
AppleMtpDeadlineExpired(
    ULONGLONG Now,
    ULONGLONG Deadline
    )
{
    return Deadline != 0U && (LONGLONG)(Now - Deadline) >= 0;
}

/*
 * Telemetry writers.  Contract and layout live in AppleMtpTelemetry.h.
 * Every writer is DISPATCH_LEVEL-safe (callable under TransportLock and
 * from the DPC path) and tolerates TelemetryPage == NULL.  The page mapping
 * is NonCacheable, so the slot-claim counter is interlocked in the cached
 * device context and the page itself only ever sees plain volatile stores.
 */
static void
AppleMtpTelemetryRecord(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    UCHAR Interface,
    UCHAR Kind,
    UCHAR SiteId,
    UCHAR StateAfter,
    ULONG Status,
    ULONG Aux
    )
{
    volatile APPLE_MTP_TELEMETRY_PAGE *page = Context->TelemetryPage;
    volatile APPLE_MTP_TELEMETRY_EVENT *entry;
    ULONG seq;

    if (page == NULL)
        return;
    seq = (ULONG)InterlockedIncrement(&Context->TelemetrySeq);
    entry = &page->Ring[(seq - 1U) % APPLE_MTP_TELEMETRY_RING_ENTRIES];
    entry->Seq = 0U;
    KeMemoryBarrier();
    entry->Interface = Interface;
    entry->Kind = Kind;
    entry->SiteId = SiteId;
    entry->StateAfter = StateAfter;
    entry->Status = Status;
    entry->Aux = Aux;
    KeMemoryBarrier();
    entry->Seq = seq;
    page->WriteSeq = seq;
    if (Kind == AppleMtpTelemetryKindFail ||
        Kind == AppleMtpTelemetryKindInitFail)
        page->LastNtStatus = Status;
}

/*
 * Capture one input frame verbatim.
 *
 * Called after extraction succeeds but before translation, so the bytes are
 * what the device actually sent rather than what this driver made of them.
 * That distinction is the whole point: every summary counter reads identically
 * whether the device sends empty frames or sends good frames we mis-parse.
 *
 * Same claim-then-publish discipline as the event ring -- the page is device
 * mapped, so the sequence counter lives in the cached context.
 */
static void
AppleMtpTelemetryCaptureFrame(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    UCHAR Interface,
    const UCHAR *Wire,
    size_t WireLength
    )
{
    volatile APPLE_MTP_TELEMETRY_PAGE *page = Context->TelemetryPage;
    volatile APPLE_MTP_TELEMETRY_RAW_FRAME *slot;
    ULONG seq;
    ULONG copy;
    ULONG index;

    if (page == NULL || Wire == NULL || WireLength == 0U)
        return;
    seq = (ULONG)InterlockedIncrement(&Context->RawFrameSeq);
    page->RawFrameCount = seq;
    slot = &page->RawFrame[(seq - 1U) % APPLE_MTP_TELEMETRY_RAW_FRAMES];
    copy = (ULONG)WireLength;
    if (copy > APPLE_MTP_TELEMETRY_RAW_FRAME_MAX) {
        copy = APPLE_MTP_TELEMETRY_RAW_FRAME_MAX;
        page->RawFrameDropped++;
    }
    slot->Seq = 0U;
    KeMemoryBarrier();
    slot->Length = (USHORT)WireLength;
    slot->Interface = Interface;
    slot->Captured = (UCHAR)copy;
    for (index = 0; index < copy; index++)
        slot->Data[index] = Wire[index];
    KeMemoryBarrier();
    slot->Seq = seq;
}

static void
AppleMtpTelemetrySync(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    volatile APPLE_MTP_TELEMETRY_PAGE *page = Context->TelemetryPage;
    ULONG index;

    if (page == NULL)
        return;
    page->InterruptCount = Context->InterruptCount;
    page->PacketCount = Context->PacketCount;
    page->FramingErrors = Context->FramingErrors;
    page->ReportsSubmitted = Context->ReportsSubmitted;
    page->ReportsDropped = Context->ReportsDropped;
    page->Active = (ULONG)Context->Active;
    page->StmReady = (ULONG)Context->StmReady;
    page->D0EntryCount = Context->D0EntryCount;
    page->D0ExitCount = Context->D0ExitCount;
    page->TimeoutSweepHits = Context->TimeoutSweepHits;
    page->WorkItemPasses = Context->WorkItemPasses;
    page->VhfReadyCallbacks = Context->VhfReadyCallbacks;
    page->VhfUpstreamCalls = Context->VhfUpstreamCalls;
    page->MouseReportsWithMotion = Context->MouseReportsWithMotion;
    page->LastMouseDx = Context->LastMouseDx;
    page->LastMouseDy = Context->LastMouseDy;
    page->LastContactCount = Context->LastContactCount;
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        const APPLE_MTP_ENDPOINT *endpoint = &Context->Endpoints[index];
        volatile APPLE_MTP_TELEMETRY_ENDPOINT *snap = &page->Endpoint[index];
        UCHAR flags = 0U;

        if (endpoint->Present)
            flags |= APPLE_MTP_TELEMETRY_FLAG_PRESENT;
        if (endpoint->DescriptorComplete)
            flags |= APPLE_MTP_TELEMETRY_FLAG_DESCRIPTOR_COMPLETE;
        if (endpoint->Ready)
            flags |= APPLE_MTP_TELEMETRY_FLAG_READY;
        if (endpoint->FirmwarePrepared)
            flags |= APPLE_MTP_TELEMETRY_FLAG_FIRMWARE_PREPARED;
        if (endpoint->CreatePending)
            flags |= APPLE_MTP_TELEMETRY_FLAG_CREATE_PENDING;
        if (endpoint->VhfCreateStarted != 0)
            flags |= APPLE_MTP_TELEMETRY_FLAG_VHF_CREATE_STARTED;
        if (endpoint->Vhf != NULL)
            flags |= APPLE_MTP_TELEMETRY_FLAG_VHF_LIVE;
        snap->State = (UCHAR)endpoint->Bootstrap.State;
        snap->Attempts = endpoint->Bootstrap.Attempts;
        snap->Kind = (UCHAR)endpoint->Kind;
        snap->Interface = endpoint->Interface;
        snap->Flags = flags;
        snap->DescriptorLength = endpoint->DescriptorLength;
        snap->ReportsSubmitted = endpoint->ReportsSubmitted;
        snap->ReportsDropped = endpoint->ReportsDropped;
        if (endpoint->Kind == AppleMtpHidMultiTouch)
            page->PrecisionInputMode = endpoint->Precision.InputMode;
    }
    KeMemoryBarrier();
}

static void
AppleMtpTelemetryInit(
    PAPPLE_MTP_DEVICE_CONTEXT Context
    )
{
    volatile APPLE_MTP_TELEMETRY_PAGE *page = Context->TelemetryPage;

    if (page == NULL)
        return;
    RtlZeroMemory((void *)page, APPLE_MTP_TELEMETRY_PAGE_SIZE);
    page->Version = (USHORT)APPLE_MTP_TELEMETRY_VERSION;
    page->PageSize = (USHORT)APPLE_MTP_TELEMETRY_PAGE_SIZE;
    page->RingOffset = APPLE_MTP_TELEMETRY_RING_OFFSET;
    page->RingEntries = APPLE_MTP_TELEMETRY_RING_ENTRIES;
    page->PrepareHardwareStatus = (ULONG)STATUS_SUCCESS;
    KeMemoryBarrier();
    page->Magic = APPLE_MTP_TELEMETRY_MAGIC;
    InterlockedExchange(&Context->TelemetrySeq, 0);
}

static WCHAR
AppleMtpVhfInstanceIdHexDigit(
    UCHAR Value
    )
{
    Value &= 0x0fU;
    return Value < 10U ?
        (WCHAR)(L'0' + Value) : (WCHAR)(L'A' + Value - 10U);
}

static void
AppleMtpInitializeVhfInstanceId(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    /*
     * VHF defaults every child of one source device to the same PnP
     * instance identity.  Include both firmware interface and endpoint kind
     * so concurrent keyboard, multitouch, and actuator children cannot
     * collide during PnP insertion.  The buffer lives as long as Endpoint;
     * VhfCreate is allowed to retain the pointer after returning.
     */
    Endpoint->VhfInstanceId[0] = L'M';
    Endpoint->VhfInstanceId[1] = L'T';
    Endpoint->VhfInstanceId[2] = L'P';
    Endpoint->VhfInstanceId[3] = L'-';
    Endpoint->VhfInstanceId[4] =
        AppleMtpVhfInstanceIdHexDigit((UCHAR)(Endpoint->Interface >> 4));
    Endpoint->VhfInstanceId[5] =
        AppleMtpVhfInstanceIdHexDigit(Endpoint->Interface);
    Endpoint->VhfInstanceId[6] = L'-';
    Endpoint->VhfInstanceId[7] =
        AppleMtpVhfInstanceIdHexDigit((UCHAR)Endpoint->Kind);
    Endpoint->VhfInstanceId[8] = L'\0';
}

static ULONG
AppleMtpReadRegister(
    const APPLE_MTP_MMIO *Mmio,
    ULONG Offset
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Mmio->Base + Offset));
}

static void
AppleMtpWriteRegister(
    const APPLE_MTP_MMIO *Mmio,
    ULONG Offset,
    ULONG Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Mmio->Base + Offset), Value);
}

static NTSTATUS
AppleMtpMapResource(
    APPLE_MTP_MMIO *Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR RawDescriptor
    )
{
    Mmio->Length = Descriptor->u.Memory.Length;
    Mmio->DeviceAddress = RawDescriptor != NULL ?
        RawDescriptor->u.Memory.Start : Descriptor->u.Memory.Start;
    Mmio->Base = (PUCHAR)MmMapIoSpaceEx(
        Descriptor->u.Memory.Start, Mmio->Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    return Mmio->Base != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static void
AppleMtpUnmapResource(
    APPLE_MTP_MMIO *Mmio
    )
{
    if (Mmio->Base != NULL)
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
    Mmio->Base = NULL;
    Mmio->Length = 0;
    Mmio->DeviceAddress.QuadPart = 0;
}

static NTSTATUS
AppleMtpStatusToNtStatus(
    APPLE_MTP_STATUS Status
    )
{
    switch (Status) {
    case AppleMtpSuccess:
        return STATUS_SUCCESS;
    case AppleMtpBufferTooSmall:
        return STATUS_BUFFER_TOO_SMALL;
    case AppleMtpUnsupportedMessage:
        return STATUS_NOT_SUPPORTED;
    case AppleMtpInvalidInterface:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    default:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
}

static PAPPLE_MTP_ENDPOINT
AppleMtpFindEndpointByInterface(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    UCHAR Interface
    )
{
    ULONG index;

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (Context->Endpoints[index].Present &&
            Context->Endpoints[index].Interface == Interface)
            return &Context->Endpoints[index];
    }
    return NULL;
}

static PAPPLE_MTP_GPIO_INTERFACE
AppleMtpFindOrCreateGpioInterface(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_INIT_EVENT_VIEW *Init
    )
{
    PAPPLE_MTP_GPIO_INTERFACE gpioInterface;

    if (Init == NULL || Init->Interface == APPLE_MTP_INTERFACE_COMM ||
        Init->Interface >= APPLE_MTP_MAX_INTERFACES ||
        Init->InterfaceKind == AppleMtpInterfaceUnknown)
        return NULL;
    gpioInterface = &Context->GpioInterfaces[Init->Interface];
    if (gpioInterface->Present) {
        return gpioInterface->InterfaceKind == Init->InterfaceKind ?
            gpioInterface : NULL;
    }
    gpioInterface->Present = TRUE;
    gpioInterface->Interface = Init->Interface;
    gpioInterface->InterfaceKind = Init->InterfaceKind;
    return gpioInterface;
}

static PAPPLE_MTP_ENDPOINT
AppleMtpFindOrCreateEndpoint(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_INIT_EVENT_VIEW *Init
    )
{
    APPLE_MTP_HID_ENDPOINT_KIND kind;
    ULONG index;

    if (Init->InterfaceKind == AppleMtpInterfaceKeyboard)
        kind = AppleMtpHidKeyboard;
    else if (Init->InterfaceKind == AppleMtpInterfaceMultiTouch)
        kind = AppleMtpHidMultiTouch;
    else if (Init->InterfaceKind == AppleMtpInterfaceStm)
        kind = AppleMtpHidControl;
    else if (Init->InterfaceKind == AppleMtpInterfaceActuator)
        kind = AppleMtpHidActuator;
    else
        return NULL;

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &Context->Endpoints[index];

        if (endpoint->Present && endpoint->Interface == Init->Interface)
            return endpoint->Kind == kind ? endpoint : NULL;
    }
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &Context->Endpoints[index];

        if (endpoint->Present)
            continue;
        endpoint->Present = TRUE;
        endpoint->Kind = kind;
        endpoint->Interface = Init->Interface;
        AppleMtpInitializeVhfInstanceId(endpoint);
        if (kind == AppleMtpHidMultiTouch)
            AppleTrackpadPrecisionReset(&endpoint->Precision);
        if (kind == AppleMtpHidMultiTouch)
            AppleTrackpadPrecisionConfigureTap(
                &endpoint->Precision, Context->TapToClickFallback,
                Context->TapMaxTime100us, Context->TapMaxDistanceRaw,
                Context->ButtonDisabled);
        if (AppleMtpBootstrapInitialize(
                &endpoint->Bootstrap, Init->InterfaceKind,
                Init->Interface) != AppleMtpBootstrapSuccess) {
            RtlZeroMemory(endpoint, sizeof(*endpoint));
            endpoint->Device = Context;
            return NULL;
        }
        return endpoint;
    }
    return NULL;
}

/* TransportLock must be held. This routine never waits for FIFO space. */
static NTSTATUS
AppleMtpTransmitLocked(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const UCHAR *Packet,
    size_t PacketLength
    )
{
    size_t offset = 0;
    ULONG available;

    if (PacketLength == 0U || PacketLength > APPLE_MTP_HID_FIFO_SIZE)
        return STATUS_INVALID_BUFFER_SIZE;
    available = AppleMtpReadRegister(
        &Context->Data, APPLE_DOCKCHANNEL_DATA_TX_FREE);
    if ((size_t)available < PacketLength)
        return STATUS_DEVICE_BUSY;

    while (PacketLength - offset >= sizeof(ULONG)) {
        ULONG value = (ULONG)Packet[offset] |
                      ((ULONG)Packet[offset + 1U] << 8) |
                      ((ULONG)Packet[offset + 2U] << 16) |
                      ((ULONG)Packet[offset + 3U] << 24);
        AppleMtpWriteRegister(
            &Context->Data, APPLE_DOCKCHANNEL_DATA_TX32, value);
        offset += sizeof(ULONG);
    }
    while (offset < PacketLength) {
        AppleMtpWriteRegister(
            &Context->Data, APPLE_DOCKCHANNEL_DATA_TX8, Packet[offset]);
        offset++;
    }
    return STATUS_SUCCESS;
}

static UCHAR
AppleMtpBootstrapReportId(
    APPLE_MTP_BOOTSTRAP_COMMAND Command
    )
{
    switch (Command) {
    case AppleMtpBootstrapCommandEnable:
        return APPLE_MTP_COMMAND_ENABLE_INTERFACE;
    case AppleMtpBootstrapCommandFirmware:
        return APPLE_MTP_COMMAND_SEND_FIRMWARE;
    case AppleMtpBootstrapCommandResetAssertWill:
    case AppleMtpBootstrapCommandResetAssertHas:
    case AppleMtpBootstrapCommandResetReleaseWill:
    case AppleMtpBootstrapCommandResetReleaseHas:
        return APPLE_MTP_COMMAND_RESET_INTERFACE;
    default:
        return 0U;
    }
}

static NTSTATUS
AppleMtpSendBootstrapCommand(
    PAPPLE_MTP_ENDPOINT Endpoint,
    APPLE_MTP_BOOTSTRAP_COMMAND Command
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = Endpoint->Device;
    KIRQL oldIrql;
    APPLE_MTP_STATUS mtpStatus;
    APPLE_MTP_BOOTSTRAP_STATUS bootstrapStatus;
    NTSTATUS status;
    size_t length = 0;
    UCHAR sequence;
    ULONG index;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0) {
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Endpoint->BootstrapPendingCommand !=
        AppleMtpBootstrapCommandNone) {
        KeReleaseSpinLock(&context->TransportLock, oldIrql);
        return STATUS_DEVICE_BUSY;
    }
    /*
     * MTP's COMM interface permits one device-control transaction at a
     * time (the upstream dchid_comm_cmd path serializes on one mutex and
     * waits for each ACK).  Do not issue another endpoint bootstrap command
     * until the currently pending COMM ACK has been consumed.
     */
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (&context->Endpoints[index] != Endpoint &&
            context->Endpoints[index].BootstrapPendingCommand !=
                AppleMtpBootstrapCommandNone) {
            KeReleaseSpinLock(&context->TransportLock, oldIrql);
            return STATUS_DEVICE_BUSY;
        }
    }

    sequence = context->TxSequence[APPLE_MTP_INTERFACE_COMM]++;
    switch (Command) {
    case AppleMtpBootstrapCommandEnable:
        mtpStatus = AppleMtpBuildEnableInterfacePacket(
            sequence, Endpoint->Interface, context->TxPacket,
            sizeof(context->TxPacket), &length);
        break;
    case AppleMtpBootstrapCommandFirmware:
        mtpStatus = AppleMtpBuildSendFirmwarePacket(
            sequence, Endpoint->Interface,
            (uint64_t)context->FirmwareStaging.DeviceAddress.QuadPart,
            Endpoint->FirmwareLength, context->TxPacket,
            sizeof(context->TxPacket), &length);
        break;
    case AppleMtpBootstrapCommandResetAssertWill:
    case AppleMtpBootstrapCommandResetAssertHas:
    case AppleMtpBootstrapCommandResetReleaseWill:
    case AppleMtpBootstrapCommandResetReleaseHas: {
        UCHAR state =
            (Command == AppleMtpBootstrapCommandResetAssertWill ||
             Command == AppleMtpBootstrapCommandResetAssertHas) ? 0U : 2U;
        UCHAR phase =
            (Command == AppleMtpBootstrapCommandResetAssertWill ||
             Command == AppleMtpBootstrapCommandResetReleaseWill) ?
                APPLE_MTP_POWER_PHASE_WILL_CHANGE :
                APPLE_MTP_POWER_PHASE_HAS_CHANGED;

        /*
         * The device needs time to settle between announcing the move into
         * state 2 and being told it has happened; sending HasChanged too early
         * is rejected.  Stalling here is safe because bootstrap commands are
         * issued at PASSIVE_LEVEL from the endpoint work item.
         */
        if (Command == AppleMtpBootstrapCommandResetReleaseHas) {
            LARGE_INTEGER delay;

            delay.QuadPart = -(LONGLONG)APPLE_MTP_POWER_SETTLE_MS * 10000LL;
            KeReleaseSpinLock(&context->TransportLock, oldIrql);
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
            KeAcquireSpinLock(&context->TransportLock, &oldIrql);
        }

        mtpStatus = AppleMtpBuildResetInterfacePacket(
            sequence, Endpoint->Interface, state, phase, 0U,
            context->TxPacket, sizeof(context->TxPacket), &length);
        break;
    }
    default:
        mtpStatus = AppleMtpInvalidArgument;
        break;
    }
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (NT_SUCCESS(status))
        status = AppleMtpTransmitLocked(
            context, context->TxPacket, length);
    if (NT_SUCCESS(status)) {
        bootstrapStatus = AppleMtpBootstrapCommandSent(
            &Endpoint->Bootstrap, Command);
        if (bootstrapStatus != AppleMtpBootstrapSuccess) {
            status = STATUS_INVALID_DEVICE_STATE;
        } else {
            Endpoint->BootstrapPendingCommand = Command;
            Endpoint->BootstrapPendingSequence = sequence;
            Endpoint->BootstrapPendingReportId =
                AppleMtpBootstrapReportId(Command);
            Endpoint->BootstrapDeadline100ns =
                AppleMtpOperationDeadline(context);
        }
    }
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    return status;
}

static void
AppleMtpHandleInitEvent(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_INIT_EVENT_VIEW *Init
    )
{
    APPLE_MTP_INIT_BLOCK_ITERATOR iterator;
    APPLE_MTP_INIT_BLOCK_VIEW block;
    PAPPLE_MTP_ENDPOINT endpoint;
    PAPPLE_MTP_GPIO_INTERFACE gpioInterface;
    APPLE_MTP_STATUS status;
    size_t precisionDescriptorLength;
    int usesReportIds;

    gpioInterface = AppleMtpFindOrCreateGpioInterface(Context, Init);
    if (gpioInterface == NULL || gpioInterface->Invalid ||
        gpioInterface->InitComplete)
        return;
    endpoint = AppleMtpFindOrCreateEndpoint(Context, Init);
    if (endpoint != NULL &&
        (endpoint->Vhf != NULL || endpoint->DescriptorComplete))
        return;

    status = AppleMtpInitBlockIteratorInitialize(Init, &iterator);
    if (status != AppleMtpSuccess) {
        gpioInterface->Invalid = TRUE;
        if (endpoint != NULL) {
            AppleMtpBootstrapFail(&endpoint->Bootstrap);
            AppleMtpTelemetryRecord(
                Context, endpoint->Interface,
                AppleMtpTelemetryKindInitFail,
                AppleMtpTelemetrySiteInitIterator,
                (UCHAR)endpoint->Bootstrap.State,
                (ULONG)status << 16, 0U);
        }
        return;
    }
    for (;;) {
        status = AppleMtpInitBlockIteratorNext(&iterator, &block);
        if (status == AppleMtpEndOfBlocks)
            break;
        if (status != AppleMtpSuccess) {
            gpioInterface->Invalid = TRUE;
            if (endpoint != NULL) {
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
                AppleMtpTelemetryRecord(
                    Context, endpoint->Interface,
                    AppleMtpTelemetryKindInitFail,
                    AppleMtpTelemetrySiteInitIterator,
                    (UCHAR)endpoint->Bootstrap.State,
                    (ULONG)status << 16, 1U);
            }
            return;
        }
        if (block.Type == APPLE_MTP_INIT_HID_DESCRIPTOR) {
            if (endpoint == NULL)
                continue;
            if (endpoint->DescriptorLength != 0U || block.Length == 0U ||
                block.Length > sizeof(endpoint->Descriptor)) {
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
                AppleMtpTelemetryRecord(
                    Context, endpoint->Interface,
                    AppleMtpTelemetryKindInitFail,
                    AppleMtpTelemetrySiteInitDescriptor,
                    (UCHAR)endpoint->Bootstrap.State, 0U,
                    ((ULONG)endpoint->DescriptorLength << 16) |
                        (ULONG)block.Length);
                return;
            }
            RtlCopyMemory(endpoint->Descriptor, block.Data, block.Length);
            endpoint->DescriptorLength = (USHORT)block.Length;
        } else if (block.Type == APPLE_MTP_INIT_GPIO_REQUEST) {
            if (AppleMtpRecordGpioRequirement(
                    &gpioInterface->Requirement, &block) !=
                AppleMtpBootstrapSuccess) {
                gpioInterface->Invalid = TRUE;
                if (endpoint != NULL) {
                    AppleMtpBootstrapFail(&endpoint->Bootstrap);
                    AppleMtpTelemetryRecord(
                        Context, endpoint->Interface,
                        AppleMtpTelemetryKindInitFail,
                        AppleMtpTelemetrySiteInitGpioRecord,
                        (UCHAR)endpoint->Bootstrap.State, 0U, 0U);
                }
                return;
            }
        }
    }

    if (Init->MorePackets)
        return;
    gpioInterface->InitComplete = TRUE;
    if (endpoint == NULL) {
        if (gpioInterface->Requirement.Present)
            WdfWorkItemEnqueue(Context->EndpointWorkItem);
        return;
    }
    endpoint->Bootstrap.Gpio = gpioInterface->Requirement;
    if (endpoint->DescriptorLength == 0U ||
        endpoint->Bootstrap.State == AppleMtpBootstrapFailed) {
        MTP_LOG(DPFLTR_ERROR_LEVEL,
                "interface=%u rejected descriptor=%u bootstrap=%u\n",
                endpoint->Interface, endpoint->DescriptorLength,
                endpoint->Bootstrap.State);
        return;
    }
    status = AppleMtpHidDescriptorUsesReportIds(
        endpoint->Descriptor, endpoint->DescriptorLength, &usesReportIds);
    if (status != AppleMtpSuccess) {
        AppleMtpBootstrapFail(&endpoint->Bootstrap);
        AppleMtpTelemetryRecord(
            Context, endpoint->Interface,
            AppleMtpTelemetryKindInitFail,
            AppleMtpTelemetrySiteInitReportIds,
            (UCHAR)endpoint->Bootstrap.State, (ULONG)status << 16,
            endpoint->DescriptorLength);
        return;
    }
    endpoint->UsesReportIds = usesReportIds != 0;
    if (endpoint->Kind == AppleMtpHidMultiTouch) {
        if (AppleTrackpadPrecisionBuildDescriptor(
                &endpoint->Precision, endpoint->Descriptor,
                sizeof(endpoint->Descriptor),
                &precisionDescriptorLength) !=
            AppleTrackpadPrecisionSuccess ||
            precisionDescriptorLength > UINT16_MAX) {
            AppleMtpBootstrapFail(&endpoint->Bootstrap);
            AppleMtpTelemetryRecord(
                Context, endpoint->Interface,
                AppleMtpTelemetryKindInitFail,
                AppleMtpTelemetrySiteInitPrecision,
                (UCHAR)endpoint->Bootstrap.State, 0U,
                endpoint->DescriptorLength);
            return;
        }
        endpoint->DescriptorLength = (USHORT)precisionDescriptorLength;
    }
    endpoint->DescriptorComplete = TRUE;
    endpoint->CreatePending = TRUE;
    WdfWorkItemEnqueue(Context->EndpointWorkItem);
}

static void
AppleMtpSendGpioAck(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_GPIO_EVENT_VIEW *Gpio,
    ULONG ReturnCode
    )
{
    KIRQL oldIrql;
    size_t length = 0;
    UCHAR sequence;

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    sequence = Context->TxSequence[APPLE_MTP_INTERFACE_COMM]++;
    if (AppleMtpBuildGpioAckPacket(
            sequence, Gpio, ReturnCode, Context->TxPacket,
            sizeof(Context->TxPacket), &length) == AppleMtpSuccess) {
        (void)AppleMtpTransmitLocked(Context, Context->TxPacket, length);
    }
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);
}

static void
AppleMtpHandleControlReport(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_MESSAGE_VIEW *Message
    )
{
    APPLE_MTP_CONTROL_EVENT_VIEW event;
    PAPPLE_MTP_ENDPOINT endpoint;
    PAPPLE_MTP_GPIO_INTERFACE gpioInterface;
    KIRQL oldIrql;
    BOOLEAN queueWork = FALSE;

    if (AppleMtpParseControlEvent(Message, &event) != AppleMtpSuccess)
        return;
    switch (event.Kind) {
    case AppleMtpControlEventInit:
        AppleMtpHandleInitEvent(Context, &event.Init);
        break;
    case AppleMtpControlEventReady:
        endpoint = AppleMtpFindEndpointByInterface(
            Context, event.Ready.Interface);
        if (endpoint != NULL) {
            endpoint->Ready = TRUE;
            if (AppleMtpBootstrapObserveReady(
                    &endpoint->Bootstrap, event.Ready.Interface) ==
                AppleMtpBootstrapSuccess)
                WdfWorkItemEnqueue(Context->EndpointWorkItem);
            AppleMtpTelemetryRecord(
                Context, endpoint->Interface,
                AppleMtpTelemetryKindReady,
                AppleMtpTelemetrySiteControlReady,
                (UCHAR)endpoint->Bootstrap.State, 0U,
                event.Ready.Unknown);
        }
        break;
    case AppleMtpControlEventGpio:
        gpioInterface = event.Gpio.Interface < APPLE_MTP_MAX_INTERFACES ?
            &Context->GpioInterfaces[event.Gpio.Interface] : NULL;
        if (gpioInterface != NULL && gpioInterface->Present &&
            !gpioInterface->Invalid && event.Gpio.WireLength ==
                APPLE_MTP_HID_GPIO_EVENT_SIZE) {
            KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
            if (!gpioInterface->EventPending &&
                AppleMtpGpioRequirementMatches(
                    &gpioInterface->Requirement,
                    gpioInterface->Interface, &event.Gpio) ==
                AppleMtpBootstrapSuccess) {
                RtlCopyMemory(
                    gpioInterface->PendingWire, event.Gpio.WireData,
                    APPLE_MTP_HID_GPIO_EVENT_SIZE);
                gpioInterface->EventPending = TRUE;
                queueWork = TRUE;
            }
            KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        }
        if (queueWork)
            WdfWorkItemEnqueue(Context->EndpointWorkItem);
        else
            AppleMtpSendGpioAck(
                Context, &event.Gpio, APPLE_MTP_HID_GPIO_FAILURE);
        break;
    default:
        break;
    }
}

static void
AppleMtpHandleCommandResponse(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_MTP_MESSAGE_VIEW *Message
    )
{
    PAPPLE_MTP_ENDPOINT endpoint;
    VHFOPERATIONHANDLE handle = NULL;
    PHID_XFER_PACKET transfer;
    APPLE_MTP_ACK_VIEW ack;
    APPLE_MTP_STATUS mtpStatus;
    APPLE_MTP_BOOTSTRAP_STATUS bootstrapStatus;
    NTSTATUS status;
    KIRQL oldIrql;
    ULONG index;
    BOOLEAN bootstrapMatched = FALSE;
    BOOLEAN dimensionsMatched = FALSE;
    UCHAR dimensionsReport[17];

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    if (Message->Packet->Interface == APPLE_MTP_INTERFACE_COMM) {
        for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
            endpoint = &Context->Endpoints[index];
            if (!endpoint->Present ||
                endpoint->BootstrapPendingCommand ==
                    AppleMtpBootstrapCommandNone ||
                endpoint->BootstrapPendingSequence !=
                    Message->Packet->Sequence)
                continue;

            bootstrapMatched = TRUE;
            mtpStatus = AppleMtpValidateAck(
                Message, endpoint->BootstrapPendingSequence,
                APPLE_MTP_INTERFACE_COMM, AppleMtpFeatureReport,
                AppleMtpSetReport, endpoint->BootstrapPendingReportId,
                &ack);
            if (mtpStatus != AppleMtpSuccess) {
                /*
                 * Malformed or unexpected ACK shape.  Historically fatal --
                 * and historically wrong: the WaitEnable payload-length
                 * quirk dropped every bootstrap ACK and killed an endpoint
                 * that had already announced a valid descriptor.  Rewind
                 * and resend within the attempt budget instead.
                 */
                bootstrapStatus =
                    AppleMtpBootstrapRewind(&endpoint->Bootstrap);
                AppleMtpTelemetryRecord(
                    Context, endpoint->Interface,
                    bootstrapStatus == AppleMtpBootstrapSuccess ?
                        AppleMtpTelemetryKindRewind :
                        AppleMtpTelemetryKindFail,
                    AppleMtpTelemetrySiteAckMalformed,
                    (UCHAR)endpoint->Bootstrap.State,
                    (ULONG)mtpStatus << 16,
                    endpoint->Bootstrap.Attempts);
            } else {
                bootstrapStatus = AppleMtpBootstrapCommandComplete(
                    &endpoint->Bootstrap,
                    endpoint->BootstrapPendingCommand, ack.ReturnCode);
                if (bootstrapStatus == AppleMtpBootstrapSuccess) {
                    AppleMtpTelemetryRecord(
                        Context, endpoint->Interface,
                        AppleMtpTelemetryKindCmdComplete,
                        AppleMtpTelemetrySiteAckComplete,
                        (UCHAR)endpoint->Bootstrap.State,
                        ((ULONG)mtpStatus << 16) | ack.ReturnCode,
                        endpoint->BootstrapPendingCommand);
                } else if (bootstrapStatus == AppleMtpBootstrapDeviceError) {
                    /*
                     * Device NAK.  CommandComplete no longer self-fails, so
                     * the state is still WaitX: retry against the budget.
                     */
                    bootstrapStatus =
                        AppleMtpBootstrapRewind(&endpoint->Bootstrap);
                    AppleMtpTelemetryRecord(
                        Context, endpoint->Interface,
                        bootstrapStatus == AppleMtpBootstrapSuccess ?
                            AppleMtpTelemetryKindRewind :
                            AppleMtpTelemetryKindFail,
                        AppleMtpTelemetrySiteAckDeviceNak,
                        (UCHAR)endpoint->Bootstrap.State,
                        ((ULONG)mtpStatus << 16) | ack.ReturnCode,
                        endpoint->Bootstrap.Attempts);
                } else {
                    /* An ACK for a state we are not in is a driver bug. */
                    AppleMtpBootstrapFail(&endpoint->Bootstrap);
                    AppleMtpTelemetryRecord(
                        Context, endpoint->Interface,
                        AppleMtpTelemetryKindFail,
                        AppleMtpTelemetrySiteAckStateMismatch,
                        (UCHAR)endpoint->Bootstrap.State,
                        ((ULONG)mtpStatus << 16) | ack.ReturnCode,
                        endpoint->BootstrapPendingCommand);
                }
            }
            endpoint->BootstrapPendingCommand =
                AppleMtpBootstrapCommandNone;
            endpoint->BootstrapPendingSequence = 0U;
            endpoint->BootstrapPendingReportId = 0U;
            endpoint->BootstrapDeadline100ns = 0U;
            break;
        }
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        if (bootstrapMatched)
            WdfWorkItemEnqueue(Context->EndpointWorkItem);
        return;
    }

    endpoint = AppleMtpFindEndpointByInterface(
        Context, Message->Packet->Interface);
    if (endpoint != NULL && endpoint->Kind == AppleMtpHidMultiTouch &&
        endpoint->PrecisionDimensionsPending &&
        endpoint->PrecisionDimensionsSequence ==
            Message->Packet->Sequence) {
        dimensionsMatched = TRUE;
        mtpStatus = AppleMtpValidateAck(
            Message, endpoint->PrecisionDimensionsSequence,
            endpoint->Interface, AppleMtpFeatureReport,
            AppleMtpGetReport, APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID,
            &ack);
        endpoint->PrecisionDimensionsPending = FALSE;
        endpoint->PrecisionDimensionsComplete = TRUE;
        if (mtpStatus == AppleMtpSuccess && ack.ReturnCode == 0U &&
            ack.ResponseLength >= sizeof(dimensionsReport) - 1U) {
            dimensionsReport[0] =
                APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID;
            RtlCopyMemory(
                dimensionsReport + 1U, ack.Response,
                sizeof(dimensionsReport) - 1U);
            if (AppleTrackpadPrecisionSetDimensions(
                    &endpoint->Precision, dimensionsReport,
                    sizeof(dimensionsReport)) !=
                AppleTrackpadPrecisionSuccess) {
                MTP_LOG(DPFLTR_ERROR_LEVEL,
                        "interface=%u rejected sensor dimensions\n",
                        endpoint->Interface);
            }
        } else {
            MTP_LOG(DPFLTR_ERROR_LEVEL,
                    "interface=%u sensor dimensions unavailable status=%u ret=%lu length=%Iu\n",
                    endpoint->Interface, mtpStatus,
                    mtpStatus == AppleMtpSuccess ? ack.ReturnCode : 0U,
                    mtpStatus == AppleMtpSuccess ? ack.ResponseLength : 0U);
        }
    }
    if (dimensionsMatched) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        (void)WdfTimerStop(Context->PrecisionDimensionsTimer, FALSE);
        WdfWorkItemEnqueue(Context->EndpointWorkItem);
        return;
    }
    if (endpoint == NULL || endpoint->PendingHandle == NULL) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        return;
    }
    /*
     * A timed-out command relinquishes its VHF handle before completion.
     * Ignore its late response instead of letting a stale sequence consume a
     * newer operation on the same interface.  Matching-sequence malformed
     * ACKs still complete the owning operation with a protocol error below.
     */
    if (Message->Packet->Sequence != endpoint->PendingSequence) {
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        return;
    }
    mtpStatus = AppleMtpValidateAck(
        Message, endpoint->PendingSequence, endpoint->Interface,
        endpoint->PendingReportType, endpoint->PendingRequestType,
        endpoint->PendingReportId, &ack);
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (NT_SUCCESS(status) && ack.ReturnCode != 0U)
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    transfer = endpoint->PendingPacket;
    if (NT_SUCCESS(status) &&
        endpoint->PendingRequestType == AppleMtpGetReport) {
        if (ack.ResponseLength > transfer->reportBufferLen) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(
                transfer->reportBuffer, ack.Response, ack.ResponseLength);
            transfer->reportBufferLen = (ULONG)ack.ResponseLength;
        }
    }
    handle = endpoint->PendingHandle;
    endpoint->PendingHandle = NULL;
    endpoint->PendingPacket = NULL;
    endpoint->PendingDeadline100ns = 0U;
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);
    (void)VhfAsyncOperationComplete(handle, status);
}

static NTSTATUS
AppleMtpSendPrecisionDimensionsQuery(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = Endpoint->Device;
    APPLE_MTP_STATUS mtpStatus;
    NTSTATUS status;
    KIRQL oldIrql;
    size_t length = 0;
    UCHAR sequence;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0) {
        status = STATUS_DEVICE_NOT_READY;
        goto Exit;
    }
    if (Endpoint->PrecisionDimensionsPending) {
        status = STATUS_DEVICE_BUSY;
        goto Exit;
    }
    sequence = context->TxSequence[Endpoint->Interface]++;
    mtpStatus = AppleMtpBuildGetReportPacket(
        sequence, Endpoint->Interface, AppleMtpFeatureReport,
        APPLE_TRACKPAD_SENSOR_DIMENSIONS_REPORT_ID, context->TxPacket,
        sizeof(context->TxPacket), &length);
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (!NT_SUCCESS(status))
        goto Exit;
    Endpoint->PrecisionDimensionsPending = TRUE;
    Endpoint->PrecisionDimensionsSequence = sequence;
    status = AppleMtpTransmitLocked(context, context->TxPacket, length);
    if (!NT_SUCCESS(status))
        Endpoint->PrecisionDimensionsPending = FALSE;

Exit:
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    if (NT_SUCCESS(status)) {
        WdfTimerStart(
            context->PrecisionDimensionsTimer,
            WDF_REL_TIMEOUT_IN_MS(APPLE_MTP_HID_DIMENSIONS_TIMEOUT_MS));
    }
    return status;
}

VOID
AppleMtpEvtPrecisionDimensionsTimeout(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    KIRQL oldIrql;
    ULONG index;
    BOOLEAN timedOut = FALSE;
    UCHAR timedOutInterface = 0U;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];

        if (endpoint->Kind != AppleMtpHidMultiTouch ||
            !endpoint->PrecisionDimensionsPending)
            continue;
        endpoint->PrecisionDimensionsPending = FALSE;
        endpoint->PrecisionDimensionsComplete = TRUE;
        timedOut = TRUE;
        timedOutInterface = endpoint->Interface;
        break;
    }
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    if (timedOut) {
        MTP_LOG(DPFLTR_ERROR_LEVEL,
                "interface=%u sensor dimension query timed out; using fallback\n",
                timedOutInterface);
        WdfWorkItemEnqueue(context->EndpointWorkItem);
    }
}

static void
AppleMtpHandleInputReport(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_DOCKCHANNEL_PACKET_VIEW *Packet
    )
{
    PAPPLE_MTP_ENDPOINT endpoint = AppleMtpFindEndpointByInterface(
        Context, Packet->Interface);
    APPLE_MTP_HID_REPORT_VIEW report;
    HID_XFER_PACKET transfer;
    UCHAR precisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    UCHAR mouseReport[APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_LENGTH];
    UCHAR tapReleaseReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
    BOOLEAN submitTapRelease = FALSE;
    BOOLEAN mouseMode = FALSE;
    APPLE_MTP_STATUS mtpStatus;
    NTSTATUS status;
    KIRQL oldIrql;

    if (endpoint == NULL || endpoint->Vhf == NULL) {
        Context->ReportsDropped++;
        return;
    }
    if (endpoint->Kind == AppleMtpHidKeyboard) {
        mtpStatus = AppleMtpExtractKeyboardReport(
            Packet, endpoint->Interface, endpoint->UsesReportIds,
            APPLE_MTP_HID_MAX_REPORT_SIZE, &report);
    } else if (endpoint->Kind == AppleMtpHidActuator) {
        mtpStatus = AppleMtpExtractActuatorReport(
            Packet, endpoint->Interface, endpoint->UsesReportIds,
            APPLE_MTP_HID_MAX_REPORT_SIZE, &report);
    } else {
        mtpStatus = AppleMtpExtractMultiTouchReport(
            Packet, endpoint->Interface, endpoint->UsesReportIds,
            APPLE_MTP_HID_MAX_REPORT_SIZE, &report);
    }
    if (mtpStatus != AppleMtpSuccess) {
        Context->ReportsDropped++;
        return;
    }
    /*
     * Capture before translating.  Both devices go through here, and the
     * Interface field in the slot says which one, so a single boot answers
     * "what is the trackpad sending" and "what is the keyboard sending" at
     * once.  Replay the bytes offline through AppleTrackpadPrecisionTranslateMtp
     * to see exactly what this driver would have produced from them.
     */
    AppleMtpTelemetryCaptureFrame(
        Context, endpoint->Interface, report.WireReport,
        report.WireReportLength);
    if (endpoint->Kind == AppleMtpHidMultiTouch) {
        KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
        status = AppleTrackpadPrecisionTranslateMtp(
            &endpoint->Precision, report.WireReport,
            report.WireReportLength,
            (USHORT)(KeQueryInterruptTime() / 1000U), precisionReport) ==
            AppleTrackpadPrecisionSuccess ?
            STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
        if (NT_SUCCESS(status)) {
            endpoint->PrecisionReportsTranslated++;
            /*
             * Honour the host's Input Mode selection.
             *
             * This used to claim that Setup never loads the PTP stack, so that
             * contact reports there were "accepted and discarded" and only the
             * mouse collection had a driver bound to it.  That is FALSE, and
             * it was measured false under QEMU on 2026-08-14 with this exact
             * 565-byte descriptor: with Input Mode = 3 and contact reports
             * being submitted, the Setup cursor tracks them.  The axis test
             * that showed it moved the contact only in Y and saw the cursor
             * travel 336 px in Y against 2 px in X.  Setup also selects
             * Input Mode = 3 by itself, so a PTP consumer is demonstrably
             * bound there.
             *
             * DISPROVEN as the cause of dead input, 2026-08-14.  The v28
             * candidate forced `mouseMode = TRUE` here so the driver ignored
             * MTConfig's Input Mode = 3 and kept speaking the mouse
             * collection.  The cursor still did not move.  The real defect was
             * one layer down: a stale hardware-line claim in the HAL extension
             * made every accept for AIC line 1277 return spurious, so the
             * reports being translated here had already stopped arriving.
             * Honour the host's selection again -- overriding it costs
             * gestures and bought nothing.
             */
            mouseMode =
                AppleTrackpadPrecisionMouseModeActive(&endpoint->Precision);
            if (mouseMode &&
                AppleTrackpadPrecisionBuildMouseReport(
                    &endpoint->Precision, precisionReport, mouseReport) !=
                AppleTrackpadPrecisionSuccess)
                status = STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (NT_SUCCESS(status) &&
            AppleTrackpadPrecisionTakeTapRelease(&endpoint->Precision)) {
            if (mouseMode) {
                RtlCopyMemory(tapReleaseReport, mouseReport,
                              APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_LENGTH);
                tapReleaseReport[1] = 0U; /* buttons released */
                tapReleaseReport[2] = 0U; /* the release frame moves nothing */
                tapReleaseReport[3] = 0U;
            } else {
                RtlCopyMemory(tapReleaseReport, precisionReport,
                              sizeof(tapReleaseReport));
                tapReleaseReport[
                    APPLE_TRACKPAD_PRECISION_REPORT_LENGTH - 1U] = 0U;
            }
            submitTapRelease = TRUE;
        }
        KeReleaseSpinLock(&Context->TransportLock, oldIrql);
        if (!NT_SUCCESS(status)) {
            Context->ReportsDropped++;
            return;
        }
        if (mouseMode) {
            transfer.reportId = APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_ID;
            transfer.reportBuffer = mouseReport;
            transfer.reportBufferLen = sizeof(mouseReport);
        } else {
            transfer.reportId = APPLE_TRACKPAD_PRECISION_REPORT_ID;
            transfer.reportBuffer = precisionReport;
            transfer.reportBufferLen = sizeof(precisionReport);
        }
        /*
         * Record whether this report carries movement, before VHF sees it.
         *
         * ReportsSubmitted counts what was handed over, not what was in it, so
         * it cannot separate "the device frames are empty" from "Windows is
         * discarding good reports" -- the two remaining explanations for a
         * frozen cursor.  Contact count is at report[48] and the button at
         * [49] (AppleTrackpadPrecisionTests.c:183), not at the end.
         * mouseReport is only populated in mouse mode, so read dx/dy only
         * there.
         */
        Context->LastContactCount = precisionReport[48];
        if (mouseMode) {
            Context->LastMouseDx = (LONG)(CHAR)mouseReport[2];
            Context->LastMouseDy = (LONG)(CHAR)mouseReport[3];
            if (mouseReport[2] != 0U || mouseReport[3] != 0U) {
                Context->MouseReportsWithMotion++;
            }
        } else if (precisionReport[48] != 0U) {
            Context->MouseReportsWithMotion++;
        }
    } else {
        transfer.reportId = report.ReportId;
        transfer.reportBuffer = (PUCHAR)report.WireReport;
        transfer.reportBufferLen = (ULONG)report.WireReportLength;
    }
    status = VhfReadReportSubmit(endpoint->Vhf, &transfer);
    if (NT_SUCCESS(status)) {
        Context->ReportsSubmitted++;
        endpoint->ReportsSubmitted++;
    } else {
        Context->ReportsDropped++;
        endpoint->ReportsDropped++;
    }
    if (submitTapRelease && NT_SUCCESS(status)) {
        transfer.reportBuffer = tapReleaseReport;
        status = VhfReadReportSubmit(endpoint->Vhf, &transfer);
        if (NT_SUCCESS(status)) {
            Context->ReportsSubmitted++;
            endpoint->ReportsSubmitted++;
        } else {
            Context->ReportsDropped++;
            endpoint->ReportsDropped++;
        }
    }
}

static void
AppleMtpHandlePacket(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    const APPLE_DOCKCHANNEL_PACKET_VIEW *Packet
    )
{
    APPLE_MTP_MESSAGE_VIEW message;

    Context->PacketCount++;
    if (AppleMtpParseMessage(Packet, &message) != AppleMtpSuccess)
        return;
    if (Packet->Channel == APPLE_DOCKCHANNEL_CHANNEL_COMMAND) {
        AppleMtpHandleCommandResponse(Context, &message);
    } else if (Packet->Interface == APPLE_MTP_INTERFACE_COMM) {
        AppleMtpHandleControlReport(Context, &message);
    } else {
        AppleMtpHandleInputReport(Context, Packet);
    }
}

static void
AppleMtpPushRxByte(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    UCHAR Byte
    )
{
    APPLE_DOCKCHANNEL_PACKET_VIEW packet;
    APPLE_DOCKCHANNEL_STATUS status;
    int ready;

    status = AppleMtpStreamPushByte(
        &Context->Stream, Byte, &packet, &ready);
    if (status != AppleDockChannelSuccess) {
        Context->FramingErrors++;
        return;
    }
    if (ready) {
        AppleMtpHandlePacket(Context, &packet);
        AppleMtpStreamConsume(&Context->Stream);
    }
}

BOOLEAN
AppleMtpEvtInterruptIsr(
    WDFINTERRUPT Interrupt,
    ULONG MessageID
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    ULONG flags;
    uint32_t txBit;
    uint32_t rxBit;

    UNREFERENCED_PARAMETER(MessageID);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0)
        return FALSE;
    flags = AppleMtpReadRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET);
    if (AppleDockChannelIrqBits(
            APPLE_MTP_HID_DOCKCHANNEL_INDEX, &txBit, &rxBit) !=
        AppleDockChannelSuccess || (flags & rxBit) == 0U)
        return FALSE;

    /*
     * DockChannel RX is level-triggered by the non-empty FIFO.  Acknowledge
     * alone therefore reasserts the line before this DPC can run and may
     * starve the only code that drains the FIFO.  Mask RX at the source while
     * preserving every other channel and the TX state; the DPC owns the mask
     * until it has consumed this batch.
     */
    flags = AppleMtpReadRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, flags & ~rxBit);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET, rxBit);
    context->InterruptCount++;
    (void)WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID
AppleMtpEvtInterruptDpc(
    WDFINTERRUPT Interrupt,
    WDFOBJECT AssociatedObject
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    ULONG available;
    ULONG budget;
    ULONG mask;
    uint32_t txBit;
    uint32_t rxBit;

    UNREFERENCED_PARAMETER(AssociatedObject);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0)
        return;
    available = AppleMtpReadRegister(
        &context->Data, APPLE_DOCKCHANNEL_DATA_RX_COUNT);
    budget = available < APPLE_MTP_HID_FIFO_SIZE ?
             available : APPLE_MTP_HID_FIFO_SIZE;
    while (budget >= sizeof(ULONG)) {
        ULONG value = AppleMtpReadRegister(
            &context->Data, APPLE_DOCKCHANNEL_DATA_RX32);
        AppleMtpPushRxByte(context, (UCHAR)value);
        AppleMtpPushRxByte(context, (UCHAR)(value >> 8));
        AppleMtpPushRxByte(context, (UCHAR)(value >> 16));
        AppleMtpPushRxByte(context, (UCHAR)(value >> 24));
        budget -= sizeof(ULONG);
    }
    while (budget != 0U) {
        ULONG value = AppleMtpReadRegister(
            &context->Data, APPLE_DOCKCHANNEL_DATA_RX8);
        AppleMtpPushRxByte(context, (UCHAR)(value >> 8));
        budget--;
    }
    AppleMtpWriteRegister(
        &context->Config, APPLE_DOCKCHANNEL_CONFIG_RX_THRESH, 1U);

    /*
     * The ISR masked this level source before deferring.  Re-enable it only
     * after the FIFO snapshot has been drained; bytes that arrived meanwhile
     * leave RX_COUNT non-zero and assert a fresh interrupt immediately.
     */
    if (AppleDockChannelIrqBits(
            APPLE_MTP_HID_DOCKCHANNEL_INDEX, &txBit, &rxBit) ==
            AppleDockChannelSuccess &&
        InterlockedCompareExchange(&context->Active, 1, 1) != 0) {
        mask = AppleMtpReadRegister(
            &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
        AppleMtpWriteRegister(
            &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask | rxBit);
    }
}

static void
AppleMtpCompletePrecisionFeature(
    PAPPLE_MTP_ENDPOINT Endpoint,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PHID_XFER_PACKET HidTransferPacket,
    APPLE_MTP_VHF_OPERATION_KIND Kind
    )
{
    APPLE_TRACKPAD_PRECISION_STATUS precisionStatus;
    size_t reportLength = 0;
    NTSTATUS status;
    KIRQL oldIrql;

    if (HidTransferPacket == NULL || HidTransferPacket->reportBuffer == NULL) {
        (void)VhfAsyncOperationComplete(
            VhfOperationHandle, STATUS_INVALID_BUFFER_SIZE);
        return;
    }

    KeAcquireSpinLock(&Endpoint->Device->TransportLock, &oldIrql);
    if (Kind == AppleMtpVhfGetFeature) {
        precisionStatus = AppleTrackpadPrecisionGetFeature(
            &Endpoint->Precision, HidTransferPacket->reportId,
            HidTransferPacket->reportBuffer,
            HidTransferPacket->reportBufferLen, &reportLength);
        if (precisionStatus == AppleTrackpadPrecisionSuccess)
            HidTransferPacket->reportBufferLen = (ULONG)reportLength;
    } else {
        precisionStatus = AppleTrackpadPrecisionSetFeature(
            &Endpoint->Precision, HidTransferPacket->reportId,
            HidTransferPacket->reportBuffer,
            HidTransferPacket->reportBufferLen);
    }
    KeReleaseSpinLock(&Endpoint->Device->TransportLock, oldIrql);

    if (precisionStatus == AppleTrackpadPrecisionSuccess)
        status = STATUS_SUCCESS;
    else if (precisionStatus == AppleTrackpadPrecisionBufferTooSmall)
        status = STATUS_BUFFER_TOO_SMALL;
    else if (precisionStatus == AppleTrackpadPrecisionUnsupportedReport)
        status = STATUS_NOT_SUPPORTED;
    else
        status = STATUS_INVALID_PARAMETER;
    (void)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

static void
AppleMtpQueueVhfOperation(
    PAPPLE_MTP_ENDPOINT Endpoint,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PHID_XFER_PACKET HidTransferPacket,
    APPLE_MTP_VHF_OPERATION_KIND Kind
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = Endpoint->Device;
    APPLE_MTP_REPORT_TYPE reportType;
    APPLE_MTP_REQUEST_TYPE requestType;
    APPLE_MTP_STATUS mtpStatus;
    NTSTATUS status;
    KIRQL oldIrql;
    size_t length = 0;
    UCHAR sequence;

    /*
     * Every VHF async operation originates upstream, so any of them arriving
     * is proof that a driver is bound above the virtual HID device.  Counted
     * before the multitouch shortcut below, which returns early.
     */
    context->VhfUpstreamCalls++;

    if (Endpoint->Kind == AppleMtpHidMultiTouch &&
        Kind != AppleMtpVhfWriteReport) {
        AppleMtpCompletePrecisionFeature(
            Endpoint, VhfOperationHandle, HidTransferPacket, Kind);
        return;
    }

    /*
     * Synthetic mode has no DockChannel and no MMIO windows, so the transport
     * path below would dereference NULL.  Only the MultiTouch endpoint is
     * saved by the shortcut above; every other synthetic endpoint reaches
     * here the moment Windows queries one of its feature reports -- and the
     * real keyboard descriptor declares feature report ID 9, so Windows does,
     * during enumeration.  That crashed the guest into a boot loop before
     * Setup finished painting, which read as "the keyboard endpoint is
     * broken" rather than "the harness has no transport".
     *
     * D0Entry sets Active = 1 in synthetic mode too, so the Active == 0
     * early-out below does not cover this.
     */
    if (context->SyntheticMode) {
        (void)VhfAsyncOperationComplete(
            VhfOperationHandle, STATUS_NOT_SUPPORTED);
        return;
    }

    if (HidTransferPacket == NULL ||
        (HidTransferPacket->reportBuffer == NULL &&
         HidTransferPacket->reportBufferLen != 0U) ||
        HidTransferPacket->reportBufferLen > APPLE_MTP_HID_MAX_REPORT_SIZE) {
        (void)VhfAsyncOperationComplete(
            VhfOperationHandle, STATUS_INVALID_BUFFER_SIZE);
        return;
    }
    reportType = Kind == AppleMtpVhfWriteReport ?
                 AppleMtpOutputReport : AppleMtpFeatureReport;
    requestType = Kind == AppleMtpVhfGetFeature ?
                  AppleMtpGetReport : AppleMtpSetReport;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0) {
        status = STATUS_DEVICE_NOT_READY;
        goto ExitLocked;
    }
    if (Endpoint->PendingHandle != NULL) {
        status = STATUS_DEVICE_BUSY;
        goto ExitLocked;
    }
    sequence = context->TxSequence[Endpoint->Interface]++;
    if (requestType == AppleMtpGetReport) {
        mtpStatus = AppleMtpBuildGetReportPacket(
            sequence, Endpoint->Interface, reportType,
            HidTransferPacket->reportId, context->TxPacket,
            sizeof(context->TxPacket), &length);
    } else {
        mtpStatus = AppleMtpBuildSetReportPacket(
            sequence, Endpoint->Interface, reportType,
            HidTransferPacket->reportBuffer,
            HidTransferPacket->reportBufferLen, context->TxPacket,
            sizeof(context->TxPacket), &length);
    }
    status = AppleMtpStatusToNtStatus(mtpStatus);
    if (!NT_SUCCESS(status))
        goto ExitLocked;

    Endpoint->PendingHandle = VhfOperationHandle;
    Endpoint->PendingPacket = HidTransferPacket;
    Endpoint->PendingSequence = sequence;
    Endpoint->PendingReportId = HidTransferPacket->reportId;
    Endpoint->PendingReportType = reportType;
    Endpoint->PendingRequestType = requestType;
    Endpoint->PendingDeadline100ns = AppleMtpOperationDeadline(context);
    status = AppleMtpTransmitLocked(context, context->TxPacket, length);
    if (!NT_SUCCESS(status)) {
        Endpoint->PendingHandle = NULL;
        Endpoint->PendingPacket = NULL;
        Endpoint->PendingDeadline100ns = 0U;
    }

ExitLocked:
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    if (!NT_SUCCESS(status))
        (void)VhfAsyncOperationComplete(VhfOperationHandle, status);
}

/*
 * VHF raises this only when the HID stack above the virtual device has a read
 * report pending -- that is, when a bound upper driver is waiting for input.
 * It is the one signal that separates "we delivered a report" from "a report
 * was delivered to something that exists".
 */
VOID
AppleMtpEvtVhfReadyForNextReadReport(
    PVOID VhfClientContext
    )
{
    PAPPLE_MTP_ENDPOINT endpoint = (PAPPLE_MTP_ENDPOINT)VhfClientContext;

    if (endpoint != NULL && endpoint->Device != NULL)
        endpoint->Device->VhfReadyCallbacks++;
}

VOID
AppleMtpEvtVhfGetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleMtpQueueVhfOperation(
        (PAPPLE_MTP_ENDPOINT)VhfClientContext, VhfOperationHandle,
        HidTransferPacket, AppleMtpVhfGetFeature);
}

VOID
AppleMtpEvtVhfSetFeature(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleMtpQueueVhfOperation(
        (PAPPLE_MTP_ENDPOINT)VhfClientContext, VhfOperationHandle,
        HidTransferPacket, AppleMtpVhfSetFeature);
}

VOID
AppleMtpEvtVhfWriteReport(
    PVOID VhfClientContext,
    VHFOPERATIONHANDLE VhfOperationHandle,
    PVOID VhfOperationContext,
    PHID_XFER_PACKET HidTransferPacket
    )
{
    UNREFERENCED_PARAMETER(VhfOperationContext);
    AppleMtpQueueVhfOperation(
        (PAPPLE_MTP_ENDPOINT)VhfClientContext, VhfOperationHandle,
        HidTransferPacket, AppleMtpVhfWriteReport);
}

VOID
AppleMtpEvtOperationTimeout(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    VHFOPERATIONHANDLE timedOut[APPLE_MTP_HID_ENDPOINT_COUNT] = { NULL };
    ULONGLONG now = KeQueryInterruptTime();
    BOOLEAN queueWork = FALSE;
    KIRQL oldIrql;
    ULONG index;

    /*
     * A VHF child devnode has to be bound by hand in WinPE, and it only shows
     * up some time after VhfStart returns, so keep the work item running until
     * every one has been seeded.  This has to sit above the synthetic
     * early-return below, which would otherwise skip it on exactly the
     * configuration used to test the seeder.
     */
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (context->Endpoints[index].Vhf != NULL &&
            !context->Endpoints[index].VhfChildSeeded) {
            WdfWorkItemEnqueue(context->EndpointWorkItem);
            break;
        }
    }

    /*
     * Synthetic mode drives the pointer in a slow square from this same sweep
     * rather than adding a timer.  If the cursor moves under QEMU then the
     * descriptor, the report framing and the submission contract are all
     * correct, and whatever breaks input on J813 is not in this file.
     */
    if (context->SyntheticMode) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[0];
        UCHAR apple[1U + 38U + 30U];
        UCHAR precisionReport[APPLE_TRACKPAD_PRECISION_REPORT_LENGTH];
        UCHAR mouseReport[APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_LENGTH];
        HID_XFER_PACKET transfer;
        static const SHORT stepX[4] = { 100, 0, -100, 0 };
        static const SHORT stepY[4] = { 0, 100, 0, -100 };
        static SHORT synthX;
        static SHORT synthY;
        static BOOLEAN modeSelected;
        ULONG pass = context->SyntheticPhase;
        ULONG phase = (pass / 20U) & 3U;
        ULONG finger = 1U + 38U;
        BOOLEAN mouseMode;

        context->SyntheticPhase++;
        if (endpoint->Vhf == NULL)
            return;

        /*
         * Start in the middle of the pad's usable raw range
         * (X -5900..6500, Y -200..7400).  A square that leaves the range
         * saturates to the clamp and parks the cursor in a screen corner,
         * which reads exactly like "nothing is being delivered".
         */
        if (pass == 0U) {
            synthX = 300;
            synthY = 3600;
        }

        /*
         * One mode for the whole run, selected at build time.  Segmenting a
         * single boot into timed arms was tried and is not readable: there is
         * no on-screen marker for the moment the mode flips, so a cursor that
         * keeps moving cannot be told apart from a flip that never happened.
         *
         * Select on the first pass that actually has a VHF handle, NOT on a
         * sweep count.  SyntheticPhase advances from the first sweep, but
         * VhfCreate lands several sweeps later; keying the flip to pass 0 ran
         * it while Vhf was still NULL -- above the early return -- so the mode
         * was never selected and the run silently measured the mouse arm.
         */
        if (!modeSelected) {
            modeSelected = TRUE;
            if (APPLE_MTP_HID_SYNTHETIC_CONTACT_MODE) {
                UCHAR mode[2];

                mode[0] = APPLE_TRACKPAD_PRECISION_MODE_REPORT_ID;
                mode[1] =
                    (UCHAR)APPLE_TRACKPAD_PRECISION_INPUT_MODE_MULTITOUCH;
                (VOID)AppleTrackpadPrecisionSetFeature(
                    &endpoint->Precision, mode[0], mode, sizeof(mode));
            }
        }

        /*
         * Move the contact along a different AXIS depending on which branch
         * will submit, so the direction of cursor travel identifies the branch
         * that actually ran:
         *
         *   cursor travels HORIZONTALLY -> mouse collection was submitted
         *   cursor travels VERTICALLY   -> contact collection was submitted,
         *                                  and Setup consumes it
         *   cursor does not move        -> contacts submitted and discarded
         *
         * Both collections produce *relative* pointer motion -- a Windows
         * Precision Touchpad is not an absolute digitiser -- so position
         * cannot discriminate and only the axis can.  An earlier attempt used
         * "square vs vertical", which failed because the mouse arm was never
         * actually entered and both runs looked alike.
         */
        mouseMode = AppleTrackpadPrecisionMouseModeActive(
                        &endpoint->Precision) ? TRUE : FALSE;
        if (mouseMode) {
            synthX = (SHORT)(synthX + (((pass / 20U) & 1U) ? -100 : 100));
        } else {
            synthY = (SHORT)(synthY + (((pass / 20U) & 1U) ? -100 : 100));
        }
        (VOID)stepX; (VOID)stepY; (VOID)phase;

        /*
         * Build a real MTP frame and run the real translate, so this exercises
         * the same code the hardware path does rather than a hand-rolled
         * report.  Layout mirrors MakeMtpReport in AppleTrackpadPrecisionTests.
         */
        RtlZeroMemory(apple, sizeof(apple));
        apple[0] = 0x75U;                  /* MTP synthetic report id */
        apple[1U + 22U] = 1U;              /* one contact */
        apple[1U + 23U] = 0U;              /* button clear */
        apple[finger + 4U] = (UCHAR)((USHORT)synthX & 0xffU);
        apple[finger + 5U] = (UCHAR)(((USHORT)synthX >> 8) & 0xffU);
        apple[finger + 6U] = (UCHAR)((USHORT)synthY & 0xffU);
        apple[finger + 7U] = (UCHAR)(((USHORT)synthY >> 8) & 0xffU);
        apple[finger + 18U] = 10U;         /* non-zero size, or it is ignored */

        if (AppleTrackpadPrecisionTranslateMtp(
                &endpoint->Precision, apple, sizeof(apple),
                (USHORT)(KeQueryInterruptTime() / 1000U),
                precisionReport) != AppleTrackpadPrecisionSuccess)
            return;

        if (mouseMode) {
            if (AppleTrackpadPrecisionBuildMouseReport(
                    &endpoint->Precision, precisionReport, mouseReport) !=
                AppleTrackpadPrecisionSuccess)
                return;
            transfer.reportId = APPLE_TRACKPAD_PRECISION_MOUSE_REPORT_ID;
            transfer.reportBuffer = mouseReport;
            transfer.reportBufferLen = sizeof(mouseReport);
        } else {
            transfer.reportId = APPLE_TRACKPAD_PRECISION_REPORT_ID;
            transfer.reportBuffer = precisionReport;
            transfer.reportBufferLen = sizeof(precisionReport);
        }
        if (NT_SUCCESS(VhfReadReportSubmit(endpoint->Vhf, &transfer))) {
            context->ReportsSubmitted++;
            endpoint->ReportsSubmitted++;
        } else {
            context->ReportsDropped++;
            endpoint->ReportsDropped++;
        }

        /*
         * Keyboard arm: press Shift+F10 once, then release.  Setup opens a
         * command prompt on Shift+F10, so a console window appearing is an
         * unmistakable full-screen signal that a synthesised HID report
         * reached an application -- far more reliable to read than a character
         * landing in a text box that may not have focus.
         *
         * Report layout is the device's own: ID 1, modifiers, reserved, six
         * key slots, then one consumer bit and seven vendor bits.  0x02 is
         * LeftShift, 0x43 is F10.
         */
        {
            PAPPLE_MTP_ENDPOINT kbd = &context->Endpoints[1];
            UCHAR key[10];

            if (APPLE_MTP_HID_SYNTHETIC_KEYBOARD_ENDPOINT &&
                kbd->Vhf != NULL &&
                (pass == APPLE_MTP_HID_SYNTHETIC_KEY_PASS ||
                 pass == APPLE_MTP_HID_SYNTHETIC_KEY_PASS + 3U)) {
                RtlZeroMemory(key, sizeof(key));
                key[0] = 1U;                       /* report id */
                if (pass == APPLE_MTP_HID_SYNTHETIC_KEY_PASS) {
                    key[1] = 0x02U;                /* LeftShift */
                    key[3] = 0x43U;                /* F10 */
                }
                transfer.reportId = 1U;
                transfer.reportBuffer = key;
                transfer.reportBufferLen = sizeof(key);
                if (NT_SUCCESS(VhfReadReportSubmit(kbd->Vhf, &transfer))) {
                    context->ReportsSubmitted++;
                    kbd->ReportsSubmitted++;
                } else {
                    context->ReportsDropped++;
                    kbd->ReportsDropped++;
                }
            }
        }
        return;
    }

    if (InterlockedCompareExchange(&context->Active, 1, 1) == 0)
        return;

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];

        if (endpoint->BootstrapPendingCommand !=
                AppleMtpBootstrapCommandNone &&
            AppleMtpDeadlineExpired(
                now, endpoint->BootstrapDeadline100ns)) {
            APPLE_MTP_BOOTSTRAP_COMMAND expired =
                endpoint->BootstrapPendingCommand;
            APPLE_MTP_BOOTSTRAP_STATUS bootstrapStatus;

            endpoint->BootstrapPendingCommand =
                AppleMtpBootstrapCommandNone;
            endpoint->BootstrapPendingSequence = 0U;
            endpoint->BootstrapPendingReportId = 0U;
            endpoint->BootstrapDeadline100ns = 0U;
            /*
             * A silent device is indistinguishable from a lost exchange:
             * rewind and resend within the attempt budget instead of
             * failing the endpoint on the first dropped ACK.
             */
            bootstrapStatus =
                AppleMtpBootstrapRewind(&endpoint->Bootstrap);
            context->TimeoutSweepHits++;
            AppleMtpTelemetryRecord(
                context, endpoint->Interface,
                bootstrapStatus == AppleMtpBootstrapSuccess ?
                    AppleMtpTelemetryKindRewind :
                    AppleMtpTelemetryKindFail,
                AppleMtpTelemetrySiteTimeoutSweep,
                (UCHAR)endpoint->Bootstrap.State,
                (ULONG)STATUS_IO_TIMEOUT, expired);
            queueWork = TRUE;
        }
        if (endpoint->PendingHandle != NULL &&
            AppleMtpDeadlineExpired(now, endpoint->PendingDeadline100ns)) {
            timedOut[index] = endpoint->PendingHandle;
            endpoint->PendingHandle = NULL;
            endpoint->PendingPacket = NULL;
            endpoint->PendingDeadline100ns = 0U;
        }
    }
    KeReleaseSpinLock(&context->TransportLock, oldIrql);

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (timedOut[index] != NULL) {
            (void)VhfAsyncOperationComplete(
                timedOut[index], STATUS_IO_TIMEOUT);
        }
    }
    if (queueWork)
        WdfWorkItemEnqueue(context->EndpointWorkItem);
    /* This sweep is the telemetry page's 100 ms refresh cadence too. */
    AppleMtpTelemetrySync(context);
}

typedef struct _APPLE_MTP_GPIO_BINDING {
    const UCHAR *Name;
    size_t NameLength;
    USHORT InitUnknown;
    USHORT InitId;
    ULONG ConnectionIndex;
} APPLE_MTP_GPIO_BINDING;

static const UCHAR gAppleMtpAfeReset[] = "afe-reset";
static const UCHAR gAppleMtpStmReset[] = "stm-reset";
/*
 * Exact J414s binding joins: the INIT unknown/ID tokens are from the live
 * 13.5 MTP stream, while the names and physical connection ordinals are
 * pinned against t602x-j414-j416.dtsi. All fields must match before the
 * corresponding ACPI GPIO connection can be opened.
 */
static const APPLE_MTP_GPIO_BINDING gAppleMtpJ414sGpioBindings[] = {
    { gAppleMtpAfeReset, sizeof(gAppleMtpAfeReset) - 1U,
      1U, 0xa7U, 0U },
    { gAppleMtpStmReset, sizeof(gAppleMtpStmReset) - 1U,
      1U, 0xa8U, 1U }
};

static const APPLE_MTP_GPIO_BINDING *
AppleMtpFindGpioBinding(
    const APPLE_MTP_GPIO_REQUIREMENT *Requirement
    )
{
    ULONG index;

    if (Requirement == NULL || !Requirement->Present)
        return NULL;
    for (index = 0; index < RTL_NUMBER_OF(gAppleMtpJ414sGpioBindings);
         index++) {
        const APPLE_MTP_GPIO_BINDING *binding =
            &gAppleMtpJ414sGpioBindings[index];

        if (Requirement->Unknown == binding->InitUnknown &&
            Requirement->Id == binding->InitId &&
            Requirement->NameLength == binding->NameLength &&
            RtlCompareMemory(
                Requirement->Name, binding->Name,
                binding->NameLength) == binding->NameLength)
            return binding;
    }
    return NULL;
}

static NTSTATUS
AppleMtpOpenGpioTarget(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    PAPPLE_MTP_GPIO_INTERFACE GpioInterface
    )
{
    const APPLE_MTP_GPIO_BINDING *binding;
    PAPPLE_MTP_GPIO_CONNECTION connection;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    UNICODE_STRING path;
    WCHAR pathBuffer[RESOURCE_HUB_PATH_CHARS];
    NTSTATUS status;

    if (!GpioInterface->Requirement.Present)
        return STATUS_SUCCESS;
    if (GpioInterface->Target != NULL)
        return STATUS_SUCCESS;
    binding = AppleMtpFindGpioBinding(&GpioInterface->Requirement);
    if (binding == NULL || binding->ConnectionIndex >=
            APPLE_MTP_HID_GPIO_CONNECTION_COUNT)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    connection = &Context->GpioConnections[binding->ConnectionIndex];
    if (!connection->Present)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlZeroMemory(pathBuffer, sizeof(pathBuffer));
    path.Buffer = pathBuffer;
    path.Length = 0;
    path.MaximumLength = sizeof(pathBuffer);
    status = RESOURCE_HUB_CREATE_PATH_FROM_ID(
        &path, connection->IdLowPart, connection->IdHighPart);
    if (!NT_SUCCESS(status))
        return status;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Context->Device;
    status = WdfIoTargetCreate(
        Context->Device, &attributes, &GpioInterface->Target);
    if (!NT_SUCCESS(status))
        return status;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(
        &openParams, &path, GENERIC_WRITE);
    status = WdfIoTargetOpen(GpioInterface->Target, &openParams);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(GpioInterface->Target);
        GpioInterface->Target = NULL;
    }
    return status;
}

static NTSTATUS
AppleMtpWriteGpio(
    WDFIOTARGET Target,
    UCHAR Value
    )
{
    WDF_MEMORY_DESCRIPTOR input;
    WDF_MEMORY_DESCRIPTOR output;
    WDF_REQUEST_SEND_OPTIONS options;

    if (Target == NULL)
        return STATUS_DEVICE_NOT_READY;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&input, &Value, sizeof(Value));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&output, &Value, sizeof(Value));
    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options, WDF_REL_TIMEOUT_IN_SEC(1));
    return WdfIoTargetSendIoctlSynchronously(
        Target, NULL, IOCTL_GPIO_WRITE_PINS, &input, &output, &options,
        NULL);
}

static NTSTATUS
AppleMtpPulseGpio(
    PAPPLE_MTP_GPIO_INTERFACE GpioInterface
    )
{
    LARGE_INTEGER interval;
    NTSTATUS status;
    NTSTATUS releaseStatus;

    /*
     * J414s afe-reset and stm-reset are GPIO_ACTIVE_LOW.  GpioClx's raw
     * IOCTL_GPIO_WRITE_PINS payload carries the physical output level, so
     * assert with 0 and leave the line safely deasserted at 1.
     */
    status = AppleMtpWriteGpio(GpioInterface->Target, 0U);
    if (!NT_SUCCESS(status))
        return status;
    interval.QuadPart = APPLE_MTP_HID_GPIO_PULSE_100NS;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
    releaseStatus = AppleMtpWriteGpio(GpioInterface->Target, 1U);
    if (!NT_SUCCESS(releaseStatus)) {
        /* One bounded best-effort deassert before reporting failure. */
        (void)AppleMtpWriteGpio(GpioInterface->Target, 1U);
        return releaseStatus;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleMtpLoadTrackpadFirmware(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = Endpoint->Device;
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK ioStatus;
    FILE_STANDARD_INFORMATION standard;
    LARGE_INTEGER offset;
    HANDLE file = NULL;
    PUCHAR container = NULL;
    size_t payloadLength = 0;
    ULONG containerLength;
    NTSTATUS status;

    if (Endpoint->FirmwarePrepared)
        return STATUS_SUCCESS;
    if (context->FirmwareStaging.Base == NULL ||
        context->FirmwareStaging.Length == 0U ||
        context->FirmwareStaging.DeviceAddress.QuadPart <= 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    RtlInitUnicodeString(&path, APPLE_MTP_HID_FIRMWARE_PATH);
    InitializeObjectAttributes(
        &attributes, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
        NULL, NULL);
    status = ZwCreateFile(
        &file, GENERIC_READ | SYNCHRONIZE, &attributes, &ioStatus, NULL,
        FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0U);
    if (!NT_SUCCESS(status))
        goto Exit;
    status = ZwQueryInformationFile(
        file, &ioStatus, &standard, sizeof(standard),
        FileStandardInformation);
    if (!NT_SUCCESS(status))
        goto Exit;
    if (standard.EndOfFile.QuadPart <
            (LONGLONG)APPLE_MTP_FIRMWARE_HEADER_SIZE ||
        standard.EndOfFile.QuadPart >
            (LONGLONG)APPLE_MTP_FIRMWARE_MAX_CONTAINER_SIZE) {
        status = STATUS_INVALID_IMAGE_FORMAT;
        goto Exit;
    }
    containerLength = (ULONG)standard.EndOfFile.QuadPart;
    container = (PUCHAR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, containerLength, APPLE_MTP_HID_POOL_TAG);
    if (container == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }
    offset.QuadPart = 0;
    status = ZwReadFile(
        file, NULL, NULL, NULL, &ioStatus, container, containerLength,
        &offset, NULL);
    if (!NT_SUCCESS(status) || ioStatus.Information != containerLength) {
        if (NT_SUCCESS(status))
            status = STATUS_END_OF_FILE;
        goto Exit;
    }
    if (AppleMtpPrepareFirmwarePayload(
            container, containerLength, Endpoint->Interface,
            context->FirmwareStaging.Base,
            /* Window length minus the telemetry tail page. */
            context->FirmwareStagingCapacity, &payloadLength) !=
        AppleMtpBootstrapSuccess) {
        status = STATUS_INVALID_IMAGE_FORMAT;
        goto Exit;
    }
    KeMemoryBarrier();
    Endpoint->FirmwareLength = (ULONG)payloadLength;
    Endpoint->FirmwarePrepared = TRUE;
    status = STATUS_SUCCESS;

Exit:
    if (container != NULL)
        ExFreePoolWithTag(container, APPLE_MTP_HID_POOL_TAG);
    if (file != NULL)
        ZwClose(file);
    return status;
}

static void
AppleMtpServicePendingGpio(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    PAPPLE_MTP_GPIO_INTERFACE GpioInterface
    )
{
    PAPPLE_MTP_ENDPOINT endpoint;
    APPLE_MTP_GPIO_EVENT_VIEW event;
    UCHAR wire[APPLE_MTP_HID_GPIO_EVENT_SIZE];
    BOOLEAN pending;
    KIRQL oldIrql;
    NTSTATUS status;

    KeAcquireSpinLock(&Context->TransportLock, &oldIrql);
    pending = GpioInterface->EventPending;
    if (pending) {
        RtlCopyMemory(
            wire, GpioInterface->PendingWire,
            APPLE_MTP_HID_GPIO_EVENT_SIZE);
        GpioInterface->EventPending = FALSE;
    }
    KeReleaseSpinLock(&Context->TransportLock, oldIrql);
    if (!pending)
        return;

    event.Interface = wire[1];
    event.Gpio = wire[2];
    event.Command = wire[4];
    event.WireData = wire;
    event.WireLength = sizeof(wire);
    status = AppleMtpGpioRequirementMatches(
        &GpioInterface->Requirement, GpioInterface->Interface,
        &event) == AppleMtpBootstrapSuccess ?
        AppleMtpPulseGpio(GpioInterface) : STATUS_DEVICE_PROTOCOL_ERROR;
    AppleMtpSendGpioAck(
        Context, &event,
        NT_SUCCESS(status) ? 0U : APPLE_MTP_HID_GPIO_FAILURE);
    if (!NT_SUCCESS(status)) {
        GpioInterface->Invalid = TRUE;
        endpoint = AppleMtpFindEndpointByInterface(
            Context, GpioInterface->Interface);
        if (endpoint != NULL) {
            AppleMtpBootstrapFail(&endpoint->Bootstrap);
            /* Expect-never on J813: no GPIO traffic exists there. */
            AppleMtpTelemetryRecord(
                Context, endpoint->Interface,
                AppleMtpTelemetryKindFail,
                AppleMtpTelemetrySiteGpioService,
                (UCHAR)endpoint->Bootstrap.State, (ULONG)status, 0U);
        }
    }
}

static NTSTATUS
AppleMtpPrepareEndpointResources(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    PAPPLE_MTP_GPIO_INTERFACE gpioInterface =
        &Endpoint->Device->GpioInterfaces[Endpoint->Interface];
    NTSTATUS gpioStatus = STATUS_SUCCESS;
    NTSTATUS firmwareStatus = STATUS_SUCCESS;
    APPLE_MTP_BOOTSTRAP_STATUS status;

    if (Endpoint->Bootstrap.Gpio.Present) {
        if (!gpioInterface->Present || gpioInterface->Invalid)
            gpioStatus = STATUS_DEVICE_CONFIGURATION_ERROR;
        else
            gpioStatus = AppleMtpOpenGpioTarget(
                Endpoint->Device, gpioInterface);
    }
    if (Endpoint->Bootstrap.RequiresFirmware)
        firmwareStatus = AppleMtpLoadTrackpadFirmware(Endpoint);
    status = AppleMtpBootstrapResourcesReady(
        &Endpoint->Bootstrap, NT_SUCCESS(gpioStatus),
        NT_SUCCESS(firmwareStatus));
    if (status == AppleMtpBootstrapSuccess)
        return STATUS_SUCCESS;
    return !NT_SUCCESS(gpioStatus) ? gpioStatus : firmwareStatus;
}

/*
 * Give this endpoint's VHF child a function driver.
 *
 * Windows Setup's WinPE never runs PnP device installation.  The proof is that
 * X: is a fresh RAM disk every boot and setupapi.dev.log does not exist in a
 * running Setup, so not one install has even been attempted.  A VHF child
 * therefore arrives with HardwareID=HID_DEVICE_SYSTEM_VHF and no Service, and
 * sits at CM_PROB_NOT_CONFIGURED / 0xC0000494 STATUS_PNP_FUNCTION_DRIVER_REQUIRED
 * with a device stack of just "vhf" -- for good, however long it waits.  Two
 * cheaper fixes were built and measured against this exact image and neither
 * moved it: staging mshidkmdf into the driver store (nothing parses an INF),
 * and a CriticalDeviceDatabase binding on the compatible id (this WinPE ignores
 * CDDB, the same way it ignored the one for the parent).
 *
 * Writing the end state by hand is what works.  It cannot be done at image
 * build time: VHF contributes only the tail of the instance id (VhfInstanceId,
 * "MTP-01-2") and PnP prefixes a hash of the parent's instance path, so the
 * full id is not known until the child is reported and differs between J813
 * and a root-enumerated QEMU parent.  Hence: find the child by its suffix once
 * it exists, and seed the same three values the parent devnode gets.
 *
 * Deliberately a no-op when the child already has a Service.  On a full Windows
 * install PnP installs hidvhf.inf properly, and this must not fight it.
 */
/*
 * Publish a driver-visible counter into this device's own Device Parameters
 * key, where `reg query` can read it from a Shift+F10 shell.
 *
 * The MMIO telemetry page needs the staging window, which a root-enumerated
 * synthetic instance does not have, and KdPrintEx goes nowhere on this rig.
 * This is the only channel that works in a WinPE with no debugger attached.
 */
_IRQL_requires_(PASSIVE_LEVEL)
static VOID
AppleMtpPublishDeviceParameter(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    PCUNICODE_STRING Name,
    ULONG Value
    )
{
    WDFKEY key = NULL;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(
            Context->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE,
            WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    (void)WdfRegistryAssignULong(key, Name, Value);
    WdfRegistryClose(key);
}

/* How far AppleMtpSeedVhfChildDevnode got, published as AuroraSeedStage. */
typedef enum _APPLE_MTP_SEED_STAGE {
    AppleMtpSeedStageEntered = 1,
    AppleMtpSeedStageOpenedParent,
    AppleMtpSeedStageNoSuffixMatch,
    AppleMtpSeedStageChildOpenFailed,
    AppleMtpSeedStageAlreadyBound,
    AppleMtpSeedStageWrote
} APPLE_MTP_SEED_STAGE;

_IRQL_requires_(PASSIVE_LEVEL)
static VOID
AppleMtpPublishSeedDiagnostics(
    PAPPLE_MTP_DEVICE_CONTEXT Context,
    APPLE_MTP_SEED_STAGE Stage,
    ULONG Status
    )
{
    DECLARE_CONST_UNICODE_STRING(stageName, L"AuroraSeedStage");
    DECLARE_CONST_UNICODE_STRING(statusName, L"AuroraSeedStatus");

    if (Context == NULL)
        return;
    AppleMtpPublishDeviceParameter(Context, &stageName, (ULONG)Stage);
    AppleMtpPublishDeviceParameter(Context, &statusName, Status);
}

_IRQL_requires_(PASSIVE_LEVEL)
static BOOLEAN
AppleMtpSeedVhfChildDevnode(
    PAPPLE_MTP_ENDPOINT Endpoint
    )
{
    static const WCHAR childEnumPath[] =
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Enum\\VHF\\"
        L"HID_DEVICE_SYSTEM_VHF";
    static const WCHAR serviceValue[] = APPLE_MTP_HID_VHF_CHILD_SERVICE;
    static const WCHAR classGuidValue[] = APPLE_MTP_HID_HID_CLASS_GUID;
    /*
     * Longest observed child name is well inside these; PASSIVE_LEVEL stack.
     * Both are cast to structures holding 64-bit fields (KEY_BASIC_INFORMATION
     * starts with a LARGE_INTEGER), so they have to be aligned for one.
     */
    DECLSPEC_ALIGN(8) UCHAR nameBuffer[512];
    DECLSPEC_ALIGN(8) UCHAR valueBuffer[128];
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    HANDLE parentKey = NULL;
    BOOLEAN seeded = FALSE;
    BOOLEAN matched = FALSE;
    NTSTATUS openStatus;
    ULONG subkeyIndex;
    size_t suffixChars;

    suffixChars = wcslen(Endpoint->VhfInstanceId);
    if (suffixChars == 0U)
        return FALSE;
    AppleMtpPublishSeedDiagnostics(
        Endpoint->Device, AppleMtpSeedStageEntered, 0U);

    RtlInitUnicodeString(&path, childEnumPath);
    InitializeObjectAttributes(
        &attributes, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL,
        NULL);
    /* Absent until VHF's PDO has been reported; the caller simply retries. */
    openStatus = ZwOpenKey(&parentKey, KEY_READ, &attributes);
    AppleMtpPublishSeedDiagnostics(
        Endpoint->Device, AppleMtpSeedStageOpenedParent, (ULONG)openStatus);
    if (!NT_SUCCESS(openStatus))
        return FALSE;

    for (subkeyIndex = 0U; ; subkeyIndex++) {
        PKEY_BASIC_INFORMATION basic = (PKEY_BASIC_INFORMATION)nameBuffer;
        PKEY_VALUE_PARTIAL_INFORMATION partial =
            (PKEY_VALUE_PARTIAL_INFORMATION)valueBuffer;
        UNICODE_STRING childName;
        UNICODE_STRING suffix;
        UNICODE_STRING valueName;
        OBJECT_ATTRIBUTES childAttributes;
        HANDLE childKey = NULL;
        ULONG resultLength = 0U;
        ULONG nameChars;
        ULONG configFlags = 0U;

        if (!NT_SUCCESS(ZwEnumerateKey(
                parentKey, subkeyIndex, KeyBasicInformation, nameBuffer,
                sizeof(nameBuffer), &resultLength)))
            break;

        nameChars = basic->NameLength / sizeof(WCHAR);
        if (nameChars < suffixChars)
            continue;
        /* The child is "<pnp prefix>&<our VhfInstanceId>"; match the tail. */
        childName.Buffer = &basic->Name[nameChars - suffixChars];
        childName.Length = (USHORT)(suffixChars * sizeof(WCHAR));
        childName.MaximumLength = childName.Length;
        RtlInitUnicodeString(&suffix, Endpoint->VhfInstanceId);
        if (RtlCompareUnicodeString(&childName, &suffix, TRUE) != 0)
            continue;
        matched = TRUE;

        childName.Buffer = basic->Name;
        childName.Length = (USHORT)basic->NameLength;
        childName.MaximumLength = childName.Length;
        InitializeObjectAttributes(
            &childAttributes, &childName,
            OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, parentKey, NULL);
        openStatus = ZwOpenKey(
            &childKey, KEY_QUERY_VALUE | KEY_SET_VALUE, &childAttributes);
        if (!NT_SUCCESS(openStatus)) {
            AppleMtpPublishSeedDiagnostics(
                Endpoint->Device, AppleMtpSeedStageChildOpenFailed,
                (ULONG)openStatus);
            continue;
        }

        RtlInitUnicodeString(&valueName, L"Service");
        if (NT_SUCCESS(ZwQueryValueKey(
                childKey, &valueName, KeyValuePartialInformation, valueBuffer,
                sizeof(valueBuffer), &resultLength)) &&
            partial->DataLength > sizeof(WCHAR)) {
            /* Somebody installed it properly; leave the stack alone. */
            ZwClose(childKey);
            seeded = FALSE;
            Endpoint->VhfChildSeeded = TRUE;
            AppleMtpPublishSeedDiagnostics(
                Endpoint->Device, AppleMtpSeedStageAlreadyBound, 0U);
            break;
        }

        openStatus = ZwSetValueKey(
            childKey, &valueName, 0U, REG_SZ, (PVOID)serviceValue,
            (ULONG)sizeof(serviceValue));
        AppleMtpPublishSeedDiagnostics(
            Endpoint->Device, AppleMtpSeedStageWrote, (ULONG)openStatus);
        if (NT_SUCCESS(openStatus)) {
            RtlInitUnicodeString(&valueName, L"ClassGUID");
            (void)ZwSetValueKey(
                childKey, &valueName, 0U, REG_SZ, (PVOID)classGuidValue,
                (ULONG)sizeof(classGuidValue));
            RtlInitUnicodeString(&valueName, L"ConfigFlags");
            (void)ZwSetValueKey(
                childKey, &valueName, 0U, REG_DWORD, &configFlags,
                (ULONG)sizeof(configFlags));
            seeded = TRUE;
            Endpoint->VhfChildSeeded = TRUE;
        }
        ZwClose(childKey);
        break;
    }

    ZwClose(parentKey);
    if (!matched)
        AppleMtpPublishSeedDiagnostics(
            Endpoint->Device, AppleMtpSeedStageNoSuffixMatch, subkeyIndex);
    return seeded;
}

VOID
AppleMtpEvtEndpointWorkItem(
    WDFWORKITEM WorkItem
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(device);
    ULONG index;

    context->WorkItemPasses++;

    /*
     * Seeding runs before the bootstrap loop below, which skips any endpoint
     * that already holds a VHF handle.  The child devnode appears some time
     * after VhfStart returns, so this is retried on later passes; the 100 ms
     * operation sweep keeps enqueueing us until every child is seeded.
     */
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];

        /*
         * Published only while a child is still unbound, which is a handful of
         * passes at startup.  Everything here is a registry write, so it must
         * never run on the steady-state path.
         */
        DECLARE_CONST_UNICODE_STRING(passName, L"AuroraSeedPasses");

        if (endpoint->Vhf == NULL || endpoint->VhfChildSeeded)
            continue;
        AppleMtpPublishDeviceParameter(
            context, &passName, context->WorkItemPasses);
        if (AppleMtpSeedVhfChildDevnode(endpoint)) {
            context->VhfChildrenSeeded++;
            /*
             * PnP looks for a function driver once, when a child is first
             * reported, and does not revisit a devnode that already came up
             * unconfigured -- measured: IoInvalidateDeviceRelations on our own
             * PDO leaves it at CM_PROB_NOT_CONFIGURED.  So re-report it.  The
             * teardown here plus the bootstrap loop below is the same
             * remove-and-re-enumerate that `pnputil /restart-device` performs,
             * and the child comes back onto an Enum key that now names a
             * service.  VhfChildSeeded is already set, so this happens once.
             *
             * The instance id is unchanged across the cycle, which is what
             * makes the seeded key apply to the new PDO.
             */
            VhfDelete(endpoint->Vhf, TRUE);
            endpoint->Vhf = NULL;
            InterlockedExchange(&endpoint->VhfCreateStarted, 0);
            AppleMtpTelemetryRecord(
                context, endpoint->Interface,
                AppleMtpTelemetryKindVhfCreate,
                AppleMtpTelemetrySiteVhfChildSeed,
                (UCHAR)endpoint->Bootstrap.State, 0U, endpoint->Kind);
            MTP_LOG(DPFLTR_INFO_LEVEL,
                    "interface=%u kind=%u seeded VHF child devnode\n",
                    endpoint->Interface, endpoint->Kind);
        }
    }

    for (index = 1U; index < APPLE_MTP_MAX_INTERFACES; index++) {
        PAPPLE_MTP_GPIO_INTERFACE gpioInterface =
            &context->GpioInterfaces[index];

        if (!gpioInterface->Present || gpioInterface->Invalid ||
            !gpioInterface->Requirement.Present)
            continue;
        if (gpioInterface->Target == NULL)
            (void)AppleMtpOpenGpioTarget(context, gpioInterface);
        AppleMtpServicePendingGpio(context, gpioInterface);
    }

    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[index];
        APPLE_MTP_BOOTSTRAP_COMMAND command;
        VHF_CONFIG config;
        NTSTATUS status;

        if (!endpoint->Present || !endpoint->DescriptorComplete)
            continue;

        /*
         * Upstream enables STM first and defers every HID interface until
         * STM reports READY.  STM supplies global device identity and is the
         * firmware's ordering barrier even though Windows does not expose it
         * as a VHF child.
         */
        if (endpoint->Kind != AppleMtpHidControl &&
            InterlockedCompareExchange(&context->StmReady, 0, 0) == 0)
            continue;

        if (endpoint->Bootstrap.State ==
            AppleMtpBootstrapNeedResources) {
            status = AppleMtpPrepareEndpointResources(endpoint);
            if (!NT_SUCCESS(status)) {
                endpoint->CreatePending = FALSE;
                AppleMtpTelemetryRecord(
                    context, endpoint->Interface,
                    AppleMtpTelemetryKindResourceFail,
                    AppleMtpTelemetrySiteResources,
                    (UCHAR)endpoint->Bootstrap.State, (ULONG)status, 0U);
                MTP_LOG(DPFLTR_ERROR_LEVEL,
                        "interface=%u resources status=%08lx; endpoint disabled\n",
                        endpoint->Interface, status);
                continue;
            }
        }

        if (endpoint->Bootstrap.State == AppleMtpBootstrapFailed) {
            endpoint->CreatePending = FALSE;
            continue;
        }

        command = AppleMtpBootstrapNextCommand(&endpoint->Bootstrap);
        if (command != AppleMtpBootstrapCommandNone) {
            status = AppleMtpSendBootstrapCommand(endpoint, command);
            if (status == STATUS_DEVICE_BUSY)
                continue;
            if (status == STATUS_DEVICE_NOT_READY) {
                /*
                 * Mid power transition (Active == 0).  Nothing was sent and
                 * the state is still NeedX; D0Entry re-enqueues this work
                 * item, so try again then instead of failing the endpoint.
                 */
                AppleMtpTelemetryRecord(
                    context, endpoint->Interface,
                    AppleMtpTelemetryKindSendFail,
                    AppleMtpTelemetrySiteSendNotReady,
                    (UCHAR)endpoint->Bootstrap.State, (ULONG)status,
                    command);
                continue;
            }
            if (!NT_SUCCESS(status)) {
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
                endpoint->CreatePending = FALSE;
                AppleMtpTelemetryRecord(
                    context, endpoint->Interface,
                    AppleMtpTelemetryKindFail,
                    AppleMtpTelemetrySiteSendFail,
                    (UCHAR)endpoint->Bootstrap.State, (ULONG)status,
                    command);
            } else {
                AppleMtpTelemetryRecord(
                    context, endpoint->Interface,
                    AppleMtpTelemetryKindCmdSent,
                    AppleMtpTelemetrySiteSendCmd,
                    (UCHAR)endpoint->Bootstrap.State, (ULONG)status,
                    command);
            }
            MTP_LOG(NT_SUCCESS(status) ?
                        DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                    "interface=%u bootstrap-command=%u status=%08lx\n",
                    endpoint->Interface, command, status);
            /* One COMM transaction per pass. Its ACK queues the next pass. */
            return;
        }
        if (endpoint->Bootstrap.State != AppleMtpBootstrapReady ||
            endpoint->Vhf != NULL)
            continue;

        if (endpoint->Kind == AppleMtpHidControl) {
            if (endpoint->Ready && InterlockedCompareExchange(
                    &context->StmReady, 1, 0) == 0) {
                AppleMtpTelemetryRecord(
                    context, endpoint->Interface,
                    AppleMtpTelemetryKindStmReady,
                    AppleMtpTelemetrySiteStmLatch,
                    (UCHAR)endpoint->Bootstrap.State, 0U, 0U);
                WdfWorkItemEnqueue(context->EndpointWorkItem);
            }
            continue;
        }

        if (endpoint->Kind == AppleMtpHidMultiTouch &&
            !endpoint->PrecisionDimensionsComplete) {
            if (endpoint->PrecisionDimensionsPending)
                continue;
            status = AppleMtpSendPrecisionDimensionsQuery(endpoint);
            if (status == STATUS_DEVICE_BUSY)
                continue;
            if (NT_SUCCESS(status)) {
                MTP_LOG(DPFLTR_INFO_LEVEL,
                        "interface=%u requested sensor dimensions\n",
                        endpoint->Interface);
                return;
            }
            endpoint->PrecisionDimensionsComplete = TRUE;
            MTP_LOG(DPFLTR_ERROR_LEVEL,
                    "interface=%u sensor dimension query status=%08lx; using fallback\n",
                    endpoint->Interface, status);
        }

        if (endpoint->Kind == AppleMtpHidMultiTouch) {
            size_t precisionDescriptorLength;

            if (AppleTrackpadPrecisionBuildDescriptor(
                    &endpoint->Precision, endpoint->Descriptor,
                    sizeof(endpoint->Descriptor),
                    &precisionDescriptorLength) !=
                AppleTrackpadPrecisionSuccess ||
                precisionDescriptorLength > UINT16_MAX) {
                AppleMtpBootstrapFail(&endpoint->Bootstrap);
                endpoint->CreatePending = FALSE;
                AppleMtpTelemetryRecord(
                    context, endpoint->Interface,
                    AppleMtpTelemetryKindFail,
                    AppleMtpTelemetrySitePrecisionRebuild,
                    (UCHAR)endpoint->Bootstrap.State, 0U, 0U);
                continue;
            }
            endpoint->DescriptorLength =
                (USHORT)precisionDescriptorLength;
        }

        endpoint->CreatePending = FALSE;
        /*
         * VhfCreate reports its PDO asynchronously.  Never ask VHF to
         * create the same endpoint again during one prepare/release cycle,
         * even if another queued work-item pass runs before PnP settles or
         * a failed start leaves the handle unavailable.  Retrying a
         * half-created PDO with the same instance ID bugchecks PnP with
         * 0xCA/1 instead of producing a recoverable endpoint failure.
         */
        if (InterlockedCompareExchange(
                &endpoint->VhfCreateStarted, 1, 0) != 0) {
            MTP_LOG(DPFLTR_ERROR_LEVEL,
                    "interface=%u kind=%u duplicate VHF create suppressed\n",
                    endpoint->Interface, endpoint->Kind);
            continue;
        }
        VHF_CONFIG_INIT(
            &config, WdfDeviceWdmGetDeviceObject(context->Device),
            endpoint->DescriptorLength, endpoint->Descriptor);
        config.VhfClientContext = endpoint;
        /* VHF's byte count includes the terminating UTF-16 NUL. */
        config.InstanceIDLength = (USHORT)sizeof(endpoint->VhfInstanceId);
        config.InstanceID = endpoint->VhfInstanceId;
        /*
         * EvtVhfReadyForNextReadReport is deliberately NOT registered.
         *
         * Registering it is not passive instrumentation: it opts the device
         * into VHF's flow-controlled mode, where the client must wait for the
         * callback before each VhfReadReportSubmit.  Measured on J813 with it
         * registered and the submit path unchanged, exactly one report per
         * endpoint was accepted and the next 739 were rejected.
         *
         * Honouring the contract properly -- one pending report per endpoint,
         * latest-wins, submitted from the callback -- is the right end state,
         * but it is a behaviour change and must not ride along with an
         * unrelated fix.  VhfUpstreamCalls and PrecisionInputMode still show
         * whether anything upstream is bound.
         */
        config.EvtVhfAsyncOperationGetFeature = AppleMtpEvtVhfGetFeature;
        config.EvtVhfAsyncOperationSetFeature = AppleMtpEvtVhfSetFeature;
        config.EvtVhfAsyncOperationWriteReport = AppleMtpEvtVhfWriteReport;
        status = VhfCreate(&config, &endpoint->Vhf);
        if (NT_SUCCESS(status))
            status = VhfStart(endpoint->Vhf);
        if (!NT_SUCCESS(status) && endpoint->Vhf != NULL) {
            VhfDelete(endpoint->Vhf, TRUE);
            endpoint->Vhf = NULL;
        }
        AppleMtpTelemetryRecord(
            context, endpoint->Interface,
            AppleMtpTelemetryKindVhfCreate, AppleMtpTelemetrySiteVhfCreate,
            (UCHAR)endpoint->Bootstrap.State, (ULONG)status,
            endpoint->Kind);
        MTP_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                "interface=%u kind=%u descriptor=%u vhf=%08lx\n",
                endpoint->Interface, endpoint->Kind,
                endpoint->DescriptorLength, status);
    }
}


/*
 * The J813 keyboard's REAL HID report descriptor, captured from the device over
 * MTP on bare m1n1 (mtp_cbor.log, interface 2/keyboard).  189 bytes, which is
 * exactly the desclen the live Windows telemetry reports, so this is the
 * deployed descriptor and not a reconstruction.
 *
 * Report ID 1 input is 1 modifier byte + 1 reserved + 6 key slots + 1 consumer
 * bit + 7 vendor bits = 9 data bytes, so 10 bytes on the wire including the ID.
 * That matches the captured reports (01 00 00 2c 00 ... = Space) exactly.
 *
 * Synthetic mode uses it to test the keyboard collection end to end, which the
 * trackpad-only synthetic endpoint never could.
 */
static const UCHAR gAppleMtpSyntheticKeyboardDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xe0,
    0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01, 0x05, 0x08,
    0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19,
    0x00, 0x29, 0xff, 0x81, 0x00, 0x05, 0x0c, 0x75, 0x01, 0x95, 0x01, 0x09,
    0xb8, 0x15, 0x00, 0x25, 0x01, 0x81, 0x02, 0x05, 0xff, 0x09, 0x03, 0x75,
    0x07, 0x95, 0x01, 0x81, 0x02, 0xc0, 0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,
    0x85, 0x52, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x09, 0xcd,
    0x81, 0x02, 0x09, 0xb3, 0x81, 0x02, 0x09, 0xb4, 0x81, 0x02, 0x09, 0xb5,
    0x81, 0x02, 0x09, 0xb6, 0x81, 0x02, 0x81, 0x01, 0x81, 0x01, 0x81, 0x01,
    0x85, 0x09, 0x15, 0x00, 0x25, 0x01, 0x75, 0x08, 0x95, 0x01, 0x06, 0x01,
    0xff, 0x09, 0x0b, 0xb1, 0x02, 0x75, 0x08, 0x95, 0x02, 0xb1, 0x01, 0xc0,
    0x06, 0x00, 0xff, 0x09, 0x06, 0xa1, 0x01, 0x06, 0x00, 0xff, 0x09, 0x06,
    0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x95, 0x40, 0x85, 0x3f, 0x81,
    0x22, 0x76, 0x00, 0x40, 0x95, 0x02, 0xb1, 0x01, 0xc0,
};

NTSTATUS
AppleMtpEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    ULONG memoryIndex = 0;
    ULONG gpioCount = 0;
    ULONG interruptCount = 0;
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG rawCount = WdfCmResourceListGetCount(ResourcesRaw);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    /*
     * A root-enumerated instance brings no resources at all.  Stand the VHF
     * side up on its own so the Windows half can be exercised where a virtual
     * mouse is available; see SyntheticMode in the device context.
     */
    if (count == 0U && rawCount == 0U) {
        PAPPLE_MTP_ENDPOINT endpoint = &context->Endpoints[0];
        size_t descriptorLength = 0;

        context->SyntheticMode = TRUE;
        context->FirmwareStagingCapacity = 0U;
        context->TelemetryPage = NULL;
        /*
         * Latch the STM barrier by hand.  The endpoint work item defers every
         * non-Control endpoint until a Control endpoint reaches Ready and sets
         * StmReady; synthetic mode stands up a MultiTouch endpoint alone, so
         * without this the loop skips it on every pass and VhfCreate is never
         * reached.  There is no STM here and nothing to order against.
         */
        InterlockedExchange(&context->StmReady, 1);
        endpoint->Device = context;
        endpoint->Kind = AppleMtpHidMultiTouch;
        endpoint->Interface = 1U;
        endpoint->Present = TRUE;
        AppleMtpInitializeVhfInstanceId(endpoint);
        AppleTrackpadPrecisionReset(&endpoint->Precision);
        if (AppleTrackpadPrecisionBuildDescriptor(
                &endpoint->Precision, endpoint->Descriptor,
                sizeof(endpoint->Descriptor), &descriptorLength) !=
            AppleTrackpadPrecisionSuccess ||
            descriptorLength > UINT16_MAX)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        endpoint->DescriptorLength = (USHORT)descriptorLength;
        endpoint->DescriptorComplete = TRUE;
        endpoint->Ready = TRUE;
        endpoint->CreatePending = TRUE;
        /* Nothing can answer a dimensions query here; use the fallbacks. */
        endpoint->PrecisionDimensionsComplete = TRUE;
        endpoint->Bootstrap.State = AppleMtpBootstrapReady;

        /*
         * Second endpoint: the real keyboard, with the device's own captured
         * descriptor.  The trackpad endpoint alone could never test the
         * keyboard collection, and the keyboard is the cleaner J813 failure --
         * its path has no Precision/PTP logic at all, yet 14 reports were
         * submitted with kbdhid Started and nothing appeared on screen.
         */
        if (APPLE_MTP_HID_SYNTHETIC_KEYBOARD_ENDPOINT) {
            PAPPLE_MTP_ENDPOINT kbd = &context->Endpoints[1];

            kbd->Device = context;
            kbd->Kind = AppleMtpHidKeyboard;
            kbd->Interface = 2U;
            kbd->Present = TRUE;
            AppleMtpInitializeVhfInstanceId(kbd);
            RtlCopyMemory(kbd->Descriptor,
                          gAppleMtpSyntheticKeyboardDescriptor,
                          sizeof(gAppleMtpSyntheticKeyboardDescriptor));
            kbd->DescriptorLength =
                (USHORT)sizeof(gAppleMtpSyntheticKeyboardDescriptor);
            kbd->DescriptorComplete = TRUE;
            kbd->UsesReportIds = 1;
            kbd->Ready = TRUE;
            kbd->CreatePending = TRUE;
            kbd->Bootstrap.State = AppleMtpBootstrapReady;
        }

        WdfWorkItemEnqueue(context->EndpointWorkItem);
        return STATUS_SUCCESS;
    }

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDescriptor = index < rawCount ?
            WdfCmResourceListGetDescriptor(ResourcesRaw, index) : NULL;
        APPLE_MTP_MMIO *target;

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptCount++;
            continue;
        }
        if (descriptor->Type == CmResourceTypeConnection &&
            descriptor->u.Connection.Class ==
                CM_RESOURCE_CONNECTION_CLASS_GPIO &&
            descriptor->u.Connection.Type ==
                CM_RESOURCE_CONNECTION_TYPE_GPIO_IO) {
            if (gpioCount >= APPLE_MTP_HID_GPIO_CONNECTION_COUNT) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto Exit;
            }
            context->GpioConnections[gpioCount].Present = TRUE;
            context->GpioConnections[gpioCount].IdLowPart =
                descriptor->u.Connection.IdLowPart;
            context->GpioConnections[gpioCount].IdHighPart =
                descriptor->u.Connection.IdHighPart;
            gpioCount++;
            continue;
        }
        if (descriptor->Type != CmResourceTypeMemory)
            continue;
        if (memoryIndex == 0U)
            target = &context->Irq;
        else if (memoryIndex == 1U)
            target = &context->Config;
        else if (memoryIndex == 2U)
            target = &context->Data;
        else if (memoryIndex == 3U)
            target = &context->FirmwareStaging;
        else {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }
        if (rawDescriptor != NULL &&
            rawDescriptor->Type != CmResourceTypeMemory)
            rawDescriptor = NULL;
        status = AppleMtpMapResource(
            target, descriptor, rawDescriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
        memoryIndex++;
    }
    if ((memoryIndex != 3U && memoryIndex != 4U) ||
        interruptCount != 1U ||
        context->Irq.Length < 8U || context->Config.Length < 8U ||
        context->Data.Length < 0x30U ||
        (memoryIndex == 4U &&
         (context->FirmwareStaging.Length == 0U ||
          context->FirmwareStaging.DeviceAddress.QuadPart <= 0))) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }
    /*
     * Claim the staging-window tail as the telemetry page (layout and
     * rationale in AppleMtpTelemetry.h).  The firmware copy is bounded by
     * FirmwareStagingCapacity, so payload and page can never overlap; a
     * 3-window config simply leaves telemetry off and every writer
     * NULL-checks.
     */
    context->FirmwareStagingCapacity = context->FirmwareStaging.Length;
    context->TelemetryPage = NULL;
    if (context->FirmwareStaging.Base != NULL &&
        context->FirmwareStaging.Length >=
            2U * APPLE_MTP_TELEMETRY_PAGE_SIZE) {
        context->FirmwareStagingCapacity =
            context->FirmwareStaging.Length -
            APPLE_MTP_TELEMETRY_PAGE_SIZE;
        context->TelemetryPage = (APPLE_MTP_TELEMETRY_PAGE *)
            (context->FirmwareStaging.Base +
             context->FirmwareStagingCapacity);
        AppleMtpTelemetryInit(context);
    }
    return STATUS_SUCCESS;

Exit:
    RtlZeroMemory(
        context->GpioConnections, sizeof(context->GpioConnections));
    InterlockedExchange(&context->StmReady, 0);
    context->TelemetryPage = NULL;
    AppleMtpUnmapResource(&context->FirmwareStaging);
    AppleMtpUnmapResource(&context->Data);
    AppleMtpUnmapResource(&context->Config);
    AppleMtpUnmapResource(&context->Irq);
    return status;
}

NTSTATUS
AppleMtpEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    ULONG index;

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    (void)WdfTimerStop(context->OperationTimer, TRUE);
    (void)WdfTimerStop(context->PrecisionDimensionsTimer, TRUE);
    WdfWorkItemFlush(context->EndpointWorkItem);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (context->Endpoints[index].Vhf != NULL) {
            VhfDelete(context->Endpoints[index].Vhf, TRUE);
            context->Endpoints[index].Vhf = NULL;
        }
        InterlockedExchange(
            &context->Endpoints[index].VhfCreateStarted, 0);
        /* The next VhfStart reports a fresh devnode; seed it again. */
        context->Endpoints[index].VhfChildSeeded = FALSE;
    }
    for (index = 1U; index < APPLE_MTP_MAX_INTERFACES; index++) {
        if (context->GpioInterfaces[index].Target != NULL) {
            WdfIoTargetClose(context->GpioInterfaces[index].Target);
            WdfObjectDelete(context->GpioInterfaces[index].Target);
            context->GpioInterfaces[index].Target = NULL;
        }
    }
    RtlZeroMemory(
        context->GpioConnections, sizeof(context->GpioConnections));
    InterlockedExchange(&context->StmReady, 0);
    context->TelemetryPage = NULL;
    AppleMtpUnmapResource(&context->FirmwareStaging);
    AppleMtpUnmapResource(&context->Data);
    AppleMtpUnmapResource(&context->Config);
    AppleMtpUnmapResource(&context->Irq);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMtpEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    uint32_t txBit;
    uint32_t rxBit;
    uint32_t mask;

    UNREFERENCED_PARAMETER(PreviousState);
    AppleMtpStreamReset(&context->Stream);
    /*
     * Synthetic mode has no MMIO windows, so every register access below would
     * dereference NULL.  A root-enumerated instance also starts during boot,
     * which is early enough that the fault takes the machine down before
     * anything can paint a bugcheck screen.
     */
    if (context->SyntheticMode) {
        InterlockedExchange(&context->Active, 1);
        context->D0EntryCount++;
        WdfTimerStart(context->OperationTimer,
                      WDF_REL_TIMEOUT_IN_MS(APPLE_MTP_HID_WATCHDOG_PERIOD_MS));
        return STATUS_SUCCESS;
    }
    if (AppleDockChannelIrqBits(
            APPLE_MTP_HID_DOCKCHANNEL_INDEX, &txBit, &rxBit) !=
        AppleDockChannelSuccess)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    mask = AppleMtpReadRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
    if (AppleDockChannelUpdateIrqMask(
            mask, APPLE_MTP_HID_DOCKCHANNEL_INDEX, 0, 1, &mask) !=
        AppleDockChannelSuccess)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_FLAG_OFFSET, txBit | rxBit);
    AppleMtpWriteRegister(
        &context->Config, APPLE_DOCKCHANNEL_CONFIG_RX_THRESH, 1U);
    InterlockedExchange(&context->Active, 1);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask);
    WdfTimerStart(
        context->OperationTimer,
        WDF_REL_TIMEOUT_IN_MS(APPLE_MTP_HID_WATCHDOG_PERIOD_MS));
    context->D0EntryCount++;
    AppleMtpTelemetryRecord(
        context, 0xFFU, AppleMtpTelemetryKindD0Entry,
        AppleMtpTelemetrySiteD0Entry, 0U, 0U, context->D0EntryCount);
    AppleMtpTelemetrySync(context);
    WdfWorkItemEnqueue(context->EndpointWorkItem);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMtpEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_MTP_DEVICE_CONTEXT context = AppleMtpGetDeviceContext(Device);
    VHFOPERATIONHANDLE cancelled[APPLE_MTP_HID_ENDPOINT_COUNT] = { NULL };
    uint32_t mask;
    KIRQL oldIrql;
    ULONG index;

    UNREFERENCED_PARAMETER(TargetState);
    InterlockedExchange(&context->Active, 0);
    (void)WdfTimerStop(context->OperationTimer, TRUE);
    (void)WdfTimerStop(context->PrecisionDimensionsTimer, TRUE);
    mask = AppleMtpReadRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET);
    (void)AppleDockChannelUpdateIrqMask(
        mask, APPLE_MTP_HID_DOCKCHANNEL_INDEX, 0, 0, &mask);
    AppleMtpWriteRegister(
        &context->Irq, APPLE_DOCKCHANNEL_IRQ_MASK_OFFSET, mask);
    WdfWorkItemFlush(context->EndpointWorkItem);

    KeAcquireSpinLock(&context->TransportLock, &oldIrql);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        cancelled[index] = context->Endpoints[index].PendingHandle;
        context->Endpoints[index].PendingHandle = NULL;
        context->Endpoints[index].PendingPacket = NULL;
        context->Endpoints[index].PendingDeadline100ns = 0U;
        context->Endpoints[index].PrecisionDimensionsPending = FALSE;
        if (context->Endpoints[index].BootstrapPendingCommand !=
            AppleMtpBootstrapCommandNone) {
            APPLE_MTP_BOOTSTRAP_STATUS bootstrapStatus;

            context->Endpoints[index].BootstrapPendingCommand =
                AppleMtpBootstrapCommandNone;
            context->Endpoints[index].BootstrapPendingSequence = 0U;
            context->Endpoints[index].BootstrapPendingReportId = 0U;
            context->Endpoints[index].BootstrapDeadline100ns = 0U;
            /*
             * The device is untouched; only the transaction was abandoned
             * by the power-down.  Rewind so D0Entry's work-item enqueue
             * resumes the sequence instead of poisoning the endpoint for
             * the rest of the prepare/release cycle.
             */
            bootstrapStatus = AppleMtpBootstrapRewind(
                &context->Endpoints[index].Bootstrap);
            AppleMtpTelemetryRecord(
                context, context->Endpoints[index].Interface,
                bootstrapStatus == AppleMtpBootstrapSuccess ?
                    AppleMtpTelemetryKindRewind :
                    AppleMtpTelemetryKindFail,
                AppleMtpTelemetrySiteD0ExitRewind,
                (UCHAR)context->Endpoints[index].Bootstrap.State, 0U,
                context->Endpoints[index].Bootstrap.Attempts);
        }
    }
    KeReleaseSpinLock(&context->TransportLock, oldIrql);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++) {
        if (cancelled[index] != NULL) {
            (void)VhfAsyncOperationComplete(
                cancelled[index], STATUS_DEVICE_NOT_READY);
        }
    }
    context->D0ExitCount++;
    AppleMtpTelemetryRecord(
        context, 0xFFU, AppleMtpTelemetryKindD0Exit,
        AppleMtpTelemetrySiteD0Exit, 0U, 0U, context->D0ExitCount);
    AppleMtpTelemetrySync(context);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleMtpEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_INTERRUPT_CONFIG interruptConfig;
    WDF_WORKITEM_CONFIG workItemConfig;
    WDF_TIMER_CONFIG timerConfig;
    WDFDEVICE device;
    PAPPLE_MTP_DEVICE_CONTEXT context;
    ULONG index;
    NTSTATUS status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleMtpEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleMtpEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleMtpEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleMtpEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
        &attributes, APPLE_MTP_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;
    context = AppleMtpGetDeviceContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;
    AppleMtpLoadSettings(Driver, context);
    KeInitializeSpinLock(&context->TransportLock);
    for (index = 0; index < APPLE_MTP_HID_ENDPOINT_COUNT; index++)
        context->Endpoints[index].Device = context;

    WDF_WORKITEM_CONFIG_INIT(
        &workItemConfig, AppleMtpEvtEndpointWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfWorkItemCreate(
        &workItemConfig, &attributes, &context->EndpointWorkItem);
    if (!NT_SUCCESS(status))
        return status;

    WDF_TIMER_CONFIG_INIT(
        &timerConfig, AppleMtpEvtPrecisionDimensionsTimeout);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfTimerCreate(
        &timerConfig, &attributes, &context->PrecisionDimensionsTimer);
    if (!NT_SUCCESS(status))
        return status;

    WDF_TIMER_CONFIG_INIT_PERIODIC(
        &timerConfig, AppleMtpEvtOperationTimeout,
        APPLE_MTP_HID_WATCHDOG_PERIOD_MS);
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = device;
    status = WdfTimerCreate(
        &timerConfig, &attributes, &context->OperationTimer);
    if (!NT_SUCCESS(status))
        return status;

    WDF_INTERRUPT_CONFIG_INIT(
        &interruptConfig, AppleMtpEvtInterruptIsr,
        AppleMtpEvtInterruptDpc);
    return WdfInterruptCreate(
        device, &interruptConfig, WDF_NO_OBJECT_ATTRIBUTES,
        &context->Interrupt);
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleMtpEvtDeviceAdd);
    return WdfDriverCreate(
        DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config,
        WDF_NO_HANDLE);
}
