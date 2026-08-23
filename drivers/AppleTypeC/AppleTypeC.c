/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * KMDF integration skeleton for the TI TPS6598x USB-PD + Type-C mux
 * controller (ACPI\NTAS0041). The portable register/4CC-command contract
 * lives in AppleTypeCCore.c/.h, ported verbatim from the MIT-licensed m1n1
 * driver (see that file's header for the exact provenance and byte-order
 * derivation).
 *
 * This file is deliberately a SKELETON, not a working Type-C driver.
 * TPS6598x is register-addressed by 8-bit index over a transport -- I2C on
 * most machines, SPMI on some (AppleTypeCCore.h's "Left to the runtime"
 * section) -- and this driver does not open either transport:
 * - I2C: the ACPI\NTAS0041 device's \_CRS I2cSerialBus() connection
 *   resource is detected (real, standard KMDF/SPB resource-list code, no
 *   invented IDs), but no WDFIOTARGET is opened against it. Opening the SPB
 *   I2C target and issuing the actual register reads/writes belongs to
 *   apple-i2c-core's PASemi I2C FIFO codec, a separate driver directory
 *   (`AppleI2c`), not duplicated here.
 * - SPMI: the register-select indirection (`TPS_SPMI_REG_SELECT`/`_DATA`)
 *   rides on apple-spmi-core's command/reply codec, also a separate driver
 *   directory (`AppleSpmi`).
 *
 * Every TPS6598x command exchange (`ntasi_tps6598x_cmd_encode`/`_decode`,
 * the CMD1/DATA1 protocol) is therefore `NEEDS-HARDWARE:` and fails closed
 * with STATUS_NOT_IMPLEMENTED -- there is no transport this driver actually
 * drives yet to carry it.
 */

#include "AppleTypeC.h"

#ifndef APPLE_TYPEC_ENABLE_DIAGNOSTICS
#define APPLE_TYPEC_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_TYPEC_ENABLE_DIAGNOSTICS
#define TYPEC_LOG(_level, _format, ...)                                     \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleTypeC: " _format, __VA_ARGS__))
#else
#define TYPEC_LOG(_level, _format, ...) do { } while (0)
#endif

/*
 * NEEDS-HARDWARE: issuing a TPS6598x command (writing DATA1/CMD1, polling
 * CMD1 via ntasi_tps6598x_cmd1_status, reading DATA1 back) requires an open
 * I2C or SPMI transport this skeleton does not create -- see the file
 * comment above. This stub demonstrates the intended call shape using the
 * ported codec (ntasi_tps6598x_cmd_encode/_cmd1_status) without ever
 * touching a real register, and fails closed.
 */
static NTSTATUS
AppleTypeCIssueCommand(
    PAPPLE_TYPEC_DEVICE_CONTEXT Context,
    const char Command[4]
    )
{
    uint32_t encoded = ntasi_tps6598x_cmd_encode(Command);

    UNREFERENCED_PARAMETER(Context);
    TYPEC_LOG(DPFLTR_WARNING_LEVEL,
              "NEEDS-HARDWARE: command 0x%08x not issued -- no I2C/SPMI "
              "transport is opened by this skeleton\n", encoded);
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleTypeCEvtDevicePrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_TYPEC_DEVICE_CONTEXT context = AppleTypeCGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    context->I2cConnectionFound = FALSE;
    context->I2cConnectionIdLowPart = 0;
    context->I2cConnectionIdHighPart = 0;
    context->InterruptResourceCount = 0;

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type == CmResourceTypeInterrupt) {
            context->InterruptResourceCount++;
            continue;
        }
        if (descriptor->Type != CmResourceTypeConnection)
            continue;
        if (descriptor->u.Connection.Class !=
                CM_RESOURCE_CONNECTION_CLASS_SERIAL ||
            descriptor->u.Connection.Type !=
                CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C)
            continue;

        context->I2cConnectionFound = TRUE;
        context->I2cConnectionIdLowPart = descriptor->u.Connection.IdLowPart;
        context->I2cConnectionIdHighPart = descriptor->u.Connection.IdHighPart;
        TYPEC_LOG(DPFLTR_INFO_LEVEL,
                  "I2C connection resource id=%08lx:%08lx\n",
                  context->I2cConnectionIdHighPart,
                  context->I2cConnectionIdLowPart);
    }

    TYPEC_LOG(DPFLTR_INFO_LEVEL,
              "resources: i2c-connection=%u interrupt-count=%lu\n",
              context->I2cConnectionFound, context->InterruptResourceCount);

    if (!context->I2cConnectionFound) {
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "%s",
                  "no I2C connection resource in \\_CRS -- an SPMI-attached "
                  "TPS6598x is out of scope for this skeleton, see README\n");
    }

    /* No hardware is actually opened, so there is nothing to fail on here:
     * the device can enter D0 in the "detected resources, drove nothing"
     * state described in the README. */
    return STATUS_SUCCESS;
}

NTSTATUS
AppleTypeCEvtDeviceReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_TYPEC_DEVICE_CONTEXT context = AppleTypeCGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    context->I2cConnectionFound = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleTypeCEvtDeviceD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_TYPEC_DEVICE_CONTEXT context = AppleTypeCGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    /* "SSPS" (tps6598x_powerup, tps6598x.c:264) is the first command
     * tps6598x.c ever issues; demonstrating the call shape here, not
     * actually driving hardware -- see AppleTypeCIssueCommand. */
    status = AppleTypeCIssueCommand(context, "SSPS");
    UNREFERENCED_PARAMETER(status);

    /* Unlike AppleUsbDwc3, D0Entry does not propagate the NEEDS-HARDWARE
     * failure: no destructive or unsafe operation was attempted (no
     * transport was opened, let alone written to), so there is nothing to
     * roll back. The device simply has no working command path yet. */
    return STATUS_SUCCESS;
}

NTSTATUS
AppleTypeCEvtDeviceD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_TYPEC_DEVICE_CONTEXT context = AppleTypeCGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    TYPEC_LOG(DPFLTR_INFO_LEVEL, "D0Exit interrupts=%lu\n",
              context->InterruptCount);
    return STATUS_SUCCESS;
}

BOOLEAN
AppleTypeCEvtInterruptIsr(
    WDFINTERRUPT Interrupt,
    ULONG MessageID
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_TYPEC_DEVICE_CONTEXT context = AppleTypeCGetContext(device);

    UNREFERENCED_PARAMETER(MessageID);

    /*
     * NEEDS-HARDWARE: INT_EVENT1 (TPS_REG_INT_EVENT1, AppleTypeCCore.h)
     * would need to be read back over the (unopened) transport to know
     * which event fired, and INT_CLEAR1 written to acknowledge it. This
     * skeleton never unmasks any TPS6598x interrupt, so this line should
     * never assert; if it does, there is nothing safe to do but count it.
     */
    context->InterruptCount++;
    TYPEC_LOG(DPFLTR_WARNING_LEVEL, "%s",
              "NEEDS-HARDWARE: unexpected interrupt; not claimed\n");
    return FALSE;
}

VOID
AppleTypeCEvtInterruptDpc(
    WDFINTERRUPT Interrupt,
    WDFOBJECT AssociatedObject
    )
{
    UNREFERENCED_PARAMETER(Interrupt);
    UNREFERENCED_PARAMETER(AssociatedObject);
    /* Unreachable while AppleTypeCEvtInterruptIsr never claims the line. */
}

NTSTATUS
AppleTypeCEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpPowerCallbacks;
    WDF_OBJECT_ATTRIBUTES deviceAttributes;
    WDF_INTERRUPT_CONFIG interruptConfig;
    WDFDEVICE device;
    PAPPLE_TYPEC_DEVICE_CONTEXT context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);
    pnpPowerCallbacks.EvtDevicePrepareHardware =
        AppleTypeCEvtDevicePrepareHardware;
    pnpPowerCallbacks.EvtDeviceReleaseHardware =
        AppleTypeCEvtDeviceReleaseHardware;
    pnpPowerCallbacks.EvtDeviceD0Entry = AppleTypeCEvtDeviceD0Entry;
    pnpPowerCallbacks.EvtDeviceD0Exit = AppleTypeCEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpPowerCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&deviceAttributes,
                                             APPLE_TYPEC_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &deviceAttributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleTypeCGetContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;

    WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, AppleTypeCEvtInterruptIsr,
                              AppleTypeCEvtInterruptDpc);
    status = WdfInterruptCreate(device, &interruptConfig,
                                 WDF_NO_OBJECT_ATTRIBUTES, &context->Interrupt);
    if (!NT_SUCCESS(status)) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "WdfInterruptCreate failed 0x%08lx\n",
                  status);
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    WDF_DRIVER_CONFIG_INIT(&config, AppleTypeCEvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath,
                              WDF_NO_OBJECT_ATTRIBUTES, &config,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "WdfDriverCreate failed 0x%08lx\n",
                  status);
    }
    return status;
}
