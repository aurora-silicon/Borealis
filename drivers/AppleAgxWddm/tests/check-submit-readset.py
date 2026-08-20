#!/usr/bin/env python3
"""Static ordering/lifetime gate for v3/v4 CPU read sets and D3D12 fences."""

from pathlib import Path

root = Path(__file__).resolve().parents[1]
submit = (root / "km/AppleAgxWddmSubmit.c").read_text()
queue = (root / "km/AppleAgxWddmQueue.c").read_text()
contract = (root / "core/agxw_contract.h").read_text()


def before(text: str, first: str, second: str) -> None:
    a = text.find(first)
    b = text.find(second)
    assert a >= 0, f"missing {first}"
    assert b >= 0, f"missing {second}"
    assert a < b, f"{first} must precede {second}"


assert "AGXW_SUBMIT_PRIVATE_VERSION_V3 3u" in contract
assert "AGXW_SUBMIT_PRIVATE_VERSION_V4 4u" in contract
assert "AGXW_SUBMIT_PRIVATE_VERSION AGXW_SUBMIT_PRIVATE_VERSION_V3" in contract
assert "AGXW_MAX_READ_RANGES_PER_SUBMIT 256u" in contract
assert "AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT 64u" in contract
assert "AGXW_SUBMIT_READ_SET_COMPLETE" in contract

# Regression: the all-CPU write drain and exact DMA range clean/gather must
# happen after the late UMD memcpy but before the first header fetch.
before(submit, "KeIpiGenericCall(AgxwSubmitDrainCpuWriteBuffersIpi",
       "agxw_dma_fetch_command(")
before(submit, "pSubmitCommand->DmaBufferVirtualAddress,\n        (uint64_t)pSubmitCommand->DmaBufferSize,\n        AGXW_SUBMIT_SHADOW_SYNC_TO_GPU",
       "agxw_dma_fetch_command(")

# Declared reads are synchronized before plan guesses and retained before the
# immutable backing is published to firmware.
main = submit[
    submit.rindex("static NTSTATUS AgxwSubmitCommandVirtualInner("):
    submit.index("NTSTATUS AgxwSubmitCommandVirtual(")
]
before(main, "AgxwSubmitSyncDeclaredReadSetLocked(",
       "AgxwSubmitSyncPlanForGpuLocked(")
before(main, "AgxwSubmitRetainDeclaredReadSetLocked(",
       "AgxwQueueSubmitBackingPublishLocked(")
assert "AgxwQueueSubmitBackingValidateReadsLocked" in submit
assert "AgxwQueueSubmitBackingResetReadsLocked" in submit
assert "agxw_submit_private_read_range_count(Private)" in submit
assert "Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V3 &&" in submit
assert "Private->version != AGXW_SUBMIT_PRIVATE_VERSION_V4" in submit

# Both abort and token-retire paths must release read-only shadow references;
# they must never be marked GPU-dirty or copied back as outputs.
assert queue.count("AgxwQueueSubmitReadReleaseLocked(Adapter, Backing);") >= 2
read_start = queue.index("static VOID AgxwQueueSubmitReadReleaseLocked")
read_end = queue.index("NTSTATUS AgxwQueueSubmitBackingRetainReadPhysicalLocked")
read_release = queue[read_start:read_end]
assert "AgxwDereferenceAllocationShadowForSubmissionLocked" in read_release
assert "AgxwMarkAllocationShadowReferenceGpuDirtyLocked" not in read_release

print("submit-readset static gate: PASS")
