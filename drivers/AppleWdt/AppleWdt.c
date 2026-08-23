/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "AppleWdt.h"

static
VOID
AppleWdtUnmapResource(
    PAPPLE_WDT_MMIO_CONTEXT Target
    )
{
    if (Target->Base != NULL)
        MmUnmapIoSpace(Target->Base, Target->Length);
    Target->Base = NULL;
    Target->Length = 0;
}

static
NTSTATUS
AppleWdtMapResource(
    PAPPLE_WDT_MMIO_CONTEXT Target,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    Target->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                  Descriptor->u.Memory.Length,
                                  PAGE_READWRITE | PAGE_NOCACHE);
    if (Target->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Target->Length = Descriptor->u.Memory.Length;
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleWdtEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleWdtEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_WDT_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleWdtEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleWdtEvtReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_WDT_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleWdtGetContext(device);
    context->Device = device;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleWdtEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_WDT_CONTEXT context = AppleWdtGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    ULONG memoryResources = 0;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    RtlZeroMemory(&context->Primary, sizeof(context->Primary));
    RtlZeroMemory(&context->Secondary, sizeof(context->Secondary));
    context->SecondaryPresent = FALSE;
    context->WdtVersion = 0;

    /*
     * NEEDS-HARDWARE: on m1n1/Linux the WDT base address(es) and the
     * wdt-version property come from the ADT /arm-io/wdt node. This driver
     * is ACPI-enumerated (ACPI\NTAS0034); the ACPI companion is expected to
     * publish the WDT register block(s) as _CRS memory resources and
     * wdt-version as a _DSD property, but that binding is not confirmed
     * against real firmware. We generically map every memory resource
     * present (first = primary, second = secondary, if any) without
     * assuming a fixed count or verifying wdt-version, since guessing here
     * risks arming/disabling the wrong register set.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor;
        PAPPLE_WDT_MMIO_CONTEXT target;

        descriptor = WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;

        target = (memoryResources == 0) ? &context->Primary :
                 (memoryResources == 1) ? &context->Secondary : NULL;
        memoryResources++;
        if (target == NULL)
            continue;

        status = AppleWdtMapResource(target, descriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
    }

    if (context->Primary.Base == NULL) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Exit;
    }
    context->SecondaryPresent = (context->Secondary.Base != NULL);

Exit:
    if (!NT_SUCCESS(status)) {
        AppleWdtUnmapResource(&context->Secondary);
        AppleWdtUnmapResource(&context->Primary);
    }
    return status;
}

NTSTATUS
AppleWdtEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_WDT_CONTEXT context = AppleWdtGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    AppleWdtUnmapResource(&context->Secondary);
    AppleWdtUnmapResource(&context->Primary);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleWdtArmReboot(
    _In_ PAPPLE_WDT_CONTEXT Context,
    _In_ ULONG AlarmTicks
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(AlarmTicks);

    /*
     * NEEDS-HARDWARE: would build apple_wdt_reboot_program(AlarmTicks) and
     * write program.alarm/count/ctl to Context->Primary.Base +
     * APPLE_WDT_REG_ALARM/COUNT/CTL via WRITE_REGISTER_ULONG, in that order.
     * Left unimplemented until the primary MMIO base is validated on real
     * hardware -- an unmodeled WDT write is an uncontrolled reset.
     */
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleWdtDisable(
    _In_ PAPPLE_WDT_CONTEXT Context
    )
{
    UNREFERENCED_PARAMETER(Context);

    /*
     * NEEDS-HARDWARE: would write apple_wdt_ctl_disable_value() to
     * Context->Primary.Base + APPLE_WDT_REG_CTL, and, when
     * apple_wdt_has_secondary(Context->WdtVersion) holds, to
     * Context->Secondary.Base directly (no + APPLE_WDT_REG_CTL offset --
     * see AppleWdtCore.h). Left unimplemented: WdtVersion is never
     * populated from real firmware yet, and guessing it risks skipping (or
     * wrongly touching) the secondary watchdog.
     */
    return STATUS_NOT_IMPLEMENTED;
}
