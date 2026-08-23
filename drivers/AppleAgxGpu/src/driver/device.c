/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * agxkmd.sys -- device object creation, PNP/power callbacks, the device
 * interface, and per-file-handle lifecycle. See ../../README.md SS2
 * ("The `\\.\AGXKMD` device") for the design this implements.
 *
 * REQUIRES THE WDK. See ../../README.md "Build reality".
 */

/*
 * <initguid.h> must be included, in exactly one translation unit, before
 * whatever header expands DEFINE_GUID(GUID_DEVINTERFACE_AGXKMD, ...)
 * (agxkmd.h) -- otherwise every DEFINE_GUID in every including .c file
 * expands to a mere `extern const GUID ...;` declaration and no
 * translation unit ever allocates storage for it, which is exactly what a
 * real link caught here: `LNK2001: unresolved external symbol
 * GUID_DEVINTERFACE_AGXKMD` (this file is the natural place for it,
 * being the sole caller of WdfDeviceCreateDeviceInterface(&GUID_DEVINTERFACE_AGXKMD)).
 * See ../../BUILD-STATUS.md "Mechanical fixes".
 */
#include <initguid.h>
#include "agxkmd.h"

#define AGXKMD_CLOSE_BIND_POOL_TAG 'CBGA' /* "AGBC": close-time unbind batch */
#define AGXKMD_FILE_CLEANUP_POOL_TAG 'FCGA'

/* A WDF file context is destroyed as soon as EvtFileClose returns, while a
 * successful SUBMIT deliberately outlives its WDFREQUEST.  Keep the teardown
 * identity in device-owned nonpaged storage until every dependency has
 * actually retired.  Zero ids are completed entries and make every phase
 * exactly retryable after a partial platform failure. */
typedef struct _AGXKMD_DEFERRED_FILE_CLEANUP {
    LIST_ENTRY Link;
    uint64_t TimestampOwnerId;
    uint32_t VmIds[AGXKMD_MAX_VMS];
    uint32_t VmCount;
    uint32_t BoHandles[AGXKMD_MAX_BOS];
    uint32_t BoCount;
    uint32_t QueueIds[AGXKMD_MAX_QUEUES];
    uint32_t QueueCount;
    BOOLEAN QueueBusyReported[AGXKMD_MAX_QUEUES];
    BOOLEAN TimestampCleaned;
    BOOLEAN BindingsReleased;
} AGXKMD_DEFERRED_FILE_CLEANUP, *PAGXKMD_DEFERRED_FILE_CLEANUP;

/* Publish a positive liveness milestone after the interrupt has remained
 * connected for this interval. This is telemetry only and never gates a
 * future start. */
#define AGXKMD_START_SETTLE_MS 30000

static VOID
AgxkmdUnmapHardwareResources(PAGXKMD_DEVICE_CONTEXT Dev)
{
    if (Dev->HwGlobalsBase != NULL)
        MmUnmapIoSpace(Dev->HwGlobalsBase, Dev->HwGlobalsLength);
    if (Dev->HwDataBBase != NULL)
        MmUnmapIoSpace(Dev->HwDataBBase, Dev->HwDataBLength);
    if (Dev->HwDataABase != NULL)
        MmUnmapIoSpace(Dev->HwDataABase, Dev->HwDataALength);
    if (Dev->UatHandoffBase != NULL)
        MmUnmapIoSpace(Dev->UatHandoffBase, Dev->UatHandoffLength);
    if (Dev->KernelTtbr1Va != NULL)
        MmUnmapIoSpace(Dev->KernelTtbr1Va, Dev->KernelTtbr1Length);
    if (Dev->UatTtbatBase != NULL)
        MmUnmapIoSpace(Dev->UatTtbatBase, Dev->UatTtbatLength);
    if (Dev->SgxBase != NULL)
        MmUnmapIoSpace(Dev->SgxBase, Dev->SgxLength);
    if (Dev->AscCpuBase != NULL)
        MmUnmapIoSpace(Dev->AscCpuBase, Dev->AscCpuLength);

    Dev->AscCpuBase = NULL;
    Dev->AscCpuLength = 0;
    Dev->AscMailboxBase = NULL;
    Dev->AscMailboxLength = 0;
    Dev->SgxBase = NULL;
    Dev->SgxLength = 0;
    Dev->PmgrBase = NULL;
    Dev->PmgrLength = 0;
    Dev->UatTtbatBase = NULL;
    Dev->UatTtbatLength = 0;
    Dev->KernelTtbr1Va = NULL;
    Dev->KernelTtbr1Length = 0;
    Dev->UatHandoffBase = NULL;
    Dev->UatHandoffLength = 0;
    Dev->HwDataABase = NULL;
    Dev->HwDataALength = 0;
    Dev->HwDataBBase = NULL;
    Dev->HwDataBLength = 0;
    Dev->HwGlobalsBase = NULL;
    Dev->HwGlobalsLength = 0;
    Dev->UatTtbat = NULL;
    Dev->UatHandoff = NULL;
    Dev->KernelTtbr1Pa = 0;
    Dev->AscHw = NULL;
    (VOID)InterlockedExchange(&Dev->CompletionPathPoisoned, 0);
    /* Nothing may replay a message captured against an aperture that is
     * about to be unmapped. */
    AgxkmdMailboxRingReset(Dev);
    /* The recovery budget is per D0 cycle: a fresh power-up starts over. */
    Dev->RecoveryAttempts = 0;
    Dev->RecoverySuccesses = 0;
    Dev->ChannelRecoveryAttempts = 0;
    Dev->ChannelRecoverySuccesses = 0;
    RtlZeroMemory(&Dev->GpuIdRegisters, sizeof(Dev->GpuIdRegisters));
    RtlZeroMemory(&Dev->MeasuredParams, sizeof(Dev->MeasuredParams));
    Dev->MaxFrequencyKHz = 0;
    Dev->GpuIdentityValid = FALSE;
    Dev->MaxFrequencyValid = FALSE;
    Dev->MeasuredParamsValid = FALSE;
    RtlZeroMemory(&Dev->GpuPower, sizeof(Dev->GpuPower));
    Dev->HardwarePresent = FALSE;
}

static PVOID
AgxkmdMapResource(const struct ntasi_agx_resource_range *Range,
                   ULONG Protection)
{
    PHYSICAL_ADDRESS address;

    address.QuadPart = (LONGLONG)Range->start;
    return MmMapIoSpaceEx(address, (SIZE_T)Range->length, Protection);
}

/*
 * Asahi's devm_platform_ioremap_resource() path keeps the platform resource
 * and the returned I/O mapping tied together. Windows exposes the same split
 * as ResourcesTranslated plus MmMapIoSpaceEx, but a non-NULL mapping alone is
 * not proof that the mapping still resolves to the requested physical window
 * on this stage-2 guest. In particular, a wrong host/guest MMIO alias can look
 * valid until the first register access, at which point the Apple fabric may
 * report an abort for an unrelated peripheral.
 *
 * Verify every page before the device is powered or any register is touched.
 * Checking only the first and last page would still permit a partially
 * aliased or non-linear stage-2 mapping to hide an unrelated physical window
 * in the middle of a resource. The check is deliberately provenance-only:
 * MmGetPhysicalAddress asks what physical page the kernel mapping resolves to;
 * it does not read from the device aperture.
 */
static NTSTATUS
AgxkmdValidateMappedResource(
    PCSTR Name,
    PVOID Base,
    SIZE_T Length,
    const struct ntasi_agx_resource_range *Range)
{
    PHYSICAL_ADDRESS observed;
    uint64_t expected;
    SIZE_T offset;

    if (Base == NULL || Range == NULL || Length == 0 ||
        Range->length == 0 || Range->start > UINT64_MAX - (Range->length - 1u) ||
        (uint64_t)Length != Range->length || Length < PAGE_SIZE ||
        (Length & (PAGE_SIZE - 1u)) != 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    for (offset = 0; offset <= Length - PAGE_SIZE; offset += PAGE_SIZE) {
        expected = Range->start + (uint64_t)offset;
        observed = MmGetPhysicalAddress((PUCHAR)Base + offset);
        if (observed.QuadPart < 0 ||
            (uint64_t)observed.QuadPart != expected) {
            DbgPrintEx(
                DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                "AppleAgxGpu: %s mapping provenance mismatch at +0x%llx: "
                "requested 0x%llx, observed 0x%llx; refusing GPU start\n",
                Name,
                (unsigned long long)offset,
                (unsigned long long)expected,
                (unsigned long long)observed.QuadPart);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }

    return STATUS_SUCCESS;
}

/*
 * Refuse to map any DRAM-backed GPU carveout that Windows' memory manager
 * still owns.
 *
 * Descriptors 2..7 of the GPU _CRS are system DRAM, not MMIO: the three UAT
 * regions plus m1n1's HwDataA/HwDataB/Globals. The boot chain is only
 * partially trustworthy here -- Mu reserves the three UAT regions from the
 * live ADT (and even that reservation is non-fatal), while HwDataA/HwDataB/
 * Globals are documented as having "no known live source; not reserved".
 *
 * If such a range is still part of OS-managed memory then mapping it would
 * create a non-cacheable alias of a page the OS maps cacheable, and would hand
 * live kernel memory to GPU firmware as its private DMA region. The firmware
 * workstream already lost two boots to exactly this (a computed HwDataA range
 * that contained Mu's own live SP_EL1), so the Windows side proves it instead
 * of assuming it.
 *
 * MmGetPhysicalMemoryRanges() enumerates the ranges the memory manager
 * manages; a properly reserved range is absent from it. Intersection therefore
 * means "not reserved", and is fatal to PrepareHardware. A query that fails
 * outright is also fatal -- an unrunnable safety check is not a pass.
 *
 * See cores/agx-carveout-core for the pure decision logic and its tests.
 */
static NTSTATUS
AgxkmdVerifyCarveoutsNotOsOwned(
    const struct ntasi_agx_resource_range Ranges[NTASI_AGX_RESOURCE_COUNT])
{
    /* _CRS order 2..7: the DRAM-backed descriptors, in publication order. */
    static const enum ntasi_agx_resource_role dramRoles[] = {
        NTASI_AGX_RESOURCE_TTBS,
        NTASI_AGX_RESOURCE_PAGETABLES,
        NTASI_AGX_RESOURCE_HANDOFF,
        NTASI_AGX_RESOURCE_HWDATA_A,
        NTASI_AGX_RESOURCE_HWDATA_B,
        NTASI_AGX_RESOURCE_GLOBALS,
    };
    static const PCSTR dramNames[] = {
        "uat_ttbs", "uat_pagetables", "uat_handoff",
        "hw_data_a", "hw_data_b", "globals",
    };
    const ULONG dramCount = ARRAYSIZE(dramRoles);
    PPHYSICAL_MEMORY_RANGE osRanges;
    struct ntasi_agx_carveout_range *osList = NULL;
    size_t osCount = 0;
    ULONG unsafeCount = 0;
    NTSTATUS status = STATUS_SUCCESS;

    NT_ASSERT(dramCount == ARRAYSIZE(dramNames));

    /* Caller owns the returned array and must free it from paged pool. */
    osRanges = MmGetPhysicalMemoryRanges();
    if (osRanges == NULL) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: MmGetPhysicalMemoryRanges failed; cannot "
                   "prove GPU carveouts are reserved\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /* The array is terminated by a zeroed entry. */
    while (osRanges[osCount].BaseAddress.QuadPart != 0 ||
           osRanges[osCount].NumberOfBytes.QuadPart != 0)
        osCount++;
    if (osCount == 0) {
        ExFreePool(osRanges);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: empty OS physical-memory range list; GPU "
                   "carveout safety is unverifiable\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    osList = (struct ntasi_agx_carveout_range *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, osCount * sizeof(*osList),
        AGXKMD_CARVEOUT_POOL_TAG);
    if (osList == NULL) {
        ExFreePool(osRanges);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (size_t index = 0; index < osCount; index++) {
        LONGLONG base = osRanges[index].BaseAddress.QuadPart;
        LONGLONG bytes = osRanges[index].NumberOfBytes.QuadPart;

        /* A negative base or length is nonsensical; publish it as a malformed
         * zero-length entry, which the core skips rather than trusting. */
        osList[index].start = base < 0 ? 0 : (uint64_t)base;
        osList[index].length = bytes <= 0 ? 0 : (uint64_t)bytes;
    }
    ExFreePool(osRanges);

    for (ULONG index = 0; index < dramCount; index++) {
        const struct ntasi_agx_resource_range *range =
            &Ranges[dramRoles[index]];
        struct ntasi_agx_carveout_range carveout;
        struct ntasi_agx_carveout_conflict conflict;
        enum ntasi_agx_carveout_verdict verdict;

        carveout.start = range->start;
        carveout.length = range->length;
        RtlZeroMemory(&conflict, sizeof(conflict));
        if (ntasi_agx_carveout_classify(&carveout, osList, osCount, &verdict,
                                        &conflict) !=
            NTASI_AGX_CARVEOUT_OK) {
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (ntasi_agx_carveout_verdict_is_safe(verdict))
            continue;

        /* Report every offending descriptor in one boot: the firmware
         * workstream needs the whole list, not one item per attempt. */
        unsafeCount++;
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: carveout %s [0x%llx +0x%llx] is %s; refusing "
                   "to map it (conflict 0x%llx +0x%llx)\n",
                   dramNames[index],
                   (unsigned long long)carveout.start,
                   (unsigned long long)carveout.length,
                   ntasi_agx_carveout_verdict_name(verdict),
                   (unsigned long long)conflict.start,
                   (unsigned long long)conflict.length);
    }

    RtlSecureZeroMemory(osList, osCount * sizeof(*osList));
    ExFreePoolWithTag(osList, AGXKMD_CARVEOUT_POOL_TAG);
    if (!NT_SUCCESS(status))
        return status;
    if (unsafeCount != 0) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: %lu of %lu DRAM-backed GPU carveouts are not "
                   "reserved by firmware; the GPU cannot be started safely\n",
                   unsafeCount, dramCount);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AgxkmdCollectResourceContract(
    PAGXKMD_DEVICE_CONTEXT Dev,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated,
    struct ntasi_agx_resource_range Ranges[NTASI_AGX_RESOURCE_COUNT],
    PCM_PARTIAL_RESOURCE_DESCRIPTOR *InterruptRaw,
    PCM_PARTIAL_RESOURCE_DESCRIPTOR *InterruptTranslated)
{
    ULONG memoryCount = 0;
    ULONG interruptCount = 0;
    ULONG rawCount = WdfCmResourceListGetCount(ResourcesRaw);
    ULONG translatedCount = WdfCmResourceListGetCount(ResourcesTranslated);

    *InterruptRaw = NULL;
    *InterruptTranslated = NULL;
    RtlZeroMemory(Ranges, sizeof(*Ranges) * NTASI_AGX_RESOURCE_COUNT);
    if (rawCount != translatedCount) {
        AgxkmdTelemetryRecordInterrupt(Dev, NULL, memoryCount,
                                       interruptCount);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (ULONG index = 0; index < translatedCount; index++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR rawDescriptor =
            WdfCmResourceListGetDescriptor(ResourcesRaw, index);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR descriptor =
            WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
        if (rawDescriptor == NULL || descriptor == NULL ||
            rawDescriptor->Type != descriptor->Type) {
            AgxkmdTelemetryRecordInterrupt(Dev, *InterruptTranslated,
                                           memoryCount,
                                           interruptCount);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (descriptor->Type == CmResourceTypeMemory) {
            if (memoryCount < NTASI_AGX_RESOURCE_COUNT) {
                if (descriptor->u.Memory.Start.QuadPart < 0) {
                    AgxkmdTelemetryRecordInterrupt(Dev, *InterruptTranslated,
                                                   memoryCount,
                                                   interruptCount);
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                Ranges[memoryCount].start =
                    (uint64_t)descriptor->u.Memory.Start.QuadPart;
                Ranges[memoryCount].length = descriptor->u.Memory.Length;
            }
            memoryCount++;
        } else if (descriptor->Type == CmResourceTypeInterrupt) {
            if (interruptCount == 0) {
                *InterruptRaw = rawDescriptor;
                *InterruptTranslated = descriptor;
            }
            interruptCount++;
        }
    }
    /* Record the interrupt facts BEFORE any early return: the whole point of
     * the record is to survive the failure that follows. */
    AgxkmdTelemetryRecordInterrupt(Dev, *InterruptTranslated, memoryCount,
                                   interruptCount);
    if (Dev != NULL && memoryCount >= 2u) {
        Dev->StartTelemetry.asc_physical_address =
            Ranges[NTASI_AGX_RESOURCE_ASC].start;
        Dev->StartTelemetry.sgx_physical_address =
            Ranges[NTASI_AGX_RESOURCE_SGX].start;
    }
    if (memoryCount != NTASI_AGX_RESOURCE_COUNT || interruptCount != 1)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (ntasi_agx_t6020_resources_validate(
            Ranges, NTASI_AGX_RESOURCE_COUNT) != NTASI_AGX_RESOURCE_OK)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG index = 0; index < NTASI_AGX_RESOURCE_COUNT; index++) {
        if (Ranges[index].length > MAXSIZE_T)
            return STATUS_INTEGER_OVERFLOW;
    }
    return STATUS_SUCCESS;
}

BOOLEAN
AgxkmdFileOwnsVm(PAGXKMD_FILE_CONTEXT FileCtx, uint32_t VmId)
{
    for (uint32_t i = 0; i < FileCtx->OwnedVmCount; i++) {
        if (FileCtx->OwnedVmIds[i] == VmId)
            return TRUE;
    }
    return FALSE;
}

BOOLEAN
AgxkmdFileOwnsBo(PAGXKMD_FILE_CONTEXT FileCtx, uint32_t Handle)
{
    for (uint32_t i = 0; i < FileCtx->OwnedBoCount; i++) {
        if (FileCtx->OwnedBoHandles[i] == Handle)
            return TRUE;
    }
    return FALSE;
}

BOOLEAN
AgxkmdFileOwnsQueue(PAGXKMD_FILE_CONTEXT FileCtx, uint32_t QueueId)
{
    for (uint32_t i = 0; i < FileCtx->OwnedQueueCount; i++) {
        if (FileCtx->OwnedQueueIds[i] == QueueId)
            return TRUE;
    }
    return FALSE;
}

BOOLEAN
AgxkmdFileOwnsSync(PAGXKMD_FILE_CONTEXT FileCtx, uint32_t Handle)
{
    for (uint32_t i = 0; i < FileCtx->OwnedSyncCount; i++) {
        if (FileCtx->OwnedSyncHandles[i] == Handle)
            return TRUE;
    }
    return FALSE;
}

/* v12: record the LAST failure inside AgxkmdReleaseOwnedBindings so the
 * (lockless) diag query can name the exact teardown step that strands
 * bindings/BOs/VMs on process exit. Step: 1=snapshot1, 2=alloc, 3=snapshot2,
 * 4=validate, 5=uat_bind, 6=commit. */
static __forceinline void
AgxkmdRecordRelBindFail(PAGXKMD_DEVICE_CONTEXT Dev, uint32_t Step,
                        NTSTATUS Status, uint32_t VmId, uint32_t OpIndex,
                        uint64_t OpAddr, uint64_t OpRange, uint32_t OpFlags)
{
    InterlockedExchange(&Dev->DiagRelBindFailStep, (LONG)Step);
    InterlockedExchange(&Dev->DiagRelBindFailStatus, (LONG)Status);
    InterlockedExchange(&Dev->DiagRelBindFailVmId, (LONG)VmId);
    InterlockedExchange(&Dev->DiagRelBindFailOpIndex, (LONG)OpIndex);
    InterlockedExchange64(&Dev->DiagRelBindFailOpAddr, (LONG64)OpAddr);
    InterlockedExchange64(&Dev->DiagRelBindFailOpRange, (LONG64)OpRange);
    InterlockedExchange(&Dev->DiagRelBindFailOpFlags, (LONG)OpFlags);
}

static NTSTATUS
AgxkmdReleaseOwnedBindings(PAGXKMD_DEVICE_CONTEXT Dev,
                            const uint32_t *VmIds, uint32_t VmCount)
{
    NTSTATUS result = STATUS_SUCCESS;
    NTSTATUS status;

    status = WdfWaitLockAcquire(Dev->BindLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    if (VmCount != 0 && VmIds == NULL) {
        WdfWaitLockRelease(Dev->BindLock);
        return STATUS_INVALID_PARAMETER;
    }
    for (uint32_t vmIndex = 0; vmIndex < VmCount; vmIndex++) {
        uint32_t vmId = VmIds[vmIndex];
        uint32_t count = 0;
        struct agxkmd_binding *bindings = NULL;
        struct ntasi_kmd_uapi_gem_bind_op *ops = NULL;
        int rc;

        if (vmId == 0)
            continue;
        rc = AgxkmdObjBindingSnapshotVm(Dev, vmId, NULL, 0, &count);

        if (rc == AGXKMD_OK && count == 0)
            continue;
        if (rc != AGXKMD_ERR_NO_SPACE || count == 0) {
            result = AgxkmdNtStatusFromObjStatus(rc);
            AgxkmdRecordRelBindFail(Dev, 1, result, vmId, 0, 0, 0, 0);
            break;
        }
        bindings = (struct agxkmd_binding *)ExAllocatePool2(
            POOL_FLAG_PAGED, (SIZE_T)count * sizeof(*bindings),
            AGXKMD_CLOSE_BIND_POOL_TAG);
        ops = (struct ntasi_kmd_uapi_gem_bind_op *)ExAllocatePool2(
            POOL_FLAG_PAGED, (SIZE_T)count * sizeof(*ops),
            AGXKMD_CLOSE_BIND_POOL_TAG);
        if (bindings == NULL || ops == NULL) {
            result = STATUS_INSUFFICIENT_RESOURCES;
            AgxkmdRecordRelBindFail(Dev, 2, result, vmId, 0, 0, 0, 0);
            if (bindings != NULL)
                ExFreePoolWithTag(bindings, AGXKMD_CLOSE_BIND_POOL_TAG);
            if (ops != NULL)
                ExFreePoolWithTag(ops, AGXKMD_CLOSE_BIND_POOL_TAG);
            break;
        }
        rc = AgxkmdObjBindingSnapshotVm(Dev, vmId, bindings, count, &count);
        if (rc == AGXKMD_OK) {
            RtlZeroMemory(ops, (SIZE_T)count * sizeof(*ops));
            for (uint32_t i = 0; i < count; i++) {
                ops[i].flags = NTASI_KMD_UAPI_BIND_UNBIND;
                ops[i].range = bindings[i].range;
                ops[i].addr = bindings[i].addr;
            }

            /* Validate the complete teardown set before changing hardware.
             * BindLock keeps the snapshot stable through every chunk. */
            rc = AgxkmdObjBindingValidateBatch(Dev, vmId, ops, count);
            status = AgxkmdNtStatusFromObjStatus(rc);
            if (rc != AGXKMD_OK)
                AgxkmdRecordRelBindFail(Dev, 4, status, vmId, 0,
                                        ops[0].addr, ops[0].range, ops[0].flags);
            for (uint32_t first = 0; NT_SUCCESS(status) && first < count;) {
                uint32_t batchCount = 0;
                uint64_t batchPages = 0;

                while (first + batchCount < count) {
                    uint64_t pages = ops[first + batchCount].range /
                                     NTASI_AGX_UAT_PAGE_SIZE;
                    if (pages == 0 || pages > AGXKMD_UAT_MAX_BATCH_PAGES) {
                        status = STATUS_INTERNAL_ERROR;
                        break;
                    }
                    if (batchPages > AGXKMD_UAT_MAX_BATCH_PAGES - pages)
                        break;
                    batchPages += pages;
                    batchCount++;
                }
                if (!NT_SUCCESS(status))
                    break;
                if (batchCount == 0) {
                    status = STATUS_INTERNAL_ERROR;
                    break;
                }
                status = AgxkmdUatBindBatch(Dev, vmId, &ops[first], batchCount);
                if (!NT_SUCCESS(status)) {
                    AgxkmdRecordRelBindFail(Dev, 5, status, vmId, first,
                                            ops[first].addr, ops[first].range,
                                            ops[first].flags);
                    break;
                }
                rc = AgxkmdObjBindingCommitBatch(Dev, vmId, &ops[first],
                                                 batchCount);
                if (rc != AGXKMD_OK) {
                    status = STATUS_INTERNAL_ERROR;
                    AgxkmdRecordRelBindFail(Dev, 6, status, vmId, first,
                                            ops[first].addr, ops[first].range,
                                            ops[first].flags);
                    break;
                }
                first += batchCount;
            }
            if (!NT_SUCCESS(status))
                result = status;
        } else {
            result = AgxkmdNtStatusFromObjStatus(rc);
            AgxkmdRecordRelBindFail(Dev, 3, result, vmId, 0, 0, 0, 0);
        }
        ExFreePoolWithTag(ops, AGXKMD_CLOSE_BIND_POOL_TAG);
        ExFreePoolWithTag(bindings, AGXKMD_CLOSE_BIND_POOL_TAG);
        if (!NT_SUCCESS(result))
            break;
    }
    WdfWaitLockRelease(Dev->BindLock);
    return result;
}

static BOOLEAN
AgxkmdDeferredFileCleanupTry(
    PAGXKMD_DEVICE_CONTEXT Dev,
    PAGXKMD_DEFERRED_FILE_CLEANUP Cleanup)
{
    BOOLEAN pending = FALSE;
    NTSTATUS status;
    uint32_t i;

    if (Dev == NULL || Cleanup == NULL)
        return FALSE;

    /* AsyncWorkerLock makes the close/publication decision atomic.  Reversible
     * WAITING/READY work is canceled.  IN_FLIGHT remains registered and makes
     * the queue destroy below return BUSY until its real completion path owns
     * the terminal transition. */
    status = AgxkmdAsyncSubmissionCloseOwner(
        Dev, Cleanup->TimestampOwnerId);
    if (!NT_SUCCESS(status) && status != STATUS_DEVICE_BUSY)
        pending = TRUE;

    for (i = 0; i < Cleanup->QueueCount; i++) {
        uint32_t queueId = Cleanup->QueueIds[i];
        int rc;

        if (queueId == 0)
            continue;
        status = AgxkmdQueueHwDestroy(Dev, queueId);
        if (!NT_SUCCESS(status) && status != STATUS_NOT_FOUND) {
            if (status == STATUS_DEVICE_BUSY &&
                !Cleanup->QueueBusyReported[i]) {
                Cleanup->QueueBusyReported[i] = TRUE;
                InterlockedIncrement(&Dev->DiagCloseQueuesRetainedBusy);
            }
            pending = TRUE;
            continue;
        }
        rc = AgxkmdObjQueueDestroy(Dev, queueId);
        if (rc != AGXKMD_OK && rc != AGXKMD_ERR_NOT_FOUND) {
            pending = TRUE;
            continue;
        }
        Cleanup->QueueIds[i] = 0;
        InterlockedIncrement(&Dev->DiagCloseQueuesDestroyed);
    }

    /* This is the hard lifetime gate.  No mapping is removed merely because
     * QueueHwDestroy happened to make partial progress: every owned queue id
     * and every async context for this immutable owner must be gone first. */
    for (i = 0; i < Cleanup->QueueCount; i++)
        if (Cleanup->QueueIds[i] != 0)
            pending = TRUE;
    if (AgxkmdAsyncSubmissionOwnerPending(
            Dev, Cleanup->TimestampOwnerId))
        pending = TRUE;
    if (pending)
        return FALSE;

    if (!Cleanup->TimestampCleaned) {
        status = AgxkmdTimestampOwnerCleanup(
            Dev, Cleanup->TimestampOwnerId);
        if (!NT_SUCCESS(status))
            return FALSE;
        Cleanup->TimestampCleaned = TRUE;
    }

    if (!Cleanup->BindingsReleased) {
        status = AgxkmdReleaseOwnedBindings(
            Dev, Cleanup->VmIds, Cleanup->VmCount);
        if (!NT_SUCCESS(status)) {
            InterlockedIncrement(&Dev->DiagCloseBindingsReleaseFail);
            return FALSE;
        }
        Cleanup->BindingsReleased = TRUE;
        InterlockedIncrement(&Dev->DiagCloseBindingsReleaseOk);
    }

    for (i = 0; i < Cleanup->BoCount; i++) {
        uint32_t handle = Cleanup->BoHandles[i];
        struct agxkmd_bo bo;
        BOOLEAN timestampDeferred = TRUE;
        int rc;

        if (handle == 0)
            continue;
        rc = AgxkmdObjBoLookup(Dev, handle, &bo);
        if (rc == AGXKMD_ERR_NOT_FOUND) {
            Cleanup->BoHandles[i] = 0;
            continue;
        }
        if (rc != AGXKMD_OK || bo.binding_count != 0) {
            InterlockedIncrement(&Dev->DiagCloseBosSkippedBindings);
            pending = TRUE;
            continue;
        }
        status = AgxkmdTimestampPrepareBoClose(
            Dev, Cleanup->TimestampOwnerId, handle,
            &timestampDeferred);
        if (!NT_SUCCESS(status) || timestampDeferred) {
            InterlockedIncrement(&Dev->DiagCloseBosSkippedTimestamp);
            pending = TRUE;
            continue;
        }
        status = AgxkmdBoReleaseAndClose(Dev, handle);
        if (!NT_SUCCESS(status)) {
            pending = TRUE;
            continue;
        }
        Cleanup->BoHandles[i] = 0;
        InterlockedIncrement(&Dev->DiagCloseBosReleased);
    }

    for (i = 0; i < Cleanup->VmCount; i++) {
        uint32_t vmId = Cleanup->VmIds[i];
        struct agxkmd_vm vm;
        int rc;

        if (vmId == 0)
            continue;
        rc = AgxkmdObjVmLookup(Dev, vmId, &vm);
        if (rc == AGXKMD_ERR_NOT_FOUND) {
            Cleanup->VmIds[i] = 0;
            continue;
        }
        if (rc != AGXKMD_OK || vm.binding_count != 0 ||
            vm.bo_count != 0 || vm.queue_count != 0) {
            InterlockedIncrement(&Dev->DiagCloseVmsRetained);
            pending = TRUE;
            continue;
        }
        status = AgxkmdUatContextDestroy(Dev, vmId);
        if (!NT_SUCCESS(status) && status != STATUS_NOT_FOUND) {
            InterlockedIncrement(&Dev->DiagCloseVmsRetained);
            pending = TRUE;
            continue;
        }
        rc = AgxkmdObjVmDestroy(Dev, vmId);
        if (rc != AGXKMD_OK && rc != AGXKMD_ERR_NOT_FOUND) {
            InterlockedIncrement(&Dev->DiagCloseVmsRetained);
            pending = TRUE;
            continue;
        }
        Cleanup->VmIds[i] = 0;
        InterlockedIncrement(&Dev->DiagCloseVmsDestroyed);
    }

    for (i = 0; i < Cleanup->BoCount; i++)
        if (Cleanup->BoHandles[i] != 0)
            pending = TRUE;
    for (i = 0; i < Cleanup->VmCount; i++)
        if (Cleanup->VmIds[i] != 0)
            pending = TRUE;
    return !pending;
}

VOID
AgxkmdDeferredFileCleanupKick(PAGXKMD_DEVICE_CONTEXT Dev)
{
    BOOLEAN enqueue = FALSE;

    if (Dev == NULL || Dev->DeferredFileCleanupWorkItem == NULL)
        return;
    WdfSpinLockAcquire(Dev->DeferredFileCleanupLock);
    if (!Dev->DeferredFileCleanupWorkScheduled) {
        Dev->DeferredFileCleanupWorkScheduled = TRUE;
        enqueue = TRUE;
    } else {
        Dev->DeferredFileCleanupWorkReschedule = TRUE;
    }
    WdfSpinLockRelease(Dev->DeferredFileCleanupLock);
    if (enqueue)
        WdfWorkItemEnqueue(Dev->DeferredFileCleanupWorkItem);
}

BOOLEAN
AgxkmdDeferredFileCleanupPending(PAGXKMD_DEVICE_CONTEXT Dev)
{
    BOOLEAN pending;

    if (Dev == NULL)
        return FALSE;
    WdfSpinLockAcquire(Dev->DeferredFileCleanupLock);
    pending = Dev->DeferredFileCleanupCount != 0;
    WdfSpinLockRelease(Dev->DeferredFileCleanupLock);
    return pending;
}

VOID
AgxkmdEvtDeferredFileCleanupWorkItem(_In_ WDFWORKITEM WorkItem)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAGXKMD_DEVICE_CONTEXT dev = AgxkmdGetDeviceContext(device);

    for (;;) {
        uint32_t passCount;
        uint32_t i;

        /* Process each record present at the start of this pass at most once.
         * A still-live hardware submission is expected, not a reason to spin.
         * Its terminal path sets WorkReschedule via the kick hook below. */
        WdfSpinLockAcquire(dev->DeferredFileCleanupLock);
        passCount = dev->DeferredFileCleanupCount;
        dev->DeferredFileCleanupWorkReschedule = FALSE;
        WdfSpinLockRelease(dev->DeferredFileCleanupLock);

        for (i = 0; i < passCount; i++) {
            PAGXKMD_DEFERRED_FILE_CLEANUP cleanup;
            PLIST_ENTRY entry;

            WdfSpinLockAcquire(dev->DeferredFileCleanupLock);
            if (IsListEmpty(&dev->DeferredFileCleanupList)) {
                WdfSpinLockRelease(dev->DeferredFileCleanupLock);
                break;
            }
            entry = RemoveHeadList(&dev->DeferredFileCleanupList);
            dev->DeferredFileCleanupCount--;
            WdfSpinLockRelease(dev->DeferredFileCleanupLock);
            cleanup = CONTAINING_RECORD(
                entry, AGXKMD_DEFERRED_FILE_CLEANUP, Link);

            if (AgxkmdDeferredFileCleanupTry(dev, cleanup)) {
                RtlSecureZeroMemory(cleanup, sizeof(*cleanup));
                ExFreePoolWithTag(cleanup, AGXKMD_FILE_CLEANUP_POOL_TAG);
            } else {
                WdfSpinLockAcquire(dev->DeferredFileCleanupLock);
                InsertTailList(&dev->DeferredFileCleanupList,
                               &cleanup->Link);
                dev->DeferredFileCleanupCount++;
                WdfSpinLockRelease(dev->DeferredFileCleanupLock);
            }
        }

        WdfSpinLockAcquire(dev->DeferredFileCleanupLock);
        if (dev->DeferredFileCleanupWorkReschedule) {
            dev->DeferredFileCleanupWorkReschedule = FALSE;
            WdfSpinLockRelease(dev->DeferredFileCleanupLock);
            continue;
        }
        dev->DeferredFileCleanupWorkScheduled = FALSE;
        WdfSpinLockRelease(dev->DeferredFileCleanupLock);
        return;
    }
}

static NTSTATUS
AgxkmdDeferredFileCleanupCapture(
    PAGXKMD_DEVICE_CONTEXT Dev, PAGXKMD_FILE_CONTEXT FileCtx)
{
    PAGXKMD_DEFERRED_FILE_CLEANUP cleanup;

    if (Dev == NULL || FileCtx == NULL ||
        FileCtx->OwnedVmCount > AGXKMD_MAX_VMS ||
        FileCtx->OwnedBoCount > AGXKMD_MAX_BOS ||
        FileCtx->OwnedQueueCount > AGXKMD_MAX_QUEUES)
        return STATUS_INVALID_PARAMETER;
    cleanup = (PAGXKMD_DEFERRED_FILE_CLEANUP)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*cleanup),
        AGXKMD_FILE_CLEANUP_POOL_TAG);
    if (cleanup == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(cleanup, sizeof(*cleanup));
    cleanup->TimestampOwnerId = FileCtx->TimestampOwnerId;
    cleanup->VmCount = FileCtx->OwnedVmCount;
    cleanup->BoCount = FileCtx->OwnedBoCount;
    cleanup->QueueCount = FileCtx->OwnedQueueCount;
    if (cleanup->VmCount != 0)
        RtlCopyMemory(cleanup->VmIds, FileCtx->OwnedVmIds,
                      (SIZE_T)cleanup->VmCount * sizeof(cleanup->VmIds[0]));
    if (cleanup->BoCount != 0)
        RtlCopyMemory(cleanup->BoHandles, FileCtx->OwnedBoHandles,
                      (SIZE_T)cleanup->BoCount *
                          sizeof(cleanup->BoHandles[0]));
    if (cleanup->QueueCount != 0)
        RtlCopyMemory(cleanup->QueueIds, FileCtx->OwnedQueueIds,
                      (SIZE_T)cleanup->QueueCount *
                          sizeof(cleanup->QueueIds[0]));

    WdfSpinLockAcquire(Dev->DeferredFileCleanupLock);
    InsertTailList(&Dev->DeferredFileCleanupList, &cleanup->Link);
    Dev->DeferredFileCleanupCount++;
    WdfSpinLockRelease(Dev->DeferredFileCleanupLock);
    AgxkmdDeferredFileCleanupKick(Dev);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdCreateDevice(PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS status;
    WDFDEVICE device;
    WDF_OBJECT_ATTRIBUTES deviceAttributes;
    WDF_OBJECT_ATTRIBUTES requestAttributes;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpPowerCallbacks;
    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_OBJECT_ATTRIBUTES fileAttributes;
    WDF_OBJECT_ATTRIBUTES queueAttributes;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDFQUEUE queue;
    PAGXKMD_DEVICE_CONTEXT devCtx;

    /*
     * Non-WDDM: no DxgkInitialize, no WDF_DEVICE_CLASS_MONITOR/display
     * class registration. This is exactly the KMDF shape of a plain bus
     * function driver -- README.md SS1 "why K1 is not a WDDM adapter".
     */

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);
    pnpPowerCallbacks.EvtDevicePrepareHardware = AgxkmdEvtDevicePrepareHardware;
    pnpPowerCallbacks.EvtDeviceReleaseHardware = AgxkmdEvtDeviceReleaseHardware;
    pnpPowerCallbacks.EvtDeviceD0Entry = AgxkmdEvtDeviceD0Entry;
    /* Only reached once KMDF's own interrupt connect succeeded; it exists to
     * put that fact in the start telemetry record. See
     * AgxkmdEvtDeviceD0EntryPostInterruptsEnabled(). */
    pnpPowerCallbacks.EvtDeviceD0EntryPostInterruptsEnabled =
        AgxkmdEvtDeviceD0EntryPostInterruptsEnabled;
    pnpPowerCallbacks.EvtDeviceD0Exit = AgxkmdEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpPowerCallbacks);

    /* Demand-start, never boot-critical (roadmap SS7 / README.md
     * "Signing"): the INF's Service entry sets StartType = SERVICE_DEMAND_START
     * (3), not code here -- WDF has no per-device "start type" API, this is
     * purely an INF/registry property. Noted here so the two halves of the
     * "demand-start" claim (code + INF) are cross-referenced from the code
     * that would otherwise look boot-path-adjacent. */

    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, AgxkmdEvtFileCreate, AgxkmdEvtFileClose,
                                WDF_NO_EVENT_CALLBACK);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttributes, AGXKMD_FILE_CONTEXT);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileConfig, &fileAttributes);

    /* METHOD_BUFFERED for every ioctl (NTASI_KMD_UAPI_CTL()'s
     * METHOD_BUFFERED=0 encoding, kmd_uapi.h "Windows DeviceIoControl
     * transport") -- WDF hands the handler a single flat buffer for both
     * input and output, which is exactly the flat fixed-size struct shape
     * every ntasi_kmd_uapi_* argument struct already has. */
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WdfDeviceInitSetExclusive(DeviceInit, FALSE); /* multiple UMD clients,
                                                    * like a DRM render node */

    /*
     * THE OTHER HALF OF "RENDER NODE" IS THE ACL, AND IT IS NOT HERE.
     *
     * WdfDeviceInitSetExclusive(FALSE) says many clients may hold this device
     * open at once; it says nothing about WHICH principals may open it at all.
     * Through 0.8.23.0 nothing in this package answered that second question,
     * so the device object inherited a default that excludes Administrators:
     * MEASURED 2026-08-05, C:\NTASI\agx-hardware-probe.exe failed CreateFileW
     * on \\.\AGXKMD with ERROR_ACCESS_DENIED from an elevated SSH session
     * (BUILTIN\Administrators Enabled, High Mandatory Level) and succeeded
     * unchanged as SYSTEM. AgxkmdEvtFileCreate below has no
     * STATUS_ACCESS_DENIED return, so that refusal never reached this driver.
     *
     * The descriptor is supplied by the INF, in
     * [AppleAgxGpu_Device.NT.HW]'s Security value -- see AppleAgxGpu.inx,
     * which carries the full rationale for the INF-over-SDDL choice and for
     * the principals granted. There is deliberately NO
     * WdfDeviceInitAssignSDDLString() call: wdmsec.h states that a
     * code-assigned descriptor is for a raw PDO and that IoCreateDeviceSecure
     * "should *never* be used for an FDO", and an INF-applied descriptor is
     * readable back from the devnode's registry key on the live machine,
     * which a compiled-in one is not. Same cross-referencing rule as the
     * StartType note above: the two halves of the claim live in two files, so
     * each names the other.
     */

    /* Every request receives a zeroed async context. EvtIoStop can therefore
     * inspect a request safely even while SUBMIT is still in its synchronous
     * copy/validation phase and before it publishes persistent ownership. */
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
        &requestAttributes, AGXKMD_ASYNC_REQUEST_CONTEXT);
    WdfDeviceInitSetRequestAttributes(DeviceInit, &requestAttributes);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&deviceAttributes, AGXKMD_DEVICE_CONTEXT);
    deviceAttributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfDeviceCreate(&DeviceInit, &deviceAttributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    devCtx = AgxkmdGetDeviceContext(device);
    RtlZeroMemory(devCtx, sizeof(*devCtx));
    devCtx->WdfDevice = device;
    devCtx->NextMmapOffsetToken = 0x1000u;
    /* This driver is intentionally source-pinned to T6020/G14X.  Asahi's
     * G14X UAT path inherits context-0's kernel TTBR1 into every user slot;
     * Scene/control words are firmware-visible through that half of the
     * address space.  Leave the policy enabled from object creation onward so
     * a later VM publication cannot silently fall back to TTBR1 == 0. */
    devCtx->MapKernelTtbr1ToUser = TRUE;
    /* Seed the start record and publish it immediately: an AddDevice that
     * dies below this line is then distinguishable from an image that never
     * loaded at all. */
    AgxkmdTelemetryInit(devCtx);
    AgxkmdPublishStartTelemetry(devCtx);

    {
        WDF_OBJECT_ATTRIBUTES lockAttrs;
        WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
        lockAttrs.ParentObject = device;
        status = WdfSpinLockCreate(&lockAttrs, &devCtx->ObjTableLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfSpinLockCreate(&lockAttrs, &devCtx->SyncLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfSpinLockCreate(&lockAttrs, &devCtx->AsyncLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfSpinLockCreate(
            &lockAttrs, &devCtx->DeferredFileCleanupLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfSpinLockCreate(&lockAttrs, &devCtx->SubmissionLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfSpinLockCreate(&lockAttrs, &devCtx->BufferSlotLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfSpinLockCreate(&lockAttrs, &devCtx->RtkitDvaLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->BoLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->TimestampLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->UatLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->BindLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->HeapLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->VmHeapLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->QueueLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->AsyncWorkerLock);
        if (!NT_SUCCESS(status))
            return status;
        status = WdfWaitLockCreate(&lockAttrs, &devCtx->MailboxWorkLock);
        if (!NT_SUCCESS(status))
            return status;
    }

    ntasi_agx_timestamp_table_init(&devCtx->TimestampObjects);
    devCtx->NextTimestampOwnerId = 1;
    InitializeListHead(&devCtx->DeferredFileCleanupList);

    {
        WDF_OBJECT_ATTRIBUTES workItemAttrs;
        WDF_WORKITEM_CONFIG workItemConfig;

        WDF_OBJECT_ATTRIBUTES_INIT(&workItemAttrs);
        workItemAttrs.ParentObject = device;
        WDF_WORKITEM_CONFIG_INIT(&workItemConfig,
                                 AgxkmdEvtCompletionWorkItem);
        status = WdfWorkItemCreate(&workItemConfig, &workItemAttrs,
                                   &devCtx->CompletionWorkItem);
        if (!NT_SUCCESS(status))
            return status;
    }
    {
        WDF_OBJECT_ATTRIBUTES workItemAttrs;
        WDF_WORKITEM_CONFIG workItemConfig;

        WDF_OBJECT_ATTRIBUTES_INIT(&workItemAttrs);
        workItemAttrs.ParentObject = device;
        WDF_WORKITEM_CONFIG_INIT(
            &workItemConfig, AgxkmdEvtDeferredFileCleanupWorkItem);
        status = WdfWorkItemCreate(
            &workItemConfig, &workItemAttrs,
            &devCtx->DeferredFileCleanupWorkItem);
        if (!NT_SUCCESS(status))
            return status;
    }
    {
        WDF_OBJECT_ATTRIBUTES workItemAttrs;
        WDF_WORKITEM_CONFIG workItemConfig;

        WDF_OBJECT_ATTRIBUTES_INIT(&workItemAttrs);
        workItemAttrs.ParentObject = device;
        WDF_WORKITEM_CONFIG_INIT(&workItemConfig,
                                 AgxkmdEvtSubmissionWorkItem);
        status = WdfWorkItemCreate(&workItemConfig, &workItemAttrs,
                                   &devCtx->SubmissionWorkItem);
        if (!NT_SUCCESS(status))
            return status;
    }
    {
        WDF_OBJECT_ATTRIBUTES timerAttrs;
        WDF_TIMER_CONFIG timerConfig;

        WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
        timerAttrs.ParentObject = device;
        /* Stated, not inherited: registry telemetry is PASSIVE_LEVEL-only. */
        timerAttrs.ExecutionLevel = WdfExecutionLevelPassive;
        WDF_TIMER_CONFIG_INIT(&timerConfig, AgxkmdEvtSyncWaitTimer);
        timerConfig.AutomaticSerialization = FALSE;
        status = WdfTimerCreate(
            &timerConfig, &timerAttrs, &devCtx->SyncWaitTimer);
        if (!NT_SUCCESS(status))
            return status;
    }

    agxkmd_objtable_init(&devCtx->ObjTable);
    ntasi_kmd_syncobj_store_init(&devCtx->SyncStore);
    ntasi_agx_sync_wait_registry_init(&devCtx->SyncWaits);
    ntasi_agx_async_fence_store_init(&devCtx->AsyncFences);
    ntasi_agx_async_scheduler_init(&devCtx->AsyncScheduler);
    agxkmd_async_bridge_init(&devCtx->AsyncBridge);
    ntasi_agx_queue_store_init(&devCtx->SubmissionStore);
    ntasi_agx_submission_owner_store_init(&devCtx->SubmissionOwners);
    ntasi_agx_completion_fifo_init(&devCtx->CompletionRetirements);
    ntasi_agx_buffer_slot_allocator_init(&devCtx->BufferSlots);

    {
        WDF_OBJECT_ATTRIBUTES timerAttrs;
        WDF_TIMER_CONFIG timerConfig;

        WDF_OBJECT_ATTRIBUTES_INIT(&timerAttrs);
        timerAttrs.ParentObject = device;
        /* The settle callback publishes registry telemetry, so state its
         * PASSIVE_LEVEL execution requirement instead of relying on parent
         * inheritance. */
        timerAttrs.ExecutionLevel = WdfExecutionLevelPassive;
        WDF_TIMER_CONFIG_INIT(&timerConfig, AgxkmdEvtStartSettleTimer);
        timerConfig.AutomaticSerialization = FALSE;
        status = WdfTimerCreate(
            &timerConfig, &timerAttrs, &devCtx->StartSettleTimer);
        if (!NT_SUCCESS(status))
            return status;
    }

    /*
     * THE MAILBOX WDFINTERRUPT IS **NOT** CREATED HERE. See
     * AgxkmdEvtDevicePrepareHardware().
     *
     * This is the 0.7.0.0 fix for the 0.6.0.0 BUGCODE_USB3_DRIVER (0x144).
     * KMDF connects every WDFINTERRUPT a device owns as soon as
     * EvtDeviceD0Entry returns success -- FxPkgPnp::
     * PowerD0StartingConnectInterrupt() runs after that callback, which is
     * exactly why AgxkmdEvtDeviceD0EntryPostInterruptsEnabled() can be used
     * as proof the connect happened. 0.6.0.0 was the first build ever to
     * return success from EvtDeviceD0Entry, and it returned success on the
     * DOCUMENTED FAIL-OPEN PATH, i.e. with:
     *
     *   - the ASC CPU never started (AgxkmdFirmwareBoot's calibration-blob
     *     gate returns before AgxkmdRtkitPlatformStartAsc),
     *   - Dev->AscTransport therefore all-zero: ops.mailbox_read32 == NULL
     *     and hw == NULL, and
     *   - the GFX power domain put BACK to its inherited PWRGATE state by
     *     the fail-open AgxkmdPowerDown().
     *
     * Connecting a level-triggered, exclusive AIC line (physical 1146,
     * published GSIV 46) in that state arms a DIRQL ISR whose first act is
     * ntasi_asc_can_receive(&Dev->AscTransport) -- a NULL function-pointer
     * call through a NULL `hw` pointer, into an aperture this driver's own
     * NEEDS-HARDWARE.md SS9 and AppleAgxGpuTelemetry.h both state "sits
     * inside the GFX power domain ... reading it unpowered takes an SError".
     * Nothing can deassert that level line while the block is unpowered, so
     * the first assertion is unrecoverable.
     *
     * Creating the interrupt in PrepareHardware instead -- which KMDF
     * explicitly permits, provided ReleaseHardware deletes it -- lets the
     * driver decide, from the calibration blobs it can already read, whether
     * this boot will ever have a mailbox worth listening to. When it will
     * not, no WDFINTERRUPT exists, KMDF is never asked to connect AIC 1146,
     * and the fail-open start is genuinely fail-open.
     *
     * The configuration below moved with it; the reasoning is unchanged:
     *
     * The generated J414s _CRS contains one level-triggered, exclusive ASC
     * v4 I2A recv-not-empty interrupt. It is LINE-BASED (no
     * CM_RESOURCE_INTERRUPT_MESSAGE) and PRIMARY: a plain AIC line aliased
     * to GSIV 46 through the CSRT ALI2 table, so the arbiter assigns it a
     * real DIRQL in the translated descriptor's u.Interrupt.Level.
     *
     * THIS INTERRUPT CANNOT BE PASSIVE-HANDLED. DO NOT SET PassiveHandling
     * BACK TO WdfTrue.
     *
     * KMDF implements passive handling by OVERWRITING the descriptor's IRQL:
     * FxInterrupt::AssignResources() does
     *     m_InterruptInfo.Irql = (KIRQL)CmDescTrans->u.Interrupt.Level;
     *     if (IsPassiveConnect()) { m_InterruptInfo.Irql = PASSIVE_LEVEL; }
     * and FxInterrupt::ConnectInternal() then hands that Irql, together with
     * m_SynchronizeIrql (PASSIVE_LEVEL) and a NULL SpinLock, to
     * IoConnectInterruptEx as CONNECT_FULLY_SPECIFIED[_GROUP]. wdm.h's
     * contract for that member is "SynchronizeIrql ... must be greater than
     * or equal to the IRQL associated with the interrupt", and the
     * documented passive rule is that the ISR runs at PASSIVE_LEVEL only
     * "if SynchronizeIrql = PASSIVE_LEVEL, and the maximum IRQL of this set
     * of interrupts is PASSIVE_LEVEL". Only SECONDARY interrupts -- GPIO
     * pins behind a secondary interrupt controller, flagged
     * CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT -- have a translated Level
     * of PASSIVE_LEVEL. That is exactly why drivers/AppleSpi3Diag may
     * passive-handle its nub GPIO 6 line and this driver may not
     * passive-handle a primary AIC line: the request is rejected at connect
     * time, inside FxPkgPnp::PowerD0StartingConnectInterrupt(), which runs
     * AFTER EvtDeviceD0Entry returns success and reports the failure with
     * the same STATUS_DEVICE_POWER_FAILURE (0xC000009E) constant.
     *
     * The RTKit drain genuinely does need PASSIVE_LEVEL -- it allocates pool
     * and maps UAT pages -- so the work is split the way Linux's
     * apple-mailbox splits it. The DIRQL ISR performs only the MMIO-only
     * I2A FIFO drain, which is the ONLY thing that deasserts this
     * level-triggered line and therefore must not be deferred, and stores
     * the raw messages in Dev->MailboxRing. EvtInterruptWorkItem then
     * replays that ring at PASSIVE_LEVEL and does everything else.
     *
     * The translated descriptor's real Level is published in the start
     * telemetry record (interrupt_level) so this reasoning is checkable
     * from the desktop rather than assumed.
     */

    /* Device interface: GUID_DEVINTERFACE_AGXKMD lets a UMD enumerate this
     * adapter via SetupAPI/CM_Get_Device_Interface_List, the mechanism
     * drivers/AppleAgxGpu/README.md SS4 item 4 specifies for
     * hk_enumerate_physical_devices_win(). */
    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_AGXKMD, NULL);
    if (!NT_SUCCESS(status))
        return status;

    /* Plus a fixed \\.\AGXKMD symbolic link (the task's own naming) for
     * direct CreateFile() access without an interface-GUID walk -- a
     * convenience on top of the interface, not a replacement for it. */
    {
        UNICODE_STRING symlink;
        RtlInitUnicodeString(&symlink, AGXKMD_SYMBOLIC_LINK_NAME);
        status = WdfDeviceCreateSymbolicLink(device, &symlink);
        if (!NT_SUCCESS(status))
            return status;
    }

    /* One default parallel I/O queue for IRP_MJ_DEVICE_CONTROL. Parallel
     * (not sequential) because SUBMIT on one queue must not block
     * GET_PARAMS/SYNCOBJ_WAIT on another client's handle -- README.md SS3
     * "Dispatch". Per-queue serialization for anything that needs it (the
     * object tables) is the ObjTableLock/SyncLock spinlocks, not queue
     * dispatch policy. */
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueConfig, WdfIoQueueDispatchParallel);
    queueConfig.EvtIoDeviceControl = AgxkmdEvtIoDeviceControl;
    queueConfig.EvtIoStop = AgxkmdEvtIoStop;
    queueConfig.EvtIoResume = AgxkmdEvtIoResume;
    /* Serialize framework queue callbacks for one request.  In particular,
     * EvtIoStop must not race a synchronous handler (or SUBMIT's pre-pending
     * failure path) that completes the same WDFREQUEST.  A successfully
     * accepted SUBMIT returns STATUS_PENDING before its PASSIVE work begins,
     * so this does not serialize the independent async submission engine. */
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttributes);
    queueAttributes.SynchronizationScope = WdfSynchronizationScopeQueue;

    status = WdfIoQueueCreate(device, &queueConfig, &queueAttributes, &queue);
    if (!NT_SUCCESS(status))
        return status;

    /* This queue has no queue-level context. Per-file cleanup owns every
     * client-visible VM, BO, queue, and sync object. */
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdEvtDevicePrepareHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST ResourcesRaw,
                                _In_ WDFCMRESLIST ResourcesTranslated)
{
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(Device);
    struct ntasi_agx_resource_range ranges[NTASI_AGX_RESOURCE_COUNT];
    PCM_PARTIAL_RESOURCE_DESCRIPTOR interruptRaw;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR interruptTranslated;
    uint32_t maxFrequencyKHz;
    NTSTATUS status;

    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_PREPARE_ENTERED,
                         STATUS_PENDING);
    devCtx->StartReachedPostInterrupts = FALSE;

    if (devCtx->HardwarePresent || devCtx->AscCpuBase != NULL) {
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_PREPARE_ENTERED,
                             STATUS_INVALID_DEVICE_STATE);
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* Diagnostic stage gates are loaded before any hardware access. They are
     * absent by default. No persisted state can refuse a normal boot. */
    AgxkmdStartGatesLoad(devCtx);

    if (!AgxkmdStageAllowed(devCtx,
                            APPLE_AGX_GPU_STAGE_RESOURCES_COLLECTED)) {
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_PREPARE_ENTERED,
                             STATUS_NOT_SUPPORTED);
        return STATUS_NOT_SUPPORTED;
    }

    status = AgxkmdCollectResourceContract(
        devCtx, ResourcesRaw, ResourcesTranslated, ranges, &interruptRaw,
        &interruptTranslated);
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_RESOURCES_COLLECTED,
                         status);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: refusing ambiguous/incomplete T6020 _CRS: "
                   "0x%08lx\n", (ULONG)status);
        return status;
    }
    if (interruptRaw == NULL || interruptTranslated == NULL ||
        interruptTranslated->ShareDisposition != CmResourceShareDeviceExclusive ||
        (interruptTranslated->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0) {
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_INTERRUPT_VETTED,
                             STATUS_DEVICE_CONFIGURATION_ERROR);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: refusing non-level/non-exclusive ASC "
                   "recv-not-empty interrupt\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_INTERRUPT_VETTED,
                         STATUS_SUCCESS);

    if (!AgxkmdStageAllowed(devCtx, APPLE_AGX_GPU_STAGE_CARVEOUTS_VERIFIED))
        return STATUS_NOT_SUPPORTED;

    /* Prove every DRAM-backed carveout is genuinely reserved BEFORE mapping
     * anything or touching power. A non-cacheable alias of OS-owned memory,
     * or GPU firmware DMA into it, is unrecoverable kernel corruption. */
    status = AgxkmdVerifyCarveoutsNotOsOwned(ranges);
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_CARVEOUTS_VERIFIED,
                         status);
    if (!NT_SUCCESS(status))
        return status;

    if (!AgxkmdStageAllowed(devCtx, APPLE_AGX_GPU_STAGE_DSD_EVALUATED))
        return STATUS_NOT_SUPPORTED;

    /* Maximum frequency is a required firmware/board fact, not an SGX fuse.
     * Evaluate the generated standard device-properties _DSD and strictly
     * validate its typed package before mapping or powering hardware. */
    status = AgxkmdAcpiReadMaxFrequency(Device, &maxFrequencyKHz);
    if (!NT_SUCCESS(status)) {
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_DSD_EVALUATED,
                             status);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: refusing missing/malformed GPU _DSD: "
                   "0x%08lx\n", (ULONG)status);
        return status;
    }
    status = AgxkmdParamsSetMaxFrequency(devCtx, maxFrequencyKHz);
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_DSD_EVALUATED, status);
    if (!NT_SUCCESS(status))
        return status;

    if (!AgxkmdStageAllowed(devCtx, APPLE_AGX_GPU_STAGE_APERTURES_MAPPED))
        return STATUS_NOT_SUPPORTED;

    devCtx->AscCpuBase = (PUCHAR)AgxkmdMapResource(
        &ranges[NTASI_AGX_RESOURCE_ASC], PAGE_READWRITE | PAGE_NOCACHE);
    devCtx->AscCpuLength =
        (SIZE_T)ranges[NTASI_AGX_RESOURCE_ASC].length;
    devCtx->SgxBase = (PUCHAR)AgxkmdMapResource(
        &ranges[NTASI_AGX_RESOURCE_SGX], PAGE_READWRITE | PAGE_NOCACHE);
    devCtx->SgxLength = (SIZE_T)ranges[NTASI_AGX_RESOURCE_SGX].length;
    if (devCtx->SgxBase != NULL &&
        devCtx->SgxLength >=
            (SIZE_T)(NTASI_AGX_T6020_PMGR_OFFSET +
                     NTASI_AGX_T6020_PMGR_SIZE)) {
        devCtx->PmgrBase =
            devCtx->SgxBase + (SIZE_T)NTASI_AGX_T6020_PMGR_OFFSET;
        devCtx->PmgrLength = (SIZE_T)NTASI_AGX_T6020_PMGR_SIZE;
    }
    devCtx->UatTtbatBase = AgxkmdMapResource(
        &ranges[NTASI_AGX_RESOURCE_TTBS], PAGE_READWRITE);
    devCtx->UatTtbatLength =
        (SIZE_T)ranges[NTASI_AGX_RESOURCE_TTBS].length;
    devCtx->KernelTtbr1Va = AgxkmdMapResource(
        &ranges[NTASI_AGX_RESOURCE_PAGETABLES], PAGE_READWRITE);
    devCtx->KernelTtbr1Length =
        (SIZE_T)ranges[NTASI_AGX_RESOURCE_PAGETABLES].length;
    devCtx->UatHandoffBase = AgxkmdMapResource(
        &ranges[NTASI_AGX_RESOURCE_HANDOFF], PAGE_READWRITE);
    devCtx->UatHandoffLength =
        (SIZE_T)ranges[NTASI_AGX_RESOURCE_HANDOFF].length;
    devCtx->HwDataABase = AgxkmdMapResource(
        &ranges[NTASI_AGX_RESOURCE_HWDATA_A], PAGE_READONLY);
    devCtx->HwDataALength =
        (SIZE_T)ranges[NTASI_AGX_RESOURCE_HWDATA_A].length;
    devCtx->HwDataBBase = AgxkmdMapResource(
        &ranges[NTASI_AGX_RESOURCE_HWDATA_B], PAGE_READONLY);
    devCtx->HwDataBLength =
        (SIZE_T)ranges[NTASI_AGX_RESOURCE_HWDATA_B].length;
    devCtx->HwGlobalsBase = AgxkmdMapResource(
        &ranges[NTASI_AGX_RESOURCE_GLOBALS], PAGE_READONLY);
    devCtx->HwGlobalsLength =
        (SIZE_T)ranges[NTASI_AGX_RESOURCE_GLOBALS].length;
    if (devCtx->AscCpuBase == NULL || devCtx->SgxBase == NULL ||
        devCtx->UatTtbatBase == NULL || devCtx->KernelTtbr1Va == NULL ||
        devCtx->UatHandoffBase == NULL || devCtx->HwDataABase == NULL ||
        devCtx->HwDataBBase == NULL || devCtx->HwGlobalsBase == NULL) {
        AgxkmdUnmapHardwareResources(devCtx);
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_APERTURES_MAPPED,
                             STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = AgxkmdValidateMappedResource(
        "ASC", devCtx->AscCpuBase, devCtx->AscCpuLength,
        &ranges[NTASI_AGX_RESOURCE_ASC]);
    if (NT_SUCCESS(status))
        status = AgxkmdValidateMappedResource(
            "SGX", devCtx->SgxBase, devCtx->SgxLength,
            &ranges[NTASI_AGX_RESOURCE_SGX]);
    if (NT_SUCCESS(status))
        status = AgxkmdValidateMappedResource(
            "uat-ttbs", devCtx->UatTtbatBase, devCtx->UatTtbatLength,
            &ranges[NTASI_AGX_RESOURCE_TTBS]);
    if (NT_SUCCESS(status))
        status = AgxkmdValidateMappedResource(
            "uat-pagetables", devCtx->KernelTtbr1Va,
            devCtx->KernelTtbr1Length,
            &ranges[NTASI_AGX_RESOURCE_PAGETABLES]);
    if (NT_SUCCESS(status))
        status = AgxkmdValidateMappedResource(
            "uat-handoff", devCtx->UatHandoffBase, devCtx->UatHandoffLength,
            &ranges[NTASI_AGX_RESOURCE_HANDOFF]);
    if (NT_SUCCESS(status))
        status = AgxkmdValidateMappedResource(
            "hw-data-a", devCtx->HwDataABase, devCtx->HwDataALength,
            &ranges[NTASI_AGX_RESOURCE_HWDATA_A]);
    if (NT_SUCCESS(status))
        status = AgxkmdValidateMappedResource(
            "hw-data-b", devCtx->HwDataBBase, devCtx->HwDataBLength,
            &ranges[NTASI_AGX_RESOURCE_HWDATA_B]);
    if (NT_SUCCESS(status))
        status = AgxkmdValidateMappedResource(
            "globals", devCtx->HwGlobalsBase, devCtx->HwGlobalsLength,
            &ranges[NTASI_AGX_RESOURCE_GLOBALS]);
    if (!NT_SUCCESS(status)) {
        AgxkmdUnmapHardwareResources(devCtx);
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_APERTURES_MAPPED,
                             status);
        return status;
    }
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_APERTURES_MAPPED,
                         STATUS_SUCCESS);

    /*
     * Measure the three calibration apertures NOW, while nothing has been
     * powered and nothing can have written to them, and record firmware's
     * own ntasp,preboot-handoff-present claim next to the measurement.
     * Diagnostic only -- it cannot fail the start. See
     * telemetry.c AgxkmdTelemetryRecordHandoff().
     */
    AgxkmdTelemetryRecordHandoff(devCtx, Device);

    devCtx->AscMailboxBase =
        devCtx->AscCpuBase + NTASI_AGX_T6020_MAILBOX_OFFSET;
    devCtx->AscMailboxLength = NTASI_AGX_T6020_MAILBOX_SIZE;
    devCtx->UatTtbat = (volatile struct ntasi_agx_uat_slot_ttbs *)
        devCtx->UatTtbatBase;
    devCtx->UatHandoff = (volatile struct ntasi_agx_uat_handoff *)
        devCtx->UatHandoffBase;
    devCtx->KernelTtbr1Pa =
        ranges[NTASI_AGX_RESOURCE_PAGETABLES].start;
    devCtx->AscHw = &ntasi_asc_hw_v4;
    (VOID)InterlockedExchange(&devCtx->CompletionPathPoisoned, 0);
    AgxkmdMailboxRingReset(devCtx);

    /*
     * CREATE THE MAILBOX WDFINTERRUPT ONLY IF THIS BOOT CAN EVER SERVICE IT.
     *
     * See the long comment at the (now interrupt-free) end of
     * AgxkmdCreateDevice(). KMDF connects -- and the AIC unmasks -- every
     * WDFINTERRUPT this device owns the moment EvtDeviceD0Entry returns
     * success, including on the fail-open path where the ASC CPU was never
     * started and the GFX domain that contains the ASC aperture has been put
     * back to PWRGATE. A level-triggered line on an unpowered block with an
     * uninitialised transport is not recoverable in software.
     *
     * The predicate is the SAME fact AgxkmdFirmwareBoot() uses to decide
     * whether to start the ASC at all: are the published calibration blobs
     * real, or Mu's zero-filled placeholders? It is a pure read of three
     * already-mapped apertures, it is available here, and if it says
     * "placeholders" then AgxkmdFirmwareBoot() is going to return before
     * AgxkmdRtkitPlatformStartAsc() and no mailbox message can ever arrive.
     *
     * The stage gate is honoured too: a bisection run that stops before
     * firmware boot must not leave a live line behind either.
     */
    {
        /*
         * IDENTIFY, DO NOT CORRELATE.
         *
         * This used to be calibration_blobs_validate(), i.e. "are the three
         * payloads non-zero?". That question only ever separated Mu's
         * zero-filled placeholder from *something*, which was enough while
         * nothing on this boot chain could write those pages. It stopped being
         * enough the moment m1n1 gained P_GPU_INITDATA_FILL: the same
         * generator emits five differently-shaped initdata graphs, four of
         * them for other GPU variants or firmware ABIs, and all five are
         * non-zero. Handing AGX firmware the wrong one crashes it
         * unrecoverably.
         *
         * handoff_validate() asks the question that has an answer: does the
         * stamp m1n1 wrote past each payload say this is the G14X/13.5 graph,
         * built by generator ABI 1, on chip 0x6020, for firmware 13.5, with
         * these exact payload lengths, over these exact bytes -- and do all
         * three apertures come from ONE run? It takes the mapped APERTURE
         * lengths, not the payload lengths, because the stamp lives past the
         * payload.
         */
        int calibrationRc =
            ntasi_agx_initdata_g14x_v13_5_handoff_validate(
                devCtx->HwDataABase, devCtx->HwDataALength,
                devCtx->HwDataBBase, devCtx->HwDataBLength,
                devCtx->HwGlobalsBase, devCtx->HwGlobalsLength, NULL);
        BOOLEAN mailboxUsable =
            calibrationRc == NTASI_AGX_INITDATA_HANDOFF_OK &&
            ntasi_agx_start_stage_gate_allows(
                &devCtx->StageGate,
                (uint32_t)APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED) &&
            /*
             * ... and the firmware-step gate must permit the complete boot
             * path. FirmwareBooted becomes TRUE after KickFW while the final
             * DeviceControl token is still asynchronous, so that token needs
             * the mailbox object. A run deliberately capped before the final
             * step must not connect AIC line 1146 to a peer it will quiesce.
             * AgxkmdFirmwareBoot() evaluates this same query, keeping both
             * sides one checked invariant.
             */
            ntasi_agx_start_stage_gate_allows(
                &devCtx->FirmwareStepGate,
                (uint32_t)APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED);

        devCtx->StartTelemetry.calibration_rc = (uint32_t)calibrationRc;
        if (mailboxUsable) {
            WDF_INTERRUPT_CONFIG interruptConfig;

            WDF_INTERRUPT_CONFIG_INIT(
                &interruptConfig, AgxkmdEvtInterruptIsr, NULL);
            interruptConfig.InterruptRaw = interruptRaw;
            interruptConfig.InterruptTranslated = interruptTranslated;
            interruptConfig.EvtInterruptWorkItem =
                AgxkmdEvtInterruptWorkItem;
            interruptConfig.PassiveHandling = WdfFalse;
            interruptConfig.AutomaticSerialization = WdfFalse;
            status = WdfInterruptCreate(
                Device, &interruptConfig, WDF_NO_OBJECT_ATTRIBUTES,
                &devCtx->MailboxInterrupt);
            if (!NT_SUCCESS(status)) {
                devCtx->MailboxInterrupt = NULL;
                AgxkmdUnmapHardwareResources(devCtx);
                AgxkmdTelemetryStage(
                    devCtx, APPLE_AGX_GPU_STAGE_PREPARE_COMPLETE, status);
                return status;
            }
            devCtx->StartTelemetry.mailbox_interrupt_created = 1u;
            devCtx->StartTelemetry.flags |=
                APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED;
        } else {
            devCtx->MailboxInterrupt = NULL;
            devCtx->StartTelemetry.mailbox_interrupt_created = 0u;
            devCtx->StartTelemetry.flags &=
                ~APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED;
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: NOT creating the ASC mailbox interrupt "
                       "(handoff rc=%d [-2 placeholder, -3 stamp, -4 wrong "
                       "variant/firmware, -5 incoherent, -6 content], gate "
                       "max stage %lu). Firmware cannot boot on this chain, "
                       "so AIC line 1146 is never connected and the level "
                       "line can never assert into an unpowered ASC "
                       "aperture.\n",
                       calibrationRc,
                       (ULONG)devCtx->StageGate.max_stage);
        }
    }

    devCtx->HardwarePresent = TRUE;
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_PREPARE_COMPLETE,
                         STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdEvtDeviceReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(Device);

    AgxkmdCompletionRetirementKick(devCtx);
    WdfWorkItemFlush(devCtx->CompletionWorkItem);
    if (AgxkmdCompletionRetirementPending(devCtx))
        return STATUS_DEVICE_BUSY;
    AgxkmdAsyncSubmissionKick(devCtx);
    WdfWorkItemFlush(devCtx->SubmissionWorkItem);
    if (AgxkmdAsyncSubmissionPending(devCtx))
        return STATUS_DEVICE_BUSY;
    AgxkmdDeferredFileCleanupKick(devCtx);
    WdfWorkItemFlush(devCtx->DeferredFileCleanupWorkItem);
    if (AgxkmdDeferredFileCleanupPending(devCtx))
        return STATUS_DEVICE_BUSY;
    if (!NT_SUCCESS(AgxkmdQueuePersistentShutdown(devCtx)))
        return STATUS_DEVICE_BUSY;

    if (devCtx->FirmwareBooted || devCtx->AscCpuStarted ||
        devCtx->RtkitInitialized ||
        devCtx->KernelUatReady)
        AgxkmdFirmwareShutdown(devCtx);

    if (devCtx->KernelUatReady) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: refusing to unmap live context-0 UAT\n");
        return STATUS_DEVICE_BUSY;
    }
    if (devCtx->GpuPower.active || devCtx->GpuPower.recovery_required) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: refusing to unmap PMGR subrange with live "
                   "or recovery-required GPU power ownership\n");
        return STATUS_DEVICE_BUSY;
    }
    AgxkmdUnmapHardwareResources(devCtx);

    /*
     * The mailbox interrupt is created in PrepareHardware, so KMDF requires
     * it to be deleted here. Deleting it also guarantees that the next
     * PrepareHardware re-decides, from that boot's own calibration blobs and
     * stage gate, whether a line should exist at all.
     */
    if (devCtx->MailboxInterrupt != NULL) {
        WdfObjectDelete(devCtx->MailboxInterrupt);
        devCtx->MailboxInterrupt = NULL;
    }
    devCtx->StartTelemetry.mailbox_interrupt_created = 0u;
    devCtx->StartTelemetry.flags &=
        ~APPLE_AGX_GPU_TELEMETRY_FLAG_MAILBOX_ARMED;

    /* KMDF also calls ReleaseHardware while unwinding a failed D0Entry. */
    (VOID)WdfTimerStop(devCtx->StartSettleTimer, TRUE);
    devCtx->StartReachedPostInterrupts = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdEvtDeviceD0Entry(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(PreviousState);

    /*
     * EVERY FAILURE RETURN BELOW IS ERASED BY KMDF. A non-success return from
     * EvtDeviceD0Entry fails the implicit D0 transition, and
     * FxPkgPnp::PnpEventHardwareAvailablePowerPolicyFailed() then reports the
     * pending START irp with the CONSTANT status STATUS_DEVICE_POWER_FAILURE
     * (0xC000009E) -- the driver's own status never reaches Device Manager,
     * which shows only CM_PROB_FAILED_START (0xA) plus that constant. So every
     * stage here names itself and its real status before returning; without
     * that a start failure is indistinguishable from any other, and 0xC000009E
     * reads (wrongly) like an ACPI power-object failure.
     *
     * Corollary, useful in both directions: 0xC000009E on this devnode PROVES
     * EvtDevicePrepareHardware succeeded. A PrepareHardware failure is
     * reported with its own status (pnpstatemachine.cpp calls
     * SetPendingPnpIrpStatus(status) on that path), so the _CRS, the _DSD and
     * the carveout gate all passed and the failure is strictly in power-up.
     *
     * Second corollary, and the reason every exit below also stamps the
     * PLUGPLAY_REGKEY_DRIVER telemetry record: the SAME constant is stamped
     * when FxPkgPnp::PowerD0StartingConnectInterrupt() fails, and that step
     * runs AFTER this callback has already returned success. DbgPrintEx alone
     * therefore cannot settle "the driver refused" versus "KMDF could not
     * connect the interrupt" from the desktop -- the telemetry stage can.
     * See AppleAgxGpuTelemetry.h.
     */

    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_D0_ENTERED,
                         STATUS_PENDING);

    /*
     * A gated stop inside D0Entry returns SUCCESS on purpose. The devnode
     * then reaches Started having done nothing to the device, and the next
     * bisection step costs a `reg add` plus a devnode restart instead of a
     * boot. That is the whole reason the knob exists.
     */
    if (!AgxkmdStageAllowed(devCtx, APPLE_AGX_GPU_STAGE_POWER_UP)) {
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED,
                             STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }

    /* power.c validates inherited always-on GPX, transactionally applies
     * Linux-Asahi's AFR PS_MIN=4 probe policy, then runs the bounded
     * AFR -> GFX sequence through SGX's PMGR subrange. */
    status = AgxkmdPowerUp(devCtx);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: D0Entry failed at power-up: 0x%08lx "
                   "(Windows will report this as 0xC000009E / code 10)\n",
                   (ULONG)status);
        AgxkmdTelemetryD0EntryFailed(
            devCtx, APPLE_AGX_GPU_STAGE_POWER_UP, status);
        return status;
    }
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_POWER_UP,
                         STATUS_SUCCESS);

    if (!AgxkmdStageAllowed(devCtx, APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED)) {
        NTSTATUS gatedAbort = AgxkmdPowerDown(devCtx);

        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_FIRMWARE_FAIL_OPEN,
                             gatedAbort);
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED,
                             STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }

    status = AgxkmdParamsMeasureIdentity(devCtx);
    if (!NT_SUCCESS(status)) {
        NTSTATUS abortStatus;

        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: D0Entry failed at identity measurement: "
                   "0x%08lx (Windows will report this as 0xC000009E / "
                   "code 10)\n", (ULONG)status);
        abortStatus = AgxkmdPowerDown(devCtx);
        if (!NT_SUCCESS(abortStatus)) {
            AgxkmdTelemetryD0EntryFailed(
                devCtx, APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED, abortStatus);
            return abortStatus;
        }
        AgxkmdTelemetryD0EntryFailed(
            devCtx, APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED, status);
        return status;
    }
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED,
                         STATUS_SUCCESS);

    /* Firmware boot (RTKit handshake -> initdata -> T6020 GFX INIT message,
     * README.md SS6) happens once hardware is powered, before this device
     * accepts any ioctl that touches the GPU. GET_PARAMS/GET_TIME/VM_*,
     * GEM_* bookkeeping ioctls do not require FirmwareBooted (they are pure
     * object-table operations); QUEUE_CREATE/SUBMIT do -- see
     * ioctl_queue.c. */
    (VOID)InterlockedExchange(&devCtx->CompletionPathPoisoned, 0);
    AgxkmdMailboxRingReset(devCtx);
    if (!AgxkmdStageAllowed(devCtx,
                            APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED))
        status = STATUS_NOT_SUPPORTED;
    else
        status = AgxkmdFirmwareBoot(devCtx);
    AgxkmdTelemetryStage(
        devCtx, APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED, status);
    if (!NT_SUCCESS(status)) {
        /* Fail-open on purpose: an agxkmd that cannot boot firmware still
         * lets GET_PARAMS/GEM_CREATE work for diagnostics, and Windows
         * keeps booting on WARP (roadmap SS7's "degrades to WARP" contract)
         * -- this driver must never be the reason boot fails. */
        NTSTATUS abortStatus;

        devCtx->FirmwareBooted = FALSE;
        if (devCtx->AscCpuStarted || devCtx->RtkitInitialized ||
            devCtx->KernelUatReady ||
            devCtx->InitdataPublishedToFirmware) {
            /* FirmwareBootFail could not prove peer quiesce/UAT teardown.
             * Retain PMGR ownership so WDF cannot gate or unmap under a
             * possibly live firmware peer.
             *
             * This is the ONLY firmware-boot outcome that fails the device
             * start, and it is now unreachable on the expected boot chain:
             * AgxkmdFirmwareBoot() rejects placeholder calibration blobs
             * before it starts the ASC CPU, so the advertised
             * ntasp,preboot-handoff-present=0 case leaves all four flags
             * clear and falls through to the fail-open path below. Reaching
             * here means a real live firmware peer that could not be
             * quiesced. */
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: D0Entry failing the start: firmware boot "
                       "failed (0x%08lx) and quiesce could not be proven "
                       "(asc=%u rtkit=%u uat=%u initdata=%u). Windows will "
                       "report this as 0xC000009E / code 10\n",
                       (ULONG)status, (ULONG)devCtx->AscCpuStarted,
                       (ULONG)devCtx->RtkitInitialized,
                       (ULONG)devCtx->KernelUatReady,
                       (ULONG)devCtx->InitdataPublishedToFirmware);
            devCtx->GpuPower.recovery_required = TRUE;
            AgxkmdTelemetryD0EntryFailed(
                devCtx, APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED, status);
            return status;
        }
        abortStatus = AgxkmdPowerDown(devCtx);
        if (!NT_SUCCESS(abortStatus)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: D0Entry failed powering back down after a "
                       "clean firmware-boot abort: 0x%08lx (Windows will "
                       "report this as 0xC000009E / code 10)\n",
                       (ULONG)abortStatus);
            AgxkmdTelemetryD0EntryFailed(
                devCtx, APPLE_AGX_GPU_STAGE_FIRMWARE_FAIL_OPEN, abortStatus);
            return abortStatus;
        }
        /*
         * FAIL-OPEN IS ONLY SAFE WITH NO INTERRUPT OBJECT.
         *
         * Returning success here is what makes KMDF run
         * PowerD0StartingConnectInterrupt() and unmask AIC line 1146. On the
         * expected chain PrepareHardware already declined to create the
         * interrupt (same calibration predicate), so this is a no-op
         * invariant check. It becomes load-bearing the moment real
         * calibration blobs arrive and firmware boot fails for some OTHER
         * reason: a live level line on an ASC this path has just powered
         * down is the 0.6.0.0 defect exactly, and a code-10 devnode is
         * enormously cheaper than a machine that will not boot.
         */
        if (devCtx->MailboxInterrupt != NULL) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                       "AppleAgxGpu: refusing to fail open with a mailbox "
                       "interrupt object present -- KMDF would connect AIC "
                       "line 1146 to an ASC this path just powered down. "
                       "Failing the start instead (Windows keeps rendering "
                       "on WARP either way).\n");
            AgxkmdTelemetryD0EntryFailed(
                devCtx, APPLE_AGX_GPU_STAGE_FIRMWARE_FAIL_OPEN, status);
            return status;
        }
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: firmware not booted (0x%08lx); starting the "
                   "device anyway with FirmwareBooted=FALSE -- GET_PARAMS/"
                   "GEM_* remain available and Windows keeps rendering on "
                   "WARP\n", (ULONG)status);
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_FIRMWARE_FAIL_OPEN,
                             STATUS_SUCCESS);
        AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED,
                             STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    status = AgxkmdPowerCommit(devCtx);
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_POWER_COMMITTED, status);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: D0Entry failed at power commit: 0x%08lx "
                   "(Windows will report this as 0xC000009E / code 10)\n",
                   (ULONG)status);
        AgxkmdTelemetryD0EntryFailed(
            devCtx, APPLE_AGX_GPU_STAGE_POWER_COMMITTED, status);
        return status;
    }
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED,
                         STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

/*
 * KMDF invokes this ONLY after FxPkgPnp::PowerD0StartingConnectInterrupt()
 * has already run NotifyResourceObjectsD0() successfully -- that is, after
 * IoConnectInterruptEx accepted every WDFINTERRUPT on this device
 * (powersm.cpp: a failed NotifyResourceObjectsD0 returns
 * WdfDevStatePowerInitialConnectInterruptFailed and this callback is never
 * reached).
 *
 * So reaching here is PROOF that the mailbox interrupt connected, and its
 * absence from the telemetry record -- with stage 15
 * (D0_ENTRY_SUCCEEDED) present -- is proof that the connect is what failed,
 * not this driver. It does nothing else on purpose.
 */
NTSTATUS
AgxkmdEvtDeviceD0EntryPostInterruptsEnabled(
    _In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(Device);
    NTSTATUS initStatus;

    UNREFERENCED_PARAMETER(PreviousState);

    devCtx->StartReachedPostInterrupts = TRUE;
    AgxkmdTelemetryStage(devCtx, APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED,
                         STATUS_SUCCESS);

    /* KickFW is intentionally not followed by a D0Entry busy-wait.  Once KMDF
     * has connected the mailbox line, make one nonblocking observation; a
     * pending token is normal and will be rechecked by the passive mailbox
     * and diagnostic settle paths. It is not a submission prerequisite. */
    if (devCtx->FirmwareBooted) {
        initStatus =
            AgxkmdFirmwareObserveDeviceControlInitialize(devCtx);
        if (initStatus != STATUS_SUCCESS && initStatus != STATUS_PENDING) {
            AgxkmdTelemetryD0EntryFailed(
                devCtx, APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED,
                initStatus);
            return initStatus;
        }
    }

    /* Start the liveness clock only after resources, power, and interrupt
     * connection all succeeded. It publishes telemetry and gates nothing. */
    (VOID)WdfTimerStart(devCtx->StartSettleTimer,
                        WDF_REL_TIMEOUT_IN_MS(AGXKMD_START_SETTLE_MS));
    return STATUS_SUCCESS;
}

NTSTATUS
AgxkmdEvtDeviceD0Exit(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE TargetState)
{
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(Device);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(TargetState);

    /* KMDF also calls D0Exit while unwinding a failed D0Entry. */
    (VOID)WdfTimerStop(devCtx->StartSettleTimer, TRUE);
    /* Disabling the interrupt does not cancel a callback KMDF already queued.
     * Take the same outermost lock as the callback before changing firmware,
     * mailbox, async, queue, or submission lifetime. */
    status = WdfWaitLockAcquire(devCtx->MailboxWorkLock, NULL);
    if (!NT_SUCCESS(status))
        return status;
    devCtx->StartReachedPostInterrupts = FALSE;

    AgxkmdCompletionRetirementKick(devCtx);
    WdfWorkItemFlush(devCtx->CompletionWorkItem);
    if (AgxkmdCompletionRetirementPending(devCtx)) {
        status = STATUS_DEVICE_BUSY;
        goto unlock;
    }
    AgxkmdAsyncSubmissionKick(devCtx);
    WdfWorkItemFlush(devCtx->SubmissionWorkItem);
    if (AgxkmdAsyncSubmissionPending(devCtx)) {
        status = STATUS_DEVICE_BUSY;
        goto unlock;
    }
    AgxkmdDeferredFileCleanupKick(devCtx);
    WdfWorkItemFlush(devCtx->DeferredFileCleanupWorkItem);
    if (AgxkmdDeferredFileCleanupPending(devCtx)) {
        status = STATUS_DEVICE_BUSY;
        goto unlock;
    }
    if (!NT_SUCCESS(AgxkmdQueuePersistentShutdown(devCtx))) {
        status = STATUS_DEVICE_BUSY;
        goto unlock;
    }

    if (devCtx->FirmwareBooted || devCtx->AscCpuStarted ||
        devCtx->RtkitInitialized ||
        devCtx->KernelUatReady)
        AgxkmdFirmwareShutdown(devCtx);

    status = AgxkmdPowerDown(devCtx);

unlock:
    WdfWaitLockRelease(devCtx->MailboxWorkLock);
    return status;
}

/* EVT_WDF_DEVICE_FILE_CREATE (wdfdevice.h) returns VOID, not NTSTATUS -- the
 * callback owns completing Request itself and has no status to hand back to
 * WDF. The original NTSTATUS signature here was a genuine mismatch against
 * agxkmd.h's `EVT_WDF_DEVICE_FILE_CREATE AgxkmdEvtFileCreate;` forward
 * declaration, caught by a real build (MSVC error C2371: redefinition;
 * different basic types) -- see ../../BUILD-STATUS.md "Mechanical fixes". */
VOID
AgxkmdEvtFileCreate(_In_ WDFDEVICE Device, _In_ WDFREQUEST Request, _In_ WDFFILEOBJECT FileObject)
{
    PAGXKMD_FILE_CONTEXT fileCtx = AgxkmdGetFileContext(FileObject);
    WDF_OBJECT_ATTRIBUTES lockAttrs;
    NTSTATUS status;

    RtlZeroMemory(fileCtx, sizeof(*fileCtx));
    fileCtx->WdfDevice = Device;

    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = FileObject;
    status = WdfWaitLockCreate(&lockAttrs, &fileCtx->OperationLock);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }

    status = WdfWaitLockAcquire(
        AgxkmdGetDeviceContext(Device)->TimestampLock, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(Request, status);
        return;
    }
    {
        PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(Device);

        if (devCtx->NextTimestampOwnerId == 0) {
            WdfWaitLockRelease(devCtx->TimestampLock);
            WdfRequestComplete(Request, STATUS_INTEGER_OVERFLOW);
            return;
        }
        fileCtx->TimestampOwnerId = devCtx->NextTimestampOwnerId++;
        WdfWaitLockRelease(devCtx->TimestampLock);
    }

    WdfRequestComplete(Request, STATUS_SUCCESS);
}

VOID
AgxkmdEvtFileClose(_In_ WDFFILEOBJECT FileObject)
{
    PAGXKMD_FILE_CONTEXT fileCtx = AgxkmdGetFileContext(FileObject);
    PAGXKMD_DEVICE_CONTEXT devCtx = AgxkmdGetDeviceContext(fileCtx->WdfDevice);
    uint32_t i;
    NTSTATUS cleanupCaptureStatus;

    /*
     * SUBMIT success transfers lifetime out of the WDFREQUEST, so EvtFileClose
     * cannot assume that this WDF-owned context outlives a WAITING, READY, or
     * PUBLISHED submission.  Snapshot every dependent id into device-owned
     * nonpaged storage before returning.  The worker cancels only reversible
     * work, waits for hardware-owned work, destroys queues, and only then is
     * allowed to unmap bindings/release BOs and VMs.
     */
    cleanupCaptureStatus = AgxkmdDeferredFileCleanupCapture(
        devCtx, fileCtx);
    if (!NT_SUCCESS(cleanupCaptureStatus)) {
        /* Allocation failure is fail-closed: leave the complete ownership
         * graph mapped and visible rather than freeing any page that the GPU
         * might still reference.  This is intentionally loud; it is a safe
         * leak, not an anonymous use-after-free. */
        InterlockedIncrement(
            &devCtx->DiagDeferredFileCleanupCaptureFailures);
        InterlockedAdd(&devCtx->DiagCloseQueuesRetainedBusy,
                       (LONG)fileCtx->OwnedQueueCount);
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "AppleAgxGpu: file-close cleanup snapshot allocation "
                   "failed: 0x%08lx; retaining all queue/VM/BO ownership\n",
                   (ULONG)cleanupCaptureStatus);
    }

    WdfSpinLockAcquire(devCtx->SyncLock);
    for (i = 0; i < fileCtx->OwnedSyncCount; i++) {
        uint32_t handle = fileCtx->OwnedSyncHandles[i];
        int rc = ntasi_kmd_syncobj_destroy(&devCtx->SyncStore, handle);

        if (rc == NTASI_KMD_SYNCOBJ_OK) {
            WdfSpinLockAcquire(devCtx->AsyncLock);
            if (agxkmd_async_forget_handle(
                    &devCtx->AsyncBridge, &devCtx->AsyncFences,
                    handle) != AGXKMD_ASYNC_OK)
                rc = NTASI_KMD_SYNCOBJ_ERR_ARGUMENT;
            WdfSpinLockRelease(devCtx->AsyncLock);
        }
        if (rc != NTASI_KMD_SYNCOBJ_OK && handle != 0 &&
            handle <= NTASI_KMD_SYNCOBJ_MAX_OBJECTS)
            devCtx->DeferredSyncDestroyMask |=
                UINT64_C(1) << (handle - 1u);
    }
    WdfSpinLockRelease(devCtx->SyncLock);
}
