#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Structural guard for the WDDM TDR/power fail-stop ownership boundary."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")
CAPS = (ROOT / "km" / "AppleAgxWddmCaps.c").read_text(encoding="utf-8")
PROBE = (ROOT / "km" / "AppleAgxWddmProbe.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"tdr-failstop: FAIL: {message}")


def function(name: str) -> str:
    match = re.search(
        rf"^[A-Za-z_][A-Za-z0-9_\s*]*\b{name}\s*\([^;]*?\)\s*\{{",
        SOURCE,
        re.S | re.M,
    )
    require(match is not None, f"missing function {name}")
    cursor = match.end() - 1
    depth = 0
    while cursor < len(SOURCE):
        if SOURCE[cursor] == "{":
            depth += 1
        elif SOURCE[cursor] == "}":
            depth -= 1
            if depth == 0:
                return SOURCE[match.start() : cursor + 1]
        cursor += 1
    raise SystemExit(f"tdr-failstop: FAIL: unterminated function {name}")


stop = function("AgxwQuiesceGpuDmaFailStop")
for token in (
    "PagingPoisoned",
    "CompletionPoisoned",
    "MailboxPoisoned",
    "MailboxQuiescing",
    "DeviceLock",
    "AgxwQueueCompletionFailAllLocked",
    "NTASI_AGX_QUEUE_FAULT_RESET",
    "ntasi_rtkit_runtime_quiesce",
    "ntasi_asc_cpu_stop",
    "ntasi_asc_cpu_running",
    "TdrDmaQuiesced",
    "TdrDeferredAbandon",
    "ntasi_agx_rtkit_transport_mark_firmware_quiesced",
    "AgxwCompletionAbandonAfterDmaStopLocked",
):
    require(token in stop, f"fail-stop omits {token}")

for forbidden in (
    "AgxwStopDevice",
    "agxw_hardware_stop",
    "AgxwReleaseFirmwareHandoff",
    "agxw_firmware_stop",
    "ntasi_agx_rtkit_transport_release",
    "ExFreePool",
):
    require(forbidden not in stop,
            f"fail-stop tears down live backing through {forbidden}")

require(stop.index("PagingPoisoned") < stop.index("DeviceLock"),
        "submission gate is not closed before waiting for DeviceLock")
require(stop.index("DeviceLock") < stop.index("ntasi_asc_cpu_stop"),
        "ASC can stop before an in-flight submit leaves DeviceLock")
require(stop.index("ntasi_asc_cpu_running") <
        stop.rindex("TdrDmaQuiesced, 1") <
        stop.index("TdrDeferredAbandon") <
        stop.index("AgxwCompletionAbandonAfterDmaStopLocked") <
        stop.rindex("InitdataPublished = FALSE"),
    "transient abandon is not between physical STOP proof and initdata close")
require("ntasi_asc_cpu_status" not in stop and
        "NTASI_ASC_CPU_STATUS_STOPPED" not in stop,
        "TDR incorrectly gates on diagnostic-only CPU_STATUS encoding")
owner_start = stop.index("ownerMask = AgxwTdrTransientOwnerMask")
deferred = stop[
    owner_start : stop.index("KeEnterCriticalRegion();", owner_start)
]
require(
    "AgxwTdrTransientOwnerMask" in deferred
    and "LifecycleOwnerMask" in deferred
    and "TdrDeferredAbandon, 1" in deferred
    and "return TRUE;" in deferred,
    "reentrant dxgkrnl reset cannot defer completion abandonment",
)
owner_mask = function("AgxwTdrTransientOwnerMask")
for token in (
    "MailboxWorkQueued",
    "SubmissionPublicationInFlight",
    "CompletionNotificationDrainOwner",
    "ApplicationCompletionDrainOwner",
    "LegacySchedulerDrainOwner",
    "PreemptNotificationDrainOwner",
):
    require(token in owner_mask, f"transient owner proof omits {token}")
abandon_failure = stop[
    stop.index("if (!NT_SUCCESS(abandonStatus))") :
    stop.index("}", stop.index("if (!NT_SUCCESS(abandonStatus))")) + 1
]
require("TdrDeferredAbandon, 1" in abandon_failure and
        "return TRUE;" in abandon_failure,
        "post-STOP ledger failure incorrectly bugchecks instead of retaining")
require("return FALSE;" in stop and "return TRUE;" in stop,
        "fail-stop does not distinguish verified and unverified DMA stop")

for callback in (
    "AgxwSetPowerState",
    "AgxwResetFromTimeout",
):
    body = function(callback)
    require("AgxwQuiesceGpuDmaFailStop" in body,
            f"{callback} bypasses the verified DMA stop")
    require("KeBugCheckEx" in body,
            f"{callback} can report success after unverified DMA stop")
    require("return STATUS_SUCCESS;" in body,
            f"{callback} leaks a dxgkrnl-fatal status")
    require("STATUS_NOT_IMPLEMENTED" not in body,
            f"{callback} is still a refusal stub")

reset = function("AgxwResetFromTimeout")
require(reset.index("AgxwQuiesceGpuDmaFailStop") <
        reset.rindex("AgxwPersistTdrPagingDiagnostics"),
        "ResetFromTimeout lacks final diagnostics after reaching no-DMA state")

restart = function("AgxwRestartFromTimeout")
require("AgxwFinalizeTdrFailStop" in restart and
        restart.rindex("AgxwFinalizeTdrFailStop") <
        restart.rindex("AgxwPersistTdrPagingDiagnostics") <
        restart.index("return status;"),
        "RestartFromTimeout does not durably report terminal fail-stop")
require("return STATUS_SUCCESS;" not in restart and
        "STATUS_NOT_IMPLEMENTED" not in restart,
        "RestartFromTimeout still masks failure or refuses restart")

restart_failstop = function("AgxwFinalizeTdrFailStop")
require("AgxwQuiesceGpuDmaFailStop" in restart_failstop and
        "return STATUS_DEVICE_HARDWARE_ERROR;" in restart_failstop,
        "terminal restart result bypasses the verified DMA stop")
for forbidden in ("AgxwRestartAscCpuRetained", "ntasi_asc_cpu_start",
                  "magic_fw", "CompletionPoisoned, 0"):
    require(forbidden not in restart_failstop,
            f"terminal fail-stop can reopen firmware through {forbidden}")

persist = function("AgxwPersistTdrPagingDiagnostics")
for token in (
    "ExAllocatePool2",
    "POOL_FLAG_NON_PAGED",
    "AgxwCapturePagingDiagnostics",
    "AgxwWritePagingDiagnostics",
    "ExFreePoolWithTag",
):
    require(token in persist, f"TDR persistence omits {token}")
require("VOID AgxwCapturePagingDiagnostics(" in CAPS and
        "AgxwQueryUmdPrivate(Adapter, &query)" in CAPS,
        "persistent TDR evidence does not share the live QAI snapshot")
require("VOID AgxwWritePagingDiagnostics(" in PROBE and
        "AGXW_PAGING_DIAGNOSTICS_VALUE_NAME" in PROBE and
        "ZwSetValueKey(" in PROBE and "ZwFlushKey(key)" in PROBE,
        "TDR evidence is not durably written to the device driver key")

power = function("AgxwSetPowerState")
require("DevicePowerState != PowerDeviceD0" in power,
        "redundant D0 is not a safe no-op")

engine = function("AgxwQueryEngineStatus")
require("EngineStatus.Responsive" in engine and
        "return STATUS_SUCCESS;" in engine,
        "engine status does not initialize Responsive and succeed")

for token in (
    "state->Poisoned",
    "TdrDmaQuiesced",
    "MailboxQuiescing",
    "!adapter->FirmwareBooted",
    "!adapter->AscCpuStarted",
    "!tdr_dma_quiesced",
):
    require(token in QUEUE,
            f"post-TDR no-ACK queue teardown omits {token}")

print("tdr-failstop: OK")
