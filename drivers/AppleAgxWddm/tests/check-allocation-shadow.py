#!/usr/bin/env python3
"""Pin the VidMm 4K -> AGX 16K allocation-shadow lifetime."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
MEMORY = (ROOT / "km" / "AppleAgxWddmMemory.c").read_text(encoding="utf-8")
PAGING = (ROOT / "km" / "AppleAgxWddmPaging.c").read_text(encoding="utf-8")
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(encoding="utf-8")
DISPLAY = (ROOT / "km" / "AppleAgxWddmDisplay.c").read_text(encoding="utf-8")
BUILD = (ROOT / "build-macos.sh").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"allocation-shadow: FAIL: {message}")


require(
    '#include "agx_bo_backing.h"' in HEADER
    and "agx-bo-backing-core/agx_bo_backing.c" in BUILD,
    "WDDM stopped compiling the AppleAgxGpu BO layout owner",
)
require(
    "MM_ALLOCATE_FULLY_REQUIRED |" in MEMORY
    and "MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS" in MEMORY
    and "ntasi_agx_bo_pfns_to_uat_pages(" in MEMORY,
    "native 16-KiB backing is not allocated and proven transactionally",
)
require(
    "struct ntasi_agx_bo_shadow_page *ShadowPages" in MEMORY
    and "PAGXW_ALLOCATION_SOURCE_ALIAS SourceAliases" in MEMORY
    and "AllocationShadowStaging" in HEADER,
    "allocation source identity or fixed staging disappeared",
)
require(
    "IoAllocateMdl(" in MEMORY
    and "MmMapLockedPagesSpecifyCache(" in MEMORY
    and "AgxwMemorySourceAliasMatches(alias, page->source_pa)" in MEMORY
    and "KeFlushIoBuffers(alias->Mdl, FALSE, TRUE)" in MEMORY,
    "completion lost its persistent VidMm-source alias or cache flush",
)
require(
    "AGXW_VAPROT_USC" in MEMORY
    and "ntasi_agx_bo_shadow_mark_cpu_authoritative(page)" in MEMORY
    and "page->cpu_authoritative != 0u" in MEMORY,
    "CPU-authored USC pages can become stale after an earlier submission",
)
require(
    "AgxwPrepareAllocationLeafShadowLocked(" in PAGING
    and "AgxwPrepareAllocationLeafShadow64KLocked(" in PAGING,
    "leaf updates bypass the allocation shadow",
)
require(
    "PagingFailureDetail, 171" in MEMORY
    and "PagingFailureDetail, 177" in MEMORY
    and "AGXW_UPDATE_DETAIL_LEAF_4K" in PAGING
    and "PagingFailureDetail, 161" in MEMORY
    and "PagingFailureDetail, 167" in MEMORY
    and ">= 161" in PAGING,
    "allocation-shadow failures collapse before the exact live substage",
)
submit = SUBMIT[SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(") :]
require(
    submit.index("AgxwAcquireAllocationShadowSubmission(")
    < submit.index("ExAcquirePushLockExclusive(&adapter->DeviceLock)"),
    "submission gate is acquired while DeviceLock could block completion",
)
require(
    submit.index("AgxwSubmitApplyShadowRangeLocked(")
    < submit.index("agxw_dma_fetch_command("),
    "the live-VM DMA shadow is not synchronized before command fetch",
)
require(
    submit.index("visibility_irreversible = TRUE")
    < submit.index("AgxwSubmitMarkAttachmentsGpuDirtyLocked(")
    < submit.index("AgxwQueueSubmitTransactionPublishLocked("),
    "submitted attachment dirty ownership is not coupled to publication",
)
require(
    "AgxwFindAllocationShadowPhysicalLocked(" in MEMORY
    and "AgxwSyncAllocationShadowPhysicalForGpuLocked(" in MEMORY
    and "AgxwMarkAllocationShadowPhysicalGpuDirtyLocked(" in MEMORY
    and "AgxwSyncAllocationsForGpuLocked(" not in MEMORY
    and "AgxwMarkAllocationsGpuDirtyLocked(" not in MEMORY,
    "adapter-global shadow copying can overwrite unrelated processes",
)
require(
    "ntasi_agx_uat_walk(" in SUBMIT
    and "AgxwSubmitSyncPlanForGpuLocked(" in submit
    and "AgxwSubmitSyncComputeExecutablesLocked(" in submit,
    "submit ranges are not selected by the exact live VM/UAT mapping",
)
dispatch = COMPLETION[
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomesOwned(") :
    COMPLETION.index("static NTSTATUS AgxwCompletionDispatchOutcomes(")
]
require(
    dispatch.index("AgxwSyncAllocationsForCpuLocked(")
    < dispatch.index("AgxwCompletionNotifyScheduler("),
    "GPU writes can become scheduler-visible before CPU copy-out",
)
require(
    dispatch.index("AgxwQueueSubmitBackingRetireTokenLocked(")
    < dispatch.index("AgxwReleaseAllocationShadowSubmission("),
    "next submit can enter before token backing retires",
)
require(
    "AcceptedSubmissionCount" in MEMORY
    and "AllocationShadowSubmissionOwned" in MEMORY
    and "return STATUS_DEVICE_BUSY;" in MEMORY,
    "DestroyAllocation can free a firmware-visible shadow",
)
require(
    "AgxwCopyAllocationShadowToBufferLocked(" in DISPLAY,
    "display copy reads stale VidMm pages instead of native GPU output",
)
require(
    "allocation_shadow_copy_in_bytes" in HEADER
    or "AllocationShadowCopyInBytes" in HEADER,
    "live shadow traffic is not observable",
)

print("allocation-shadow: OK (shared native backing + serialized coherency)")
