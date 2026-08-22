#!/usr/bin/env python3
"""Pin retryable display teardown and inherited-scanout ownership."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "AppleDisplay.c").read_text(encoding="utf-8")
PLATFORM = (ROOT / "AppleDisplayRtkitPlatform.c").read_text(encoding="utf-8")
DCP_PLATFORM = (ROOT / "AppleDisplayDcpPlatform.c").read_text(encoding="utf-8")
RTKIT_TRANSPORT = (
    ROOT.parent / "AppleDcp" / "AppleDcpRtkitTransportCore.c"
).read_text(encoding="utf-8")
IBOOT_RUNTIME = (
    ROOT.parent / "AppleDcp" / "AppleDcpIbootRuntimeCore.c"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"lifecycle-ownership: FAIL: {message}")


def block(source: str, start: str, end: str) -> str:
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


checks = 0

start = block(DISPLAY, "static NTSTATUS AppleDisplayStartDevice(",
              "static NTSTATUS AppleDisplayStopDevice(")
live_guard = start.index("Device->Started && !Device->ScanoutQuiescing")
close = start.index("Device->ScanoutQuiescing = TRUE", live_guard)
close_present = start.index("AppleDisplayClosePresentCallback(Device)", close)
retained_lock = start.index(
    "ExAcquireFastMutex(&Device->DcpRuntimeLock);", close_present)
retained_empty = start.index("IsListEmpty(&Device->ScanoutList)",
                             retained_lock)
retained_active = start.index(
    "Device->ScanoutState.active_handle != NULL", retained_empty)
failed_start_capture = start.index(
    "AllowFailedStartStop = Device->Started ? FALSE : TRUE;", retained_lock,
    retained_empty)
prepare = start.index("AppleDisplayPrepareFinalHandoffLocked(", retained_active)
failed_start_pass = start.index(
    "Device, FALSE, AllowFailedStartStop", prepare)
retained_unlock = start.index(
    "ExReleaseFastMutex(&Device->DcpRuntimeLock);", failed_start_pass)
stop_async = start.index("AppleDisplayStopAsyncConsumers(", prepare)
release = start.index("AppleDisplayDcpPlatformRelease(", stop_async)
release_success = start.index("if (NT_SUCCESS(Status))", release)
clear_started = start.index("Device->Started = FALSE;", release_success)
worker_init = start.index("AppleDisplayRingWorkerInitialize(", release)
reopen = start.index("Device->ScanoutQuiescing = FALSE", worker_init)
require(live_guard < close < close_present < retained_lock <
        failed_start_capture < retained_empty < retained_active < prepare <
        failed_start_pass < retained_unlock < stop_async < release <
        release_success < clear_started < worker_init < reopen,
        "Start cannot resume retained teardown before opening a new epoch")
checks += 1
require(start.count(
            "AllowFailedStartStop = Device->Started ? FALSE : TRUE;") == 1 and
        "Device->Started = FALSE;" not in
        start[failed_start_capture:release],
        "retained Start cleanup can misclassify a live failed Stop")
checks += 1
release_gate = start[release:worker_init]
require("if (!NT_SUCCESS(Status))" in release_gate and
        "return Status;" in release_gate,
        "Start opens a new async epoch after failed retained platform release")
checks += 1

boot_call = start.index(
    "Status = AppleDisplayRtkitPlatformBoot(&Device->DcpPlatform.Rtkit);")
boot_lock = start.rindex(
    "ExAcquireFastMutex(&Device->DcpRuntimeLock);", 0, boot_call)
takeover_latch = start.index(
    "Device->DcpTakeoverActive = TRUE;", boot_lock, boot_call)
boot_unlock = start.index(
    "ExReleaseFastMutex(&Device->DcpRuntimeLock);", boot_call)
require(boot_lock < takeover_latch < boot_call < boot_unlock,
        "Start does not latch rollback ownership before the fallible Boot")
checks += 1

post_boot = start[boot_call:]
require(post_boot.count("AppleDisplayCleanupStartTakeover(Device)") == 4,
        "a Boot or post-Boot failure bypasses inherited-handoff cleanup")
require("AppleDisplayDcpPlatformRelease(" not in post_boot,
        "a post-Boot failure can raw-release a possibly live panel")
checks += 2

fallback_cleanup = post_boot.index("AppleDisplayCleanupStartTakeover(Device)")
fallback_worker = post_boot.index(
    "AppleDisplayRingWorkerInitialize(Device)", fallback_cleanup)
fallback_latch_check = post_boot.index(
    "if (Device->DcpTakeoverActive ||", fallback_worker)
fallback_scanout_check = post_boot.index(
    "Device->ScanoutState.active_handle != NULL", fallback_latch_check)
fallback_reopen = post_boot.index(
    "Device->ScanoutQuiescing = FALSE", fallback_scanout_check)
require(fallback_cleanup < fallback_worker < fallback_latch_check <
        fallback_scanout_check < fallback_reopen,
        "POST fallback can open before inherited ownership and async restart")
checks += 1

handoff = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayPrepareFinalHandoffLocked(",
    "static NTSTATUS AppleDisplaySetSourceVisibilityLocked(",
)
for token in (
    "HandoffCommitted = !HadTakeover && Device->ScanoutQuiesced",
    "!Device->DcpPlatform.Rtkit.QuiesceComplete",
    "Device->DcpTakeoverActive = FALSE;",
    "if ((HadTakeover || HandoffCommitted)",
    "AppleDisplayRtkitPlatformQuiesceForHandoff(",
):
    require(token in handoff, f"retryable final handoff omits {token}")
    checks += 1
commit = handoff.index("Device->DcpTakeoverActive = FALSE;")
special = handoff.index("AppleDisplayRtkitPlatformQuiesceForHandoff(", commit)
require(commit < special,
        "final handoff does not commit inherited ownership before transport stop")
checks += 1

retirement = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayEnsureRetirementBarrierLocked(",
    "static NTSTATUS AppleDisplayPrepareFinalHandoffLocked(",
)
retirement_quiesce = retirement.index("AppleDisplayRtkitPlatformQuiesce(")
retirement_commit = retirement.index(
    "asi_disp_scanout_state_retire_all(", retirement_quiesce)
require("AppleDisplayRtkitPlatformSetPanelPower(" not in retirement and
        "Device->DcpPlatform.Rtkit.IbootReady" not in retirement and
        retirement_quiesce < retirement_commit,
        "partial-Boot rollback bypasses the platform quiesce state machine")
checks += 1

start_cleanup = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayCleanupStartTakeover(",
    "static NTSTATUS AppleDisplaySetSourceVisibilityLocked(",
)
cleanup_close = start_cleanup.index("Device->ScanoutQuiescing = TRUE")
cleanup_empty = start_cleanup.index("IsListEmpty(&Device->ScanoutList)",
                                    cleanup_close)
cleanup_active = start_cleanup.index(
    "Device->ScanoutState.active_handle != NULL", cleanup_empty)
cleanup_prepare = start_cleanup.index(
    "AppleDisplayPrepareFinalHandoffLocked(", cleanup_active)
cleanup_async = start_cleanup.index(
    "AppleDisplayStopAsyncConsumers(", cleanup_prepare)
cleanup_release = start_cleanup.index(
    "AppleDisplayDcpPlatformRelease(", cleanup_async)
cleanup_restore = start_cleanup.index(
    "asi_disp_scanout_state_restore_inherited(", cleanup_release)
require(cleanup_close < cleanup_empty < cleanup_active < cleanup_prepare <
        cleanup_async < cleanup_release < cleanup_restore and
        "Device, FALSE, TRUE" in
        start_cleanup[cleanup_prepare:cleanup_async],
        "failed-Start cleanup admits a live external scanout or releases "
        "ownership out of order")
checks += 1
require(DISPLAY.count("Device, FALSE, TRUE") == 1 and
        DISPLAY.count("Device, FALSE, AllowFailedStartStop") == 1,
        "failed-Start physical-stop allowance escapes failed-Start cleanup")
checks += 1
release_to_restore = start_cleanup[cleanup_release:cleanup_restore]
require("if (NT_SUCCESS(Status))" in release_to_restore,
        "failed-Start cleanup restores inherited state after failed release")
checks += 1

# Device->Started is the durable discriminator used by the next Start. Every
# normal teardown must retain TRUE through all retryable failures and clear it
# only after the platform release succeeds.
stop_device = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayStopDevice(",
    "static NTSTATUS AppleDisplayStopDeviceAndReleasePostDisplayOwnership(",
)
stop_prepare = stop_device.index("Device, FALSE, FALSE")
stop_release = stop_device.index("AppleDisplayDcpPlatformRelease(",
                                 stop_prepare)
stop_success = stop_device.index("if (NT_SUCCESS(Status))", stop_release)
stop_clear = stop_device.index("Device->Started = FALSE;", stop_success)
require("Device->Started = FALSE;" not in stop_device[:stop_release] and
        stop_prepare < stop_release < stop_success < stop_clear,
        "failed Stop can be reclassified as failed Start on the next Start")
checks += 1

post_stop = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayStopDeviceAndReleasePostDisplayOwnership(",
    "static NTSTATUS AppleDisplayRemoveDeviceCommon(",
)
post_prepare = post_stop.index("Device, TRUE, FALSE")
post_release = post_stop.index("AppleDisplayDcpPlatformRelease(", post_prepare)
post_failure = post_stop.index("if (!NT_SUCCESS(Status))", post_release)
post_clear = post_stop.index("Device->Started = FALSE;", post_failure)
require("Device->Started = FALSE;" not in post_stop[:post_release] and
        "return Status;" in post_stop[post_failure:post_clear] and
        post_prepare < post_release < post_failure < post_clear,
        "failed POST release can be reclassified as failed Start")
checks += 1

remove_device = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayRemoveDeviceCommon(",
    "static NTSTATUS AppleDisplayRemoveDevice(",
)
remove_prepare = remove_device.index("Device, FALSE, FALSE")
remove_release = remove_device.index("AppleDisplayDcpPlatformRelease(",
                                     remove_prepare)
remove_failure = remove_device.index("if (!NT_SUCCESS(Status))",
                                     remove_release)
remove_clear = remove_device.index("Device->Started = FALSE;", remove_failure)
require("Device->Started = FALSE;" not in remove_device[:remove_release] and
        "return Status;" in remove_device[remove_failure:remove_clear] and
        remove_prepare < remove_release < remove_failure < remove_clear,
        "failed Remove can be reclassified as failed Start")
checks += 1

configure_surface = block(
    PLATFORM,
    "NTSTATUS AppleDisplayRtkitPlatformConfigureSurface(",
    "static NTSTATUS AppleDisplayIbootRuntimeStatus(",
)
require("Platform->InheritedScanoutRetained = FALSE;" in configure_surface,
        "a new configured surface can inherit a stale physical-stop proof")
checks += 1

power = block(
    PLATFORM,
    "NTSTATUS AppleDisplayRtkitPlatformSetPanelPower(",
    "NTSTATUS AppleDisplayRtkitPlatformBoot(",
)
for token in (
    "!Power && Platform->PanelPowered",
    "Platform->IbootAfkStarted",
    "Platform->Iboot.service_ready != 0u",
    "Platform->Iboot.buffers_ready != 0u",
):
    require(token in power,
            f"partial-Boot panel-off cleanup omits {token}")
    checks += 1
retry_gate = power.index(
    "NeedPowerCommand = Platform->PanelPowered != Power ||")
retry_incomplete = power.index(
    "(Power && !Platform->SurfacePublished);", retry_gate)
uncertain_on = power.index("Platform->PanelPowered = TRUE;", retry_incomplete)
invalidate = power.index("Platform->RetirementBarrierReady = FALSE;",
                         uncertain_on)
retained_invalidate = power.index(
    "Platform->InheritedScanoutRetained = FALSE;", invalidate)
power_ack = power.index("Status = AppleDisplayIbootSetPower(Platform, Power)",
                        retained_invalidate)
panel_state = power.index("Platform->PanelPowered = Power;", power_ack)
barrier = power.index("Platform->RetirementBarrierReady = Power ? FALSE : TRUE;",
                      panel_state)
retained_after_ack = power.index(
    "Platform->InheritedScanoutRetained = FALSE;", barrier)
require(retry_gate < retry_incomplete < uncertain_on < invalidate <
        retained_invalidate < power_ack < panel_state < barrier <
        retained_after_ack,
        "POWER=TRUE can retain or reuse a stale panel-off retirement proof")
checks += 1

boot = block(
    PLATFORM,
    "NTSTATUS AppleDisplayRtkitPlatformBoot(",
    "static BOOLEAN AppleDisplayRtkitInheritedHandoffSafe(",
)
boot_stage = boot.index("APPLE_DISPLAY_DCP_BOOT_POWER")
boot_uncertain = boot.index("Platform->PanelPowered = TRUE;", boot_stage)
boot_invalidate = boot.index("Platform->RetirementBarrierReady = FALSE;",
                             boot_uncertain)
boot_retained_invalidate = boot.index(
    "Platform->InheritedScanoutRetained = FALSE;", boot_invalidate)
boot_power = boot.index("AppleDisplayIbootSetPower(Platform, TRUE)",
                        boot_retained_invalidate)
require(boot_stage < boot_uncertain < boot_invalidate <
        boot_retained_invalidate < boot_power,
        "Boot publishes panel-off safety until after POWER=TRUE returns")
checks += 1

set_mode = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayIbootSetMode(",
    "NTSTATUS AppleDisplayRtkitPlatformSetPanelPower(",
)
first_set_mode = set_mode.index("ASI_DCP_IB_OP_SET_MODE")
second_set_mode = set_mode.index("ASI_DCP_IB_OP_SET_MODE",
                                 first_set_mode + 1)
firmware_reject = set_mode.index(
    "ASI_DCP_IBOOT_RUNTIME_ERR_FIRMWARE", first_set_mode)
require(set_mode.count("ASI_DCP_IB_OP_SET_MODE") == 2 and
        first_set_mode < firmware_reject < second_set_mode and
        "if (!NT_SUCCESS(Status))" not in set_mode,
        "SET_MODE retries an unresolved timeout, transport, or protocol error")
checks += 1

iboot_command = block(
    IBOOT_RUNTIME,
    "static int command(\n",
    "int asi_dcp_iboot_runtime_command(",
)
dirty_gate = iboot_command.index("runtime->channel_dirty != 0")
publish_active = iboot_command.index("runtime->command_active = 1;",
                                     dirty_gate)
tx = iboot_command.index("asi_dcp_afk_transport_tx(", publish_active)
uncertain_tx = iboot_command.index("return command_uncertain(", tx)
terminal_nak = iboot_command.index("command_terminal(runtime);", uncertain_tx)
timeout_dirty = iboot_command.rindex("return command_uncertain(")
require(dirty_gate < publish_active < tx < uncertain_tx < terminal_nak <
        timeout_dirty,
        "iBoot can reuse OOL buffers after an unresolved command")
checks += 1

proof = block(
    PLATFORM,
    "static BOOLEAN AppleDisplayRtkitInheritedHandoffSafe(",
    "static NTSTATUS AppleDisplayRtkitPlatformQuiesceInternal(",
)
for token in (
    "Platform->SurfacePublished",
    "Platform->CurrentSurfaceToken != 0u",
    "Platform->CurrentSurfaceDva != Platform->SurfaceDva",
    "Platform->CurrentSurfaceStride != Platform->SurfaceStride",
    "Platform->CurrentSurfaceWidth != Platform->SurfaceWidth",
    "Platform->CurrentSurfaceHeight != Platform->SurfaceHeight",
    "AppleDisplayAcceptedCursorDva != 0u",
    "AppleDisplayTransactions.command_active != 0u",
    "asi_disp_transaction_queue_count(",
    "asi_disp_transaction_token_count(",
    "asi_disp_swap_has_live_ownership(",
    "asi_dcp_dcpep_runtime_outstanding(",
    "AppleDisplaySwapSubmitCtx.Platform == Platform",
):
    require(token in proof, f"inherited handoff proof omits {token}")
    checks += 1

failed_start_proof = block(
    PLATFORM,
    "static BOOLEAN AppleDisplayRtkitFailedStartHandoffSafe(",
    "static NTSTATUS AppleDisplayRtkitPlatformQuiesceInternal(",
)
for token in (
    "Platform->BootAttempted",
    "Platform->SurfaceConfigured",
    "Platform->CurrentSurfaceToken != 0u",
    "Platform->CurrentSurfaceDva != Platform->SurfaceDva",
    "Platform->CurrentSurfaceStride != Platform->SurfaceStride",
    "Platform->CurrentSurfaceWidth != Platform->SurfaceWidth",
    "Platform->CurrentSurfaceHeight != Platform->SurfaceHeight",
    "Platform->Iboot.command_active != 0u",
    "AppleDisplayAcceptedCursorDva != 0u",
    "AppleDisplayTransactions.command_active != 0u",
    "asi_disp_transaction_queue_count(",
    "asi_disp_transaction_token_count(",
    "asi_disp_swap_has_live_ownership(",
    "asi_dcp_dcpep_runtime_outstanding(",
    "AppleDisplaySwapSubmitCtx.Platform == Platform",
):
    require(token in failed_start_proof,
            f"failed-Start inherited proof omits {token}")
    checks += 1
require("Platform->SurfacePublished" not in failed_start_proof,
        "failed-Start proof rejects an unresolved inherited SET_SURFACE")
checks += 1

quiesce = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayRtkitPlatformQuiesceInternal(",
    "NTSTATUS AppleDisplayRtkitPlatformQuiesce(\n",
)
retained_load = quiesce.index(
    "KeepInheritedScanout = Platform->InheritedScanoutRetained;")
retained_validate = quiesce.index("if (KeepInheritedScanout &&",
                                  retained_load)
close = quiesce.index("asi_disp_swap_close_presents(", retained_validate)
drain = quiesce.index("AppleDisplayTransactionDrainPendingCommand(", close)
barrier_gate = quiesce.index("if (!Platform->RetirementBarrierReady)", drain)
proof_call = quiesce.index("AppleDisplayRtkitInheritedHandoffSafe(", barrier_gate)
power_off = quiesce.index("AppleDisplayRtkitPlatformSetPanelPower(", proof_call)
failed_start_gate = quiesce.index("AllowFailedStartStop", power_off)
failed_start_proof_call = quiesce.index(
    "AppleDisplayRtkitFailedStartHandoffSafe(", failed_start_gate)
failed_start_keep = quiesce.index(
    "KeepInheritedScanout = TRUE;", failed_start_proof_call)
transport = quiesce.index("asi_dcp_rtkit_transport_quiesce(", power_off)
fail_stop = quiesce.index(
    "asi_dcp_rtkit_transport_abort_boot(", transport)
partial_boot = quiesce.index("Platform->BootAttempted", fail_stop)
partial_fail_stop = quiesce.index(
    "asi_dcp_rtkit_transport_abort_boot(", partial_boot)
preserve = quiesce.index("if (!KeepInheritedScanout)", transport)
complete = quiesce.index("Platform->QuiesceComplete = TRUE;", preserve)
require(retained_load < retained_validate < close < drain < barrier_gate <
        proof_call < power_off < transport < preserve < complete,
        "quiesce can stop transport before proving panel ownership")
checks += 1
require(power_off < failed_start_gate < failed_start_proof_call <
        failed_start_keep < transport and
        "return Status;" in
        quiesce[failed_start_proof_call:failed_start_keep],
        "failed Start can bypass the exact inherited/no-owner proof")
checks += 1
require(transport < fail_stop < partial_boot < partial_fail_stop < preserve and
        "if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK)" in
        quiesce[transport:fail_stop] and
        "1000u" in quiesce[fail_stop:partial_fail_stop],
        "partial or failed graceful RTKit boot can release without fail-stop")
checks += 1
afk_shutdown = quiesce.index(
    "asi_dcp_afk_transport_shutdown(&Platform->IbootAfk)", power_off)
afk_shutdown_to_transport = quiesce[afk_shutdown:transport]
require("return STATUS_DEVICE_BUSY;" not in afk_shutdown_to_transport and
        "return Status;" not in afk_shutdown_to_transport,
        "iBoot AFK shutdown failure bypasses RTKit graceful/fail-stop")
checks += 1
power_failure_gate = quiesce[power_off:transport]
require("if (!NT_SUCCESS(Status))" in power_failure_gate and
        "return Status;" in power_failure_gate,
        "panel-off failure can fall through to physical transport stop")
checks += 1
transport_failure = quiesce.index(
    "if (CoreStatus != ASI_DCP_RTKIT_TRANSPORT_OK)", transport)
terminalize = quiesce.index("asi_disp_swap_quiesce(", transport_failure)
require(transport < transport_failure < terminalize < complete and
        "return STATUS_DEVICE_BUSY;" in
        quiesce[transport_failure:terminalize],
        "failed transport release can terminalize ownership or complete")
checks += 1
failed_start_barrier = quiesce.index(
    "Platform->RetirementBarrierReady = TRUE;", transport_failure)
retained_publish = quiesce.index(
    "Platform->InheritedScanoutRetained = TRUE;", failed_start_barrier)
retained_clear = quiesce.index(
    "Platform->InheritedScanoutRetained = FALSE;", retained_publish)
require(transport_failure < failed_start_barrier < retained_publish <
        retained_clear < terminalize,
        "failed-Start inherited proof retires owners before physical stop")
checks += 1
iboot_quiesced = quiesce.index(
    "asi_dcp_iboot_runtime_mark_firmware_quiesced(", transport_failure)
iboot_release = quiesce.index(
    "asi_dcp_iboot_runtime_release(", iboot_quiesced)
afk_quiesced = quiesce.index(
    "asi_dcp_afk_transport_mark_firmware_quiesced(", iboot_release)
afk_release = quiesce.index(
    "asi_dcp_afk_transport_release(", afk_quiesced)
retained_panel = quiesce.index(
    "Platform->PanelPowered = KeepInheritedScanout ? TRUE : FALSE;",
    afk_release)
require(transport_failure < terminalize < iboot_quiesced < iboot_release <
        afk_quiesced < afk_release < retained_panel < complete,
        "iBoot OOL or AFK pages can release before verified physical stop")
checks += 1
normal_quiesce = block(
    PLATFORM,
    "NTSTATUS AppleDisplayRtkitPlatformQuiesce(\n",
    "NTSTATUS AppleDisplayRtkitPlatformQuiesceForHandoff(\n",
)
handoff_quiesce = block(
    PLATFORM,
    "NTSTATUS AppleDisplayRtkitPlatformQuiesceForHandoff(\n",
    "NTSTATUS AppleDisplayRtkitPlatformQuiesceFailedStart(\n",
)
failed_start_quiesce = block(
    PLATFORM,
    "NTSTATUS AppleDisplayRtkitPlatformQuiesceFailedStart(\n",
    "NTSTATUS AppleDisplayRtkitPlatformRelease(\n",
)
require("Platform, FALSE, FALSE" in normal_quiesce and
        "Platform, TRUE, FALSE" in handoff_quiesce and
        "Platform, FALSE, TRUE" in failed_start_quiesce,
        "live, final-handoff, and failed-Start quiesce admissions overlap")
checks += 1

abort_boot = block(
    RTKIT_TRANSPORT,
    "int asi_dcp_rtkit_transport_abort_boot(",
    "int asi_dcp_rtkit_transport_retry_release(",
)
cpu_stop = abort_boot.index("ntasi_asc_cpu_stop_bounded(")
run_check = abort_boot.index("ntasi_asc_cpu_running(", cpu_stop)
clear_booted = abort_boot.index("transport->rtkit.booted = false;", run_check)
clear_firmware = abort_boot.index(
    "asi_dcp_rtkit_transport_mark_firmware_quiesced(", clear_booted)
release_buffers = abort_boot.index(
    "asi_dcp_rtkit_transport_release(", clear_firmware)
require(cpu_stop < run_check < clear_booted < clear_firmware < release_buffers,
        "partial-Boot abort clears ownership before ASC RUN is verified clear")
checks += 1

map_common = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayMapScanoutCommon(",
    "static NTSTATUS AppleDisplayMapScanout(",
)
normal_success = map_common[map_common.index("Scanout->Width = Width;"):
                            map_common.index("Status = STATUS_SUCCESS;")]
require("CleanupOnly = TRUE" not in normal_success,
        "successful presentable mapping is marked cleanup-only")
require(map_common.count("Scanout->CleanupOnly = TRUE;") == 2,
        "cleanup-only ownership is not limited to the two partial-map branches")
checks += 2

dcp_release = block(
    DCP_PLATFORM,
    "NTSTATUS AppleDisplayDcpPlatformRelease(",
    "NTSTATUS AppleDisplayDcpPlatformAdoptInheritedFramebuffer(",
)
rtkit_release = dcp_release.index("AppleDisplayRtkitPlatformRelease(")
piodma_release = dcp_release.index(
    "AppleDisplayDartPlatformRelease(&Platform->PiodmaDart)", rtkit_release)
scanout_release = dcp_release.index(
    "AppleDisplayDartPlatformRelease(&Platform->ScanoutDart)", piodma_release)
dcp_dart_release = dcp_release.index(
    "AppleDisplayDartPlatformRelease(&Platform->DcpDart)", scanout_release)
unmap = dcp_release.index("AppleDisplayDcpUnmapAll(Platform)", dcp_dart_release)
zero = dcp_release.index("RtlZeroMemory(Platform, sizeof(*Platform))", unmap)
require(rtkit_release < piodma_release < scanout_release < dcp_dart_release <
        unmap < zero,
        "DCP platform release violates RTKit to DART to MMIO ownership order")
checks += 1
release_boundaries = (
    (rtkit_release, piodma_release),
    (piodma_release, scanout_release),
    (scanout_release, dcp_dart_release),
    (dcp_dart_release, unmap),
)
require(all("if (!NT_SUCCESS(Status))" in dcp_release[begin:end] and
            "return Status;" in dcp_release[begin:end]
            for begin, end in release_boundaries),
        "DCP platform release advances after a failed ownership stage")
checks += 1

print(f"lifecycle-ownership: OK ({checks} checks)")
