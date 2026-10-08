/* SPDX-License-Identifier: MIT */
#include "AppleDartX1n1Platform.h"

#define APPLE_DART_X1N1_TAG 'XDaA'
#define APPLE_DART_X1N1_MMIO_SIZE 0x4000u
#define APPLE_DART_X1N1_DOORBELL 0x800u

struct _APPLE_DART_X1N1_PLATFORM {
    FAST_MUTEX Lock;
    PUCHAR Mmio;
    PVOID BatchAllocation;
    UINT64 BatchIpa;
    struct asi_dart_x1n1_transport Transport;
};

static NTSTATUS AppleDartX1n1Status(int Status)
{
    switch (Status) {
    case ASI_DART_X1N1_OK: return STATUS_SUCCESS;
    case ASI_DART_X1N1_ERR_ARGUMENT: return STATUS_INVALID_PARAMETER;
    case ASI_DART_X1N1_ERR_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    case ASI_DART_X1N1_ERR_CAPACITY: return STATUS_BUFFER_TOO_SMALL;
    case ASI_DART_X1N1_ERR_NOT_FOUND: return STATUS_NOT_FOUND;
    case ASI_DART_X1N1_ERR_PROTOCOL: return STATUS_DEVICE_PROTOCOL_ERROR;
    default: return STATUS_IO_DEVICE_ERROR;
    }
}

static int AppleDartX1n1Submit(void *Context, uint32_t DartId,
                              struct asi_dart_x1n1_batch *Batch)
{
    APPLE_DART_X1N1_PLATFORM *p = Context;
    if (DartId > 255 || Batch != p->Transport.batch)
        return -1;
    /* Guard against accidentally broadening this read-only provider. */
    if (!Batch->count || Batch->count > ASI_DART_X1N1_BATCH_OPS)
        return -1;
    for (ULONG i = 0; i < Batch->count; ++i)
        if (Batch->op[i].op != ASI_DART_X1N1_RETAINED_INFO &&
            Batch->op[i].op != ASI_DART_X1N1_RETAINED_RUN)
            return -1;
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG64((PULONG64)(p->Mmio + APPLE_DART_X1N1_DOORBELL + 8u * DartId),
                           p->BatchIpa);
    KeMemoryBarrier();
    return 0;
}

NTSTATUS AppleDartX1n1PlatformCreate(PHYSICAL_ADDRESS Alias, SIZE_T Length,
                                    APPLE_DART_X1N1_PLATFORM **Result)
{
    APPLE_DART_X1N1_PLATFORM *p;
    PHYSICAL_ADDRESS low = {0}, high, boundary = {0};
    UINT64 allocationIpa;
    SIZE_T offset;
    NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
    if (!Result)
        return STATUS_INVALID_PARAMETER;
    *Result = NULL;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || Alias.QuadPart <= 0 ||
        ((UINT64)Alias.QuadPart & (ASI_DART_X1N1_PAGE - 1)) ||
        Length < APPLE_DART_X1N1_MMIO_SIZE ||
        (UINT64)Alias.QuadPart > MAXLONGLONG - APPLE_DART_X1N1_MMIO_SIZE)
        return STATUS_INVALID_PARAMETER;
    p = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*p), APPLE_DART_X1N1_TAG);
    if (!p)
        return status;
    ExInitializeFastMutex(&p->Lock);
    p->Mmio = MmMapIoSpaceEx(Alias, APPLE_DART_X1N1_MMIO_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!p->Mmio)
        goto failed;
    p->Transport.caps.magic = READ_REGISTER_ULONG64((PULONG64)p->Mmio);
    p->Transport.caps.version = READ_REGISTER_ULONG64((PULONG64)(p->Mmio + 8));
    p->Transport.caps.max_ops = READ_REGISTER_ULONG64((PULONG64)(p->Mmio + 16));
    p->Transport.caps.features = READ_REGISTER_ULONG64((PULONG64)(p->Mmio + 24));
    status = AppleDartX1n1Status(asi_dart_x1n1_caps_check(&p->Transport.caps));
    if (!NT_SUCCESS(status))
        goto failed;
    high.QuadPart = MAXLONGLONG;
    p->BatchAllocation = MmAllocateContiguousMemorySpecifyCache(
        (SIZE_T)(2 * ASI_DART_X1N1_PAGE - 1), low, high, boundary, MmCached);
    if (!p->BatchAllocation) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto failed;
    }
    allocationIpa = (UINT64)MmGetPhysicalAddress(p->BatchAllocation).QuadPart;
    offset = (SIZE_T)((ASI_DART_X1N1_PAGE - (allocationIpa & (ASI_DART_X1N1_PAGE - 1))) &
                      (ASI_DART_X1N1_PAGE - 1));
    p->Transport.batch = (struct asi_dart_x1n1_batch *)((PUCHAR)p->BatchAllocation + offset);
    p->BatchIpa = allocationIpa + offset;
    RtlZeroMemory(p->Transport.batch, sizeof(*p->Transport.batch));
    p->Transport.submit = AppleDartX1n1Submit;
    p->Transport.context = p;
    *Result = p;
    return STATUS_SUCCESS;
failed:
    AppleDartX1n1PlatformDestroy(p);
    return status;
}

NTSTATUS AppleDartX1n1PlatformReadRetained(APPLE_DART_X1N1_PLATFORM *p,
                                         ULONG DartId, ULONG Sid,
                                         UINT64 DvaBase, UINT64 DvaSize,
                                         APPLE_DART_X1N1_RETAINED *Result)
{
    struct asi_dart_x1n1_info info;
    struct asi_dart_x1n1_run *runs = NULL;
    struct asi_dart_x1n1_snapshot snapshot = {0};
    int coreStatus;
    NTSTATUS status;
    if (!p || !Result || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    /* Caller supplies a fresh output object, not an existing allocation. */
    RtlZeroMemory(Result, sizeof(*Result));
    ExAcquireFastMutex(&p->Lock);
    coreStatus = asi_dart_x1n1_get_info(&p->Transport, DartId, Sid, &info);
    status = AppleDartX1n1Status(coreStatus);
    if (!NT_SUCCESS(status))
        goto done;
    if (info.dva_base != DvaBase || info.dva_size != DvaSize) {
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
        goto done;
    }
    if (info.run_count) {
        runs = ExAllocatePool2(POOL_FLAG_NON_PAGED,
            (SIZE_T)info.run_count * sizeof(*runs), APPLE_DART_X1N1_TAG);
        if (!runs) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto done;
        }
    }
    coreStatus = asi_dart_x1n1_read_snapshot(&p->Transport, &info, runs,
                                           info.run_count, &snapshot);
    status = AppleDartX1n1Status(coreStatus);
    if (NT_SUCCESS(status)) {
        Result->Storage = runs;
        Result->Snapshot = snapshot;
        runs = NULL;
    }
done:
    ExReleaseFastMutex(&p->Lock);
    if (runs)
        ExFreePoolWithTag(runs, APPLE_DART_X1N1_TAG);
    return status;
}

VOID AppleDartX1n1RetainedRelease(APPLE_DART_X1N1_RETAINED *Retained)
{
    if (!Retained)
        return;
    if (Retained->Storage)
        ExFreePoolWithTag(Retained->Storage, APPLE_DART_X1N1_TAG);
    RtlZeroMemory(Retained, sizeof(*Retained));
}

VOID AppleDartX1n1PlatformDestroy(APPLE_DART_X1N1_PLATFORM *p)
{
    if (!p)
        return;
    if (p->BatchAllocation)
        MmFreeContiguousMemory(p->BatchAllocation);
    if (p->Mmio)
        MmUnmapIoSpace(p->Mmio, APPLE_DART_X1N1_MMIO_SIZE);
    ExFreePoolWithTag(p, APPLE_DART_X1N1_TAG);
}
