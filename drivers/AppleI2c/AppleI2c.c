/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* KMDF shell for the Apple/PASemi I2C controller. The host-tested FIFO codec
 * lives in AppleI2cCore; hardware transport awaits a PMGR and ACPI contract. */

#include "AppleI2c.h"

static NTSTATUS
AppleI2cMapResource(
    PAPPLE_I2C_CONTEXT Context,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    if (Descriptor->u.Memory.Length == 0u)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Context->Registers = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                        Descriptor->u.Memory.Length,
                                        PAGE_READWRITE | PAGE_NOCACHE);
    if (Context->Registers == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Context->RegistersLength = Descriptor->u.Memory.Length;
    return STATUS_SUCCESS;
}

static VOID
AppleI2cUnmapResource(
    PAPPLE_I2C_CONTEXT Context
    )
{
    if (Context->Registers != NULL) {
        MmUnmapIoSpace(Context->Registers, Context->RegistersLength);
        Context->Registers = NULL;
        Context->RegistersLength = 0;
    }
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleI2cEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleI2cEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDFDEVICE device;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleI2cEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleI2cEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_I2C_CONTEXT);
    return WdfDeviceCreate(&DeviceInit, &attributes, &device);
}

NTSTATUS
AppleI2cEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_I2C_CONTEXT context = AppleI2cGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    context->Registers = NULL;
    context->RegistersLength = 0;

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;

        status = AppleI2cMapResource(context, descriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
        break;
    }

    if (context->Registers == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status))
        AppleI2cUnmapResource(context);
    return status;
}

NTSTATUS
AppleI2cEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_I2C_CONTEXT context = AppleI2cGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    AppleI2cUnmapResource(context);
    return STATUS_SUCCESS;
}
