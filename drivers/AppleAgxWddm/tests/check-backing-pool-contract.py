#!/usr/bin/env python3
"""Static fail-closed gate for the resource-15 AGBP backing-pool lifetime."""

from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]
MEMORY = (ROOT / "km/AppleAgxWddmMemory.c").read_text()
HARDWARE = (ROOT / "km/AppleAgxWddmHardware.c").read_text()
PAGING = (ROOT / "km/AppleAgxWddmPaging.c").read_text()
PNP = (ROOT / "km/AppleAgxWddm.c").read_text()
HEADER = (ROOT / "km/AppleAgxWddm.h").read_text()
CAPS = (ROOT / "km/AppleAgxWddmCaps.c").read_text()
CONTRACT = (ROOT / "core/agxw_contract.h").read_text()
PROBE = (ROOT / "tools/agxw-memory-probe.c").read_text()
RESOURCES = (ROOT / "core/agxw_resources.c").read_text()
RESOURCE_HEADER = (ROOT / "core/agxw_resources.h").read_text()
KERNEL_SOURCES = "\n".join(
    path.read_text() for path in sorted((ROOT / "km").glob("AppleAgxWddm*.c"))
)

checks = 0


def require(condition: bool, message: str) -> None:
    global checks
    checks += 1
    if not condition:
        raise SystemExit(f"backing-pool-contract: FAIL: {message}")


def function_body(source: str, name: str) -> str:
    match = re.search(rf"\b{name}\s*\([^;]*?\)\s*\{{", source, re.S)
    if match is None:
        raise SystemExit(f"backing-pool-contract: FAIL: missing {name}")
    opening = source.find("{", match.start())
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening : index + 1]
    raise SystemExit(f"backing-pool-contract: FAIL: unterminated {name}")


require(
    "AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX" in RESOURCE_HEADER
    and "NTASI_AGX_RESOURCE_COUNT + ASI_DISP_DCP_MEMORY_RESOURCE_COUNT"
    in RESOURCE_HEADER,
    "resource 15 must follow the exact AGX+DCP+framebuffer memory prefix",
)
require(
    "AGXW_RESOURCE_MEMORY_CACHEABLE_FLAG UINT32_C(0x20)"
    in RESOURCE_HEADER
    and "flags != AGXW_RESOURCE_MEMORY_CACHEABLE_FLAG" in RESOURCES,
    "resource 15 must be exactly cacheable",
)
require(
    "MmAllocatePagesForMdlEx" not in KERNEL_SOURCES,
    "AppleAgxWddm must never return to runtime OS physical-page allocation",
)
require(
    "AGXW_BACKING_POOL_CACHED_PAGE_COUNT" in HEADER
    and "AGXW_BACKING_POOL_NONCACHED_FIRST_PAGE" in HEADER
    and "BackingPoolNonCachedData" in HEADER,
    "AGBP must expose disjoint cached/noncached cache-class zones",
)
require(
    "agxw_backing_pool_zone_stats(" in MEMORY
    and "AgxwMemoryLock(Adapter)" in function_body(
        MEMORY, "AgxwFillMemoryDiagnostics"
    )
    and "AgxwMemoryUnlock(Adapter)" in function_body(
        MEMORY, "AgxwFillMemoryDiagnostics"
    ),
    "backing-pool bitmap diagnostics must be computed under DeviceLock",
)
require(
    all(
        field in CONTRACT
        for field in (
            "backing_pool_lease_count",
            "backing_pool_leased_pages",
            "backing_pool_high_water_pages",
            "backing_pool_lease_failures",
            "backing_pool_cached_largest_free_run",
            "backing_pool_noncached_largest_free_run",
            "create_allocation_failure_stage",
            "create_allocation_failure_status",
            "create_allocation_failure_requested_size_low",
            "create_allocation_failure_cache_class",
        )
    )
    and "AgxwFillMemoryDiagnostics(Adapter, diagnosticsOutput);" in CAPS,
    "v52 paging ABI must export pool pressure and allocation failure state",
)
require(
    'if (diagnostics.version >= 52u)' in PROBE
    and 'printf("BACKING_POOL leases=%"' in PROBE
    and 'printf("CREATE_ALLOCATION_FAILURE count=%"' in PROBE,
    "memory probe must print the v52 backing/admission diagnostics",
)
create = function_body(MEMORY, "AgxwCreateAllocationImpl")
record_create = function_body(MEMORY, "AgxwRecordCreateAllocationFailure")
require(
    "AGXW_CREATE_ALLOCATION_FAILURE_FALLBACK_PROVISION" in create
    and "AGXW_CREATE_ALLOCATION_FAILURE_ADMISSION_LIMIT" in create
    and "CreateAllocationFailureRequestedSizeLow" in record_create
    and "CreateAllocationFailureCacheClass" in record_create,
    "CreateAllocation failures must retain exact stage/size/cache-class data",
)
require(
    re.search(
        r"inventory\.memory_count\s*==\s*"
        r"AGXW_RESOURCE_BACKING_POOL_MEMORY_INDEX",
        HARDWARE,
    ) is not None
    and "backing_pool.length !=\n"
    "            AGXW_BACKING_POOL_V1_RESERVATION_SIZE" in HARDWARE,
    "hardware collection must retain exact resource-15 range and size",
)
require(
    "ntasi_agx_carveout_classify" in HARDWARE
    and "gpu-backing-pool" in HARDWARE
    and "AgxwAcquireBackingPool(" in HARDWARE,
    "StartDevice must exclude resource 15 from OS DRAM before mapping it",
)

for forbidden in (
    "MmAllocatePagesForMdlEx",
    "Alias.CpuAddress",
    "Alias->CpuAddress",
    "alias->CpuAddress",
    "ReservedAddress",
    "SubmissionWriterCount",
):
    require(forbidden not in MEMORY, f"persistent fallback lifetime remains: {forbidden}")

require(
    MEMORY.count("MmAllocateMappingAddress(") == 1
    and "MmAllocateMappingAddress("
    in function_body(MEMORY, "AgxwAcquireBackingPool"),
    "only StartDevice may reserve the bounded alias scratch windows",
)
acquire_pool = function_body(MEMORY, "AgxwAcquireBackingPool")
require(
    acquire_pool.index(
        "Range->length != AGXW_BACKING_POOL_V1_RESERVATION_SIZE"
    )
    < acquire_pool.index("MmMapIoSpaceEx("),
    "resource geometry must fail closed before mapping physical memory",
)
require(
    "PAGE_READWRITE | PAGE_NOCACHE" in acquire_pool
    and "cached_mapping" in acquire_pool
    and "noncached_mapping" in acquire_pool
    and "MmMapIoSpaceEx(" in acquire_pool,
    "StartDevice must map disjoint pool cache classes exactly once",
)
cache_class = function_body(MEMORY, "AgxwBackingPoolCacheClass")
require(
    "CacheType == MmCached" in cache_class
    and "CacheType == MmNonCached" in cache_class
    and "BackingPoolData" in cache_class
    and "BackingPoolNonCachedData" in cache_class,
    "every lease must select exactly one cache-class mapping",
)
kernel_allocate = function_body(
    MEMORY, "AgxwBackingPoolAllocateKernelLocked"
)
kernel_release = function_body(
    MEMORY, "AgxwBackingPoolReleaseKernelLocked"
)
lease_locked = function_body(MEMORY, "AgxwBackingPoolLeaseLocked")
elastic_allocate = function_body(
    MEMORY, "AgxwBackingPoolElasticAllocateLocked"
)
elastic_allocate_unlocked = function_body(
    MEMORY, "AgxwBackingPoolElasticAllocate"
)
fallback_provision = function_body(
    MEMORY, "AgxwMemoryFallbackRecordsProvision"
)
require(
    "AgxwBackingPoolLeaseLocked(" in kernel_allocate
    and "MmInitializeMdl(" in kernel_allocate
    and "MDL_PAGES_LOCKED" in kernel_allocate
    and "AgxwBackingPoolReleaseLocked(" in kernel_release,
    "firmware/RTKit/queue backing must use one adapter-owned range lease",
)
require(
    "CacheType == MmCached && AllowCachedSpill" in lease_locked
    and "spill_first + spillable_pages - PageCount" in lease_locked,
    "cached spill must be explicit and remain outside the noncached donor reserve",
)
require(
    "BOOLEAN page_mapped = CpuPages != NULL" in elastic_allocate
    and "if (page_mapped)" in elastic_allocate
    and "CpuPages[native_index]" in elastic_allocate
    and "if (!page_mapped)" in elastic_allocate
    and "MmMapLockedPagesSpecifyCache(" in elastic_allocate,
    "elastic backing must support per-native-page CPU views beyond the MDL size ceiling",
)
require(
    "AgxwMemoryLock(Adapter)" in elastic_allocate_unlocked
    and "AgxwBackingPoolElasticAllocateLocked(" in elastic_allocate_unlocked
    and "AgxwMemoryUnlock(Adapter)" in elastic_allocate_unlocked,
    "the public elastic allocator must serialize the adapter-owned list",
)
require(
    "AgxwBackingPoolElasticAllocate(" in fallback_provision
    and "AgxwBackingPoolElasticAllocateLocked(" not in fallback_provision,
    "CreateAllocation fallback provisioning must not mutate the elastic list unlocked",
)
for source_name in (
    "AppleAgxWddmQueue.c",
    "AppleAgxWddmFirmware.c",
    "AppleAgxWddmRtkit.c",
):
    source = (ROOT / "km" / source_name).read_text()
    require(
        "AgxwBackingPoolAllocateKernel" in source
        and "AgxwBackingPoolReleaseKernel" in source,
        f"{source_name} must use the common AGBP kernel allocator",
    )
map_helper = function_body(MEMORY, "AgxwMemorySourceAliasMapLocked")
unmap_helper = function_body(MEMORY, "AgxwMemorySourceAliasUnmapLocked")
require(
    MEMORY.count("MmMapLockedPagesWithReservedMapping(") == 1
    and "MmMapLockedPagesWithReservedMapping(" in map_helper,
    "raw reserved mappings must be confined to the scratch-map helper",
)
require(
    MEMORY.count("MmUnmapReservedMapping(") == 1
    and "MmUnmapReservedMapping(" in unmap_helper,
    "raw reserved unmaps must be confined to the scratch-unmap helper",
)
require(
    "KeGetCurrentIrql() > APC_LEVEL" in map_helper
    and "KeGetCurrentIrql() > APC_LEVEL" in unmap_helper
    and "AllocationSourceAliasScratchMask" in map_helper
    and "AllocationSourceAliasScratchMask" in unmap_helper,
    "scratch map/unmap must enforce push-lock-valid IRQL and exclusive slots",
)
require(
    "#define AGXW_SOURCE_ALIAS_SCRATCH_COUNT 2u" in HEADER,
    "exactly two adapter scratch windows are permitted",
)

scratch_consumers = (
    "AgxwMemoryGatherSourcePageLocked",
    "AgxwMemoryCopyShadowBytesToSourcePageLocked",
    "AgxwMemoryCopyShadowBytesCommittedLocked",
    "AgxwCaptureAllocationShadowSourceForDiagnosticsLocked",
    "AgxwFinalizeAllocationShadowReferenceLocked",
    "AgxwCddCopyFallbackRowLocked",
    "AgxwCddFillFallbackRowLocked",
    # The display-reference path's scratch mapping moved into this helper so a
    # cache-hit re-present can redo the copy; the pairing invariant follows it.
    "AgxwMemoryCopyPrimaryIntoFallbackBackingLocked",
)
for name in scratch_consumers:
    body = function_body(MEMORY, name)
    require(
        "AgxwMemorySourceAliasMapLocked(" in body
        and "AgxwMemorySourceAliasUnmapLocked(" in body,
        f"{name} must map and unmap in one lexical function",
    )
    lease_span = body[
        body.index("AgxwMemorySourceAliasMapLocked(") :
        body.rindex("AgxwMemorySourceAliasUnmapLocked(")
    ]
    require(
        all(
            forbidden not in lease_span
            for forbidden in (
                "AgxwMemoryUnlock(",
                "ExReleasePushLock",
                "AcceptedSubmissionCount",
                "SubmissionPublicationInFlight",
                "DisplayReferenceCount",
            )
        ),
        f"{name} must not carry a scratch lease across ownership/publication",
    )

compat_copy = function_body(
    MEMORY, "AgxwMemoryCopyCompleteFallbackToBufferLocked"
)
require(
    "backing->CpuAddress" in compat_copy
    and "KeFlushIoBuffers(backing->Mdl, TRUE, TRUE)" in compat_copy
    and "AgxwMemoryCopySourceToShadowPageLocked(" in compat_copy
    and "AgxwMemorySourceAliasMapLocked(" in compat_copy
    and "AgxwMemorySourceAliasUnmapLocked(" in compat_copy
    and "MmMapLockedPagesWithReservedMapping(" not in compat_copy,
    "display compatibility fallback must refresh from the alias then read stable AGBP backing",
)

cdd_execute = function_body(MEMORY, "AgxwExecuteCddPresentInternal")
require(
    cdd_execute.index("AgxwMemoryLock(Adapter)")
    < min(
        cdd_execute.index("AgxwCddCopyFallbackRowLocked("),
        cdd_execute.index("AgxwCddFillFallbackRowLocked("),
    )
    < cdd_execute.rindex("AgxwMemoryUnlock(Adapter)"),
    "CDD source/destination scratch use must stay serialized by DeviceLock",
)
paging_lock = function_body(PAGING, "AgxwPagingLock")
paging_build = function_body(PAGING, "AgxwBuildPagingBuffer")
require(
    "ExAcquirePushLockExclusive(&Adapter->DeviceLock)" in paging_lock
    and paging_build.index("AgxwPagingLock(adapter)")
    < paging_build.index("AgxwUpdatePageTable(")
    < paging_build.rindex("AgxwPagingUnlock(adapter)"),
    "paging source gather must stay serialized by DeviceLock",
)

release = function_body(MEMORY, "AgxwBackingPoolReleaseLocked")
require(
    release.index("RtlZeroMemory(")
    < release.index("RtlClearBits("),
    "the exact allocation lease must be zeroed before its bitmap bits clear",
)
require(
    "RtlNumberOfSetBitsInRange(" in release
    and "FirstPage > Adapter->BackingPoolPageCount - PageCount" in release,
    "release must prove exact range ownership before zero/free",
)
destroy = function_body(MEMORY, "AgxwDestroyBackingPool")
require(
    all(
        token in destroy
        for token in (
            "AllocationList != NULL",
            "BackingPoolLeaseCount",
            "BackingPoolLeasedPages",
            "AllocationSourceAliasScratchMask",
            "RtlNumberOfSetBits",
            "MmUnmapIoSpace",
        )
    ),
    "Remove must refuse to unmap while allocations, leases, or scratch exist",
)
remove = function_body(PNP, "AgxwRemoveDevice")
require(
    remove.index("AppleDisplayLibraryRemoveEmbedded")
    < remove.index("AgxwDestroyAllocationFallbackPool")
    < remove.index("AgxwDestroyBackingPool")
    < remove.index("AgxwDestroyQueueBackend"),
    "pool teardown must follow display drain and precede adapter destruction",
)
require(
    PNP.count("AgxwDestroyBackingPool(adapter)") == 1
    and "AgxwDestroyBackingPool" not in HARDWARE,
    "Stop/start unwind must retain AGBP; only Remove may destroy it",
)
require(
    "AgxwInitializeAllocationFallbackPool(Adapter)" not in PAGING,
    "AddDevice must not provision fallback state before resource 15 is mapped",
)

print(f"backing-pool-contract: OK ({checks} checks)")
