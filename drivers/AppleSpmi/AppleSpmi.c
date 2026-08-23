/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "AppleSpmi.h"

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSpmiEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSpmiEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSpmiEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleSpmiEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_SPMI_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    return STATUS_SUCCESS;
}

NTSTATUS
AppleSpmiEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SPMI_CONTEXT context = AppleSpmiGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    RtlZeroMemory(&context->Registers, sizeof(context->Registers));

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;
        if (descriptor->u.Memory.Length == 0u) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Exit;
        }

        context->Registers.Base = (PUCHAR)MmMapIoSpaceEx(
            descriptor->u.Memory.Start, descriptor->u.Memory.Length,
            PAGE_READWRITE | PAGE_NOCACHE);
        if (context->Registers.Base == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto Exit;
        }
        context->Registers.Length = descriptor->u.Memory.Length;
        break;
    }

    if (context->Registers.Base == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status) && context->Registers.Base != NULL) {
        MmUnmapIoSpace(context->Registers.Base, context->Registers.Length);
        RtlZeroMemory(&context->Registers, sizeof(context->Registers));
    }
    return status;
}

NTSTATUS
AppleSpmiEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SPMI_CONTEXT context = AppleSpmiGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    if (context->Registers.Base != NULL) {
        MmUnmapIoSpace(context->Registers.Base, context->Registers.Length);
        RtlZeroMemory(&context->Registers, sizeof(context->Registers));
    }
    return STATUS_SUCCESS;
}
