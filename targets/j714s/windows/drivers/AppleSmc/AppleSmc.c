/* SPDX-License-Identifier: MIT */

#include "AppleSmc.h"
#include <gpio.h>
#include "../AppleSmcGpio/AppleSmcGpioIoctl.h"

/*
 * KMDF integration for the Apple SMC (System Management Controller),
 * ACPI\NTAS0032.
 *
 * The wire protocol is the host-tested AppleSmcCore/AppleSmcSessionCore
 * pair; the hardware binding (resource shape, MMIO ops, poll budgets) is
 * the shared AppleSmcHw module, which AppleSmcGpio's miniport also builds
 * on. This driver adds only:
 *
 *  - PnP/power plumbing: map the two _CRS windows in PrepareHardware,
 *    boot the SMC session in D0Entry (failing D0 entry visibly if the SMC
 *    does not answer -- this driver *is* the diagnostic surface, unlike
 *    the GpioClx miniport which degrades quietly so the MTP keyboard
 *    keeps working);
 *  - the read-only diagnostic IOCTLs (AppleSmcIoctl.h) on a power-managed
 *    sequential queue. There is no write IOCTL: reads must be proven on
 *    hardware before any write path is exercised
 *    (drivers/AppleSmcGpio/README.md, Stage 1).
 *
 * D0 exit and release never stop or sleep the coprocessor: the SMC is the
 * system PMU and must keep running when this driver detaches.
 */

#ifndef APPLE_SMC_ENABLE_DIAGNOSTICS
#define APPLE_SMC_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_ENABLE_DIAGNOSTICS
#define SMC_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                              \
               "AppleSmc: " _format, __VA_ARGS__))
#else
#define SMC_LOG(_level, _format, ...) do { } while (0)
#endif

/* The shared SMC device interface is also consumed by the battery miniport.
 * Accept its existing read-only wire format when this standalone driver owns
 * the mailbox; a second transport owner must never be created for a client. */
static NTSTATUS
AppleSmcSharedReadRequest(
    PAPPLE_SMC_DEVICE_CONTEXT Context,
    WDFREQUEST Request,
    size_t *Bytes
    )
{
    PAPPLE_SMCGPIO_DIAG_IN input;
    PAPPLE_SMCGPIO_DIAG_OUT output;
    APPLE_SMCGPIO_DIAG_IN saved;
    NTSTATUS status;

    *Bytes = 0;
    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*input),
                                          (PVOID *)&input, NULL);
    if (!NT_SUCCESS(status))
        return status;
    /* METHOD_BUFFERED can alias input and output. Save every input before
     * zeroing the response, including the function, key and requested size. */
    saved = *input;
    if (saved.Version != APPLE_SMCGPIO_DIAG_VERSION)
        return STATUS_REVISION_MISMATCH;
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*output),
                                           (PVOID *)&output, NULL);
    if (!NT_SUCCESS(status))
        return status;
    RtlZeroMemory(output, sizeof(*output));

    switch (saved.Function) {
    case APPLE_SMCGPIO_DIAG_GET_STATUS:
        status = STATUS_SUCCESS;
        break;
    case APPLE_SMCGPIO_DIAG_READ_KEY:
        if (saved.Size == 0 || saved.Size > APPLE_SMCGPIO_DIAG_MAX_READ)
            return STATUS_INVALID_PARAMETER;
        status = AppleSmcHwRead(&Context->Hw,
                               ntasi_smc_key_encode((const char *)saved.Key),
                               (UCHAR)saved.Size, output->Data);
        if (NT_SUCCESS(status))
            output->Size = saved.Size;
        break;
    case APPLE_SMCGPIO_DIAG_GET_KEY_INFO: {
        struct ntasi_smc_key_info info;
        status = AppleSmcHwGetKeyInfo(&Context->Hw,
                                     ntasi_smc_key_encode((const char *)saved.Key),
                                     &info);
        if (NT_SUCCESS(status)) {
            output->KeySize = info.size;
            ntasi_smc_key_decode(info.type_code, (char *)output->KeyTypeCode);
            output->KeyFlags = info.flags;
        }
        break;
    }
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (!NT_SUCCESS(status))
        return status;
    output->SessionUp = AppleSmcHwIsUp(&Context->Hw) ? 1u : 0u;
    output->Crashed = Context->Hw.Session.crashed ? 1u : 0u;
    output->ShmemAddress = Context->Hw.Session.shmem_address;
    output->NotificationCount = Context->Hw.Session.notification_count;
    output->LastResultCode = Context->Hw.Session.last_result_code;
    /* ConnectedMask stays zero: this owner does not provide GPIO pins. */
    *Bytes = sizeof(*output);
    return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    WDF_DRIVER_CONFIG_INIT(&config, AppleSmcEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
AppleSmcEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_IO_QUEUE_CONFIG queueConfig;
    PAPPLE_SMC_DEVICE_CONTEXT context;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = AppleSmcEvtPrepareHardware;
    callbacks.EvtDeviceReleaseHardware = AppleSmcEvtReleaseHardware;
    callbacks.EvtDeviceD0Entry = AppleSmcEvtD0Entry;
    callbacks.EvtDeviceD0Exit = AppleSmcEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &callbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes,
                                             APPLE_SMC_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    context = AppleSmcGetContext(device);
    context->Device = device;

    status = WdfDeviceCreateDeviceInterface(
        device, &GUID_DEVINTERFACE_APPLE_SMC, NULL);
    if (!NT_SUCCESS(status))
        return status;

    /* Power-managed sequential queue: IOCTLs arrive only in D0, one at a
     * time -- the session core is single-threaded by design, exactly like
     * m1n1's smc_cmd. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig,
                                           WdfIoQueueDispatchSequential);
    queueConfig.EvtIoDeviceControl = AppleSmcEvtIoDeviceControl;
    return WdfIoQueueCreate(device, &queueConfig, WDF_NO_OBJECT_ATTRIBUTES,
                            WDF_NO_HANDLE);
}

NTSTATUS
AppleSmcEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    status = AppleSmcHwPrepare(&context->Hw, ResourcesTranslated);
    if (!NT_SUCCESS(status)) {
        SMC_LOG(DPFLTR_ERROR_LEVEL,
                "resource contract violated (%08lX)\n", (ULONG)status);
        return status;
    }
    SMC_LOG(DPFLTR_INFO_LEVEL,
            "ASC window %08lX bytes, SRAM %08lX bytes at %llx\n",
            context->Hw.Asc.Length, context->Hw.Sram.Length,
            context->Hw.Sram.Physical);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    AppleSmcHwRelease(&context->Hw);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    status = AppleSmcHwStart(&context->Hw);
    if (!NT_SUCCESS(status)) {
        SMC_LOG(DPFLTR_ERROR_LEVEL,
                "SMC session boot failed (%08lX)\n", (ULONG)status);
        return status;
    }
    SMC_LOG(DPFLTR_INFO_LEVEL, "SMC session up, shmem %llx\n",
            context->Hw.Session.shmem_address);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    AppleSmcHwStop(&context->Hw);
    return STATUS_SUCCESS;
}

VOID
AppleSmcEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_SMC_DEVICE_CONTEXT context = AppleSmcGetContext(device);
    size_t bytes = 0;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION:
        status = AppleSmcSharedReadRequest(context, Request, &bytes);
        break;
    case IOCTL_APPLE_SMC_GET_STATUS: {
        PAPPLE_SMC_STATUS_OUT out;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        RtlZeroMemory(out, sizeof(*out));
        out->SessionUp = AppleSmcHwIsUp(&context->Hw) ? 1u : 0u;
        out->Crashed = context->Hw.Session.crashed ? 1u : 0u;
        out->ShmemAddress = context->Hw.Session.shmem_address;
        out->NotificationCount = context->Hw.Session.notification_count;
        out->LastNotification = context->Hw.Session.last_notification;
        out->LastResultCode = context->Hw.Session.last_result_code;
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_SMC_READ_KEY: {
        PAPPLE_SMC_READ_KEY_IN in;
        PAPPLE_SMC_READ_KEY_OUT out;
        UINT32 key;
        UCHAR size;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (in->Size == 0 || in->Size > APPLE_SMC_MAX_READ) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        /* METHOD_BUFFERED aliases the request and response buffers. */
        key = ntasi_smc_key_encode((const char *)in->Key);
        size = (UCHAR)in->Size;
        RtlZeroMemory(out, sizeof(*out));
        status = AppleSmcHwRead(
            &context->Hw, key, size, out->Data);
        if (!NT_SUCCESS(status))
            break;
        out->Size = size;
        bytes = sizeof(*out);
        break;
    }

    case IOCTL_APPLE_SMC_GET_KEY_INFO: {
        PAPPLE_SMC_KEY_INFO_IN in;
        PAPPLE_SMC_KEY_INFO_OUT out;
        struct ntasi_smc_key_info info;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = AppleSmcHwGetKeyInfo(
            &context->Hw, ntasi_smc_key_encode((const char *)in->Key),
            &info);
        if (!NT_SUCCESS(status))
            break;
        RtlZeroMemory(out, sizeof(*out));
        out->Size = info.size;
        ntasi_smc_key_decode(info.type_code, (char *)out->TypeCode);
        out->Flags = info.flags;
        bytes = sizeof(*out);
        break;
    }

    case IOCTL_APPLE_SMC_GET_KEY_BY_INDEX: {
        PAPPLE_SMC_KEY_BY_INDEX_IN in;
        PAPPLE_SMC_KEY_BY_INDEX_OUT out;
        uint32_t key;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in),
                                               (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out),
                                                (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = AppleSmcHwGetKeyByIndex(&context->Hw, in->Index, &key);
        if (!NT_SUCCESS(status))
            break;
        ntasi_smc_key_decode(key, (char *)out->Key);
        bytes = sizeof(*out);
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}
