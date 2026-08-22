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

# The present MUST NOT wait for D589, and something MUST drain the mailbox.
#
# These two go together. The blocking wait was also the transport's pump, so
# removing it alone stopped every frame (0.1.763: mailbox_overflow=1, flip queue
# stalled at generation=0xc dequeued=0x4). It is only safe to delete once the
# receive path drains the mailbox on its own, which is what the armed DCP
# interrupt plus the PASSIVE ring worker do -- Asahi's IRQ-to-worker split.
require("AppleDisplayAwaitPollingSwap" not in PLATFORM,
        "the blocking D589 wait is back; a present must not wait for scanout")
checks += 1

ring_worker = block(
    DISPLAY,
    "static VOID AppleDisplayRingWorker(",
    "static VOID AppleDisplayDpcRoutine(",
)
for token in (
    # service(), not poll(). poll() dispatches DCP-initiated callbacks only and
    # cannot complete a PUSHED call, so a pushed ACK would sit in the mailbox
    # forever -- measured on 0.1.768 as 948,927 ISR entries against 990
    # messages, an interrupt storm with presents=54/0.
    "asi_dcp_dcpep_runtime_service(",
    "ExAcquireFastMutex(&Device->DcpRuntimeLock)",
    "ExReleaseFastMutex(&Device->DcpRuntimeLock)",
    "AppleDisplayDrainPresentCallbacks(Device)",
    # Refuse only under a BLOCKING call, which consumes its own ACK. A pushed
    # call consumes nothing and depends on this worker; testing call_pending == 0
    # conflated the two and deadlocked the transport against itself.
    "blocking_call_active",
):
    require(token in ring_worker, f"ring worker omits {token}")
    checks += 1

# Queued only when the ISR actually pushed. An unconditional periodic queue is
# what hung the machine in 0.1.747 and overflowed the AGX ring in 0.1.764.
require("if (!asi_disp_isr_ring_empty(&Device->IsrRing))" in DISPLAY,
        "ring worker is queued without checking the ISR actually pushed")
checks += 1
require("InterlockedCompareExchange(&AppleDisplayRingWorkQueued, 1, 0) != 0"
        in DISPLAY,
        "ring worker is not CAS-guarded against piling up")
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
