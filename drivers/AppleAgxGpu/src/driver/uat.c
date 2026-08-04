/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- per-VM UAT context management: TTBAT slot allocation, PTE
 * writes, and the TLBI + handoff protocol, wrapping agx-uat-core.
 * See ../../README.md SS4 "Memory (UAT)" and
 * drivers/AppleAgxGpu/README.md SS5 (the seam this file is a shell
 * around) / SS9 ("GPU VA / DxgkDdiBuildPagingBuffer" row, even though this
 * is not a WDDM driver -- the mapping table there is still the right
 * mental model for what a bind does).
 *
 * Context allocation and mutation below are real: each VM owns physically
 * contiguous, 16-KiB-aligned, zeroed TTBR0/L2/L3 memory; VM_BIND journals a
 * complete ioctl and commits it with one ASID TLBI. Publication remains
 * fail-closed until PrepareHardware/firmware boot supply the live TTBAT,
 * inherited firmware TTBR1, and Dekker handoff mappings. See
 * NEEDS-HARDWARE.md "UAT TLB invalidate + PPL/handoff".
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

#include "agxkmd.h"

#define AGXKMD_UAT_TABLE_POOL_TAG 'TAGU' /* "UGAT": UAT table metadata */
#define AGXKMD_UAT_JOURNAL_POOL_TAG 'JAGU' /* "UGAJ": VM_BIND PTE journal */
#define AGXKMD_UAT_KERNEL_JOURNAL_POOL_TAG 'KAGU' /* kernel-UAT transaction */
#define AGXKMD_UAT_VM_HEAP_JOURNAL_POOL_TAG 'VAGU' /* selected-VM heap map */
#define AGXKMD_ARM64_TLBI_ASIDE1OS ARM64_SYSINSTR(1, 0, 8, 1, 2)

#pragma intrinsic(__sys)

/*
 * Asahi's mmu.rs uses every one of the 65 flush records in the handoff and
 * every one of the 64 {TTBR0,TTBR1} TTBAT slots. The resource mapper checks
 * physical provenance, but a provenance-correct mapping can still be too
 * short for the firmware-shared structs. Validate the extents before the
 * first field access so a malformed _DSD/_CRS cannot turn this protocol into
 * an out-of-bounds DRAM write.
 */
static BOOLEAN
AgxkmdUatSharedExtentsValid(PAGXKMD_DEVICE_CONTEXT Dev)
{
    SIZE_T ttbatLength;

    if (Dev == NULL || Dev->UatHandoff == NULL || Dev->UatTtbat == NULL ||
        Dev->UatHandoffLength < sizeof(struct ntasi_agx_uat_handoff))
        return FALSE;
    ttbatLength = (SIZE_T)NTASI_AGX_UAT_NUM_CONTEXTS *
                  sizeof(struct ntasi_agx_uat_slot_ttbs);
    return Dev->UatTtbatLength >= ttbatLength;
}

VOID
AgxkmdUatTlbiAsid(uint32_t VmId)
{
    /* Linux Asahi mem.rs::tlbi_asid: TLBI ASIDE1OS with ASID in bits
     * 55:48, followed by mem::sync() (`dsb sy`). ARM64_SYSINSTR + __sys is
     * the MSVC/WDK-supported spelling of an op0=1 system instruction, so
     * this works under both MSVC ARM64 and clang-cl without inline asm. */
    (VOID)__sys(AGXKMD_ARM64_TLBI_ASIDE1OS, ((uint64_t)(VmId & 0xffu)) << 48);
    __dsb(_ARM64_BARRIER_SY);
}

static NTSTATUS
AgxkmdUatTableAllocate(PAGXKMD_UAT_CONTEXT Context, uint32_t Level,
                        PAGXKMD_UAT_TABLE *OutTable)
{
    PAGXKMD_UAT_TABLE table;
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    PHYSICAL_ADDRESS pa;

    if (Context == NULL || OutTable == NULL || Level < 1 || Level > 3)
        return STATUS_INVALID_PARAMETER;

    table = (PAGXKMD_UAT_TABLE)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                               sizeof(*table),
                                               AGXKMD_UAT_TABLE_POOL_TAG);
    if (table == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(table, sizeof(*table));

    low.QuadPart = 0;
    high.QuadPart = 0x0000ffffffffffffull; /* PTE OFFSET is bits 47:14. */
    boundary.QuadPart = NTASI_AGX_UAT_PAGE_SIZE;
    table->Va = MmAllocateContiguousMemorySpecifyCache(NTASI_AGX_UAT_PAGE_SIZE,
                                                        low, high, boundary, MmCached);
    if (table->Va == NULL) {
        ExFreePoolWithTag(table, AGXKMD_UAT_TABLE_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    pa = MmGetPhysicalAddress(table->Va);
    if (pa.QuadPart < 0 ||
        ((uint64_t)pa.QuadPart & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 ||
        ((uint64_t)pa.QuadPart >> 48) != 0) {
        MmFreeContiguousMemorySpecifyCache(table->Va, NTASI_AGX_UAT_PAGE_SIZE, MmCached);
        ExFreePoolWithTag(table, AGXKMD_UAT_TABLE_POOL_TAG);
        return STATUS_DATATYPE_MISALIGNMENT;
    }

    RtlZeroMemory(table->Va, NTASI_AGX_UAT_PAGE_SIZE);
    table->Pa = (uint64_t)pa.QuadPart;
    table->Level = Level;
    table->OwnsMemory = TRUE;
    InsertTailList(&Context->Tables, &table->Link);
    *OutTable = table;
    return STATUS_SUCCESS;
}

static VOID
AgxkmdUatTableFree(PAGXKMD_UAT_TABLE Table)
{
    RemoveEntryList(&Table->Link);
    if (Table->OwnsMemory)
        MmFreeContiguousMemorySpecifyCache(Table->Va, NTASI_AGX_UAT_PAGE_SIZE,
                                           MmCached);
    ExFreePoolWithTag(Table, AGXKMD_UAT_TABLE_POOL_TAG);
}

static VOID
AgxkmdUatContextFreeTables(PAGXKMD_UAT_CONTEXT Context)
{
    while (!IsListEmpty(&Context->Tables)) {
        PLIST_ENTRY entry = Context->Tables.Flink;
        PAGXKMD_UAT_TABLE table = CONTAINING_RECORD(entry, AGXKMD_UAT_TABLE, Link);
        AgxkmdUatTableFree(table);
    }
}

static PAGXKMD_UAT_TABLE
AgxkmdUatFindTable(PAGXKMD_UAT_CONTEXT Context, uint64_t Pa)
{
    for (PLIST_ENTRY entry = Context->Tables.Flink;
         entry != &Context->Tables; entry = entry->Flink) {
        PAGXKMD_UAT_TABLE table = CONTAINING_RECORD(entry, AGXKMD_UAT_TABLE, Link);
        if (Pa >= table->Pa && Pa - table->Pa < NTASI_AGX_UAT_PAGE_SIZE)
            return table;
    }
    return NULL;
}

static int
AgxkmdUatRead64(void *ContextPointer, uint64_t Pa, uint64_t *Out)
{
    PAGXKMD_UAT_CONTEXT context = (PAGXKMD_UAT_CONTEXT)ContextPointer;
    PAGXKMD_UAT_TABLE table = AgxkmdUatFindTable(context, Pa);
    uint64_t offset;
    if (table == NULL || Out == NULL || (Pa & 7u) != 0)
        return -1;
    offset = Pa - table->Pa;
    if (offset > NTASI_AGX_UAT_PAGE_SIZE - sizeof(uint64_t))
        return -1;
    *Out = *(volatile uint64_t *)((PUCHAR)table->Va + offset);
    return 0;
}

static int
AgxkmdUatWrite64(void *ContextPointer, uint64_t Pa, uint64_t Value)
{
    PAGXKMD_UAT_CONTEXT context = (PAGXKMD_UAT_CONTEXT)ContextPointer;
    PAGXKMD_UAT_TABLE table = AgxkmdUatFindTable(context, Pa);
    uint64_t offset;
    if (table == NULL || (Pa & 7u) != 0)
        return -1;
    offset = Pa - table->Pa;
    if (offset > NTASI_AGX_UAT_PAGE_SIZE - sizeof(uint64_t))
        return -1;
    *(volatile uint64_t *)((PUCHAR)table->Va + offset) = Value;
    return 0;
}

static int
AgxkmdUatAllocPage(void *ContextPointer, unsigned Level, uint64_t *PaOut)
{
    PAGXKMD_UAT_TABLE table;
    NTSTATUS status = AgxkmdUatTableAllocate((PAGXKMD_UAT_CONTEXT)ContextPointer,
                                              Level, &table);
    if (!NT_SUCCESS(status))
        return -1;
    *PaOut = table->Pa;
    return 0;
}

static void
AgxkmdUatFreePage(void *ContextPointer, uint64_t Pa)
{
    PAGXKMD_UAT_CONTEXT context = (PAGXKMD_UAT_CONTEXT)ContextPointer;
    PAGXKMD_UAT_TABLE table = AgxkmdUatFindTable(context, Pa);
    if (table == NULL || table->Pa != Pa || table->Level == 1)
        return;
    if (context->TransactionActive) {
        /* Keep the physical page reachable by the rollback journal. Its
         * parent descriptor has already been cleared by agx-uat-core. */
        table->TransactionDeferredFree = TRUE;
        return;
    }
    AgxkmdUatTableFree(table);
}

static VOID
AgxkmdUatTransactionBegin(PAGXKMD_UAT_CONTEXT Context)
{
    Context->TransactionActive = TRUE;
    for (PLIST_ENTRY entry = Context->Tables.Flink;
         entry != &Context->Tables; entry = entry->Flink) {
        PAGXKMD_UAT_TABLE table = CONTAINING_RECORD(entry, AGXKMD_UAT_TABLE, Link);
        table->TransactionExisting = TRUE;
        table->TransactionDeferredFree = FALSE;
    }
}

static VOID
AgxkmdUatTransactionCommit(PAGXKMD_UAT_CONTEXT Context)
{
    for (PLIST_ENTRY entry = Context->Tables.Flink;
         entry != &Context->Tables; entry = entry->Flink) {
        PAGXKMD_UAT_TABLE table = CONTAINING_RECORD(entry, AGXKMD_UAT_TABLE, Link);
        if (!table->TransactionDeferredFree)
            table->TransactionExisting = FALSE;
    }
    Context->TransactionActive = FALSE;
}

static VOID
AgxkmdUatTransactionFinalize(PAGXKMD_UAT_CONTEXT Context)
{
    PLIST_ENTRY entry = Context->Tables.Flink;
    while (entry != &Context->Tables) {
        PLIST_ENTRY next = entry->Flink;
        PAGXKMD_UAT_TABLE table = CONTAINING_RECORD(entry, AGXKMD_UAT_TABLE, Link);
        if (table->TransactionDeferredFree)
            AgxkmdUatTableFree(table);
        else {
            table->TransactionExisting = FALSE;
            table->TransactionDeferredFree = FALSE;
        }
        entry = next;
    }
}

static NTSTATUS
AgxkmdUatTransactionRollback(PAGXKMD_UAT_CONTEXT Context,
                              const struct ntasi_agx_uat_pt_ops *Ops,
                              struct ntasi_agx_uat_path_snapshot *Journal,
                              uint64_t JournalCount)
{
    NTSTATUS status = STATUS_SUCCESS;

    /* Reverse page order and root-to-leaf descriptor order. An entry can
     * live in a table allocated by an earlier operation in this transaction;
     * all frees were deferred, so every recorded PA is still writable. */
    while (JournalCount != 0) {
        struct ntasi_agx_uat_path_snapshot *page = &Journal[--JournalCount];
        if (ntasi_agx_uat_restore_path(Ops, Context, page) != NTASI_AGX_UAT_OK)
            status = STATUS_DATA_ERROR;
    }

    /* The restored descriptors reference only tables that predated the
     * transaction. Discard every newly allocated table, reachable or not. */
    {
        PLIST_ENTRY entry = Context->Tables.Flink;
        while (entry != &Context->Tables) {
            PLIST_ENTRY next = entry->Flink;
            PAGXKMD_UAT_TABLE table = CONTAINING_RECORD(entry, AGXKMD_UAT_TABLE, Link);
            if (!table->TransactionExisting)
                AgxkmdUatTableFree(table);
            else {
                table->TransactionExisting = FALSE;
                table->TransactionDeferredFree = FALSE;
            }
            entry = next;
        }
    }
    Context->TransactionActive = FALSE;
    return status;
}

static NTSTATUS
AgxkmdUatStatusFromCore(int Rc)
{
    switch (Rc) {
    case NTASI_AGX_UAT_OK:
        return STATUS_SUCCESS;
    case NTASI_AGX_UAT_ERR_ARGUMENT:
    case NTASI_AGX_UAT_ERR_ALIGN:
    case NTASI_AGX_UAT_ERR_RANGE:
        return STATUS_INVALID_PARAMETER;
    case NTASI_AGX_UAT_ERR_ALLOC:
        return STATUS_INSUFFICIENT_RESOURCES;
    case NTASI_AGX_UAT_ERR_MAPPED:
        return STATUS_CONFLICTING_ADDRESSES;
    case NTASI_AGX_UAT_ERR_UNMAPPED:
        return STATUS_NOT_FOUND;
    default:
        return STATUS_DATA_ERROR;
    }
}

static struct ntasi_agx_uat_prot
AgxkmdUatProtFromBindFlags(uint32_t Flags)
{
    struct ntasi_agx_uat_prot prot = {
        .os = 1,
        .ap = 2,       /* Asahi pgtable.rs AP_GPU */
        .uxn = 0,
        .pxn = 0,
        .attridx = 2,  /* PROT_GPU_SHARED_* uses MEMATTR_UNCACHED */
        .sh = 0,
        .ng = 1,       /* user page tables are ASID-local */
    };
    BOOLEAN read = (Flags & NTASI_KMD_UAPI_BIND_READ) != 0;
    BOOLEAN write = (Flags & NTASI_KMD_UAPI_BIND_WRITE) != 0;
    if (read && write)
        prot.uxn = 1; /* PROT_GPU_RW = AP_GPU, UXN=1, PXN=0 */
    else if (write)
        prot.pxn = 1; /* PROT_GPU_WO = AP_GPU, UXN=0, PXN=1 */
    return prot;      /* RO = AP_GPU, UXN=0, PXN=0 */
}

static VOID AgxkmdUatHandoffUnlock(PAGXKMD_DEVICE_CONTEXT Dev);

static NTSTATUS
AgxkmdUatHandoffLockRaw(PAGXKMD_DEVICE_CONTEXT Dev)
{
    volatile struct ntasi_agx_uat_handoff *handoff;
    ULONGLONG deadline;

    if (!AgxkmdUatSharedExtentsValid(Dev))
        return STATUS_DEVICE_NOT_READY;
    handoff = Dev->UatHandoff;
    deadline = KeQueryInterruptTime() + 10ull * 1000ull * 1000ull; /* 1 s */
    handoff->lock_ap = 1;
    KeMemoryBarrier();
    while (handoff->lock_fw != 0) {
        if (handoff->turn != 0) {
            handoff->lock_ap = 0;
            KeMemoryBarrier();
            while (handoff->turn != 0) {
                if (KeQueryInterruptTime() >= deadline)
                    return STATUS_IO_TIMEOUT;
                YieldProcessor();
            }
            handoff->lock_ap = 1;
            KeMemoryBarrier();
        }
        if (KeQueryInterruptTime() >= deadline) {
            handoff->lock_ap = 0;
            KeMemoryBarrier();
            return STATUS_IO_TIMEOUT;
        }
        YieldProcessor();
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdUatHandoffInitialize(PAGXKMD_DEVICE_CONTEXT Dev)
{
    volatile struct ntasi_agx_uat_handoff *handoff;
    ULONGLONG deadline;
    LARGE_INTEGER delay;
    NTSTATUS status;

    if (!AgxkmdUatSharedExtentsValid(Dev))
        return STATUS_DEVICE_NOT_READY;
    handoff = Dev->UatHandoff;
    handoff->magic_ap = NTASI_AGX_UAT_PPL_MAGIC;
    handoff->cur_slot = 0;
    handoff->unk3 = 0;
    KeMemoryBarrier();

    deadline = KeQueryInterruptTime() + 10ull * 1000ull * 1000ull; /* 1 s */
    delay.QuadPart = -10ll * 1000ll * 10ll; /* relative 10 ms, 100 ns units */
    for (;;) {
        status = AgxkmdUatHandoffLockRaw(Dev);
        if (!NT_SUCCESS(status))
            return status;
        if (handoff->magic_fw == NTASI_AGX_UAT_PPL_MAGIC) {
            AgxkmdUatHandoffUnlock(Dev);
            break;
        }
        AgxkmdUatHandoffUnlock(Dev);
        if (KeQueryInterruptTime() >= deadline)
            return STATUS_IO_TIMEOUT;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    for (SIZE_T i = 0;
         i < sizeof(handoff->flush) / sizeof(handoff->flush[0]); i++) {
        handoff->flush[i].state = 0;
        handoff->flush[i].addr = 0;
        handoff->flush[i].size = 0;
    }
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdUatHandoffLock(PAGXKMD_DEVICE_CONTEXT Dev)
{
    volatile struct ntasi_agx_uat_handoff *handoff;

    if (!AgxkmdUatSharedExtentsValid(Dev))
        return STATUS_DEVICE_NOT_READY;
    handoff = Dev->UatHandoff;
    if (handoff->magic_ap != NTASI_AGX_UAT_PPL_MAGIC ||
        handoff->magic_fw != NTASI_AGX_UAT_PPL_MAGIC)
        return STATUS_DEVICE_NOT_READY;
    return AgxkmdUatHandoffLockRaw(Dev);
}

static VOID
AgxkmdUatHandoffUnlock(PAGXKMD_DEVICE_CONTEXT Dev)
{
    Dev->UatHandoff->turn = 1;
    KeMemoryBarrier();
    Dev->UatHandoff->lock_ap = 0;
}

static NTSTATUS
AgxkmdUatPublishContextLocked(PAGXKMD_DEVICE_CONTEXT Dev,
                               PAGXKMD_UAT_CONTEXT Context)
{
    volatile struct ntasi_agx_uat_slot_ttbs *slot;
    uint64_t ttb0;
    uint64_t ttb1 = 0;
    NTSTATUS status;

    if (!Dev->FirmwareBooted || Dev->UatTtbat == NULL || Dev->UatHandoff == NULL)
        return STATUS_DEVICE_NOT_READY;
    if (Context->Published)
        return STATUS_SUCCESS;
    if (Context->Root[0] == NULL)
        return STATUS_INTERNAL_ERROR;

    ttb0 = ntasi_agx_uat_ttbr_encode(Context->Root[0]->Pa, (uint16_t)Context->VmId);
    if (Dev->MapKernelTtbr1ToUser) {
        if (Dev->KernelTtbr1Pa == 0)
            return STATUS_DEVICE_NOT_READY;
        ttb1 = ntasi_agx_uat_ttbr_encode(Dev->KernelTtbr1Pa, (uint16_t)Context->VmId);
    }

    status = AgxkmdUatHandoffLock(Dev);
    if (!NT_SUCCESS(status))
        return status;
    if (Dev->UatHandoff->cur_slot == Context->VmId) {
        AgxkmdUatHandoffUnlock(Dev);
        return STATUS_DEVICE_BUSY;
    }
    slot = &Dev->UatTtbat[Context->VmId];
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0, (LONG64)ttb0);
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1, (LONG64)ttb1);
    AgxkmdUatHandoffUnlock(Dev);

    AgxkmdUatTlbiAsid(Context->VmId);
    Context->Published = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdUatUnpublishContextLocked(PAGXKMD_DEVICE_CONTEXT Dev,
                                 PAGXKMD_UAT_CONTEXT Context)
{
    volatile struct ntasi_agx_uat_slot_ttbs *slot;
    NTSTATUS status;

    if (!Context->Published)
        return STATUS_SUCCESS;
    if (!Dev->FirmwareBooted || Dev->UatTtbat == NULL || Dev->UatHandoff == NULL)
        return STATUS_DEVICE_NOT_READY;
    status = AgxkmdUatHandoffLock(Dev);
    if (!NT_SUCCESS(status))
        return status;
    if (Dev->UatHandoff->cur_slot == Context->VmId) {
        AgxkmdUatHandoffUnlock(Dev);
        return STATUS_DEVICE_BUSY;
    }
    slot = &Dev->UatTtbat[Context->VmId];
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0, 0);
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1, 0);
    AgxkmdUatHandoffUnlock(Dev);
    AgxkmdUatTlbiAsid(Context->VmId);
    Context->Published = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdUatPublishAll(PAGXKMD_DEVICE_CONTEXT Dev)
{
    NTSTATUS status;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    for (uint32_t i = 0; i < AGXKMD_MAX_VMS; i++) {
        PAGXKMD_UAT_CONTEXT context = &Dev->UatContexts[i];
        if (!context->InUse || context->Published)
            continue;
        status = AgxkmdUatPublishContextLocked(Dev, context);
        if (!NT_SUCCESS(status)) {
            WdfWaitLockRelease(Dev->UatLock);
            return status;
        }
    }
    WdfWaitLockRelease(Dev->UatLock);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdUatKernelInitialize(PAGXKMD_DEVICE_CONTEXT Dev, PVOID Ttbr1Va,
                           uint64_t Ttbr1Pa, SIZE_T Ttbr1Size)
{
    PAGXKMD_UAT_CONTEXT context;
    PAGXKMD_UAT_TABLE upperRoot;
    volatile struct ntasi_agx_uat_slot_ttbs *slot;
    NTSTATUS status;
    uint64_t ttb0;
    uint64_t ttb1;

    if (Dev == NULL || Ttbr1Va == NULL ||
        Ttbr1Size < NTASI_AGX_UAT_PAGE_SIZE ||
        (Ttbr1Pa & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 ||
        (Ttbr1Pa >> 48) != 0)
        return STATUS_INVALID_PARAMETER;
    if (!AgxkmdUatSharedExtentsValid(Dev))
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    if (Dev->KernelUatReady || Dev->KernelUatContext.InUse ||
        Dev->KernelMappingCount != 0) {
        WdfWaitLockRelease(Dev->UatLock);
        return STATUS_OBJECT_NAME_COLLISION;
    }
    if (Dev->UatTtbat == NULL || Dev->UatHandoff == NULL) {
        WdfWaitLockRelease(Dev->UatLock);
        return STATUS_DEVICE_NOT_READY;
    }

    status = AgxkmdUatHandoffInitialize(Dev);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Dev->UatLock);
        return status;
    }

    context = &Dev->KernelUatContext;
    RtlZeroMemory(context, sizeof(*context));
    RtlZeroMemory(Dev->KernelMappings, sizeof(Dev->KernelMappings));
    InitializeListHead(&context->Tables);
    context->VmId = 0;

    /* Linux Asahi creates a fresh context-0 lower root but adopts the one
     * bootloader-reserved 16-KiB pagetables region as context-0 TTBR1. */
    status = AgxkmdUatTableAllocate(context, 1,
                                     &context->Root[NTASI_AGX_UAT_TTBR0]);
    if (!NT_SUCCESS(status))
        goto fail;
    upperRoot = (PAGXKMD_UAT_TABLE)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*upperRoot), AGXKMD_UAT_TABLE_POOL_TAG);
    if (upperRoot == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    RtlZeroMemory(upperRoot, sizeof(*upperRoot));
    upperRoot->Va = Ttbr1Va;
    upperRoot->Pa = Ttbr1Pa;
    upperRoot->Level = 1;
    upperRoot->OwnsMemory = FALSE;
    InsertTailList(&context->Tables, &upperRoot->Link);
    context->Root[NTASI_AGX_UAT_TTBR1] = upperRoot;
    context->InUse = TRUE;

    status = AgxkmdUatHandoffLock(Dev);
    if (!NT_SUCCESS(status))
        goto fail;
    ttb0 = ntasi_agx_uat_ttbr_encode(
        context->Root[NTASI_AGX_UAT_TTBR0]->Pa, 0);
    ttb1 = ntasi_agx_uat_ttbr_encode(Ttbr1Pa, 0);
    slot = &Dev->UatTtbat[0];
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0,
                                (LONG64)ttb0);
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1,
                                (LONG64)ttb1);
    AgxkmdUatHandoffUnlock(Dev);
    AgxkmdUatTlbiAsid(0);

    context->Published = TRUE;
    Dev->KernelTtbr1Pa = Ttbr1Pa;
    Dev->KernelUatReady = TRUE;
    WdfWaitLockRelease(Dev->UatLock);
    return STATUS_SUCCESS;

fail:
    AgxkmdUatContextFreeTables(context);
    RtlZeroMemory(context, sizeof(*context));
    WdfWaitLockRelease(Dev->UatLock);
    return status;
}

NTSTATUS
AgxkmdUatKernelShutdown(PAGXKMD_DEVICE_CONTEXT Dev)
{
    PAGXKMD_UAT_CONTEXT context;
    volatile struct ntasi_agx_uat_slot_ttbs *slot;
    NTSTATUS status;

    if (Dev == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    context = &Dev->KernelUatContext;
    if (!Dev->KernelUatReady && !context->InUse) {
        WdfWaitLockRelease(Dev->UatLock);
        return STATUS_SUCCESS;
    }
    if (Dev->RtkitInitialized || context->TransactionActive ||
        Dev->KernelMappingCount != 0) {
        WdfWaitLockRelease(Dev->UatLock);
        return STATUS_DEVICE_BUSY;
    }
    for (uint32_t i = 0; i < AGXKMD_MAX_VMS; i++) {
        if (Dev->UatContexts[i].Published) {
            WdfWaitLockRelease(Dev->UatLock);
            return STATUS_DEVICE_BUSY;
        }
    }
    if (!Dev->KernelUatReady || !context->InUse || !context->Published ||
        Dev->UatTtbat == NULL || Dev->UatHandoff == NULL) {
        WdfWaitLockRelease(Dev->UatLock);
        return STATUS_INVALID_DEVICE_STATE;
    }

    status = AgxkmdUatHandoffLock(Dev);
    if (!NT_SUCCESS(status)) {
        WdfWaitLockRelease(Dev->UatLock);
        return status;
    }
    slot = &Dev->UatTtbat[0];
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb0, 0);
    (VOID)InterlockedExchange64((volatile LONG64 *)&slot->ttb1, 0);
    AgxkmdUatHandoffUnlock(Dev);
    AgxkmdUatTlbiAsid(0);

    context->Published = FALSE;
    context->InUse = FALSE;
    AgxkmdUatContextFreeTables(context);
    RtlZeroMemory(context, sizeof(*context));
    Dev->KernelUatReady = FALSE;
    RtlZeroMemory(Dev->KernelMappings, sizeof(Dev->KernelMappings));
    WdfWaitLockRelease(Dev->UatLock);
    return STATUS_SUCCESS;
}

static BOOLEAN
AgxkmdUatRangeContains(uint64_t Start, uint64_t Limit, uint64_t Address,
                        uint64_t Length)
{
    return Address >= Start && Address < Limit &&
           Length != 0 && Length <= Limit - Address;
}

static BOOLEAN
AgxkmdUatKernelRangeValid(uint64_t DeviceAddress, uint64_t Length,
                          AGXKMD_UAT_KERNEL_PROTECTION Protection)
{
    switch (Protection) {
    case AgxkmdUatKernelFwPrivateRw:
        return AgxkmdUatRangeContains(
            NTASI_AGX_INITDATA_IOVA_PRIVATE_START,
            NTASI_AGX_INITDATA_IOVA_PRIVATE_END, DeviceAddress, Length);
    case AgxkmdUatKernelGpuRoFwPrivateRw:
        return AgxkmdUatRangeContains(
            NTASI_AGX_HEAP_GPU_RO_BASE, NTASI_AGX_HEAP_GPU_RO_END,
            DeviceAddress, Length);
    case AgxkmdUatKernelFwSharedRw:
        return AgxkmdUatRangeContains(
                   NTASI_AGX_INITDATA_IOVA_SHARED_START,
                   NTASI_AGX_INITDATA_IOVA_SHARED_END,
                   DeviceAddress, Length) ||
               AgxkmdUatRangeContains(
                   NTASI_AGX_RTKIT_DVA_BASE, NTASI_AGX_RTKIT_DVA_LIMIT,
                   DeviceAddress, Length) ||
               (DeviceAddress == NTASI_AGX_INITDATA_BUFFER_MGR_HIGH &&
                Length == NTASI_AGX_UAT_PAGE_SIZE);
    case AgxkmdUatKernelFwSharedRo:
        return AgxkmdUatRangeContains(
            NTASI_AGX_INITDATA_IOVA_SHARED_RO_START,
            NTASI_AGX_INITDATA_IOVA_SHARED_RO_END, DeviceAddress, Length);
    case AgxkmdUatKernelGpuSharedRw:
        return (DeviceAddress == NTASI_AGX_INITDATA_BUFFER_MGR_LOW &&
                Length == NTASI_AGX_UAT_PAGE_SIZE) ||
               AgxkmdUatRangeContains(
                   NTASI_AGX_HEAP_GPU_SHARED_BASE,
                   NTASI_AGX_HEAP_GPU_SHARED_END,
                   DeviceAddress, Length);
    default:
        return FALSE;
    }
}

static const struct ntasi_agx_uat_prot *
AgxkmdUatKernelProtection(
    AGXKMD_UAT_KERNEL_PROTECTION Protection)
{
    static const struct ntasi_agx_uat_prot fwPrivateRw = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 0,
        .attridx = 0, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot gpuRoFwPrivateRw = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 1,
        .attridx = 0, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot fwSharedRw = {
        .os = 1,       /* host-owned, matching Asahi PROT_FW_SHARED_RW */
        .ap = 1, .uxn = 1, .pxn = 0,
        .attridx = 2, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot fwSharedRo = {
        .os = 1, .ap = 1, .uxn = 0, .pxn = 0,
        .attridx = 2, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot gpuSharedRw = {
        .os = 1, .ap = 2, .uxn = 1, .pxn = 0,
        .attridx = 2, .sh = 0, .ng = 0,
    };

    switch (Protection) {
    case AgxkmdUatKernelFwPrivateRw:
        return &fwPrivateRw;
    case AgxkmdUatKernelGpuRoFwPrivateRw:
        return &gpuRoFwPrivateRw;
    case AgxkmdUatKernelFwSharedRw:
        return &fwSharedRw;
    case AgxkmdUatKernelFwSharedRo:
        return &fwSharedRo;
    case AgxkmdUatKernelGpuSharedRw:
        return &gpuSharedRw;
    default:
        return NULL;
    }
}

static NTSTATUS
AgxkmdUatKernelMutatePages(PAGXKMD_DEVICE_CONTEXT Dev,
                            uint64_t DeviceAddress,
                            const uint64_t *PhysicalPages,
                            SIZE_T PageCount, BOOLEAN Map,
                            AGXKMD_UAT_KERNEL_PROTECTION Protection)
{
    const struct ntasi_agx_uat_pt_ops ptOps = {
        .read64 = AgxkmdUatRead64,
        .write64 = AgxkmdUatWrite64,
        .alloc_page = AgxkmdUatAllocPage,
        .free_page = AgxkmdUatFreePage,
    };
    const struct ntasi_agx_uat_prot *mapProt = NULL;
    PAGXKMD_UAT_CONTEXT context;
    PAGXKMD_KERNEL_MAPPING mappingRecord = NULL;
    struct ntasi_agx_uat_path_snapshot *journal;
    uint64_t ttbr[2] = {0, 0};
    uint64_t length;
    uint64_t end;
    unsigned ttbrSelect;
    SIZE_T journalUsed = 0;
    NTSTATUS status;

    if (Dev == NULL || PageCount == 0 ||
        (Map && PhysicalPages == NULL) ||
        PageCount > (SIZE_T)AGXKMD_UAT_MAX_BATCH_PAGES ||
        PageCount > MAXSIZE_T / sizeof(*journal))
        return STATUS_INVALID_PARAMETER;
    length = (uint64_t)PageCount * NTASI_AGX_UAT_PAGE_SIZE;
    if ((DeviceAddress & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0)
        return STATUS_INVALID_PARAMETER;
    end = DeviceAddress + length;
    if (end <= DeviceAddress)
        return STATUS_INTEGER_OVERFLOW;
    if (Map) {
        mapProt = AgxkmdUatKernelProtection(Protection);
        if (mapProt == NULL ||
            !AgxkmdUatKernelRangeValid(DeviceAddress, length, Protection))
            return STATUS_INVALID_PARAMETER;
        for (SIZE_T i = 0; i < PageCount; i++) {
            if ((PhysicalPages[i] & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 ||
                (PhysicalPages[i] >> 48) != 0)
                return STATUS_INVALID_PARAMETER;
        }
    }

    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXKMD_UAT_KERNEL_JOURNAL_POOL_TAG);
    if (journal == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        goto done;
    context = &Dev->KernelUatContext;
    if (!Dev->KernelUatReady || !context->InUse || !context->Published ||
        context->Root[NTASI_AGX_UAT_TTBR0] == NULL ||
        context->Root[NTASI_AGX_UAT_TTBR1] == NULL) {
        status = STATUS_DEVICE_NOT_READY;
        goto unlock;
    }
    if (Map) {
        if (Dev->KernelMappingCount >= AGXKMD_MAX_KERNEL_MAPPINGS) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto unlock;
        }
        for (uint32_t i = 0; i < AGXKMD_MAX_KERNEL_MAPPINGS; i++) {
            if (!Dev->KernelMappings[i].InUse && mappingRecord == NULL)
                mappingRecord = &Dev->KernelMappings[i];
        }
        if (mappingRecord == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto unlock;
        }
    } else {
        for (uint32_t i = 0; i < AGXKMD_MAX_KERNEL_MAPPINGS; i++) {
            PAGXKMD_KERNEL_MAPPING candidate = &Dev->KernelMappings[i];
            if (candidate->InUse &&
                candidate->DeviceAddress == DeviceAddress &&
                candidate->PageCount == PageCount) {
                mappingRecord = candidate;
                break;
            }
        }
        if (mappingRecord == NULL) {
            status = STATUS_NOT_FOUND;
            goto unlock;
        }
    }
    ttbr[NTASI_AGX_UAT_TTBR0] = ntasi_agx_uat_ttbr_encode(
        context->Root[NTASI_AGX_UAT_TTBR0]->Pa, 0);
    ttbr[NTASI_AGX_UAT_TTBR1] = ntasi_agx_uat_ttbr_encode(
        context->Root[NTASI_AGX_UAT_TTBR1]->Pa, 0);
    ttbrSelect = ntasi_agx_uat_ttbr_sel(
        &ntasi_agx_uat_params_g13g14, DeviceAddress);
    if (ttbrSelect > NTASI_AGX_UAT_TTBR1 || ttbr[ttbrSelect] == 0) {
        status = STATUS_INVALID_ADDRESS;
        goto unlock;
    }

    AgxkmdUatTransactionBegin(context);
    for (SIZE_T i = 0; i < PageCount; i++) {
        uint64_t va = DeviceAddress +
                      (uint64_t)i * NTASI_AGX_UAT_PAGE_SIZE;
        int rc = ntasi_agx_uat_snapshot_path(
            &ntasi_agx_uat_params_g13g14, &ptOps, context, ttbr, va,
            &journal[journalUsed]);
        journalUsed++;
        if (rc != NTASI_AGX_UAT_OK) {
            status = AgxkmdUatStatusFromCore(rc);
            goto rollback;
        }
        if (Map) {
            rc = ntasi_agx_uat_map_page(
                &ntasi_agx_uat_params_g13g14, &ptOps, context, ttbr, va,
                PhysicalPages[i], mapProt);
        } else {
            rc = ntasi_agx_uat_unmap_page(
                &ntasi_agx_uat_params_g13g14, &ptOps, context, ttbr, va);
        }
        if (rc != NTASI_AGX_UAT_OK) {
            status = AgxkmdUatStatusFromCore(rc);
            goto rollback;
        }
    }

    AgxkmdUatTransactionCommit(context);
    KeMemoryBarrier();
    AgxkmdUatTlbiAsid(0);
    AgxkmdUatTransactionFinalize(context);
    if (Map) {
        mappingRecord->InUse = TRUE;
        mappingRecord->DeviceAddress = DeviceAddress;
        mappingRecord->PageCount = PageCount;
        mappingRecord->Protection = Protection;
        Dev->KernelMappingCount++;
    } else {
        RtlZeroMemory(mappingRecord, sizeof(*mappingRecord));
        NT_ASSERT(Dev->KernelMappingCount != 0);
        Dev->KernelMappingCount--;
    }
    status = STATUS_SUCCESS;
    goto unlock;

rollback:
    {
        NTSTATUS rollbackStatus = AgxkmdUatTransactionRollback(
            context, &ptOps, journal, journalUsed);
        if (!NT_SUCCESS(rollbackStatus))
            status = rollbackStatus;
    }
unlock:
    WdfWaitLockRelease(Dev->UatLock);
done:
    ExFreePoolWithTag(journal, AGXKMD_UAT_KERNEL_JOURNAL_POOL_TAG);
    return status;
}

NTSTATUS
AgxkmdUatKernelMapPages(PAGXKMD_DEVICE_CONTEXT Dev, uint64_t DeviceAddress,
                         const uint64_t *PhysicalPages, SIZE_T PageCount,
                         AGXKMD_UAT_KERNEL_PROTECTION Protection)
{
    return AgxkmdUatKernelMutatePages(Dev, DeviceAddress, PhysicalPages,
                                      PageCount, TRUE, Protection);
}

NTSTATUS
AgxkmdUatKernelUnmapPages(PAGXKMD_DEVICE_CONTEXT Dev,
                           uint64_t DeviceAddress, SIZE_T PageCount)
{
    return AgxkmdUatKernelMutatePages(Dev, DeviceAddress, NULL, PageCount,
                                      FALSE,
                                      AgxkmdUatKernelProtectionCount);
}

static const struct ntasi_agx_uat_prot *
AgxkmdUatVmHeapProtection(enum ntasi_agx_vm_heap_access Access)
{
    static const struct ntasi_agx_uat_prot gpuSharedRw = {
        .os = 1, .ap = 2, .uxn = 1, .pxn = 0,
        .attridx = 2, .sh = 0, .ng = 1,
    };
    static const struct ntasi_agx_uat_prot gpuFwPrivateRw = {
        .os = 1, .ap = 0, .uxn = 1, .pxn = 1,
        .attridx = 0, .sh = 0, .ng = 1,
    };

    switch (Access) {
    case NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW:
        return &gpuSharedRw;
    case NTASI_AGX_VM_HEAP_ACCESS_GPU_FW_PRIVATE_RW:
        return &gpuFwPrivateRw;
    default:
        return NULL;
    }
}

static BOOLEAN
AgxkmdUatVmHeapRangeValid(
    PAGXKMD_UAT_CONTEXT Context,
    uint64_t DeviceAddress,
    uint64_t Length,
    BOOLEAN Map,
    enum ntasi_agx_vm_heap_access Access)
{
    if (!Map)
        return AgxkmdUatRangeContains(
                   Context->KernelGpuStart, Context->KernelGpuEnd,
                   DeviceAddress, Length) ||
               AgxkmdUatRangeContains(
                   Context->KernelGpuEnd, Context->KernelGpuFwEnd,
                   DeviceAddress, Length);
    if (Access == NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW)
        return AgxkmdUatRangeContains(
            Context->KernelGpuStart, Context->KernelGpuEnd,
            DeviceAddress, Length);
    if (Access == NTASI_AGX_VM_HEAP_ACCESS_GPU_FW_PRIVATE_RW)
        return AgxkmdUatRangeContains(
            Context->KernelGpuEnd, Context->KernelGpuFwEnd,
            DeviceAddress, Length);
    return FALSE;
}

static NTSTATUS
AgxkmdUatVmHeapMutatePages(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    uint64_t DeviceAddress,
    const uint64_t *PhysicalPages,
    SIZE_T PageCount,
    BOOLEAN Map,
    enum ntasi_agx_vm_heap_access Access)
{
    const struct ntasi_agx_uat_pt_ops ptOps = {
        .read64 = AgxkmdUatRead64,
        .write64 = AgxkmdUatWrite64,
        .alloc_page = AgxkmdUatAllocPage,
        .free_page = AgxkmdUatFreePage,
    };
    const struct ntasi_agx_uat_prot *mapProt = NULL;
    struct ntasi_agx_uat_path_snapshot *journal;
    PAGXKMD_UAT_CONTEXT context;
    uint64_t ttbr[2] = {0, 0};
    uint64_t length;
    uint64_t end;
    SIZE_T journalUsed = 0;
    NTSTATUS status;

    if (Dev == NULL || VmId == 0 || VmId > AGXKMD_MAX_VMS ||
        PageCount == 0 || (Map && PhysicalPages == NULL) ||
        PageCount > (SIZE_T)AGXKMD_UAT_MAX_BATCH_PAGES ||
        PageCount > MAXSIZE_T / sizeof(*journal) ||
        (DeviceAddress & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0)
        return STATUS_INVALID_PARAMETER;
    length = (uint64_t)PageCount * NTASI_AGX_UAT_PAGE_SIZE;
    end = DeviceAddress + length;
    if (end <= DeviceAddress)
        return STATUS_INTEGER_OVERFLOW;
    if (Map) {
        mapProt = AgxkmdUatVmHeapProtection(Access);
        if (mapProt == NULL)
            return STATUS_INVALID_PARAMETER;
        for (SIZE_T i = 0; i < PageCount; i++) {
            if ((PhysicalPages[i] & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 ||
                (PhysicalPages[i] >> 48) != 0)
                return STATUS_INVALID_PARAMETER;
        }
    }

    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, PageCount * sizeof(*journal),
        AGXKMD_UAT_VM_HEAP_JOURNAL_POOL_TAG);
    if (journal == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        goto done;
    context = &Dev->UatContexts[VmId - 1u];
    if (!context->InUse || !context->Published || !Dev->FirmwareBooted ||
        context->Root[NTASI_AGX_UAT_TTBR0] == NULL ||
        context->VmHeapRuntime == NULL) {
        status = STATUS_DEVICE_NOT_READY;
        goto unlock;
    }
    if (!AgxkmdUatVmHeapRangeValid(
            context, DeviceAddress, length, Map, Access)) {
        status = STATUS_INVALID_PARAMETER;
        goto unlock;
    }
    ttbr[NTASI_AGX_UAT_TTBR0] = ntasi_agx_uat_ttbr_encode(
        context->Root[NTASI_AGX_UAT_TTBR0]->Pa, (uint16_t)VmId);
    if (ntasi_agx_uat_ttbr_sel(
            &ntasi_agx_uat_params_g13g14, DeviceAddress) !=
        NTASI_AGX_UAT_TTBR0) {
        status = STATUS_INVALID_ADDRESS;
        goto unlock;
    }

    AgxkmdUatTransactionBegin(context);
    for (SIZE_T i = 0; i < PageCount; i++) {
        uint64_t va = DeviceAddress +
                      (uint64_t)i * NTASI_AGX_UAT_PAGE_SIZE;
        int rc = ntasi_agx_uat_snapshot_path(
            &ntasi_agx_uat_params_g13g14, &ptOps, context, ttbr, va,
            &journal[journalUsed]);

        journalUsed++;
        if (rc != NTASI_AGX_UAT_OK) {
            status = AgxkmdUatStatusFromCore(rc);
            goto rollback;
        }
        if (Map)
            rc = ntasi_agx_uat_map_page(
                &ntasi_agx_uat_params_g13g14, &ptOps, context, ttbr, va,
                PhysicalPages[i], mapProt);
        else
            rc = ntasi_agx_uat_unmap_page(
                &ntasi_agx_uat_params_g13g14, &ptOps, context, ttbr, va);
        if (rc != NTASI_AGX_UAT_OK) {
            status = AgxkmdUatStatusFromCore(rc);
            goto rollback;
        }
    }

    AgxkmdUatTransactionCommit(context);
    KeMemoryBarrier();
    AgxkmdUatTlbiAsid(VmId);
    AgxkmdUatTransactionFinalize(context);
    status = STATUS_SUCCESS;
    goto unlock;

rollback:
    {
        NTSTATUS rollbackStatus = AgxkmdUatTransactionRollback(
            context, &ptOps, journal, journalUsed);
        if (!NT_SUCCESS(rollbackStatus))
            status = rollbackStatus;
    }
unlock:
    WdfWaitLockRelease(Dev->UatLock);
done:
    ExFreePoolWithTag(journal, AGXKMD_UAT_VM_HEAP_JOURNAL_POOL_TAG);
    return status;
}

NTSTATUS
AgxkmdUatVmMapPages(
    PAGXKMD_DEVICE_CONTEXT Dev,
    uint32_t VmId,
    uint64_t DeviceAddress,
    const uint64_t *PhysicalPages,
    SIZE_T PageCount,
    enum ntasi_agx_vm_heap_access Access)
{
    return AgxkmdUatVmHeapMutatePages(
        Dev, VmId, DeviceAddress, PhysicalPages, PageCount, TRUE, Access);
}

NTSTATUS
AgxkmdUatVmUnmapPages(PAGXKMD_DEVICE_CONTEXT Dev,
                       uint32_t VmId,
                       uint64_t DeviceAddress,
                       SIZE_T PageCount)
{
    return AgxkmdUatVmHeapMutatePages(
        Dev, VmId, DeviceAddress, NULL, PageCount, FALSE,
        NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW);
}

NTSTATUS
AgxkmdUatContextCreate(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, uint64_t KernelStart,
                        uint64_t KernelEnd)
{
    struct ntasi_agx_vm_heap_class_info
        heapInfo[NTASI_AGX_VM_HEAP_CLASS_COUNT];
    PAGXKMD_UAT_CONTEXT context;
    NTSTATUS status;

    if (Dev == NULL || VmId == 0 || VmId > AGXKMD_MAX_VMS ||
        KernelStart >= KernelEnd ||
        ntasi_agx_vm_heap_split(KernelStart, KernelEnd, heapInfo) !=
            NTASI_AGX_VM_HEAP_OK)
        return STATUS_INVALID_PARAMETER;

    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    context = &Dev->UatContexts[VmId - 1u];
    if (context->InUse) {
        WdfWaitLockRelease(Dev->UatLock);
        return STATUS_OBJECT_NAME_COLLISION;
    }

    RtlZeroMemory(context, sizeof(*context));
    InitializeListHead(&context->Tables);
    context->VmId = VmId;
    context->KernelStart = KernelStart;
    context->KernelEnd = KernelEnd;
    context->KernelGpuStart =
        heapInfo[NTASI_AGX_VM_HEAP_GPU_SHARED].range_base;
    context->KernelGpuEnd =
        heapInfo[NTASI_AGX_VM_HEAP_GPU_SHARED].range_end;
    context->KernelGpuFwEnd =
        heapInfo[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE].range_end;

    /* T6020/G14X has a 39-bit user VA space. Every accepted user and kernel
     * carve-out VA is below 2^39, so the per-VM root is TTBR0. TTBR1 is not a
     * second user page table: Asahi maps context-0's kernel TTBR1 into each
     * G14X user slot because Scene/control words still need the inherited
     * firmware/kernel mappings. AgxkmdUatPublishContextLocked publishes that
     * inherited pointer; leaving this Root[1] NULL is intentional. */
    status = AgxkmdUatTableAllocate(context, 1, &context->Root[NTASI_AGX_UAT_TTBR0]);
    if (!NT_SUCCESS(status)) {
        RtlZeroMemory(context, sizeof(*context));
        WdfWaitLockRelease(Dev->UatLock);
        return status;
    }
    context->Root[NTASI_AGX_UAT_TTBR1] = NULL;
    context->InUse = TRUE;
    context->Published = FALSE;
    if (Dev->FirmwareBooted && Dev->UatTtbat != NULL && Dev->UatHandoff != NULL) {
        status = AgxkmdUatPublishContextLocked(Dev, context);
        if (!NT_SUCCESS(status)) {
            AgxkmdUatContextFreeTables(context);
            RtlZeroMemory(context, sizeof(*context));
            WdfWaitLockRelease(Dev->UatLock);
            return status;
        }
    }
    WdfWaitLockRelease(Dev->UatLock);
    status = AgxkmdVmHeapRuntimeInitialize(
        Dev, VmId, KernelStart, KernelEnd);
    if (!NT_SUCCESS(status)) {
        (void)AgxkmdUatContextDestroy(Dev, VmId);
        return status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdUatContextDestroy(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId)
{
    PAGXKMD_UAT_CONTEXT context;
    NTSTATUS status;

    if (Dev == NULL || VmId == 0 || VmId > AGXKMD_MAX_VMS)
        return STATUS_INVALID_PARAMETER;
    status = AgxkmdVmHeapRuntimeShutdown(Dev, VmId);
    if (!NT_SUCCESS(status))
        return status;
    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    context = &Dev->UatContexts[VmId - 1u];
    if (!context->InUse) {
        WdfWaitLockRelease(Dev->UatLock);
        return STATUS_NOT_FOUND;
    }

    if (context->Published) {
        status = AgxkmdUatUnpublishContextLocked(Dev, context);
        if (!NT_SUCCESS(status)) {
            WdfWaitLockRelease(Dev->UatLock);
            return status;
        }
    }

    AgxkmdUatContextFreeTables(context);
    RtlZeroMemory(context, sizeof(*context));
    WdfWaitLockRelease(Dev->UatLock);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdUatBind(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId, const struct ntasi_kmd_uapi_gem_bind_op *Op)
{
    return AgxkmdUatBindBatch(Dev, VmId, Op, 1);
}

NTSTATUS
AgxkmdUatBindBatch(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t VmId,
                    const struct ntasi_kmd_uapi_gem_bind_op *Ops, uint32_t Count)
{
    PAGXKMD_UAT_CONTEXT context;
    NTSTATUS status = STATUS_SUCCESS;
    const struct ntasi_agx_uat_pt_ops ptOps = {
        .read64 = AgxkmdUatRead64,
        .write64 = AgxkmdUatWrite64,
        .alloc_page = AgxkmdUatAllocPage,
        .free_page = AgxkmdUatFreePage,
    };
    uint64_t ttbr[2] = {0, 0};
    uint64_t totalPages = 0;
    uint64_t journalUsed = 0;
    struct ntasi_agx_uat_path_snapshot *journal = NULL;
    BOOLEAN boLockHeld = FALSE;
    BOOLEAN transactionActive = FALSE;

    if (Dev == NULL || (Ops == NULL && Count != 0) || VmId == 0 ||
        VmId > AGXKMD_MAX_VMS)
        return STATUS_INVALID_PARAMETER;
    if (Count == 0)
        return STATUS_SUCCESS;

    for (uint32_t i = 0; i < Count; i++) {
        uint64_t end;
        if (Ops[i].range == 0 ||
            ((Ops[i].addr | Ops[i].range | Ops[i].offset) &
             (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 ||
            Ops[i].addr > UINT64_MAX - Ops[i].range)
            return STATUS_INVALID_PARAMETER;
        end = Ops[i].addr + Ops[i].range;
        if (end <= Ops[i].addr)
            return STATUS_INTEGER_OVERFLOW;
        uint64_t pages = Ops[i].range / NTASI_AGX_UAT_PAGE_SIZE;
        if (pages == 0 || totalPages > UINT64_MAX - pages)
            return STATUS_INTEGER_OVERFLOW;
        totalPages += pages;
    }
    if (totalPages > AGXKMD_UAT_MAX_BATCH_PAGES)
        return STATUS_QUOTA_EXCEEDED;
    if (totalPages > (uint64_t)(MAXSIZE_T / sizeof(*journal)))
        return STATUS_INTEGER_OVERFLOW;
    journal = (struct ntasi_agx_uat_path_snapshot *)ExAllocatePool2(
        POOL_FLAG_PAGED, (SIZE_T)totalPages * sizeof(*journal),
        AGXKMD_UAT_JOURNAL_POOL_TAG);
    if (journal == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        goto done;
    context = &Dev->UatContexts[VmId - 1u];
    if (!context->InUse) {
        status = STATUS_NOT_FOUND;
        goto unlock_uat;
    }

    /* Context construction is now real, but it is intentionally not a live
     * GPU address space until firmware boot publishes TTBR0 and the inherited
     * TTBR1 into the TTBAT. Do not stage leaf writes and then report failure:
     * a retry must begin from an unchanged page-table image. */
    if (!context->Published || !Dev->FirmwareBooted) {
        status = STATUS_DEVICE_NOT_READY;
        goto unlock_uat;
    }

    ttbr[0] = ntasi_agx_uat_ttbr_encode(context->Root[0]->Pa, (uint16_t)VmId);
    ttbr[1] = 0; /* all accepted client VAs are below the G14 bit-39 split */

    for (uint32_t i = 0; i < Count; i++) {
        if ((Ops[i].flags & NTASI_KMD_UAPI_BIND_UNBIND) == 0) {
            status = WdfWaitLockAcquire(Dev->BoLock, NULL);
            if (!NT_SUCCESS(status))
                goto unlock_uat;
            boLockHeld = TRUE;
            break;
        }
    }

    AgxkmdUatTransactionBegin(context);
    transactionActive = TRUE;
    for (uint32_t i = 0; i < Count; i++) {
        const struct ntasi_kmd_uapi_gem_bind_op *op = &Ops[i];
        BOOLEAN unbind = (op->flags & NTASI_KMD_UAPI_BIND_UNBIND) != 0;
        PAGXKMD_BO_BACKING backing = NULL;
        struct ntasi_agx_uat_prot prot = AgxkmdUatProtFromBindFlags(op->flags);
        uint64_t pages = op->range / NTASI_AGX_UAT_PAGE_SIZE;

        if (!unbind) {
            if (op->handle == 0 || op->handle > AGXKMD_MAX_BOS) {
                status = STATUS_INVALID_HANDLE;
                goto rollback;
            }
            backing = &Dev->BoBackings[op->handle - 1u];
            if (!backing->InUse || backing->UatPagePas == NULL) {
                status = STATUS_INVALID_HANDLE;
                goto rollback;
            }
        }

        for (uint64_t page = 0; page < pages; page++) {
            uint64_t va = op->addr + page * NTASI_AGX_UAT_PAGE_SIZE;
            int rc = ntasi_agx_uat_snapshot_path(&ntasi_agx_uat_params_g13g14,
                                                  &ptOps, context, ttbr, va,
                                                  &journal[journalUsed]);
            journalUsed++;
            if (rc != NTASI_AGX_UAT_OK) {
                status = AgxkmdUatStatusFromCore(rc);
                goto rollback;
            }

            if (unbind) {
                rc = ntasi_agx_uat_unmap_page(&ntasi_agx_uat_params_g13g14,
                                               &ptOps, context, ttbr, va);
            } else {
                uint64_t sourceOffset = op->offset;
                uint64_t sourcePage;
                uint64_t pa;
                if ((op->flags & NTASI_KMD_UAPI_BIND_SINGLE_PAGE) == 0)
                    sourceOffset += page * NTASI_AGX_UAT_PAGE_SIZE;
                sourcePage = sourceOffset / NTASI_AGX_UAT_PAGE_SIZE;
                if (sourcePage >= backing->UatPageCount) {
                    status = STATUS_INVALID_PARAMETER;
                    goto rollback;
                }
                pa = backing->UatPagePas[sourcePage];
                rc = ntasi_agx_uat_map_page(&ntasi_agx_uat_params_g13g14,
                                             &ptOps, context, ttbr, va, pa, &prot);
            }
            if (rc != NTASI_AGX_UAT_OK) {
                status = AgxkmdUatStatusFromCore(rc);
                goto rollback;
            }
        }
    }

    AgxkmdUatTransactionCommit(context);
    transactionActive = FALSE;

    /* Commit the complete ioctl with one ordered invalidate. No page-table
     * image observable after this point can contain a prefix of the batch. */
    KeMemoryBarrier();
    AgxkmdUatTlbiAsid(VmId);
    /* A page walk already in flight before the invalidate may still hold a
     * reference to an emptied table. Reclaim it only after TLBI + DSB. */
    AgxkmdUatTransactionFinalize(context);

    if (boLockHeld)
        WdfWaitLockRelease(Dev->BoLock);
    WdfWaitLockRelease(Dev->UatLock);
    ExFreePoolWithTag(journal, AGXKMD_UAT_JOURNAL_POOL_TAG);
    return STATUS_SUCCESS;

rollback:
    if (transactionActive) {
        NTSTATUS rollbackStatus = AgxkmdUatTransactionRollback(context, &ptOps, journal,
                                                                journalUsed);
        transactionActive = FALSE;
        if (!NT_SUCCESS(rollbackStatus))
            status = rollbackStatus;
    }
    if (boLockHeld)
        WdfWaitLockRelease(Dev->BoLock);
unlock_uat:
    WdfWaitLockRelease(Dev->UatLock);
done:
    ExFreePoolWithTag(journal, AGXKMD_UAT_JOURNAL_POOL_TAG);
    return status;
}
