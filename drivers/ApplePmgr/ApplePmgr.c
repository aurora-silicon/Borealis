/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "ApplePmgr.h"

static
NTSTATUS
ApplePmgrMapResource(
    _Inout_ PAPPLE_PMGR_CONTEXT Context,
    _In_ PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    if (Descriptor->u.Memory.Length == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Context->Registers = (PUCHAR)MmMapIoSpaceEx(
        Descriptor->u.Memory.Start, Descriptor->u.Memory.Length,
        PAGE_READWRITE | PAGE_NOCACHE);
    if (Context->Registers == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Context->RegistersLength = Descriptor->u.Memory.Length;
    return STATUS_SUCCESS;
}

static
VOID
ApplePmgrUnmapResource(
    _Inout_ PAPPLE_PMGR_CONTEXT Context
    )
{
    if (Context->Registers != NULL) {
        MmUnmapIoSpace(Context->Registers, Context->RegistersLength);
        Context->Registers = NULL;
        Context->RegistersLength = 0u;
    }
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
    WDFDEVICE device;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = ApplePmgrEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = ApplePmgrEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_PMGR_CONTEXT);
    return WdfDeviceCreate(&DeviceInit, &attributes, &device);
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
    context->Registers = NULL;
    context->RegistersLength = 0u;

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;

        status = ApplePmgrMapResource(context, descriptor);
        break;
    }

    if (context->Registers == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status))
        ApplePmgrUnmapResource(context);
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
    ApplePmgrUnmapResource(context);
    return STATUS_SUCCESS;
}
