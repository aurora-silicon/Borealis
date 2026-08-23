#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Pin polling-only D589 service after A408 has already returned."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "AppleDisplay.c").read_text(encoding="utf-8")
PLATFORM = (ROOT / "AppleDisplayRtkitPlatform.c").read_text(encoding="utf-8")
RUNTIME = (
    ROOT.parent / "AppleDcp" / "AppleDcpDcpepRuntimeCore.c"
).read_text(encoding="utf-8")
RUNTIME_TEST = (
    ROOT.parent / "AppleDcp" / "tests" / "AppleDcpDcpepRuntimeCoreTests.c"
).read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"dcpep-polling-swap: FAIL: {message}")


def block(source: str, start: str, end: str) -> str:
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


checks = 0

# The poll..stop span covers both the nonblocking poll and the dispatch
# entry it delegates to (asi_dcp_dcpep_runtime_dispatch also serves the
# platform's shared iboot pump, so the classification logic lives once).
poll = block(
    RUNTIME,
    "int asi_dcp_dcpep_runtime_poll(",
    "void asi_dcp_dcpep_runtime_stop(",
)
for token in (
    "runtime->call_pending != 0",
    "status = service_once(runtime, &message);",
    "asi_dcp_dcpep_runtime_dispatch(runtime, message.payload)",
    "ack ||",
    "runtime->unrecognised_messages++",
    "status = dispatch_callback(runtime, payload);",
):
    require(token in poll, f"nonblocking runtime poll omits {token}")
    checks += 1

await_swap = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayAwaitPollingSwap(",
    "static int AppleDisplayDcpepCallback(",
)
for token in (
    "APPLE_DISPLAY_POLLING_SWAP_DEADLINE_FRAMES",
    "asi_disp_swap_outcome(&Platform->Swap, SwapId",
    "asi_dcp_dcpep_runtime_poll(&Platform->Dcpep)",
    "ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE",
    "AppleDisplayDcpepPump(Platform)",
    "asi_disp_swap_expire(&Platform->Swap",
    "STATUS_IO_TIMEOUT",
):
    require(token in await_swap, f"bounded PASSIVE swap wait omits {token}")
    checks += 1
require(await_swap.index("asi_dcp_dcpep_runtime_poll") <
        await_swap.index("AppleDisplayDcpepPump(Platform)"),
        "polling wait sleeps before attempting to service endpoint 0x37")
checks += 1

transaction = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(",
    "NTSTATUS AppleDisplayRtkitPlatformPublishSurface(",
)
accept = transaction.index("asi_disp_swap_accept(&Platform->Swap, SwapId)")
surface = transaction.index("AppleDisplayRtkitPlatformAcceptSurface(", accept)
wait = transaction.index("AppleDisplayAwaitPollingSwap(Platform, SwapId)")
require(accept < surface < wait,
        "accepted A408 is not pumped only after surface state is committed")
checks += 1

caps = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayQueryScanoutCapsV3(",
    "static NTSTATUS AppleDisplayPresentScanoutV3(",
)
# asi_disp_swap_caps derives HasCompletion from DcpepReady alone, which is an
# assumption rather than evidence. The published pair must be re-gated on a
# completion this driver actually observed, and the interrupt-backed D589
# source may never be claimed by polling-only hardware.
require("Device->DcpPlatform.InterruptsReady" in caps and
        "Device->DcpPlatform.PollingOnly" in caps and
        "Device->PolledSwapCompletionProven" in caps and
        "HasCompletion = false;" in caps and
        "Retirement = ASI_DISP_SWAP_RETIREMENT_QUIESCE;" in caps,
        "polling-only hardware still advertises an unproven completion source")
checks += 1
d589 = caps.index("APPLE_DISPLAY_COMPLETION_DCPEP_D589")
polled = caps.index("APPLE_DISPLAY_COMPLETION_DCPEP_POLLED")
require(caps.index("Device->DcpPlatform.InterruptsReady") < d589 < polled,
        "the interrupt-backed D589 source is not gated on InterruptsReady")
checks += 1
require(caps.index("Device->PolledSwapCompletionProven") < polled,
        "the polled source is not gated on an observed completion")
checks += 1
require(caps.index("asi_disp_swap_caps") <
        caps.index("Device->DcpPlatform.InterruptsReady") <
        caps.index("OutCaps->completion_source"),
        "the evidence gate does not govern the published capability pair")
checks += 1

# The proof flag is a measurement. It may only be set where a real completion
# was counted, and nowhere else in the driver.
probe = block(
    DISPLAY,
    "static VOID AppleDisplayProbeSwapCompletion(\n    _Inout_ PAPPLE_DISPLAY_DEVICE Device)",
    "static NTSTATUS AppleDisplayQueryScanoutCapsV3(",
)
require("Swap.completed_count != 0u" in probe and
        "Device->PolledSwapCompletionProven = TRUE;" in probe,
        "the swap probe does not require an observed completion")
checks += 1
require(DISPLAY.count("PolledSwapCompletionProven = TRUE") == 1,
        "the polled-completion proof is set outside the swap probe")
checks += 1

delayed = block(
    RUNTIME_TEST,
    "static void test_swap_complete_after_call_is_polled(void)",
    "static void test_unmodelled_callback_is_still_acknowledged(void)",
)
ack_call = delayed.index("asi_dcp_dcpep_runtime_call(&f.dcpep, \"A408\"")
late_callback = delayed.index("place_callback(&f", ack_call)
late_poll = delayed.index("asi_dcp_dcpep_runtime_poll(&f.dcpep)", late_callback)
require(ack_call < late_callback < late_poll and
        "f.observer.swap_id == 13u" in delayed and
        "ASI_DCP_DCPEP_RUNTIME_NO_MESSAGE" in delayed,
        "host regression does not reproduce ACK-before-D589 hardware order")
checks += 1

print(f"dcpep-polling-swap: OK ({checks} checks)")
