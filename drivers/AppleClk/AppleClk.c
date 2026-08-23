/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * KMDF integration skeleton for the Apple MCA (audio) clock-switch ACPI node
 * (ACPI\NTAS0060).
 *
 * AppleClkCore.c/.h is the portable, host-tested contract logic ported from
 * m1n1 (repos/m1n1/src/clk.c): the CLK_MUX field position, the
 * NCO_BASE/NUM_NCOS constants, and the per-mux read-modify-write value
 * clk_set_mca_muxes() computes. It touches no MMIO, interrupts, or ADT/ACPI
 * data -- that plumbing is this file's job, and it is deliberately
 * incomplete: which ACPI memory resource actually corresponds to
 * `/arm-io/mca-switch`, and the register I/O itself, are both ADT/board
 * facts this repository has not captured from real hardware. Both are
 * marked NEEDS-HARDWARE and fail closed with STATUS_NOT_IMPLEMENTED rather
 * than guessing.
 */

#include "AppleClk.h"

#ifndef APPLE_CLK_ENABLE_DIAGNOSTICS
#define APPLE_CLK_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_CLK_ENABLE_DIAGNOSTICS
#define CLK_LOG(_level, _format, ...)                                          \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                  \
               "AppleClk: " _format, __VA_ARGS__))
#else
#define CLK_LOG(_level, _format, ...) do { } while (0)
#endif

/* Mechanical WDF resource-list mapping helper -- generic, not a guessed
 * constant. Modeled on AppleSpi3Diag's / AppleDart's equivalent helpers. */
static NTSTATUS
AppleClkMapResource(
    _Inout_ PAPPLE_CLK_MMIO_CONTEXT Target,
    _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    if (Descriptor->u.Memory.Length == 0)
        return STATUS_INVALID_PARAMETER;

    Target->Base = (PUCHAR)MmMapIoSpaceEx(
        Descriptor->u.Memory.Start, Descriptor->u.Memory.Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (Target->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Target->Length = Descriptor->u.Memory.Length;
    return STATUS_SUCCESS;
}

static VOID
AppleClkUnmapResource(
    _Inout_ PAPPLE_CLK_MMIO_CONTEXT Target
    )
{
    if (Target->Base != NULL) {
        MmUnmapIoSpace(Target->Base, Target->Length);
        Target->Base = NULL;
        Target->Length = 0;
    }
}

NTSTATUS
AppleClkProgramMcaMuxes(
    _In_ PAPPLE_CLK_DEVICE_CONTEXT Context
    )
{
    UNREFERENCED_PARAMETER(Context);

    /*
     * NEEDS-HARDWARE: AppleClkCore's ntasi_clk_mca_mux_write_value() /
     * ntasi_clk_mca_mux_offset() / ntasi_clk_mca_mux_count() are ready to
     * drive this MMIO read-modify-write loop (one per mux register), but two
     * facts are not yet hardware-verified: whether the memory resource
     * mapped into Context->MacSwitch in AppleClkEvtPrepareHardware really is
     * the `/arm-io/mca-switch` window (see that function's NEEDS-HARDWARE
     * note), and the register access itself. Guessing either risks
     * mis-muxing the audio clock switch on real hardware. Fail closed
     * instead.
     */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleClkEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleClkEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_CLK_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleClkEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleClkEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                             APPLE_CLK_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleClkGetContext(device);
    context->Device = device;
    context->MuxCount = 0;
    context->HardwareReady = FALSE;

    return STATUS_SUCCESS;
}

NTSTATUS
AppleClkEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_CLK_DEVICE_CONTEXT context = AppleClkGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    context->HardwareReady = FALSE;
    context->MuxCount = 0;
    RtlZeroMemory(&context->MacSwitch, sizeof(context->MacSwitch));

    /*
     * Generic resource-list walk and mapping: mechanical WDF plumbing, not a
     * guessed hardware constant. We accept the first CmResourceTypeMemory
     * resource ACPI hands us as "the" mca-switch window, matching m1n1's
     * single `reg` property (clk.c:25); a real j-series platform's ACPI
     * description of this node has not been captured, so "first (and only)
     * memory resource" is an assumption pending hardware confirmation, not a
     * verified fact.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type != CmResourceTypeMemory) {
            CLK_LOG(DPFLTR_INFO_LEVEL,
                     "resource[%lu] type=%u ignored (not memory)\n", index,
                     descriptor->Type);
            continue;
        }

        CLK_LOG(DPFLTR_INFO_LEVEL,
                 "resource[%lu] memory PA=%08lx:%08lx length=0x%lx "
                 "assumed-role=mca-switch\n", index,
                 descriptor->u.Memory.Start.HighPart,
                 descriptor->u.Memory.Start.LowPart,
                 descriptor->u.Memory.Length);

        status = AppleClkMapResource(&context->MacSwitch, descriptor);
        if (!NT_SUCCESS(status)) {
            CLK_LOG(DPFLTR_ERROR_LEVEL,
                     "resource[%lu] map failed status=%08lx\n", index,
                     status);
            goto Exit;
        }
        break;
    }

    if (context->MacSwitch.Base == NULL) {
        CLK_LOG(DPFLTR_ERROR_LEVEL, "%s",
                 "no memory resource found for mca-switch window\n");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    /* Derived purely from the ACPI-reported window length -- ADT-equivalent
     * structural fact (clk.c:33: mca_clk_size / 4), not a guessed constant.
     * Logged only; nothing is programmed yet (see AppleClkProgramMcaMuxes). */
    context->MuxCount = (ULONG)ntasi_clk_mca_mux_count(context->MacSwitch.Length);
    CLK_LOG(DPFLTR_INFO_LEVEL, "mca-switch window length=0x%lx implies %lu mux register(s)\n",
             context->MacSwitch.Length, context->MuxCount);

    // NEEDS-HARDWARE: whether the mapped memory resource really is the
    // `/arm-io/mca-switch` window (the positional assumption above is
    // unverified), and the mux register read-modify-write sequence itself
    // (AppleClkProgramMcaMuxes), are both ADT/board facts this repository
    // has not captured from real T-series hardware (see AppleClkCore.h
    // provenance comments and README.md "Open questions"). Fail closed
    // instead of guessing.
    CLK_LOG(DPFLTR_ERROR_LEVEL, "%s",
             "stage=prepare-hardware NEEDS-HARDWARE: mca-switch resource "
             "identity is an unverified ADT fact; not programming hardware\n");
    status = STATUS_NOT_IMPLEMENTED;

Exit:
    if (!NT_SUCCESS(status))
        AppleClkUnmapResource(&context->MacSwitch);
    return status;
}

NTSTATUS
AppleClkEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_CLK_DEVICE_CONTEXT context = AppleClkGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    context->HardwareReady = FALSE;
    AppleClkUnmapResource(&context->MacSwitch);
    return STATUS_SUCCESS;
}
