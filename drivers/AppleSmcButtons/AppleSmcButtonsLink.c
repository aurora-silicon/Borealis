/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AppleSmcButtonsLink.h"
#include "AppleSmcButtonsCore.h"

/* IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION -- the code AppleSmcGpio serves its
 * diagnostic surface on (see AppleSmcButtonsLink.h). */
#include <gpio.h>

#ifndef APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS
#define APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMC_BUTTONS_ENABLE_DIAGNOSTICS
#define LINK_LOG(_level, _format, ...)                                      \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                               \
               "AppleSmcButtons: " _format, __VA_ARGS__))
#else
#define LINK_LOG(_level, _format, ...) do { } while (0)
#endif

VOID
AppleSmcButtonsLinkInit(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    RtlZeroMemory(Link, sizeof(*Link));
}

VOID
AppleSmcButtonsLinkClose(
    PAPPLE_SMC_BUTTONS_LINK Link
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
    /* A re-open may land on a different owner; re-learn the key width. */
    Link->PowerKeyWidth = 0;
}

NTSTATUS
AppleSmcButtonsLinkOpen(
    PAPPLE_SMC_BUTTONS_LINK Link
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
     * There is exactly one SMC ASC block on this SoC, so the interface list has
     * at most one live entry.  Take the first present one rather than matching
     * on a name; a second entry would mean two SMC devices, which
     * AppleSmcHw.h forbids.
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
        Link->LastOpenStatus = STATUS_DEVICE_DOES_NOT_EXIST;
        return STATUS_DEVICE_DOES_NOT_EXIST;
    }

    entry = symbolicLinkList;
    RtlInitUnicodeString(&name, entry);

    InitializeObjectAttributes(&attributes, &name,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    RtlZeroMemory(&iosb, sizeof(iosb));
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
 * One diagnostic-surface round-trip on the AppleSmcGpio owner.  Mirrors the
 * session counters on success and folds in the consecutive-failure bookkeeping,
 * exactly as AppleSmcBatteryLinkCall does.
 */
static NTSTATUS
AppleSmcButtonsLinkCall(
    PAPPLE_SMC_BUTTONS_LINK Link,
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
    /* Synchronous handle: STATUS_PENDING cannot come back; if it ever does the
     * output buffer is still owned by the target and must not be read. */
    if (status == STATUS_PENDING)
        status = STATUS_INVALID_DEVICE_STATE;

    if (NT_SUCCESS(status)) {
        Link->SessionUp = Out->SessionUp;
        Link->Crashed = Out->Crashed;
        Link->NotificationCount = Out->NotificationCount;
        Link->LastNotification = Out->LastResultCode;
        Link->ConsecutiveFailures = 0;
    } else if (Link->ConsecutiveFailures != MAXULONG) {
        Link->ConsecutiveFailures++;
    }
    return status;
}

NTSTATUS
AppleSmcButtonsLinkQueryStatus(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;

    PAGED_CODE();

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_STATUS;
    Link->LastStatusStatus = AppleSmcButtonsLinkCall(Link, &in, &out);
    return Link->LastStatusStatus;
}

/* Learn the firmware's width for "bHLD" once and cache it.  A key whose width
 * we cannot carry is refused rather than truncated. */
static NTSTATUS
AppleSmcButtonsLinkLearnPowerWidth(
    PAPPLE_SMC_BUTTONS_LINK Link
    )
{
    static const UCHAR key[4] = NTASI_SMCBTN_KEY_POWER; /* "bHLD" */
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    if (Link->PowerKeyWidth != 0)
        return STATUS_SUCCESS;

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_GET_KEY_INFO;
    RtlCopyMemory(in.Key, key, 4);

    status = AppleSmcButtonsLinkCall(Link, &in, &out);
    if (!NT_SUCCESS(status))
        return status;
    if (out.KeySize == 0 || out.KeySize > APPLE_SMCGPIO_DIAG_MAX_READ)
        return STATUS_INVALID_DEVICE_STATE;

    Link->PowerKeyWidth = (UCHAR)out.KeySize;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcButtonsLinkReadPowerHeld(
    PAPPLE_SMC_BUTTONS_LINK Link,
    PBOOLEAN DownOut
    )
{
    static const UCHAR key[4] = NTASI_SMCBTN_KEY_POWER; /* "bHLD" */
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;
    UINT32 value;

    PAGED_CODE();

    *DownOut = FALSE;
    if (!Link->Open)
        return STATUS_DEVICE_NOT_READY;

    status = AppleSmcButtonsLinkLearnPowerWidth(Link);
    if (!NT_SUCCESS(status)) {
        Link->LastReadKeyStatus = status;
        return status;
    }

    RtlZeroMemory(&in, sizeof(in));
    in.Function = APPLE_SMCGPIO_DIAG_READ_KEY;
    RtlCopyMemory(in.Key, key, 4);
    in.Size = Link->PowerKeyWidth;

    status = AppleSmcButtonsLinkCall(Link, &in, &out);
    Link->LastReadKeyStatus = status;
    if (!NT_SUCCESS(status))
        return status;
    if (out.Size != Link->PowerKeyWidth) {
        Link->LastReadKeyStatus = STATUS_INVALID_DEVICE_STATE;
        return STATUS_INVALID_DEVICE_STATE;
    }

    /*
     * bHLD is a little-endian integer; only bit 0 is the "held" flag, which
     * lives in the low byte regardless of the key's width.  Assemble whatever
     * width the firmware gave us for the decoder, which masks bit 0.
     */
    value = 0;
    for (UCHAR i = 0; i < Link->PowerKeyWidth && i < 4; i++)
        value |= (UINT32)out.Data[i] << (8u * i);
    *DownOut = ntasi_smcbtn_bhld_is_down(value) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}
