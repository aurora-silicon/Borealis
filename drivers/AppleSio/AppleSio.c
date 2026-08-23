/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* KMDF shell for Apple SIO. The portable firmware-data codec lives in
 * AppleSioCore; hardware bring-up still needs an ACPI/ADT contract and an
 * RTKit transport. */

#include "AppleSio.h"

#ifndef APPLE_SIO_ENABLE_DIAGNOSTICS
#define APPLE_SIO_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SIO_ENABLE_DIAGNOSTICS
#define SIO_LOG(_level, _format, ...)                                           \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                   \
               "AppleSio: " _format, __VA_ARGS__))
#else
#define SIO_LOG(_level, _format, ...) do { } while (0)
#endif

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSioEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSioEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDFDEVICE device;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSioEvtPrepareHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    return WdfDeviceCreate(&DeviceInit, WDF_NO_OBJECT_ATTRIBUTES, &device);
}

NTSTATUS
AppleSioEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG interruptResourceCount = 0;
    ULONG memoryResourceCount = 0;
    ULONG index;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(ResourcesRaw);

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type == CmResourceTypeInterrupt) {
            interruptResourceCount++;
            continue;
        }

        if (descriptor->Type == CmResourceTypeMemory)
            memoryResourceCount++;
    }

    SIO_LOG(DPFLTR_INFO_LEVEL,
             "resource memory-count=%lu interrupt-count=%lu\n",
             memoryResourceCount, interruptResourceCount);

    SIO_LOG(DPFLTR_WARNING_LEVEL, "%s",
             "ADT copy-rule sourcing and RTKit bring-up are not implemented\n");
    return STATUS_NOT_IMPLEMENTED;
}
