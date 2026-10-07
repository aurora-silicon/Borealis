/* SPDX-License-Identifier: MIT */

#include "AppleSmcHw.h"

static void
HwProgress(PAPPLE_SMC_HW Hw, uint32_t Kind, uint32_t Stage, uint32_t Value)
{
#if NTASI_SMC_HV_PROGRESS
    /* Opt-in diagnostic image under the J873 Windows HV. Postoffice is set
     * only after the entire J873 resource tuple has been checked. */
    if (!Hw->Postoffice)
        return;
    register uint64_t x0 __asm("x0") = UINT64_C(0x4e54414943);
    register uint64_t x1 __asm("x1") = UINT64_C(0x103);
    register uint64_t x2 __asm("x2") = (UINT64_C(0x534d) << 48) |
        ((uint64_t)Kind << 40) | ((uint64_t)Stage << 32) | Value;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2) :: "memory");
#else
    UNREFERENCED_PARAMETER(Hw);
    UNREFERENCED_PARAMETER(Kind);
    UNREFERENCED_PARAMETER(Stage);
    UNREFERENCED_PARAMETER(Value);
#endif
}

static void
HwCaptureBootMessage(PAPPLE_SMC_HW Hw, ULONG Kind, ULONG Offset,
                     uint64_t Lo, uint64_t Hi)
{
#if NTASI_SMC_HV_PROGRESS
    /* Boot has one owner. Buffer existing FIFO accesses only; no extra MMIO
     * reads or hypercalls are inserted into the protocol exchange. */
    if (!Hw->Postoffice || !Hw->BootTraceActive)
        return;
    if (Hw->BootTraceCount == APPLE_SMC_BOOT_TRACE_CAPACITY) {
        ++Hw->BootTraceDropped;
        return;
    }
    APPLE_SMC_BOOT_MESSAGE *msg = &Hw->BootTrace[Hw->BootTraceCount++];
    msg->Kind = Kind;
    msg->Offset = Offset;
    msg->Processor = KeGetCurrentProcessorNumberEx(NULL);
    msg->Lo = Lo;
    msg->Hi = Hi;
#else
    UNREFERENCED_PARAMETER(Hw);
    UNREFERENCED_PARAMETER(Kind);
    UNREFERENCED_PARAMETER(Offset);
    UNREFERENCED_PARAMETER(Lo);
    UNREFERENCED_PARAMETER(Hi);
#endif
}

static void
HwDumpBootMessages(PAPPLE_SMC_HW Hw)
{
#if NTASI_SMC_HV_PROGRESS
    Hw->BootTraceActive = FALSE;
    if (!Hw->Postoffice)
        return;
    HwProgress(Hw, 6, 0, Hw->BootTraceCount);
    HwProgress(Hw, 6, 1, Hw->BootTraceDropped);
    for (ULONG i = 0; i < Hw->BootTraceCount; ++i) {
        const APPLE_SMC_BOOT_MESSAGE *msg = &Hw->BootTrace[i];
        HwProgress(Hw, msg->Kind, 0, i);
        HwProgress(Hw, msg->Kind, 1, msg->Offset);
        HwProgress(Hw, msg->Kind, 2, msg->Processor);
        HwProgress(Hw, msg->Kind, 3, (uint32_t)msg->Lo);
        HwProgress(Hw, msg->Kind, 4, (uint32_t)(msg->Lo >> 32));
        HwProgress(Hw, msg->Kind, 5, (uint32_t)msg->Hi);
        HwProgress(Hw, msg->Kind, 6, (uint32_t)(msg->Hi >> 32));
    }
#else
    UNREFERENCED_PARAMETER(Hw);
#endif
}

/* -- ASC transport MMIO ops (AppleNvme.c's proven pattern) ---------------- */

static uint32_t
HwCpuRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_SMC_HW hw = Opaque;

    return READ_REGISTER_ULONG((volatile ULONG *)(hw->Asc.Base + Offset));
}

static void
HwCpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PAPPLE_SMC_HW hw = Opaque;

    WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Asc.Base + Offset), Value);
}

static uint32_t
HwMailboxRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_SMC_HW hw = Opaque;

    return READ_REGISTER_ULONG(
        (volatile ULONG *)(hw->MailboxBase + Offset));
}

static uint64_t
HwMailboxRead64(void *Opaque, uint32_t Offset)
{
    PAPPLE_SMC_HW hw = Opaque;

    return READ_REGISTER_ULONG64(
        (volatile ULONG64 *)(hw->MailboxBase + Offset));
}

static void
HwMailboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PAPPLE_SMC_HW hw = Opaque;

    WRITE_REGISTER_ULONG64(
        (volatile ULONG64 *)(hw->MailboxBase + Offset),
        Value);
}

static void
HwMailboxReadPair(void *Opaque, uint32_t Offset, uint64_t *Lo, uint64_t *Hi)
{
    PAPPLE_SMC_HW hw = Opaque;
    uint64_t lo, hi;
    __asm__ volatile("ldp %0, %1, [%2]" : "=&r"(lo), "=&r"(hi)
                     : "r"(hw->MailboxBase + Offset) : "memory");
    *Lo = lo;
    *Hi = hi;
    HwCaptureBootMessage(hw, 5, Offset, lo, hi);
}

static void
HwMailboxWritePair(void *Opaque, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PAPPLE_SMC_HW hw = Opaque;
    __asm__ volatile("stp %0, %1, [%2]" :: "r"(Lo), "r"(Hi),
                     "r"(hw->MailboxBase + Offset) : "memory");
    HwCaptureBootMessage(hw, 4, Offset, Lo, Hi);
}

static void
HwBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void
HwPollPause(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeStallExecutionProcessor(1);
}

/* -- SRAM shared-memory ops ------------------------------------------------ */

/*
 * The session core has already validated `Address` (+ the transfer) against
 * the SRAM aperture; re-check defensively before touching the mapping so a
 * session-core bug can never become a wild MMIO access.
 */
static PUCHAR
HwShmemPointer(PAPPLE_SMC_HW Hw, uint64_t Address, uint32_t Offset,
               uint32_t Length)
{
    ULONGLONG start;
    ULONGLONG end;

    if (Hw->Sram.Base == NULL || Length == 0)
        return NULL;
    start = (ULONGLONG)Address + Offset;
    end = start + Length;
    if (end < start)
        return NULL;
    if (start < Hw->Sram.Physical ||
        end > Hw->Sram.Physical + Hw->Sram.Length)
        return NULL;
    return Hw->Sram.Base + (start - Hw->Sram.Physical);
}

static void
HwShmemWrite(void *Opaque, uint64_t Address, uint32_t Offset,
             const uint8_t *Data, uint32_t Length)
{
    PAPPLE_SMC_HW hw = Opaque;
    PUCHAR target = HwShmemPointer(hw, Address, Offset, Length);

    if (target == NULL)
        return;
    WRITE_REGISTER_BUFFER_UCHAR((volatile UCHAR *)target, (PUCHAR)Data,
                                Length);
}

static void
HwShmemRead(void *Opaque, uint64_t Address, uint32_t Offset, uint8_t *Out,
            uint32_t Length)
{
    PAPPLE_SMC_HW hw = Opaque;
    PUCHAR source = HwShmemPointer(hw, Address, Offset, Length);

    if (source == NULL) {
        RtlZeroMemory(Out, Length);
        return;
    }
    READ_REGISTER_BUFFER_UCHAR((volatile UCHAR *)source, Out, Length);
}

/* -- lifecycle ------------------------------------------------------------- */

NTSTATUS
AppleSmcHwStatusFromSession(
    _In_ int SessionResult
    )
{
    switch (SessionResult) {
    case NTASI_SMC_SESSION_OK:
    case NTASI_SMC_SESSION_NO_MESSAGE:
    case NTASI_SMC_SESSION_NOTIFICATION:
        return STATUS_SUCCESS;
    case NTASI_SMC_SESSION_ERR_ARGUMENT:
        return STATUS_INVALID_PARAMETER;
    case NTASI_SMC_SESSION_ERR_TRANSPORT:
        return STATUS_IO_DEVICE_ERROR;
    case NTASI_SMC_SESSION_ERR_TIMEOUT:
        return STATUS_IO_TIMEOUT;
    case NTASI_SMC_SESSION_ERR_VERSION:
        return STATUS_REVISION_MISMATCH;
    case NTASI_SMC_SESSION_ERR_BUFFER:
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    case NTASI_SMC_SESSION_ERR_CRASHED:
        return STATUS_DEVICE_HARDWARE_ERROR;
    case NTASI_SMC_SESSION_ERR_NOT_BOOTED:
        return STATUS_DEVICE_NOT_READY;
    case NTASI_SMC_SESSION_ERR_COMMAND:
        return STATUS_UNSUCCESSFUL;
    case NTASI_SMC_SESSION_ERR_PROTOCOL:
    default:
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
}

static VOID
HwUnmap(PAPPLE_SMC_HW_MMIO Target)
{
    if (Target->Base != NULL) {
        MmUnmapIoSpace(Target->Base, Target->Length);
        Target->Base = NULL;
        Target->Length = 0;
        Target->Physical = 0;
    }
}

static NTSTATUS
HwMap(PAPPLE_SMC_HW_MMIO Target, PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor)
{
    if (Descriptor->u.Memory.Length == 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Target->Base = (PUCHAR)MmMapIoSpaceEx(Descriptor->u.Memory.Start,
                                          Descriptor->u.Memory.Length,
                                          PAGE_READWRITE | PAGE_NOCACHE);
    if (Target->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Target->Length = Descriptor->u.Memory.Length;
    Target->Physical = (ULONGLONG)Descriptor->u.Memory.Start.QuadPart;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcHwPrepare(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    ULONG memoryIndex = 0;
    ULONG devicePrivateCount = 0;
    ULONG index;
    NTSTATUS status = STATUS_SUCCESS;

    RtlZeroMemory(Hw, sizeof(*Hw));

    for (index = 0; index < count; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

        if (descriptor == NULL)
            continue;
        switch (descriptor->Type) {
        case CmResourceTypeMemory:
            if (memoryIndex == 0)
                status = HwMap(&Hw->Asc, descriptor);
            else if (memoryIndex == 1)
                status = HwMap(&Hw->Sram, descriptor);
            else if (memoryIndex == 2)
                status = HwMap(&Hw->Mailbox, descriptor);
            else
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
            if (!NT_SUCCESS(status))
                goto Fail;
            memoryIndex++;
            break;
        case CmResourceTypeInterrupt:
            /*
             * The published _CRS carries the mailbox recv-not-empty GSIV
             * (865). This transport is strictly polled and never connects
             * an ISR; tolerate exactly the one published line so the
             * driver and the tables can ship independently, refuse more.
             */
            Hw->InterruptResourceCount++;
            if (Hw->InterruptResourceCount > 1) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto Fail;
            }
            break;
        case CmResourceTypeDevicePrivate: {
            ULONGLONG expectedPhysical;

            /*
             * Windows' ACPI translator appends one standard private
             * companion to every translated 64-bit QWordMemory resource.
             * It repeats the resource type and 64-bit physical start in
             * Data[0:2]. Accept only a companion for a preceding unmatched
             * memory window, and require it to describe that exact window.
             * Arbitrary, mismatched, partial, and extra private resources
             * remain fail-closed.
             */
            if (devicePrivateCount >= memoryIndex) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto Fail;
            }
            expectedPhysical = devicePrivateCount == 0 ? Hw->Asc.Physical :
                               devicePrivateCount == 1 ? Hw->Sram.Physical :
                                                         Hw->Mailbox.Physical;
            if (!ntasi_smc_resource_private_companion_matches(
                    descriptor->u.DevicePrivate.Data[0],
                    descriptor->u.DevicePrivate.Data[1],
                    descriptor->u.DevicePrivate.Data[2],
                    expectedPhysical)) {
                status = STATUS_DEVICE_CONFIGURATION_ERROR;
                goto Fail;
            }
            devicePrivateCount++;
            break;
        }
        default:
            /* No connection or port resources exist in this contract. */
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Fail;
        }
    }

    if ((memoryIndex != 2 && memoryIndex != 3) ||
        (devicePrivateCount != 0 && devicePrivateCount != memoryIndex) ||
        Hw->Asc.Length < 0x4000 ||
        Hw->Sram.Length < APPLE_SMC_SRAM_WINDOW_MIN ||
        Hw->Sram.Physical == 0) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto Fail;
    }

    if (memoryIndex == 3) {
        /* Frontend and protocol are shared. Only exact hardware tuples select
         * the separate-mailbox backend and the ASC access convention. */
        if (Hw->Asc.Physical == UINT64_C(0x60600000) && Hw->Asc.Length == 0x4000 &&
            Hw->Sram.Physical == UINT64_C(0x28de00000) && Hw->Sram.Length == 0x140000 &&
            Hw->Mailbox.Physical == UINT64_C(0x60608000) && Hw->Mailbox.Length == 0x4000) {
            Hw->MailboxBase = Hw->Mailbox.Base;
        } else if (Hw->Asc.Physical == UINT64_C(0x30c600000) && Hw->Asc.Length == 0x74000 &&
                   Hw->Sram.Physical == UINT64_C(0x30de00000) && Hw->Sram.Length == 0x120000 &&
                   Hw->Mailbox.Physical == UINT64_C(0x30c710000) && Hw->Mailbox.Length == 0x4000) {
            Hw->Postoffice = TRUE;
            Hw->MailboxBase = Hw->Mailbox.Base + 0x80;
        } else {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Fail;
        }
    } else {
        if (Hw->Asc.Length < APPLE_SMC_ASC_WINDOW_MIN) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Fail;
        }
        /* A J873 ASC without its separate mailbox must never use +0x8000. */
        if (Hw->Asc.Physical == UINT64_C(0x30c600000) && Hw->Asc.Length == 0x74000 &&
            Hw->Sram.Physical == UINT64_C(0x30de00000) && Hw->Sram.Length == 0x120000) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            goto Fail;
        }
        Hw->MailboxBase = Hw->Asc.Base + APPLE_SMC_MAILBOX_OFFSET;
    }

    Hw->Mapped = TRUE;
    return STATUS_SUCCESS;

Fail:
    HwUnmap(&Hw->Mailbox);
    HwUnmap(&Hw->Sram);
    HwUnmap(&Hw->Asc);
    RtlZeroMemory(Hw, sizeof(*Hw));
    return status;
}

VOID
AppleSmcHwRelease(
    _Inout_ PAPPLE_SMC_HW Hw
    )
{
    Hw->SessionUp = FALSE;
    Hw->Mapped = FALSE;
    HwUnmap(&Hw->Mailbox);
    HwUnmap(&Hw->Sram);
    HwUnmap(&Hw->Asc);
    RtlZeroMemory(Hw, sizeof(*Hw));
}

NTSTATUS
AppleSmcHwStart(
    _Inout_ PAPPLE_SMC_HW Hw
    )
{
    static const struct ntasi_asc_ops ascOps = {
        .cpu_read32 = HwCpuRead32,
        .cpu_write32 = HwCpuWrite32,
        .mailbox_read32 = HwMailboxRead32,
        .mailbox_read64 = HwMailboxRead64,
        .mailbox_write64 = HwMailboxWrite64,
        .mailbox_read_pair = HwMailboxReadPair,
        .mailbox_write_pair = HwMailboxWritePair,
        .dma_read_barrier = HwBarrier,
        .dma_write_barrier = HwBarrier,
        .service = HwPollPause,
    };
    static const struct ntasi_smc_shmem_ops shmemOps = {
        .write = HwShmemWrite,
        .read = HwShmemRead,
    };
    int result;

    if (!Hw->Mapped)
        return STATUS_DEVICE_NOT_READY;
    if (Hw->SessionUp)
        return STATUS_SUCCESS;

    result = ntasi_asc_init_variant(&Hw->Transport, &ascOps,
                                   Hw->Postoffice ? &ntasi_asc_hw_v8 :
                                                    &ntasi_asc_hw_v4,
                                   Hw, APPLE_SMC_ASC_POLL_LIMIT);
    if (result != NTASI_ASC_OK)
        return STATUS_INVALID_PARAMETER;
    result = ntasi_smc_session_init(&Hw->Session, &Hw->Transport, &shmemOps,
                                    Hw, APPLE_SMC_SESSION_POLL_LIMIT,
                                    Hw->Sram.Physical, Hw->Sram.Length);
    if (result != NTASI_SMC_SESSION_OK)
        return AppleSmcHwStatusFromSession(result);

    HwProgress(Hw, 1, 0, 0);
#if NTASI_SMC_HV_PROGRESS
    Hw->BootTraceCount = 0;
    Hw->BootTraceDropped = 0;
    Hw->BootTraceActive = Hw->Postoffice;
#endif
    result = ntasi_smc_session_boot(&Hw->Session);
    HwProgress(Hw, 1, 1, (uint32_t)result);
    HwProgress(Hw, 1, 2, Hw->Session.booted | (Hw->Session.crashed << 1));
    HwProgress(Hw, 1, 3, Hw->Session.system_endpoints);
    HwProgress(Hw, 1, 4, Hw->Session.iop_power);
    HwProgress(Hw, 1, 5, Hw->Session.ap_power);
    HwProgress(Hw, 1, 6, (uint32_t)Hw->Session.shmem_address);
    HwProgress(Hw, 1, 7, (uint32_t)(Hw->Session.shmem_address >> 32));
    HwDumpBootMessages(Hw);
    if (result != NTASI_SMC_SESSION_OK)
        return AppleSmcHwStatusFromSession(result);

    Hw->SessionUp = TRUE;
    return STATUS_SUCCESS;
}

VOID
AppleSmcHwStop(
    _Inout_ PAPPLE_SMC_HW Hw
    )
{
    /* Never sleep or stop the SMC: it is the system PMU. Detach only. */
    Hw->SessionUp = FALSE;
}

BOOLEAN
AppleSmcHwIsUp(
    _In_ PAPPLE_SMC_HW Hw
    )
{
    return Hw->SessionUp && Hw->Session.booted && !Hw->Session.crashed;
}

static NTSTATUS
HwRequireUp(PAPPLE_SMC_HW Hw)
{
    if (!Hw->Mapped || !Hw->SessionUp)
        return STATUS_DEVICE_NOT_READY;
    if (Hw->Session.crashed)
        return STATUS_DEVICE_HARDWARE_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcHwWriteU32(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ uint32_t Value
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_write_u32(&Hw->Session, Key, Value));
}

NTSTATUS
AppleSmcHwRead(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _In_ UCHAR Size,
    _Out_writes_bytes_(Size) PUCHAR Out
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    status = AppleSmcHwStatusFromSession(
        ntasi_smc_session_read(&Hw->Session, Key, Size, Out));
    if ((Key >> 24) == 'T' || (Key >> 24) == 'F') {
        uint32_t lo = 0, hi = 0;
        if (NT_SUCCESS(status) && Size <= 8) {
            UCHAR i;
            for (i = 0; i < Size && i < 4; ++i)
                lo |= (uint32_t)Out[i] << (8 * i);
            for (; i < Size; ++i)
                hi |= (uint32_t)Out[i] << (8 * (i - 4));
        }
        HwProgress(Hw, 2, 0, Key);
        HwProgress(Hw, 2, 1, Size);
        HwProgress(Hw, 2, 2, lo);
        HwProgress(Hw, 2, 3, hi);
        HwProgress(Hw, 2, 4, (uint32_t)status);
    }
    return status;
}

NTSTATUS
AppleSmcHwGetKeyByIndex(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Index,
    _Out_ uint32_t *KeyOut
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    return AppleSmcHwStatusFromSession(
        ntasi_smc_session_get_key_by_index(&Hw->Session, Index, KeyOut));
}

NTSTATUS
AppleSmcHwGetKeyInfo(
    _Inout_ PAPPLE_SMC_HW Hw,
    _In_ uint32_t Key,
    _Out_ struct ntasi_smc_key_info *Info
    )
{
    NTSTATUS status = HwRequireUp(Hw);

    if (!NT_SUCCESS(status))
        return status;
    status = AppleSmcHwStatusFromSession(
        ntasi_smc_session_get_key_info(&Hw->Session, Key, Info));
    if (NT_SUCCESS(status) && ((Key >> 24) == 'T' || (Key >> 24) == 'F')) {
        HwProgress(Hw, 3, 0, Key);
        HwProgress(Hw, 3, 1, Info->size);
        HwProgress(Hw, 3, 2, Info->type_code);
    }
    return status;
}
