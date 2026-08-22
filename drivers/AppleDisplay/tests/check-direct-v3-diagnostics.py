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
prior_token = observe.index("AppleDisplaySwapTokenActive")
prior_dcp_id = observe.index("AppleDisplaySwapTokenDcpId")
prior_outcome = observe.index("asi_disp_swap_outcome(")
cmd_busy = observe.index("token_pair_overwrite_cmd_busy_count")
swap_pending = observe.index("token_pair_overwrite_swap_pending_count")
token_valid = observe.index("first_token_overwrite_valid")
overlap = observe.index("independent_top_level_overlap_count")
valid = observe.index("first_overlap_valid")
require(depth < prior_context < prior_token < prior_dcp_id < prior_outcome < cmd_busy <
        swap_pending < token_valid < overlap < valid,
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
        "token lifetime overwrite is not based on nonterminal tracker state")
checks += 1

transaction = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(",
    "NTSTATUS AppleDisplayRtkitPlatformPublishSurface(",
)
observe_call = transaction.index("AppleDisplayDirectV3ObserveTransaction(")
context_write = transaction.index("AppleDisplaySwapSubmitCtx.Platform = Platform")
control_token_write = transaction.index("AppleDisplaySwapTokenActive = SwapId;")
control_dcp_write = transaction.index("AppleDisplaySwapTokenDcpId = 0u;")
token_write = transaction.index(
    "&AppleDisplayDirectV3Diagnostics.current_token, SwapId")
push = transaction.index('"A407"')
result = transaction.index("AppleDisplayDirectV3RecordA407PushResult(")
require(observe_call < context_write < control_token_write < control_dcp_write <
        token_write < push < result,
        "A407 observer/result does not bracket every destructive write and push")
checks += 1
push_failure = transaction.index("if (CoreStatus != ASI_DCP_DCPEP_RUNTIME_OK)")
control_clear = transaction.index("AppleDisplaySwapTokenActive = 0u;", push_failure)
mirror_clear = transaction.index(
    "&AppleDisplayDirectV3Diagnostics.current_token, 0u", push_failure)
require(control_clear < mirror_clear,
        "A407 push failure clears the diagnostic mirror before control state")
checks += 1
require("DbgPrint" not in transaction and "KdPrint" not in transaction,
        "DIRECT_V3 transaction hot path logs")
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

token_map = block(
    PLATFORM,
    "uint32_t AppleDisplaySwapTokenForDcpId(",
    "/* A408 swap_submit is PUSHED",
)
require("ActiveToken = AppleDisplaySwapTokenActive;" in token_map and
        "ActiveDcpId = AppleDisplaySwapTokenDcpId;" in token_map,
        "token mapping does not use the original authoritative control pair")
checks += 1
for token in (
    "token_map_last_input_id",
    "token_map_hit_count",
    "token_map_miss_count",
    "current_origin",
    "token_map_last_origin",
):
    require(token in token_map, f"token map census omits {token}")
    checks += 1
require("AppleDisplayDirectV3Diagnostics.current_token)" not in token_map and
        "AppleDisplayDirectV3Diagnostics.current_dcp_id)" not in token_map,
        "token mapping uses diagnostic mirrors as control state")
checks += 1
require("static uint32_t AppleDisplaySwapTokenActive;" in PLATFORM and
        "static uint32_t AppleDisplaySwapTokenDcpId;" in PLATFORM,
        "original token control globals are not present")
checks += 1

start_failure = block(
    PLATFORM,
    "static void AppleDisplaySwapStartFailed(",
    "static void AppleDisplaySwapStartDone(",
)
require("uint32_t Token = AppleDisplaySwapTokenActive;" in start_failure and
        "AppleDisplaySwapTokenActive = 0u;" in start_failure and
        "AppleDisplaySwapTokenDcpId = 0u;" in start_failure,
        "A407 failure does not preserve the original control-state semantics")
checks += 1

a407_done = last_block(
    PLATFORM,
    "static void AppleDisplaySwapStartDone(",
    "static void AppleDisplaySwapSubmitDone(",
)
require(a407_done.index("AppleDisplaySwapTokenDcpId = SwapId;") <
        a407_done.index("AppleDisplayDirectV3Diagnostics.current_dcp_id"),
        "A407 completion updates the diagnostic mirror before control state")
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
