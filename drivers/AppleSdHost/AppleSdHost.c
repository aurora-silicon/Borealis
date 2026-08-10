/* SPDX-License-Identifier: MIT
 *
 * AppleSdHost -- an sdport.sys miniport for the Genesys Logic GL9755 on the
 * J414s (MacBook Pro 14" M2 Pro, Apple T6020).
 *
 * WHY A MINIPORT AND NOT A FILTER OVER sdbus.sys
 * ==============================================
 *
 * The inbox stack binds this device by class code (PCI\CC_080501 -> sdbus.sys)
 * and cannot drive it.  Two independent reasons, each sufficient on its own,
 * and neither fixable from outside sdbus:
 *
 *   1. SUB-WORD READS.  The GL9755 answers 16- and 8-bit reads of its BAR with
 *      all-ones.  sdbus polls SOFTWARE_RESET (0x2F) as a byte and
 *      CLOCK_CONTROL (0x2C) as a halfword, so the reset bits never appear to
 *      clear and its 100-iteration loop exhausts into STATUS_DEVICE_NOT_READY.
 *      That is the measured 0xC00000A3 on this devnode.
 *
 *      sdbus already contains the fix.  Its byte reader (.text+0x3050) and
 *      halfword reader (.text+0x3158) both branch on bit 22 of the host flags
 *      word at devext+0x20 into `and reg,#0xfffc` / 32-bit `ldr` / `lsr` /
 *      `uxtb|uxth` -- the identical arithmetic to Linux's sdhci_gli_readb and
 *      sdhci_gli_readw.  Its halfword writer (.text+0x31d0) branches into a
 *      dword read-modify-write with a per-dword write-1-to-clear mask table at
 *      0x140037500.  Bit 22 is set at exactly two sites, VA 0x14001f27c and
 *      0x14001f2ac, reached when the `CompatType` value on the devnode reads 5
 *      or 4 respectively.
 *
 *      It is unreachable for us.  That whole quirk block sits behind a memcmp
 *      at VA 0x14001f1c8 requiring
 *      IoGetDeviceProperty(DevicePropertyBusTypeGuid) == GUID_BUS_TYPE_ACPI
 *      (the constant at 0x140035080).  Our reader is PCI-enumerated, so its
 *      bus-type GUID is GUID_BUS_TYPE_PCI (0x140035060) and the CompatType
 *      dispatch is never executed.  There is no registry value, INF directive
 *      or filter that can turn bit 22 on for a PCI devnode.
 *
 *   2. MSI NEVER DELIVERS ON THIS PLATFORM.  sdbus is interrupt-driven with no
 *      polled completion path for this bus type, so even a corrected read path
 *      would leave every command waiting on an interrupt that never arrives.
 *
 * So the device needs its own function driver.  sdport.sys is the cheapest
 * correct shape for one: it is present in the target image, it imports only
 * ntoskrnl and HAL (verified -- it is NOT a KMDF client, so this miniport
 * needs no WDF binding), it supports PCI-enumerated controllers natively
 * (SDPORT_BUS_TYPE has SdBusTypePci and SDPORT_PCI_CONFIG_INFO carries the
 * IDs), and it leaves ONE HUNDRED PERCENT of register access to the miniport.
 * That is precisely where both defects live, so this is the smallest surface
 * on which both can be fixed at once.  sdport keeps the SD protocol, the child
 * PDO enumeration that inbox sdstor.sys binds, power management and crashdump.
 *
 * WHAT THIS DRIVER DELIBERATELY DOES NOT DO, IN ITS FIRST REVISION
 * ===============================================================
 *
 *   - No DMA.  Every transfer is PIO through the 32-bit Buffer Data Port.
 *     dart-apcie1's reset state has never been read back (see the AppleSdhc
 *     README, section 7 item 3): if it resets fail-closed, every DMA from this
 *     device faults silently and the first hardware run would be debugging two
 *     unknowns at once.  PIO removes the IOMMU from the critical path entirely,
 *     so the first run tests the access-width fix and nothing else.  It is
 *     slow, and it is meant to be replaced once the DART is characterised.
 *   - No UHS-I, no tuning, no 1.8V signalling switch.  High speed (50 MHz) and
 *     3.3V only.  The twelve gl9755-* tunables in the ADT are not applied.
 *   - No 8-bit bus width; this is an SD slot, not eMMC.
 *
 * Each of those is a smaller driver on purpose.  None of them is on the path
 * to answering the question this driver exists to answer.
 */

#include "AppleSdHost.h"

#define SDHOST_LOG(level, ...) \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (level), "AppleSdHost: " __VA_ARGS__))

/* ------------------------------------------------------------------------ */
/* Bus vtable -- the only place register access is expressed                  */
/* ------------------------------------------------------------------------ */

static uint32_t AppleSdHostRead32(void *Context, uint32_t Offset)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;

    if (slot->RegisterBase == NULL || Offset + 4u > slot->RegisterLength) {
        return 0xFFFFFFFFu;
    }

    return SdPortReadRegisterUlong(slot->RegisterBase, Offset);
}

static void AppleSdHostWrite32(void *Context, uint32_t Offset, uint32_t Value)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;

    if (slot->RegisterBase == NULL || Offset + 4u > slot->RegisterLength) {
        return;
    }

    SdPortWriteRegisterUlong(slot->RegisterBase, Offset, Value);
}

static void AppleSdHostWrite16(void *Context, uint32_t Offset, uint16_t Value)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;

    if (slot->RegisterBase == NULL || Offset + 2u > slot->RegisterLength) {
        return;
    }

    /* Sub-word WRITES are unaffected by the defect that breaks sub-word reads.
     * The measurement is in the README: an 8-bit write to 0x2E landed on the
     * right byte and disturbed neither neighbour. */
    SdPortWriteRegisterUshort(slot->RegisterBase, Offset, Value);
}

static void AppleSdHostWrite8(void *Context, uint32_t Offset, uint8_t Value)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;

    if (slot->RegisterBase == NULL || Offset + 1u > slot->RegisterLength) {
        return;
    }

    SdPortWriteRegisterUchar(slot->RegisterBase, Offset, Value);
}

static void AppleSdHostStall(void *Context, uint32_t Microseconds)
{
    UNREFERENCED_PARAMETER(Context);
    SdPortWait(Microseconds);
}

/* NOTE the shape of the struct being filled here: there is no read16 and no
 * read8 member to fill.  See AppleSdHostCore.h. */
static VOID AppleSdHostBindBus(PAPPLE_SDHOST_SLOT Slot)
{
    RtlZeroMemory(&Slot->Bus, sizeof(Slot->Bus));
    Slot->Bus.read32 = AppleSdHostRead32;
    Slot->Bus.write32 = AppleSdHostWrite32;
    Slot->Bus.write16 = AppleSdHostWrite16;
    Slot->Bus.write8 = AppleSdHostWrite8;
    Slot->Bus.stall = AppleSdHostStall;
    Slot->Bus.context = Slot;
}

/* ------------------------------------------------------------------------ */
/* Registry                                                                  */
/* ------------------------------------------------------------------------ */

static NTSTATUS AppleSdHostReadDword(PCWSTR KeyPath, PCWSTR ValueName, PULONG Value)
{
    UNICODE_STRING keyName;
    UNICODE_STRING valueName;
    OBJECT_ATTRIBUTES attributes;
    HANDLE key = NULL;
    NTSTATUS status;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION information;
    ULONG length = 0;

    RtlInitUnicodeString(&keyName, KeyPath);
    InitializeObjectAttributes(&attributes, &keyName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);

    status = ZwOpenKey(&key, KEY_READ, &attributes);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&valueName, ValueName);
    information = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
    status = ZwQueryValueKey(key, &valueName, KeyValuePartialInformation, information,
                             sizeof(buffer), &length);
    ZwClose(key);

    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (information->Type != REG_DWORD ||
        information->DataLength != sizeof(ULONG)) {
        return STATUS_OBJECT_TYPE_MISMATCH;
    }

    RtlCopyMemory(Value, information->Data, sizeof(ULONG));
    return STATUS_SUCCESS;
}

static ULONG AppleSdHostPollInterval(VOID)
{
    ULONG value = APPLE_SDHOST_POLL_MS_DEFAULT;

    if (!NT_SUCCESS(AppleSdHostReadDword(APPLE_SDHOST_PARAMETERS_KEY,
                                         L"NtasiSdHostPollIntervalMs", &value))) {
        return APPLE_SDHOST_POLL_MS_DEFAULT;
    }

    /* Clamp, and specifically refuse zero.  A zero here would disarm the only
     * completion path this device has. */
    if (value < APPLE_SDHOST_POLL_MS_MIN) {
        return APPLE_SDHOST_POLL_MS_MIN;
    }
    if (value > APPLE_SDHOST_POLL_MS_MAX) {
        return APPLE_SDHOST_POLL_MS_MAX;
    }

    return value;
}

/* ------------------------------------------------------------------------ */
/* Telemetry                                                                 */
/* ------------------------------------------------------------------------ */

static VOID AppleSdHostWriteTelemetryDword(HANDLE Key, PCWSTR Name, ULONG Value)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, Name);
    (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &Value, sizeof(Value));
}

static VOID AppleSdHostPublishTelemetry(PAPPLE_SDHOST_SLOT Slot)
{
    UNICODE_STRING keyName;
    UNICODE_STRING valueName;
    OBJECT_ATTRIBUTES attributes;
    HANDLE key = NULL;
    NTSTATUS status;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL) {
        /* ZwSetValueKey is a passive-level API.  A DPC that wants telemetry
         * published has to leave it to the next passive-level caller rather
         * than publish from the wrong IRQL. */
        return;
    }

    RtlInitUnicodeString(&keyName, APPLE_SDHOST_SERVICE_KEY);
    InitializeObjectAttributes(&attributes, &keyName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);

    status = ZwOpenKey(&key, KEY_SET_VALUE, &attributes);
    if (!NT_SUCCESS(status)) {
        return;
    }

    RtlInitUnicodeString(&valueName, L"AppleSdHostStartTelemetryV1");
    (VOID)ZwSetValueKey(key, &valueName, 0, REG_BINARY, &Slot->Telemetry,
                        sizeof(Slot->Telemetry));

    /* The discrete values a capture script reads.  `NtasiSdHostSampled` is the
     * first one to look at: every other value below is meaningless unless its
     * bit is set there. */
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostDriverRevision",
                                   Slot->Telemetry.driver_revision);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostSampled", Slot->Telemetry.sampled);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWidthVerdict",
                                   Slot->Telemetry.width_verdict);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWidthDword",
                                   Slot->Telemetry.width_dword);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWidthHalf",
                                   Slot->Telemetry.width_half);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostWidthByte",
                                   Slot->Telemetry.width_byte);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCapabilities",
                                   Slot->Telemetry.capabilities);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostCapabilities2",
                                   Slot->Telemetry.capabilities2);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostHostVersion",
                                   Slot->Telemetry.host_version);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPresentState",
                                   Slot->Telemetry.present_state);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostResetResult",
                                   Slot->Telemetry.reset_result);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostResetIterations",
                                   Slot->Telemetry.reset_iterations);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostClockResult",
                                   Slot->Telemetry.clock_result);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostBaseClockKhz",
                                   Slot->Telemetry.base_clock_khz);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostSlotCount",
                                   Slot->Telemetry.slot_count);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostPollIntervalUs",
                                   Slot->Telemetry.poll_interval_us);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstCommandIndex",
                                   Slot->Telemetry.first_command_index);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstCommandEvents",
                                   Slot->Telemetry.first_command_events);
    AppleSdHostWriteTelemetryDword(key, L"NtasiSdHostFirstCommandErrors",
                                   Slot->Telemetry.first_command_errors);

    ZwClose(key);
    Slot->TelemetryPublished = TRUE;
}

/* ------------------------------------------------------------------------ */
/* The width probe                                                           */
/* ------------------------------------------------------------------------ */

/* Reads CAPABILITIES three ways -- once as a dword through the core, and once
 * each as a halfword and a byte through the platform's OWN accessors, which is
 * what actually reaches the device at that width.  Passing the core's
 * synthesised sub-word values in would compare the shift/mask arithmetic
 * against itself and always answer Consistent.
 *
 * This is the one place in the driver that deliberately issues a sub-word
 * read.  It exists to measure the defect, it runs exactly once at start, and
 * its result is never used to steer any other code path -- the dword-only
 * discipline is unconditional whatever this says. */
static VOID AppleSdHostProbeWidth(PAPPLE_SDHOST_SLOT Slot)
{
    ULONG dword;
    ULONG half;
    ULONG byte;
    enum ntasi_sdhost_width verdict;

    if (Slot->RegisterBase == NULL) {
        return;
    }

    dword = SdPortReadRegisterUlong(Slot->RegisterBase, NTASI_SDHOST_REG_CAPABILITIES);
    half = SdPortReadRegisterUshort(Slot->RegisterBase, NTASI_SDHOST_REG_CAPABILITIES);
    byte = SdPortReadRegisterUchar(Slot->RegisterBase, NTASI_SDHOST_REG_CAPABILITIES);

    verdict = ntasi_sdhost_classify_width(dword, half, byte);

    ntasi_sdhost_telemetry_set_u32(&Slot->Telemetry, NTASI_SDHOST_SAMPLED_WIDTH_PROBE,
                                   &Slot->Telemetry.width_dword, dword);
    Slot->Telemetry.width_half = half;
    Slot->Telemetry.width_byte = byte;
    Slot->Telemetry.width_verdict = (uint32_t)verdict;

    SDHOST_LOG(DPFLTR_INFO_LEVEL,
               "width probe: dword %08x half %04x byte %02x verdict %u\n",
               dword, half, byte, (ULONG)verdict);
}

/* ------------------------------------------------------------------------ */
/* Poll timer -- the completion drain                                        */
/* ------------------------------------------------------------------------ */

static VOID AppleSdHostArmPollLocked(PAPPLE_SDHOST_SLOT Slot)
{
    LARGE_INTEGER due;

    if (Slot->PollArmed || Slot->CrashdumpMode) {
        return;
    }

    /* Relative, in 100 ns units.  First tick as soon as the timer resolution
     * allows; thereafter every PollIntervalMs. */
    due.QuadPart = -(LONGLONG)10000;
    Slot->PollArmed = TRUE;
    (VOID)KeSetTimerEx(&Slot->PollTimer, due, (LONG)Slot->PollIntervalMs,
                       &Slot->PollDpc);
}

static VOID AppleSdHostDisarmPollLocked(PAPPLE_SDHOST_SLOT Slot)
{
    if (!Slot->PollArmed) {
        return;
    }

    Slot->PollArmed = FALSE;
    (VOID)KeCancelTimer(&Slot->PollTimer);
}

/* ------------------------------------------------------------------------ */
/* Request handling                                                          */
/* ------------------------------------------------------------------------ */

static VOID AppleSdHostBuildCommand(const SDPORT_COMMAND *Source,
                                    struct ntasi_sdhost_command *Target)
{
    RtlZeroMemory(Target, sizeof(*Target));

    Target->index = Source->Index;

    switch (Source->ResponseType) {
    case SdResponseTypeNone:
        Target->response = NtasiSdhostResponseNone;
        break;
    case SdResponseTypeR1:
        Target->response = NtasiSdhostResponseR1;
        break;
    case SdResponseTypeR1B:
        Target->response = NtasiSdhostResponseR1B;
        break;
    case SdResponseTypeR2:
        Target->response = NtasiSdhostResponseR2;
        break;
    case SdResponseTypeR3:
        Target->response = NtasiSdhostResponseR3;
        break;
    case SdResponseTypeR4:
        Target->response = NtasiSdhostResponseR4;
        break;
    case SdResponseTypeR5:
        Target->response = NtasiSdhostResponseR5;
        break;
    case SdResponseTypeR5B:
        Target->response = NtasiSdhostResponseR5B;
        break;
    case SdResponseTypeR6:
        Target->response = NtasiSdhostResponseR6;
        break;
    default:
        Target->response = NtasiSdhostResponseNone;
        break;
    }

    switch (Source->TransferDirection) {
    case SdTransferDirectionRead:
        Target->direction = NtasiSdhostDirectionRead;
        break;
    case SdTransferDirectionWrite:
        Target->direction = NtasiSdhostDirectionWrite;
        break;
    default:
        Target->direction = NtasiSdhostDirectionNone;
        break;
    }

    switch (Source->TransferType) {
    case SdTransferTypeSingleBlock:
        Target->has_data = true;
        break;
    case SdTransferTypeMultiBlock:
    case SdTransferTypeMultiBlockNoStop:
        Target->has_data = true;
        Target->multi_block = true;
        break;
    default:
        break;
    }

    if (Target->multi_block && Source->TransferType != SdTransferTypeMultiBlockNoStop) {
        Target->auto_cmd12 = Source->UseAutoCmd12 ? true : false;
        Target->auto_cmd23 = Source->UseAutoCmd23 ? true : false;
    }

    Target->block_size = Source->BlockSize;
    Target->block_count = Source->BlockCount;
}

/* Moves one block between the Buffer Data Port and the request's buffer.
 * Every access is 32 bits wide; the data port is a dword register and there is
 * no reason to touch it any other way. */
static VOID AppleSdHostPioBlock(PAPPLE_SDHOST_SLOT Slot,
                                PSDPORT_REQUEST Request,
                                BOOLEAN Read)
{
    ULONG blockSize = Request->Command.BlockSize;
    ULONG remaining;
    ULONG words;
    PUCHAR buffer;

    if (blockSize == 0u || blockSize > APPLE_SDHOST_PIO_MAX_BLOCK) {
        return;
    }

    if (Request->Command.DataBuffer == NULL ||
        Slot->PioOffset >= Request->Command.Length) {
        return;
    }

    remaining = Request->Command.Length - Slot->PioOffset;
    if (blockSize > remaining) {
        blockSize = remaining;
    }

    buffer = Request->Command.DataBuffer + Slot->PioOffset;
    words = blockSize / sizeof(ULONG);

    if (words != 0u) {
        if (Read) {
            SdPortReadRegisterBufferUlong(Slot->RegisterBase,
                                          NTASI_SDHOST_REG_BUFFER_DATA_PORT,
                                          (PULONG)(PVOID)buffer, words);
        } else {
            SdPortWriteRegisterBufferUlong(Slot->RegisterBase,
                                           NTASI_SDHOST_REG_BUFFER_DATA_PORT,
                                           (PULONG)(PVOID)buffer, words);
        }
    }

    /* A block size that is not a multiple of four is legal in SDHCI but never
     * produced by the SD block sizes this driver reports.  Move the tail
     * through one more dword rather than issuing a sub-word access to the data
     * port. */
    if ((blockSize % sizeof(ULONG)) != 0u) {
        ULONG tail = blockSize % sizeof(ULONG);
        ULONG scratch = 0;

        if (Read) {
            scratch = SdPortReadRegisterUlong(Slot->RegisterBase,
                                              NTASI_SDHOST_REG_BUFFER_DATA_PORT);
            RtlCopyMemory(buffer + words * sizeof(ULONG), &scratch, tail);
        } else {
            RtlCopyMemory(&scratch, buffer + words * sizeof(ULONG), tail);
            SdPortWriteRegisterUlong(Slot->RegisterBase,
                                     NTASI_SDHOST_REG_BUFFER_DATA_PORT, scratch);
        }
    }

    Slot->PioOffset += blockSize;
}

static VOID AppleSdHostCompleteLocked(PAPPLE_SDHOST_SLOT Slot,
                                      PSDPORT_REQUEST *Completed,
                                      NTSTATUS *Status,
                                      NTSTATUS Result)
{
    *Completed = Slot->CurrentRequest;
    *Status = Result;

    Slot->CurrentRequest = NULL;
    Slot->Phase = AppleSdHostPhaseIdle;
    Slot->RequiredEvents = 0;
    Slot->SeenEvents = 0;
    Slot->PioOffset = 0;
    Slot->StallTicks = 0;

    AppleSdHostDisarmPollLocked(Slot);
}

/* The shared body of the poll DPC and the (never-arriving) ISR DPC.  Returns
 * the request to complete, if any, so the completion happens outside the
 * lock. */
static VOID AppleSdHostServiceLocked(PAPPLE_SDHOST_SLOT Slot,
                                     ULONG Events,
                                     ULONG Errors,
                                     PSDPORT_REQUEST *Completed,
                                     NTSTATUS *Status)
{
    PSDPORT_REQUEST request = Slot->CurrentRequest;

    *Completed = NULL;
    *Status = STATUS_SUCCESS;

    if (request == NULL) {
        return;
    }

    if (Errors != 0u) {
        UCHAR reset = ntasi_sdhost_error_reset(Errors);
        NTSTATUS result;

        if (!ntasi_sdhost_telemetry_was_sampled(&Slot->Telemetry,
                                                NTASI_SDHOST_SAMPLED_FIRST_COMMAND)) {
            ntasi_sdhost_telemetry_set_u32(&Slot->Telemetry,
                                           NTASI_SDHOST_SAMPLED_FIRST_COMMAND,
                                           &Slot->Telemetry.first_command_index,
                                           request->Command.Index);
            Slot->Telemetry.first_command_events = Events;
            Slot->Telemetry.first_command_errors = Errors;
        }

        if (reset != 0u) {
            /* Bounded, and its verdict is discarded on purpose: the request is
             * failing either way, and a reset that will not settle must not
             * turn a failed request into a hung one. */
            (VOID)ntasi_sdhost_reset(&Slot->Bus, reset, NULL);
        }

        if ((Errors & (NTASI_SDHOST_ERR_CMD_TIMEOUT |
                       NTASI_SDHOST_ERR_DATA_TIMEOUT)) != 0u) {
            result = STATUS_IO_TIMEOUT;
        } else if ((Errors & (NTASI_SDHOST_ERR_CMD_CRC | NTASI_SDHOST_ERR_DATA_CRC |
                              NTASI_SDHOST_ERR_CMD_END_BIT |
                              NTASI_SDHOST_ERR_DATA_END_BIT)) != 0u) {
            result = STATUS_CRC_ERROR;
        } else {
            result = STATUS_IO_DEVICE_ERROR;
        }

        AppleSdHostCompleteLocked(Slot, Completed, Status, result);
        return;
    }

    if (Events != 0u) {
        Slot->StallTicks = 0;
    } else {
        Slot->StallTicks += 1u;
        if (Slot->StallTicks > APPLE_SDHOST_STALL_TICKS) {
            AppleSdHostCompleteLocked(Slot, Completed, Status, STATUS_IO_TIMEOUT);
            return;
        }
        return;
    }

    Slot->SeenEvents |= Events;

    /* PIO handshake.  BUFFER_READ_READY / BUFFER_WRITE_READY is raised once
     * per block; drain or fill it and keep going. */
    if ((Events & NTASI_SDHOST_INT_BUFFER_READ_READY) != 0u) {
        AppleSdHostPioBlock(Slot, request, TRUE);
    }
    if ((Events & NTASI_SDHOST_INT_BUFFER_WRITE_READY) != 0u) {
        AppleSdHostPioBlock(Slot, request, FALSE);
    }

    if (!ntasi_sdhost_telemetry_was_sampled(&Slot->Telemetry,
                                            NTASI_SDHOST_SAMPLED_FIRST_COMMAND) &&
        (Events & NTASI_SDHOST_INT_CMD_COMPLETE) != 0u) {
        ntasi_sdhost_telemetry_set_u32(&Slot->Telemetry,
                                       NTASI_SDHOST_SAMPLED_FIRST_COMMAND,
                                       &Slot->Telemetry.first_command_index,
                                       request->Command.Index);
        Slot->Telemetry.first_command_events = Events;
        Slot->Telemetry.first_command_errors = 0;
    }

    if ((Slot->SeenEvents & Slot->RequiredEvents) == Slot->RequiredEvents) {
        AppleSdHostCompleteLocked(Slot, Completed, Status, STATUS_SUCCESS);
    }
}

/* Reads and acknowledges the interrupt status.  This is the only reader of
 * 0x30, and it is a single dword: the normal status is the low half and the
 * error status the high half, so one 32-bit read gets both and one 32-bit
 * write-1-to-clear acknowledges both. */
static VOID AppleSdHostDrain(PAPPLE_SDHOST_SLOT Slot,
                             PULONG Events,
                             PULONG Errors,
                             PBOOLEAN CardChange)
{
    uint32_t raw;
    uint32_t events = 0;
    uint32_t errors = 0;
    bool cardChange = false;

    raw = ntasi_sdhost_read32(&Slot->Bus, NTASI_SDHOST_REG_INT_STATUS);
    ntasi_sdhost_decode_interrupt(raw, &events, &errors, &cardChange);

    if (events != 0u || errors != 0u || cardChange) {
        ntasi_sdhost_write32(&Slot->Bus, NTASI_SDHOST_REG_INT_STATUS,
                             ntasi_sdhost_acknowledge(events, errors, cardChange));
    }

    *Events = events;
    *Errors = errors;
    *CardChange = cardChange ? TRUE : FALSE;
}

static VOID AppleSdHostPollRoutine(_In_ PKDPC Dpc,
                                   _In_opt_ PVOID Context,
                                   _In_opt_ PVOID Argument1,
                                   _In_opt_ PVOID Argument2)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)Context;
    PSDPORT_REQUEST completed = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG events = 0;
    ULONG errors = 0;
    BOOLEAN cardChange = FALSE;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);

    if (slot == NULL) {
        return;
    }

    KeAcquireSpinLockAtDpcLevel(&slot->Lock);
    AppleSdHostDrain(slot, &events, &errors, &cardChange);
    AppleSdHostServiceLocked(slot, events, errors, &completed, &status);
    KeReleaseSpinLockFromDpcLevel(&slot->Lock);

    if (completed != NULL) {
        SdPortCompleteRequest(completed, status);
    }
}

/* ------------------------------------------------------------------------ */
/* Miniport callbacks                                                        */
/* ------------------------------------------------------------------------ */

_Use_decl_annotations_
static NTSTATUS AppleSdHostGetSlotCount(PSD_MINIPORT Miniport, PUCHAR SlotCount)
{
    UCHAR slotInformation = 0;
    NTSTATUS status;
    UCHAR count = 1;

    if (Miniport == NULL || SlotCount == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Miniport->ConfigurationInfo.BusType != SdBusTypePci) {
        /* This driver is bound to one PCI hardware ID.  If it ever finds
         * itself on another bus type, refuse rather than guess. */
        return STATUS_NOT_SUPPORTED;
    }

    /* PCI Slot Information Register at config 0x40: bits 6:4 are "number of
     * slots minus one".  Measured 0x00 on this part, i.e. one slot. */
    status = SdPortGetPciConfigSpace(Miniport, 0x40, &slotInformation,
                                     sizeof(slotInformation));
    if (NT_SUCCESS(status)) {
        count = (UCHAR)(((slotInformation >> 4) & 0x7u) + 1u);
    }

    if (count == 0u || count > MAX_SD_SLOTS) {
        count = 1;
    }

    /* One slot is all this driver supports.  Reporting more would have sdport
     * create slot extensions this code has never exercised. */
    if (count > 1u) {
        SDHOST_LOG(DPFLTR_WARNING_LEVEL,
                   "config 0x40 reports %u slots; driving only the first\n",
                   (ULONG)count);
        count = 1;
    }

    *SlotCount = count;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AppleSdHostSlotInitialize(PVOID PrivateExtension,
                                          PHYSICAL_ADDRESS PhysicalBase,
                                          PVOID VirtualBase,
                                          ULONG Length,
                                          BOOLEAN CrashdumpMode)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t capabilities;
    uint32_t capabilities2;
    uint32_t hostVersion;
    uint32_t presentState;
    uint32_t iterations = 0;
    enum ntasi_sdhost_poll reset;

    if (slot == NULL || VirtualBase == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(slot, sizeof(*slot));
    slot->RegisterBase = VirtualBase;
    slot->PhysicalBase = PhysicalBase;
    slot->RegisterLength = Length;
    slot->CrashdumpMode = CrashdumpMode;
    slot->PollIntervalMs = AppleSdHostPollInterval();

    KeInitializeSpinLock(&slot->Lock);
    KeInitializeTimerEx(&slot->PollTimer, SynchronizationTimer);
    KeInitializeDpc(&slot->PollDpc, AppleSdHostPollRoutine, slot);

    AppleSdHostBindBus(slot);
    ntasi_sdhost_telemetry_init(&slot->Telemetry, APPLE_SDHOST_DRIVER_REVISION);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_POLL_INTERVAL,
                                   &slot->Telemetry.poll_interval_us,
                                   slot->PollIntervalMs * 1000u);

    /* Measure the access width before doing anything that depends on it. */
    AppleSdHostProbeWidth(slot);

    /* A full controller reset.  Everything after this point reads through the
     * dword-only path, so unlike sdbus we can actually see the bits clear. */
    reset = ntasi_sdhost_reset(&slot->Bus, NTASI_SDHOST_RESET_ALL, &iterations);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_RESET_ALL,
                                   &slot->Telemetry.reset_result, (uint32_t)reset);
    slot->Telemetry.reset_iterations = iterations;

    if (reset == NtasiSdhostPollAllOnes) {
        /* The aperture is not decoding.  This is not a reset failure and must
         * not be reported as one. */
        SDHOST_LOG(DPFLTR_ERROR_LEVEL,
                   "BAR reads all-ones at %08x`%08x; aperture is not decoding\n",
                   PhysicalBase.HighPart, PhysicalBase.LowPart);
        AppleSdHostPublishTelemetry(slot);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    if (reset != NtasiSdhostPollSettled) {
        SDHOST_LOG(DPFLTR_ERROR_LEVEL, "RESET_ALL did not clear in %u polls\n",
                   iterations);
        AppleSdHostPublishTelemetry(slot);
        return STATUS_DEVICE_NOT_READY;
    }

    capabilities = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_CAPABILITIES);
    capabilities2 = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_CAPABILITIES2);
    hostVersion = ntasi_sdhost_read16(&slot->Bus, NTASI_SDHOST_REG_HOST_VERSION);
    presentState = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);

    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_CAPABILITIES,
                                   &slot->Telemetry.capabilities, capabilities);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_CAPABILITIES2,
                                   &slot->Telemetry.capabilities2, capabilities2);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_HOST_VERSION,
                                   &slot->Telemetry.host_version, hostVersion);
    ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_PRESENT_STATE,
                                   &slot->Telemetry.present_state, presentState);

    if (!ntasi_sdhost_decode_caps(capabilities, capabilities2,
                                  (uint8_t)(hostVersion & 0xFFu), &slot->Caps)) {
        SDHOST_LOG(DPFLTR_ERROR_LEVEL, "capability word is all-ones; refusing\n");
        AppleSdHostPublishTelemetry(slot);
        return STATUS_DEVICE_NOT_CONNECTED;
    }

    if (slot->Caps.base_clock_sampled) {
        ntasi_sdhost_telemetry_set_u32(&slot->Telemetry, NTASI_SDHOST_SAMPLED_BASE_CLOCK,
                                       &slot->Telemetry.base_clock_khz,
                                       slot->Caps.base_clock_khz);
    }

    /* Mask every interrupt at the signal level.  MSI never delivers here, so
     * nothing should be signalled; the STATUS enables stay on because the poll
     * timer reads the status register. */
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_SIGNAL_ENABLE, 0u);
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE, 0xFFFFFFFFu);
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS, 0xFFFFFFFFu);

    slot->CardPresent =
        (presentState & NTASI_SDHOST_STATE_CARD_INSERTED) != 0u ? TRUE : FALSE;

    AppleSdHostPublishTelemetry(slot);

    SDHOST_LOG(DPFLTR_INFO_LEVEL,
               "initialised: caps %08x/%08x version %04x base %u kHz poll %u ms\n",
               capabilities, capabilities2, hostVersion, slot->Caps.base_clock_khz,
               slot->PollIntervalMs);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static VOID AppleSdHostGetSlotCapabilities(PVOID PrivateExtension,
                                           PSDPORT_CAPABILITIES Capabilities)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;

    if (slot == NULL || Capabilities == NULL) {
        return;
    }

    RtlZeroMemory(Capabilities, sizeof(*Capabilities));

    Capabilities->SpecVersion = slot->Caps.spec_version;
    Capabilities->MaximumOutstandingRequests = 1;
    Capabilities->MaximumBlockSize = slot->Caps.max_block_size;
    Capabilities->MaximumBlockCount = 0xFFFF;
    Capabilities->BaseClockFrequencyKhz = slot->Caps.base_clock_khz;
    Capabilities->TuningTimerCountInSeconds = 0;
    Capabilities->DmaDescriptorSize = 0;
    Capabilities->AlignmentRequirement = sizeof(ULONG) - 1u;

    /* PIO for everything.  See the header comment for why DMA is not taken on
     * this platform yet.  The threshold is the largest transfer sdport may
     * hand us, so nothing is ever routed to a DMA path that does not exist. */
    Capabilities->PioTransferMaxThreshold = 0xFFFFFFFFu;
    Capabilities->Flags.UsePioForRead = 1;
    Capabilities->Flags.UsePioForWrite = 1;
    Capabilities->Supported.ScatterGatherDma = 0;
    Capabilities->Supported.Address64Bit = 0;

    Capabilities->Supported.HighSpeed = slot->Caps.high_speed ? 1u : 0u;
    Capabilities->Supported.BusWidth8Bit = 0;
    Capabilities->Supported.Voltage33V = slot->Caps.voltage_33 ? 1u : 0u;
    Capabilities->Supported.Voltage30V = slot->Caps.voltage_30 ? 1u : 0u;

    /* UHS-I is deliberately not offered: it needs a 1.8V signalling switch and
     * a tuning sequence, neither of which has ever been exercised on this
     * board.  Advertising it would have sdport ask for both. */
    Capabilities->Supported.SignalingVoltage18V = 0;
    Capabilities->Supported.SDR50 = 0;
    Capabilities->Supported.SDR104 = 0;
    Capabilities->Supported.DDR50 = 0;
    Capabilities->Supported.HS200 = 0;
    Capabilities->Supported.HS400 = 0;
    Capabilities->Supported.TuningForSDR50 = 0;
    Capabilities->Supported.SoftwareTuning = 0;

    Capabilities->Supported.AutoCmd12 = 1;
    Capabilities->Supported.AutoCmd23 = 0;
    Capabilities->Supported.SaveContext = 0;
}

static NTSTATUS AppleSdHostSetClock(PAPPLE_SDHOST_SLOT Slot, ULONG FrequencyKhz)
{
    uint16_t control;
    uint32_t actual = 0;
    uint32_t iterations = 0;
    enum ntasi_sdhost_poll settled;

    /* Stop the clock before reprogramming the divider. */
    ntasi_sdhost_write16(&Slot->Bus, NTASI_SDHOST_REG_CLOCK_CONTROL, 0u);

    if (FrequencyKhz == 0u) {
        Slot->CurrentClockKhz = 0;
        return STATUS_SUCCESS;
    }

    if (!Slot->Caps.base_clock_sampled) {
        /* We never measured a base clock, so we cannot compute a divider.
         * Refuse rather than programme something invented. */
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    control = ntasi_sdhost_clock_control(Slot->Caps.base_clock_khz, FrequencyKhz,
                                         Slot->Caps.spec_version, &actual);
    if (control == 0u) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ntasi_sdhost_write16(&Slot->Bus, NTASI_SDHOST_REG_CLOCK_CONTROL, control);

    settled = ntasi_sdhost_wait_clock(&Slot->Bus, &iterations);
    ntasi_sdhost_telemetry_set_u32(&Slot->Telemetry, NTASI_SDHOST_SAMPLED_CLOCK_SETTLE,
                                   &Slot->Telemetry.clock_result, (uint32_t)settled);
    Slot->Telemetry.clock_iterations = iterations;

    if (settled != NtasiSdhostPollSettled) {
        return STATUS_DEVICE_NOT_READY;
    }

    control |= NTASI_SDHOST_CLOCK_SD_ENABLE;
    ntasi_sdhost_write16(&Slot->Bus, NTASI_SDHOST_REG_CLOCK_CONTROL, control);

    Slot->CurrentClockKhz = actual;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleSdHostSetPower(PAPPLE_SDHOST_SLOT Slot, BOOLEAN On)
{
    UCHAR power = 0;

    if (On) {
        if (Slot->Caps.voltage_33) {
            power = NTASI_SDHOST_POWER_330;
        } else if (Slot->Caps.voltage_30) {
            power = NTASI_SDHOST_POWER_300;
        } else {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        power |= NTASI_SDHOST_POWER_ON;
    }

    ntasi_sdhost_write8(&Slot->Bus, NTASI_SDHOST_REG_POWER_CONTROL, power);
    /* The specification requires the rail to be stable before a command; the
     * ADT's own t-refclk-to-perst for this port is 100 ms, but the rail here
     * is the controller's internal one and 10 ms is the SDHCI figure. */
    ntasi_sdhost_stall(&Slot->Bus, 10000u);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleSdHostSetBusWidth(PAPPLE_SDHOST_SLOT Slot, SDPORT_BUS_WIDTH Width)
{
    uint8_t control = ntasi_sdhost_read8(&Slot->Bus, NTASI_SDHOST_REG_HOST_CONTROL);

    control &= (uint8_t)~(NTASI_SDHOST_CTRL_4BIT | NTASI_SDHOST_CTRL_8BIT);

    switch (Width) {
    case SdBusWidth1Bit:
        break;
    case SdBusWidth4Bit:
        control |= NTASI_SDHOST_CTRL_4BIT;
        break;
    default:
        /* 8-bit is eMMC only and this is an SD slot. */
        return STATUS_NOT_SUPPORTED;
    }

    ntasi_sdhost_write8(&Slot->Bus, NTASI_SDHOST_REG_HOST_CONTROL, control);
    Slot->CurrentBusWidth = (UCHAR)Width;
    return STATUS_SUCCESS;
}

static NTSTATUS AppleSdHostSetBusSpeed(PAPPLE_SDHOST_SLOT Slot, SDPORT_BUS_SPEED Speed)
{
    uint8_t control = ntasi_sdhost_read8(&Slot->Bus, NTASI_SDHOST_REG_HOST_CONTROL);

    switch (Speed) {
    case SdBusSpeedNormal:
    case SdBusSpeedSDR12:
        control &= (uint8_t)~NTASI_SDHOST_CTRL_HIGH_SPEED;
        break;
    case SdBusSpeedHigh:
    case SdBusSpeedSDR25:
        if (!Slot->Caps.high_speed) {
            return STATUS_NOT_SUPPORTED;
        }
        control |= NTASI_SDHOST_CTRL_HIGH_SPEED;
        break;
    default:
        /* Every UHS-I mode is refused; GetSlotCapabilities never offered one,
         * so reaching here means sdport asked for something we did not
         * advertise and the right answer is to say no rather than to try. */
        return STATUS_NOT_SUPPORTED;
    }

    ntasi_sdhost_write8(&Slot->Bus, NTASI_SDHOST_REG_HOST_CONTROL, control);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS AppleSdHostIssueBusOperation(PVOID PrivateExtension,
                                             PSDPORT_BUS_OPERATION BusOperation)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t iterations = 0;
    enum ntasi_sdhost_poll settled;

    if (slot == NULL || BusOperation == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    switch (BusOperation->Type) {
    case SdResetHw:
    case SdResetHost:
        switch (BusOperation->Parameters.ResetType) {
        case SdResetTypeAll:
            settled = ntasi_sdhost_reset(&slot->Bus, NTASI_SDHOST_RESET_ALL, &iterations);
            break;
        case SdResetTypeCmd:
            settled = ntasi_sdhost_reset(&slot->Bus, NTASI_SDHOST_RESET_CMD, &iterations);
            break;
        case SdResetTypeDat:
            settled = ntasi_sdhost_reset(&slot->Bus, NTASI_SDHOST_RESET_DAT, &iterations);
            break;
        default:
            return STATUS_INVALID_PARAMETER;
        }

        if (settled == NtasiSdhostPollAllOnes) {
            return STATUS_DEVICE_NOT_CONNECTED;
        }
        if (settled != NtasiSdhostPollSettled) {
            return STATUS_DEVICE_NOT_READY;
        }

        if (BusOperation->Parameters.ResetType == SdResetTypeAll) {
            ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_SIGNAL_ENABLE, 0u);
            ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE,
                                 0xFFFFFFFFu);
            ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS, 0xFFFFFFFFu);
        }
        return STATUS_SUCCESS;

    case SdSetClock:
        return AppleSdHostSetClock(slot, BusOperation->Parameters.FrequencyKhz);

    case SdSetPower:
        return AppleSdHostSetPower(slot, BusOperation->Parameters.PowerEnabled);

    case SdSetVoltage:
        switch (BusOperation->Parameters.Voltage) {
        case SdBusVoltage33:
        case SdBusVoltage30:
            return AppleSdHostSetPower(slot, TRUE);
        case SdBusVoltageOff:
            return AppleSdHostSetPower(slot, FALSE);
        default:
            return STATUS_NOT_SUPPORTED;
        }

    case SdSetBusWidth:
        return AppleSdHostSetBusWidth(slot, BusOperation->Parameters.BusWidth);

    case SdSetBusSpeed:
        return AppleSdHostSetBusSpeed(slot, BusOperation->Parameters.BusSpeed);

    case SdSetSignalingVoltage:
        /* Only 3.3V is offered.  A request for 1.8V is a request for something
         * GetSlotCapabilities said we do not have. */
        if (BusOperation->Parameters.SignalingVoltage == SdSignalingVoltage33) {
            return STATUS_SUCCESS;
        }
        return STATUS_NOT_SUPPORTED;

    case SdSetDriveStrength:
    case SdSetDriverType:
    case SdSetPresetValue:
        return STATUS_NOT_SUPPORTED;

    case SdSetBlockGapInterrupt:
        return STATUS_NOT_SUPPORTED;

    case SdExecuteTuning:
        /* Tuning only exists for the UHS-I modes this driver does not offer. */
        return STATUS_NOT_SUPPORTED;

    default:
        return STATUS_NOT_SUPPORTED;
    }
}

_Use_decl_annotations_
static BOOLEAN AppleSdHostGetCardDetectState(PVOID PrivateExtension)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t state;

    if (slot == NULL) {
        return FALSE;
    }

    state = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
    if (state == 0xFFFFFFFFu) {
        /* Not a measurement.  Report "no card" rather than "card present"
         * so a dead aperture cannot start a bus scan. */
        return FALSE;
    }

    slot->CardPresent =
        (state & NTASI_SDHOST_STATE_CARD_INSERTED) != 0u ? TRUE : FALSE;
    return slot->CardPresent;
}

_Use_decl_annotations_
static BOOLEAN AppleSdHostGetWriteProtectState(PVOID PrivateExtension)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t state;

    if (slot == NULL) {
        return FALSE;
    }

    state = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_PRESENT_STATE);
    if (state == 0xFFFFFFFFu) {
        return FALSE;
    }

    /* WRITE_PROTECT reads 1 when the card is writable.  The ADT declares
     * write-protect-polarity = 1 for this slot, matching Asahi's
     * `wp-inverted`, so the sense is inverted relative to the bare bit. */
    return (state & NTASI_SDHOST_STATE_WRITE_PROTECT) != 0u ? FALSE : TRUE;
}

_Use_decl_annotations_
static BOOLEAN AppleSdHostInterrupt(PVOID PrivateExtension,
                                    PULONG Events,
                                    PULONG Errors,
                                    PBOOLEAN NotifyCardChange,
                                    PBOOLEAN NotifySdioInterrupt,
                                    PBOOLEAN NotifyTuning)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    ULONG events = 0;
    ULONG errors = 0;
    BOOLEAN cardChange = FALSE;

    /* This should never run.  MSI does not deliver on this platform, and the
     * signal enables are held at zero on purpose.  It is implemented correctly
     * anyway, because a driver whose ISR is a stub is a driver that cannot be
     * moved to a working interrupt later without being rewritten. */
    if (slot == NULL) {
        return FALSE;
    }

    if (NotifySdioInterrupt != NULL) {
        *NotifySdioInterrupt = FALSE;
    }
    if (NotifyTuning != NULL) {
        *NotifyTuning = FALSE;
    }

    AppleSdHostDrain(slot, &events, &errors, &cardChange);

    if (Events != NULL) {
        *Events = events;
    }
    if (Errors != NULL) {
        *Errors = errors;
    }
    if (NotifyCardChange != NULL) {
        *NotifyCardChange = cardChange;
    }

    return (events != 0u || errors != 0u || cardChange) ? TRUE : FALSE;
}

_Use_decl_annotations_
static NTSTATUS AppleSdHostIssueRequest(PVOID PrivateExtension, PSDPORT_REQUEST Request)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    struct ntasi_sdhost_command command;
    uint32_t required;
    uint32_t iterations = 0;
    enum ntasi_sdhost_poll settled;
    KIRQL irql;

    if (slot == NULL || Request == NULL) {
        return STATUS_INVALID_PARAMETER;
    }

    AppleSdHostBuildCommand(&Request->Command, &command);

    /* Wait for the lines this command needs.  Bounded; a permanently
     * inhibited controller fails the request instead of hanging sdport. */
    settled = ntasi_sdhost_wait_state(&slot->Bus,
                                      ntasi_sdhost_required_clear_state(&command),
                                      &iterations);
    if (settled == NtasiSdhostPollAllOnes) {
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    if (settled != NtasiSdhostPollSettled) {
        return STATUS_DEVICE_NOT_READY;
    }

    required = ntasi_sdhost_required_events(&command);
    if (command.has_data) {
        required |= (command.direction == NtasiSdhostDirectionRead)
                        ? NTASI_SDHOST_INT_BUFFER_READ_READY
                        : NTASI_SDHOST_INT_BUFFER_WRITE_READY;
    }

    KeAcquireSpinLock(&slot->Lock, &irql);

    if (slot->CurrentRequest != NULL) {
        KeReleaseSpinLock(&slot->Lock, irql);
        return STATUS_DEVICE_BUSY;
    }

    slot->CurrentRequest = Request;
    slot->Phase = command.has_data ? AppleSdHostPhaseTransfer : AppleSdHostPhaseCommand;
    slot->RequiredEvents = required;
    slot->SeenEvents = 0;
    slot->PioOffset = 0;
    slot->StallTicks = 0;
    Request->RequiredEvents = required;

    /* Clear anything stale before issuing, so the first poll cannot observe a
     * completion that belongs to the previous request. */
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS, 0xFFFFFFFFu);

    if (command.has_data) {
        ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_BLOCK_SIZE,
                             ntasi_sdhost_encode_block(command.block_size,
                                                       command.block_count));
        /* Data timeout counter: the maximum the field allows.  A shorter value
         * buys nothing when the completion path is a millisecond poll. */
        ntasi_sdhost_write8(&slot->Bus, NTASI_SDHOST_REG_TIMEOUT_CONTROL, 0x0Eu);
    }

    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_ARGUMENT, Request->Command.Argument);

    /* TRANSFER_MODE and COMMAND together, as one dword.  Writing COMMAND is
     * what issues the command, so this is the last register touched. */
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_TRANSFER_MODE,
                         ntasi_sdhost_encode_command(&command));

    AppleSdHostArmPollLocked(slot);

    KeReleaseSpinLock(&slot->Lock, irql);

    return STATUS_PENDING;
}

_Use_decl_annotations_
static VOID AppleSdHostGetResponse(PVOID PrivateExtension,
                                   PSDPORT_COMMAND Command,
                                   PVOID ResponseBuffer)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    PULONG response = (PULONG)ResponseBuffer;
    ULONG count;
    ULONG index;

    if (slot == NULL || Command == NULL || ResponseBuffer == NULL) {
        return;
    }

    switch (Command->ResponseType) {
    case SdResponseTypeNone:
        return;
    case SdResponseTypeR2:
        count = 4;
        break;
    default:
        count = 1;
        break;
    }

    /* The response registers are natively 32 bits wide, so this needs no
     * special handling -- but it goes through the same accessor as everything
     * else so there is exactly one way to read this device. */
    for (index = 0; index < count; ++index) {
        response[index] = ntasi_sdhost_read32(
            &slot->Bus, NTASI_SDHOST_REG_RESPONSE0 + index * sizeof(ULONG));
    }
}

_Use_decl_annotations_
static VOID AppleSdHostRequestDpc(PVOID PrivateExtension,
                                  PSDPORT_REQUEST Request,
                                  ULONG Events,
                                  ULONG Errors)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    PSDPORT_REQUEST completed = NULL;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(Request);

    if (slot == NULL) {
        return;
    }

    KeAcquireSpinLockAtDpcLevel(&slot->Lock);
    AppleSdHostServiceLocked(slot, Events, Errors, &completed, &status);
    KeReleaseSpinLockFromDpcLevel(&slot->Lock);

    if (completed != NULL) {
        SdPortCompleteRequest(completed, status);
    }
}

_Use_decl_annotations_
static VOID AppleSdHostToggleEvents(PVOID PrivateExtension, ULONG EventMask, BOOLEAN Enable)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;
    uint32_t enables;

    if (slot == NULL) {
        return;
    }

    enables = ntasi_sdhost_read32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE);
    if (enables == 0xFFFFFFFFu) {
        return;
    }

    if (Enable) {
        enables |= EventMask;
    } else {
        enables &= ~EventMask;
    }

    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS_ENABLE, enables);

    /* The SIGNAL enables stay at zero regardless.  Turning one on would arm an
     * MSI that never arrives, and would make the failure a silent hang rather
     * than a poll that keeps working. */
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_SIGNAL_ENABLE, 0u);
}

_Use_decl_annotations_
static VOID AppleSdHostClearEvents(PVOID PrivateExtension, ULONG EventMask)
{
    PAPPLE_SDHOST_SLOT slot = (PAPPLE_SDHOST_SLOT)PrivateExtension;

    if (slot == NULL) {
        return;
    }

    /* 0x30 is write-1-to-clear: write exactly the bits being cleared, never an
     * OR of what is currently there. */
    ntasi_sdhost_write32(&slot->Bus, NTASI_SDHOST_REG_INT_STATUS, EventMask);
}

_Use_decl_annotations_
static VOID AppleSdHostSaveContext(PVOID PrivateExtension)
{
    UNREFERENCED_PARAMETER(PrivateExtension);
    /* GetSlotCapabilities reports Supported.SaveContext = 0, so sdport does
     * not rely on this preserving anything. */
}

_Use_decl_annotations_
static VOID AppleSdHostRestoreContext(PVOID PrivateExtension)
{
    UNREFERENCED_PARAMETER(PrivateExtension);
}

_Use_decl_annotations_
static NTSTATUS AppleSdHostPowerControlCallback(PSD_MINIPORT Miniport,
                                                LPCGUID PowerControlCode,
                                                PVOID InputBuffer,
                                                SIZE_T InputBufferSize,
                                                PVOID OutputBuffer,
                                                SIZE_T OutputBufferSize,
                                                PSIZE_T BytesReturned)
{
    UNREFERENCED_PARAMETER(Miniport);
    UNREFERENCED_PARAMETER(PowerControlCode);
    UNREFERENCED_PARAMETER(InputBuffer);
    UNREFERENCED_PARAMETER(InputBufferSize);
    UNREFERENCED_PARAMETER(OutputBuffer);
    UNREFERENCED_PARAMETER(OutputBufferSize);

    if (BytesReturned != NULL) {
        *BytesReturned = 0;
    }

    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
static VOID AppleSdHostCleanup(PSD_MINIPORT Miniport)
{
    UCHAR index;

    if (Miniport == NULL) {
        return;
    }

    for (index = 0; index < Miniport->SlotCount && index < MAX_SD_SLOTS; ++index) {
        PSDPORT_SLOT_EXTENSION extension = Miniport->SlotExtensionList[index];
        PAPPLE_SDHOST_SLOT slot;
        KIRQL irql;

        if (extension == NULL) {
            continue;
        }

        slot = (PAPPLE_SDHOST_SLOT)extension->PrivateExtension;
        if (slot == NULL) {
            continue;
        }

        /* Stop the poll timer and make sure its DPC has drained before the
         * extension goes away.  KeFlushQueuedDpcs must run at PASSIVE_LEVEL. */
        KeAcquireSpinLock(&slot->Lock, &irql);
        AppleSdHostDisarmPollLocked(slot);
        slot->CurrentRequest = NULL;
        KeReleaseSpinLock(&slot->Lock, irql);

        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            KeFlushQueuedDpcs();
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Entry                                                                     */
/* ------------------------------------------------------------------------ */

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    SDPORT_INITIALIZATION_DATA initialization;

    RtlZeroMemory(&initialization, sizeof(initialization));
    initialization.StructureSize = sizeof(initialization);

    initialization.GetSlotCount = AppleSdHostGetSlotCount;
    initialization.GetSlotCapabilities = AppleSdHostGetSlotCapabilities;
    initialization.Interrupt = AppleSdHostInterrupt;
    initialization.IssueRequest = AppleSdHostIssueRequest;
    initialization.GetResponse = AppleSdHostGetResponse;
    initialization.RequestDpc = AppleSdHostRequestDpc;
    initialization.ToggleEvents = AppleSdHostToggleEvents;
    initialization.ClearEvents = AppleSdHostClearEvents;
    initialization.SaveContext = AppleSdHostSaveContext;
    initialization.RestoreContext = AppleSdHostRestoreContext;
    initialization.Initialize = AppleSdHostSlotInitialize;
    initialization.IssueBusOperation = AppleSdHostIssueBusOperation;
    initialization.GetCardDetectState = AppleSdHostGetCardDetectState;
    initialization.GetWriteProtectState = AppleSdHostGetWriteProtectState;
    initialization.PowerControlCallback = AppleSdHostPowerControlCallback;
    initialization.Cleanup = AppleSdHostCleanup;

    initialization.PrivateExtensionSize = sizeof(APPLE_SDHOST_SLOT);

    /* Crashdump would need the poll timer to work with the clock stopped and
     * DPCs not running.  It does not.  Claiming support would produce a
     * machine that cannot write a dump rather than one that writes it
     * elsewhere. */
    initialization.CrashdumpSupported = FALSE;

    return SdPortInitialize(DriverObject, RegistryPath, &initialization);
}
