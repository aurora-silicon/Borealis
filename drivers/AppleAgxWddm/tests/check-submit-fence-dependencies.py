#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Static integration gate for the D3D12 placement-fence submit contract."""

from pathlib import Path

root = Path(__file__).resolve().parents[1]
header = (root / "km/AppleAgxWddm.h").read_text()
submit = (root / "km/AppleAgxWddmSubmit.c").read_text()
completion = (root / "km/AppleAgxWddmCompletion.c").read_text()
context = (root / "km/AppleAgxWddmContext.c").read_text()
adapter = (root / "km/AppleAgxWddm.c").read_text()
queue = (root / "km/AppleAgxWddmQueue.c").read_text()
contract = (root / "core/agxw_contract.h").read_text()


def before(text: str, first: str, second: str) -> None:
    left = text.find(first)
    right = text.find(second)
    assert left >= 0, f"missing {first}"
    assert right >= 0, f"missing {second}"
    assert left < right, f"{first} must precede {second}"


# The ABI is versioned, bounded, pointer-free, and remains inside the normal
# SubmitCommandVirtual private blob rather than an escape/IOCTL side channel.
for token in (
    "AGXW_CONTRACT_VERSION 3u",
    "AGXW_SUBMIT_PRIVATE_VERSION_V4 4u",
    "AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT 64u",
    "struct agxw_submit_fence_dependency",
    "current_gpu_va",
    "monitored_gpu_va",
    "AGXW_SUBMIT_FENCE_WAIT",
    "AGXW_SUBMIT_FENCE_SIGNAL",
):
    assert token in contract, f"missing v4 contract token: {token}"
assert "sizeof(struct agxw_submit_fence_dependency) == 32" in contract
assert "sizeof(struct agxw_submit_private_v4) == 40" in contract
assert "submit_private_max_version" in contract
assert "Identity.submit_private_max_version" in adapter
assert "AGXW_SUBMIT_PRIVATE_VERSION_V4" in adapter
assert "DxgkDdiEscape" not in contract

# Context creation reserves the complete worst-case v4 vector; no accepted
# runtime record can exceed the DMA pool's private-data allocation.
template = queue[queue.index("ContextInfoTemplate.DmaBufferPrivateDataSize") :]
for token in (
    "sizeof(struct agxw_submit_private_v4)",
    "AGXW_MAX_READ_RANGES_PER_SUBMIT",
    "AGXW_MAX_FENCE_DEPENDENCIES_PER_SUBMIT",
    "AGXW_MAX_SYNCS_PER_SUBMIT",
):
    assert token in template, f"context private-data template omits {token}"

# The entering KMD callback owns the ready fast path. Unsatisfied work is
# deep-copied, accepted without waiting, and later pumped in context FIFO order.
wrapper = submit[submit.rindex("NTSTATUS AgxwSubmitCommandVirtual(") :]
ordered = submit[
    submit.index("static BOOLEAN AgxwSubmitIsOrderedPacket(") :
    submit.index("static NTSTATUS AgxwSubmitFenceDependencyResolveContext(")
]
assert "AGXW_SUBMIT_PRIVATE_VERSION_V3" in ordered
assert "AGXW_SUBMIT_PRIVATE_VERSION_V4" in ordered
assert "AgxwSubmitIsFenceDependencyPacket" not in submit
before(wrapper, "AgxwSubmitFenceDependencyEvaluate(",
       "AgxwSubmitCommandVirtualInner(")
assert "AgxwSubmitIsOrderedPacket(pSubmitCommand)" in wrapper
assert "case AGXW_SUBMIT_FENCE_PENDING:" in wrapper
assert "AgxwSubmitFenceDependencyAllocate(context, pSubmitCommand)" in wrapper
assert "adapter, record, TRUE, TRUE" in wrapper
assert "status = STATUS_SUCCESS;" in wrapper
assert "KeDelayExecutionThread" not in wrapper

pump = submit[
    submit.index("ULONG AgxwSubmitFenceDependencyPump(") :
    submit.index("BOOLEAN AgxwSubmitFenceDependencyAbort(")
]
for token in (
    "context->FenceDependencyHead == candidate",
    "!context->FenceDependencyActive",
    "AgxwSubmitFenceDependencyEvaluate(",
    "AgxwSubmitCommandVirtualInner(",
    "AgxwSubmitFenceDependencyFaultAccepted(",
):
    assert token in pump, f"dependency pump omits {token}"
before(pump, "RemoveEntryList(&record->AdapterLink);",
       "AgxwSubmitCommandVirtualInner(")

# The existing PASSIVE completion owner is both the low-latency wake and the
# bounded poll fallback for external CPU signals. A second pass after event
# draining lets one queue's GPU signal immediately release another queue.
worker = completion[
    completion.index("static VOID AgxwCompletionHardwarePollWorker") :
    completion.index("VOID AgxwCompletionNotePagingActivity")
]
assert worker.count("AgxwSubmitFenceDependencyPump(adapter);") == 2
before(worker, "AgxwCompletionDrainApplicationRing(adapter);",
       "/* A just-drained GPU signal")
assert completion.count("FenceDependencyPendingCount") >= 3
assert "AgxwCompletionKickFenceDependencies" in completion

# Stop closes the shared submit gate, waits for active direct/pump owners, then
# faults every accepted deferred scheduler fence while notification is open.
close = adapter[
    adapter.index("static NTSTATUS AgxwCloseAndDrainSubmissions") :
    adapter.index("static VOID AgxwReopenSubmissionsAfterReversibleStopFailure")
]
before(close, "InterlockedExchange(&Adapter->SubmitStopping, 1)",
       "AgxwSubmitFenceDependencyAbort(Adapter)")
before(close, "&Adapter->SubmitInFlight, 0, 0);",
       "AgxwSubmitFenceDependencyAbort(Adapter)")
assert "AgxwSubmitFenceDependencyContextIdle(adapter, context)" in context
assert "AgxwSubmitFenceDependencyInitialize(adapter);" in adapter
assert "FenceDependencyLock" in header
assert "FenceDependencyHead" in header

print("submit-fence-dependencies static gate: PASS")
