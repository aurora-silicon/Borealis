/* SPDX-License-Identifier: MIT */
/*
 * x1n1 paravirt DART helper.  See AppleX1n1Iommu.h.
 *
 * Sequencing follows drivers/iommu/apple-dart-x1n1.c in the x1n1 Linux tree:
 *   apple_dart_x1n1_ensure_init()  -> DART_INIT
 *   attach_dev()                   -> DISABLE(sid), ATTACH(sid, dma_min, 1),
 *                                     per-block ATTACH(sid, iova, 2), ENABLE(sid)
 *   map_pages()                    -> MAP(sid, iova, pa, size, prot) within
 *                                     one 32 MiB block
 * The HVC transport (sptm_hv_iommu_call) takes the same arguments with the
 * dart id in x0; its MAP ignores prot and installs a cacheable R/W PTE.
 */

#include "AppleX1n1Iommu.h"

#define X1N1_POOL_TAG 'nx1A'

static NTSTATUS
AppleX1n1Call(
    PAPPLE_X1N1_DART Dart,
    ULONG Op,
    ULONGLONG Result
    )
{
    if (Dart != NULL) {
        Dart->LastHvcOp = Op;
        Dart->LastHvcResult = Result;
    }
    return Result == 0ULL ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

NTSTATUS
AppleX1n1Probe(
    void
    )
{
    return AppleX1n1HvcPing() == APPLE_X1N1_MAGIC ?
        STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

static NTSTATUS
AppleX1n1AttachBlockLocked(
    PAPPLE_X1N1_DART Dart,
    ULONGLONG Iova
    )
{
    ULONGLONG block = Iova >> APPLE_X1N1_DART_BLOCK_SHIFT;
    NTSTATUS status;

    if (Dart->AttachedBlockValid && Dart->AttachedBlock == block)
        return STATUS_SUCCESS;
    status = AppleX1n1Call(
        Dart, 0xa512,
        AppleX1n1HvcDartAttach(Dart->DartId, Dart->Sid, Iova, 2ULL));
    if (!NT_SUCCESS(status))
        return status;
    Dart->AttachedBlock = block;
    Dart->AttachedBlockValid = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleX1n1DartOpen(
    PAPPLE_X1N1_DART Dart,
    ULONG DartId,
    ULONG Sid,
    ULONGLONG IovaBase,
    ULONGLONG IovaSize
    )
{
    NTSTATUS status;

    if (Dart == NULL || DartId > 0xffU || Sid > 0xffU ||
        (IovaBase & (APPLE_X1N1_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        IovaSize < APPLE_X1N1_DART_PAGE_SIZE ||
        IovaBase + IovaSize < IovaBase)
        return STATUS_INVALID_PARAMETER;

    RtlZeroMemory(Dart, sizeof(*Dart));
    KeInitializeSpinLock(&Dart->Lock);
    Dart->DartId = DartId;
    Dart->Sid = Sid;
    Dart->IovaBase = IovaBase;
    Dart->IovaEnd = (IovaBase + IovaSize) & ~(APPLE_X1N1_DART_PAGE_SIZE - 1ULL);
    Dart->IovaNext = IovaBase;

    status = AppleX1n1Probe();
    if (!NT_SUCCESS(status))
        return status;
    status = AppleX1n1Call(Dart, 0xa511, AppleX1n1HvcDartInit(DartId));
    if (!NT_SUCCESS(status))
        return status;
    /* The stream stays disabled while its tables are installed. */
    status = AppleX1n1Call(
        Dart, 0xa515, AppleX1n1HvcDartEnable(DartId, Sid, 0ULL));
    if (!NT_SUCCESS(status))
        return status;
    status = AppleX1n1Call(
        Dart, 0xa512, AppleX1n1HvcDartAttach(DartId, Sid, IovaBase, 1ULL));
    if (!NT_SUCCESS(status))
        return status;
    status = AppleX1n1AttachBlockLocked(Dart, IovaBase);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleX1n1Call(
        Dart, 0xa515, AppleX1n1HvcDartEnable(DartId, Sid, 1ULL));
    if (!NT_SUCCESS(status))
        return status;
    Dart->Ready = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS
AppleX1n1DartMap(
    PAPPLE_X1N1_DART Dart,
    PHYSICAL_ADDRESS Pa,
    SIZE_T Size,
    ULONGLONG *Iova
    )
{
    KIRQL oldIrql;
    ULONGLONG start;
    ULONGLONG offset;
    NTSTATUS status = STATUS_SUCCESS;

    if (Dart == NULL || Iova == NULL || !Dart->Ready || Size == 0U ||
        (Size & (APPLE_X1N1_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        ((ULONGLONG)Pa.QuadPart & (APPLE_X1N1_DART_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    KeAcquireSpinLock(&Dart->Lock, &oldIrql);
    start = Dart->IovaNext;
    if (start + Size < start || start + Size > Dart->IovaEnd) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto Exit;
    }
    /* One MAP per 32 MiB block, exactly like the Linux batch builder. */
    for (offset = 0; offset < Size;) {
        ULONGLONG iova = start + offset;
        ULONGLONG blockEnd =
            (iova | (APPLE_X1N1_DART_BLOCK_SIZE - 1ULL)) + 1ULL;
        ULONGLONG chunk = Size - offset;

        if (iova + chunk > blockEnd)
            chunk = blockEnd - iova;
        status = AppleX1n1AttachBlockLocked(Dart, iova);
        if (!NT_SUCCESS(status))
            goto Unwind;
        status = AppleX1n1Call(
            Dart, 0xa513,
            AppleX1n1HvcDartMap(
                Dart->DartId, Dart->Sid, iova,
                (ULONGLONG)Pa.QuadPart + offset, chunk,
                APPLE_X1N1_DART_PROT_RW_CACHED));
        if (!NT_SUCCESS(status))
            goto Unwind;
        offset += chunk;
    }
    Dart->IovaNext = start + Size;
    Dart->MapCount++;
    *Iova = start;
    goto Exit;

Unwind:
    if (offset != 0ULL) {
        (void)AppleX1n1HvcDartUnmap(Dart->DartId, Dart->Sid, start, offset);
    }
    /* Never hand out a DVA whose block state is uncertain. */
    Dart->IovaNext = start + Size;

Exit:
    KeReleaseSpinLock(&Dart->Lock, oldIrql);
    return status;
}

NTSTATUS
AppleX1n1DartUnmap(
    PAPPLE_X1N1_DART Dart,
    ULONGLONG Iova,
    SIZE_T Size
    )
{
    KIRQL oldIrql;
    ULONGLONG offset;
    NTSTATUS status = STATUS_SUCCESS;

    if (Dart == NULL || !Dart->Ready || Size == 0U ||
        (Size & (APPLE_X1N1_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Iova & (APPLE_X1N1_DART_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;
    KeAcquireSpinLock(&Dart->Lock, &oldIrql);
    for (offset = 0; offset < Size;) {
        ULONGLONG iova = Iova + offset;
        ULONGLONG blockEnd =
            (iova | (APPLE_X1N1_DART_BLOCK_SIZE - 1ULL)) + 1ULL;
        ULONGLONG chunk = Size - offset;

        if (iova + chunk > blockEnd)
            chunk = blockEnd - iova;
        status = AppleX1n1Call(
            Dart, 0xa514,
            AppleX1n1HvcDartUnmap(Dart->DartId, Dart->Sid, iova, chunk));
        if (!NT_SUCCESS(status))
            break;
        offset += chunk;
    }
    KeReleaseSpinLock(&Dart->Lock, oldIrql);
    return status;
}

NTSTATUS
AppleX1n1DmaAllocate(
    PAPPLE_X1N1_DART Dart,
    SIZE_T Size,
    PAPPLE_X1N1_DMA_BUFFER Buffer
    )
{
    PHYSICAL_ADDRESS lowest;
    PHYSICAL_ADDRESS highest;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS basePa;
    ULONGLONG alignedPa;
    SIZE_T rounded;
    NTSTATUS status;

    if (Dart == NULL || Buffer == NULL || Size == 0U)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Buffer, sizeof(*Buffer));
    rounded = (Size + APPLE_X1N1_DART_PAGE_SIZE - 1U) &
              ~(SIZE_T)(APPLE_X1N1_DART_PAGE_SIZE - 1U);
    if (rounded < Size)
        return STATUS_INTEGER_OVERFLOW;
    /*
     * MmAllocateContiguousMemorySpecifyCache only promises native page
     * alignment; over-allocate one DART page and align inside the block.
     * Non-cached: the coprocessor reads through the fabric and the shared
     * RTKit/firmware buffers are low-bandwidth, so coherence does not
     * depend on any cache-maintenance API.
     */
    lowest.QuadPart = 0;
    highest.QuadPart = MAXLONGLONG;
    boundary.QuadPart = 0;
    Buffer->AllocationSize = rounded + APPLE_X1N1_DART_PAGE_SIZE;
    Buffer->AllocationVa = MmAllocateContiguousMemorySpecifyCache(
        Buffer->AllocationSize, lowest, highest, boundary, MmNonCached);
    if (Buffer->AllocationVa == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(Buffer->AllocationVa, Buffer->AllocationSize);
    basePa = MmGetPhysicalAddress(Buffer->AllocationVa);
    alignedPa = ((ULONGLONG)basePa.QuadPart + APPLE_X1N1_DART_PAGE_SIZE - 1ULL) &
                ~(APPLE_X1N1_DART_PAGE_SIZE - 1ULL);
    Buffer->Pa.QuadPart = (LONGLONG)alignedPa;
    Buffer->Va = (PUCHAR)Buffer->AllocationVa +
                 (alignedPa - (ULONGLONG)basePa.QuadPart);
    Buffer->Size = rounded;
    status = AppleX1n1DartMap(Dart, Buffer->Pa, Buffer->Size, &Buffer->Iova);
    if (!NT_SUCCESS(status)) {
        MmFreeContiguousMemorySpecifyCache(
            Buffer->AllocationVa, Buffer->AllocationSize, MmNonCached);
        RtlZeroMemory(Buffer, sizeof(*Buffer));
        return status;
    }
    Buffer->Mapped = TRUE;
    return STATUS_SUCCESS;
}

void
AppleX1n1DmaFree(
    PAPPLE_X1N1_DART Dart,
    PAPPLE_X1N1_DMA_BUFFER Buffer
    )
{
    if (Buffer == NULL || Buffer->AllocationVa == NULL)
        return;
    if (Buffer->Mapped && Dart != NULL)
        (void)AppleX1n1DartUnmap(Dart, Buffer->Iova, Buffer->Size);
    MmFreeContiguousMemorySpecifyCache(
        Buffer->AllocationVa, Buffer->AllocationSize, MmNonCached);
    RtlZeroMemory(Buffer, sizeof(*Buffer));
}
