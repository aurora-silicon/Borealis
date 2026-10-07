/* SPDX-License-Identifier: MIT */

#include "AppleSmcGpio.h"

/*
 * GpioClx client miniport for the J414s SMC GPIO block, ACPI\NTAS0052.
 *
 *   AppleMtpHid --GpioIo connections 0/1--> GpioClx (msgpioclx.sys)
 *       --CLIENT_* callbacks--> this miniport
 *       --smc_write_u32("gP%02x", CMD_OUTPUT|level)--> AppleSmcHw
 *       --RTKit ep 0x20 over the SMC ASC mailbox--> SMC coprocessor
 *
 * Controller shape: one bank of 64 output-only pins with no interrupt
 * support, dispatched at PASSIVE_LEVEL (MemoryMappedController = 0), I/O
 * formatted as masks. Only pins 25 (afe-reset) and 26 (stm-reset) are
 * servable; everything else on this SMC drives unrelated power rails
 * (pin 22 is a PCIe port pwren) and is refused by the host-tested policy
 * core before any SMC write is planned.
 *
 * FAIL-CLOSED SCOPE (drivers/AppleSmcGpio/README.md): an SMC
 * transport failure must disable only the MTP multitouch endpoint, never
 * the keyboard. StartController therefore succeeds even when the SMC
 * session cannot boot: the controller comes up, the GpioIo connections
 * resolve, and every pin operation is refused with
 * STATUS_DEVICE_NOT_READY until a later bounded boot retry succeeds.
 * AppleMtpHid's existing per-interface handling turns those refusals into
 * a disabled multitouch endpoint while its keyboard VHF child keeps
 * working. Failing controller start instead would leave nothing for the
 * consumer to bind and would surface as a resource failure on NTAS0050.
 *
 * The miniport never stops or sleeps the SMC coprocessor (it is the
 * system PMU), and it never connects the published mailbox interrupt: the
 * transport is strictly polled and bounded.
 */

#ifndef APPLE_SMCGPIO_ENABLE_DIAGNOSTICS
#define APPLE_SMCGPIO_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMCGPIO_ENABLE_DIAGNOSTICS
#define SMCGPIO_LOG(_level, _format, ...)                                  \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                              \
               "AppleSmcGpio: " _format, __VA_ARGS__))
#else
#define SMCGPIO_LOG(_level, _format, ...) do { } while (0)
#endif

/* -- telemetry ------------------------------------------------------------- *
 *
 * A fixed-width REG_BINARY record on this driver's OWN software key
 * (PLUGPLAY_REGKEY_DRIVER), never the device key -- a real defect in this
 * tree's AppleDisplay implementation lost device-key telemetry silently, and
 * every failure below is logged rather than swallowed.
 *
 * The reason it exists is above: StartController deliberately returns
 * STATUS_SUCCESS whether or not the SMC session booted, so from Windows a
 * miniport whose RTKit handshake failed and one whose handshake worked are the
 * same started devnode.  session_boot_status and shmem_address are the
 * difference, and nothing else records them.  See AppleSmcGpioTelemetry.h.
 */

/*
 * GUID_DEVINTERFACE_APPLE_SMC publication happens in EvtDeviceAdd, before
 * GpioClx has allocated the controller context this record lives in, so it is
 * parked here and folded in at PrepareController.  A single static is
 * unambiguous by construction: AppleSmcHw.h forbids two SMC devnodes existing
 * at once (both would describe the same mailbox and would corrupt each other),
 * so there is exactly one controller on this SoC.
 */
static NTSTATUS AppleSmcGpioInterfaceStatus = STATUS_UNSUCCESSFUL;

/* Stage is monotonic: it records the furthest point ever reached, so a session
 * that boots and then drops still says the handshake once worked. */
static VOID
AppleSmcGpioStageReached(
    PAPPLE_SMCGPIO_CONTEXT Context,
    enum apple_smc_gpio_stage Stage
    )
{
    if ((uint32_t)Stage > Context->StartTelemetry.stage)
        Context->StartTelemetry.stage = (uint32_t)Stage;
}

/* Flags that are statements about history, so a refresh must not clear them. */
#define APPLE_SMC_GPIO_TELEMETRY_STICKY_FLAGS                                \
    (APPLE_SMC_GPIO_TELEMETRY_FLAG_EVER_SESSION_UP |                         \
     APPLE_SMC_GPIO_TELEMETRY_FLAG_KEY_READ_OBSERVED |                       \
     APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_WRITTEN |                             \
     APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_REFUSED)

static VOID
AppleSmcGpioRefreshTelemetry(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    struct apple_smc_gpio_start_telemetry_v1 *record = &Context->StartTelemetry;
    uint32_t flags;

    record->signature = APPLE_SMC_GPIO_TELEMETRY_SIGNATURE;
    record->version = APPLE_SMC_GPIO_TELEMETRY_VERSION;
    record->size = (uint32_t)sizeof(*record);

    flags = record->flags & APPLE_SMC_GPIO_TELEMETRY_STICKY_FLAGS;
    if (Context->Hw.Mapped)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_RESOURCES_MAPPED;
    if (NT_SUCCESS(AppleSmcGpioInterfaceStatus))
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_INTERFACE_PUBLISHED;
    if (AppleSmcHwIsUp(&Context->Hw)) {
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_UP |
                 APPLE_SMC_GPIO_TELEMETRY_FLAG_EVER_SESSION_UP;
    }
    if (Context->Hw.Session.booted)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_BOOTED;
    if (Context->Hw.Session.crashed)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_CRASHED;
    if (Context->Hw.Session.shmem_valid)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SHMEM_VALID;
    if (Context->ConnectedMask != 0)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_PINS_CONNECTED;
    if (Context->KeyReadsSucceeded != 0)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_KEY_READ_OBSERVED;
    record->flags = flags;

    record->shmem_address = Context->Hw.Session.shmem_address;
    record->asc_physical = Context->Hw.Asc.Physical;
    record->sram_physical = Context->Hw.Sram.Physical;
    record->connected_mask = Context->ConnectedMask;
    record->asc_length = Context->Hw.Asc.Length;
    record->sram_length = Context->Hw.Sram.Length;
    record->interrupt_resource_count = Context->Hw.InterruptResourceCount;

    record->iop_power = Context->Hw.Session.iop_power;
    record->ap_power = Context->Hw.Session.ap_power;
    record->system_endpoints = Context->Hw.Session.system_endpoints;
    record->notification_count = Context->Hw.Session.notification_count;
    record->last_result_code = Context->Hw.Session.last_result_code;
    record->boot_attempts = Context->BootAttempts;
    record->boot_successes = Context->BootSuccesses;

    record->key_reads_attempted = Context->KeyReadsAttempted;
    record->key_reads_succeeded = Context->KeyReadsSucceeded;
    record->pin_writes = Context->PinWrites;

    /*
     * The success marker is written once and never cleared: its ABSENCE is
     * the evidence.  Zero here is a positive statement that the RTKit
     * handshake never completed with a validated shared-memory window --
     * which the devnode's own state cannot express, because StartController
     * succeeds either way.
     */
    if (Context->Hw.Session.booted && Context->Hw.Session.shmem_valid &&
        record->success_marker != APPLE_SMC_GPIO_TELEMETRY_SUCCESS_MARKER) {
        record->success_marker = APPLE_SMC_GPIO_TELEMETRY_SUCCESS_MARKER;
    }
}

/*
 * Material change only.  The IOCTL path is driven by AppleSmcBattery's poll
 * loop -- up to 22 key reads every few seconds -- so rewriting the record on
 * every read would turn a diagnostic into a hot registry writer.  Everything
 * compared here is a state transition; the counters ride along whenever one
 * happens (and the FIRST successful read is a transition, because it sets
 * first_key_read and the KEY_READ_OBSERVED flag).
 */
static BOOLEAN
AppleSmcGpioTelemetryChanged(
    const struct apple_smc_gpio_start_telemetry_v1 *Left,
    const struct apple_smc_gpio_start_telemetry_v1 *Right
    )
{
    if (Left->stage != Right->stage || Left->flags != Right->flags ||
        Left->success_marker != Right->success_marker ||
        Left->shmem_address != Right->shmem_address ||
        Left->connected_mask != Right->connected_mask ||
        Left->terminal_status != Right->terminal_status ||
        Left->prepare_status != Right->prepare_status ||
        Left->session_boot_status != Right->session_boot_status ||
        Left->last_retry_status != Right->last_retry_status ||
        Left->last_connect_status != Right->last_connect_status ||
        Left->last_write_status != Right->last_write_status ||
        Left->last_diag_status != Right->last_diag_status ||
        Left->first_key_bytes != Right->first_key_bytes)
        return TRUE;
    return (BOOLEAN)(RtlCompareMemory(Left->first_key_read,
                                      Right->first_key_read,
                                      sizeof(Left->first_key_read)) !=
                     sizeof(Left->first_key_read));
}

static VOID
AppleSmcGpioPublishTelemetry(
    PAPPLE_SMCGPIO_CONTEXT Context,
    BOOLEAN Force
    )
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_SMC_GPIO_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    PAGED_CODE();

    AppleSmcGpioRefreshTelemetry(Context);
    if (!Force && !AppleSmcGpioTelemetryChanged(&Context->StartTelemetry,
                                                &Context->PublishedTelemetry))
        return;

    if (Context->Device == NULL) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "telemetry not published: no controller device yet\n");
        return;
    }
    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "telemetry not published: cannot open the driver registry "
                    "key (%08lX)\n", (ULONG)status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(Context->StartTelemetry),
                                    &Context->StartTelemetry);
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "telemetry not published: WdfRegistryAssignValue failed "
                    "(%08lX)\n", (ULONG)status);
    } else {
        Context->PublishedTelemetry = Context->StartTelemetry;
    }
    WdfRegistryClose(key);
}

/*
 * One counted SMC session boot.  Every caller records the result into a
 * different telemetry field, so the status is returned rather than stored
 * here: StartController's copy is the one that is otherwise discarded.
 */
static NTSTATUS
AppleSmcGpioBootSession(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    NTSTATUS status;

    if (Context->BootAttempts != MAXULONG)
        Context->BootAttempts++;
    status = AppleSmcHwStart(&Context->Hw);
    if (NT_SUCCESS(status) && Context->BootSuccesses != MAXULONG)
        Context->BootSuccesses++;
    return status;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    GPIO_CLIENT_REGISTRATION_PACKET packet;
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSmcGpioEvtDeviceAdd);
    config.EvtDriverUnload = AppleSmcGpioEvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(&packet, sizeof(packet));
    packet.Version = GPIO_CLIENT_VERSION;
    packet.Size = sizeof(packet);
    packet.ControllerContextSize = sizeof(APPLE_SMCGPIO_CONTEXT);
    packet.CLIENT_PrepareController = AppleSmcGpioPrepareController;
    packet.CLIENT_ReleaseController = AppleSmcGpioReleaseController;
    packet.CLIENT_StartController = AppleSmcGpioStartController;
    packet.CLIENT_StopController = AppleSmcGpioStopController;
    packet.CLIENT_QueryControllerBasicInformation =
        AppleSmcGpioQueryControllerBasicInformation;
    packet.CLIENT_EnableInterrupt = AppleSmcGpioEnableInterrupt;
    packet.CLIENT_DisableInterrupt = AppleSmcGpioDisableInterrupt;
    packet.CLIENT_MaskInterrupts = AppleSmcGpioMaskInterrupts;
    packet.CLIENT_UnmaskInterrupt = AppleSmcGpioUnmaskInterrupt;
    packet.CLIENT_QueryActiveInterrupts = AppleSmcGpioQueryActiveInterrupts;
    packet.CLIENT_ClearActiveInterrupts = AppleSmcGpioClearActiveInterrupts;
    packet.CLIENT_ConnectIoPins = AppleSmcGpioConnectIoPins;
    packet.CLIENT_DisconnectIoPins = AppleSmcGpioDisconnectIoPins;
    packet.CLIENT_ReadGpioPinsUsingMask = AppleSmcGpioReadGpioPinsUsingMask;
    packet.CLIENT_WriteGpioPinsUsingMask =
        AppleSmcGpioWriteGpioPinsUsingMask;
    packet.CLIENT_ControllerSpecificFunction =
        AppleSmcGpioControllerSpecificFunction;

    return GPIO_CLX_RegisterClient(driver, &packet, RegistryPath);
}

VOID
AppleSmcGpioEvtDriverUnload(
    WDFDRIVER Driver
    )
{
    (VOID)GPIO_CLX_UnregisterClient(Driver);
}

NTSTATUS
AppleSmcGpioEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES fdoAttributes;
    WDFDEVICE device;
    NTSTATUS status;

    status = GPIO_CLX_ProcessAddDevicePreDeviceCreate(Driver, DeviceInit,
                                                      &fdoAttributes);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfDeviceCreate(&DeviceInit, &fdoAttributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * Expose the SMC device interface so drivers on OTHER devnodes can reach
     * the read-only diagnostic surface below.  AppleSmcBattery.sys
     * (\_SB.BAT0, ACPI\NTAS0053) is the consumer: it has no SMC resources of
     * its own by design -- SMCG claims the ASC and SRAM windows exclusively,
     * and a second claimant would be a Code 12 -- so an interface handle is
     * the only way for it to read a battery key.
     *
     * Failure is NOT fatal, for the same reason StartController's is not: the
     * MTP reset lines are this miniport's job and they must keep working even
     * if nothing else can.  Losing the interface costs the battery icon.
     */
    status = WdfDeviceCreateDeviceInterface(
        device, &GUID_DEVINTERFACE_APPLE_SMC, NULL);
    /* Kept for the telemetry record; PrepareController folds it in. */
    AppleSmcGpioInterfaceStatus = status;
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "SMC device interface not published (%08lX); pins still "
                    "work, battery reporting will not\n", (ULONG)status);
    }

    return GPIO_CLX_ProcessAddDevicePostDeviceCreate(Driver, device);
}

/* -- controller lifecycle -------------------------------------------------- */

NTSTATUS
AppleSmcGpioPrepareController(
    WDFDEVICE Device,
    PVOID Context,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    RtlZeroMemory(context, sizeof(*context));
    context->Device = Device;
    /* GpioClx allocates this context, so DEVICE_ADD is recorded here: the
     * only way to reach PrepareController is through EvtDeviceAdd. */
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_DEVICE_ADD);
    status = AppleSmcHwPrepare(&context->Hw, ResourcesTranslated);
    context->StartTelemetry.prepare_status = (int32_t)status;
    context->StartTelemetry.terminal_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "resource contract violated (%08lX)\n", (ULONG)status);
        AppleSmcGpioPublishTelemetry(context, TRUE);
        return status;
    }
    SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                "ASC window %08lX bytes, SRAM %08lX bytes at %llx\n",
                context->Hw.Asc.Length, context->Hw.Sram.Length,
                context->Hw.Sram.Physical);
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_RESOURCES_MAPPED);
    AppleSmcGpioPublishTelemetry(context, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioReleaseController(
    WDFDEVICE Device,
    PVOID Context
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;

    UNREFERENCED_PARAMETER(Device);

    context->ConnectedMask = 0;
    AppleSmcHwRelease(&context->Hw);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioStartController(
    PVOID Context,
    BOOLEAN RestoreContext,
    WDF_POWER_DEVICE_STATE PreviousPowerState
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(RestoreContext);
    UNREFERENCED_PARAMETER(PreviousPowerState);

    /*
     * Attempt the SMC session boot, but succeed either way: a transport
     * failure must scope to refused pin operations (multitouch only),
     * not to a dead controller that poisons NTAS0050's resource binding.
     * ConnectIoPins retries the bounded boot before serving a pin.
     */
    status = AppleSmcGpioBootSession(context);
    /*
     * THE reason this record exists.  The status is discarded two lines
     * below -- deliberately, and that must not change -- so this assignment
     * is the only place it is ever preserved.  Without it a failed RTKit
     * handshake is invisible from Windows: the devnode starts either way.
     */
    context->StartTelemetry.session_boot_status = (int32_t)status;
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_START_ATTEMPTED);
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "SMC session boot failed (%08lX); pins will be refused "
                    "until a retry succeeds\n",
                    (ULONG)status);
    } else {
        SMCGPIO_LOG(DPFLTR_INFO_LEVEL, "SMC session up, shmem %llx\n",
                    context->Hw.Session.shmem_address);
        AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_SESSION_UP);
    }
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcGpioPublishTelemetry(context, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioStopController(
    PVOID Context,
    BOOLEAN SaveContext,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;

    UNREFERENCED_PARAMETER(SaveContext);
    UNREFERENCED_PARAMETER(TargetState);

    /* Detach only; the SMC keeps running (system PMU). */
    AppleSmcHwStop(&context->Hw);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioQueryControllerBasicInformation(
    PVOID Context,
    PCLIENT_CONTROLLER_BASIC_INFORMATION Information
    )
{
    UNREFERENCED_PARAMETER(Context);

    RtlZeroMemory(Information, sizeof(*Information));
    Information->Version = GPIO_CONTROLLER_BASIC_INFORMATION_VERSION;
    Information->Size = sizeof(*Information);
    /* gpio-macsmc.c:17/:279: the SMC pin namespace is 64 entries; one
     * bank (the GpioClx per-bank maximum is exactly 64). */
    Information->TotalPins = NTASI_SMCGPIO_TOTAL_PINS;
    Information->NumberOfPinsPerBank = NTASI_SMCGPIO_TOTAL_PINS;
    /* Off-SoC-style controller: not memory-mapped register I/O but a
     * mailbox protocol, so every operation must be dispatched at
     * PASSIVE_LEVEL; I/O arrives as set/clear masks. */
    Information->Flags.MemoryMappedController = 0;
    Information->Flags.FormatIoRequestsAsMasks = 1;
    Information->Flags.DeviceIdlePowerMgmtSupported = 0;
    Information->Flags.BankIdlePowerMgmtSupported = 0;
    return STATUS_SUCCESS;
}

/* -- interrupt callbacks: no interrupt support, all fail closed ------------ */

NTSTATUS
AppleSmcGpioEnableInterrupt(
    PVOID Context,
    PGPIO_ENABLE_INTERRUPT_PARAMETERS EnableParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(EnableParameters);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioDisableInterrupt(
    PVOID Context,
    PGPIO_DISABLE_INTERRUPT_PARAMETERS DisableParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(DisableParameters);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioMaskInterrupts(
    PVOID Context,
    PGPIO_MASK_INTERRUPT_PARAMETERS MaskParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    MaskParameters->FailedMask = MaskParameters->PinMask;
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioUnmaskInterrupt(
    PVOID Context,
    PGPIO_ENABLE_INTERRUPT_PARAMETERS InterruptParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(InterruptParameters);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioQueryActiveInterrupts(
    PVOID Context,
    PGPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS QueryActiveParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    QueryActiveParameters->ActiveMask = 0;
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioClearActiveInterrupts(
    PVOID Context,
    PGPIO_CLEAR_ACTIVE_INTERRUPTS_PARAMETERS ClearParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(ClearParameters);
    return STATUS_NOT_SUPPORTED;
}

/* -- I/O ------------------------------------------------------------------- */

static NTSTATUS
AppleSmcGpioEnsureSession(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    NTSTATUS status;

    if (AppleSmcHwIsUp(&Context->Hw))
        return STATUS_SUCCESS;
    /* One bounded retry per call: the boot itself is fully bounded by the
     * AppleSmcHw poll budgets and runs at PASSIVE_LEVEL. */
    status = AppleSmcGpioBootSession(Context);
    Context->StartTelemetry.last_retry_status = (int32_t)status;
    if (NT_SUCCESS(status))
        AppleSmcGpioStageReached(Context, APPLE_SMC_GPIO_STAGE_SESSION_UP);
    return status;
}

NTSTATUS
AppleSmcGpioConnectIoPins(
    PVOID Context,
    PGPIO_CONNECT_IO_PINS_PARAMETERS ConnectParameters
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    UINT64 requestMask = 0;
    USHORT index;
    NTSTATUS status;

    if (ConnectParameters->BankId != 0)
        return STATUS_INVALID_PARAMETER;
    if (ConnectParameters->ConnectMode != ConnectModeOutput) {
        /* Output-only controller: the reset lines are never inputs. */
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "refusing non-output connect mode %d\n",
                    (int)ConnectParameters->ConnectMode);
        return STATUS_NOT_SUPPORTED;
    }
    /* The SMC applies no host-visible pull configuration; only the ACPI
     * PullNone/PullDefault encodings are acceptable. */
    if (ConnectParameters->PullConfiguration !=
            GPIO_PIN_PULL_CONFIGURATION_DEFAULT &&
        ConnectParameters->PullConfiguration !=
            GPIO_PIN_PULL_CONFIGURATION_NONE)
        return STATUS_NOT_SUPPORTED;
    if (ConnectParameters->PinCount == 0)
        return STATUS_INVALID_PARAMETER;

    for (index = 0; index < ConnectParameters->PinCount; index++) {
        PIN_NUMBER pin = ConnectParameters->PinNumberTable[index];

        if (!ntasi_smcgpio_pin_allowed(pin)) {
            SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                        "refusing unpublished SMC GPIO pin %u\n",
                        (unsigned)pin);
            context->StartTelemetry.flags |=
                APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_REFUSED;
            context->StartTelemetry.last_connect_status =
                (int32_t)STATUS_INVALID_PARAMETER;
            context->StartTelemetry.terminal_status =
                (int32_t)STATUS_INVALID_PARAMETER;
            AppleSmcGpioPublishTelemetry(context, TRUE);
            return STATUS_INVALID_PARAMETER;
        }
        requestMask |= UINT64_C(1) << pin;
    }

    status = AppleSmcGpioEnsureSession(context);
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "connect refused, SMC transport down (%08lX)\n",
                    (ULONG)status);
        /* The REAL reason, before it is flattened into the one status
         * GpioClx and AppleMtpHid ever see. */
        context->StartTelemetry.last_connect_status = (int32_t)status;
        context->StartTelemetry.terminal_status =
            (int32_t)STATUS_DEVICE_NOT_READY;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        return STATUS_DEVICE_NOT_READY;
    }

    context->ConnectedMask |= requestMask;
    SMCGPIO_LOG(DPFLTR_INFO_LEVEL, "connected pins mask %llx\n",
                context->ConnectedMask);
    context->StartTelemetry.last_connect_status = (int32_t)STATUS_SUCCESS;
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_PINS_CONNECTED);
    AppleSmcGpioPublishTelemetry(context, TRUE);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioDisconnectIoPins(
    PVOID Context,
    PGPIO_DISCONNECT_IO_PINS_PARAMETERS DisconnectParameters
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    ULONG index;

    if (DisconnectParameters->BankId != 0)
        return STATUS_INVALID_PARAMETER;
    for (index = 0; index < DisconnectParameters->PinCount; index++) {
        PIN_NUMBER pin = DisconnectParameters->PinNumberTable[index];

        if (ntasi_smcgpio_pin_valid(pin))
            context->ConnectedMask &= ~(UINT64_C(1) << pin);
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioReadGpioPinsUsingMask(
    PVOID Context,
    PGPIO_READ_PINS_MASK_PARAMETERS ReadParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(ReadParameters);
    /* Output-only: nothing here may issue SMC reads on the I/O path. */
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioWriteGpioPinsUsingMask(
    PVOID Context,
    PGPIO_WRITE_PINS_MASK_PARAMETERS WriteParameters
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    struct ntasi_smcgpio_op ops[NTASI_SMCGPIO_TOTAL_PINS];
    size_t count = 0;
    size_t index;
    int plan;
    NTSTATUS status;

    if (WriteParameters->BankId != 0)
        return STATUS_INVALID_PARAMETER;

    /* The host-tested policy core refuses the whole request before any
     * pin is driven if it names an overlapping, unconnected, or
     * unpublished pin. */
    plan = ntasi_smcgpio_plan_mask_write(WriteParameters->SetMask,
                                         WriteParameters->ClearMask,
                                         context->ConnectedMask, ops,
                                         RTL_NUMBER_OF(ops), &count);
    if (plan == NTASI_SMCGPIO_ERR_REFUSED) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "refusing write set=%llx clear=%llx connected=%llx\n",
                    WriteParameters->SetMask, WriteParameters->ClearMask,
                    context->ConnectedMask);
        context->StartTelemetry.flags |=
            APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_REFUSED;
        context->StartTelemetry.last_write_status =
            (int32_t)STATUS_ACCESS_DENIED;
        context->StartTelemetry.terminal_status =
            (int32_t)STATUS_ACCESS_DENIED;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        return STATUS_ACCESS_DENIED;
    }
    if (plan != NTASI_SMCGPIO_OK) {
        context->StartTelemetry.last_write_status =
            (int32_t)STATUS_INVALID_PARAMETER;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        return STATUS_INVALID_PARAMETER;
    }

    status = AppleSmcGpioEnsureSession(context);
    if (!NT_SUCCESS(status)) {
        context->StartTelemetry.last_write_status = (int32_t)status;
        context->StartTelemetry.terminal_status =
            (int32_t)STATUS_DEVICE_NOT_READY;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        return STATUS_DEVICE_NOT_READY;
    }

    for (index = 0; index < count; index++) {
        uint32_t key;
        uint32_t command;

        if (ntasi_smcgpio_key_for_pin(ops[index].pin, &key) !=
            NTASI_SMCGPIO_OK) {
            context->StartTelemetry.last_write_status =
                (int32_t)STATUS_INVALID_PARAMETER;
            AppleSmcGpioPublishTelemetry(context, TRUE);
            return STATUS_INVALID_PARAMETER;
        }
        command = ntasi_smcgpio_output_command(ops[index].level);
        status = AppleSmcHwWriteU32(&context->Hw, key, command);
        if (!NT_SUCCESS(status)) {
            SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                        "SMC write pin %u key %08lX cmd %08lX failed "
                        "(%08lX)\n",
                        (unsigned)ops[index].pin, key, command,
                        (ULONG)status);
            context->StartTelemetry.last_write_status = (int32_t)status;
            context->StartTelemetry.terminal_status = (int32_t)status;
            AppleSmcGpioPublishTelemetry(context, TRUE);
            return status;
        }
        if (context->PinWrites != MAXULONG)
            context->PinWrites++;
        context->StartTelemetry.flags |=
            APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_WRITTEN;
        SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                    "pin %u -> key %08lX cmd %08lX\n",
                    (unsigned)ops[index].pin, key, command);
    }
    context->StartTelemetry.last_write_status = (int32_t)STATUS_SUCCESS;
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_PIN_WRITTEN);
    AppleSmcGpioPublishTelemetry(context, TRUE);
    return STATUS_SUCCESS;
}

/* -- read-only diagnostics (IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION) ------- */

/*
 * One exit point for the diagnostic surface, so every refusal reaches the
 * telemetry record instead of only the caller.  `Force` is TRUE for the
 * operator-driven GET_STATUS and for state transitions; the per-key paths
 * leave it FALSE so AppleSmcBattery's poll loop cannot turn this into a hot
 * registry writer (see AppleSmcGpioTelemetryChanged).
 */
static NTSTATUS
AppleSmcGpioDiagResult(
    PAPPLE_SMCGPIO_CONTEXT Context,
    NTSTATUS Status,
    BOOLEAN Force
    )
{
    Context->StartTelemetry.last_diag_status = (int32_t)Status;
    Context->StartTelemetry.terminal_status = (int32_t)Status;
    AppleSmcGpioPublishTelemetry(Context, Force);
    return Status;
}

NTSTATUS
AppleSmcGpioControllerSpecificFunction(
    PVOID Context,
    PGPIO_CLIENT_CONTROLLER_SPECIFIC_FUNCTION_PARAMETERS Parameters
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    PAPPLE_SMCGPIO_DIAG_IN in;
    PAPPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    Parameters->BytesWritten = 0;
    if (Parameters->InputBuffer == NULL ||
        Parameters->InputBufferLength < sizeof(*in) ||
        Parameters->OutputBuffer == NULL ||
        Parameters->OutputBufferLength < sizeof(*out))
        return AppleSmcGpioDiagResult(context, STATUS_INVALID_PARAMETER,
                                      FALSE);

    in = Parameters->InputBuffer;
    out = Parameters->OutputBuffer;
    if (in->Version != APPLE_SMCGPIO_DIAG_VERSION)
        return AppleSmcGpioDiagResult(context, STATUS_REVISION_MISMATCH, TRUE);

    RtlZeroMemory(out, sizeof(*out));
    out->SessionUp = AppleSmcHwIsUp(&context->Hw) ? 1u : 0u;
    out->Crashed = context->Hw.Session.crashed ? 1u : 0u;
    out->ShmemAddress = context->Hw.Session.shmem_address;
    out->NotificationCount = context->Hw.Session.notification_count;
    out->LastResultCode = context->Hw.Session.last_result_code;
    out->ConnectedMask = context->ConnectedMask;

    switch (in->Function) {
    case APPLE_SMCGPIO_DIAG_GET_STATUS:
        status = STATUS_SUCCESS;
        Parameters->BytesWritten = sizeof(*out);
        /* Rare and deliberate -- AppleSmcBattery issues it once per link
         * open -- so this is the cheap place to refresh the counters. */
        return AppleSmcGpioDiagResult(context, status, TRUE);

    case APPLE_SMCGPIO_DIAG_READ_KEY:
        if (in->Size == 0 || in->Size > APPLE_SMCGPIO_DIAG_MAX_READ)
            return AppleSmcGpioDiagResult(context, STATUS_INVALID_PARAMETER,
                                          FALSE);
        status = AppleSmcGpioEnsureSession(context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(context, status, TRUE);
        if (context->KeyReadsAttempted != MAXULONG)
            context->KeyReadsAttempted++;
        status = AppleSmcHwRead(&context->Hw,
                                ntasi_smc_key_encode((const char *)in->Key),
                                (UCHAR)in->Size, out->Data);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(context, status, FALSE);
        /*
         * The observation this driver exists to make.  No SMC key has ever
         * been read from Windows on this machine, so the FIRST success is
         * recorded verbatim -- key name and payload -- and never overwritten.
         */
        if (context->KeyReadsSucceeded == 0) {
            RtlCopyMemory(context->StartTelemetry.first_key_read, in->Key,
                          sizeof(context->StartTelemetry.first_key_read));
            RtlCopyMemory(&context->StartTelemetry.first_key_bytes, out->Data,
                          in->Size < 4u ? (SIZE_T)in->Size : (SIZE_T)4u);
        }
        if (context->KeyReadsSucceeded != MAXULONG)
            context->KeyReadsSucceeded++;
        AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_KEY_READ);
        out->Size = in->Size;
        break;

    case APPLE_SMCGPIO_DIAG_GET_KEY_INFO: {
        struct ntasi_smc_key_info info;

        status = AppleSmcGpioEnsureSession(context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(context, status, TRUE);
        status = AppleSmcHwGetKeyInfo(
            &context->Hw, ntasi_smc_key_encode((const char *)in->Key), &info);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(context, status, FALSE);
        out->KeySize = info.size;
        ntasi_smc_key_decode(info.type_code, (char *)out->KeyTypeCode);
        out->KeyFlags = info.flags;
        break;
    }

    default:
        /* Strictly read-only: no other function exists, and no function
         * will ever be added that can drive a pin from this path. */
        return AppleSmcGpioDiagResult(context, STATUS_INVALID_DEVICE_REQUEST,
                                      TRUE);
    }

    Parameters->BytesWritten = sizeof(*out);
    return AppleSmcGpioDiagResult(context, status, FALSE);
}
