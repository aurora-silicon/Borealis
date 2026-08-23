#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin the Asahi-style in-place TDR halt boundary and fail-closed fallback."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
RECOVERY = (ROOT / "km" / "AppleAgxWddmRecovery.c").read_text(
    encoding="utf-8"
)
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(
    encoding="utf-8"
)
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
QUEUE_CORE = (
    ROOT.parent / "AppleAgxGpu" / "cores" / "agx-cmdstream-core" /
    "agx_queue.c"
).read_text(encoding="utf-8")
RECOVERY_TEST = (
    ROOT.parent / "AppleAgxGpu" / "cores" / "agx-recovery-core" /
    "test_agx_recovery.c"
).read_text(encoding="utf-8")
CONTRACT = (ROOT / "core" / "agxw_contract.h").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
PROBE = (ROOT / "tools" / "agxw-memory-probe.c").read_text(encoding="utf-8")
FIRMWARE = (ROOT / "km" / "AppleAgxWddmFirmware.c").read_text(
    encoding="utf-8"
)
BUILD = (ROOT / "build-macos.sh").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"tdr-inplace-recovery: FAIL: {message}")


def function(source: str, name: str) -> str:
    match = re.search(
        rf"^[A-Za-z_][A-Za-z0-9_\s*]*\b{name}\s*\([^;]*?\)\s*\{{",
        source,
        re.S | re.M,
    )
    require(match is not None, f"missing function {name}")
    cursor = match.end() - 1
    depth = 0
    while cursor < len(source):
        if source[cursor] == "{":
            depth += 1
        elif source[cursor] == "}":
            depth -= 1
            if depth == 0:
                return source[match.start() : cursor + 1]
        cursor += 1
    raise SystemExit(f"tdr-inplace-recovery: FAIL: unterminated {name}")


reset = function(DRIVER, "AgxwResetFromTimeout")
require(
    reset.index("AgxwTryInPlaceTdrRecovery")
    < reset.index("agxw_tdr_reset_disposition_make")
    < reset.index("TdrRecoveryFallbackAttempts")
    < reset.index("AgxwQuiesceGpuDmaFailStop"),
    "ResetFromTimeout does not try firmware halt before physical ASC STOP",
)
require(
    "AGXW_TDR_RESET_PHYSICAL_STOP" in reset,
    "ResetFromTimeout can defer physical no-DMA when a host owner is held",
)

restart = function(DRIVER, "AgxwRestartFromTimeout")
require(
    restart.index("agxw_tdr_restart_disposition_make")
    < restart.index("AgxwTryInPlaceTdrRecovery")
    < restart.index("AgxwRestartInPlaceGpuEpoch")
    < restart.rindex("AgxwFinalizeTdrFailStop"),
    "RestartFromTimeout does not select halt/resume before terminal fail-stop",
)
require(
    "AgxwRestartRetainedGpuEpoch" not in restart
    and "AgxwRestartAscCpuRetained" not in restart,
    "RestartFromTimeout can still fabricate an epoch after physical STOP",
)

prepare = function(DRIVER, "AgxwPrepareInPlaceTdrBoundary")
for token in (
    "PagingPoisoned",
    "CompletionPoisoned",
    "MailboxPoisoned",
    "MailboxQuiescing",
    "AgxwNoteFirmwareDown(Adapter)",
    "AgxwTdrTransientOwnersIdle",
):
    require(token in prepare, f"in-place producer quiesce omits {token}")
require(
    prepare.index("PagingPoisoned") < prepare.index("AgxwTdrTransientOwnersIdle"),
    "in-place recovery waits for owners before closing producers",
)
for forbidden in ("ntasi_asc_cpu_stop", "apple_pmgr_gpu_power_down"):
    require(forbidden not in prepare, f"in-place preparation invokes {forbidden}")

adapter = function(RECOVERY, "AgxwRecoveryHaltResume")
clear_case = adapter[
    adapter.index("case NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED") :
    adapter.index("case NTASI_AGX_RECOVERY_ACTION_SET_RESUME")
]
require(
    clear_case.index("HaltedCallback")
    < clear_case.index("fw_status->halted = 0u")
    < clear_case.index("TdrFirmwareHalted, 0"),
    "HALTED callback is not wholly inside the fresh halted observation",
)
require(
    "if (!NT_SUCCESS(boundary_status))" in clear_case
    and "performed = FALSE" in clear_case
    and clear_case.index("performed = FALSE")
        < clear_case.index("fw_status->halted = 0u"),
    "failed HALTED callback can still clear halted or publish resume",
)

boundary = function(DRIVER, "AgxwInPlaceTdrHaltedBoundary")
ordered = (
    "TdrFirmwareHalted, 1",
    "AgxwCompletionAbandonAfterDmaStopLocked",
    "AgxwCompletionDiscardEventTailAfterFirmwareHaltLocked",
    "AgxwQueuePrepareInPlaceFirmwareEpochLocked",
    "MailboxRingHead",
    "ApplicationRingHead",
)
cursor = -1
for token in ordered:
    next_cursor = boundary.find(token, cursor + 1)
    require(next_cursor > cursor, f"HALTED boundary omits/misorders {token}")
    cursor = next_cursor
for forbidden in (
    "ntasi_asc_cpu_stop",
    "AgxwPowerCycleGpuRetained",
    "AgxwFirmwareRebuildRetainedGraph",
):
    require(forbidden not in boundary, f"HALTED boundary invokes {forbidden}")

abandon = function(COMPLETION, "AgxwCompletionAbandonAfterDmaStopLocked")
for token in (
    "physical_stop",
    "firmware_halted",
    "TdrFirmwareHalted",
    "ntasi_asc_cpu_running",
    "(!physical_stop && !firmware_halted)",
):
    require(token in abandon, f"abandon proof predicate omits {token}")

discard = function(
    COMPLETION, "AgxwCompletionDiscardEventTailAfterFirmwareHaltLocked"
)
require(
    discard.index("TdrFirmwareHalted")
    < discard.index("NTASI_AGX_CHANSTATE_WPTR")
    < discard.index("RtlCopyMemory(state + NTASI_AGX_CHANSTATE_RPTR"),
    "stale Event tail is not discarded only under HALTED proof",
)
require(
    "EventChannelReady" in discard
    and "channel = &Adapter->EventChannel" in discard
    and "channel_layout_make" not in discard,
    "HALTED Event discard rebuilds the full layout on the TDR stack",
)
firmware_queue = function(FIRMWARE, "AgxwFirmwareQueueDeviceControl")
require(
    firmware_queue.index("event_channel =")
    < firmware_queue.index("Adapter->EventChannel = *event_channel")
    < firmware_queue.index("Adapter->EventChannelReady = TRUE"),
    "firmware stage does not validate and freeze the compact Event entry",
)

queue_prepare = function(QUEUE, "AgxwQueuePrepareInPlaceFirmwareEpochLocked")
for token in (
    "TdrFirmwareHalted",
    "state->Poisoned",
    "PendingBacking",
    "ntasi_agx_queue_resume_after_halt",
    "TdrInPlaceRecoveryPrepared",
):
    require(token in queue_prepare, f"queue prepare omits {token}")
require(
    "state->Poisoned = FALSE" not in queue_prepare,
    "queue backend becomes live before resume and RestartFromTimeout",
)

queue_resume = function(QUEUE_CORE, "ntasi_agx_queue_resume_after_halt")
for token in (
    "queue->faulted = false",
    "p->event_slot",
    "queue->pipes[pipe].is_new = true",
):
    require(token in queue_resume, f"portable queue halt-resume omits {token}")
for forbidden in ("memset(queue", "queue->pipes[pipe].wptr = 0"):
    require(forbidden not in queue_resume,
            f"portable queue halt-resume rewinds retained state via {forbidden}")

inplace_restart = function(DRIVER, "AgxwRestartInPlaceGpuEpoch")
require(
    inplace_restart.index("AgxwQueuePublishInPlaceFirmwareEpochLocked")
    < inplace_restart.index("FirmwareBooted = TRUE")
    < inplace_restart.index("CompletionPoisoned, 0")
    < inplace_restart.index("MailboxQuiescing, 0"),
    "Restart publishes producer liveness before total retained-epoch proof",
)
require(
    inplace_restart.index("AGXW_TDR_RECOVERY_STAGE_LIVE")
    < inplace_restart.index("TdrInPlaceRecoverySuccesses")
    and "TdrInPlaceRecoverySuccesses" not in function(
        DRIVER, "AgxwTryInPlaceTdrRecovery"
    ),
    "in-place success is counted before the retained epoch is live",
)

# Core fault injection proves either ordered write can fail without retrying a
# partially published handshake. The Windows callback adds a third injected
# failure point before CLEAR_HALTED and reports it as performed=false above.
require(
    "NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED" in RECOVERY_TEST
    and "NTASI_AGX_RECOVERY_ACTION_SET_RESUME" in RECOVERY_TEST
    and "a failed CLEAR_HALTED is terminal" in RECOVERY_TEST
    and "a half-published handshake is terminal" in RECOVERY_TEST,
    "portable ordered-write fault injection is absent",
)

require(
    "#define AGXW_PAGING_DIAGNOSTICS_VERSION 99u" in CONTRACT
    and "sizeof(struct agxw_paging_diagnostics) == 9472" in CONTRACT
    and CONTRACT.index("render_barrier_destination_barrier_stamp")
        < CONTRACT.index("tdr_recovery_attempts")
        < CONTRACT.index("tdr_recovery_restart_status")
        < CONTRACT.index("barrier_elision_attempt_count"),
    "v31 TDR telemetry is not append-only after v30",
)
for token in (
    "TdrInPlaceRecoveryPollCount",
    "TdrInPlaceRecoveryAbandonStatus",
    "TdrInPlaceRecoveryEventDiscardStatus",
    "TdrInPlaceRecoveryQueuePrepareStatus",
    "TdrRecoveryFallbackAttempts",
    "TdrRecoveryRestartStatus",
):
    require(token in CAPS, f"Caps omits sticky {token}")
require(
    "if (diagnostics.version >= 31u)" in PROBE
    and "TDR_RECOVERY" in PROBE,
    "memory probe does not decode v31 TDR telemetry",
)
for token in (
    "tdr-recovery-stack: OK",
    "AgxwInPlaceTdrHaltedBoundary",
    "AgxwRecoveryHaltResume",
    "AgxwCompletionDiscardEventTailAfterFirmwareHaltLocked",
    "AgxwCompletionAbandonAfterDmaStopLocked",
    "AgxwQueuePrepareInPlaceFirmwareEpochLocked",
    "AgxwQueuePublishInPlaceFirmwareEpochLocked",
):
    require(token in BUILD, f"compiled TDR stack gate omits {token}")

print("tdr-inplace-recovery: OK")
