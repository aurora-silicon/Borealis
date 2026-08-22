#!/usr/bin/env python3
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

# The present MUST NOT wait for D589.
#
# This used to pin AppleDisplayAwaitPollingSwap, a bounded PASSIVE poll that ran
# until the swap reached a terminal state. That wait cost 15.4 ms of a 40.2 ms
# present -- a whole frame spent waiting for the panel to finish scanning out
# work DCP already owned -- and with swap_start (9.4 ms) and A408 (15.2 ms) in
# front of it made three serialised frame-length waits per present, a 25 fps
# ceiling measured with the guest CPU 0% busy.
#
# It is gone, and its absence is now the contract: completion is a DCP-initiated
# D589 callback dispatched by whichever mailbox drain runs next, which is how
# Asahi does it (dcp_swap_submit takes a callback; the swap completes from the
# receive path, never from the submitter).
require("AppleDisplayAwaitPollingSwap" not in PLATFORM,
        "the blocking D589 wait is back; a present must not wait for scanout")
checks += 1

# Something must still drain the tail. The common case is drained by the next
# present's own mailbox traffic, but the last frame before the desktop goes idle
# has no next present, and an unretired flip there is a TDR.
poll_swap = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayPollSwapCompletionV3(",
    "static NTSTATUS AppleDisplayPresentScanoutV3(",
)
for token in (
    "APPLE_DISPLAY_SWAP_POLL_SLICE",
    "asi_dcp_dcpep_runtime_poll(&Device->DcpPlatform.Rtkit.Dcpep)",
    "ExAcquireFastMutex(&Device->DcpRuntimeLock)",
    "ExReleaseFastMutex(&Device->DcpRuntimeLock)",
    "AppleDisplayDrainPresentCallbacks(Device)",
):
    require(token in poll_swap, f"bounded swap drain omits {token}")
    checks += 1
# Bounded, or it becomes the blocking wait it replaced.
require("for (slice = 0u; slice < APPLE_DISPLAY_SWAP_POLL_SLICE; slice++)"
        in poll_swap,
        "swap drain is not bounded to a fixed slice")
checks += 1

transaction = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(",
    "NTSTATUS AppleDisplayRtkitPlatformPublishSurface(",
)
accept = transaction.index("asi_disp_swap_accept(&Platform->Swap, SwapId)")
surface = transaction.index("AppleDisplayRtkitPlatformAcceptSurface(", accept)
require(accept < surface,
        "surface state is committed before the swap is accepted")
checks += 1
# The transaction returns as soon as the swap is submitted.
require("return STATUS_SUCCESS;" in transaction[surface:],
        "the transaction still blocks instead of returning after submit")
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
