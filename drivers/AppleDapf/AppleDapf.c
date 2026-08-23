/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * KMDF integration skeleton for the Apple DAPF (DART Aperture Filter) ACPI
 * node (ACPI\NTAS0061).
 *
 * AppleDapfCore.c/.h is the portable, host-tested contract logic ported from
 * m1n1 (repos/m1n1/src/dapf.c): the two config-record layouts (T8020/T6000
 * vs. T8110), the register offsets and per-record stride, the r0-nibble
 * packing, the record-count validation, the generation dispatch, and the
 * known-instance path/reg-index table. It touches no MMIO, interrupts,
 * ADT/ACPI data, or PMGR -- that plumbing is this file's job, and it is
 * deliberately incomplete: which ACPI memory resource corresponds to a
 * given DAPF instance's DART `reg` cell, which generation (T8020/T6000/
 * T8110) the instance is, and the config-record data itself, are all
 * ADT/board facts this repository has not captured from real hardware.
 * Every place that would need one of those facts is marked NEEDS-HARDWARE
 * and fails closed with STATUS_NOT_IMPLEMENTED rather than guessing.
 */

#include "AppleDapf.h"

#ifndef APPLE_DAPF_ENABLE_DIAGNOSTICS
#define APPLE_DAPF_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_DAPF_ENABLE_DIAGNOSTICS
#define DAPF_LOG(_level, _format, ...)                                         \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                                  \
               "AppleDapf: " _format, __VA_ARGS__))
#else
#define DAPF_LOG(_level, _format, ...) do { } while (0)
#endif

/* Mechanical WDF resource-list mapping helper -- generic, not a guessed
 * constant. Modeled on AppleSpi3Diag's / AppleDart's equivalent helpers. */
static NTSTATUS
AppleDapfMapResource(
    _Inout_ PAPPLE_DAPF_MMIO_CONTEXT Target,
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
AppleDapfUnmapResource(
    _Inout_ PAPPLE_DAPF_MMIO_CONTEXT Target
    )
{
    if (Target->Base != NULL) {
        MmUnmapIoSpace(Target->Base, Target->Length);
        Target->Base = NULL;
        Target->Length = 0;
    }
}

NTSTATUS
AppleDapfProgramEntries(
    _In_ PAPPLE_DAPF_DEVICE_CONTEXT Context
    )
{
    UNREFERENCED_PARAMETER(Context);

    /*
     * NEEDS-HARDWARE: AppleDapfCore's ntasi_dapf_entry_offset() /
     * ntasi_dapf_r0_value() / ntasi_dapf_t8020_config_count() /
     * ntasi_dapf_t8110_config_count() / ntasi_dapf_generation_from_compatible()
     * are ready to drive this MMIO write sequence, but none of the facts it
     * needs are hardware-verified yet: whether the memory resource mapped
     * into Context->Dapf in AppleDapfEvtPrepareHardware really is this
     * instance's DART `reg` cell (see that function's NEEDS-HARDWARE note),
     * which generation (T8020/T6000/T8110) this instance is -- left
     * NTASI_DAPF_GEN_UNKNOWN in Context->Generation -- and the config-record
     * data itself, which on m1n1 comes from an ADT property this platform
     * has no ACPI-equivalent source for. DAPF gates DMA-adjacent security
     * config for its DART; writing it with a guessed layout, base, or
     * record data is not an acceptable risk. Fail closed instead.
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

    WDF_DRIVER_CONFIG_INIT(&config, AppleDapfEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleDapfEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_DAPF_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleDapfEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleDapfEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                             APPLE_DAPF_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleDapfGetContext(device);
    context->Device = device;
    context->Generation = NTASI_DAPF_GEN_UNKNOWN;
    context->HardwareReady = FALSE;

    return STATUS_SUCCESS;
}

NTSTATUS
AppleDapfEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_DAPF_DEVICE_CONTEXT context = AppleDapfGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    context->HardwareReady = FALSE;
    context->Generation = NTASI_DAPF_GEN_UNKNOWN;
    RtlZeroMemory(&context->Dapf, sizeof(context->Dapf));

    /*
     * Generic resource-list walk and mapping: mechanical WDF plumbing, not a
     * guessed hardware constant. We accept the first CmResourceTypeMemory
     * resource ACPI hands us as "the" DAPF register window, standing in for
     * m1n1's `adt_get_reg(dart_path, "reg", index, ...)` (dapf.c:104), whose
     * `index` (1 or 5 depending on instance -- see
     * AppleDapfCore.h's ntasi_dapf_known_entries) selects which of the
     * associated DART's *several* `reg` cells is this DAPF instance's base.
     * No ACPI description of this node has been captured from real
     * T-series hardware, so "first (and only) memory resource" is an
     * assumption pending hardware confirmation -- it does NOT confirm which
     * reg-cell index the platform's ACPI firmware actually exposes here,
     * nor that only one is exposed at all.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;

        if (descriptor->Type != CmResourceTypeMemory) {
            DAPF_LOG(DPFLTR_INFO_LEVEL,
                     "resource[%lu] type=%u ignored (not memory)\n", index,
                     descriptor->Type);
            continue;
        }

        DAPF_LOG(DPFLTR_INFO_LEVEL,
                 "resource[%lu] memory PA=%08lx:%08lx length=0x%lx "
                 "assumed-role=dapf\n", index,
                 descriptor->u.Memory.Start.HighPart,
                 descriptor->u.Memory.Start.LowPart,
                 descriptor->u.Memory.Length);

        status = AppleDapfMapResource(&context->Dapf, descriptor);
        if (!NT_SUCCESS(status)) {
            DAPF_LOG(DPFLTR_ERROR_LEVEL,
                     "resource[%lu] map failed status=%08lx\n", index,
                     status);
            goto Exit;
        }
        break;
    }

    if (context->Dapf.Base == NULL) {
        DAPF_LOG(DPFLTR_ERROR_LEVEL, "%s",
                 "no memory resource found for DAPF window\n");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }

    // NEEDS-HARDWARE: whether the mapped memory resource really is this
    // instance's DART `reg` cell (the positional assumption above is
    // unverified), which generation this instance is -- selecting via
    // ntasi_dapf_generation_from_compatible() requires an ADT/ACPI
    // `compatible` string this platform has no equivalent source for -- and
    // the config-record data itself (ADT property "filter-data-instance-0"
    // / "dapf-instance-0", dapf.c:25,61) are all ADT/board facts this
    // repository has not captured from real T-series hardware (see
    // AppleDapfCore.h provenance comments and README.md "Open questions").
    // Fail closed instead of guessing a generation or treating the
    // positional assumption above as confirmed.
    DAPF_LOG(DPFLTR_ERROR_LEVEL,
             "%s",
             "stage=prepare-hardware NEEDS-HARDWARE: DAPF generation, "
             "reg-cell identity, and config-record data are unverified "
             "ADT facts; not programming hardware\n");
    status = STATUS_NOT_IMPLEMENTED;

Exit:
    if (!NT_SUCCESS(status))
        AppleDapfUnmapResource(&context->Dapf);
    return status;
}

NTSTATUS
AppleDapfEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_DAPF_DEVICE_CONTEXT context = AppleDapfGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    context->HardwareReady = FALSE;
    AppleDapfUnmapResource(&context->Dapf);
    return STATUS_SUCCESS;
}
