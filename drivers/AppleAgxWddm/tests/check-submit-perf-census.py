#!/usr/bin/env python3
"""Static gate for the v103 count-only UMA submission cost census."""

from pathlib import Path

root = Path(__file__).resolve().parents[1]
contract = (root / "core/agxw_contract.h").read_text()
header = (root / "km/AppleAgxWddm.h").read_text()
caps = (root / "km/AppleAgxWddmCaps.c").read_text()
submit = (root / "km/AppleAgxWddmSubmit.c").read_text()
queue = (root / "km/AppleAgxWddmQueue.c").read_text()
probe = (root / "tools/agxw-memory-probe.c").read_text()

assert "AGXW_PAGING_DIAGNOSTICS_VERSION 120u" in contract
assert "sizeof(struct agxw_paging_diagnostics) == 11504" in contract
assert "submit_perf_qpc_frequency" in contract
assert "submit_perf_writeback_ticks" in contract
assert "SubmitPerfCalls" in header
assert "SubmitPerfWritebackTicks" in header
assert "sizeof(AGXW_ADAPTER) == 0x58de0u" in header
assert "submit_perf_writeback_batch_successes" in contract
assert "SubmitPerfWritebackBatchSuccesses" in header
assert "submit_perf_writeback_deferred_refs" in contract
assert "submit_perf_writeback_canonical_refs" in contract
assert "SubmitPerfWritebackDeferredRefs" in header
assert "SubmitPerfWritebackCanonicalRefs" in header

# Level 1 must remain scalar only: a single QPC pair surrounds each complete
# stage, while the page loops merely increment local counters.
read_set = submit[
    submit.index("static NTSTATUS AgxwSubmitSyncDeclaredReadSetLocked") :
    submit.index("static NTSTATUS AgxwSubmitRetainReadRangeLocked")
]
assert read_set.count("KeQueryPerformanceCounter(NULL)") == 2
assert "SubmitPerfReadSetTicks" in read_set
assert "measure ? &perf : NULL" in read_set

read_retain = submit[
    submit.index("static NTSTATUS AgxwSubmitRetainDeclaredReadSetLocked") :
    submit.index("static VOID AgxwSubmitCountAttachmentWriteSet")
]
assert read_retain.count("KeQueryPerformanceCounter(NULL)") == 2
assert "SubmitPerfReadRetainTicks" in read_retain

write_retain = submit[
    submit.index("static NTSTATUS AgxwSubmitRetainAttachmentsWritebackLocked") :
    submit.index("static NTSTATUS AgxwSubmitSyncDeclaredReadSetLocked")
]
assert write_retain.count("KeQueryPerformanceCounter(NULL)") == 2
assert "SubmitPerfWriteRetainTicks" in write_retain

writeback = queue[
    queue.index("AgxwQueueSubmitBackingFinalizeWritebackTokenLocked") :
    queue.index("static NTSTATUS AgxwQueueSubmitScenesReleaseLocked")
]
assert writeback.count("KeQueryPerformanceCounter(NULL)") == 2
assert "SubmitPerfWritebackTicks" in writeback
assert "WritebackOrderPhysical" in writeback
assert "SubmitPerfWritebackBatchRefs" in queue

assert "AGXW_COPY_PERF_U64" in caps
assert "SUBMIT_PERF_READ" in probe
assert "SUBMIT_PERF_WRITE" in probe
assert "SUBMIT_PERF_WRITE_BATCH" in probe
assert "SUBMIT_PERF_WRITE_AUTHORITY" in probe
assert "SUBMIT_READSET_REUSE" in probe
assert "SUBMIT_BACKING_REUSE" in probe
assert "AgxwSubmitObserveReadSetReuseLocked" in submit
assert "SubmitReadSetBackingMatches" in header

print("submit performance census static gate: PASS")
