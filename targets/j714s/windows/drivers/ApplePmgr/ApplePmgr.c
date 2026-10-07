/* SPDX-License-Identifier: MIT */

#include "ApplePmgr.h"

static
NTSTATUS
ApplePmgrMapResource(
    _Inout_ PAPPLE_PMGR_MMIO_CONTEXT Target,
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

static
VOID
ApplePmgrUnmapResource(
    _Inout_ PAPPLE_PMGR_MMIO_CONTEXT Target
    )
{
    if (Target->Base != NULL) {
        MmUnmapIoSpace(Target->Base, Target->Length);
        Target->Base = NULL;
        Target->Length = 0;
    }
}

NTSTATUS
ApplePmgrSetDevicePowerState(
    _In_ PAPPLE_PMGR_CONTEXT Context,
    _In_ ULONG Offset,
    _In_ UINT8 TargetMode
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Offset);
    UNREFERENCED_PARAMETER(TargetMode);

    /*
     * NEEDS-HARDWARE: ApplePmgrCore's apple_pmgr_set_mode_value() /
     * apple_pmgr_mode_reached() are ready to drive this MMIO read-modify-
     * write-poll sequence, but we do not have a hardware-verified PS
     * register offset for any device block, nor the ADT/ACPI-equivalent
     * property that supplies it on this platform. Guessing an offset here
     * would silently power-gate or reset the wrong SoC block. Fail closed
     * until that mapping is confirmed on real hardware.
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

    WDF_DRIVER_CONFIG_INIT(&config, ApplePmgrEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
ApplePmgrEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_PMGR_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = ApplePmgrEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = ApplePmgrEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = ApplePmgrEvtD0Entry;
    callbacks.EvtDeviceD0Exit = ApplePmgrEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_PMGR_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = ApplePmgrGetContext(device);
    context->Device = device;
    return STATUS_SUCCESS;
}

NTSTATUS
ApplePmgrEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_PMGR_CONTEXT context = ApplePmgrGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    RtlZeroMemory(&context->Pmgr, sizeof(context->Pmgr));

    /*
     * NEEDS-HARDWARE: we accept the first memory resource ACPI hands us as
     * "the" PMGR MMIO window. A real j-series platform may expose more than
     * one PMGR-related range (or none, if PMGR is only reachable indirectly);
     * without hardware/ACPI table evidence we cannot disambiguate beyond
     * "first memory resource", and we do not interpret any offset within it.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;

        status = ApplePmgrMapResource(&context->Pmgr, descriptor);
        break;
    }

    if (context->Pmgr.Base == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status))
        ApplePmgrUnmapResource(&context->Pmgr);
    return status;
}

NTSTATUS
ApplePmgrEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_PMGR_CONTEXT context = ApplePmgrGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    ApplePmgrUnmapResource(&context->Pmgr);
    return STATUS_SUCCESS;
}

NTSTATUS
ApplePmgrEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);

    /* NEEDS-HARDWARE: no device power-state transitions are issued yet;
     * see ApplePmgrSetDevicePowerState(). */
    return STATUS_SUCCESS;
}

NTSTATUS
ApplePmgrEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(TargetState);
    return STATUS_SUCCESS;
}
