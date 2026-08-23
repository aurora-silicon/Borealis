/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- DriverEntry. Standard KMDF driver-object bring-up: this is
 * the one file with essentially nothing GPU-specific in it (no TODO_GPU
 * here), because a KMDF driver object's own lifecycle never touches
 * hardware -- AddDevice (device.c) is where the real work, and the real
 * TODO_GPU() stubs, start.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    NTSTATUS status;

    /*
     * KMDF, non-WDDM: WdfDriverCreate with no WDF_DRIVER_CONFIG PnP power
     * class beyond the default -- this driver is a plain function driver
     * for a bus-enumerated (ACPI) device, exactly like any other KMDF
     * device driver, per README.md SS1 "why not WDDM". There is no
     * DxgkInitialize/DxgkInterruptRoutine anywhere in this tree.
     */
    WDF_DRIVER_CONFIG_INIT(&config, AgxkmdEvtDeviceAdd);
    config.DriverPoolTag = 'MKGA'; /* "AGKM" reversed-byte tag for allocation
                                     * tracking (WDK convention: readable as
                                     * ASCII in a memory dump). */

    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config,
                              WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                    "agxkmd: WdfDriverCreate failed: 0x%08X\n", status);
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdEvtDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);

    /* All the actual device/queue/interface setup lives in device.c, kept
     * separate from DriverEntry/EvtDeviceAdd's WDF-object plumbing. */
    return AgxkmdCreateDevice(DeviceInit);
}
