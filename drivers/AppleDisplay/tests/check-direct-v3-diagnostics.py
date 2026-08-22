#!/usr/bin/env python3
"""Pin the counter-only DIRECT_V3 completion-pipeline diagnostics."""

from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "AppleDisplay.c").read_text(encoding="utf-8")
PLATFORM = (ROOT / "AppleDisplayRtkitPlatform.c").read_text(encoding="utf-8")
HEADER = (
    ROOT / "AppleDisplayDirectV3Diagnostics.h"
).read_text(encoding="utf-8")
RTKIT_HEADER = (ROOT / "AppleDisplayRtkitPlatform.h").read_text(
    encoding="utf-8"
)
TRANSACTION_CORE = (ROOT / "AppleDisplayTransactionCore.c").read_text(
    encoding="utf-8"
)
TRANSACTION_HEADER = (ROOT / "AppleDisplayTransactionCore.h").read_text(
    encoding="utf-8"
)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"direct-v3-diagnostics: FAIL: {message}")


def block(source: str, start: str, end: str) -> str:
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def last_block(source: str, start: str, end: str) -> str:
    begin = source.rindex(start)
    return source[begin:source.index(end, begin)]


checks = 0

for token in (
    "APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_SIGNATURE",
    "APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_VERSION",
    "struct apple_display_direct_v3_diagnostics_v1",
    "transaction_probe_count",
    "transaction_brightness_count",
    "transaction_cursor_count",
    "transaction_legacy_count",
    "transaction_visibility_count",
    "transaction_v3_count",
    "independent_top_level_overlap_count",
    "submission_context_overwrite_count",
    "token_pair_overwrite_count",
    "raw_d589_count",
    "tracker_match_count",
    "tracker_miss_count",
    "token_map_hit_count",
    "token_map_miss_count",
    "event_enqueue_count",
    "event_drop_count",
    "a407_push_success_count",
    "a407_push_failure_count",
    "first_overlap_push_result_valid",
    "raw_d589_m1n1_length_count",
    "raw_d589_asahi_length_count",
    "raw_d589_other_prefix_count",
    "raw_d589_short_parse_failure_count",
    "raw_d589_last_input_length",
    "tracker_notify_attempt_count",
    "tracker_notify_delivery_count",
    "tracker_notify_drop_null_count",
    "token_pair_overwrite_cmd_busy_count",
    "token_pair_overwrite_swap_pending_count",
    "first_token_overwrite_valid",
    "first_token_overwrite_prior_origin",
    "first_token_overwrite_new_origin",
    "first_token_overwrite_prior_token",
    "first_token_overwrite_prior_dcp_id",
    "first_token_overwrite_prior_outcome",
    "current_origin",
    "token_map_last_origin",
    "a407_done_success_count",
    "a407_done_failure_count",
    "a408_push_success_count",
    "a408_push_failure_count",
    "a408_reply_accepted_count",
    "a408_reply_rejected_count",
    "a408_reply_malformed_count",
    "a407_done_last_dcp_id",
    "a408_push_last_status",
    "a408_reply_last_ret",
):
    require(token in HEADER, f"public record omits {token}")
    checks += 1
require("sizeof(struct apple_display_direct_v3_diagnostics_v1) == 488u" in HEADER,
        "public diagnostic size is not pinned")
checks += 1

snapshot = block(
    PLATFORM,
    "VOID AppleDisplayDirectV3Snapshot(",
    "static VOID AppleDisplayDirectV3Write32(",
)
for token in (
    "RtlZeroMemory(Snapshot",
    "APPLE_DISPLAY_DIRECT_V3_DIAGNOSTICS_SIGNATURE",
    "AppleDisplayDirectV3Read64(",
    "first_overlap_valid",
    "first_overlap_push_result_valid",
    "first_token_overwrite_valid",
    "first_token_overwrite_push_result_valid",
    "a408_reply_last_ret_valid",
):
    require(token in snapshot, f"atomic snapshot omits {token}")
    checks += 1
require("RtlCopyMemory" not in snapshot,
        "DV3D snapshot performs a tearing aggregate copy")
checks += 1
require("static struct apple_display_direct_v3_diagnostics_v1" in PLATFORM and
        "AppleDisplayDirectV3Diagnostics = {0};" in PLATFORM and
        "VOID AppleDisplayDirectV3Snapshot(" in RTKIT_HEADER,
        "DV3D producer is not private behind its snapshot API")
checks += 1

for valid_field, payload_field in (
    ("first_overlap_valid", "first_overlap_prior_serial"),
    ("first_overlap_push_result_valid", "first_overlap_push_status"),
    ("first_token_overwrite_valid", "first_token_overwrite_prior_serial"),
    ("first_token_overwrite_push_result_valid",
     "first_token_overwrite_push_status"),
    ("a408_reply_last_ret_valid", "a408_reply_last_ret"),
):
    valid_read = re.search(rf"\b{re.escape(valid_field)}\b", snapshot).start()
    payload_read = re.search(
        rf"\b{re.escape(payload_field)}\b", snapshot
    ).start()
    require(valid_read < payload_read,
            f"snapshot samples {payload_field} before its valid latch")
    checks += 1
require("Snapshot->first_overlap_valid != 0u && valid != 0u" in snapshot and
        "Snapshot->first_token_overwrite_valid != 0u && valid != 0u" in
            snapshot,
        "snapshot can publish a child push result without its parent latch")
checks += 1

observe = block(
    PLATFORM,
    "static uint64_t AppleDisplayDirectV3ObserveTransaction(",
    "static VOID AppleDisplayDirectV3RecordA407PushResult(",
)
depth = observe.index("asi_dcp_dcpep_runtime_outstanding(&Platform->Dcpep)")
prior_context = observe.index("AppleDisplaySwapSubmitCtx.Origin")
prior_token = observe.index("AppleDisplaySwapSubmitCtx.HostToken")
prior_dcp_id = observe.index("AppleDisplaySwapSubmitCtx.SwapId")
prior_outcome = observe.index("asi_disp_swap_outcome(")
cmd_busy = observe.index("token_pair_overwrite_cmd_busy_count")
swap_pending = observe.index("token_pair_overwrite_swap_pending_count")
token_valid = observe.index("first_token_overwrite_valid")
overlap = observe.index("independent_top_level_overlap_count")
valid = observe.index("first_overlap_valid")
require(depth < prior_context < prior_token < prior_dcp_id < prior_outcome <
        cmd_busy < swap_pending < token_valid < overlap < valid,
        "first-overlap evidence is not sampled and published in order")
checks += 1
for token in (
    "Platform->Dcpep.in_callback != 0",
    "first_overlap_prior_origin",
    "first_overlap_new_origin",
    "first_overlap_prior_serial",
    "first_overlap_new_serial",
    "first_overlap_depth_before_push",
    "first_overlap_prior_token",
    "first_overlap_prior_dcp_id",
    "KeMemoryBarrier();",
):
    require(token in observe, f"first-overlap latch omits {token}")
    checks += 1
require(observe.index("KeMemoryBarrier();") < valid,
        "first-overlap validity is published before its payload")
checks += 1
require("ASI_DISP_SWAP_OUTCOME_PENDING" in observe and
        "ASI_DISP_SWAP_OUTCOME_UNCERTAIN" in observe,
        "overwrite diagnostics do not recognize nonterminal tracker state")
checks += 1

admission = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(",
    "NTSTATUS AppleDisplayRtkitPlatformPublishSurface(",
)
host_token = admission.index("Request.host_token = AppleDisplayNextHostToken();")
claim = admission.index("asi_disp_transaction_token_claim(", host_token)
submit = admission.index("asi_disp_transaction_submit(", claim)
start_gate = admission.index(
    "if (SubmitResult == ASI_DISP_TRANSACTION_START)", submit)
start_request = admission.index(
    "AppleDisplayTransactionStartRequest(", start_gate)
publish_token = admission.index("*OutSwapId = SwapId;", start_request)
require(host_token < claim < submit < start_gate < start_request < publish_token,
        "request ownership is not claimed and admitted before command start")
checks += 1
require("AppleDisplaySwapSubmitCtx." not in admission and '"A407"' not in admission,
        "admission mutates the shared A407/A408 context before FIFO selection")
checks += 1

start = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayTransactionStartRequest(",
    "static VOID AppleDisplayTransactionAdvance(",
)
observe_call = start.index("AppleDisplayDirectV3ObserveTransaction(")
context_clear = start.index("RtlZeroMemory(&AppleDisplaySwapSubmitCtx")
context_write = start.index("AppleDisplaySwapSubmitCtx.Platform = Platform")
cursor_claim = start.index("asi_disp_transaction_token_set_cursors(")
token_write = start.index(
    "&AppleDisplayDirectV3Diagnostics.current_token,")
push = start.index('"A407"')
result = start.index("AppleDisplayDirectV3RecordA407PushResult(")
require(observe_call < context_clear < context_write < cursor_claim <
        token_write < push < result,
        "the selected owner does not exclusively build and push A407")
checks += 1
require("DbgPrint" not in admission and "KdPrint" not in admission and
        "DbgPrint" not in start and "KdPrint" not in start,
        "DIRECT_V3 transaction hot path logs")
checks += 1

submit_core = block(
    TRANSACTION_CORE,
    "int asi_disp_transaction_submit(",
    "int asi_disp_transaction_finish(",
)
for token in (
    "core->command_active != 0u",
    "ASI_DISP_TRANSACTION_COALESCED",
    "core->queue_count >= ASI_DISP_TRANSACTION_QUEUE_CAPACITY",
    "tail = (core->queue_head + core->queue_count) %",
    "core->queue[tail] = *request;",
    "core->queue_count++;",
    "ASI_DISP_TRANSACTION_QUEUED",
    "core->command_active = 1u;",
    "ASI_DISP_TRANSACTION_START",
):
    require(token in submit_core, f"single-owner FIFO admission omits {token}")
    checks += 1

finish_core = block(
    TRANSACTION_CORE,
    "int asi_disp_transaction_finish(",
    "void asi_disp_transaction_discard_pending_aux(",
)
queued = finish_core.index("if (core->queue_count != 0u)")
dequeue = finish_core.index("*next_request = core->queue[core->queue_head]", queued)
advance_head = finish_core.index("core->queue_head =", dequeue)
pending_aux = finish_core.index(
    "if (allow_pending_aux && core->pending_aux_generation != 0u)",
    advance_head,
)
require(queued < dequeue < advance_head < pending_aux,
        "command completion does not preserve primary FIFO priority")
checks += 1
require("ASI_DISP_TRANSACTION_QUEUE_CAPACITY 7u" in TRANSACTION_HEADER and
        "ASI_DISP_TRANSACTION_TOKEN_CAPACITY 8u" in TRANSACTION_HEADER,
        "FIFO plus active owner no longer fit the eight tracked swap slots")
checks += 1

push_result = block(
    PLATFORM,
    "static VOID AppleDisplayDirectV3RecordA407PushResult(",
    "/* A407 swap_start completion:",
)
status_write = push_result.index("first_overlap_push_status")
barrier = push_result.index("KeMemoryBarrier();", status_write)
result_valid = push_result.index("first_overlap_push_result_valid", barrier)
require(status_write < barrier < result_valid,
        "first-overlap push result is not published status-first")
checks += 1
require("first_token_overwrite_push_status" in push_result and
        "first_token_overwrite_push_result_valid" in push_result,
        "depth-zero token overwrite does not retain its push result")
checks += 1

for wrapper, origin in (
    ("AppleDisplayRtkitPlatformPublishSurface(",
     "APPLE_DISPLAY_TRANSACTION_ORIGIN_LEGACY"),
    ("AppleDisplayRtkitPlatformPublishVisibilitySurface(",
     "APPLE_DISPLAY_TRANSACTION_ORIGIN_VISIBILITY"),
    ("AppleDisplayRtkitPlatformPublishSurfaceV3(",
     "APPLE_DISPLAY_TRANSACTION_ORIGIN_V3"),
    ("AppleDisplayRtkitPlatformPublishProbeSurfaceV3(",
     "APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE"),
    ("AppleDisplayRtkitPlatformPublishCursor(",
     "APPLE_DISPLAY_TRANSACTION_ORIGIN_CURSOR"),
    ("AppleDisplayRtkitPlatformApplyBrightness(",
     "APPLE_DISPLAY_TRANSACTION_ORIGIN_BRIGHTNESS"),
):
    wrapped = block(PLATFORM, f"NTSTATUS {wrapper}", "\n}\n")
    require(origin in wrapped, f"{wrapper} does not identify {origin}")
    checks += 1
require("AppleDisplayRtkitPlatformPublishVisibilitySurface(" in DISPLAY and
        "AppleDisplayRtkitPlatformPublishProbeSurfaceV3(" in DISPLAY,
        "visibility/probe call sites still collapse into another origin")
checks += 1

d589 = block(
    PLATFORM,
    "if (RtlCompareMemory(Tag, ASI_DCPEP_CB_SWAP_COMPLETE_TAG, 4) == 4)",
    "if (RtlCompareMemory(Tag, ASI_DCPEP_CB_SWAP_ABORT_TAG, 4) == 4)",
)
raw = d589.index("raw_d589_count")
last_length = d589.index("raw_d589_last_input_length")
m1n1_length = d589.index("ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE")
asahi_length = d589.index("ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE")
prefix_length = d589.index("ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE")
parse = d589.index("asi_dcpep_swap_complete_parse")
last_id = d589.index("raw_d589_last_wire_id")
tracker = d589.index("asi_disp_swap_completed_event")
match = d589.index("tracker_match_count")
miss = d589.index("tracker_miss_count")
notify_attempt = d589.index("tracker_notify_attempt_count")
notify_delivery = d589.index("tracker_notify_delivery_count")
notify_drop = d589.index("tracker_notify_drop_null_count")
require(raw < last_length < m1n1_length < asahi_length < prefix_length <
        parse < last_id < tracker < match < miss < notify_attempt <
        notify_delivery < notify_drop,
        "D589 wire and tracker census is not ordered by pipeline stage")
checks += 1
for token in (
    "raw_d589_m1n1_length_count",
    "raw_d589_asahi_length_count",
    "raw_d589_other_prefix_count",
    "raw_d589_short_parse_failure_count",
):
    require(token in d589, f"D589 length census omits {token}")
    checks += 1

matched_d589 = d589[d589.rindex("if (SwapStatus == ASI_DISP_SWAP_OK) {"):]
require(matched_d589.count("AppleDisplayRtkitPlatformNotifyMappedSwap(") == 1 and
        "AppleDisplayRtkitPlatformNotifySwap(" not in matched_d589,
        "matched D589 bypasses exact DCP-id ownership translation")
checks += 1
require("AppleDisplayRtkitPlatformNotifySwap(" not in d589,
        "D589 has a raw-id outward completion fallback")
checks += 1

d592 = block(
    PLATFORM,
    "if (RtlCompareMemory(Tag, ASI_DCPEP_CB_SWAP_ABORT_TAG, 4) == 4)",
    "/*\n     * Everything else belongs to the IOMFB client",
)
matched_d592 = d592[:d592.index(
    "} else if (SwapStatus == ASI_DISP_SWAP_ERR_NOT_FOUND)")]
require(matched_d592.count("AppleDisplayRtkitPlatformNotifyMappedSwap(") == 1 and
        "AppleDisplayRtkitPlatformNotifySwap(" not in matched_d592,
        "matched D592 bypasses exact DCP-id ownership translation")
checks += 1
require("AppleDisplayRtkitPlatformNotifySwap(" not in d592,
        "D592 has a raw-id outward completion fallback")
checks += 1

token_map = last_block(
    PLATFORM,
    "static BOOLEAN AppleDisplayRtkitPlatformNotifyMappedSwap(\n    PAPPLE_DISPLAY_RTKIT_PLATFORM Platform,",
    "static BOOLEAN AppleDisplayRtkitPlatformSwapCompleted(",
)
for token in (
    "token_map_last_input_id",
    "token_map_hit_count",
    "token_map_miss_count",
    "token_map_last_origin",
):
    require(token in token_map, f"token map census omits {token}")
    checks += 1
take = token_map.index("asi_disp_transaction_token_take(")
miss = token_map.index("if (Status != ASI_DISP_TRANSACTION_OK)", take)
close = token_map.index("AppleDisplayTransactionCloseAdmissions(", miss)
miss_return = token_map.index("return FALSE;", close)
hit = token_map.index("token_map_hit_count", miss_return)
notify = token_map.index("AppleDisplayRtkitPlatformNotifyOwner(", hit)
require(take < miss < close < miss_return < hit < notify,
        "unknown DCP ids do not fail closed before outward notification")
checks += 1
require("AppleDisplayRtkitPlatformNotifySwap(" not in token_map and
        "Translated.swap_id" not in token_map,
        "DCP-id lookup has a raw-id completion fallback")
checks += 1
require("uint32_t AppleDisplaySwapTokenForDcpId(" not in PLATFORM and
        "AppleDisplaySwapTokenForDcpId(" not in DISPLAY and
        "AppleDisplaySwapTokenForDcpId(" not in RTKIT_HEADER and
        "AppleDisplaySwapTokenActive" not in PLATFORM and
        "AppleDisplaySwapTokenDcpId" not in PLATFORM,
        "singleton token translation remains authoritative")
checks += 1

start_failure = block(
    PLATFORM,
    "static void AppleDisplaySwapStartFailed(",
    "static void AppleDisplaySwapStartDone(",
)
release = start_failure.index("asi_disp_transaction_token_release_host(")
abandon = start_failure.index("AppleDisplayTransactionAbandonOwner(", release)
done = start_failure.index("AppleDisplayTransactionCommandDone(", abandon)
advance = start_failure.index("AppleDisplayTransactionAdvance(", done)
require(release < abandon < done < advance,
        "A407 failure does not release the exact pre-wire owner")
checks += 1

a407_done = last_block(
    PLATFORM,
    "static void AppleDisplaySwapStartDone(",
    "static void AppleDisplaySwapSubmitDone(",
)
reserve = a407_done.index("asi_disp_swap_reserve(")
bind = a407_done.index("asi_disp_transaction_token_bind(", reserve)
a408_push = a407_done.index('"A408"', bind)
require(reserve < bind < a408_push,
        "A407 does not bind its exact DCP id before pushing A408")
checks += 1

notify_owner = block(
    PLATFORM,
    "static VOID AppleDisplayRtkitPlatformNotifyOwner(",
    "static VOID AppleDisplayTransactionAbandonOwner(",
)
probe_origin = notify_owner.index(
    "Owner->origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE")
probe_outcome = notify_owner.index("AppleDisplayProbeTerminalOutcome", probe_origin)
probe_token = notify_owner.index("AppleDisplayProbeTerminalToken", probe_outcome)
completion_guard = "if (Owner->report_completion == 0u)\n        return;"
require(completion_guard in notify_owner,
        "non-V3 owner does not return before outward completion delivery")
checks += 1
completion_gate = notify_owner.index(completion_guard)
completion_return = notify_owner.index("return;", completion_gate)
translate = notify_owner.index("Translated.swap_id = Owner->host_token;")
outward = notify_owner.index("AppleDisplayRtkitPlatformNotifySwap(", translate)
require(probe_origin < probe_outcome < probe_token < completion_gate <
        completion_return < translate < outward,
        "probe signaling and V3-only outward translation are not ordered")
checks += 1
require("Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_V3 ? 1u : 0u" in
        admission,
        "a non-V3 origin can request an outward Windows completion")
checks += 1

query_retired = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayQuerySurfaceRetired(",
    "static NTSTATUS AppleDisplayUnmapScanout(",
)
require("asi_disp_swap_surface_retired(" in query_retired and
        "!AppleDisplayRtkitPlatformSurfaceClaimed(" in query_retired,
        "QuerySurfaceRetired ignores queued or command-stage ownership")
checks += 1

unmap = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayUnmapScanout(",
    "static NTSTATUS AppleDisplayQueryBrightnessInterface(",
)
require("asi_disp_swap_surface_retired(" in unmap and
        "AppleDisplayRtkitPlatformSurfaceClaimed(" in unmap and
        "Status = STATUS_DEVICE_BUSY;" in unmap,
        "UnmapScanout can release a surface still owned by a transaction")
checks += 1

surface_claimed = block(
    PLATFORM,
    "BOOLEAN AppleDisplayRtkitPlatformSurfaceClaimed(",
    "BOOLEAN AppleDisplayRtkitPlatformCursorClaimed(",
)
require("AppleDisplayTransactionOwner == Platform" in surface_claimed and
        "asi_disp_transaction_surface_claimed(" in surface_claimed,
        "surface ownership is not scoped to the active DCP platform")
checks += 1

cursor_claimed = block(
    PLATFORM,
    "BOOLEAN AppleDisplayRtkitPlatformCursorClaimed(",
    "VOID AppleDisplayRtkitPlatformSetSwapEventCallback(",
)
require("asi_disp_swap_presents_closed(&Platform->Swap)" in cursor_claimed and
        "AppleDisplayAcceptedCursorDva == CursorDeviceAddress" in cursor_claimed and
        "AppleDisplaySwapSubmitCtx.Config.cursor_iova" in cursor_claimed and
        "asi_disp_transaction_cursor_claimed(" in cursor_claimed,
        "cursor ownership omits fail-closed, accepted, command or DCP-id lifetime")
checks += 1

pointer_shape = block(
    DISPLAY,
    "static NTSTATUS AppleDisplaySetPointerShape(",
    "static VOID AppleDisplayCaptureDebugSnapshot(",
)
claimed = pointer_shape.index("AppleDisplayRtkitPlatformCursorClaimed(")
busy = pointer_shape.index("Status = STATUS_DEVICE_BUSY;", claimed)
copy = pointer_shape.index("asi_disp_cursor_copy_argb(", busy)
require(claimed < busy < copy,
        "pointer-shape upload can overwrite a cursor buffer still in flight")
checks += 1

release_cursor = last_block(
    DISPLAY,
    "static NTSTATUS AppleDisplayReleaseCursorLocked(",
    "static NTSTATUS AppleDisplaySetPointerShape(",
)
quiesced_guard_text = (
    "if (Device->DcpTakeoverActive &&\n"
    "        Device->DcpPlatform.Rtkit.Swap.quiesced == 0u)\n"
    "        return STATUS_DEVICE_BUSY;")
require(quiesced_guard_text in release_cursor,
        "cursor teardown lacks the proven-quiesce gate")
checks += 1
quiesced_guard = release_cursor.index(quiesced_guard_text)
cursor_unmap = release_cursor.index("asi_disp_scanout_unmap(", quiesced_guard)
require(quiesced_guard < cursor_unmap,
        "cursor teardown unmaps before proven swap quiesce")
checks += 1

retirement = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayEnsureRetirementBarrierLocked(",
    "static NTSTATUS AppleDisplaySetSourceVisibilityLocked(",
)
for token in (
    "AppleDisplayRtkitPlatformQuiesceFailedStart(",
    "AppleDisplayRtkitPlatformQuiesce(",
    "if (!Device->DcpPlatform.Rtkit.QuiesceComplete ||",
    "Device->DcpPlatform.Rtkit.Swap.quiesced == 0u)",
    "asi_disp_scanout_state_retire_all(&Device->ScanoutState);",
    "Device->ScanoutQuiesced = TRUE;",
):
    require(token in retirement,
            f"generic retirement barrier omits {token}")
    checks += 1
quiesce = retirement.index("AppleDisplayRtkitPlatformQuiesce(")
retire_all = retirement.index(
    "asi_disp_scanout_state_retire_all(&Device->ScanoutState);", quiesce)
require(quiesce < retire_all,
        "generic retirement barrier retires mappings before physical stop")
checks += 1

platform_quiesce = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayRtkitPlatformQuiesceInternal(",
    "NTSTATUS AppleDisplayRtkitPlatformQuiesce(",
)
for token in (
    "if (!Platform->RetirementBarrierReady) {",
    "AppleDisplayRtkitPlatformSetPanelPower(\n"
    "                Platform, FALSE);",
    "asi_dcp_rtkit_transport_quiesce(&Platform->Transport)",
    "asi_dcp_rtkit_transport_abort_boot(",
):
    require(token in platform_quiesce,
            f"platform retirement barrier omits {token}")
    checks += 1

stop_sections = (
    block(
        DISPLAY,
        "static NTSTATUS AppleDisplayStopDevice(",
        "static NTSTATUS AppleDisplayStopDeviceAndReleasePostDisplayOwnership(",
    ),
    block(
        DISPLAY,
        "static NTSTATUS AppleDisplayStopDeviceAndReleasePostDisplayOwnership(",
        "static NTSTATUS AppleDisplayRemoveDeviceCommon(",
    ),
    block(
        DISPLAY,
        "static NTSTATUS AppleDisplayRemoveDeviceCommon(",
        "static NTSTATUS AppleDisplayRemoveDevice(",
    ),
)
handoff = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayPrepareFinalHandoffLocked(",
    "static NTSTATUS AppleDisplaySetSourceVisibilityLocked(",
)
barrier = handoff.index("AppleDisplayEnsureRetirementBarrierLocked(")
cursor_release = handoff.index("AppleDisplayReleaseCursorLocked(", barrier)
restore = handoff.index(
    "AppleDisplayRestoreInheritedForHandoffLocked(", cursor_release)
takeover = handoff.index("Device->DcpTakeoverActive = FALSE;", restore)
final_quiesce = handoff.index(
    "AppleDisplayRtkitPlatformQuiesceForHandoff(", takeover)
require(barrier < cursor_release < restore < takeover < final_quiesce,
        "final handoff does not retire, restore, commit, then quiesce")
checks += 1

for section in stop_sections:
    closing = section.index("Device->ScanoutQuiescing = TRUE;")
    list_check = section.index("IsListEmpty(&Device->ScanoutList)", closing)
    prepare = section.index(
        "AppleDisplayPrepareFinalHandoffLocked(", list_check)
    async_stop = section.index("AppleDisplayStopAsyncConsumers(", prepare)
    platform_release = section.index(
        "AppleDisplayDcpPlatformRelease(", async_stop)
    require(closing < list_check < prepare < async_stop < platform_release,
            "stop path violates retirement and final-release ordering")
    checks += 1

events = last_block(
    DISPLAY,
    "static VOID AppleDisplayRtkitSwapEvent(",
    "static VOID AppleDisplayDrainPresentCallbacks(",
)
for token in (
    "APPLE_DISPLAY_PRESENT_EVENT_DROP_NO_CALLBACK",
    "AppleDisplayDirectV3RecordPresentEventEnqueue();",
    "APPLE_DISPLAY_PRESENT_EVENT_DROP_QUEUE_FULL",
):
    require(token in events, f"event queue census omits {token}")
    checks += 1
require("DbgPrint" not in events and "KdPrint" not in events,
        "present-event hot path logs")
checks += 1

a407_done = last_block(
    PLATFORM,
    "static void AppleDisplaySwapStartDone(",
    "static void AppleDisplaySwapSubmitDone(",
)
for token in (
    "a407_done_success_count",
    "a407_done_failure_count",
    "a407_done_last_dcp_id",
    "a408_push_success_count",
    "a408_push_failure_count",
    "a408_push_last_status",
):
    require(token in a407_done, f"A407/A408 push census omits {token}")
    checks += 1

a408_done = last_block(
    PLATFORM,
    "static void AppleDisplaySwapSubmitDone(",
    "static NTSTATUS AppleDisplayDcpepSwapStart(",
)
malformed = a408_done.index("a408_reply_malformed_count")
last_ret = a408_done.index("a408_reply_last_ret, Ret")
rejected = a408_done.index("a408_reply_rejected_count")
accepted = a408_done.index("a408_reply_accepted_count")
require(malformed < last_ret < rejected < accepted,
        "A408 reply verdict census is not ordered by parse and Ret")
checks += 1
require("a408_reply_last_ret_valid" in a408_done,
        "A408 last Ret lacks a validity latch")
checks += 1

print(f"direct-v3-diagnostics: OK ({checks} checks)")
