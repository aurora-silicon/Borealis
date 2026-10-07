/* SPDX-License-Identifier: MIT */
/* M5/J714s platform core. The device sees a low IOVA; the native DART ABI
 * additionally requires bit40. CPU physical addresses are never returned to
 * the radio frontends as DMA addresses.
 *
 * Failure boundaries: partial MAP retains storage until matching UNMAPs
 * complete; an unconfirmed UNMAP quarantines storage and its IOVA reservation;
 * published buffers cannot take the unpublished cleanup path. Control owns
 * this instance exclusively while ROM/firmware startup is incomplete.
 *
 * Wire reference: Linux apple-dart-x1n1.c and the J714s generated FDT.
 * No device firmware, calibration bytes, or native page tables are embedded. */
#include "CentauriDma.h"

#define CEN_DART_TAG 'DN1C'
#define CEN_DART_PAGE 0x4000u
#define CEN_DART_LEAF 0x2000000u
#define CEN_DART_FIRST 0x100000u
#define CEN_DART_END 0x3fefc000u
#define CEN_DART_PAGES ((CEN_DART_END-CEN_DART_FIRST)/CEN_DART_PAGE)
#define CEN_DART_WORDS ((CEN_DART_PAGES+31)/32)
#define CEN_DART_FORCE 0x10000000000ULL
#define CEN_DART_ALIAS 0x61f04000ULL
#define CEN_DART_ID 1u
#define CEN_DART_OPS 32u

typedef struct _CEN_DART_OP { ULONG Op, Flags; UINT64 Arg[6]; LONGLONG Ret; } CEN_DART_OP;
typedef struct _CEN_DART_BATCH { ULONG Count, Flags; LONG Status; ULONG Done; CEN_DART_OP Op[CEN_DART_OPS]; } CEN_DART_BATCH;
C_ASSERT(sizeof(CEN_DART_OP)==64);
C_ASSERT(FIELD_OFFSET(CEN_DART_BATCH,Op)==16);
C_ASSERT(sizeof(CEN_DART_BATCH)<=CEN_DART_PAGE);

typedef struct _CEN_DART_STREAM {
    RTL_BITMAP Bitmap;
    ULONG Bits[CEN_DART_WORDS];
    ULONG LeafMask;
    BOOLEAN Attached;
} CEN_DART_STREAM;
typedef struct _CEN_DART_BUFFER {
    LIST_ENTRY Link;
    PVOID Original;
    PUCHAR Va;
    UINT64 Ipa, Iova;
    SIZE_T Length, Mapped;
    ULONG Sid, First, Pages;
    BOOLEAN Published;
} CEN_DART_BUFFER;
struct _CEN_DART {
    FAST_MUTEX Lock;
    PUCHAR Mmio;
    PVOID BatchOriginal;
    CEN_DART_BATCH *Batch;
    UINT64 BatchIpa;
    CEN_DART_STREAM Stream[3];
    LIST_ENTRY Buffers;
    CEN_DART_STATS Stats;
};

static PVOID CenAlignedMemory(SIZE_T Length, PUCHAR *Va, UINT64 *Ipa)
{
    PHYSICAL_ADDRESS low={0}, high, boundary={0};
    PVOID original;
    SIZE_T offset;
    high.QuadPart=MAXLONGLONG;
    original=MmAllocateContiguousMemorySpecifyCache(Length+CEN_DART_PAGE-1,
                                                   low,high,boundary,MmCached);
    if (!original) return NULL;
    *Ipa=MmGetPhysicalAddress(original).QuadPart;
    offset=(SIZE_T)((CEN_DART_PAGE-(*Ipa & (CEN_DART_PAGE-1))) & (CEN_DART_PAGE-1));
    *Va=(PUCHAR)original+offset;
    *Ipa+=offset;
    RtlZeroMemory(*Va,Length);
    return original;
}

/* Caller serializes the complete batch and mapping ledger with Lock. */
static NTSTATUS CenSubmit(CEN_DART *D, ULONG Count)
{
    CEN_DART_BATCH *b=D->Batch;
    if (!Count || Count>CEN_DART_OPS || D->Stats.Poisoned)
        return STATUS_INVALID_DEVICE_STATE;
    b->Count=Count; b->Flags=0; b->Status=-1; b->Done=0;
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG64((PULONG64)(D->Mmio+0x800+8*CEN_DART_ID),D->BatchIpa);
    KeMemoryBarrier();
    ++D->Stats.Batches;
    D->Stats.LastBatchStatus=b->Status;
    D->Stats.LastBatchDone=b->Done;
    D->Stats.LastBatchCount=Count;
    if (b->Done>Count || (!b->Status && b->Done!=Count)) {
        D->Stats.Poisoned=1;
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    return b->Status==0 && b->Done==Count ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static VOID CenClear(CEN_DART *D) { RtlZeroMemory(D->Batch,sizeof(*D->Batch)); }

NTSTATUS CenDartCreate(CEN_DART **Result)
{
    CEN_DART *d;
    PHYSICAL_ADDRESS alias;
    NTSTATUS status=STATUS_INSUFFICIENT_RESOURCES;
    *Result=NULL;
    d=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*d),CEN_DART_TAG);
    if (!d) return status;
    ExInitializeFastMutex(&d->Lock);
    InitializeListHead(&d->Buffers);
    for (ULONG i=0;i<3;i++) RtlInitializeBitMap(&d->Stream[i].Bitmap,d->Stream[i].Bits,CEN_DART_PAGES);
    alias.QuadPart=CEN_DART_ALIAS;
    d->Mmio=MmMapIoSpaceEx(alias,CEN_DART_PAGE,PAGE_READWRITE|PAGE_NOCACHE);
    if (!d->Mmio) goto failed;
    if (READ_REGISTER_ULONG64((PULONG64)d->Mmio)!=0x78316e31 ||
        READ_REGISTER_ULONG64((PULONG64)(d->Mmio+8))!=1 ||
        READ_REGISTER_ULONG64((PULONG64)(d->Mmio+16))<CEN_DART_OPS ||
        !(READ_REGISTER_ULONG64((PULONG64)(d->Mmio+24))&1)) {
        status=STATUS_REVISION_MISMATCH;goto failed;
    }
    d->BatchOriginal=CenAlignedMemory(CEN_DART_PAGE,(PUCHAR *)&d->Batch,&d->BatchIpa);
    if (!d->BatchOriginal) goto failed;
    CenClear(d);d->Batch->Op[0].Op=1; /* INIT/POWERUP */
    status=CenSubmit(d,1);
    if (!NT_SUCCESS(status)) goto failed;
    *Result=d;return STATUS_SUCCESS;
failed:
    if (d->BatchOriginal) MmFreeContiguousMemory(d->BatchOriginal);
    if (d->Mmio) MmUnmapIoSpace(d->Mmio,CEN_DART_PAGE);
    ExFreePoolWithTag(d,CEN_DART_TAG);
    return status;
}

static NTSTATUS CenAttach(CEN_DART *D, ULONG Sid)
{
    CEN_DART_STREAM *s=&D->Stream[Sid-1];
    NTSTATUS status;
    if (s->Attached) return STATUS_SUCCESS;
    CenClear(D);
    D->Batch->Op[0].Op=6;D->Batch->Op[0].Arg[0]=Sid; /* DISABLE */
    D->Batch->Op[1].Op=2;D->Batch->Op[1].Arg[0]=Sid;
    D->Batch->Op[1].Arg[1]=CEN_DART_FORCE|CEN_DART_FIRST;
    D->Batch->Op[1].Arg[2]=1; /* attach root at native level1 */
    D->Batch->Op[2].Op=5;D->Batch->Op[2].Arg[0]=Sid; /* ENABLE */
    status=CenSubmit(D,3);
    if (NT_SUCCESS(status)) s->Attached=TRUE;
    return status;
}

static NTSTATUS CenUnmap(CEN_DART *D, CEN_DART_BUFFER *B)
{
    SIZE_T done=0;
    ULONG count=0;
    if (!B->Mapped) return STATUS_SUCCESS;
    CenClear(D);
    while (done<B->Mapped) {
        UINT64 dva=B->Iova+done;
        SIZE_T length=min(B->Mapped-done,CEN_DART_LEAF-(SIZE_T)(dva&(CEN_DART_LEAF-1)));
        CEN_DART_OP *op=&D->Batch->Op[count++];
        op->Op=4;op->Arg[0]=B->Sid;op->Arg[1]=CEN_DART_FORCE|dva;op->Arg[2]=length;
        done+=length;
    }
    if (!NT_SUCCESS(CenSubmit(D,count))) {
        D->Stats.Poisoned=1;
        return STATUS_IO_DEVICE_ERROR;
    }
    D->Stats.Unmaps+=count;B->Mapped=0;
    return STATUS_SUCCESS;
}

NTSTATUS CenDartAllocate(CEN_DART *D, ULONG Sid, SIZE_T Length, CEN_DMA *Buffer)
{
    CEN_DART_BUFFER *b;
    CEN_DART_STREAM *s;
    NTSTATUS status;
    ULONG count=0, first, leaves=0;
    SIZE_T done=0;
    if (!D || !Buffer || Sid<1 || Sid>3 || !Length || Length>0x4000000)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(Buffer,sizeof(*Buffer));
    Length=(Length+CEN_DART_PAGE-1)&~(SIZE_T)(CEN_DART_PAGE-1);
    b=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*b),CEN_DART_TAG);
    if (!b) return STATUS_INSUFFICIENT_RESOURCES;
    b->Original=CenAlignedMemory(Length,&b->Va,&b->Ipa);
    if (!b->Original) { ExFreePoolWithTag(b,CEN_DART_TAG);return STATUS_INSUFFICIENT_RESOURCES; }
    b->Length=Length;b->Sid=Sid;b->Pages=(ULONG)(Length/CEN_DART_PAGE);
    ExAcquireFastMutex(&D->Lock);
    if (D->Stats.Poisoned) { status=STATUS_INVALID_DEVICE_STATE;goto no_reservation; }
    s=&D->Stream[Sid-1];
    status=CenAttach(D,Sid);
    if (!NT_SUCCESS(status)) goto no_reservation;
    first=RtlFindClearBitsAndSet(&s->Bitmap,b->Pages,0);
    if (first==MAXULONG) { status=STATUS_INSUFFICIENT_RESOURCES;goto no_reservation; }
    b->First=first;b->Iova=CEN_DART_FIRST+(UINT64)first*CEN_DART_PAGE;
    InsertTailList(&D->Buffers,&b->Link);++D->Stats.LiveAllocations;
    /* Attach all missing leaf tables in one batch, then publish all runs in
     * another. A buffer <=64MiB occupies at most three32MiB leaves. */
    CenClear(D);
    for (UINT64 dva=b->Iova;dva<b->Iova+Length;dva=(dva&~(UINT64)(CEN_DART_LEAF-1))+CEN_DART_LEAF) {
        ULONG leaf=(ULONG)(dva/ CEN_DART_LEAF);
        if (!(s->LeafMask&(1u<<leaf))) {
            CEN_DART_OP *op=&D->Batch->Op[count++];
            op->Op=2;op->Arg[0]=Sid;op->Arg[1]=CEN_DART_FORCE|dva;op->Arg[2]=2;
            leaves|=1u<<leaf;
        }
    }
    if (count) {
        status=CenSubmit(D,count);
        if (!NT_SUCCESS(status)) goto rollback;
        s->LeafMask|=leaves;
    }
    CenClear(D);count=0;
    while (done<Length) {
        UINT64 dva=b->Iova+done;
        SIZE_T length=min(Length-done,CEN_DART_LEAF-(SIZE_T)(dva&(CEN_DART_LEAF-1)));
        CEN_DART_OP *op=&D->Batch->Op[count++];
        op->Op=3;op->Arg[0]=Sid;op->Arg[1]=CEN_DART_FORCE|dva;
        op->Arg[2]=b->Ipa+done;op->Arg[3]=length;op->Arg[4]=7; /* R/W/coherent */
        done+=length;
    }
    status=CenSubmit(D,count);
    for (ULONG i=0;i<min(D->Batch->Done,count);i++) b->Mapped+=(SIZE_T)D->Batch->Op[i].Arg[3];
    D->Stats.Maps+=D->Batch->Done;
    if (!NT_SUCCESS(status)) goto rollback;
    ++D->Stats.Allocations;
    Buffer->Va=b->Va;Buffer->DeviceAddress=b->Iova;Buffer->Length=Length;Buffer->Token=b;
    ExReleaseFastMutex(&D->Lock);return STATUS_SUCCESS;
rollback:
    if (D->Stats.Poisoned || !NT_SUCCESS(CenUnmap(D,b))) {
        /* Keep bitmap/list/storage together until a platform reset. */
        D->Stats.Poisoned=1;
        ExReleaseFastMutex(&D->Lock);return status;
    }
    RemoveEntryList(&b->Link);--D->Stats.LiveAllocations;
    RtlClearBits(&s->Bitmap,b->First,b->Pages);
no_reservation:
    ExReleaseFastMutex(&D->Lock);
    MmFreeContiguousMemory(b->Original);ExFreePoolWithTag(b,CEN_DART_TAG);
    return status;
}

NTSTATUS CenDartFreeUnpublished(CEN_DART *D, CEN_DMA *Buffer)
{
    CEN_DART_BUFFER *b=NULL;
    NTSTATUS status;
    if (!D || !Buffer || !Buffer->Token) return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&D->Lock);
    for (PLIST_ENTRY link=D->Buffers.Flink;link!=&D->Buffers;link=link->Flink) {
        CEN_DART_BUFFER *candidate=CONTAINING_RECORD(link,CEN_DART_BUFFER,Link);
        if (candidate==Buffer->Token) { b=candidate;break; }
    }
    if (!b) { ExReleaseFastMutex(&D->Lock);return STATUS_INVALID_PARAMETER; }
    if (b->Published) { ExReleaseFastMutex(&D->Lock);return STATUS_DEVICE_BUSY; }
    status=CenUnmap(D,b);
    if (!NT_SUCCESS(status)) { ExReleaseFastMutex(&D->Lock);return status; }
    RtlClearBits(&D->Stream[b->Sid-1].Bitmap,b->First,b->Pages);
    RemoveEntryList(&b->Link);--D->Stats.LiveAllocations;
    RtlZeroMemory(Buffer,sizeof(*Buffer));
    ExReleaseFastMutex(&D->Lock);
    MmFreeContiguousMemory(b->Original);ExFreePoolWithTag(b,CEN_DART_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS CenDartPublish(CEN_DART *D, CEN_DMA *Buffer)
{
    NTSTATUS status=STATUS_INVALID_PARAMETER;
    if (!D || !Buffer || !Buffer->Token) return status;
    ExAcquireFastMutex(&D->Lock);
    for (PLIST_ENTRY link=D->Buffers.Flink;link!=&D->Buffers;link=link->Flink) {
        CEN_DART_BUFFER *b=CONTAINING_RECORD(link,CEN_DART_BUFFER,Link);
        if (b==Buffer->Token) { b->Published=TRUE;status=STATUS_SUCCESS;break; }
    }
    ExReleaseFastMutex(&D->Lock);
    return status;
}

VOID CenDartStatistics(CEN_DART *D, CEN_DART_STATS *Stats)
{
    ExAcquireFastMutex(&D->Lock);*Stats=D->Stats;ExReleaseFastMutex(&D->Lock);
}

NTSTATUS CenDartDestroy(CEN_DART *D)
{
    ULONG count=0;
    NTSTATUS status;
    ExAcquireFastMutex(&D->Lock);
    if (D->Stats.LiveAllocations || D->Stats.Poisoned) {
        ExReleaseFastMutex(&D->Lock);return STATUS_DEVICE_BUSY;
    }
    CenClear(D);
    for (ULONG i=0;i<3;i++) if (D->Stream[i].Attached) {
        D->Batch->Op[count].Op=6;D->Batch->Op[count++].Arg[0]=i+1;
    }
    status=count?CenSubmit(D,count):STATUS_SUCCESS;
    ExReleaseFastMutex(&D->Lock);
    if (!NT_SUCCESS(status)) return status;
    MmFreeContiguousMemory(D->BatchOriginal);MmUnmapIoSpace(D->Mmio,CEN_DART_PAGE);
    ExFreePoolWithTag(D,CEN_DART_TAG);return STATUS_SUCCESS;
}

NTSTATUS CenDartArmReset(CEN_DART *D, UINT64 Result[4])
{
    NTSTATUS status=STATUS_INVALID_DEVICE_STATE;
    if (!D || !Result) return STATUS_INVALID_PARAMETER;
    ExAcquireFastMutex(&D->Lock);
    if (!D->Stats.Poisoned &&
        READ_REGISTER_ULONG64((PULONG64)(D->Mmio+0x80))==0x4e31525300000001ULL) {
        WRITE_REGISTER_ULONG64((PULONG64)(D->Mmio+0x1018),0x4e31525300000001ULL);
        KeMemoryBarrier();
        for (ULONG i=0;i<4;i++) Result[i]=READ_REGISTER_ULONG64((PULONG64)(D->Mmio+0x60+i*8));
        status=!Result[0] && Result[3]==1 ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
    }
    ExReleaseFastMutex(&D->Lock);
    return status;
}

VOID CenDartResetSnapshot(CEN_DART *D, UINT64 Result[4], UINT64 *Cleanup)
{
    if (!D || !Result || !Cleanup) return;
    ExAcquireFastMutex(&D->Lock);
    if (READ_REGISTER_ULONG64((PULONG64)(D->Mmio+0x80))==0x4e31525300000001ULL) {
        for (ULONG i=0;i<4;i++) Result[i]=READ_REGISTER_ULONG64((PULONG64)(D->Mmio+0x60+i*8));
        *Cleanup=READ_REGISTER_ULONG64((PULONG64)(D->Mmio+0x88));
    }
    ExReleaseFastMutex(&D->Lock);
}
