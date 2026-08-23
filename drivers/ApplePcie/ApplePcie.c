/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* KMDF shell for Apple's PCIe root complex. Address arithmetic lives in
 * ApplePcieCore; bring-up awaits an ACPI/ADT topology contract. */

#include "ApplePcie.h"

#ifndef APPLE_PCIE_ENABLE_DIAGNOSTICS
#define APPLE_PCIE_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_PCIE_ENABLE_DIAGNOSTICS
#define PCIE_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "ApplePcie: " _format, __VA_ARGS__))
#else
#define PCIE_LOG(_level, _format, ...) do { } while (0)
#endif

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, ApplePcieEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
ApplePcieEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDFDEVICE device;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = ApplePcieEvtPrepareHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    return WdfDeviceCreate(&DeviceInit, WDF_NO_OBJECT_ATTRIBUTES, &device);
}

NTSTATUS
ApplePcieEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG interruptResourceCount = 0u;
    ULONG memoryResourceCount = 0u;
    ULONG index;

    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(ResourcesRaw);

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        if (descriptor->Type == CmResourceTypeInterrupt)
            interruptResourceCount++;
        else if (descriptor->Type == CmResourceTypeMemory)
            memoryResourceCount++;
    }

    PCIE_LOG(DPFLTR_INFO_LEVEL,
             "resource memory-count=%lu interrupt-count=%lu\n",
             memoryResourceCount, interruptResourceCount);

    PCIE_LOG(DPFLTR_ERROR_LEVEL, "%s",
             "ECAM/port/PHY topology is unavailable; bring-up is not implemented\n");
    return STATUS_NOT_IMPLEMENTED;
}
