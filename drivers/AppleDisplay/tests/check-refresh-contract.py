#!/usr/bin/env python3
"""Pin the selected-rate contract from DCP timing through WDDM scanout."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "AppleDisplay.c").read_text(encoding="utf-8")
MODE_TEST = (
    ROOT / "tests" / "AppleDisplayModeCoreTests.c"
).read_text(encoding="utf-8")
PLATFORM = (ROOT / "AppleDisplayRtkitPlatform.c").read_text(encoding="utf-8")
MODE = (ROOT / "AppleDisplayModeCore.c").read_text(encoding="utf-8")
MODE_H = (ROOT / "AppleDisplayModeCore.h").read_text(encoding="utf-8")
DCPEP = (
    ROOT.parent / "AppleDcp" / "AppleDcpDcpepCore.c"
).read_text(encoding="utf-8")
DCPEP_TEST = (
    ROOT.parent / "AppleDcp" / "tests" / "AppleDcpDcpepCoreTests.c"
).read_text(encoding="utf-8")
MEMORY = (
    ROOT.parent / "AppleAgxWddm" / "km" / "AppleAgxWddmMemory.c"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"display-refresh-contract: FAIL: {message}")


def block(source: str, start: str, end: str) -> str:
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def last_block(source: str, start: str, end: str) -> str:
    begin = source.rindex(start)
    return source[begin:source.index(end, begin)]


checks = 0

decode = block(
    MODE,
    "int asi_disp_j414s_refresh_from_selected_fps(",
    "int asi_disp_fb_validate(",
)
# The decoder matches a firmware rate against each whole-Hz mode WITH A
# TOLERANCE.  It must not go back to comparing against the exact
# ..._FPS_16_16 constants: DCP advertises the J414s ProMotion timing as
# 0x0078001F (120.000473 fps), and demanding equality with 120<<16 rejected
# the panel's own native mode and failed the device post-start (code 43).
for token in (
    "asi_disp_fps_matches_hz(selected_fps_16_16",
    "ASI_DISP_J414S_FALLBACK_REFRESH_HZ",
    "ASI_DISP_J414S_REFRESH_HZ",
    "return ASI_DISP_ERR_RANGE;",
):
    require(token in decode, f"selected-rate decoder omits {token}")
    checks += 1
require(
    "selected_fps_16_16 ==" not in decode and
    "selected_fps_16_16 !=" not in decode,
    "selected-rate decoder must not compare the firmware rate for equality",
)
checks += 1
require("UINT32_C(0x003c0000)" in MODE_TEST and
        "UINT32_C(0x00780000)" in MODE_TEST,
        "host tests do not pin exact selected 60/120 timing values")
checks += 1
# The tolerance must stay far tighter than the 60 Hz gap so a 60 Hz timing can
# never be decoded as 120 Hz.
require("#define ASI_DISP_FPS_TOLERANCE_16_16" in MODE_H,
        "mode core does not define a firmware-rate tolerance")
checks += 1

prepare = block(
    PLATFORM,
    "NTSTATUS AppleDisplayRtkitPlatformPrepare(",
    "NTSTATUS AppleDisplayRtkitPlatformConfigureSurface(",
)
require("asi_disp_swap_tracker_init(&Platform->Swap," in prepare and
        "ASI_DISP_SWAP_FRAME_NS_60HZ" in prepare and
        "ASI_DISP_SWAP_FRAME_NS_120HZ" not in prepare,
        "unselected/POST swap tracker does not default to 60 Hz")
checks += 1

admission = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(",
    "NTSTATUS AppleDisplayRtkitPlatformPublishSurface(",
)
start_request = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayTransactionStartRequest(",
    "static VOID AppleDisplayTransactionAdvance(",
)
decode_rate = start_request.index(
    "asi_disp_j414s_refresh_from_selected_fps(")
# A407 is PUSHED now, so the swap id, validation and reservation all moved into
# AppleDisplaySwapStartDone -- a push cannot be separated from the consumers of
# its reply. The ordering below is unchanged in substance: everything that can
# be decided before the wire still is, and everything that needs DCP's swap id
# happens once it exists.
a407 = start_request.index('"A407"')
timestamp_policy = start_request.index("asi_dcpep_j414s_uses_timestamps")
start_done = last_block(
    PLATFORM,
    "static void AppleDisplaySwapStartDone(",
    "static void AppleDisplaySwapSubmitDone(",
)
require("asi_dcpep_swap_start_v13_5_response_parse" in start_done and
        "asi_dcpep_swap_submit_v13_5_validate(&ctx->Config)" in start_done and
        "asi_disp_swap_reserve(" in start_done and
        "asi_dcp_dcpep_runtime_push(" in start_done,
        "A407 completion does not own the swap id, validation, reservation "
        "and the A408 push")
checks += 1
require(start_done.index("asi_dcpep_swap_start_v13_5_response_parse") <
        start_done.index("asi_dcpep_swap_submit_v13_5_validate(&ctx->Config)") <
        start_done.index("asi_disp_swap_reserve(") <
        start_done.index("asi_dcp_dcpep_runtime_push("),
        "A408 is pushed before the payload is validated and the swap reserved")
checks += 1
# Scoped to the PER-PRESENT transaction. The boot-time A407 during takeover is
# a one-off and stays a blocking call: it is not on the hot path, and it runs
# before the interrupt path that completions depend on is even established.
require("AppleDisplayDcpepSwapStart" not in admission and
        "AppleDisplayDcpepSwapStart" not in start_request,
        "the per-present A407 is blocking again; it must be pushed")
checks += 1
# A408 is PUSHED now, not called: it submits and returns, and its reply is
# consumed in AppleDisplaySwapSubmitDone. Blocking on it cost 15.7 ms of a
# 26.6 ms present and bought nothing the caller needed -- the swap id comes from
# swap_start above and the outcome arrives later on D589 either way.
# The selected rate and timestamp policy are fixed before A407 reaches the
# wire. Payload validation and reservation follow A407's returned DCP id, and
# both precede the A408 push as pinned above.
require(decode_rate < timestamp_policy < a407,
        "selected rate is not decoded and timestamp policy chosen before A407")
checks += 1
require("asi_dcp_dcpep_runtime_call_build" not in admission and
        "asi_dcp_dcpep_runtime_call_build" not in start_request and
        "asi_dcp_dcpep_runtime_call_build" not in start_done,
        "A408 is blocking again; it must be pushed")
checks += 1
builder = block(
    PLATFORM,
    "static int AppleDisplayRtkitPlatformBuildSwapSubmit(",
    "static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(",
)
require("asi_dcpep_swap_submit_v13_5_pack" in builder and
        "InputLength != ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE" in builder,
        "A408 large payload is not built directly into the serialized channel")
checks += 1
require("Request.width, Request.height, EffectiveRefreshHz" in start_request and
        # The config lives in the shared submit context now, because the A408
        # push outlives the transaction's stack frame.
        "AppleDisplaySwapSubmitCtx.Config.timestamp =\n        AppleDisplaySwapSubmitCtx.Config.use_timestamps" in start_request and
        ": 0u;" in start_request and
        "Request.width, Request.height, 120u" not in start_request,
        "60 Hz A408 can still carry guessed timestamp fields")
checks += 1
# The Ret != 0 verdict moved into the completion with the rest of A408's reply
# consumers. A pushed call has not filled its response buffer when it returns,
# so deciding at the call site reads an empty buffer -- that is exactly what
# stopped every frame in 0.1.761.
submit_done = last_block(
    PLATFORM,
    "static void AppleDisplaySwapSubmitDone(",
    "static NTSTATUS AppleDisplayDcpepSwapStart(",
)
reject = block(
    submit_done,
    "if (Ret != 0) {",
    "&AppleDisplayDirectV3Diagnostics.a408_reply_accepted_count",
)
require("ASI_DISP_SWAP_ABANDON_REJECTED" in reject and
        "AppleDisplayRtkitPlatformNotifyMappedSwap" in reject and
        "ret == 4u" in DCPEP_TEST,
        "A408 Ret=4 is not pinned as a definitive REJECTED event")
checks += 1
# The response buffer must outlive the push, or the completion parses freed
# stack memory.
# Both reply buffers now live in the file-scope submit context, so they outlive
# the push by construction rather than by a lone static in a stack frame.
require("uint8_t A407Response[ASI_DCPEP_SWAP_START_V13_5_OUTPUT_SIZE];" in PLATFORM and
        "uint8_t A408Response[ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE];" in PLATFORM and
        "static struct AppleDisplaySwapSubmitContext AppleDisplaySwapSubmitCtx;" in PLATFORM,
        "A407/A408 response buffers do not outlive the push")
checks += 1
swap_callback = last_block(
    DISPLAY,
    "static VOID AppleDisplayRtkitSwapEvent(",
    "static VOID AppleDisplayDrainPresentCallbacks(",
)
require("Completion.status = Event->outcome == "
        "ASI_DISP_SWAP_OUTCOME_COMPLETED" in swap_callback and
        "? APPLE_DISPLAY_PRESENT_COMPLETED" in swap_callback and
        ": APPLE_DISPLAY_PRESENT_ABANDONED" in swap_callback,
        "REJECTED swap events do not reach the display ABI as ABANDONED")
checks += 1

boot = block(
    PLATFORM,
    "NTSTATUS AppleDisplayRtkitPlatformBoot(",
    "NTSTATUS AppleDisplayRtkitPlatformQuiesce(",
)
require(boot.index("asi_disp_j414s_refresh_from_selected_fps(") <
        boot.index("asi_disp_swap_begin_epoch(") and
        "EffectiveRefreshHz == ASI_DISP_J414S_REFRESH_HZ" in boot,
        "swap epoch is not derived from the accepted DCP timing")
checks += 1

caps = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayQueryScanoutCapsV3(",
    "static NTSTATUS AppleDisplayPresentScanoutV3(",
)
require("Device->DcpPlatform.Rtkit.Swap.frame_period_ns" in caps and
        "ASI_DISP_SWAP_FRAME_NS_120HZ" not in caps,
        "v3 caps do not report the active swap epoch period")
checks += 1

require("Device->ActiveFixed120Enabled =\n        RefreshHz == "
        "ASI_DISP_J414S_REFRESH_HZ;" in DISPLAY and
        "Device->ActiveFixed120Enabled ? 1u : 0u" in DISPLAY,
        "active 120 state/diagnostic still reports requested policy")
checks += 1
start_device = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayStartDevice(",
    "static NTSTATUS AppleDisplayStopDevice(",
)
require("asi_disp_fixed_refresh_period_100ns(" in start_device and
        "Device->ActiveRefreshMilliHz = RefreshHz * 1000u;" in start_device and
        "asi_disp_timing_period_100ns(" not in start_device and
        "asi_disp_timing_refresh_millihz(" not in start_device,
        "active 60/120 timer state is not derived from the selected fixed rate")
checks += 1
power = block(
    DISPLAY,
    "static NTSTATUS AppleDisplaySetPowerState(",
    "static NTSTATUS AppleDisplayGetPossibleBrightness(",
)
require("Device->DcpPlatform.Rtkit.Fixed120Enabled !=" not in power and
        power.count("asi_disp_j414s_select_fixed_refresh(") == 2,
        "resume compares requested 120 policy instead of effective mode")
checks += 1
require(power.count(
            "ResumeSelectedFps =\n"
            "                Device->DcpPlatform.Rtkit.SelectedTimingFps16_16;")
        == 2 and
        power.count("ResolvedRefreshHz != Device->ActiveRefreshHz") == 2 and
        power.count(
            "ResumeSelectedFps != Device->ActiveDcpTimingFps16_16") == 2,
        "retained and rebooted D0 paths do not preserve the active period")
checks += 1

describe = block(
    MEMORY,
    "static NTSTATUS AgxwDescribeAllocationImpl(",
    "NTSTATUS AgxwDescribeAllocation(",
)
require("refresh_hz = adapter->Display.ActiveRefreshHz;" in describe and
        "AppleDisplayLibraryGetVSyncFrequency(" in describe and
        "&pDescribeAllocation->RefreshRate.Numerator" in describe and
        "&pDescribeAllocation->RefreshRate.Denominator" in describe and
        "RefreshRate.Numerator = refresh_hz;" not in describe and
        "RefreshRate.Numerator = 60u;" not in describe,
        "DescribeAllocation does not use the exact active VidPN rational")
checks += 1
require("ASI_DISP_J414S_FALLBACK_REFRESH_HZ" in describe and
        "ASI_DISP_J414S_REFRESH_HZ" in describe and
        "STATUS_INVALID_PARAMETER" in describe and
        "return STATUS_GRAPHICS_INVALID_FREQUENCY;" not in describe,
        "DescribeAllocation does not fail closed outside fixed 60/120")
checks += 1

codec_policy = block(
    DCPEP,
    "bool asi_dcpep_j414s_uses_timestamps(",
    "int asi_dcpep_swap_rec_set_timestamps(",
)
require("refresh_hz == 120u" in codec_policy and
        "refresh_hz >= 120u" not in codec_policy,
        "codec timestamp gate is not exact fixed 120 Hz")
checks += 1

print(f"display-refresh-contract: PASS ({checks} checks)")
