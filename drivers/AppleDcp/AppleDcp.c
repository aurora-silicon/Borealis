/* SPDX-License-Identifier: MIT */
/*
 * ARM64 KMDF bring-up skeleton for the T6050 DCP (display coprocessor):
 * classic dcpep full-RPC endpoint 0x37, dptx-port remote DisplayPort/HDMI
 * endpoint 0x2a, and the boot-time iboot swap interface on endpoint 0x23.
 * The wire-format logic for all three endpoints, plus the RTKit mailbox and
 * AFK/EPIC ring codecs they would ride on, is ported and host-tested in the
 * portable Core modules (see tests/ and drivers/AppleRtkit/tests/). This
 * file is only the WDF glue and is unverified on real hardware: it has never
 * been built with the WDK or loaded on a Mac.
 *
 * NEEDS-HARDWARE: this driver cannot bring DCP up end to end yet, because
 * nothing in this tree implements the RTKit/ASC mailbox MMIO transport
 * (there is no apple-mailbox-core/apple-asc-core seam), the AFK ring buffer
 * allocation + DART DVA mapping (apple-dart-core is a separate, also
 * not-yet-scaffolded driver), or any endpoint-specific bring-up sequence.
 * EvtDeviceD0Entry therefore returns STATUS_NOT_IMPLEMENTED rather than
 * pretend the device is usable.
 */

#include "AppleDcp.h"

static NTSTATUS
AppleDcpMapResource(
    PAPPLE_DCP_MMIO_CONTEXT Mmio,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor
    )
{
    Mmio->Length = Descriptor->u.Memory.Length;
    Mmio->Base = MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                Descriptor->u.Memory.Length,
                                PAGE_READWRITE | PAGE_NOCACHE);
    return Mmio->Base != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static VOID
AppleDcpUnmapResource(
    PAPPLE_DCP_MMIO_CONTEXT Mmio
    )
{
    if (Mmio->Base != NULL) {
        MmUnmapIoSpace(Mmio->Base, Mmio->Length);
        Mmio->Base = NULL;
        Mmio->Length = 0;
    }
}

/*
 * Small demonstration helpers proving the three DCP endpoint headers and the
 * RTKit/AFK headers actually compose against one another at the C level.
 * These do not touch any hardware and are not on any device bring-up path;
 * they exist only so this skeleton is more than an empty shell around the
 * portable cores. Marked unused-safe with (void) casts of their results
 * where a caller would normally check them.
 */

static VOID
AppleDcpComposeSampleMessages(
    PAPPLE_DCP_CONTEXT Context
    )
{
    uint64_t hello_ack;
    uint64_t afk_init;
    uint8_t set_power[ASI_DCP_IB_SET_POWER_MSG_SIZE];
    uint64_t set_shmem;

    /* RTKit management-endpoint HELLO_ACK selecting the max version this
     * codec supports (NTASI_RTKIT_MAX_VERSION). */
    hello_ack = ntasi_rtkit_hello_ack(NTASI_RTKIT_MAX_VERSION);

    /* AFK doorbell that would kick off the ring INIT handshake once a ring
     * buffer has actually been allocated and DART-mapped. */
    afk_init = ntasi_afk_msg_init();

    /* iboot SET_POWER(true) request bytes, exactly as they would be copied
     * into an AFK/EPIC command's OOL tx buffer. */
    (void)asi_dcp_ib_set_power_pack(TRUE, set_power);

    /* dcpep SetShmem announcing a (placeholder, unmapped) shared-region DVA. */
    set_shmem = asi_dcpep_msg_set_shmem(0);

    UNREFERENCED_PARAMETER(hello_ack);
    UNREFERENCED_PARAMETER(afk_init);
    UNREFERENCED_PARAMETER(set_shmem);
    Context->MessagesComposed += 4;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleDcpEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleDcpEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    PAPPLE_DCP_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleDcpEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleDcpEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleDcpEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleDcpEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, APPLE_DCP_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleDcpGetContext(device);
    context->Device = device;
    context->HardwareReady = FALSE;
    context->MessagesComposed = 0;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleDcpEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_DCP_CONTEXT context = AppleDcpGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    RtlZeroMemory(&context->Mmio, sizeof(context->Mmio));

    /*
     * NEEDS-HARDWARE: map the first memory resource ACPI \NTAS0020 hands us,
     * if any. Whether DCP's ACPI node exposes direct AP-visible MMIO at all
     * (vs. purely mailbox/shared-memory access) is unconfirmed, so a missing
     * memory resource is not treated as an error here -- unlike
     * AppleSpi3Diag's j316s probe, which was reverse-engineered against
     * known-present resources on real hardware.
     */
    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL || descriptor->Type != CmResourceTypeMemory)
            continue;
        if (context->Mmio.Base != NULL)
            continue; /* NEEDS-HARDWARE: resource ordering/count unconfirmed */

        status = AppleDcpMapResource(&context->Mmio, descriptor);
        if (!NT_SUCCESS(status))
            goto Exit;
    }

Exit:
    if (!NT_SUCCESS(status))
        AppleDcpUnmapResource(&context->Mmio);
    return status;
}

NTSTATUS
AppleDcpEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_DCP_CONTEXT context = AppleDcpGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    context->HardwareReady = FALSE;
    AppleDcpUnmapResource(&context->Mmio);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleDcpEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_DCP_CONTEXT context = AppleDcpGetContext(Device);

    UNREFERENCED_PARAMETER(PreviousState);

    /*
     * NEEDS-HARDWARE: real bring-up needs the RTKit mailbox HELLO/HELLO_ACK/
     * EPMAP handshake sent over the ASC mailbox's actual MMIO registers,
     * an AFK ring buffer allocated and DART-mapped, and per-endpoint
     * (dcpep/dptx/iboot) init sequences -- none of which exist anywhere in
     * this tree yet. Fail closed rather than report a device that cannot
     * actually do anything.
     */
    AppleDcpComposeSampleMessages(context);
    context->HardwareReady = FALSE;
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS
AppleDcpEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_DCP_CONTEXT context = AppleDcpGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    context->HardwareReady = FALSE;
    return STATUS_SUCCESS;
}
