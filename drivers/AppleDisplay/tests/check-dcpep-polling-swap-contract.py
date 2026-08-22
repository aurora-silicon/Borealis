#!/usr/bin/env python3
"""Pin serialized A407/A408 service and exact-token D589 proof."""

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


def last_block(source: str, start: str, end: str) -> str:
    begin = source.rindex(start)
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
    "return dcpep_async_dispatch_payload(runtime, payload);",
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
    "AppleDisplayRtkitPlatformFailDcpepCommand(",
    "AppleDisplayArmDcpepWatchdogLocked(Device)",
):
    require(token in ring_worker, f"ring worker omits {token}")
    checks += 1

# Queued only when the ISR actually pushed. An unconditional periodic queue is
# what hung the machine in 0.1.747 and overflowed the AGX ring in 0.1.764.
require("if (!asi_disp_isr_ring_empty(&Device->IsrRing))" in DISPLAY,
        "ring worker is queued without checking the ISR actually pushed")
checks += 1

# A pushed command cannot depend on an interrupt to enforce its own deadline.
# The initial publish queues the worker, an empty drain arms an independent
# high-resolution timer for the runtime's absolute deadline, and the timer
# queues the same single-instance worker.
for token in (
    "asi_dcp_dcpep_runtime_async_deadline_us(",
    "ExAllocateTimer(",
    "ExSetTimer(AppleDisplayDcpepWatchdogTimer",
    "AppleDisplayDcpepWatchdogCallback",
    "AppleDisplayQueueRingWorker((PAPPLE_DISPLAY_DEVICE)Context)",
):
    require(token in DISPLAY, f"async watchdog omits {token}")
    checks += 1
present_v3 = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayPresentScanoutV3(",
    "static NTSTATUS AppleDisplayRegisterPresentCompletion(",
)
publish = present_v3.index("AppleDisplayRtkitPlatformPublishSurfaceV3(")
kick = present_v3.index("AppleDisplayQueueRingWorkerLocked(Device)", publish)
require(publish < kick,
        "first asynchronous primary does not start the receive watchdog")
checks += 1
require("InterlockedCompareExchange(&AppleDisplayRingWorkQueued, 1, 0) != 0"
        in DISPLAY,
        "ring worker is not CAS-guarded against piling up")
checks += 1

push = block(
    RUNTIME,
    "int asi_dcp_dcpep_runtime_push(",
    "int asi_dcp_dcpep_runtime_service(",
)
owner_match = push.index("runtime->call_pending != dcpep_async_depth")
top_level_guard = push.index(
    "runtime->call_pending != 0u && runtime->in_callback == 0u",
    owner_match,
)
slot = push.index("slot = &dcpep_async_stack[dcpep_async_depth]", top_level_guard)
send = push.index("ntasi_rtkit_runtime_send_application(", slot)
require(owner_match < top_level_guard < slot < send,
        "the runtime can overwrite an independent top-level command owner")
checks += 1

overlap_test = block(
    RUNTIME_TEST,
    "static void test_async_independent_top_level_overlap_is_refused(void)",
    "static void test_async_stale_ack_completes_nothing(void)",
)
for token in (
    "ASI_DCP_DCPEP_RUNTIME_ERR_STATE",
    "asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 1u",
    "outer.calls == 1 && inner.calls == 0",
    "asi_dcp_dcpep_runtime_outstanding(&f.dcpep) == 0u",
):
    require(token in overlap_test,
            f"single-command-owner regression omits {token}")
    checks += 1

a408_done = last_block(
    PLATFORM,
    "static void AppleDisplaySwapSubmitDone(",
    "static NTSTATUS AppleDisplayDcpepSwapStart(",
)
accepted_verdict = a408_done.index("a408_reply_accepted_count")
accept = a408_done.index(
    "asi_disp_swap_accept(&Platform->Swap, SwapId)", accepted_verdict)
surface = a408_done.index("AppleDisplayRtkitPlatformAcceptSurface(", accept)
advance = a408_done.index("AppleDisplayTransactionAdvance(", surface)
require(accepted_verdict < accept < surface < advance,
        "normal A408 path commits surface state before acceptance")
checks += 1

caps = block(
    DISPLAY,
    "static NTSTATUS AppleDisplayQueryScanoutCapsV3(",
    "static NTSTATUS AppleDisplayPresentScanoutV3(",
)
# asi_disp_swap_caps derives HasCompletion from DcpepReady alone, which is an
# assumption rather than evidence. The published pair must match the actual
# submit route and be re-gated on a completion this driver observed. The
# interrupt-backed D589 source may never be claimed by polling-only hardware.
require("Device->DcpPlatform.Rtkit.DcpepReady" in caps and
        "Device->DcpPlatform.Rtkit.IomfbClientOpen" in caps and
        "Device->DcpPlatform.InterruptsReady" in caps and
        "Device->DcpPlatform.PollingOnly" in caps and
        "Device->D589CompletionProven" in caps and
        "HasCompletion = false;" in caps and
        "Retirement = ASI_DISP_SWAP_RETIREMENT_QUIESCE;" in caps,
        "polling-only hardware still advertises an unproven completion source")
checks += 1
d589 = caps.index("APPLE_DISPLAY_COMPLETION_DCPEP_D589")
polled = caps.index("APPLE_DISPLAY_COMPLETION_DCPEP_POLLED")
route = caps.index("Device->DcpPlatform.Rtkit.DcpepReady")
proof = caps.index("Device->D589CompletionProven", route)
require(route < proof < caps.index("Device->DcpPlatform.InterruptsReady") <
        d589 < polled,
        "the interrupt-backed D589 source is not gated on InterruptsReady")
checks += 1
require(proof < polled,
        "the polled source is not gated on an observed completion")
checks += 1
require(caps.index("asi_disp_swap_caps") <
        route <
        caps.index("OutCaps->completion_source"),
        "the evidence gate does not govern the published capability pair")
checks += 1
require("APPLE_DISPLAY_COMPLETION_IBOOT_SYNC" not in caps,
        "iBoot command acknowledgement is exposed as physical retirement")
checks += 1
surface_switch = caps.index("OutCaps->supports_surface_switch")
require(caps.index("HasCompletion &&", surface_switch) > surface_switch and
        caps.index("asi_disp_swap_presents_closed(", surface_switch) >
        surface_switch,
        "closed or unproven DCPEP route can still advertise surface switching")
checks += 1

# The proof flag is a measurement. The platform waits for the exact host token,
# so a stale or unrelated completed_count cannot prove D589 for this probe.
probe = block(
    DISPLAY,
    "static VOID AppleDisplayProbeSwapCompletion(\n    _Inout_ PAPPLE_DISPLAY_DEVICE Device)",
    "static NTSTATUS AppleDisplayQueryScanoutCapsV3(",
)
probe_call = probe.index("AppleDisplayRtkitPlatformPublishProbeSurfaceV3(")
proof_gate = probe.index("if (NT_SUCCESS(status) &&", probe_call)
proof = probe.index("Device->D589CompletionProven = TRUE;", proof_gate)
source = probe.index("asi_disp_swap_set_completion_source(", proof_gate)
require(probe_call < proof_gate < source < proof,
        "the completion proof is not gated on the exact platform probe result")
checks += 1
require(DISPLAY.count("D589CompletionProven = TRUE") == 1,
        "the polled-completion proof is set outside the swap probe")
checks += 1
require("!Device->DcpPlatform.Rtkit.DcpepReady" in probe and
        "!Device->DcpPlatform.Rtkit.IomfbClientOpen" in probe and
        "Device->D589CompletionProven = FALSE;" in DISPLAY,
        "D589 proof can survive an epoch or be manufactured by iBoot")
checks += 1
require("asi_disp_swap_set_completion_source(&Platform->Swap, false);" in
        PLATFORM and
        PLATFORM.count("asi_disp_swap_set_completion_source") == 1,
        "boot advertises a completion source before current-epoch D589 proof")
checks += 1

transaction = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayRtkitPlatformPublishSurfaceTransaction(",
    "NTSTATUS AppleDisplayRtkitPlatformPublishSurface(",
)
probe_origin = transaction.index(
    "Origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE")
wait_command = transaction.index(
    "AppleDisplayTransactionWaitCommand(Platform, SwapId)", probe_origin)
wait_probe = transaction.index(
    "AppleDisplayTransactionWaitProbe(Platform, SwapId)", wait_command)
require(probe_origin < wait_command < wait_probe,
        "probe publication does not wait for its command and exact terminal")
checks += 1

probe_wait = block(
    PLATFORM,
    "static NTSTATUS AppleDisplayTransactionWaitProbe(",
    "static VOID AppleDisplayDirectV3IncrementOrigin(",
)
exact_wait = probe_wait.index(
    "while (AppleDisplayProbeTerminalToken != HostToken)")
service = probe_wait.index(
    "asi_dcp_dcpep_runtime_service(&Platform->Dcpep)", exact_wait)
exact_timeout = probe_wait.index(
    "AppleDisplayProbeTerminalToken != HostToken", service)
outcome = probe_wait.index("AppleDisplayProbeTerminalOutcome", exact_timeout)
require(exact_wait < service < exact_timeout < outcome and
        "ASI_DISP_SWAP_OUTCOME_COMPLETED" in probe_wait,
        "probe wait can be satisfied by another swap's completion")
checks += 1

notify_owner = block(
    PLATFORM,
    "static VOID AppleDisplayRtkitPlatformNotifyOwner(",
    "static VOID AppleDisplayTransactionAbandonOwner(",
)
origin = notify_owner.index(
    "Owner->origin == APPLE_DISPLAY_TRANSACTION_ORIGIN_PROBE")
terminal_outcome = notify_owner.index(
    "AppleDisplayProbeTerminalOutcome = Event->outcome", origin)
barrier = notify_owner.index("KeMemoryBarrier();", terminal_outcome)
terminal_token = notify_owner.index(
    "AppleDisplayProbeTerminalToken = Owner->host_token", barrier)
require(origin < terminal_outcome < barrier < terminal_token,
        "probe terminal token is published before its exact outcome")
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
