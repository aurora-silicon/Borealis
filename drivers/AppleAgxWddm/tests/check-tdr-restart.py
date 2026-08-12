#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin the retained-backing firmware epoch rebuilt by RestartFromTimeout."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
FIRMWARE = (ROOT / "km" / "AppleAgxWddmFirmware.c").read_text(
    encoding="utf-8"
)
HARDWARE = (ROOT / "km" / "AppleAgxWddmHardware.c").read_text(
    encoding="utf-8"
)
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
RTKIT = (ROOT / "km" / "AppleAgxWddmRtkit.c").read_text(encoding="utf-8")
UAT = (ROOT / "km" / "AppleAgxWddmUat.c").read_text(encoding="utf-8")
CORE = (ROOT / "core" / "agxw_firmware.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"tdr-restart: FAIL: {message}")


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
    raise SystemExit(f"tdr-restart: FAIL: unterminated function {name}")


callback = function(DRIVER, "AgxwRestartFromTimeout")
require("AgxwRestartRetainedGpuEpoch" in callback and
        callback.index("agxw_tdr_restart_disposition_make") <
        callback.index("AgxwTryInPlaceTdrRecovery") <
        callback.index("AgxwRestartInPlaceGpuEpoch") <
        callback.index("AgxwRestartRetainedGpuEpoch") <
        callback.rindex("AgxwPersistTdrPagingDiagnostics") <
        callback.index("return status;"),
        "public callback does not persist and return the exact restart result")

restart = function(DRIVER, "AgxwRestartRetainedGpuEpoch")
ordered = (
    "AgxwQuiesceGpuDmaFailStop",
    "TdrDeferredAbandon",
    "AgxwPrepareRtkitRetainedRestart",
    "AgxwFirmwareRebuildRetainedGraph",
    "ExAcquirePushLockExclusive(&Adapter->DeviceLock)",
    "AgxwQueueRebuildRetainedFirmwareEpochLocked",
    "AgxwReplayRetainedUatEpochLocked",
    "AgxwRestartAscCpuRetained",
    "AgxwWaitForFreshUatFirmwareMagic",
    "AgxwRestartFirmwareRetained",
    "Adapter->FirmwareState.started",
    "CompletionPoisoned, 0",
    "MailboxQuiescing, 0",
)
cursor = -1
for token in ordered:
    next_cursor = restart.find(token, cursor + 1)
    require(next_cursor >= 0, f"retained restart omits ordered stage {token}")
    require(next_cursor > cursor, f"retained restart misorders {token}")
    cursor = next_cursor

for forbidden in (
    "agxw_hardware_start",
    "agxw_hardware_stop",
    "AgxwPowerCycleGpuRetained",
    "AgxwPowerDownFailedRetainedEpoch",
    "apple_pmgr_gpu_power_down",
    "apple_pmgr_gpu_power_up",
    "AgxwReleaseFirmwareHandoff",
    "AgxwFirmwareInitdataRelease",
    "AgxwQueueBackendReleaseHeaps",
    "AgxwKernelUatUnmapPages",
):
    require(forbidden not in restart,
            f"retained restart illegally tears down backing through {forbidden}")
for forbidden in ("AgxwPowerCycleGpuRetained",
                  "AgxwPowerDownFailedRetainedEpoch"):
    require(forbidden not in HARDWARE and forbidden not in HEADER,
            f"destructive retained TDR primitive remains callable: {forbidden}")
require("fail_stopped:" in restart and
        restart.index("fail_stopped:") <
        restart.index("AgxwQueueCompletionFailAllLocked") <
        restart.index("AgxwStopRestartedAscCpu") and
        "goto fail_stopped;" in restart,
        "failed retained restart does not stay poisoned and stop ASC")
require(restart.rindex("Adapter->RtkitTransportState.rtkit.booted") <
        restart.index("CompletionPoisoned, 0"),
        "producer poison clears before total firmware publication proof")

prepare = function(RTKIT, "AgxwPrepareRtkitRetainedRestart")
for token in (
    "ntasi_agx_rtkit_transport_mark_firmware_quiesced",
    "ntasi_agx_rtkit_transport_retry_release",
    "ntasi_agx_rtkit_transport_release",
    "NTASI_RTKIT_BOOT_MODE_ALREADY_RELEASED",
):
    require(token in prepare, f"RTKit restart preparation omits {token}")
for forbidden in ("RtlZeroMemory(&Adapter->RtkitTransportState",
                  "RtkitInitialized = FALSE"):
    require(forbidden not in prepare,
            f"RTKit restart destroys retained transport through {forbidden}")

graph = function(FIRMWARE, "AgxwFirmwareRebuildRetainedGraph")
for token in (
    "RtlZeroMemory(record->Backing.CpuAddress",
    "AgxwFirmwarePopulateIoMappings",
    "ntasi_agx_initdata_g14x_v13_5_build",
    "ntasi_agx_initdata_g14x_v13_5_channels_publish",
    "ntasi_agx_initdata_g14x_v13_5_stats_frag_init",
    "AgxwFirmwareQueueDeviceControl",
    "KeFlushIoBuffers",
):
    require(token in graph, f"retained initdata rebuild omits {token}")
for forbidden in ("AgxwFirmwarePagesAllocate", "AgxwKernelUatMapPages",
                  "AgxwKernelUatUnmapPages", "ExFreePool"):
    require(forbidden not in graph,
            f"retained graph changes backing through {forbidden}")

queue = function(QUEUE, "AgxwQueueRebuildRetainedFirmwareEpochLocked")
for token in (
    "state->Poisoned = TRUE",
    "ntasi_agx_queue_store_init",
    "agxw_queue_event_materialize",
    "agxw_queue_materialize",
    "agxw_queue_buffer_materialize",
    "AgxwQueueReplayRetainedGrowthLocked",
    "ntasi_agx_queue_create",
    "context_slot->backend_cookie = generation",
    "ntasi_agx_buffer_slot_queue_init",
    "ntasi_agx_queue_tpc_init",
    "state->Poisoned = FALSE",
):
    require(token in queue, f"retained queue rebuild omits {token}")
require(queue.index("state->Poisoned = TRUE") <
        queue.index("ntasi_agx_queue_store_init") <
        queue.rindex("state->Poisoned = FALSE"),
        "queue epoch is not poisoned for the complete rebuild")

growth = function(QUEUE, "AgxwQueueReplayRetainedGrowthLocked")
for token in ("RtlZeroMemory", "ntasi_agx_buffer_growth_write_lists",
              "ntasi_agx_buffer_growth_write_counters",
              "ntasi_agx_buffer_growth_publish"):
    require(token in growth, f"retained TVB growth replay omits {token}")

restart_firmware = function(FIRMWARE, "AgxwRestartFirmwareRetained")
require("agxw_firmware_restart_retained" in restart_firmware and
        "AgxwStopRestartedAscCpu" in restart_firmware,
        "firmware restart does not verify ASC stop on rollback")

asc_start = function(HARDWARE, "AgxwRestartAscCpuRetained")
require("ntasi_asc_cpu_start" in asc_start and
        "ntasi_asc_cpu_running" in asc_start and
        "ntasi_asc_init_variant" in asc_start and
        "AgxwAscOps" in asc_start and
        "MailboxReplayActive = FALSE" in asc_start and
        "SgxPokeWritten" in asc_start and
        "AgxwSgxStartPoke" in asc_start,
        "ASC retained restart does not reconstruct and verify fresh transport")
for token in ("GpuPower.committed", "GpuPower.auto_enabled"):
    require(token in asc_start, f"ASC restart does not require retained {token}")
require("WRITE_REGISTER_ULONG" not in asc_start and
        "apple_pmgr" not in asc_start,
        "ASC-only restart rewrites SGX release or PMGR state")
for token in ("a2i_control", "i2a_control", "i2a_recv0", "i2a_recv1",
              "NTASI_ASC_MBOX_CONTROL_EMPTY",
              "AGXW_ASC_STALE_DRAIN_LIMIT"):
    require(token in asc_start, f"ASC restart mailbox proof omits {token}")
require(asc_start.index("NTASI_ASC_MBOX_CONTROL_EMPTY") <
        asc_start.index("(VOID)READ_REGISTER_ULONG64(i2a_receive0)") <
        asc_start.index("AGXW_TDR_RECOVERY_STAGE_ASC_START") <
        asc_start.rindex("ntasi_asc_cpu_start"),
        "ASC restarts before rejecting stale A2I and draining stale I2A")

enable_auto = function(HARDWARE, "AgxwEnablePowerAuto")
commit_power = function(HARDWARE, "AgxwCommitPower")
for body, name in ((enable_auto, "enable-auto"),
                   (commit_power, "commit-power")):
    require("GpuPower.committed && adapter->GpuPower.auto_enabled" in body and
            "return 0;" in body,
            f"retained {name} stage is not idempotent for committed power")

uat_replay = function(UAT, "AgxwReplayRetainedUatEpochLocked")
for token in ("!Adapter->GpuPower.committed",
              "!Adapter->GpuPower.auto_enabled"):
    require(token in uat_replay,
            f"retained UAT replay does not require {token}")
for token in (
    "agxw_uat_backend_replay_validate",
    "Context0State.ttbr0",
    "Context0State.ttbr1",
    "agxw_uat_backend_replay_slot",
    "handoff->magic_fw = 0u",
    "handoff->lock_ap = 0u",
    "handoff->lock_fw = 0u",
    "handoff->turn = 0u",
    "handoff->cur_slot = 0u",
    "handoff->flush[vm_id].state = 0u",
    "handoff->magic_ap = NTASI_AGX_UAT_PPL_MAGIC",
):
    require(token in uat_replay, f"retained UAT replay omits {token}")
require(uat_replay.index("handoff->magic_ap = 0u") <
        uat_replay.index("InterlockedExchange64") <
        uat_replay.index("handoff->magic_fw = 0u") <
        uat_replay.rindex("handoff->magic_ap = NTASI_AGX_UAT_PPL_MAGIC"),
        "fresh UAT handoff is not published only after the complete replay")
magic_publish = uat_replay.rindex(
    "handoff->magic_ap = NTASI_AGX_UAT_PPL_MAGIC")
require("KeMemoryBarrier()" in uat_replay[magic_publish:],
        "fresh UAT magic publication lacks a trailing memory barrier")
for forbidden in ("AgxwUatFreeRoot", "AgxwKernelUatUnmapPages",
                  "agxw_kernel_uat_unconfigure", "ExFreePool"):
    require(forbidden not in uat_replay,
            f"retained UAT replay tears down backing through {forbidden}")

fresh_magic = function(UAT, "AgxwWaitForFreshUatFirmwareMagic")
require("KeDelayExecutionThread" in fresh_magic and
        "magic_fw ==" in fresh_magic and
        "NTASI_AGX_UAT_PPL_MAGIC" in fresh_magic and
        "STATUS_IO_TIMEOUT" in fresh_magic,
        "fresh firmware magic proof is not bounded and fail-closed")

portable = function(CORE, "agxw_firmware_restart_retained")
for forbidden in ("build_initdata", "release_initdata", "initialize_heaps",
                  "release_heaps"):
    require(forbidden not in portable,
            f"portable retained restart invokes forbidden {forbidden}")
require("agxw_firmware_restart_fail" in portable and
        "state->recovery_required = 0" in portable,
        "portable restart lacks transactional rollback/publication")

print("tdr-restart: OK")
