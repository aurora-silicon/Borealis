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
    case AgxkmdUatKernelGpuFwSharedRw:
        return AgxkmdUatRangeContains(
            NTASI_AGX_HEAP_GPU_SHARED_BASE, NTASI_AGX_HEAP_GPU_SHARED_END,
            DeviceAddress, Length);
    case AgxkmdUatKernelGpuSharedRw:
        return (DeviceAddress == NTASI_AGX_INITDATA_BUFFER_MGR_LOW &&
                Length == NTASI_AGX_UAT_PAGE_SIZE) ||
               AgxkmdUatRangeContains(
                   NTASI_AGX_HEAP_GPU_SHARED_BASE,
                   NTASI_AGX_HEAP_GPU_SHARED_END,
                   DeviceAddress, Length);
    case AgxkmdUatKernelFwMmioRw:
    case AgxkmdUatKernelFwMmioRo:
    case AgxkmdUatKernelFwSharedRwMmioVa:
        /* io_mappings apertures and the SGX SRAM: Asahi gpu.rs:131
         * IOVA_KERN_MMIO_RANGE. */
        return AgxkmdUatRangeContains(
            NTASI_AGX_IOMAP_IOVA_MMIO_START, NTASI_AGX_IOMAP_IOVA_MMIO_END,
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
    /* PROT_GPU_FW_SHARED_RW: AP_FW_GPU with both permission bits set
     * (pgtable.rs:107 from_bits(AP_FW_GPU, 1, 1), uncached). */
    static const struct ntasi_agx_uat_prot gpuFwSharedRw = {
        .os = 1, .ap = 0, .uxn = 1, .pxn = 1,
        .attridx = 2, .sh = 0, .ng = 0,
    };
    /* pgtable.rs PROT_FW_MMIO_RW/_RO: identical AP/execute bits to the
     * firmware-shared classes above, with MEMATTR_DEV (attridx 1) instead
     * of MEMATTR_UNCACHED (attridx 2). These are the first and only Device
     * memattr mappings in the kernel half; every register aperture in
     * HwDataB.io_mappings uses one of them. */
    static const struct ntasi_agx_uat_prot fwMmioRw = {
        .os = 1, .ap = 1, .uxn = 1, .pxn = 0,
        .attridx = 1, .sh = 0, .ng = 0,
    };
    static const struct ntasi_agx_uat_prot fwMmioRo = {
        .os = 1, .ap = 1, .uxn = 0, .pxn = 0,
        .attridx = 1, .sh = 0, .ng = 0,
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
    case AgxkmdUatKernelGpuFwSharedRw:
        return &gpuFwSharedRw;
    case AgxkmdUatKernelFwMmioRw:
        return &fwMmioRw;
    case AgxkmdUatKernelFwMmioRo:
        return &fwMmioRo;
    case AgxkmdUatKernelFwSharedRwMmioVa:
        /* SGX SRAM: shared-uncached PTE bits, MMIO-range VA. */
        return &fwSharedRw;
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

/*
 * Diagnostic translation query -- see agxkmd_diag.h for what it answers and
 * why it is not part of the pinned UAPI.
 *
 * This lives in uat.c because the page-table reader (AgxkmdUatRead64) and the
 * context table are file-static here, and a diagnostic that reads the tables
 * through a *different* path than the one VM_BIND writes through would be
 * capable of agreeing with itself while the hardware disagreed with both.
 * It walks with exactly the ops VM_BIND uses.
 *
 * It reports; it never repairs. Nothing here writes page-table memory, takes
 * the bind lock, or touches firmware state, so it is safe to run against a
 * live, mid-workload device.
 */
NTSTATUS
AgxkmdUatDiagQuery(PAGXKMD_DEVICE_CONTEXT Dev, struct agxkmd_diag_uat_query *Query)
{
    PAGXKMD_UAT_CONTEXT context;
    const struct ntasi_agx_uat_pt_ops ptOps = {
        .read64 = AgxkmdUatRead64,
        .write64 = NULL,     /* read-only: a diagnostic must not mutate */
        .alloc_page = NULL,
        .free_page = NULL,
    };
    struct ntasi_agx_uat_path_snapshot path;
    uint64_t ttbr[2] = {0, 0};
    uint32_t vmId;
    NTSTATUS status;
    int rc;

    if (Dev == NULL || Query == NULL)
        return STATUS_INVALID_PARAMETER;

    vmId = Query->vm_id;
    if (vmId == 0 || vmId > AGXKMD_MAX_VMS)
        return STATUS_INVALID_PARAMETER;
    if ((Query->gpu_va & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0 ||
        (Query->bo_offset & (NTASI_AGX_UAT_PAGE_SIZE - 1u)) != 0)
        return STATUS_INVALID_PARAMETER;

    /* Zero every output field before any early return, so a partially
     * answered query can never be read as a fully answered one. */
    Query->flags = 0;
    Query->walk_level_count = 0;
    Query->walk_status = 0;
    Query->gpu_perm = 0;
    Query->context_root_pa = 0;
    Query->ttbat_ttb0 = 0;
    Query->ttbat_ttb1 = 0;
    Query->ttbat_root_pa = 0;
    Query->leaf_pte = 0;
    Query->translated_pa = 0;
    Query->bo_expected_pa = 0;
    Query->ttbat_asid = 0;
    Query->queue_vm_id = 0;
    Query->bo_uat_page_count = 0;
    RtlZeroMemory(Query->path_pa, sizeof(Query->path_pa));
    RtlZeroMemory(Query->path_value, sizeof(Query->path_value));

    if (Dev->MeasuredParamsValid &&
        (Dev->MeasuredParams.features & NTASI_KMD_UAPI_FEATURE_SOFT_FAULTS) != 0)
        Query->flags |= AGXKMD_DIAG_F_SOFT_FAULTS;

    /* Queue lookup first: it takes the object-table spin lock, and doing it
     * outside UatLock keeps this query off the bind path's lock order. */
    if (Query->queue_id != 0) {
        struct agxkmd_queue queue;
        if (AgxkmdObjQueueLookup(Dev, Query->queue_id, &queue) == AGXKMD_OK) {
            Query->flags |= AGXKMD_DIAG_F_QUEUE_KNOWN;
            Query->queue_vm_id = queue.vm_id;
            if (queue.vm_id == vmId)
                Query->flags |= AGXKMD_DIAG_F_QUEUE_VM_MATCH;
        }
    }

    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        return status;

    if (Dev->FirmwareBooted)
        Query->flags |= AGXKMD_DIAG_F_FIRMWARE_BOOTED;

    context = &Dev->UatContexts[vmId - 1u];
    if (!context->InUse) {
        WdfWaitLockRelease(Dev->UatLock);
        return STATUS_NOT_FOUND;
    }
    Query->flags |= AGXKMD_DIAG_F_CONTEXT_INUSE;
    if (context->Published)
        Query->flags |= AGXKMD_DIAG_F_CONTEXT_PUBLISHED;
    if (context->Root[0] != NULL)
        Query->context_root_pa = context->Root[0]->Pa;

    /* The TTBAT slot as the FIRMWARE reads it. Bounds-checked against the
     * mapped extent rather than assumed, for the same reason
     * AgxkmdUatSharedExtentsValid exists. TTBAT is indexed by context number,
     * where context 0 is the kernel and 1..63 are the VMs -- so the index is
     * VmId, not VmId - 1. */
    if (Dev->UatTtbat != NULL &&
        Dev->UatTtbatLength >= ((SIZE_T)vmId + 1u) *
                                   sizeof(struct ntasi_agx_uat_slot_ttbs) &&
        vmId < NTASI_AGX_UAT_NUM_CONTEXTS) {
        uint64_t decodedPa = 0;
        uint16_t decodedAsid = 0;
        unsigned sel;

        Query->flags |= AGXKMD_DIAG_F_TTBAT_READABLE;
        Query->ttbat_ttb0 = Dev->UatTtbat[vmId].ttb0;
        Query->ttbat_ttb1 = Dev->UatTtbat[vmId].ttb1;

        sel = ntasi_agx_uat_ttbr_sel(&ntasi_agx_uat_params_g13g14, Query->gpu_va);
        if (sel <= 1 &&
            ntasi_agx_uat_ttbr_decode(sel == 0 ? Query->ttbat_ttb0
                                               : Query->ttbat_ttb1,
                                      &decodedPa, &decodedAsid) ==
                NTASI_AGX_UAT_OK) {
            Query->flags |= AGXKMD_DIAG_F_TTBAT_VALID;
            Query->ttbat_root_pa = decodedPa;
            Query->ttbat_asid = decodedAsid;
            /* Only meaningful for the TTBR0 half; TTBR1 is the inherited
             * firmware root and is not this context's table. */
            if (sel == 0 && Query->context_root_pa != 0 &&
                decodedPa == Query->context_root_pa)
                Query->flags |= AGXKMD_DIAG_F_TTBAT_ROOT_MATCH;
        }
    }

    /* Walk the driver's own tables for this VA. */
    if (context->Root[0] != NULL) {
        ttbr[0] = ntasi_agx_uat_ttbr_encode(context->Root[0]->Pa, (uint16_t)vmId);
        ttbr[1] = 0;
        rc = ntasi_agx_uat_snapshot_path(&ntasi_agx_uat_params_g13g14, &ptOps,
                                         context, ttbr, Query->gpu_va, &path);
        Query->walk_status = (int32_t)rc;
        if (rc == NTASI_AGX_UAT_OK) {
            uint32_t i;
            Query->walk_level_count = path.entry_count;
            for (i = 0; i < path.entry_count && i < 3u; i++) {
                Query->path_pa[i] = path.entries[i].pa;
                Query->path_value[i] = path.entries[i].value;
            }
            if (path.entry_count == 3u) {
                uint64_t leaf = path.entries[2].value;
                Query->leaf_pte = leaf;
                if (ntasi_agx_uat_pte_valid_page(leaf)) {
                    uint64_t pagePa = 0;
                    struct ntasi_agx_uat_prot prot;
                    Query->flags |= AGXKMD_DIAG_F_LEAF_VALID;
                    Query->gpu_perm = ntasi_agx_uat_perm_gpu(leaf);
                    if (ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14,
                                                 leaf, &pagePa, &prot) ==
                        NTASI_AGX_UAT_OK)
                        Query->translated_pa =
                            pagePa | (Query->gpu_va &
                                      (NTASI_AGX_UAT_PAGE_SIZE - 1u));
                }
            }
        }
    }

    /* The BO's real physical page for bo_offset, straight out of the vector
     * GEM_CREATE built from the MDL's PFNs -- the same vector VM_BIND maps
     * from, so a match here proves the PTE names the BO's own memory. */
    if (Query->bo_handle != 0 && Query->bo_handle <= AGXKMD_MAX_BOS) {
        status = WdfWaitLockAcquire(Dev->BoLock, NULL);
        if (NT_SUCCESS(status)) {
            PAGXKMD_BO_BACKING backing =
                &Dev->BoBackings[Query->bo_handle - 1u];
            uint64_t pageIndex = Query->bo_offset / NTASI_AGX_UAT_PAGE_SIZE;

            if (backing->InUse && backing->UatPagePas != NULL) {
                Query->bo_uat_page_count = backing->UatPageCount;
                if (pageIndex < backing->UatPageCount) {
                    Query->bo_expected_pa = backing->UatPagePas[pageIndex];
                    Query->flags |= AGXKMD_DIAG_F_BO_PA_KNOWN;
                    if ((Query->flags & AGXKMD_DIAG_F_LEAF_VALID) != 0 &&
                        (Query->translated_pa &
                         ~((uint64_t)NTASI_AGX_UAT_PAGE_SIZE - 1u)) ==
                            Query->bo_expected_pa)
                        Query->flags |= AGXKMD_DIAG_F_BO_PA_MATCH;
                }
            }
            WdfWaitLockRelease(Dev->BoLock);
        }
    }

    WdfWaitLockRelease(Dev->UatLock);
    return STATUS_SUCCESS;
}

/*
 * Translate one GPU VA in an already-resolved, published context. Shared by
 * the submission diagnostic for the USC and CDM addresses, using the same
 * reader VM_BIND writes through -- see AgxkmdUatDiagQuery's note.
 *
 * Caller holds UatLock. Returns TRUE when a valid leaf exists, with *OutPa
 * set to the translated physical address.
 */
static BOOLEAN
AgxkmdUatDiagTranslateLocked(PAGXKMD_UAT_CONTEXT Context, uint32_t VmId,
                              uint64_t Va, uint64_t *OutPa, int32_t *OutStatus)
{
    const struct ntasi_agx_uat_pt_ops ptOps = {
        .read64 = AgxkmdUatRead64,
        .write64 = NULL,
        .alloc_page = NULL,
        .free_page = NULL,
    };
    struct ntasi_agx_uat_path_snapshot path;
    uint64_t ttbr[2] = {0, 0};
    uint64_t aligned;
    int rc;

    *OutPa = 0;
    *OutStatus = NTASI_AGX_UAT_ERR_ARGUMENT;
    if (Context->Root[0] == NULL || Va == 0)
        return FALSE;

    aligned = Va & ~((uint64_t)NTASI_AGX_UAT_PAGE_SIZE - 1u);
    ttbr[0] = ntasi_agx_uat_ttbr_encode(Context->Root[0]->Pa, (uint16_t)VmId);
    /* High-half VAs (firmware kernel range) walk via TTBR1. Leaving ttbr[1]
     * at 0 made every high-half diag walk report ERR_UNMAPPED regardless of
     * the real page tables -- measured against buffer_mgr_ctl's fw alias,
     * which is provably mapped (initdata publish fails otherwise). */
    if (Context->Root[1] != NULL)
        ttbr[1] = ntasi_agx_uat_ttbr_encode(Context->Root[1]->Pa,
                                            (uint16_t)VmId);
    rc = ntasi_agx_uat_snapshot_path(&ntasi_agx_uat_params_g13g14, &ptOps,
                                     Context, ttbr, aligned, &path);
    *OutStatus = (int32_t)rc;
    if (rc != NTASI_AGX_UAT_OK || path.entry_count != 3u)
        return FALSE;
    if (!ntasi_agx_uat_pte_valid_page(path.entries[2].value))
        return FALSE;
    {
        uint64_t pagePa = 0;
        struct ntasi_agx_uat_prot prot;
        if (ntasi_agx_uat_pte_decode(&ntasi_agx_uat_params_g13g14,
                                     path.entries[2].value, &pagePa, &prot) !=
            NTASI_AGX_UAT_OK)
            return FALSE;
        *OutPa = pagePa | (Va & ((uint64_t)NTASI_AGX_UAT_PAGE_SIZE - 1u));
    }
    return TRUE;
}


/*
 * Read up to `Capacity` bytes of physical memory at `Pa`, at the cache
 * attribute the owning BO already uses.
 *
 * FAIL-CLOSED BY CONSTRUCTION. On ARM64 a second mapping under a different
 * cacheability than the page already carries is an attribute alias, and
 * Windows bugchecks instead of returning a wrong read -- measured, this took
 * the machine down once. So the attribute is never defaulted or guessed: if
 * the owning BO cannot be identified, this refuses and reports
 * AGXKMD_DIAG_CDM_ATTR_UNKNOWN without mapping anything.
 *
 * Bounded to the remainder of the 16 KiB page containing Pa. Read-only, and
 * the mapping is torn down on every path that created one.
 */
static uint32_t
AgxkmdDiagReadPhysical(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t BoHandle,
                        uint64_t Pa, void *Out, SIZE_T Capacity,
                        uint32_t *OutBytes)
{
    MEMORY_CACHING_TYPE cacheType;
    BOOLEAN haveAttr = FALSE;
    PHYSICAL_ADDRESS pa;
    PVOID mapped;
    NTSTATUS status;
    uint64_t pageRoom;
    SIZE_T want = Capacity;

    *OutBytes = 0;
    if (Pa == 0)
        return AGXKMD_DIAG_CDM_UNTRANSLATED;

    pageRoom = NTASI_AGX_UAT_PAGE_SIZE -
               (Pa & ((uint64_t)NTASI_AGX_UAT_PAGE_SIZE - 1u));
    if (pageRoom < want)
        want = (SIZE_T)pageRoom;
    if (want < sizeof(uint32_t))
        return AGXKMD_DIAG_CDM_RANGE_EMPTY;

    /* The attribute the page already carries, from the BO that owns it. No
     * default: an unknown attribute means no mapping. */
    if (BoHandle == 0 || BoHandle > AGXKMD_MAX_BOS)
        return AGXKMD_DIAG_CDM_ATTR_UNKNOWN;
    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        return AGXKMD_DIAG_CDM_ATTR_UNKNOWN;
    {
        PAGXKMD_BO_BACKING backing = &Dev->BoBackings[BoHandle - 1u];
        if (backing->InUse && backing->Mdl != NULL) {
            cacheType = backing->CacheType;
            haveAttr = TRUE;
        }
    }
    WdfWaitLockRelease(Dev->BoLock);
    if (!haveAttr)
        return AGXKMD_DIAG_CDM_ATTR_UNKNOWN;

    /*
     * ONLY WRITEBACK/CACHED PAGES ARE READ. Everything else is refused.
     *
     * This is narrower than "match the attribute", deliberately. Two builds
     * bugchecked the machine here, and the second was my attempt to match:
     * it mapped MmWriteCombined pages PAGE_NOCACHE, but on ARM64 NOCACHE is
     * Device memory while write-combine is Normal-NC -- a different memory
     * type, so it was still a mismatched alias, which is why both crashes
     * were the same instruction at the same relative target.
     *
     * PAGE_WRITECOMBINE would be the matching flag, but I have now been wrong
     * about this mechanism twice and each attempt costs a machine. MmCached
     * is the one case demonstrated safe on hardware (0.8.30.0 read the
     * writeback-backed CDM stream on every run), so the read is restricted to
     * exactly that and every other attribute is refused. A diagnostic earns
     * its scope back by being proven, not by being argued.
     */
    if (cacheType != MmCached)
        return AGXKMD_DIAG_CDM_ATTR_UNKNOWN;

    pa.QuadPart = (LONGLONG)Pa;
    mapped = MmMapIoSpaceEx(pa, want, PAGE_READONLY);
    if (mapped == NULL)
        return AGXKMD_DIAG_CDM_MAP_FAILED;
    /*
     * NOT SEH-guarded, deliberately. Wrapping this in __try/__except is WORSE
     * than leaving it bare: on ARM64 an abort from a stale/unbacked kernel
     * page is not a recoverable page fault, so the handler runs, the unwind
     * re-faults on the same mapping, and the pair recurses
     * (__C_specific_handler -> RtlUnwindEx -> RtlRaiseStatus ->
     * RtlDispatchException -> ...) until the kernel stack overflows -- proven
     * on hardware via `abg hv state` (FAR in the 0xfffff7e9... page-table
     * self-map range). The only safe answer is to NOT READ stale physical
     * pages: every caller is gated behind AGXKMD_QUERY_MEMORY_DUMPS.
     */
    RtlCopyMemory(Out, mapped, want);
    MmUnmapIoSpace(mapped, want);
    *OutBytes = (uint32_t)want;
    return AGXKMD_DIAG_CDM_OK;
}

/*
 * Read bytes through the BO's EXISTING userspace mapping while attached to
 * its owning process.  This is the safe diagnostic path for Honeykrisp's
 * write-combined command-stream BOs: it creates no second physical mapping,
 * so it cannot introduce the ARM64 cache-attribute alias that made the old
 * MmMapIoSpaceEx probe bugcheck this machine.
 *
 * The BO lock keeps GEM close/unmap from invalidating UserVa or dropping the
 * referenced OwnerProcess during the short copy.  SEH turns an independently
 * torn-down user VAD into an explicit failed read rather than a kernel fault.
 */
static uint32_t
AgxkmdDiagReadBoUserMapping(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t BoHandle,
                            uint64_t BoOffset, void *Out, SIZE_T Capacity,
                            uint32_t *OutBytes)
{
    PAGXKMD_BO_BACKING backing;
    KAPC_STATE apcState;
    BOOLEAN attached = FALSE;
    NTSTATUS status;
    SIZE_T want;
    uint32_t result = AGXKMD_DIAG_CDM_ATTR_UNKNOWN;

    *OutBytes = 0;
    if (BoHandle == 0 || BoHandle > AGXKMD_MAX_BOS)
        return result;
    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        return result;

    backing = &Dev->BoBackings[BoHandle - 1u];
    if (!backing->InUse || backing->UserVa == NULL ||
        backing->OwnerProcess == NULL || BoOffset >= backing->Size)
        goto done;
    want = backing->Size - (SIZE_T)BoOffset;
    if (Capacity < want)
        want = Capacity;
    if (want < sizeof(uint32_t)) {
        result = AGXKMD_DIAG_CDM_RANGE_EMPTY;
        goto done;
    }

    /* Reach the owner via its PID, never the stored PEPROCESS: a test that
     * has exited leaves OwnerProcess referenced-but-dead, and attaching to a
     * process whose address space is torn down bugchecked 0x3B (recursive SEH
     * unwind, seen in `abg hv state`). PsLookupProcessByProcessId returns a
     * freshly-referenced LIVE process or fails cleanly. */
    {
        PEPROCESS owner = NULL;

        if (!NT_SUCCESS(PsLookupProcessByProcessId(backing->OwnerProcessId,
                                                   &owner)) ||
            owner == NULL) {
            result = AGXKMD_DIAG_CDM_MAP_FAILED;
            goto done;
        }
        if (owner != PsGetCurrentProcess()) {
            KeStackAttachProcess((PRKPROCESS)owner, &apcState);
            attached = TRUE;
        }
        __try {
            KeMemoryBarrier();
            RtlCopyMemory(Out, (const UCHAR *)backing->UserVa + BoOffset,
                          want);
            *OutBytes = (uint32_t)want;
            result = AGXKMD_DIAG_CDM_OK;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            result = AGXKMD_DIAG_CDM_MAP_FAILED;
        }
        if (attached)
            KeUnstackDetachProcess(&apcState);
        ObDereferenceObject(owner);
    }

done:
    WdfWaitLockRelease(Dev->BoLock);
    return result;
}

/* Write twin of AgxkmdDiagReadBoUserMapping, same locking and SEH contract.
 * Debug-only consumer: the null-VDM A/B (AGXKMD_DEBUG_NULL_VDM). */
uint32_t
AgxkmdDiagWriteBoUserMapping(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t BoHandle,
                             uint64_t BoOffset, const void *In, SIZE_T Bytes)
{
    PAGXKMD_BO_BACKING backing;
    KAPC_STATE apcState;
    BOOLEAN attached = FALSE;
    NTSTATUS status;
    uint32_t result = AGXKMD_DIAG_CDM_ATTR_UNKNOWN;

    if (BoHandle == 0 || BoHandle > AGXKMD_MAX_BOS || Bytes == 0)
        return result;
    status = WdfWaitLockAcquire(Dev->BoLock, NULL);
    if (!NT_SUCCESS(status))
        return result;
    backing = &Dev->BoBackings[BoHandle - 1u];
    if (!backing->InUse || backing->UserVa == NULL ||
        backing->OwnerProcess == NULL || BoOffset >= backing->Size ||
        Bytes > backing->Size - (SIZE_T)BoOffset)
        goto done;
    {
        PEPROCESS owner = NULL;

        /* PID lookup, not the stored PEPROCESS -- see the read twin above. */
        if (!NT_SUCCESS(PsLookupProcessByProcessId(backing->OwnerProcessId,
                                                   &owner)) ||
            owner == NULL) {
            result = AGXKMD_DIAG_CDM_MAP_FAILED;
            goto done;
        }
        if (owner != PsGetCurrentProcess()) {
            KeStackAttachProcess((PRKPROCESS)owner, &apcState);
            attached = TRUE;
        }
        __try {
            RtlCopyMemory((UCHAR *)backing->UserVa + BoOffset, In, Bytes);
            KeMemoryBarrier();
            result = AGXKMD_DIAG_CDM_OK;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            result = AGXKMD_DIAG_CDM_MAP_FAILED;
        }
        if (attached)
            KeUnstackDetachProcess(&apcState);
        ObDereferenceObject(owner);
    }
done:
    WdfWaitLockRelease(Dev->BoLock);
    return result;
}

/*
 * Sample only the twelve RunCmdQueue channel cursors from the driver's
 * CHANNEL_SHARED initdata allocation.  MailboxWorkLock is the outermost
 * lifetime lock: the interrupt work item holds it while handling firmware
 * recovery, and D0Exit holds it while shutting firmware down and releasing
 * initdata.  A query that raced either waits, then observes FirmwareBooted or
 * the mapping-ready flags cleared and returns NOT-SAMPLED zeros.
 *
 * No UAT walk, physical mapping, BO/user VA, ring payload, or MMIO is touched
 * here.  Those remain behind AGXKMD_QUERY_MEMORY_DUMPS/
 * AGXKMD_QUERY_BO_DUMPS, both disabled in release builds.
 */
static NTSTATUS
AgxkmdDiagSamplePipeChannels(
    PAGXKMD_DEVICE_CONTEXT Dev, struct agxkmd_diag_submit_query *Query)
{
    NTSTATUS status;

    if (Dev == NULL || Query == NULL)
        return STATUS_INVALID_PARAMETER;
    status = WdfWaitLockAcquire(Dev->MailboxWorkLock, NULL);
    if (!NT_SUCCESS(status))
        return status;

    if (AGXKMD_QUERY_PIPE_CHANNELS && Dev->FirmwareBooted &&
        Dev->InitdataGraphReady && Dev->InitdataPublishedToFirmware &&
        Dev->InitdataAllocationCount >
            NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED) {
        struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
        const PAGXKMD_INITDATA_ALLOCATION shared =
            &Dev->InitdataAllocations[
                NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];

        if (ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) ==
                NTASI_AGX_INITDATA_G14X_V13_5_OK &&
            shared->PrimaryMapped && shared->Backing.CpuAddress != NULL) {
            uint32_t chan;

            KeMemoryBarrier();
            for (chan = NTASI_AGX_INITDATA_CHAN_TA0;
                 chan <= NTASI_AGX_INITDATA_CHAN_CL3; chan++) {
                const struct ntasi_agx_initdata_channel_layout_entry *entry =
                    &layout.channels[chan];
                const volatile UCHAR *state;

                if (entry->state_size <
                        NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) ||
                    entry->state_offset > shared->Backing.Size ||
                    NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) >
                        shared->Backing.Size - entry->state_offset)
                    continue;
                state = (const volatile UCHAR *)
                            shared->Backing.CpuAddress + entry->state_offset;
                Query->pipe_chan_rptr[chan] =
                    *(const volatile uint32_t *)(
                        state + NTASI_AGX_CHANSTATE_RPTR);
                Query->pipe_chan_wptr[chan] =
                    *(const volatile uint32_t *)(
                        state + NTASI_AGX_CHANSTATE_WPTR);
                Query->pipe_chan_sampled |= 1u << chan;
            }
        }
    }

    WdfWaitLockRelease(Dev->MailboxWorkLock);
    return STATUS_SUCCESS;
}

/*
 * Sample the persistent BufferManager state of the last render queue without
 * entering the live UAT/BO diagnostic path. QueueLock is the queue-runtime
 * lifetime lock: an existing QueueMemory remains KMD-owned, nonpaged and
 * published until every hardware/completion retain is released and disposal
 * takes this same lock. No user VA, page-table walk, physical alias, or MMIO
 * is used. Sampled is published last so zero remains unambiguously NOT READ.
 */
static NTSTATUS
AgxkmdDiagSampleQueueMemory(
    PAGXKMD_DEVICE_CONTEXT Dev, struct agxkmd_diag_submit_query *Query)
{
    AGXKMD_QUEUE_MEMORY_DIAG_SAMPLE live;
    uint32_t liveQueueId;
    NTSTATUS status;

    if (Dev == NULL || Query == NULL)
        return STATUS_INVALID_PARAMETER;
    if (!AGXKMD_QUERY_QUEUE_MEMORY)
        return STATUS_SUCCESS;

    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    liveQueueId = Dev->DiagLastRender.QueueId;
    if (liveQueueId < 1u || liveQueueId > AGXKMD_MAX_QUEUES ||
        Dev->QueueMemory[liveQueueId - 1u] == NULL) {
        WdfWaitLockRelease(Dev->QueueLock);
        return STATUS_SUCCESS;
    }

    status = AgxkmdQueueMemoryDiagSample(
        Dev, Dev->QueueMemory[liveQueueId - 1u], &live);
    if (NT_SUCCESS(status) && live.BufSampled != 0) {
        uint32_t pipe;
        uint32_t word;

        Query->live_buf_queue_id = liveQueueId;
        Query->live_buf_gpu_counter = live.BufGpuCounter;
        Query->live_buf_last_id = live.BufLastId;
        Query->live_buf_cur_id = live.BufCurId;
        Query->live_buf_gpu_counter2 = live.BufGpuCounter2;
        Query->live_buf_page_count = live.BufPageCount;
        Query->live_buf_block_count = live.BufBlockCount;
        Query->live_buf_last_page = live.BufLastPage;
        Query->live_buf_gpu_page_ptr1 = live.BufGpuPagePtr1;
        Query->live_buf_gpu_page_ptr2 = live.BufGpuPagePtr2;
        Query->live_buf_ctl_total = live.BufCtlTotal;
        Query->live_buf_ctl_wptr = live.BufCtlWptr;
        Query->live_buf_ctl_unk = live.BufCtlUnk;
        Query->live_buf_stats_max_pages = live.BufStatsMaxPages;
        Query->live_buf_stats_max_b = live.BufStatsMaxB;
        Query->live_buf_stats_overflow = live.BufStatsOverflow;
        Query->live_buf_stats_gpu_c = live.BufStatsGpuC;
        Query->live_buf_stats_reset = live.BufStatsReset;
        Query->live_bm_va[0] = live.BmPageListDva;
        Query->live_bm_va[1] = live.BmBlockListDva;
        Query->live_bm_va[2] = live.BmTvbBlock0Dva;
        Query->live_qi_sampled = live.QueueInfoSampled;
        for (pipe = 0; pipe < 2u; pipe++) {
            for (word = 0; word < 44u; word++)
                Query->live_qi_words[pipe][word] =
                    live.QueueInfoWords[pipe][word];
            for (word = 0; word < 7u; word++)
                Query->live_ring_words[pipe][word] =
                    live.RingStateWords[pipe][word];
        }
        /* Published last: the licence for every field above. */
        Query->live_buf_sampled = live.BufSampled;
    }
    WdfWaitLockRelease(Dev->QueueLock);
    return status;
}

/*
 * Read back the last materialized firmware work item, and translate the two
 * addresses the dispatch depends on. See kmd_diag.h for what this answers.
 *
 * Read-only: it takes no submission lock, mutates nothing, and is safe
 * against a live, mid-workload device.
 */
NTSTATUS
AgxkmdSubmitDiagQuery(PAGXKMD_DEVICE_CONTEXT Dev,
                       struct agxkmd_diag_submit_query *Query)
{
    struct agxkmd_queue queue;
    NTSTATUS status;
    uint64_t cdmBoOffset = 0;
    BOOLEAN cdmBoOffsetKnown = FALSE;
    uint32_t vmId;
    uint32_t i;

    if (Dev == NULL || Query == NULL)
        return STATUS_INVALID_PARAMETER;

    Query->flags = 0;
    Query->generation = 0;
    Query->captured_queue_id = 0;
    Query->queue_vm_id = 0;
    Query->vm_slot = 0;
    Query->cmdbuf_size = 0;
    Query->usc_exec_base = 0;
    Query->usc_exec_base_pa = 0;
    Query->cdm_ctrl_stream_base = 0;
    Query->cdm_ctrl_stream_base_pa = 0;
    Query->cdm_ctrl_stream_end = 0;
    Query->sampler_heap = 0;
    Query->helper_data = 0;
    Query->helper_binary = 0;
    Query->helper_cfg = 0;
    Query->compute_flags = 0;
    Query->hardware_command_count = 0;
    Query->usc_walk_status = 0;
    Query->cdm_walk_status = 0;
    Query->usc_window_bindings = 0;
    Query->pad2 = 0;
    Query->usc_window_lowest_va = 0;
    Query->usc_window_highest_end = 0;
    Query->cdm_bo_handle = 0;
    Query->cdm_dump_bytes = 0;
    Query->cdm_dump_status = AGXKMD_DIAG_CDM_NOT_ATTEMPTED;
    RtlZeroMemory(Query->cdm_dump, sizeof(Query->cdm_dump));
    Query->probe_pa = 0;
    Query->probe_bo_handle = 0;
    Query->probe_dump_bytes = 0;
    Query->probe_dump_status = AGXKMD_DIAG_CDM_NOT_ATTEMPTED;
    RtlZeroMemory(Query->probe_dump, sizeof(Query->probe_dump));
    /* v5 pipeline probes: all zero until sampled. METHOD_BUFFERED reuses the
     * caller's input bytes as the output buffer, so every output field must
     * be written unconditionally or stale caller bytes would read back as
     * measurements. Sampled bits stay clear on every early-return path. */
    Query->pipe_chan_sampled = 0;
    RtlZeroMemory(Query->pipe_chan_rptr, sizeof(Query->pipe_chan_rptr));
    RtlZeroMemory(Query->pipe_chan_wptr, sizeof(Query->pipe_chan_wptr));
    Query->wq_sampled = 0;
    RtlZeroMemory(Query->wq_gpu_doneptr, sizeof(Query->wq_gpu_doneptr));
    RtlZeroMemory(Query->wq_gpu_rptr, sizeof(Query->wq_gpu_rptr));
    RtlZeroMemory(Query->wq_cpu_wptr, sizeof(Query->wq_cpu_wptr));
    Query->notifier_sampled = 0;
    Query->notifier_queue_id = 0;
    Query->notifier_generation = 0;
    Query->notifier_cur_count = 0;
    Query->pad5 = 0;
    Query->notifier_threshold = 0;
    Query->last_submit_pipe_mask = 0;
    Query->last_submit_notification_count = 0;
    RtlZeroMemory(Query->last_submit_event_slot,
                  sizeof(Query->last_submit_event_slot));
    RtlZeroMemory(Query->last_submit_start_stamp,
                  sizeof(Query->last_submit_start_stamp));
    RtlZeroMemory(Query->last_submit_target_stamp,
                  sizeof(Query->last_submit_target_stamp));
    Query->last_submit_fate_sampled = 0;
    Query->last_submit_reached = 0;
    Query->last_submit_final_status = 0;
    Query->last_submit_op_acquire_status = 0;
    Query->last_submit_stage_status = 0;
    Query->last_submit_threshold_status = 0;
    Query->last_submit_threshold_raise_rc = 0;
    Query->last_submit_transport_status = 0;
    Query->last_submit_doorbell_sent_mask = 0;
    Query->materialize_rc_sampled = 0;
    Query->materialize_rc = 0;
    Query->materialize_vm_slot = 0;
    Query->materialize_tvb_block_count = 0;
    Query->materialize_notifier_dva = 0;
    Query->materialize_usc_exec_base = 0;
    Query->materialize_counter_base = 0;
    RtlZeroMemory(Query->materialize_queue_info_dva,
                  sizeof(Query->materialize_queue_info_dva));
    RtlZeroMemory(Query->materialize_stats_dva,
                  sizeof(Query->materialize_stats_dva));
    Query->materialize_plan_pipe_mask = 0;
    Query->materialize_res_pipe_mask = 0;
    RtlZeroMemory(Query->materialize_plan_command_count,
                  sizeof(Query->materialize_plan_command_count));
    RtlZeroMemory(Query->materialize_res_command_count,
                  sizeof(Query->materialize_res_command_count));
    RtlZeroMemory(Query->materialize_plan_event_count,
                  sizeof(Query->materialize_plan_event_count));
    RtlZeroMemory(Query->materialize_res_event_count,
                  sizeof(Query->materialize_res_event_count));
    RtlZeroMemory(Query->materialize_res_event_slot,
                  sizeof(Query->materialize_res_event_slot));
    Query->materialize_memory_command_count = 0;
    Query->materialize_bindings_command_count = 0;
    Query->materialize_hw_command_count = 0;
    Query->prepare_entries = 0;
    Query->prepare_failures = 0;
    Query->prepare_failure_stage = AGXKMD_DIAG_PREPARE_NONE;
    Query->prepare_failure_status = 0;
    Query->prepare_hw_command_count = 0;
    Query->prepare_first_cmd_type = 0;
    Query->prepare_initial_global_count = 0;
    Query->prepare_initial_vm_count = 0;
    Query->prepare_final_global_count = 0;
    Query->prepare_final_vm_count = 0;
    Query->prepare_required_tvb_blocks = 0;
    Query->prepare_tpc_count = 0;
    Query->prepare_has_render = 0;
    Query->pad7 = 0;
    Query->prepare_scene_mask = 0;
    Query->prepare_final_tpc_size = 0;
    Query->vm_bind_failures = 0;
    Query->vm_bind_fail_sampled = 0;
    Query->vm_bind_failure_stage = AGXKMD_DIAG_VMBIND_NONE;
    Query->vm_bind_failure_status = 0;
    Query->vm_bind_failure_op_index = AGXKMD_DIAG_VMBIND_OP_INDEX_NONE;
    Query->vm_bind_last_vm_id = 0;
    Query->vm_bind_last_num_binds = 0;
    Query->vm_bind_op_flags = 0;
    Query->vm_bind_op_handle = 0;
    Query->vm_bind_op_offset = 0;
    Query->vm_bind_op_range = 0;
    Query->vm_bind_op_addr = 0;
    Query->vm_bind_conflict_bo_handle = 0;
    Query->vm_bind_conflict_flags = 0;
    Query->vm_bind_conflict_offset = 0;
    Query->vm_bind_conflict_range = 0;
    Query->vm_bind_conflict_addr = 0;
    Query->stamp_sampled = 0;
    RtlZeroMemory(Query->stamp_shared, sizeof(Query->stamp_shared));
    RtlZeroMemory(Query->stamp_fw, sizeof(Query->stamp_fw));
    Query->mailbox_state = AGXKMD_DIAG_MBX_NOT_SAMPLED;
    Query->stats_dump_status = AGXKMD_DIAG_EVCHAN_NOT_ATTEMPTED;
    Query->fwlog_dump_status = AGXKMD_DIAG_EVCHAN_NOT_ATTEMPTED;
    Query->fwlog_rptr = 0;
    Query->fwlog_wptr = 0;
    Query->fwlog_msg_size = 0;
    Query->fwlog_msg_count = 0;
    Query->fwlog_dump_bytes = 0;
    RtlZeroMemory(Query->fwlog_dump, sizeof(Query->fwlog_dump));
    Query->stats_msg_size = 0;
    Query->stats_msg_count = 0;
    Query->stats_rptr = 0;
    Query->stats_wptr = 0;
    Query->stats_dump_bytes = 0;
    RtlZeroMemory(Query->stats_dump, sizeof(Query->stats_dump));
    Query->pad6 = 0;
    Query->prior_generation_echo = Query->prior_generation;
    Query->requested_queue_id_echo = Query->queue_id;
    /* Read before anything can early-return: these must be reportable even
     * when no submission has ever been captured -- that is precisely the case
     * they exist to explain. */
    Query->submit_ioctl_entries =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagSubmitIoctlEntries, 0, 0);
    Query->materialize_entries =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagMaterializeEntries, 0, 0);
    Query->prepare_entries =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagPrepareEntries, 0, 0);
    Query->prepare_failures =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagPrepareFailures, 0, 0);
    if (Query->prepare_failures != 0) {
        Query->prepare_failure_stage = Dev->DiagLastPrepareFailure.Stage;
        Query->prepare_failure_status = Dev->DiagLastPrepareFailure.Status;
        Query->prepare_hw_command_count =
            Dev->DiagLastPrepareFailure.HwCommandCount;
        Query->prepare_first_cmd_type =
            Dev->DiagLastPrepareFailure.FirstCmdType;
        Query->prepare_initial_global_count =
            Dev->DiagLastPrepareFailure.InitialGlobalCount;
        Query->prepare_initial_vm_count =
            Dev->DiagLastPrepareFailure.InitialVmCount;
        Query->prepare_final_global_count =
            Dev->DiagLastPrepareFailure.FinalGlobalCount;
        Query->prepare_final_vm_count =
            Dev->DiagLastPrepareFailure.FinalVmCount;
        Query->prepare_required_tvb_blocks =
            Dev->DiagLastPrepareFailure.RequiredTvbBlocks;
        Query->prepare_tpc_count = Dev->DiagLastPrepareFailure.TpcCount;
        Query->prepare_has_render = Dev->DiagLastPrepareFailure.HasRender;
        Query->prepare_scene_mask = Dev->DiagLastPrepareFailure.SceneMask;
        Query->prepare_final_tpc_size =
            Dev->DiagLastPrepareFailure.FinalTpcSize;
    }
    Query->vm_bind_failures =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagVmBindFailures, 0, 0);
    Query->vm_bind_fail_sampled = Query->vm_bind_failures;
    if (Query->vm_bind_failures != 0) {
        Query->vm_bind_failure_stage = Dev->DiagLastVmBindFailure.Stage;
        Query->vm_bind_failure_status = Dev->DiagLastVmBindFailure.Status;
        Query->vm_bind_failure_op_index = Dev->DiagLastVmBindFailure.OpIndex;
        Query->vm_bind_last_vm_id = Dev->DiagLastVmBindFailure.VmId;
        Query->vm_bind_last_num_binds = Dev->DiagLastVmBindFailure.NumBinds;
        Query->vm_bind_op_flags = Dev->DiagLastVmBindFailure.Flags;
        Query->vm_bind_op_handle = Dev->DiagLastVmBindFailure.Handle;
        Query->vm_bind_op_offset = Dev->DiagLastVmBindFailure.Offset;
        Query->vm_bind_op_range = Dev->DiagLastVmBindFailure.Range;
        Query->vm_bind_op_addr = Dev->DiagLastVmBindFailure.Addr;
        Query->vm_bind_conflict_bo_handle =
            Dev->DiagLastVmBindFailure.ConflictBoHandle;
        Query->vm_bind_conflict_flags = Dev->DiagLastVmBindFailure.ConflictFlags;
        Query->vm_bind_conflict_offset =
            Dev->DiagLastVmBindFailure.ConflictOffset;
        Query->vm_bind_conflict_range = Dev->DiagLastVmBindFailure.ConflictRange;
        Query->vm_bind_conflict_addr = Dev->DiagLastVmBindFailure.ConflictAddr;
    }
    RtlZeroMemory(Query->command_count, sizeof(Query->command_count));
    RtlZeroMemory(Query->event_count, sizeof(Query->event_count));

    /*
     * The completion-path counters, published on the same "before anything
     * can early-return" rule and for a stronger version of the same reason:
     * their headline reading is "isr_entries == 0", so a path that returned
     * before writing them would manufacture exactly the finding they exist to
     * test for. counters_version is written LAST of this block so that a
     * partially written block can never be read as a complete one, and its
     * being non-zero is the only thing that licenses reading a zero below as
     * a measurement rather than as an absence.
     */
    Query->counter_flags = 0;
    if (Dev->MailboxInterrupt != NULL)
        Query->counter_flags |= AGXKMD_DIAG_C_MAILBOX_INTERRUPT;
    if (Dev->StartReachedPostInterrupts)
        Query->counter_flags |= AGXKMD_DIAG_C_INTERRUPTS_CONNECTED;
    if (Dev->FirmwareBooted)
        Query->counter_flags |= AGXKMD_DIAG_C_FIRMWARE_BOOTED;
    if (Dev->AscCpuStarted)
        Query->counter_flags |= AGXKMD_DIAG_C_ASC_CPU_STARTED;
    if (Dev->RtkitInitialized)
        Query->counter_flags |= AGXKMD_DIAG_C_RTKIT_INITIALIZED;
    if (InterlockedCompareExchange(&Dev->CompletionPathPoisoned, 0, 0) != 0)
        Query->counter_flags |= AGXKMD_DIAG_C_COMPLETION_POISONED;
    if (InterlockedCompareExchange(&Dev->MailboxRingOverflow, 0, 0) != 0)
        Query->counter_flags |= AGXKMD_DIAG_C_MAILBOX_OVERFLOW;
    if (Dev->SyncWaitTimerScheduled)
        Query->counter_flags |= AGXKMD_DIAG_C_SYNC_TIMER_ARMED;

    Query->isr_entries =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagIsrEntries, 0, 0);
    Query->isr_claims =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagIsrClaims, 0, 0);
    Query->isr_messages =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagIsrMessages, 0, 0);
    Query->isr_workitem_queues =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagIsrWorkItemQueues, 0, 0);
    Query->interrupt_workitem_entries = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagInterruptWorkItemEntries, 0, 0);
    Query->event_drain_polls =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagEventDrainPolls, 0, 0);
    Query->event_drain_events =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagEventDrainEvents, 0, 0);
    Query->outcome_dispatch_entries = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagOutcomeDispatchEntries, 0, 0);
    Query->outcome_signals_hardware = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagOutcomeSignalsHardware, 0, 0);
    Query->outcome_signals_host = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagOutcomeSignalsHost, 0, 0);
    Query->sync_wait_pends =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagSyncWaitPends, 0, 0);
    Query->sync_wait_timer_starts = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagSyncWaitTimerStarts, 0, 0);
    Query->sync_wait_timer_entries = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagSyncWaitTimerEntries, 0, 0);
    Query->sync_wait_completions = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagSyncWaitCompletions, 0, 0);
    Query->sync_wait_completions_from_timer =
        (uint32_t)InterlockedCompareExchange(
            &Dev->DiagSyncWaitCompletionsFromTimer, 0, 0);
    Query->pad3 = 0;
    Query->pad4 = 0;

    /* Wait forensics (v2). Same before-any-early-return rule. */
    Query->syncobj_wait_ioctl_entries = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagSyncobjWaitIoctlEntries, 0, 0);
    Query->syncobj_timeline_wait_ioctl_entries =
        (uint32_t)InterlockedCompareExchange(
            &Dev->DiagSyncobjTimelineWaitIoctlEntries, 0, 0);
    Query->wait_eval_entries =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagWaitEvalEntries, 0, 0);
    Query->wait_eval_satisfied = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagWaitEvalSatisfied, 0, 0);
    Query->wait_eval_satisfied_pre_submit =
        (uint32_t)InterlockedCompareExchange(
            &Dev->DiagWaitEvalSatisfiedPreSubmit, 0, 0);
    Query->wait_eval_satisfied_post_submit =
        (uint32_t)InterlockedCompareExchange(
            &Dev->DiagWaitEvalSatisfiedPostSubmit, 0, 0);
    Query->wait_eval_pending =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagWaitEvalPending, 0, 0);
    Query->wait_eval_enoent =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagWaitEvalEnoent, 0, 0);
    Query->wait_eval_timeout =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagWaitEvalTimeout, 0, 0);
    Query->wait_eval_error =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagWaitEvalError, 0, 0);
    Query->syncobj_create_calls = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagSyncobjCreateCalls, 0, 0);
    Query->syncobj_create_signaled = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagSyncobjCreateSignaled, 0, 0);
    Query->syncobj_create_signaled_pre_submit =
        (uint32_t)InterlockedCompareExchange(
            &Dev->DiagSyncobjCreateSignaledPreSubmit, 0, 0);
    Query->syncobj_signal_calls = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagSyncobjSignalCalls, 0, 0);
    Query->syncobj_reset_calls = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagSyncobjResetCalls, 0, 0);
    Query->syncobj_timeline_signal_calls =
        (uint32_t)InterlockedCompareExchange(
            &Dev->DiagSyncobjTimelineSignalCalls, 0, 0);
    Query->output_signal_calls = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagOutputSignalCalls, 0, 0);
    Query->output_arm_calls =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagOutputArmCalls, 0, 0);
    Query->output_arm_binary =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagOutputArmBinary, 0, 0);
    Query->output_arm_timeline = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagOutputArmTimeline, 0, 0);

    /*
     * The one-shot record. Valid is read FIRST and every other field only
     * afterwards, mirroring the write order (Valid published last), so a
     * record still being filled is reported as absent rather than as a
     * half-truth. Absent is a legitimate answer here -- it means no wait was
     * ever satisfied inline -- and it must not be confused with a record of
     * all zeroes.
     */
    Query->inline_valid = Dev->DiagInlineWait.Valid;
    Query->inline_submit_entries_at_capture = 0;
    Query->inline_from_timeline_ioctl = 0;
    Query->inline_handle = 0;
    Query->inline_count = 0;
    Query->inline_flags = 0;
    Query->inline_first_index = 0;
    Query->inline_obj_in_use = 0;
    Query->inline_obj_kind = 0;
    Query->inline_binary_signaled = 0;
    Query->inline_submission_refs = 0;
    Query->inline_requested_point = 0;
    Query->inline_signaled_point = 0;
    Query->inline_submitted_point = 0;
    Query->inline_timeout_nsec = 0;
    if (Query->inline_valid != 0) {
        Query->inline_submit_entries_at_capture =
            Dev->DiagInlineWait.SubmitEntriesAtCapture;
        Query->inline_from_timeline_ioctl =
            Dev->DiagInlineWait.FromTimelineIoctl;
        Query->inline_handle = Dev->DiagInlineWait.Handle;
        Query->inline_count = Dev->DiagInlineWait.Count;
        Query->inline_flags = Dev->DiagInlineWait.Flags;
        Query->inline_first_index = Dev->DiagInlineWait.FirstIndex;
        Query->inline_obj_in_use = Dev->DiagInlineWait.ObjInUse;
        Query->inline_obj_kind = Dev->DiagInlineWait.ObjKind;
        Query->inline_binary_signaled = Dev->DiagInlineWait.BinarySignaled;
        Query->inline_submission_refs = Dev->DiagInlineWait.SubmissionRefs;
        Query->inline_requested_point = Dev->DiagInlineWait.RequestedPoint;
        Query->inline_signaled_point = Dev->DiagInlineWait.SignaledPoint;
        Query->inline_submitted_point = Dev->DiagInlineWait.SubmittedPoint;
        Query->inline_timeout_nsec = Dev->DiagInlineWait.TimeoutNanoseconds;
    }

    /*
     * Firmware liveness (v4). Neither of these depends on the mailbox
     * interrupt, which is the whole point: every counter above that describes
     * firmware behaviour is gated behind an RX doorbell, so all of them go to
     * zero together when the interrupt is what failed.
     */
    Query->devctrl_rptr = Dev->StartTelemetry.devctrl_rptr;
    Query->devctrl_wptr = Dev->StartTelemetry.devctrl_wptr;
    Query->devctrl_poll_count = Dev->StartTelemetry.devctrl_poll_count;
    /* The boot path writes rptr/wptr together with at least one poll, so a
     * nonzero poll count is what licenses reading the pointers as observed
     * values rather than as an untouched initialiser. */
    Query->devctrl_valid = Dev->StartTelemetry.devctrl_poll_count != 0 ? 1u : 0u;

    Query->event_chan_status = AGXKMD_DIAG_EVCHAN_NOT_ATTEMPTED;
    Query->event_chan_rptr = 0;
    Query->event_chan_wptr = 0;
    Query->event_chan_cache_type = 0;
    Query->event_chan_state_dva = 0;
    Query->event_chan_ring_dva = 0;
    if (!Dev->InitdataGraphReady || !Dev->InitdataPublishedToFirmware) {
        Query->event_chan_status = AGXKMD_DIAG_EVCHAN_NO_INITDATA;
    } else {
        struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
        const PAGXKMD_INITDATA_ALLOCATION shared =
            &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];

        if (ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) !=
            NTASI_AGX_INITDATA_G14X_V13_5_OK) {
            Query->event_chan_status = AGXKMD_DIAG_EVCHAN_LAYOUT_FAILED;
        } else if (!shared->PrimaryMapped ||
                   shared->Backing.CpuAddress == NULL) {
            Query->event_chan_status = AGXKMD_DIAG_EVCHAN_NOT_MAPPED;
        } else {
            const struct ntasi_agx_initdata_channel_layout_entry *channel =
                &layout.channels[NTASI_AGX_INITDATA_CHAN_EVENT];

            Query->event_chan_cache_type =
                (uint32_t)shared->Backing.CacheType;
            if (channel->state_offset >
                    shared->Backing.Size - NTASI_AGX_CHANSTATE_WPTR -
                        sizeof(uint32_t) ||
                channel->state_size < NTASI_AGX_CHANSTATE_WPTR +
                                          sizeof(uint32_t)) {
                Query->event_chan_status = AGXKMD_DIAG_EVCHAN_OUT_OF_RANGE;
            } else {
                /*
                 * A plain read of memory this driver allocated, mapped and
                 * still owns -- no new mapping and no cache-attribute
                 * question. Firmware is this ring's producer, so wptr is the
                 * one value that says whether it ever reported a completion.
                 */
                const volatile UCHAR *state =
                    (const volatile UCHAR *)shared->Backing.CpuAddress +
                    channel->state_offset;

                Query->event_chan_rptr = *(const volatile uint32_t *)(
                    state + NTASI_AGX_CHANSTATE_RPTR);
                Query->event_chan_wptr = *(const volatile uint32_t *)(
                    state + NTASI_AGX_CHANSTATE_WPTR);
                Query->event_chan_state_dva =
                    shared->PrimaryDva + channel->state_offset;
                Query->event_chan_ring_dva =
                    shared->PrimaryDva + channel->ring_offset;
                Query->event_chan_status = AGXKMD_DIAG_EVCHAN_OK;
            }
        }
    }

    /* v5 safe subset: pipe-channel state words only.  Its helper holds the
     * initdata lifetime lock and touches no ring payload or foreign mapping.
     * The output fields were zeroed above, so an unavailable/powered-down
     * graph remains explicitly NOT SAMPLED. */
    status = AgxkmdDiagSamplePipeChannels(Dev, Query);
    if (!NT_SUCCESS(status))
        return status;

    /* The bulk Stats/FWLog payload copies remain deliberately disabled.
     * They are larger firmware-shared reads and are not part of the safe
     * channel-cursor release gate. */
    if (AGXKMD_QUERY_MEMORY_DUMPS && Dev->InitdataGraphReady &&
        Dev->InitdataPublishedToFirmware && Dev->FirmwareBooted) {
        struct ntasi_agx_initdata_g14x_v13_5_channel_layout layout;
        const PAGXKMD_INITDATA_ALLOCATION shared =
            &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_CHANNEL_SHARED];

        if (ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout) ==
                NTASI_AGX_INITDATA_G14X_V13_5_OK &&
            shared->PrimaryMapped && shared->Backing.CpuAddress != NULL) {
            {
                const struct ntasi_agx_initdata_channel_layout_entry *stats =
                    &layout.channels[NTASI_AGX_INITDATA_CHAN_STATS];

                if (stats->ring_access !=
                        NTASI_AGX_INITDATA_CHANNEL_RING_SHARED) {
                    Query->stats_dump_status = AGXKMD_DIAG_EVCHAN_NOT_MAPPED;
                } else if (stats->message_size == 0 ||
                           stats->message_count == 0 ||
                           stats->state_offset > shared->Backing.Size ||
                           NTASI_AGX_CHANSTATE_WPTR + sizeof(uint32_t) >
                               shared->Backing.Size - stats->state_offset ||
                           stats->ring_offset > shared->Backing.Size ||
                           (uint64_t)stats->message_size *
                                   stats->message_count >
                               shared->Backing.Size - stats->ring_offset) {
                    Query->stats_dump_status = AGXKMD_DIAG_EVCHAN_OUT_OF_RANGE;
                } else {
                    const UCHAR *ring =
                        (const UCHAR *)shared->Backing.CpuAddress +
                        stats->ring_offset;
                    uint32_t wptr;
                    uint32_t take;
                    uint32_t copied = 0;

                    KeMemoryBarrier();
                    Query->stats_rptr = *(const volatile uint32_t *)(
                        (const UCHAR *)shared->Backing.CpuAddress +
                        stats->state_offset + NTASI_AGX_CHANSTATE_RPTR);
                    wptr = *(const volatile uint32_t *)(
                        (const UCHAR *)shared->Backing.CpuAddress +
                        stats->state_offset + NTASI_AGX_CHANSTATE_WPTR);
                    Query->stats_wptr = wptr;
                    Query->stats_msg_size = stats->message_size;
                    Query->stats_msg_count = stats->message_count;
                    /* Newest messages, bounded by the dump window. */
                    take = wptr < 8u ? wptr : 8u;
                    while (take != 0 &&
                           (uint64_t)take * stats->message_size >
                               sizeof(Query->stats_dump))
                        take--;
                    for (uint32_t e = wptr - take; e != wptr; e++) {
                        const volatile UCHAR *src = ring +
                            (size_t)(e % stats->message_count) *
                                stats->message_size;
                        UCHAR *dst =
                            (UCHAR *)Query->stats_dump + copied;

                        for (uint32_t b = 0; b < stats->message_size; b++)
                            dst[b] = src[b];
                        copied += stats->message_size;
                    }
                    Query->stats_dump_bytes = copied;
                    Query->stats_dump_status = AGXKMD_DIAG_EVCHAN_OK;
                }
            }
            /*
             * The firmware's OWN log. Every static comparison of the vertex
             * work command, register array and microsequence against Asahi has
             * matched, yet the TA consumes the job and never signals idle --
             * no stamp, no fault, no timeout. The firmware is the only party
             * that still knows something we do not.
             *
             * The log does NOT live in channel 14's ring: that entry is 0x38
             * and carries something else. The real ring is the separate
             * fwlog_payload allocation (0x51000 = 0xd8 x 0x100 x 6) that the
             * layout publishes to firmware as runtime_pointers->fwlog_ring2.
             * It has six subchannels, each with its own 0x30 state block
             * inside channel 14's state region; dump whichever has advanced
             * furthest, since that is the one the firmware is actually using.
             */
            {
                const struct ntasi_agx_initdata_channel_layout_entry *fwc =
                    &layout.channels[NTASI_AGX_INITDATA_CHAN_FWLOG];
                const uint32_t msgSize = 0xd8u;
                const uint32_t msgCount = 0x100u;
                const uint32_t subCount = 6u;

                if (layout.fwlog_payload_offset == 0 ||
                    layout.fwlog_payload_size <
                        (uint64_t)msgSize * msgCount * subCount ||
                    layout.fwlog_payload_offset >= shared->Backing.Size ||
                    layout.fwlog_payload_size >
                        shared->Backing.Size - layout.fwlog_payload_offset ||
                    fwc->state_offset >= shared->Backing.Size) {
                    Query->fwlog_dump_status = AGXKMD_DIAG_EVCHAN_OUT_OF_RANGE;
                } else {
                    uint32_t bestSub = 0;
                    uint32_t bestWptr = 0;
                    uint32_t copied = 0;
                    uint32_t take;

                    KeMemoryBarrier();
                    for (uint32_t sub = 0; sub < subCount; sub++) {
                        size_t st = fwc->state_offset + (size_t)sub * 0x30u;
                        uint32_t w;

                        if (st + NTASI_AGX_CHANSTATE_WPTR +
                                sizeof(uint32_t) > shared->Backing.Size)
                            break;
                        w = *(const volatile uint32_t *)(
                            (const UCHAR *)shared->Backing.CpuAddress + st +
                            NTASI_AGX_CHANSTATE_WPTR);
                        if (w > bestWptr) {
                            bestWptr = w;
                            bestSub = sub;
                        }
                    }
                    {
                        size_t st =
                            fwc->state_offset + (size_t)bestSub * 0x30u;
                        const UCHAR *ring =
                            (const UCHAR *)shared->Backing.CpuAddress +
                            layout.fwlog_payload_offset +
                            (size_t)bestSub * msgSize * msgCount;

                        Query->fwlog_rptr = *(const volatile uint32_t *)(
                            (const UCHAR *)shared->Backing.CpuAddress + st +
                            NTASI_AGX_CHANSTATE_RPTR);
                        Query->fwlog_wptr = bestWptr;
                        Query->fwlog_msg_size = msgSize;
                        Query->fwlog_msg_count = msgCount;
                        /* bestSub is reported through msg_count's high half so
                         * the reader knows which subchannel this came from. */
                        Query->fwlog_msg_count |= bestSub << 16;

                        take = bestWptr < 2u ? bestWptr : 2u;
                        while (take != 0 &&
                               (uint64_t)take * msgSize >
                                   sizeof(Query->fwlog_dump))
                            take--;
                        for (uint32_t e = bestWptr - take; e != bestWptr;
                             e++) {
                            const volatile UCHAR *src = ring +
                                (size_t)(e % msgCount) * msgSize;
                            UCHAR *dst =
                                (UCHAR *)Query->fwlog_dump + copied;

                            for (uint32_t b = 0; b < msgSize; b++)
                                dst[b] = src[b];
                            copied += msgSize;
                        }
                        Query->fwlog_dump_bytes = copied;
                        Query->fwlog_dump_status = AGXKMD_DIAG_EVCHAN_OK;
                    }
                }
            }
        }
    }

    if (Dev->EventMemory != NULL && Dev->EventMemoryPublished) {
        struct ntasi_agx_event_drain_buffer stampView;

        if (NT_SUCCESS(AgxkmdEventMemoryPrepareCompletionRead(
                Dev, Dev->EventMemory, &stampView)) &&
            stampView.data != NULL &&
            stampView.size >= 16u * sizeof(uint32_t)) {
            KeMemoryBarrier();
            for (i = 0; i < 16u; i++)
                Query->stamp_shared[i] =
                    ((const volatile uint32_t *)stampView.data)[i];
            Query->stamp_sampled |= 1u;
        }
        if (NT_SUCCESS(AgxkmdEventMemoryPrepareFirmwareRead(
                Dev, Dev->EventMemory, &stampView)) &&
            stampView.data != NULL &&
            stampView.size >= 16u * sizeof(uint32_t)) {
            KeMemoryBarrier();
            for (i = 0; i < 16u; i++)
                Query->stamp_fw[i] =
                    ((const volatile uint32_t *)stampView.data)[i];
            Query->stamp_sampled |= 2u;
        }
    }

    Query->mailbox_state = AgxkmdDiagMailboxPendingSample(Dev);

    /*
     * Teardown/leak diagnostic (v11): snapshot how many objtable slots and
     * BO backings are still marked in-use, plus the file-close skip-path
     * counters. After a vkcube run that leaks, these show exactly which
     * resource class survives process exit -- e.g. bindings_in_use > 0 with
     * close_bindings_release_fail==1 points at AgxkmdReleaseFileBindings
     * bailing out, while queues_retained_busy > 0 points at in-flight work
     * never retired. Best-effort racy counts under the table locks; a
     * diagnostic, not an accounting primitive.
     */
    {
        uint32_t vmsInUse = 0, bosInUse = 0, queuesInUse = 0, bindingsInUse = 0;
        uint32_t boBackingInUse = 0;

        WdfSpinLockAcquire(Dev->ObjTableLock);
        for (uint32_t ii = 0; ii < AGXKMD_MAX_VMS; ii++)
            if (Dev->ObjTable.vms[ii].in_use)
                vmsInUse++;
        for (uint32_t ii = 0; ii < AGXKMD_MAX_BOS; ii++)
            if (Dev->ObjTable.bos[ii].in_use)
                bosInUse++;
        for (uint32_t ii = 0; ii < AGXKMD_MAX_QUEUES; ii++)
            if (Dev->ObjTable.queues[ii].in_use)
                queuesInUse++;
        for (uint32_t ii = 0; ii < AGXKMD_MAX_BINDINGS; ii++)
            if (Dev->ObjTable.bindings[ii].in_use)
                bindingsInUse++;
        WdfSpinLockRelease(Dev->ObjTableLock);

        status = WdfWaitLockAcquire(Dev->BoLock, NULL);
        if (NT_SUCCESS(status)) {
            for (uint32_t ii = 0; ii < AGXKMD_MAX_BOS; ii++)
                if (Dev->BoBackings[ii].InUse)
                    boBackingInUse++;
            WdfWaitLockRelease(Dev->BoLock);
        }
        Query->objtable_vm_in_use = vmsInUse;
        Query->objtable_bo_in_use = bosInUse;
        Query->objtable_queue_in_use = queuesInUse;
        Query->objtable_binding_in_use = bindingsInUse;
        Query->bo_backing_in_use = boBackingInUse;
    }
    Query->close_vms_destroyed =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseVmsDestroyed, 0, 0);
    Query->close_vms_retained =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseVmsRetained, 0, 0);
    Query->close_queues_destroyed =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseQueuesDestroyed, 0, 0);
    Query->close_queues_retained_busy =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseQueuesRetainedBusy, 0, 0);
    Query->close_bos_released =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseBosReleased, 0, 0);
    Query->close_bos_skipped_bindings =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseBosSkippedBindings, 0, 0);
    Query->close_bos_skipped_timestamp =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseBosSkippedTimestamp, 0, 0);
    Query->close_bindings_release_ok =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseBindingsReleaseOk, 0, 0);
    Query->close_bindings_release_fail =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagCloseBindingsReleaseFail, 0, 0);
    Query->rel_bind_fail_step =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagRelBindFailStep, 0, 0);
    Query->rel_bind_fail_status =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagRelBindFailStatus, 0, 0);
    Query->rel_bind_fail_vm_id =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagRelBindFailVmId, 0, 0);
    Query->rel_bind_fail_op_index =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagRelBindFailOpIndex, 0, 0);
    Query->rel_bind_fail_op_addr = (uint64_t)InterlockedCompareExchange64(
        &Dev->DiagRelBindFailOpAddr, 0, 0);
    Query->rel_bind_fail_op_range = (uint64_t)InterlockedCompareExchange64(
        &Dev->DiagRelBindFailOpRange, 0, 0);
    Query->rel_bind_fail_op_flags =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagRelBindFailOpFlags, 0, 0);
    Query->term_event_count =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagTermEventCount, 0, 0);
    Query->term_event_kind =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagTermEventKind, 0, 0);
    Query->term_event_pipe_type =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagTermEventPipeType, 0, 0);
    Query->term_event_slot =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagTermEventSlot, 0, 0);
    Query->term_event_value =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagTermEventValue, 0, 0);
    Query->term_event_observed_stamp =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagTermEventObservedStamp, 0, 0);
    Query->term_event_timeout_slot =
        (int32_t)InterlockedCompareExchange(&Dev->DiagTermEventTimeoutSlot, 0, 0);
    Query->term_event_fired_count =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagTermEventFiredCount, 0, 0);
    Query->term_event_fired_stamp0 =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagTermEventFiredStamp0, 0, 0);
    Query->term_event_recover_rc =
        (int32_t)InterlockedCompareExchange(&Dev->DiagTermEventRecoverRc, 0, 0);

    /* v15 (0.13.0.17): the queue's notifier + workqueue rings as of the fault.
     * Read the Sampled licence FIRST and only publish the rest when it is
     * non-zero, so a reader can never mistake "the capture never ran" for a
     * measured zero -- the exact confusion that made the live notifier_ and
     * wq_ fields useless after a fault (they are sampled at ioctl time, when
     * the faulting queue is already unpublished). */
    Query->term_event_queue_id = 0;
    Query->term_event_threshold = 0;
    Query->term_event_notifier_generation = 0;
    Query->term_event_notifier_cur_count = 0;
    Query->term_event_wq_sampled = 0;
    RtlZeroMemory(Query->term_event_wq_gpu_doneptr,
                  sizeof(Query->term_event_wq_gpu_doneptr));
    RtlZeroMemory(Query->term_event_wq_gpu_rptr,
                  sizeof(Query->term_event_wq_gpu_rptr));
    RtlZeroMemory(Query->term_event_wq_cpu_wptr,
                  sizeof(Query->term_event_wq_cpu_wptr));
    /* v16: the render's own publication record. Licence first; the rest is
     * ABSENT (not zero) when render_pub_sampled == 0. */
    Query->render_pub_queue_id = 0;
    Query->render_pub_pipe_mask = 0;
    Query->render_pub_doorbell_mask = 0;
    Query->render_pub_threshold = 0;
    RtlZeroMemory(Query->render_pub_end_wptr,
                  sizeof(Query->render_pub_end_wptr));
    Query->render_materialize_rc = 0;
    Query->render_materialize_site = 0;
    Query->render_materialize_pipe = 0;
    Query->render_materialize_expected = 0;
    Query->render_materialize_actual = 0;
    Query->render_ring_compose_rc = 0;
    Query->render_materialize_sampled = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagRenderMaterializeSampled, 0, 0);
    if (Query->render_materialize_sampled != 0) {
        Query->render_materialize_rc = (int32_t)InterlockedCompareExchange(
            &Dev->DiagRenderMaterializeRc, 0, 0);
        Query->render_ring_compose_rc = (int32_t)InterlockedCompareExchange(
            &Dev->DiagRenderRingComposeRc, 0, 0);
        Query->render_materialize_site = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagRenderMaterializeSite, 0, 0);
        Query->render_materialize_pipe = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagRenderMaterializePipe, 0, 0);
        Query->render_materialize_expected =
            (uint32_t)InterlockedCompareExchange(
                &Dev->DiagRenderMaterializeExpected, 0, 0);
        Query->render_materialize_actual =
            (uint32_t)InterlockedCompareExchange(
                &Dev->DiagRenderMaterializeActual, 0, 0);
    }
    Query->render_submit_reached = 0;
    Query->render_submit_stage = 0;
    Query->render_publish_guard = 0;
    Query->render_publish_step = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagRenderPublishStep, 0, 0);
    Query->render_publish_guard_sampled = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagRenderPublishGuardSampled, 0, 0);
    if (Query->render_publish_guard_sampled != 0)
        Query->render_publish_guard = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagRenderPublishGuard, 0, 0);
    Query->render_submit_status = 0;
    Query->render_submit_stage_status = 0;
    Query->render_submit_op_acquire_status = 0;
    Query->render_submit_sampled = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagRenderSubmitSampled, 0, 0);
    if (Query->render_submit_sampled != 0) {
        Query->render_submit_reached = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagRenderSubmitReached, 0, 0);
        Query->render_submit_stage = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagRenderSubmitStage, 0, 0);
        Query->render_submit_status = (int32_t)InterlockedCompareExchange(
            &Dev->DiagRenderSubmitStatus, 0, 0);
        Query->render_submit_stage_status =
            (int32_t)InterlockedCompareExchange(
                &Dev->DiagRenderSubmitStageStatus, 0, 0);
        Query->render_submit_op_acquire_status =
            (int32_t)InterlockedCompareExchange(
                &Dev->DiagRenderSubmitOpAcquireStatus, 0, 0);
    }
    Query->render_pub_stage = 0;
    Query->render_pub_status = 0;
    Query->render_pub_stage = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagRenderPubStage, 0, 0);
    Query->render_pub_sampled = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagRenderPubSampled, 0, 0);
    if (Query->render_pub_sampled != 0) {
        uint32_t rp;

        Query->render_pub_queue_id = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagRenderPubQueueId, 0, 0);
        Query->render_pub_pipe_mask = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagRenderPubPipeMask, 0, 0);
        Query->render_pub_doorbell_mask = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagRenderPubDoorbellMask, 0, 0);
        Query->render_pub_threshold = (uint64_t)InterlockedCompareExchange64(
            &Dev->DiagRenderPubThreshold, 0, 0);
        for (rp = 0; rp < 3u; rp++)
            Query->render_pub_end_wptr[rp] =
                (uint32_t)InterlockedCompareExchange(
                    &Dev->DiagRenderPubEndWptr[rp], 0, 0);
        Query->render_pub_status = (int32_t)InterlockedCompareExchange(
            &Dev->DiagRenderPubStatus, 0, 0);
    }
    Query->term_event_queue_sampled = (uint32_t)InterlockedCompareExchange(
        &Dev->DiagTermEventQueueSampled, 0, 0);
    if (Query->term_event_queue_sampled != 0) {
        uint32_t pipe;

        Query->term_event_queue_id = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagTermEventQueueId, 0, 0);
        Query->term_event_threshold = (uint64_t)InterlockedCompareExchange64(
            &Dev->DiagTermEventThreshold, 0, 0);
        Query->term_event_notifier_generation =
            (uint32_t)InterlockedCompareExchange(
                &Dev->DiagTermEventNotifierGeneration, 0, 0);
        Query->term_event_notifier_cur_count =
            (uint32_t)InterlockedCompareExchange(
                &Dev->DiagTermEventNotifierCurCount, 0, 0);
        Query->term_event_wq_sampled = (uint32_t)InterlockedCompareExchange(
            &Dev->DiagTermEventWqSampled, 0, 0);
        for (pipe = 0; pipe < 3u; pipe++) {
            Query->term_event_wq_gpu_doneptr[pipe] =
                (uint32_t)InterlockedCompareExchange(
                    &Dev->DiagTermEventWqGpuDoneptr[pipe], 0, 0);
            Query->term_event_wq_gpu_rptr[pipe] =
                (uint32_t)InterlockedCompareExchange(
                    &Dev->DiagTermEventWqGpuRptr[pipe], 0, 0);
            Query->term_event_wq_cpu_wptr[pipe] =
                (uint32_t)InterlockedCompareExchange(
                    &Dev->DiagTermEventWqCpuWptr[pipe], 0, 0);
        }
    }

    /* v24: release-safe LIVE read of the last render queue's persistent TVB
     * Buffer. This is intentionally independent of LIVE_SAMPLING: the queue
     * runtime is protected by QueueLock and no user mapping is dereferenced.
     * METHOD_BUFFERED aliases caller input and output, so clear every field
     * the helper may publish before attempting the best-effort sample. */
    Query->live_buf_sampled = 0;
    Query->live_buf_queue_id = 0;
    Query->live_buf_gpu_counter = 0;
    Query->live_buf_last_id = 0;
    Query->live_buf_cur_id = 0;
    Query->live_buf_gpu_counter2 = 0;
    Query->live_buf_page_count = 0;
    Query->live_buf_block_count = 0;
    Query->live_buf_last_page = 0;
    Query->live_buf_gpu_page_ptr1 = 0;
    Query->live_buf_gpu_page_ptr2 = 0;
    Query->live_buf_ctl_total = 0;
    Query->live_buf_ctl_wptr = 0;
    Query->live_buf_ctl_unk = 0;
    Query->live_buf_stats_max_pages = 0;
    Query->live_buf_stats_max_b = 0;
    Query->live_buf_stats_overflow = 0;
    Query->live_buf_stats_gpu_c = 0;
    Query->live_buf_stats_reset = 0;
    RtlZeroMemory(Query->live_bm_va, sizeof(Query->live_bm_va));
    Query->live_qi_sampled = 0;
    RtlZeroMemory(Query->live_qi_words, sizeof(Query->live_qi_words));
    RtlZeroMemory(Query->live_ring_words, sizeof(Query->live_ring_words));
    (VOID)AgxkmdDiagSampleQueueMemory(Dev, Query);

    /* Intentional live-process-only UAT/BO capture. */
    if (AGXKMD_QUERY_LIVE_SAMPLING) {
        uint32_t liveQueueId = Dev->DiagLastRender.QueueId;

        if (liveQueueId >= 1u && liveQueueId <= AGXKMD_MAX_QUEUES) {
            /* The render's VDM control stream, translated and dumped in the
             * render queue's own VM. */
            {
                struct agxkmd_queue renderQueue;
                uint64_t vdmVa = Dev->DiagLastRender.VdmCtrlStreamBase;

                if (vdmVa != 0 &&
                    AgxkmdObjQueueLookup(Dev, liveQueueId, &renderQueue) ==
                        AGXKMD_OK &&
                    renderQueue.vm_id >= 1u &&
                    renderQueue.vm_id <= AGXKMD_MAX_VMS) {
                    Query->live_vdm_va = vdmVa;
                    Query->live_vdm_vm_id = renderQueue.vm_id;
                    Query->live_vdm_dump_status = AGXKMD_DIAG_CDM_NOT_ATTEMPTED;
                    if (NT_SUCCESS(WdfWaitLockAcquire(Dev->UatLock, NULL))) {
                        PAGXKMD_UAT_CONTEXT vdmCtx =
                            &Dev->UatContexts[renderQueue.vm_id - 1u];

                        if (vdmCtx->InUse) {
                            if (AgxkmdUatDiagTranslateLocked(
                                    vdmCtx, renderQueue.vm_id, vdmVa,
                                    &Query->live_vdm_pa,
                                    &Query->live_vdm_walk_status))
                                Query->live_vdm_mapped = 1u;
                            /* The RENDER queue's own USC base. Compute
                             * exonerates only the compute queue's -- they are
                             * different queues, so this has never been
                             * checked. A USC base that does not resolve is a
                             * vertex shader executing from nowhere: it runs,
                             * stores nothing, and never faults. */
                            if (Dev->DiagLastRender.UscExecBase != 0) {
                                Query->live_usc_va =
                                    Dev->DiagLastRender.UscExecBase;
                                if (AgxkmdUatDiagTranslateLocked(
                                        vdmCtx, renderQueue.vm_id,
                                        Query->live_usc_va,
                                        &Query->live_usc_pa,
                                        &Query->live_usc_walk_status))
                                    Query->live_usc_mapped = 1u;
                            }
                            if (Dev->KernelUatContext.InUse) {
                                static const uint64_t bmctlVa[2] = {
                                    NTASI_AGX_INITDATA_BUFFER_MGR_LOW,
                                    NTASI_AGX_INITDATA_BUFFER_MGR_HIGH
                                };
                                for (uint32_t t = 0; t < 2u; t++) {
                                    if (AgxkmdUatDiagTranslateLocked(
                                            &Dev->KernelUatContext, 0,
                                            bmctlVa[t],
                                            &Query->live_bmctl_pa[t],
                                            &Query->live_bmctl_walk[t]))
                                        Query->live_bmctl_mapped |= 1u << t;
                                }
                            }
                            for (uint32_t t = 0; t < 3u; t++) {
                                if (Query->live_bm_va[t] == 0)
                                    continue;
                                if (AgxkmdUatDiagTranslateLocked(
                                        vdmCtx, renderQueue.vm_id,
                                        Query->live_bm_va[t],
                                        &Query->live_bm_pa[t],
                                        &Query->live_bm_walk_status[t]))
                                    Query->live_bm_mapped |= 1u << t;
                            }
                            /* Same walk for the six vertex-only buffers. */
                            for (uint32_t t = 0; t < 8u; t++) {
                                uint64_t tva = Dev->DiagLastRender.TvbDva[t];

                                Query->live_tvb_va[t] = tva;
                                if (tva == 0)
                                    continue;
                                if (AgxkmdUatDiagTranslateLocked(
                                        vdmCtx, renderQueue.vm_id, tva,
                                        &Query->live_tvb_pa[t],
                                        &Query->live_tvb_walk_status[t]))
                                    Query->live_tvb_mapped |= 1u << t;
                            }
                        }
                        WdfWaitLockRelease(Dev->UatLock);
                    }
                    /* Read through the OWNER BO's user mapping, never through
                     * a fresh physical alias: mapping a page whose real
                     * attribute is write-combine or device has bugchecked this
                     * machine twice (see AgxkmdDiagReadPhysical). Attribute the
                     * VA to its binding first so the read has a real handle. */
                    if (Query->live_vdm_mapped != 0) {
                        struct agxkmd_binding *vdmSnap;
                        uint32_t vdmCount = 0;

                        Query->live_vdm_dump_status =
                            AGXKMD_DIAG_CDM_ATTR_UNKNOWN;
                        vdmSnap = (struct agxkmd_binding *)ExAllocatePool2(
                            POOL_FLAG_PAGED,
                            (SIZE_T)AGXKMD_MAX_BINDINGS * sizeof(*vdmSnap),
                            AGXKMD_UAT_JOURNAL_POOL_TAG);
                        if (vdmSnap != NULL) {
                            if (AgxkmdObjBindingSnapshotVm(
                                    Dev, renderQueue.vm_id, vdmSnap,
                                    AGXKMD_MAX_BINDINGS, &vdmCount) ==
                                AGXKMD_OK) {
                                for (uint32_t b = 0; b < vdmCount; b++) {
                                    uint64_t within;

                                    if (vdmVa < vdmSnap[b].addr ||
                                        vdmVa >= vdmSnap[b].addr +
                                                     vdmSnap[b].range)
                                        continue;
                                    within = vdmVa - vdmSnap[b].addr;
                                    if ((vdmSnap[b].flags &
                                         NTASI_KMD_UAPI_BIND_SINGLE_PAGE) != 0)
                                        within &=
                                            NTASI_AGX_UAT_PAGE_SIZE - 1u;
                                    if (vdmSnap[b].offset >
                                        UINT64_MAX - within)
                                        break;
                                    Query->live_vdm_bo_handle =
                                        vdmSnap[b].bo_handle;
                                    Query->live_vdm_dump_status =
                                        AgxkmdDiagReadBoUserMapping(
                                            Dev, vdmSnap[b].bo_handle,
                                            vdmSnap[b].offset + within,
                                            Query->live_vdm_dump,
                                            sizeof(Query->live_vdm_dump),
                                            &Query->live_vdm_dump_bytes);
                                    break;
                                }
                            }
                            ExFreePool(vdmSnap);
                        }
                    } else {
                        Query->live_vdm_dump_status =
                            AGXKMD_DIAG_CDM_UNTRANSLATED;
                    }

                    /* Resolve the vertex PIPELINE the stream actually names.
                     * usc_exec_base itself is only a window base -- it walks
                     * to nothing on the compute queue too, and compute passes,
                     * so its failure to translate means nothing. The address
                     * that matters is usc_exec_base + the 32-bit pipeline
                     * pointer inside the VDM State Update block. If THAT is
                     * unmapped the TA fetches a shader from nowhere: it runs,
                     * stores nothing, allocates no TVB page and never faults.
                     *
                     * Layout per Mesa genxml cmdbuf.xml: block type is bits
                     * 29-31; "VDM State" is a 4-byte header whose bits 0/1/2
                     * say whether Restart Index, Vertex Shader Word 0 and
                     * Vertex Shader Word 1 follow, each 4 bytes, in order.
                     * Word 1 holds the pipeline at bits 6-31, shr(6). */
                    if (Query->live_vdm_dump_status == AGXKMD_DIAG_CDM_OK) {
                        uint32_t words = Query->live_vdm_dump_bytes / 4u;

                        if (words > 64u)
                            words = 64u;
                        for (uint32_t w = 0; w < words; w++) {
                            uint32_t hdr = Query->live_vdm_dump[w];
                            uint32_t at;

                            if ((hdr >> 29) != 2u) /* VDM State Update */
                                continue;
                            if ((hdr & (1u << 2)) == 0) /* no VS word 1 */
                                continue;
                            at = w + 1u;
                            if ((hdr & (1u << 0)) != 0) /* restart index */
                                at++;
                            if ((hdr & (1u << 1)) != 0) /* VS word 0 */
                                at++;
                            if (at >= words)
                                break;
                            /* The PPP State Update blocks this same stream
                             * names. They live ~0x10000 above the stream, i.e.
                             * a different page and possibly a different BO, so
                             * "the stream is mapped" says nothing about them.
                             * Block type 0: word 0 holds pointer_hi in bits
                             * 0-7 and size(words) in bits 8-15; word 1 is
                             * pointer_lo. */
                            {
                                uint32_t found = 0;

                                for (uint32_t q = 0;
                                     q + 1u < words && found < 4u; q++) {
                                    uint32_t h = Query->live_vdm_dump[q];

                                    if ((h >> 29) != 0u || (h & 0xffu) == 0)
                                        continue;
                                    Query->live_ppp_va[found] =
                                        ((uint64_t)(h & 0xffu) << 32) |
                                        Query->live_vdm_dump[q + 1u];
                                    Query->live_ppp_words[found] =
                                        (h >> 8) & 0xffu;
                                    found++;
                                    q++;
                                }
                                Query->live_ppp_count = found;
                            }
                            Query->live_pipeline_offset =
                                Query->live_vdm_dump[at] & ~0x3fu;
                            Query->live_pipeline_va =
                                Dev->DiagLastRender.UscExecBase +
                                Query->live_pipeline_offset;
                            if (NT_SUCCESS(
                                    WdfWaitLockAcquire(Dev->UatLock, NULL))) {
                                PAGXKMD_UAT_CONTEXT pctx =
                                    &Dev->UatContexts[renderQueue.vm_id - 1u];

                                if (pctx->InUse) {
                                    if (AgxkmdUatDiagTranslateLocked(
                                            pctx, renderQueue.vm_id,
                                            Query->live_pipeline_va,
                                            &Query->live_pipeline_pa,
                                            &Query->live_pipeline_walk_status))
                                        Query->live_pipeline_mapped = 1u;
                                    for (uint32_t q = 0;
                                         q < Query->live_ppp_count &&
                                         q < 4u; q++) {
                                        if (AgxkmdUatDiagTranslateLocked(
                                                pctx, renderQueue.vm_id,
                                                Query->live_ppp_va[q],
                                                &Query->live_ppp_pa[q],
                                                &Query->live_ppp_walk_status[q]))
                                            Query->live_ppp_mapped |= 1u << q;
                                    }
                                }
                                WdfWaitLockRelease(Dev->UatLock);
                            }
                            break;
                        }
                    }
                }
            }
        }
    }

    if (Dev->DiagLastRender.TileInfoValid != 0) {
        const struct ntasi_agx_g14x_render_tile_info *ti =
            &Dev->DiagLastRender.TileInfo;

        Query->live_ti_tiles_x = ti->tiles_x;
        Query->live_ti_tiles_y = ti->tiles_y;
        Query->live_ti_tiles_per_mtile_x = ti->tiles_per_mtile_x;
        Query->live_ti_tiles_per_mtile_y = ti->tiles_per_mtile_y;
        Query->live_ti_rgn_size = ti->rgn_size;
        Query->live_ti_tpc_stride = ti->tpc_stride;
        Query->live_ti_utile_config = ti->utile_config;
        Query->live_ti_te_screen = ti->te_screen;
        Query->live_ti_te_mtile1 = ti->te_mtile1;
        Query->live_ti_te_mtile2 = ti->te_mtile2;
        Query->live_ti_target_max = ti->target_max;
        Query->live_ti_tiling_control = ti->tiling_control;
        Query->live_ti_min_tvb_blocks = ti->min_tvb_blocks;
        Query->live_ti_meta1_blocks = ti->meta1_blocks;
        Query->live_ti_tilemap_size = ti->tilemap_size;
        Query->live_ti_tpc_size = ti->tpc_size;
        Query->live_ti_ppp_ctrl = ti->ppp_ctrl;
        Query->live_ti_utile_w = Dev->DiagLastRender.UtileW;
        Query->live_ti_utile_h = Dev->DiagLastRender.UtileH;
        Query->live_ti_valid = 1u;
    }
    Query->live_num_clusters_total =
        Dev->MeasuredParamsValid ? Dev->MeasuredParams.num_clusters_total : 0u;
    Query->live_render_clustering = Dev->DiagLastRender.Clustering;

    /* v27: globals sanity + fault mode. fault_control sits at 0x15820 and
     * do_init at 0x15824 in RegionC for G14X/V13.5 (computed from m1n1's
     * python constructs by poke-and-diff). Reading them back from the LIVE
     * blob is a direct test for offset drift in the rust generator: expected
     * 0xb (or 0 when AGXKMD_DEBUG_HARD_FAULTS repatched it) and 1. */
    if (Dev->InitdataGraphReady &&
        Dev->InitdataAllocationCount > NTASI_AGX_INITDATA_ALLOC_GLOBALS) {
        PAGXKMD_INITDATA_ALLOCATION gl =
            &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_GLOBALS];

        if (gl->PrimaryMapped && gl->Backing.CpuAddress != NULL &&
            gl->Backing.Size >= 0x15828u) {
            Query->live_globals_fault_control = *(volatile uint32_t *)(
                (uint8_t *)gl->Backing.CpuAddress + 0x15820u);
            Query->live_globals_do_init = *(volatile uint32_t *)(
                (uint8_t *)gl->Backing.CpuAddress + 0x15824u);
            Query->live_globals_sampled = 1u;
        }
    }

    /* v27: buffer_mgr_ctl CONTENT. The firmware arms an entry per buffer
     * slot when InitBuffer executes; all-zero after cur_id moved means the
     * arm never completed -- the exact wedge point. FW_SHARED, CPU-readable
     * through the initdata backing. */
    if (Dev->InitdataGraphReady &&
        Dev->InitdataAllocationCount > NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR) {
        PAGXKMD_INITDATA_ALLOCATION bm =
            &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_BUFFER_MGR];

        if (bm->PrimaryMapped && bm->Backing.CpuAddress != NULL &&
            bm->Backing.Size >= 0x40u) {
            KeMemoryBarrier();
            for (uint32_t w = 0; w < 16u; w++)
                Query->live_bmctl_words[w] =
                    *((volatile uint32_t *)bm->Backing.CpuAddress + w);
            Query->live_bmctl_words_sampled = 1u;
        }
    }

    Query->term_fault_info = (uint64_t)InterlockedCompareExchange64(
        &Dev->DiagTermFaultInfo, 0, 0);
    Query->term_fault_addr = (uint64_t)InterlockedCompareExchange64(
        &Dev->DiagTermFaultAddr, 0, 0);

    /* v27: LIVE G14X fault registers. The firmware HALTS on the present
     * copy; these name the fault it halted on.
     *
     * GATED ON FirmwareBooted: this is MMIO, and reading SGX after the
     * device idles/power-gates bus-faults inside the ioctl -- measured as a
     * SYSTEM_SERVICE_EXCEPTION 0x3B bugcheck when the query ran after a test
     * exited and the GPU had been torn down. The sticky term_fault_* capture
     * in the completion path is the reliable copy; this live read is
     * opportunistic only. */
    if (Dev->FirmwareBooted &&
        Dev->SgxBase != NULL && Dev->SgxLength >= 0xd8d0u) {
        Query->live_fault_info = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)(Dev->SgxBase + 0xd8c0u));
        Query->live_fault_addr = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)(Dev->SgxBase + 0xd8c8u));
    }

    /* v25: LIVE firmware status. The TA stall produces no event, no fault and
     * no timeout, so the one remaining question the driver can still ask is
     * whether the firmware itself is HALTED or merely waiting. Asahi reads
     * exactly these two words when a job stops making progress
     * (gpu.rs:1060-1069). Read straight from the published initdata graph. */
    if (Dev->InitdataGraphReady && Dev->InitdataPublishedToFirmware &&
        Dev->InitdataAllocationCount > NTASI_AGX_INITDATA_ALLOC_FW_STATUS) {
        PAGXKMD_INITDATA_ALLOCATION rec =
            &Dev->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_FW_STATUS];

        if (rec->PrimaryMapped && rec->Backing.CpuAddress != NULL &&
            rec->Backing.Size >=
                sizeof(struct ntasi_agx_initdata_fw_status)) {
            volatile struct ntasi_agx_initdata_fw_status *fs =
                (volatile struct ntasi_agx_initdata_fw_status *)
                    rec->Backing.CpuAddress;

            KeMemoryBarrier();
            Query->live_fw_halt_count = fs->halt_count;
            Query->live_fw_halted = fs->halted;
            Query->live_fw_resume = fs->resume;
            Query->live_fw_unk_ctr = fs->unk_ctr;
            Query->live_fw_unk40 = fs->unk_40;
            Query->live_fw_status_valid = 1u;
        }
    }

    /* v14 (0.13.0.15): sticky most-recent RENDER submit. DiagLastSubmit is
     * clobbered by the compute copy that follows a render, so the render
     * payload that faults the firmware is captured separately. The counts are
     * monotonic; last_render_* are gated by the Generation fence (0 = none). */
    Query->render_submit_count =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagRenderSubmitCount, 0, 0);
    Query->compute_submit_count =
        (uint32_t)InterlockedCompareExchange(&Dev->DiagComputeSubmitCount, 0, 0);
    {
        uint32_t gen = Dev->DiagLastRender.Generation;
        /* Re-read under the fence: if Generation changed while we copied, the
         * fields may be torn, so retry until stable. Generation only advances. */
        for (;;) {
            uint32_t gen2;
            Query->last_render_generation = gen;
            Query->last_render_pipe_mask = Dev->DiagLastRender.PipeMask;
            for (i = 0; i < 3u; i++) {
                Query->last_render_event_slot[i] =
                    Dev->DiagLastRender.EventSlot[i];
                Query->last_render_start_stamp[i] =
                    Dev->DiagLastRender.StartStamp[i];
                Query->last_render_target_stamp[i] =
                    Dev->DiagLastRender.TargetStamp[i];
            }
            Query->last_render_vdm_ctrl_stream_base =
                Dev->DiagLastRender.VdmCtrlStreamBase;
            Query->last_render_vertex_helper_binary =
                Dev->DiagLastRender.VertexHelperBinary;
            Query->last_render_vertex_helper_cfg =
                Dev->DiagLastRender.VertexHelperCfg;
            Query->last_render_vertex_helper_data =
                Dev->DiagLastRender.VertexHelperData;
            Query->last_render_fragment_helper_binary =
                Dev->DiagLastRender.FragmentHelperBinary;
            Query->last_render_fragment_helper_cfg =
                Dev->DiagLastRender.FragmentHelperCfg;
            Query->last_render_fragment_helper_data =
                Dev->DiagLastRender.FragmentHelperData;
            Query->last_render_bg_usc = Dev->DiagLastRender.BgUsc;
            Query->last_render_bg_rsrc_spec = Dev->DiagLastRender.BgRsrcSpec;
            Query->last_render_eot_usc = Dev->DiagLastRender.EotUsc;
            Query->last_render_eot_rsrc_spec = Dev->DiagLastRender.EotRsrcSpec;
            Query->last_render_partial_bg_usc = Dev->DiagLastRender.PartialBgUsc;
            Query->last_render_partial_bg_rsrc_spec =
                Dev->DiagLastRender.PartialBgRsrcSpec;
            Query->last_render_partial_eot_usc =
                Dev->DiagLastRender.PartialEotUsc;
            Query->last_render_partial_eot_rsrc_spec =
                Dev->DiagLastRender.PartialEotRsrcSpec;
            Query->last_render_depth_base = Dev->DiagLastRender.DepthBase;
            Query->last_render_depth_stride = Dev->DiagLastRender.DepthStride;
            Query->last_render_stencil_base = Dev->DiagLastRender.StencilBase;
            Query->last_render_stencil_stride =
                Dev->DiagLastRender.StencilStride;
            Query->last_render_zls_ctrl = Dev->DiagLastRender.ZlsCtrl;
            Query->last_render_isp_zls_pixels = Dev->DiagLastRender.IspZlsPixels;
            Query->last_render_width_px = Dev->DiagLastRender.WidthPx;
            Query->last_render_height_px = Dev->DiagLastRender.HeightPx;
            Query->last_render_layers = Dev->DiagLastRender.Layers;
            Query->last_render_samples = Dev->DiagLastRender.Samples;
            Query->last_render_sample_size_b = Dev->DiagLastRender.SampleSizeB;
            Query->last_render_usc_exec_base = Dev->DiagLastRender.UscExecBase;
            Query->last_render_tvb_block_count =
                Dev->DiagLastRender.TvbBlockCount;
            Query->last_render_queue_id =
                Dev->DiagLastRender.QueueId;
            gen2 = Dev->DiagLastRender.Generation;
            if (gen2 == gen)
                break;
            gen = gen2;
        }
    }

    /* Written LAST of this block: a partially written block must never be
     * readable as a complete one. */
    Query->counters_version = AGXKMD_DIAG_COUNTERS_VERSION;

    status = WdfWaitLockAcquire(Dev->QueueLock, NULL);
    if (!NT_SUCCESS(status))
        return status;

    if (Dev->DiagLastSubmit.Generation == 0) {
        WdfWaitLockRelease(Dev->QueueLock);
        return STATUS_SUCCESS; /* nothing submitted yet; flags stay 0 */
    }
    if (Query->queue_id != 0 &&
        Query->queue_id != Dev->DiagLastSubmit.QueueId) {
        WdfWaitLockRelease(Dev->QueueLock);
        return STATUS_NOT_FOUND;
    }

    Query->flags |= AGXKMD_DIAG_S_VALID;
    Query->generation = Dev->DiagLastSubmit.Generation;
    Query->captured_queue_id = Dev->DiagLastSubmit.QueueId;
    Query->vm_slot = Dev->DiagLastSubmit.VmSlot;
    Query->cmdbuf_size = Dev->DiagLastSubmit.CmdbufSize;
    Query->usc_exec_base = Dev->DiagLastSubmit.UscExecBase;
    Query->hardware_command_count = Dev->DiagLastSubmit.HardwareCommandCount;
    for (i = 0; i < 3u; i++) {
        Query->command_count[i] = Dev->DiagLastSubmit.CommandCount[i];
        Query->event_count[i] = Dev->DiagLastSubmit.EventCount[i];
    }
    if (Dev->DiagLastSubmit.HasCompute) {
        Query->flags |= AGXKMD_DIAG_S_HAS_COMPUTE;
        Query->compute_flags = Dev->DiagLastSubmit.ComputeFlags;
        Query->cdm_ctrl_stream_base = Dev->DiagLastSubmit.CdmCtrlStreamBase;
        Query->cdm_ctrl_stream_end = Dev->DiagLastSubmit.CdmCtrlStreamEnd;
        Query->sampler_heap = Dev->DiagLastSubmit.SamplerHeap;
        Query->helper_data = Dev->DiagLastSubmit.HelperData;
        Query->helper_binary = Dev->DiagLastSubmit.HelperBinary;
        Query->helper_cfg = Dev->DiagLastSubmit.HelperCfg;
    }
    /* v5: the reservation facts recorded with this capture, and the live
     * queue-memory progress probe. QueueLock (held here) is what keeps the
     * queue-memory runtime alive across the sample. */
    Query->last_submit_pipe_mask = Dev->DiagLastSubmit.PipeMask;
    Query->last_submit_notification_count =
        Dev->DiagLastSubmit.NotificationCount;
    for (i = 0; i < 3u; i++) {
        Query->last_submit_event_slot[i] = Dev->DiagLastSubmit.EventSlot[i];
        Query->last_submit_start_stamp[i] = Dev->DiagLastSubmit.StartStamp[i];
        Query->last_submit_target_stamp[i] =
            Dev->DiagLastSubmit.TargetStamp[i];
    }
    /* v6 submit fate: valid only when FateFence matches the Prepare-record
     * Generation, i.e. the fate belongs to the same submission described
     * above. A mismatch means no submission completed or a newer submit
     * overwrote the record; either way fate is NOT SAMPLED, never "reached
     * zero" -- the project rule that a telemetry field must say "not taken." */
    if (Dev->DiagLastSubmit.FateFence == Dev->DiagLastSubmit.Generation &&
        Dev->DiagLastSubmit.Generation != 0) {
        Query->last_submit_fate_sampled = 1;
        Query->last_submit_reached = Dev->DiagLastSubmit.Reached;
        Query->last_submit_final_status = Dev->DiagLastSubmit.FinalStatus;
        Query->last_submit_op_acquire_status =
            Dev->DiagLastSubmit.OpAcquireStatus;
        Query->last_submit_stage_status = Dev->DiagLastSubmit.StageStatus;
        Query->last_submit_threshold_status =
            Dev->DiagLastSubmit.ThresholdStatus;
        Query->last_submit_threshold_raise_rc =
            Dev->DiagLastSubmit.ThresholdRaiseRc;
        Query->last_submit_transport_status =
            Dev->DiagLastSubmit.TransportStatus;
        Query->last_submit_doorbell_sent_mask =
            Dev->DiagLastSubmit.DoorbellSentMask;
    }
    /* v7: the materialize refusal. Gated on the same Generation fence as the
     * fate block -- these operands were captured during the very Materialize
     * call that bumped Generation, so they belong to the submission the fate
     * block describes. Its own sampled flag keeps rc == 0 readable as "the
     * core returned OK", distinct from "materialize never ran". */
    if (Dev->DiagLastSubmit.MaterializeRcSampled != 0 &&
        Dev->DiagLastSubmit.Generation != 0) {
        Query->materialize_rc_sampled = 1;
        Query->materialize_rc = Dev->DiagLastSubmit.MaterializeRc;
        Query->materialize_vm_slot = Dev->DiagLastSubmit.MaterializeVmSlot;
        Query->materialize_tvb_block_count =
            Dev->DiagLastSubmit.MaterializeTvbBlockCount;
        Query->materialize_notifier_dva =
            Dev->DiagLastSubmit.MaterializeNotifierDva;
        Query->materialize_usc_exec_base =
            Dev->DiagLastSubmit.MaterializeUscExecBase;
        Query->materialize_counter_base =
            Dev->DiagLastSubmit.MaterializeCounterBase;
        for (i = 0; i < 3u; i++) {
            Query->materialize_queue_info_dva[i] =
                Dev->DiagLastSubmit.MaterializeQueueInfoDva[i];
            Query->materialize_stats_dva[i] =
                Dev->DiagLastSubmit.MaterializeStatsDva[i];
            Query->materialize_plan_command_count[i] =
                Dev->DiagLastSubmit.MaterializePlanCommandCount[i];
            Query->materialize_res_command_count[i] =
                Dev->DiagLastSubmit.MaterializeResCommandCount[i];
            Query->materialize_plan_event_count[i] =
                Dev->DiagLastSubmit.MaterializePlanEventCount[i];
            Query->materialize_res_event_count[i] =
                Dev->DiagLastSubmit.MaterializeResEventCount[i];
            Query->materialize_res_event_slot[i] =
                Dev->DiagLastSubmit.MaterializeResEventSlot[i];
        }
        Query->materialize_plan_pipe_mask =
            Dev->DiagLastSubmit.MaterializePlanPipeMask;
        Query->materialize_res_pipe_mask =
            Dev->DiagLastSubmit.MaterializeResPipeMask;
        Query->materialize_memory_command_count =
            Dev->DiagLastSubmit.MaterializeMemoryCommandCount;
        Query->materialize_bindings_command_count =
            Dev->DiagLastSubmit.MaterializeBindingsCommandCount;
        Query->materialize_hw_command_count =
            Dev->DiagLastSubmit.MaterializeHwCommandCount;
    }
    if (Query->captured_queue_id >= 1u &&
        Query->captured_queue_id <= AGXKMD_MAX_QUEUES &&
        Dev->QueueMemory[Query->captured_queue_id - 1u] != NULL) {
        AGXKMD_QUEUE_MEMORY_DIAG_SAMPLE sample;

        if (NT_SUCCESS(AgxkmdQueueMemoryDiagSample(
                Dev, Dev->QueueMemory[Query->captured_queue_id - 1u],
                &sample))) {
            Query->wq_sampled = sample.WqSampled;
            for (i = 0; i < 3u; i++) {
                Query->wq_gpu_doneptr[i] = sample.WqGpuDoneptr[i];
                Query->wq_gpu_rptr[i] = sample.WqGpuRptr[i];
                Query->wq_cpu_wptr[i] = sample.WqCpuWptr[i];
            }
            Query->notifier_sampled = sample.NotifierSampled;
            Query->notifier_queue_id = Query->captured_queue_id;
            Query->notifier_threshold = sample.Threshold;
            Query->notifier_generation = sample.NotifierGeneration;
            Query->notifier_cur_count = sample.NotifierCurCount;
        }
    }
    WdfWaitLockRelease(Dev->QueueLock);

    /* The queue's VM from the portable object table -- an independent record
     * written at QUEUE_CREATE, so this comparison can actually fail. */
    if (AgxkmdObjQueueLookup(Dev, Query->captured_queue_id, &queue) ==
        AGXKMD_OK) {
        Query->queue_vm_id = queue.vm_id;
        if (queue.vm_id == Query->vm_slot)
            Query->flags |= AGXKMD_DIAG_S_QUEUE_VM_MATCH;
    }

    /* Translate the dispatch's addresses in the VM the command names. A USC
     * base that does not resolve is a shader executing from nowhere: it runs,
     * stores nothing, and never faults.
     *
     * Gated: this walks live page tables and then dumps physical/user pages,
     * which is precisely what faults once a GPU fault has torn the mappings
     * down. See AGXKMD_QUERY_MEMORY_DUMPS. */
    if (!AGXKMD_QUERY_BO_DUMPS)
        return STATUS_SUCCESS;
    vmId = Query->vm_slot;
    if (vmId == 0 || vmId > AGXKMD_MAX_VMS)
        return STATUS_SUCCESS;

    status = WdfWaitLockAcquire(Dev->UatLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    {
        PAGXKMD_UAT_CONTEXT context = &Dev->UatContexts[vmId - 1u];
        if (context->InUse) {
            if (AgxkmdUatDiagTranslateLocked(context, vmId,
                                             Query->usc_exec_base,
                                             &Query->usc_exec_base_pa,
                                             &Query->usc_walk_status))
                Query->flags |= AGXKMD_DIAG_S_USC_MAPPED;
            if (AgxkmdUatDiagTranslateLocked(context, vmId,
                                             Query->cdm_ctrl_stream_base,
                                             &Query->cdm_ctrl_stream_base_pa,
                                             &Query->cdm_walk_status))
                Query->flags |= AGXKMD_DIAG_S_CDM_MAPPED;
            if (Query->probe_va != 0) {
                int32_t probeWalk = 0;
                if (!AgxkmdUatDiagTranslateLocked(context, vmId,
                                                  Query->probe_va,
                                                  &Query->probe_pa,
                                                  &probeWalk))
                    Query->probe_dump_status = AGXKMD_DIAG_CDM_UNTRANSLATED;
            }
        }
    }
    WdfWaitLockRelease(Dev->UatLock);

    /*
     * THE MEANINGFUL USC CHECK. usc_exec_base is a register value the GPU
     * never fetches -- shaders are addressed as 32-bit offsets from it -- so
     * whether the base page itself is mapped says nothing. What matters is
     * whether the shaders it addresses live inside the carveout at all.
     *
     * Scan this VM's bindings for any that fall within
     * [usc_exec_base, usc_exec_base + 4 GiB) and report their extent. Zero
     * bindings in the window means every USC address on this queue resolves
     * outside every mapping.
     */
    if (Query->usc_exec_base != 0) {
        struct agxkmd_binding *snapshot;
        uint32_t count = 0;

        snapshot = (struct agxkmd_binding *)ExAllocatePool2(
            POOL_FLAG_PAGED,
            (SIZE_T)AGXKMD_MAX_BINDINGS * sizeof(*snapshot),
            AGXKMD_UAT_JOURNAL_POOL_TAG);
        if (snapshot != NULL) {
            if (AgxkmdObjBindingSnapshotVm(Dev, vmId, snapshot,
                                            AGXKMD_MAX_BINDINGS, &count) ==
                AGXKMD_OK) {
                const uint64_t windowStart = Query->usc_exec_base;
                const uint64_t windowEnd =
                    Query->usc_exec_base + 0x100000000ull;
                for (uint32_t j = 0; j < count; j++) {
                    uint64_t start = snapshot[j].addr;
                    uint64_t end = start + snapshot[j].range;
                    if (end <= windowStart || start >= windowEnd)
                        continue;
                    if (Query->usc_window_bindings == 0 ||
                        start < Query->usc_window_lowest_va)
                        Query->usc_window_lowest_va = start;
                    if (end > Query->usc_window_highest_end)
                        Query->usc_window_highest_end = end;
                    Query->usc_window_bindings++;
                }
                if (Query->usc_window_bindings != 0)
                    Query->flags |= AGXKMD_DIAG_S_USC_WINDOW_OK;

                /* Attribute the CDM stream to its BO, so the dump below can
                 * be correlated with the BO log. */
                for (uint32_t j = 0; j < count; j++) {
                    if (Query->cdm_ctrl_stream_base >= snapshot[j].addr &&
                        Query->cdm_ctrl_stream_base <
                            snapshot[j].addr + snapshot[j].range) {
                        uint64_t within = Query->cdm_ctrl_stream_base -
                                          snapshot[j].addr;

                        Query->cdm_bo_handle = snapshot[j].bo_handle;
                        if ((snapshot[j].flags &
                             NTASI_KMD_UAPI_BIND_SINGLE_PAGE) != 0)
                            within &= NTASI_AGX_UAT_PAGE_SIZE - 1u;
                        if (snapshot[j].offset <= UINT64_MAX - within) {
                            cdmBoOffset = snapshot[j].offset + within;
                            cdmBoOffsetKnown = TRUE;
                        }
                    }
                    /* The probe VA's owner, so its page's existing cache
                     * attribute is known rather than assumed. No owner means
                     * the read is refused, not guessed. */
                    if (Query->probe_va != 0 &&
                        Query->probe_va >= snapshot[j].addr &&
                        Query->probe_va <
                            snapshot[j].addr + snapshot[j].range)
                        Query->probe_bo_handle = snapshot[j].bo_handle;
                }
            }
            ExFreePoolWithTag(snapshot, AGXKMD_UAT_JOURNAL_POOL_TAG);
        }
    }

    /*
     * Read a prefix of the CDM control stream through the PHYSICAL page the
     * leaf PTE names -- the bytes the GPU fetches, not the bytes userspace
     * believes it wrote. Those can differ, and no other check in this driver
     * would notice.
     *
     * Mapped with MmMapIoSpaceEx at the BO's own cache type: aliasing DRAM
     * under a different attribute is exactly the kind of quiet corruption
     * this diagnostic exists to find, so it must not introduce one. Read-only,
     * one page at most, unmapped immediately.
     */
    if (Query->cdm_ctrl_stream_base != 0) {
        if ((Query->flags & AGXKMD_DIAG_S_CDM_MAPPED) == 0 ||
            Query->cdm_ctrl_stream_base_pa == 0) {
            /* No translation: say so, rather than leaving a zeroed buffer to
             * be read as a zeroed stream. */
            Query->cdm_dump_status = AGXKMD_DIAG_CDM_UNTRANSLATED;
        } else {
            uint64_t streamBytes = Query->cdm_ctrl_stream_end >
                                           Query->cdm_ctrl_stream_base
                                       ? Query->cdm_ctrl_stream_end -
                                             Query->cdm_ctrl_stream_base
                                       : 0;
            SIZE_T capacity = sizeof(Query->cdm_dump);

            if (streamBytes < capacity)
                capacity = (SIZE_T)streamBytes;
            if (cdmBoOffsetKnown) {
                Query->cdm_dump_status = AgxkmdDiagReadBoUserMapping(
                    Dev, Query->cdm_bo_handle, cdmBoOffset,
                    Query->cdm_dump, capacity, &Query->cdm_dump_bytes);
            }
            /* Cached BOs retain the independently proven physical reader as
             * a fallback.  Write-combined BOs never reach it: their existing
             * user mapping above is the only alias used. */
            if (AGXKMD_QUERY_MEMORY_DUMPS &&
                Query->cdm_dump_status == AGXKMD_DIAG_CDM_ATTR_UNKNOWN)
                Query->cdm_dump_status = AgxkmdDiagReadPhysical(
                    Dev, Query->cdm_bo_handle,
                    Query->cdm_ctrl_stream_base_pa, Query->cdm_dump,
                    capacity, &Query->cdm_dump_bytes);
        }
    }

    /*
     * The caller-supplied probe VA, through the SAME fail-closed reader as
     * the CDM dump. It previously had its own copy of the mapping code with
     * the cache-attribute match dropped, which mapped a write-combining page
     * as cached and bugchecked the machine. One reader, one policy: a
     * diagnostic must not have a second, laxer path to the same hazard.
     *
     * The KMD does not compute this address -- userspace supplies it --
     * because deriving it here would mean the kernel asserting a CDM layout
     * nobody has verified.
     */
    if (Query->probe_va != 0 &&
        Query->probe_dump_status == AGXKMD_DIAG_CDM_NOT_ATTEMPTED) {
        /*
         * Read through the OWNING PROCESS'S live user mapping, not a fresh
         * physical alias: resolve probe_va to its BO via the VM's binding
         * table (the live_vdm dump does the same), then copy in-process.
         * Safe under vkcube's --linger-ms, and it cannot take the
         * MmMapIoSpaceEx stale-page abort that bugchecked the guest.
         * This is what lets the USC pipeline / linked CDM chunk be dumped so
         * the null image descriptor can actually be found.
         */
        struct agxkmd_binding *pbSnap;
        uint32_t pbCount = 0;

        Query->probe_dump_status = AGXKMD_DIAG_CDM_UNTRANSLATED;
        pbSnap = (struct agxkmd_binding *)ExAllocatePool2(
            POOL_FLAG_PAGED,
            (SIZE_T)AGXKMD_MAX_BINDINGS * sizeof(*pbSnap),
            AGXKMD_UAT_JOURNAL_POOL_TAG);
        if (pbSnap != NULL) {
            if (AgxkmdObjBindingSnapshotVm(Dev, vmId, pbSnap,
                                           AGXKMD_MAX_BINDINGS,
                                           &pbCount) == AGXKMD_OK) {
                for (uint32_t b = 0; b < pbCount; b++) {
                    uint64_t within;

                    if (Query->probe_va < pbSnap[b].addr ||
                        Query->probe_va >=
                            pbSnap[b].addr + pbSnap[b].range)
                        continue;
                    within = Query->probe_va - pbSnap[b].addr;
                    if ((pbSnap[b].flags &
                         NTASI_KMD_UAPI_BIND_SINGLE_PAGE) != 0)
                        within &= NTASI_AGX_UAT_PAGE_SIZE - 1u;
                    if (pbSnap[b].offset > UINT64_MAX - within)
                        break;
                    Query->probe_bo_handle = pbSnap[b].bo_handle;
                    Query->probe_dump_status =
                        AgxkmdDiagReadBoUserMapping(
                            Dev, pbSnap[b].bo_handle,
                            pbSnap[b].offset + within, Query->probe_dump,
                            sizeof(Query->probe_dump),
                            &Query->probe_dump_bytes);
                    break;
                }
            }
            ExFreePool(pbSnap);
        }
    }

    return STATUS_SUCCESS;
}
