/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "AppleEfuse.h"

static
VOID
AppleEfuseUnmapResource(
    PAPPLE_EFUSE_CONTEXT Context
    )
{
    if (Context->Base != NULL)
        MmUnmapIoSpace(Context->Base, Context->Length);
    Context->Base = NULL;
    Context->Length = 0;
    Context->WordCount = 0;
}

static
NTSTATUS
AppleEfuseMapResource(
    PAPPLE_EFUSE_CONTEXT Context,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    Context->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                   Descriptor->u.Memory.Length,
                                   PAGE_READONLY | PAGE_NOCACHE);
    if (Context->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Context->Length = Descriptor->u.Memory.Length;
    /*
     * The word count is mechanically derived from the mapped resource's
     * own reported length -- this is real ACPI-supplied platform data
     * (resource_size(), matched to the reference driver's own
     * `config.size = resource_size(res)`), not a guessed constant.
     */
    Context->WordCount = apple_efuse_bytes_to_word_count(Context->Length);
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleEfuseEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleEfuseEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_EFUSE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleEfuseEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleEfuseEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_EFUSE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleEfuseGetContext(device);
    context->Device = device;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleEfuseEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_EFUSE_CONTEXT context = AppleEfuseGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_DEVICE_CONFIGURATION_ERROR;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    context->Base = NULL;
    context->Length = 0;
    context->WordCount = 0;

    /*
     * Map the ACPI\NTAS0067 companion's first CmResourceTypeMemory
     * resource read-only -- this is a mechanical WDF resource-list walk,
     * not a guessed base address, and matches the reference driver's own
     * read-only nvmem_config (`.read_only = true`). The actual per-word
     * reads past this point are still NEEDS-HARDWARE (see AppleEfuse.h):
     * whether this block is safely readable this early in boot is not
     * confirmed on real ACPI firmware.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;

        status = AppleEfuseMapResource(context, descriptor);
        break;
    }

    if (context->Base == NULL) {
        if (NT_SUCCESS(status))
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS
AppleEfuseEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_EFUSE_CONTEXT context = AppleEfuseGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    AppleEfuseUnmapResource(context);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleEfuseReadWord(
    _In_ PAPPLE_EFUSE_CONTEXT Context,
    _In_ ULONG WordIndex,
    _Out_ ULONG *Value
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(WordIndex);

    if (Value != NULL)
        *Value = 0;

    /*
     * NEEDS-HARDWARE: would validate apple_efuse_word_index_is_valid(
     * WordIndex, Context->WordCount) and, if valid, return
     * READ_REGISTER_ULONG((volatile ULONG *)(Context->Base +
     * apple_efuse_word_offset(WordIndex))) in *Value. Left unimplemented
     * until real MMIO readability at this ACPI binding is confirmed.
     */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleEfuseReadWords(
    _In_ PAPPLE_EFUSE_CONTEXT Context,
    _In_ ULONG WordIndex,
    _In_ ULONG Count,
    _Out_writes_(Count) ULONG *Buffer
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(WordIndex);

    if (Buffer != NULL && Count != 0)
        RtlZeroMemory(Buffer, (SIZE_T)Count * sizeof(ULONG));

    /*
     * NEEDS-HARDWARE: would validate apple_efuse_range_is_valid(WordIndex,
     * Count, Context->WordCount) and, if valid, call AppleEfuseReadWord()
     * (once implemented) for each of the Count words starting at
     * WordIndex. Left unimplemented for the same reason as
     * AppleEfuseReadWord.
     */
    return STATUS_NOT_IMPLEMENTED;
}
