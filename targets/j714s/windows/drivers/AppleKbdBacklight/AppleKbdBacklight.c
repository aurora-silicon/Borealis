/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Shared Apple internal keyboard-backlight frontend. Platform data selects
 * J414s or the validated T6050 J714s guest register layout.
 *
 * The backlight is channel 0 of the SoC fixed-PWM block fpwm0; see
 * AppleKbdBacklightCore.h for the full provenance trail.  This driver:
 *
 *  - maps exactly the two memory windows ACPI\NTAS0051 publishes
 *    (fpwm0 registers, pmgr_east PS page);
 *  - on D0 entry brings the pinned PMGR chain ps_sio -> ps_fpwm0 to ACTIVE
 *    with the exact m1n1 read-modify-write-poll sequence (ApplePmgrCore),
 *    failing closed without touching a single FPWM register if the chain
 *    does not settle;
 *  - programs brightness with the exact pwm-apple/leds-pwm arithmetic
 *    (AppleKbdBacklightCore) in the pwm-apple write order ON, OFF, CTRL;
 *  - exposes get/set brightness IOCTLs on a device interface; and
 *  - on D0 exit stops the PWM and restores ps_fpwm0 to its pre-driver
 *    state.  ps_sio is never powered down: the UART and other SIO
 *    functions hang off it.
 *
 * No interrupt, no DART, no firmware, no coprocessor: this path is fully
 * independent of the MTP/DockChannel input bring-up.
 */

#include "AppleKbdBacklight.h"

#include "../ApplePmgr/ApplePmgrCore.h"

#ifndef APPLE_KBL_ENABLE_DIAGNOSTICS
#define APPLE_KBL_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_KBL_ENABLE_DIAGNOSTICS
#define KBL_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                              \
               "AppleKbdBacklight: " _format, __VA_ARGS__))
#else
#define KBL_LOG(_level, _format, ...) do { } while (0)
#endif

static
NTSTATUS
AppleKblMapResource(
    _Inout_ PAPPLE_KBL_MMIO Target,
    _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    if (Descriptor->u.Memory.Length == 0u)
        return STATUS_INVALID_PARAMETER;

    Target->Base = (PUCHAR)MmMapIoSpaceEx(
        Descriptor->u.Memory.Start, Descriptor->u.Memory.Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (Target->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Target->Length = Descriptor->u.Memory.Length;
    Target->Physical = (ULONGLONG)Descriptor->u.Memory.Start.QuadPart;
    return STATUS_SUCCESS;
}

static
VOID
AppleKblUnmapResource(
    _Inout_ PAPPLE_KBL_MMIO Target
    )
{
    if (Target->Base != NULL) {
        MmUnmapIoSpace(Target->Base, Target->Length);
        Target->Base = NULL;
        Target->Length = 0u;
        Target->Physical = 0;
    }
}

static
ULONG
AppleKblReadPs(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context,
    _In_ ULONG Offset
    )
{
    return READ_REGISTER_ULONG((PULONG)(Context->Pmgr.Base + Offset));
}

static
VOID
AppleKblWritePs(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context,
    _In_ ULONG Offset,
    _In_ ULONG Value
    )
{
    WRITE_REGISTER_ULONG((PULONG)(Context->Pmgr.Base + Offset), Value);
}

/*
 * m1n1 pmgr_set_mode(): read, clear AUTO_ENABLE/WAS_*, set PS_TARGET, then
 * poll PS_ACTUAL with a bounded budget.  Returns the pre-write register
 * value through InitialValue so D0 exit can restore leaf domains.
 */
static
NTSTATUS
AppleKblPowerDomainToMode(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context,
    _In_ ULONG Offset,
    _In_ UINT8 TargetMode,
    _Out_opt_ PULONG InitialValue
    )
{
    ULONG value = AppleKblReadPs(Context, Offset);
    ULONG iteration;

    if (InitialValue != NULL)
        *InitialValue = value;
    if (apple_pmgr_dev_disabled(value)) {
        KBL_LOG(DPFLTR_ERROR_LEVEL,
                "PS +0x%03lx reads %08lx: device fused off\n", Offset, value);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    if (apple_pmgr_mode_reached(value, TargetMode) &&
        apple_pmgr_ps_target(value) == (TargetMode & 0xfu))
        return STATUS_SUCCESS;

    AppleKblWritePs(Context, Offset,
                    apple_pmgr_set_mode_value(value, TargetMode));
    for (iteration = 0u; iteration < APPLE_KBL_PMGR_POLL_ITERATIONS;
         iteration++) {
        value = AppleKblReadPs(Context, Offset);
        if (apple_pmgr_mode_reached(value, TargetMode))
            return STATUS_SUCCESS;
        if (apple_pmgr_parent_off(value))
            break;
        KeStallExecutionProcessor(APPLE_KBL_PMGR_POLL_STALL_US);
    }
    KBL_LOG(DPFLTR_ERROR_LEVEL,
            "PS +0x%03lx did not settle to %u (last %08lx)\n",
            Offset, TargetMode, value);
    return STATUS_DEVICE_POWER_FAILURE;
}

static
NTSTATUS
AppleKblApplyBrightness(
    _In_ PAPPLE_KBL_DEVICE_CONTEXT Context,
    _In_ ULONG Brightness
    )
{
    APPLE_KBL_CYCLES cycles;

    if (!Context->PoweredOn || Context->Pwm.Base == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (Brightness > APPLE_KBL_MAX_BRIGHTNESS)
        return STATUS_INVALID_PARAMETER;

    if (Brightness == 0u) {
        /* pwm-apple disabled case: CTRL = 0 is a constant-low output. */
        WRITE_REGISTER_ULONG(
            (PULONG)(Context->Pwm.Base + APPLE_KBL_FPWM_CTRL),
            APPLE_KBL_FPWM_CTRL_STOP);
    } else {
        if (!apple_kbl_cycles_for_brightness(
                Context->Platform->ClockHz, Context->Platform->PeriodNs, Brightness,
                APPLE_KBL_MAX_BRIGHTNESS, &cycles))
            return STATUS_INVALID_PARAMETER;
        /* Cycle registers are shadowed until the CTRL write; keep the
         * pwm-apple order ON, OFF, CTRL. */
        WRITE_REGISTER_ULONG(
            (PULONG)(Context->Pwm.Base + APPLE_KBL_FPWM_ON_CYCLES),
            cycles.OnCycles);
        WRITE_REGISTER_ULONG(
            (PULONG)(Context->Pwm.Base + APPLE_KBL_FPWM_OFF_CYCLES),
            cycles.OffCycles);
        WRITE_REGISTER_ULONG(
            (PULONG)(Context->Pwm.Base + APPLE_KBL_FPWM_CTRL),
            APPLE_KBL_FPWM_CTRL_RUN);
    }

    Context->Brightness = Brightness;
    KBL_LOG(DPFLTR_INFO_LEVEL, "brightness=%lu applied\n", Brightness);
    return STATUS_SUCCESS;
}

static
ULONG
AppleKblReadDefaultBrightness(
    VOID
    )
{
    DECLARE_CONST_UNICODE_STRING(name, APPLE_KBL_PARAMETER_NAME);
    ULONG value = APPLE_KBL_DEFAULT_BRIGHTNESS;
    ULONG stored = 0u;
    WDFKEY key = NULL;

    if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &stored)) &&
            stored <= APPLE_KBL_MAX_BRIGHTNESS)
            value = stored;
        WdfRegistryClose(key);
    }
    return value;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleKblEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath,
                           WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleKblEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_IO_QUEUE_CONFIG queueConfig;
    PAPPLE_KBL_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleKblEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleKblEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleKblEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleKblEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                            APPLE_KBL_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleKblGetDeviceContext(device);
    context->Device = device;
    context->Brightness = AppleKblReadDefaultBrightness();

    status = WdfDeviceCreateDeviceInterface(
        device, &GUID_DEVINTERFACE_APPLE_KBD_BACKLIGHT, NULL);
    if (!NT_SUCCESS(status))
        return status;

    /* Power-managed default queue: IOCTLs are only delivered in D0, after
     * D0 entry has powered and programmed the PWM. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = AppleKblEvtIoDeviceControl;
    return WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                            WDF_NO_HANDLE);
}

NTSTATUS
AppleKblEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG memoryIndex = 0u;
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    for (index = 0u; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        PAPPLE_KBL_MMIO target;

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt ||
            descriptor->Type == CmResourceTypeConnection) {
            /* This device's contract has no interrupt and no connection
             * resources; an unexpected one means the tables and the driver
             * disagree, so refuse to start. */
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }
        if (descriptor->Type != CmResourceTypeMemory)
            continue;
        if (memoryIndex == 0u)
            target = &context->Pwm;
        else if (memoryIndex == 1u)
            target = &context->Pmgr;
        else {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }
        status = AppleKblMapResource(target, descriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
        memoryIndex++;
    }

    context->Platform = NULL;
    for (index = 0; index < RTL_NUMBER_OF(AppleKblPlatforms); index++) {
        const APPLE_KBL_PLATFORM *p = &AppleKblPlatforms[index];
        if (context->Pwm.Physical == p->PwmBase && context->Pwm.Length == p->PwmSize &&
            context->Pmgr.Physical == p->PmgrBase && context->Pmgr.Length == p->PmgrSize) {
            context->Platform = p;
            break;
        }
    }
    if (memoryIndex != APPLE_KBL_MEMORY_RESOURCE_COUNT || context->Platform == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }
    return STATUS_SUCCESS;

Exit:
    context->Platform = NULL;
    AppleKblUnmapResource(&context->Pmgr);
    AppleKblUnmapResource(&context->Pwm);
    return status;
}

NTSTATUS
AppleKblEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    context->PoweredOn = FALSE;
    context->Platform = NULL;
    context->InitialFpwm0PsValid = FALSE;
    AppleKblUnmapResource(&context->Pmgr);
    AppleKblUnmapResource(&context->Pwm);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleKblEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Device);
    ULONG initialFpwm0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    if (context->Pwm.Base == NULL || context->Pmgr.Base == NULL || context->Platform == NULL)
        return STATUS_DEVICE_NOT_READY;

    /* M5 adds FAB8_SOC before SIO. Both are shared critical parents: D0 exit
     * never powers either down, preserving the debug UART and other clients. */
    if (context->Platform->FabricOffset != UINT32_MAX) {
        status = AppleKblPowerDomainToMode(context,
            context->Platform->FabricOffset, APPLE_PMGR_PS_ACTIVE, NULL);
        if (!NT_SUCCESS(status))
            return status;
    }
    status = AppleKblPowerDomainToMode(
        context, context->Platform->SioOffset, APPLE_PMGR_PS_ACTIVE, NULL);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleKblPowerDomainToMode(
        context, context->Platform->FpwmOffset, APPLE_PMGR_PS_ACTIVE,
        &initialFpwm0);
    if (!NT_SUCCESS(status))
        return status;

    if (!context->InitialFpwm0PsValid) {
        context->InitialFpwm0Ps = initialFpwm0;
        context->InitialFpwm0PsValid = TRUE;
    }
    context->PoweredOn = TRUE;

    /* Best effort: a brightness failure must not fail D0 entry, the device
     * is otherwise healthy and controllable through the IOCTL path. */
    (VOID)AppleKblApplyBrightness(context, context->Brightness);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleKblEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(Device);

    UNREFERENCED_PARAMETER(TargetState);

    if (context->PoweredOn) {
        WRITE_REGISTER_ULONG(
            (PULONG)(context->Pwm.Base + APPLE_KBL_FPWM_CTRL),
            APPLE_KBL_FPWM_CTRL_STOP);
        /* Put ps_fpwm0 back the way firmware left it (usually power-gated)
         * so sleep does not leak the domain.  Best effort; ps_sio is shared
         * with the UART and is never lowered. */
        if (context->InitialFpwm0PsValid &&
            apple_pmgr_ps_target(context->InitialFpwm0Ps) !=
                APPLE_PMGR_PS_ACTIVE) {
            (VOID)AppleKblPowerDomainToMode(
                context, context->Platform->FpwmOffset,
                apple_pmgr_ps_target(context->InitialFpwm0Ps), NULL);
        }
        context->PoweredOn = FALSE;
    }
    return STATUS_SUCCESS;
}

VOID
AppleKblEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_KBL_DEVICE_CONTEXT context = AppleKblGetDeviceContext(device);
    PAPPLE_KBL_BRIGHTNESS payload;
    size_t bytes = 0u;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_APPLE_KBL_GET_BRIGHTNESS:
        status = WdfRequestRetrieveOutputBuffer(
            Request, sizeof(*payload), (PVOID *)&payload, NULL);
        if (!NT_SUCCESS(status))
            break;
        payload->Brightness = context->Brightness;
        payload->MaxBrightness = APPLE_KBL_MAX_BRIGHTNESS;
        bytes = sizeof(*payload);
        status = STATUS_SUCCESS;
        break;

    case IOCTL_APPLE_KBL_SET_BRIGHTNESS:
        status = WdfRequestRetrieveInputBuffer(
            Request, sizeof(*payload), (PVOID *)&payload, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = AppleKblApplyBrightness(context, payload->Brightness);
        break;

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}
