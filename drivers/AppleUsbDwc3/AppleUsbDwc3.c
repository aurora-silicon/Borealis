/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * KMDF integration skeleton for the Apple/Synopsys DWC3 dual-role USB
 * controller (ACPI\NTAS0040). The portable register/bit-packing contract
 * lives in AppleUsbDwc3Core.c/.h, ported verbatim from the MIT-licensed
 * m1n1 driver (see that file's header for the exact provenance and its
 * "deliberately UNKNOWN" list).
 *
 * This file is deliberately a SKELETON, not a working controller driver:
 * - Resource enumeration (finding the DWC3 register window and interrupt
 *   the PnP manager assigned from ACPI's _CRS) is real, ordinary KMDF code.
 *   It never guesses a physical address -- whatever the platform firmware
 *   publishes is what gets mapped.
 * - Everything past that -- reading GSNPSID, switching GCTL.PRTCAP to HOST,
 *   configuring the event ring, endpoint 0 -- needs register offsets the
 *   ported seam does not include (GCTL/GSNPSID/DCFG/DCTL/DEVTEN have no
 *   ported offset; only the *indexed* global registers, the endpoint-command
 *   block, and the TRB/event codecs are modeled) and the Apple-specific
 *   HCRST wrapper-ownership sequencing the seam's README explicitly flags
 *   as a live hazard, not host-testable pure logic. Every such call site is
 *   marked `NEEDS-HARDWARE:` and fails closed with STATUS_NOT_IMPLEMENTED
 *   rather than guessing an offset from general Synopsys DWC3 knowledge.
 */

#include "AppleUsbDwc3.h"

#ifndef APPLE_USB_DWC3_ENABLE_DIAGNOSTICS
#define APPLE_USB_DWC3_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_USB_DWC3_ENABLE_DIAGNOSTICS
#define DWC3_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleUsbDwc3: " _format, __VA_ARGS__))
#else
#define DWC3_LOG(_level, _format, ...) do { } while (0)
#endif

static NTSTATUS
AppleUsbDwc3MapResource(
    PAPPLE_USB_DWC3_MMIO_CONTEXT Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    if (Descriptor->u.Memory.Length == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Mmio->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                 Descriptor->u.Memory.Length,
                                 PAGE_READWRITE | PAGE_NOCACHE);
    if (Mmio->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Mmio->Length = Descriptor->u.Memory.Length;
    return STATUS_SUCCESS;
}

static VOID
AppleUsbDwc3UnmapResource(
    PAPPLE_USB_DWC3_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
        Mmio->Base = NULL;
        Mmio->Length = 0;
    }
}

/*
 * NEEDS-HARDWARE: bringing the controller up (validating GSNPSID, selecting
 * PRTCAP via GCTL, arming the event ring, enabling ep0) requires the fixed
 * GCTL/GSNPSID/DCFG/DCTL/DEVTEN register offsets and the Apple HCRST
 * wrapper-ownership sequence. None of that is in the ported seam
 * (drivers/AppleUsbDwc3/README.md SS7, mirrored in AppleUsbDwc3Core.h's file
 * comment): the seam only pins the *indexed* global registers
 * (GUSB2PHYCFG(n)/GUSB3PIPECTL(n)/GEVNTADRLO..COUNT(n)), the endpoint-command
 * block, and the TRB/event-word codecs -- all of which need a base register
 * this function does not have. Filling in the missing fixed offsets from
 * general Synopsys DWC3 knowledge instead of a live T6050 capture would be
 * exactly the guessed hardware constant this scaffold must not introduce.
 * This stub fails closed until that capture (or a further-ported
 * usb_dwc3_regs.h slice) exists.
 */
static NTSTATUS
AppleUsbDwc3BringUpController(
    PAPPLE_USB_DWC3_DEVICE_CONTEXT Context
    )
{
    UNREFERENCED_PARAMETER(Context);

    DWC3_LOG(DPFLTR_WARNING_LEVEL, "%s",
             "NEEDS-HARDWARE: controller bring-up (GSNPSID/GCTL.PRTCAP/"
             "event ring/ep0) is not implemented -- fixed register offsets "
             "are not in the ported seam, see AppleUsbDwc3Core.h\n");
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleUsbDwc3EvtDevicePrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_USB_DWC3_DEVICE_CONTEXT context = AppleUsbDwc3GetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    ULONG interruptResources = 0;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    RtlZeroMemory(&context->Mmio, sizeof(context->Mmio));
    context->HardwareMapped = FALSE;
    context->ControllerBroughtUp = FALSE;

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptResources++;
            continue;
        }
        if (descriptor->Type != CmResourceTypeMemory)
            continue;
        if (context->Mmio.Base != NULL) {
            /* A second memory descriptor (e.g. the usb-drd pipehandler
             * window) is plausible on real hardware but not modeled by
             * this skeleton yet. */
            DWC3_LOG(DPFLTR_WARNING_LEVEL, "%s",
                     "ignoring additional memory resource beyond the first\n");
            continue;
        }

        status = AppleUsbDwc3MapResource(&context->Mmio, descriptor);
        DWC3_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                 "resource PA=%08lx:%08lx length=0x%lx status=%08lx\n",
                 descriptor->u.Memory.Start.HighPart,
                 descriptor->u.Memory.Start.LowPart,
                 descriptor->u.Memory.Length, status);
        if (!NT_SUCCESS(status))
            goto Exit;
    }

    DWC3_LOG(DPFLTR_INFO_LEVEL, "resource interrupt-count=%lu\n",
             interruptResources);
    if (context->Mmio.Base == NULL) {
        DWC3_LOG(DPFLTR_ERROR_LEVEL, "%s",
                 "no memory resource assigned by ACPI \\_CRS\n");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    context->HardwareMapped = TRUE;

Exit:
    if (!NT_SUCCESS(status))
        AppleUsbDwc3UnmapResource(&context->Mmio);
    return status;
}

NTSTATUS
AppleUsbDwc3EvtDeviceReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_USB_DWC3_DEVICE_CONTEXT context = AppleUsbDwc3GetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    context->ControllerBroughtUp = FALSE;
    AppleUsbDwc3UnmapResource(&context->Mmio);
    context->HardwareMapped = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleUsbDwc3EvtDeviceD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_USB_DWC3_DEVICE_CONTEXT context = AppleUsbDwc3GetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    if (!context->HardwareMapped) {
        DWC3_LOG(DPFLTR_ERROR_LEVEL, "%s",
                 "D0Entry with no mapped MMIO window\n");
        return STATUS_DEVICE_NOT_READY;
    }

    status = AppleUsbDwc3BringUpController(context);
    context->ControllerBroughtUp = NT_SUCCESS(status);
    return status;
}

NTSTATUS
AppleUsbDwc3EvtDeviceD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_USB_DWC3_DEVICE_CONTEXT context = AppleUsbDwc3GetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    context->ControllerBroughtUp = FALSE;
    DWC3_LOG(DPFLTR_INFO_LEVEL,
             "D0Exit interrupts=%lu spurious=%lu\n",
             context->InterruptCount, context->SpuriousInterrupts);
    return STATUS_SUCCESS;
}

BOOLEAN
AppleUsbDwc3EvtInterruptIsr(
    WDFINTERRUPT Interrupt,
    ULONG MessageID
    )
{
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_USB_DWC3_DEVICE_CONTEXT context = AppleUsbDwc3GetContext(device);

    UNREFERENCED_PARAMETER(MessageID);

    /*
     * NEEDS-HARDWARE: with the controller never brought out of
     * STATUS_NOT_IMPLEMENTED (see AppleUsbDwc3BringUpController), DEVTEN
     * never unmasks any event and this line should never assert. If it
     * does, there is no known-safe way to read GEVNTCOUNT(0) or acknowledge
     * the event ring without the same missing fixed offsets, so this ISR
     * only counts the spurious interrupt and does not claim it.
     */
    context->SpuriousInterrupts++;
    DWC3_LOG(DPFLTR_WARNING_LEVEL, "%s",
             "NEEDS-HARDWARE: unexpected interrupt before controller "
             "bring-up; not claimed\n");
    return FALSE;
}

VOID
AppleUsbDwc3EvtInterruptDpc(
    WDFINTERRUPT Interrupt,
    WDFOBJECT AssociatedObject
    )
{
    UNREFERENCED_PARAMETER(Interrupt);
    UNREFERENCED_PARAMETER(AssociatedObject);
    /* Unreachable while AppleUsbDwc3EvtInterruptIsr never claims the line. */
}

NTSTATUS
AppleUsbDwc3EvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnpPowerCallbacks;
    WDF_OBJECT_ATTRIBUTES deviceAttributes;
    WDF_INTERRUPT_CONFIG interruptConfig;
    WDFDEVICE device;
    PAPPLE_USB_DWC3_DEVICE_CONTEXT context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);
    pnpPowerCallbacks.EvtDevicePrepareHardware =
        AppleUsbDwc3EvtDevicePrepareHardware;
    pnpPowerCallbacks.EvtDeviceReleaseHardware =
        AppleUsbDwc3EvtDeviceReleaseHardware;
    pnpPowerCallbacks.EvtDeviceD0Entry = AppleUsbDwc3EvtDeviceD0Entry;
    pnpPowerCallbacks.EvtDeviceD0Exit = AppleUsbDwc3EvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpPowerCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&deviceAttributes,
                                             APPLE_USB_DWC3_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &deviceAttributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleUsbDwc3GetContext(device);
    RtlZeroMemory(context, sizeof(*context));
    context->Device = device;
    context->RequestedRole = NTASI_DWC3_PRTCAP_HOST;

    WDF_INTERRUPT_CONFIG_INIT(&interruptConfig, AppleUsbDwc3EvtInterruptIsr,
                              AppleUsbDwc3EvtInterruptDpc);
    status = WdfInterruptCreate(device, &interruptConfig,
                                 WDF_NO_OBJECT_ATTRIBUTES, &context->Interrupt);
    if (!NT_SUCCESS(status)) {
        DWC3_LOG(DPFLTR_ERROR_LEVEL, "WdfInterruptCreate failed 0x%08lx\n",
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

    WDF_DRIVER_CONFIG_INIT(&config, AppleUsbDwc3EvtDeviceAdd);
    status = WdfDriverCreate(DriverObject, RegistryPath,
                              WDF_NO_OBJECT_ATTRIBUTES, &config,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        DWC3_LOG(DPFLTR_ERROR_LEVEL, "WdfDriverCreate failed 0x%08lx\n",
                 status);
    }
    return status;
}
