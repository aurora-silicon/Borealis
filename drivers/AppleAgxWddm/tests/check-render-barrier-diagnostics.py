#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Static gate for append-only, observation-only render barrier telemetry."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
CONTRACT = (ROOT / "core" / "agxw_contract.h").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
SUBMIT = (ROOT / "km" / "AppleAgxWddmSubmit.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
PROBE = (ROOT / "tools" / "agxw-memory-probe.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"render-barrier-diagnostics: FAIL: {message}")


def function_body(text: str, signature: str, next_signature: str) -> str:
    start = text.index(signature)
    end = text.index(next_signature, start + len(signature))
    return text[start:end]


require(
    "#define AGXW_PAGING_DIAGNOSTICS_VERSION 99u" in CONTRACT
    and "sizeof(struct agxw_paging_diagnostics) == 9472" in CONTRACT,
    "current diagnostics ABI version/size is not pinned",
)
require(
    CONTRACT.index("reserved_v29_tail")
    < CONTRACT.index("render_plan_command_index")
    < CONTRACT.index("render_barrier_destination_barrier_stamp"),
    "v30 topology did not append after the complete v29 prefix",
)
for token in (
    "render_plan_explicit_barrier_mask",
    "render_plan_explicit_barrier_index",
    "render_init_predicted",
    "render_init_actual_mask_low",
    "render_reserved_ring_count",
    "render_materialized_ring_count",
    "render_vertex_ring_role",
    "render_vertex_ring_dva_low",
    "render_scheduler_fence_low",
    "render_barrier_source_owner_queue",
    "render_barrier_source_owner_generation",
    "render_barrier_source_pipe",
    "render_barrier_source_slot",
    "render_barrier_source_target_stamp",
    "render_barrier_source_driver_stamp",
    "render_barrier_source_firmware_stamp",
    "render_barrier_destination_slot",
    "render_barrier_destination_start_stamp",
    "render_barrier_destination_target_stamp",
):
    require(token in CONTRACT, f"contract misses {token}")

pair = function_body(
    QUEUE,
    "NTSTATUS AgxwQueueDiagReadEventStampPairLocked(",
    "static NTSTATUS AgxwQueueSubmitGlobalPrepareLocked(",
)
require(
    "NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS" in pair
    and "NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS" in pair,
    "paired read does not resolve both exact event arrays",
)
last_invalidate = pair.rindex("KeFlushIoBuffers(")
barrier = pair.index("KeMemoryBarrier();", last_invalidate)
driver_read = pair.index("*DriverStamp =", barrier)
firmware_read = pair.index("*FirmwareStamp =", driver_read)
require(
    last_invalidate < barrier < driver_read < firmware_read,
    "stamp arrays are read before the device-to-CPU cache barrier",
)

topology = function_body(
    SUBMIT,
    "static VOID AgxwSubmitDiagCaptureRenderTopologyLocked(",
    "static VOID AgxwSubmitDiagCaptureRenderMaterializedLocked(",
)
for token in (
    "command->explicit_barrier_mask",
    "command->explicit_barrier_index[index]",
    "Transaction->reservation.prior_event_slot[index]",
    "Transaction->reservation.prior_event_stamp[index]",
    "Transaction->reservation.command_count[index]",
    "Transaction->materialized.ring_count[index]",
    "Transaction->materialized.ring_dva[0][index]",
    "AgxwQueueDiagReadEventStampPairLocked(",
    "Memory->commands[CommandIndex].emit_init_buffer",
):
    require(token in topology, f"topology capture misses {token}")
require(
    "if (!NT_SUCCESS(stamp_status))" not in topology
    and "return stamp_status" not in topology,
    "diagnostic stamp-read failure changes submit control flow",
)

capture = function_body(
    SUBMIT,
    "static VOID AgxwSubmitDiagCaptureRenderMaterializedLocked(",
    "static NTSTATUS AgxwSubmitScenesRollbackLocked(",
)
topology_capture = capture.index("AgxwSubmitDiagCaptureRenderTopologyLocked(")
generation_publish = capture.rindex("SubmitRenderGeneration")
require(
    topology_capture
    < capture.index("KeMemoryBarrier();", topology_capture)
    < generation_publish,
    "sticky generation is not published after the complete v30 record",
)
ddi = SUBMIT[
    SUBMIT.rindex("static NTSTATUS AgxwSubmitCommandVirtualInner(") :
    SUBMIT.index("NTSTATUS AgxwSubmitCommandVirtual(")
]
require(
    ddi.index("AgxwQueueSubmitTransactionMaterializeLocked(")
    < ddi.index("AgxwSubmitDiagCaptureRenderMaterializedLocked(")
    < ddi.index("AgxwQueueSubmitBackingPublishLocked("),
    "render topology is not captured in the reversible pre-publication window",
)
require(
    "pSubmitCommand->SubmissionFenceId" in
    ddi[ddi.index("AgxwSubmitDiagCaptureRenderMaterializedLocked(") :
        ddi.index("AgxwQueueSubmitBackingPublishLocked(")],
    "scheduler fence is not carried into the sticky render record",
)

for token in (
    "SubmitRenderPlanExplicitBarrierMask",
    "SubmitRenderBarrierSourceDriverStamp",
    "SubmitRenderBarrierSourceFirmwareStamp",
    "SubmitRenderVertexRingDvaLow",
    "SubmitRenderSchedulerFenceLow",
):
    require(token in HEADER and token in CAPS, f"KMD/Caps misses {token}")
require(
    'if (diagnostics.version >= 30u)' in PROBE
    and 'SUBMIT_RENDER_TOPOLOGY' in PROBE
    and 'SUBMIT_RENDER_VERTEX_RING' in PROBE
    and 'SUBMIT_RENDER_BARRIER' in PROBE,
    "memory probe does not decode the complete v30 topology",
)

print("render-barrier-diagnostics: OK")
