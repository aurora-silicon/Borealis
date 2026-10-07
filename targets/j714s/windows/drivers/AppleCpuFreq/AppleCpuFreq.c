/* SPDX-License-Identifier: MIT */

#include "AppleCpuFreq.h"

static NTSTATUS
AppleCpuFreqMapResource(
    PAPPLE_CPUFREQ_MMIO_CONTEXT Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    if (Descriptor->u.Memory.Length == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    Mmio->Length = Descriptor->u.Memory.Length;
    Mmio->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                Descriptor->u.Memory.Length,
                                PAGE_READWRITE | PAGE_NOCACHE);
    return Mmio->Base != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static VOID
AppleCpuFreqUnmapResource(
    PAPPLE_CPUFREQ_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
        Mmio->Base = NULL;
        Mmio->Length = 0;
    }
}

/*
 * NEEDS-HARDWARE: this is the entry point a power-management IOCTL or a
 * processor-idle/CPPC callback would eventually call to move a cluster to a
 * new P-state, using AppleCpuFreqCore.h's ntasi_cpufreq_pstate_encode() /
 * ntasi_cpufreq_pstate_busy() to build and poll the CLUSTER_PSTATE register
 * value. It is deliberately not wired to any real MMIO read/write yet:
 *   - the mapped MMIO base's relationship to a specific CPU cluster
 *     (E-cluster vs. P-cluster, which die) is not known without the real
 *     ACPI _CRS/_DSD description of the M5 Pro's NTAS0031 device;
 *   - Context->Params (which of the three encode/decode shapes applies) is
 *     never set for the same reason -- see AppleCpuFreqCore.h's discussion of
 *     why T6050 is not yet a named cpufreq.c chip_id case.
 * Guessing either would risk writing CLUSTER_PSTATE with the wrong field
 * layout on real silicon, so this returns STATUS_NOT_IMPLEMENTED rather than
 * a placeholder P-state write.
 */
NTSTATUS
AppleCpuFreqSetClusterPState(
    PAPPLE_CPUFREQ_CONTEXT Context,
    ULONG PStateIndex
    )
{
    UNREFERENCED_PARAMETER(PStateIndex);

    if (Context->Cluster.Base == NULL || Context->Params == NULL)
        return STATUS_NOT_IMPLEMENTED; // NEEDS-HARDWARE: cluster base/params unresolved

    return STATUS_NOT_IMPLEMENTED; // NEEDS-HARDWARE: MMIO read/modify/write + busy-poll not hooked up
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleCpuFreqEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleCpuFreqEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_CPUFREQ_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleCpuFreqEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleCpuFreqEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_CPUFREQ_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleCpuFreqGetContext(device);
    context->Device = device;
    context->Params = NULL; // NEEDS-HARDWARE: chip_id -> pstate_params mapping unresolved
    return STATUS_SUCCESS;
}

NTSTATUS
AppleCpuFreqEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_CPUFREQ_CONTEXT context = AppleCpuFreqGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;
    BOOLEAN mapped = FALSE;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    context->MemoryResourceCount = 0;
    RtlZeroMemory(&context->Cluster, sizeof(context->Cluster));

    /*
     * NEEDS-HARDWARE: the ACPI\NTAS0031 companion device's _CRS is not yet
     * defined, so we do not know how many memory resources it will expose
     * (one CLUSTER_PSTATE-bearing region per cluster, per the ADT-derived
     * layout AppleCpuFreqCore.h describes) or how to tell them apart. This
     * maps only the first CmResourceTypeMemory descriptor found, as a
     * placeholder for "hardware is present"; it does not claim to know that
     * region is any particular cluster's base.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        if (descriptor->Type != CmResourceTypeMemory)
            continue;

        context->MemoryResourceCount++;
        if (mapped)
            continue;

        status = AppleCpuFreqMapResource(&context->Cluster, descriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
        mapped = TRUE;
    }

    if (!mapped) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status))
        AppleCpuFreqUnmapResource(&context->Cluster);
    return status;
}

NTSTATUS
AppleCpuFreqEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_CPUFREQ_CONTEXT context = AppleCpuFreqGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    AppleCpuFreqUnmapResource(&context->Cluster);
    return STATUS_SUCCESS;
}
