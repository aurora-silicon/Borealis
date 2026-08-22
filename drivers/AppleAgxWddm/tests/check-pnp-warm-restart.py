#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin the acknowledged RTKit sleep/wake PnP restart contract."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "km" / "AppleAgxWddm.c").read_text(encoding="utf-8")
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text(encoding="utf-8")
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text(
    encoding="utf-8"
)
QUEUE = (ROOT / "km" / "AppleAgxWddmQueue.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"pnp-warm-restart: FAIL: {message}")


def function(name: str, source: str = SOURCE) -> str:
    match = re.search(rf"\b{name}\s*\([^;]*?\)\s*\{{", source, re.S)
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
    raise SystemExit(f"pnp-warm-restart: FAIL: unterminated {name}")


require("BOOLEAN PnpRetainedStop;" in HEADER,
        "adapter does not retain the PnP physical-stop phase")

stop = function("AgxwStopGpuDevice")
require("VmTable.live_count" not in stop and
        "ContextTable.live_count" not in stop and
        "ProcessList" not in stop,
        "StopDevice still requires dxgkrnl objects to disappear first")
require("AgxwSleepPnpRetainedFirmware(adapter)" in stop,
        "StopDevice does not establish acknowledged RTKit sleep")
require("AgxwQuiesceGpuDmaFailStop" not in stop,
        "PnP Stop reuses TDR's raw physical fail-stop")
require(stop.count("AgxwCompletionQuiesceDeferred(adapter)") == 1 and
        stop.count("AgxwCompletionCloseDeferredForPnpSleep(adapter)") == 1,
        "StopDevice leaves scheduler timer producers armed")
require(stop.index("AgxwQuiesceDisplayFlip(adapter)") <
        stop.index("AgxwCompletionCloseDeferredForPnpSleep(adapter)"),
        "StopDevice crosses epochs before final display DPC acknowledgement")
require(stop.count("AgxwRollbackPrePhysicalStop(") == 3,
        "a pre-physical-stop refusal can reopen with completion polls canceled")
require("adapter->PnpRetainedStop = TRUE" in stop,
        "StopDevice does not publish retained ownership")
require("agxw_hardware_stop" not in stop,
        "StopDevice frees backing before dxgkrnl destroys contexts")
require(stop.index("AgxwSleepPnpRetainedFirmware(adapter)") <
        stop.index("adapter->PnpRetainedStop = TRUE") <
        stop.rindex("adapter->Stopping = FALSE"),
        "retained stop is published before physical stop or after PnP reopens")

sleep = function("AgxwSleepPnpRetainedFirmware")
for token in (
    "ntasi_rtkit_runtime_sleep_drain_application(",
    "AgxwTdrTransientOwnerMask(Adapter)",
    "Adapter->ApplicationRingHead != Adapter->ApplicationRingTail",
    "Adapter->MailboxReplayActive",
    "!Adapter->MailboxReplayConsumed",
    "&Adapter->MailboxPoisoned, 0, 0",
    "AgxwCompletionAbandonAfterDmaStopLocked(Adapter, FALSE)",
    "&Adapter->TdrDmaQuiesced, 1",
    "Adapter->FirmwareState.recovery_required = 1u",
):
    require(token in sleep, f"retained sleep omits {token}")
require(sleep.index("ntasi_rtkit_runtime_sleep_drain_application(") <
        sleep.index("&Adapter->TdrDmaQuiesced, 1") <
        sleep.index("AgxwCompletionAbandonAfterDmaStopLocked"),
        "PnP publishes no-DMA before firmware ACK or retires work before STOP")
require("Adapter->MailboxRingHead != Adapter->MailboxRingTail" not in sleep,
        "retained sleep rejects raw FIFO entries owned by synchronous RTKit")
for forbidden in (
    "AgxwQuiesceGpuDmaFailStop",
    "ntasi_rtkit_runtime_quiesce",
    "ntasi_agx_rtkit_transport_sleep",
    "ntasi_agx_rtkit_transport_release",
    "ntasi_agx_rtkit_transport_mark_firmware_quiesced",
    "InitdataPublished = FALSE",
    "AgxwQueueRebuildRetainedFirmwareEpochLocked",
):
    require(forbidden not in sleep,
            f"retained sleep mutates the retained contract via {forbidden}")

finish = function("AgxwFinalizePnpRetainedStop")
for token in (
    "TdrDmaQuiesced",
    "TdrDeferredAbandon",
    "VmTable.live_count",
    "ContextTable.live_count",
    "UserUat.live_count",
    "agxw_hardware_stop",
    "PnpRetainedStop = FALSE",
):
    require(token in finish, f"retained finalizer omits {token}")
require(finish.index("VmTable.live_count") <
        finish.index("agxw_hardware_stop") <
        finish.index("PnpRetainedStop = FALSE"),
        "old backing is freed before logical-object preflight")

start = function("AgxwStartDevice")
require(start.index("AgxwClaimStartDeviceMarker()") <
        start.index("AgxwLoadTunables(adapter)") and
        "return STATUS_PNP_REBOOT_REQUIRED" in start and
        "AgxwAllowLiveRestart" not in start,
        "live restart does not fail before hardware with an explicit reboot contract")
require(start.index("AgxwFinalizePnpRetainedStop(adapter)") <
        start.index("agxw_hardware_start(&adapter->HardwareState"),
        "new firmware starts before the old lifetime is retired")
require("retainedRestart = FALSE;" in start and
        "if (!retainedRestart)" in start and
        "agxw_lifecycle_begin_retained_start" in start and
        "AgxwRestartPnpRetainedHardware(adapter)" in start,
        "FULL PnP restart does not force a fresh firmware/power epoch")
require("retainedRestart\n                            ? STATUS_SUCCESS\n"
        "                            : AgxwEnableQueueBackend(adapter)" in start,
        "retained restart incorrectly recreates a live queue backend")
for poison in (
    "PagingPoisoned",
    "CompletionPoisoned",
    "MailboxPoisoned",
    "TdrDmaQuiesced",
):
    require(f"&adapter->{poison}, 0" in start,
            f"successful fresh boot leaves {poison} latched")
require(start.index("AgxwEnableQueueBackend(adapter)") <
        start.index("AgxwStartDisplayFlip(adapter)") <
        start.index("CompletionPoisoned, 0") <
        start.index("AgxwMailboxOpen(adapter)"),
        "fresh Start opens producers before queue/display readiness")

abandon = function("AgxwCompletionAbandonAfterDmaStopLocked", COMPLETION)
require("RetainPagingTerminals" in abandon and
        "LegacySchedulerNotifications" in abandon,
        "PnP cannot discard old paging terminals deterministically")

enable = function("AgxwEnableQueueBackend", QUEUE)
require("state->Poisoned" in enable and
        "PendingBacking" in enable and
        "SubmissionPublicationInFlight" in enable,
        "fresh queue publication lacks a clean-epoch proof")

for token in (
    "PnpStopAttempts", "PnpStopSuccesses", "PnpRestartAttempts",
    "PnpRestartSuccesses", "PnpRestartStatus", "LifecycleOwnerMask",
):
    require(token in HEADER or token in SOURCE,
            f"sticky PnP telemetry omits {token}")

remove = function("AgxwRemoveDevice")
require(remove.index("AgxwStopDevice(adapter)") <
        remove.index("AgxwFinalizePnpRetainedStop(adapter)") <
        remove.index("AgxwCompletionCancelDeferred(adapter)") <
        remove.index("AgxwFinalizeDisplayFlip(adapter)") <
        remove.index("AppleDisplayLibraryRemoveEmbedded") <
        remove.index("AgxwDestroyQueueBackend(adapter)"),
        "RemoveDevice frees adapter state before retained hardware teardown")
require("if (!AgxwCompletionCancelDeferred(adapter))" in remove and
        "return STATUS_DEVICE_BUSY" in
            remove[remove.index("AgxwCompletionCancelDeferred(adapter)"):],
        "RemoveDevice ignores a still-queued completion worker")

rollback = function("AgxwRollbackPrePhysicalStop")
require(rollback.count("AgxwCompletionResumeDeferred(Adapter)") == 2 and
        rollback.index("AgxwCompletionResumeDeferred(Adapter)") <
        rollback.index("Adapter->Stopping = FALSE",
                       rollback.index("AgxwCompletionResumeDeferred(Adapter)")) <
        rollback.rindex("AgxwCompletionResumeDeferred(Adapter)") and
        "Adapter->Started = FALSE" in rollback,
        "Stop rollback lacks pre-open arm, post-open race closure, or fail-close")
require("AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED" in rollback and
        "agxw_lifecycle_stop_fail_closed" in rollback and
        rollback.index("if (!reversible)") <
            rollback.index("AgxwCompletionResumeDeferred(Adapter)"),
        "post-display stop failure can reopen an irreversibly quiesced DCP")

failed_start = function("AgxwRollbackFailedFullStart")
for token in (
    "AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership",
    "agxw_hardware_stop",
    "HardwareState.acquired_mask",
    "AgxwDisplayHasRetainedOwnership",
    "AgxwLifecycleRecordStartFailure",
):
    require(token in failed_start,
            f"failed Start cleanup loses retained ownership token {token}")

retained = function("AgxwRestartPnpRetainedHardware")
for token in (
    "ntasi_asc_cpu_start(&Adapter->AscTransport)",
    "NTASI_RTKIT_BOOT_MODE_WAKE",
    "ntasi_agx_rtkit_transport_boot",
    "NTASI_AGX_EP_FIRMWARE",
    "NTASI_AGX_EP_DOORBELL",
    "AgxwQueuePublishRetainedFirmwareEpochLocked",
    "AgxwPersistTdrPagingDiagnostics",
    "ntasi_rtkit_runtime_sleep(",
):
    require(token in retained,
            f"retained restart omits {token}")
require(retained.index("ntasi_asc_cpu_start(&Adapter->AscTransport)") <
        retained.index("NTASI_RTKIT_BOOT_MODE_WAKE") <
        retained.index("ntasi_agx_rtkit_transport_boot") <
        retained.index("AgxwQueuePublishRetainedFirmwareEpochLocked"),
        "retained firmware is published before exact RTKit wake")
require("agxw_hardware_start" not in retained and
        "agxw_hardware_stop" not in retained,
        "retained restart tears down persistent hardware backing")
for forbidden in (
    "AgxwQueueRebuildRetainedFirmwareEpochLocked",
    "AgxwRestartAscCpuRetained",
    "AgxwRestartFirmwareRetained",
    "AgxwPrepareRtkitRetainedRestart",
    "MailboxRingHead, 0",
    "MailboxRingTail, 0",
    "InitdataPublished = FALSE",
    "ntasi_agx_msg_init",
):
    require(forbidden not in retained,
            f"retained wake fabricates a fresh firmware epoch via {forbidden}")

retained_rollback = function("AgxwRollbackFailedRetainedStart")
for token in (
    "AgxwSleepPnpRetainedFirmware(Adapter)",
    "agxw_lifecycle_retained_start_failed",
    "Adapter->PnpRetainedStop = stopped",
    "AgxwPersistTdrPagingDiagnostics",
):
    require(token in retained_rollback,
            f"retained restart rollback omits {token}")
require("agxw_hardware_stop" not in retained_rollback and
        "AgxwQuiesceGpuDmaFailStop" not in retained_rollback and
        "AgxwFinalizePnpRetainedStop" not in retained_rollback,
        "retained restart rollback frees live VidMm/UAT backing")
require(start.index("adapter->PnpRetainedStop = FALSE") >
        start.index("agxw_lifecycle_start_succeeded"),
        "retained ownership is dropped before lifecycle publication")

resume = function("AgxwCompletionResumeDeferred", COMPLETION)
for token in (
    "LegacySchedulerCount",
    "PreemptNotificationCount",
    "AgxwCompletionHasHardwareOrFenceWork(Adapter)",
    "AgxwCompletionArmDeferredInternal(Adapter, TRUE)",
    "AgxwCompletionArmHardwarePollInternal(Adapter, TRUE)",
):
    require(token in resume, f"completion rollback resume omits {token}")

# Windows does not call ordinary StopDevice after a successful POST-ownership
# stop.  Both callbacks therefore need the same admission close and a proven
# zero in-flight count before either one can touch display/firmware state.
drain = function("AgxwCloseAndDrainSubmissions")
for token in (
    "AGXW_LIFECYCLE_STOP_FAILED_CLOSED",
    "SubmitStopping, 1",
    "SubmitInFlight, 0, 0",
    "SubmitDrainRemaining, remaining",
    "if (remaining != 0)",
    "SubmitStopping, 0",
    "return STATUS_DEVICE_BUSY",
):
    require(token in drain, f"submit rundown omits {token}")
remaining_failure = drain[
    drain.index("if (remaining != 0)"):
    drain.index("AgxwSubmitFenceDependencyAbort(Adapter)")
]
dependency_failure = drain[
    drain.index("if (!AgxwSubmitFenceDependencyAbort(Adapter))"):
]
for block in (remaining_failure, dependency_failure):
    require(block.index("if (!failClosedRetry)") <
            block.index("SubmitStopping, 0") <
            block.index("return STATUS_DEVICE_BUSY"),
            "submit rundown reopens a terminal epoch or tears down while busy")

stop_ddi = function("AgxwStopDevice")
require(stop_ddi.index("AgxwCloseAndDrainSubmissions(adapter)") <
        stop_ddi.index("AgxwStopGpuDevice(adapter)"),
        "ordinary StopDevice releases hardware before submit rundown")
require("AgxwReopenSubmissionsAfterReversibleStopFailure(adapter)" in stop_ddi,
        "reversible ordinary StopDevice failure leaves submissions closed")

post_stop = function("AgxwStopDeviceAndReleasePostDisplayOwnership")
require(post_stop.index("TargetId != APPLE_DISPLAY_VIDPN_TARGET_ID") <
        post_stop.index("AgxwCloseAndDrainSubmissions(adapter)") <
        post_stop.index("AgxwStopGpuDevice(adapter)") <
        post_stop.index(
            "AppleDisplayLibraryStopDeviceAndReleasePostDisplayOwnership"),
        "POST-ownership stop validates or tears down in the wrong order")
for token in (
    "if (!adapter->DisplayStarted ||",
    "!adapter->Display.PostDisplayOwned",
    "!adapter->Display.InheritedFallbackActive",
    "return STATUS_NOT_SUPPORTED",
    "AgxwReopenSubmissionsAfterReversibleStopFailure(adapter)",
    "AGXW_LIFECYCLE_BOUNDARY_DISPLAY_RELEASED",
):
    require(token in post_stop, f"POST-ownership stop omits {token}")
require("RtlZeroMemory(DisplayInfo" not in post_stop,
        "POST-ownership stop reports success with unusable display state")

legacy_submit = function("AgxwSubmitCommand", COMPLETION)
require(legacy_submit.count("SubmitStopping") >= 2 and
        "InterlockedIncrement(&adapter->SubmitInFlight)" in legacy_submit and
        legacy_submit.count(
            "InterlockedDecrement(&adapter->SubmitInFlight)") >= 2,
        "legacy scheduler submits do not participate in PnP rundown")

print("pnp-warm-restart: OK")
