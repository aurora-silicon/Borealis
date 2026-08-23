#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Pin the only two legal TDR outcomes: halted/resume or physical fail-stop."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
FIRMWARE = (ROOT / "km" / "AppleAgxWddmFirmware.c").read_text(
    encoding="utf-8"
)
POLICY = (ROOT / "core" / "agxw_tdr_policy.c").read_text(encoding="utf-8")
POLICY_HEADER = (ROOT / "core" / "agxw_tdr_policy.h").read_text(
    encoding="utf-8"
)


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


policy = function(POLICY, "agxw_tdr_restart_disposition_make")
require(
    "AGXW_TDR_RESTART_FAIL_STOPPED" in POLICY_HEADER
    and policy.index("if (physical_dma_stopped")
        < policy.index("if (in_place_ready")
    and policy.index("AGXW_TDR_RESTART_FAIL_STOPPED")
        < policy.index("AGXW_TDR_RESTART_PUBLISH_READY"),
    "physical STOP does not override stale in-place-ready telemetry",
)

callback = function(DRIVER, "AgxwRestartFromTimeout")
require(
    callback.index("agxw_tdr_restart_disposition_make")
    < callback.index("AgxwTryInPlaceTdrRecovery")
    < callback.index("AgxwRestartInPlaceGpuEpoch")
    < callback.rindex("AgxwFinalizeTdrFailStop")
    < callback.rindex("TdrRecoveryRestartStatus")
    < callback.rindex("AgxwPersistTdrPagingDiagnostics")
    < callback.index("return status;"),
    "RestartFromTimeout does not publish or fail-stop before reporting status",
)
require(
    "disposition != AGXW_TDR_RESTART_FAIL_STOPPED" in callback,
    "already-stopped firmware can pass through the in-place retry branch",
)

# These operations fabricated a new epoch after merely toggling
# CPU_CONTROL.RUN.  Keep them unreachable from the public TDR callback and its
# physical-stop finalizer even while source-only experimental helpers remain.
for forbidden in (
    "AgxwRestartRetainedGpuEpoch",
    "AgxwPrepareRtkitRetainedRestart",
    "AgxwFirmwareRebuildRetainedGraph",
    "AgxwQueueRebuildRetainedFirmwareEpochLocked",
    "AgxwReplayRetainedUatEpochLocked",
    "AgxwRestartAscCpuRetained",
    "AgxwWaitForFreshUatFirmwareMagic",
    "AgxwRestartFirmwareRetained",
    "AgxwQueuePublishRetainedFirmwareEpochLocked",
    "ntasi_asc_cpu_start",
):
    require(forbidden not in callback, f"TDR callback invokes forbidden {forbidden}")

# PnP has a separately proven RTKit sleep/wake path.  It may start the exact
# retained PC and republish the existing queue backend, but it must never call
# the TDR physical/fresh-epoch helpers that stage 20 previously used.
pnp_stop = function(DRIVER, "AgxwSleepPnpRetainedFirmware")
pnp_wake = function(DRIVER, "AgxwRestartPnpRetainedHardware")
require("ntasi_rtkit_runtime_sleep" in pnp_stop and
        "ntasi_asc_cpu_start(&Adapter->AscTransport)" in pnp_wake and
        "NTASI_RTKIT_BOOT_MODE_WAKE" in pnp_wake,
        "PnP is not separated at the acknowledged sleep/wake boundary")
for forbidden in (
    "AgxwQuiesceGpuDmaFailStop",
    "AgxwQueueRebuildRetainedFirmwareEpochLocked",
    "AgxwRestartAscCpuRetained",
    "AgxwRestartFirmwareRetained",
    "AgxwPrepareRtkitRetainedRestart",
    "AgxwWaitForFreshUatFirmwareMagic",
    "AGXW_TDR_RECOVERY_STAGE_ASC_WAIT_UAT",
):
    require(forbidden not in pnp_stop and forbidden not in pnp_wake,
            f"PnP sleep/wake crosses into TDR fresh-epoch path via {forbidden}")

failstop = function(DRIVER, "AgxwFinalizeTdrFailStop")
for token in (
    "AgxwQuiesceGpuDmaFailStop(Adapter, TRUE)",
    "TdrDmaQuiesced",
    "TdrDeferredAbandon",
    "AcceptedSubmissionCount",
    "SubmissionPublicationInFlight",
    "AGXW_TDR_RECOVERY_STAGE_ASC_FAIL_STOP",
    "return STATUS_DEVICE_HARDWARE_ERROR;",
):
    require(token in failstop, f"physical fail-stop finalizer omits {token}")
for forbidden in (
    "magic_fw",
    "AgxwReplayRetainedUatEpochLocked",
    "AgxwFirmwareRebuildRetainedGraph",
    "AgxwRestartAscCpuRetained",
    "AgxwRestartFirmwareRetained",
    "ntasi_asc_cpu_start",
    "CompletionPoisoned, 0",
    "MailboxQuiescing, 0",
    "return STATUS_DEVICE_BUSY;",
):
    require(forbidden not in failstop, f"fail-stop finalizer invokes {forbidden}")

# PnP/full teardown retains its responsive firmware protocol: request RTKit
# SLEEP first and only fall back to quiesce.  TDR policy must not delete or
# repurpose this ordinary lifecycle transaction.
quiesce = function(FIRMWARE, "AgxwFirmwareQuiesceRtkit")
require(
    quiesce.index("ntasi_agx_rtkit_transport_sleep")
    < quiesce.index("ntasi_agx_rtkit_transport_quiesce"),
    "responsive PnP teardown no longer prefers the RTKit sleep handshake",
)

print("tdr-restart: OK (halt/resume only; STOP is terminal)")
