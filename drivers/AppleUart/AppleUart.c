/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * ARM64 KMDF bring-up skeleton for the Apple serial UART (ACPI\NTAS0022).
 *
 * The wire-level register layout and baud-divider arithmetic for both
 * hardware variants (s5l debug UART and the T6050 dockchannel boot console)
 * live in the portable, host-tested AppleUartCore module -- see
 * AppleUartCore.c/.h and tests/. This file is only the WDF glue: device
 * creation, generic ACPI resource mapping, and D0 power-state transitions.
 *
 * Everything that requires knowing the real T6050 firmware description --
 * which UART variant a given ACPI node is, the reference clock path, and
 * any transmit/receive timing or retry strategy -- is stubbed and marked
 * `NEEDS-HARDWARE`. This driver has not been built or run on real Apple
 * Silicon hardware; nothing here should be treated as validated.
 */

#include "AppleUart.h"

#ifndef APPLE_UART_ENABLE_DIAGNOSTICS
#define APPLE_UART_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_UART_ENABLE_DIAGNOSTICS
#define UART_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleUart: " _format, __VA_ARGS__))
#else
#define UART_LOG(_level, _format, ...) do { } while (0)
#endif

static uint32_t
AppleUartRead32(
    PAPPLE_UART_MMIO_CONTEXT Mmio,
    uint32_t Offset
    )
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Mmio->Base + Offset));
}

static VOID
AppleUartWrite32(
    PAPPLE_UART_MMIO_CONTEXT Mmio,
    uint32_t Offset,
    uint32_t Value
    )
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Mmio->Base + Offset), Value);
}

static NTSTATUS
AppleUartMapResource(
    PAPPLE_UART_MMIO_CONTEXT Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    Mmio->Length = Descriptor->u.Memory.Length;
    Mmio->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                Descriptor->u.Memory.Length,
                                PAGE_READWRITE | PAGE_NOCACHE);
    return Mmio->Base != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static VOID
AppleUartUnmapResource(
    PAPPLE_UART_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
        Mmio->Base = NULL;
        Mmio->Length = 0;
    }
}

/*
 * s5l-variant baud programming. Wires the portable core's verified divider
 * math to the real UBRDIV register; safe to call once the correct MMIO base
 * is mapped, but nothing calls it yet -- see AppleUartEvtD0Entry. Deliberately
 * not wired into any Evt* path: issuing a real MMIO write based on the
 * unverified IsDockChannel/variant guess would violate the fail-closed rule.
 * Kept as a reference implementation for whoever wires up real bring-up;
 * expect an unreferenced-function warning here until that happens.
 */
static NTSTATUS
AppleUartSetBaud(
    PAPPLE_UART_CONTEXT Context,
    uint32_t Baud
    )
{
    uint32_t divider;

    if (Context->IsDockChannel)
        return STATUS_NOT_SUPPORTED;

    divider = apple_uart_ubrdiv(APPLE_UART_CLOCK_HZ, Baud);
    if (divider == UINT32_MAX)
        return STATUS_INVALID_PARAMETER;

    AppleUartWrite32(&Context->Mmio, APPLE_UART_UBRDIV, divider);
    UART_LOG(DPFLTR_INFO_LEVEL, "stage=set-baud baud=%lu divider=%lu\n",
             (ULONG)Baud, (ULONG)divider);
    return STATUS_SUCCESS;
}

/*
 * NEEDS-HARDWARE: byte-level transmit/receive. The register bit layouts and
 * status decoders below (apple_uart_tx_ready/apple_dockchannel_tx_ready,
 * etc.) are verified against m1n1 by the host tests, but the seam models no
 * timing, retry, or interrupt strategy -- m1n1 itself only busy-polls at
 * boot. Inventing a poll count or timeout here would be a guessed hardware
 * constant, which the scaffold rules forbid. These fail closed until a real
 * timing/interrupt design is validated on hardware.
 */
static NTSTATUS
AppleUartTransmitByte(
    PAPPLE_UART_CONTEXT Context,
    UCHAR Byte
    )
{
    UNREFERENCED_PARAMETER(Byte);

    if (!Context->HardwareReady)
        return STATUS_DEVICE_NOT_READY;

    if (Context->IsDockChannel) {
        uint32_t txFree = AppleUartRead32(&Context->Mmio,
                                          APPLE_DOCKCHANNEL_DATA_TX_FREE);

        if (!apple_dockchannel_tx_ready(txFree))
            return STATUS_DEVICE_BUSY;
    } else {
        uint32_t status = AppleUartRead32(&Context->Mmio,
                                          APPLE_UART_UTRSTAT);

        if (!apple_uart_tx_ready(status))
            return STATUS_DEVICE_BUSY;
    }

    // NEEDS-HARDWARE: the actual UTXH/DATA_TX8 write and any wait-for-drain
    // sequencing is not implemented; unverified on real hardware.
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleUartEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleUartEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_UART_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleUartEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleUartEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleUartEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleUartEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_UART_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleUartGetContext(device);
    context->Device = device;
    context->IsDockChannel = FALSE;
    context->HardwareReady = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleUartEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_UART_CONTEXT context = AppleUartGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG interruptResources = 0;
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    context->HardwareReady = FALSE;
    context->BytesTransmitted = 0;
    context->BytesReceived = 0;
    context->TransferErrors = 0;
    RtlZeroMemory(&context->Mmio, sizeof(context->Mmio));

    /*
     * NEEDS-HARDWARE: which resource index is the UART's register block,
     * how many memory resources ACPI\NTAS0022 actually enumerates, and
     * whether an interrupt resource is even present are all unverified
     * without real hardware. This maps the first CmResourceTypeMemory
     * descriptor unconditionally and otherwise only counts what it sees.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptResources++;
            continue;
        }
        if (descriptor->Type != CmResourceTypeMemory || context->Mmio.Base != NULL)
            continue;

        status = AppleUartMapResource(&context->Mmio, descriptor);
        UART_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                 "resource PA=%08lx:%08lx length=0x%lx status=%08lx\n",
                 descriptor->u.Memory.Start.HighPart,
                 descriptor->u.Memory.Start.LowPart,
                 descriptor->u.Memory.Length, status);
        if (!NT_SUCCESS(status))
            goto Exit;
    }

    UART_LOG(DPFLTR_INFO_LEVEL, "resource interrupt-count=%lu\n",
             interruptResources);
    if (context->Mmio.Base == NULL) {
        UART_LOG(DPFLTR_ERROR_LEVEL, "%s", "missing memory resource\n");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status))
        AppleUartUnmapResource(&context->Mmio);
    return status;
}

NTSTATUS
AppleUartEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_UART_CONTEXT context = AppleUartGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    context->HardwareReady = FALSE;
    AppleUartUnmapResource(&context->Mmio);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleUartEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_UART_CONTEXT context = AppleUartGetContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    /*
     * NEEDS-HARDWARE: programming UBRDIV/UCON/UFCON (s5l) or bringing up
     * the dockchannel FIFO requires knowing the real variant and, for s5l,
     * a working 24 MHz reference clock path -- neither is validated here.
     * The device starts in an inert state; AppleUartSetBaud/TransmitByte
     * remain unreachable from any I/O path until a real bring-up sequence
     * exists.
     */
    context->HardwareReady = FALSE;
    UART_LOG(DPFLTR_INFO_LEVEL, "%s",
             "stage=d0-entry hardware-bringup=not-implemented\n");
    return STATUS_SUCCESS;
}

NTSTATUS
AppleUartEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_UART_CONTEXT context = AppleUartGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    context->HardwareReady = FALSE;
    UART_LOG(DPFLTR_INFO_LEVEL,
             "stage=d0-exit tx-bytes=%lu rx-bytes=%lu errors=%lu\n",
             context->BytesTransmitted, context->BytesReceived,
             context->TransferErrors);
    return STATUS_SUCCESS;
}
