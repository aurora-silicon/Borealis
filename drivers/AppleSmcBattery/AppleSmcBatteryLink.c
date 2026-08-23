/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "AppleSmcBatteryLink.h"

#include <gpio.h>

#define APPLE_SMC_BATTERY_LINK_TAG 'LbSA'

#ifndef APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS
#define APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_BATTERY_ENABLE_DIAGNOSTICS
#define LINK_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleSmcBattery: " _format, __VA_ARGS__))
#else
#define LINK_LOG(_level, _format, ...) do { } while (0)
#endif

VOID
AppleSmcBatteryLinkInit(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    RtlZeroMemory(Link, sizeof(*Link));
}

VOID
AppleSmcBatteryLinkClose(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    if (Link->FileObject != NULL) {
        ObDereferenceObject(Link->FileObject);
        Link->FileObject = NULL;
    }
    if (Link->FileHandle != NULL) {
        (VOID)ZwClose(Link->FileHandle);
        Link->FileHandle = NULL;
    }
    Link->Open = FALSE;
    Link->SessionUp = 0;
}

NTSTATUS
AppleSmcBatteryLinkOpen(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    PWSTR symbolicLinkList = NULL;
    PWSTR entry;
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    PAGED_CODE();

    if (Link->Open)
        return STATUS_SUCCESS;

    /*
     * There is exactly one SMC ASC block on this SoC, so the interface list
     * has at most one live entry.  Take the first present one rather than
     * matching on a name: the devnode's instance path is not ours to predict,
     * and a second entry would mean a firmware publishing two SMC devices,
     * which AppleSmcHw.h already forbids.
     */
    status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_APPLE_SMC, NULL, 0,
                                   &symbolicLinkList);
    if (!NT_SUCCESS(status)) {
        Link->LastOpenStatus = status;
        return status;
    }
    if (symbolicLinkList == NULL || symbolicLinkList[0] == UNICODE_NULL) {
        if (symbolicLinkList != NULL)
            ExFreePool(symbolicLinkList);
        /* The transport owner has not started. Normal early in boot, and the
         * single most common reason Windows shows no battery. */
        Link->LastOpenStatus = STATUS_DEVICE_DOES_NOT_EXIST;
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }

    entry = symbolicLinkList;
    RtlInitUnicodeString(&name, entry);

    /*
     * OBJ_KERNEL_HANDLE so the handle is not reachable from any user process
     * and does not depend on the process this happens to run in.  FILE_READ_
     * DATA only: the interface has no write function and this driver must not
     * be able to acquire one by accident.
     */
    InitializeObjectAttributes(&attributes, &name,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    RtlZeroMemory(&iosb, sizeof(iosb));
    /*
     * FILE_SYNCHRONOUS_IO_NONALERT: every call below then completes before
     * ZwDeviceIoControlFile returns, so no wait object is needed and no
     * output buffer is ever read while the target still owns it.  This module
     * is PASSIVE_LEVEL-only on a dedicated thread, so blocking is exactly
     * what we want.
     */
    status = ZwCreateFile(&Link->FileHandle,
                          FILE_READ_DATA | SYNCHRONIZE,
                          &attributes, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    ExFreePool(symbolicLinkList);
    if (!NT_SUCCESS(status)) {
        Link->FileHandle = NULL;
        Link->LastOpenStatus = status;
        return status;
    }

    status = ObReferenceObjectByHandle(Link->FileHandle, FILE_READ_DATA,
                                       *IoFileObjectType, KernelMode,
                                       (PVOID *)&Link->FileObject, NULL);
    if (!NT_SUCCESS(status)) {
        (VOID)ZwClose(Link->FileHandle);
        Link->FileHandle = NULL;
        Link->FileObject = NULL;
        Link->LastOpenStatus = status;
        return status;
    }

    Link->Open = TRUE;
    Link->ConsecutiveFailures = 0;
    Link->LastOpenStatus = STATUS_SUCCESS;
    if (Link->OpenCount != MAXULONG)
        Link->OpenCount++;
    LINK_LOG(DPFLTR_INFO_LEVEL, "SMC interface opened\n");
    return STATUS_SUCCESS;
}

/*
 * One controller-specific-function round trip.  METHOD_BUFFERED, so the I/O
 * manager copies both buffers and neither pointer escapes this frame.
 */
static NTSTATUS
AppleSmcBatteryLinkCall(
    PAPPLE_SMC_BATTERY_LINK Link,
    PAPPLE_SMCGPIO_DIAG_IN In,
    PAPPLE_SMCGPIO_DIAG_OUT Out
    )
{
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;

    PAGED_CODE();

    if (!Link->Open)
        return STATUS_DEVICE_NOT_READY;

    In->Version = APPLE_SMCGPIO_DIAG_VERSION;
    RtlZeroMemory(Out, sizeof(*Out));
    RtlZeroMemory(&iosb, sizeof(iosb));

    status = ZwDeviceIoControlFile(Link->FileHandle, NULL, NULL, NULL, &iosb,
                                   IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION,
                                   In, sizeof(*In), Out, sizeof(*Out));
    /*
     * The handle is FILE_SYNCHRONOUS_IO_NONALERT, so the I/O manager waits for
     * us and STATUS_PENDING cannot come back.  If it ever does, the buffer is
     * still owned by the target and must not be read: fail rather than decode
     * whatever happens to be in it.
     */
    if (status == STATUS_PENDING)
        status = STATUS_INVALID_DEVICE_STATE;

    if (NT_SUCCESS(status)) {
        Link->SessionUp = Out->SessionUp;
        Link->Crashed = Out->Crashed;
        Link->ShmemAddress = Out->ShmemAddress;
        Link->LastResultCode = Out->LastResultCode;
        Link->ConsecutiveFailures = 0;
    } else {
        if (Link->ConsecutiveFailures != MAXULONG)
            Link->ConsecutiveFailures++;
        /*
         * STATUS_REVISION_MISMATCH means the installed AppleSmcGpio.sys
         * predates the diagnostic surface this driver was built against.
         * That is exactly the fail-closed outcome we want -- no battery
         * rather than a battery decoded through a contract neither side
         * agrees on -- but it must be legible in a log.
         */
        if (status == STATUS_REVISION_MISMATCH) {
            LINK_LOG(DPFLTR_ERROR_LEVEL,
                     "SMC diagnostic surface version %u refused; the "
                     "installed AppleSmcGpio.sys is older than this driver\n",
                     APPLE_SMCGPIO_DIAG_VERSION);
        }
        /*
         * STATUS_INVALID_DEVICE_REQUEST here is NOT AppleSmcGpio refusing:
         * its handler never returns that status for a well-formed
         * version-%u call.  It is GpioClx declining to route the IOCTL at
         * all.  Measured on J414s (msgpioclx 26100 ARM64): the class
         * extension dispatches controller-specific functions to the
         * miniport only for resource-hub CONNECTION handles; on a handle
         * opened through the device interface -- the only handle this
         * driver can obtain -- it completes every function with this status
         * and the miniport never runs.  No retry, reopen or battery-side
         * change can clear it; the diagnostic surface has to be served
         * before GpioClx's queues, which is an AppleSmcGpio-side change.
         * See ntasi_smc_battery_link_classify() for the full argument.
         */
        if (status == STATUS_INVALID_DEVICE_REQUEST) {
            LINK_LOG(DPFLTR_ERROR_LEVEL,
                     "SMC diagnostic surface unroutable: GpioClx refused "
                     "IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION on the "
                     "interface handle (v%u call never reached "
                     "AppleSmcGpio)\n",
                     APPLE_SMCGPIO_DIAG_VERSION);
        }
    }
    return status;
}

NTSTATUS
AppleSmcBatteryLinkQueryStatus(
    PAPPLE_SMC_BATTERY_LINK Link
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_STATUS;
    Link->LastQueryStatus = AppleSmcBatteryLinkCall(Link, &in, &out);
    return Link->LastQueryStatus;
}

NTSTATUS
AppleSmcBatteryLinkGetKeyInfo(
    PAPPLE_SMC_BATTERY_LINK Link,
    const UCHAR *Key,
    PUCHAR SizeOut
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    *SizeOut = 0;
    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_KEY_INFO;
    RtlCopyMemory(in.Key, Key, 4);

    status = AppleSmcBatteryLinkCall(Link, &in, &out);
    if (!NT_SUCCESS(status)) {
        Link->LastKeyInfoStatus = status;
        return status;
    }

    /*
     * A width the diagnostic read path cannot carry is refused here rather
     * than silently truncated at the read.  Nothing in the battery catalogue
     * is wider than 8 bytes, so this can only fire on a firmware that changed
     * a key's meaning.
     */
    if (out.KeySize == 0 || out.KeySize > APPLE_SMCGPIO_DIAG_MAX_READ) {
        Link->LastKeyInfoStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }

    *SizeOut = (UCHAR)out.KeySize;
    Link->LastKeyInfoStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcBatteryLinkReadKey(
    PAPPLE_SMC_BATTERY_LINK Link,
    const UCHAR *Key,
    UCHAR Size,
    PUCHAR Out
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    if (Size == 0 || Size > APPLE_SMCGPIO_DIAG_MAX_READ) {
        Link->LastReadKeyStatus = STATUS_INVALID_PARAMETER;
        return STATUS_INVALID_PARAMETER;
    }

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    RtlCopyMemory(in.Key, Key, 4);
    in.Size = Size;

    status = AppleSmcBatteryLinkCall(Link, &in, &out);
    if (!NT_SUCCESS(status)) {
        Link->LastReadKeyStatus = status;
        return status;
    }

    /* The owning driver reports what it actually read; a short answer is a
     * different value, not a partial one. */
    if (out.Size != Size) {
        Link->LastReadKeyStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }

    RtlCopyMemory(Out, out.Data, Size);
    Link->LastReadKeyStatus = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}
