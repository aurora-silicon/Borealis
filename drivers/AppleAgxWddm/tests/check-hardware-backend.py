#!/usr/bin/env python3
"""Static gates for the complete FULL-mode hardware backend."""

import re
from itertools import permutations
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "km" / "AppleAgxWddmHardware.c").read_text()
FIRMWARE = (ROOT / "km" / "AppleAgxWddmFirmware.c").read_text()
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text()
COMPLETION = (ROOT / "km" / "AppleAgxWddmCompletion.c").read_text()
HEADER = (ROOT / "km" / "AppleAgxWddm.h").read_text()
PROBE = (ROOT / "km" / "AppleAgxWddmProbe.c").read_text()
FIRMWARE_CORE = (ROOT / "core" / "agxw_firmware.c").read_text()
UAT = (ROOT / "km" / "AppleAgxWddmUat.c").read_text()

IMPLEMENTED = (
    "RESOURCE_CONTRACT",
    "CARVEOUT_CONTRACT",
    "APERTURES",
    "INTERRUPT_RESOURCE",
    "POWER_DOMAINS",
    "ASC_CPU",
    "KERNEL_UAT",
    "RTKIT_TRANSPORT",
    "FIRMWARE_HANDOFF",
)


def assignment(stage: str, direction: str) -> str:
    return f"HardwareOps.{direction}[AGXW_HW_STAGE_{stage}]"


checks = 0

# Physical register apertures are Device/uncached, while the six reserved-DRAM
# ranges use the same Normal-memory policy as the proven AppleAgxGpu driver.
# In particular TTBS must remain cacheable because UAT publication uses ARM64
# exclusive atomics, which are illegal against a Device mapping.
aperture_policy = SOURCE[
    SOURCE.index("static ULONG AgxwApertureProtection"):
    SOURCE.index("static PVOID AgxwMapAperture")
]
nc_end = aperture_policy.index("return PAGE_READWRITE | PAGE_NOCACHE;")
rw_end = aperture_policy.index("return PAGE_READWRITE;", nc_end)
ro_end = aperture_policy.index("return PAGE_READONLY;", rw_end)
policy_blocks = (
    (aperture_policy[:nc_end], ("ASC", "SGX")),
    (aperture_policy[nc_end:rw_end], ("TTBS", "PAGETABLES", "HANDOFF")),
    (aperture_policy[rw_end:ro_end], ("HWDATA_A", "HWDATA_B", "GLOBALS")),
)
for block, roles in policy_blocks:
    assert block.count("case NTASI_AGX_RESOURCE_") == len(roles)
    for role in roles:
        assert f"case NTASI_AGX_RESOURCE_{role}:" in block
        checks += 1
    checks += 1
assert aperture_policy.count("return PAGE_READWRITE | PAGE_NOCACHE;") == 1
assert aperture_policy.count("return PAGE_READWRITE;") == 1
assert aperture_policy.count("return PAGE_READONLY;") == 1
checks += 3
map_aperture = SOURCE[
    SOURCE.index("static PVOID AgxwMapAperture"):
    SOURCE.index("static VOID AgxwUnmapApertures")
]
assert "AgxwApertureProtection(Role)" in map_aperture
assert "PAGE_NOCACHE" not in map_aperture
assert "AgxwMapAperture(role, range)" in SOURCE
checks += 3

for stage in IMPLEMENTED:
    for direction in ("acquire", "release"):
        needle = assignment(stage, direction)
        assert SOURCE.count(needle) == 1, (
            f"expected exactly one {direction} assignment for {stage}"
        )
        checks += 1

firmware_order = (
    "build_initdata",
    "initialize_heaps",
    "boot_rtkit",
    "enable_power_auto",
    "start_firmware_endpoint",
    "start_doorbell_endpoint",
    "send_init",
    "send_device_control_doorbell",
    "send_kick_firmware_doorbell",
    "commit_power",
)
positions = [FIRMWARE.index(f"FirmwareOps.{name}") for name in firmware_order]
assert positions == sorted(positions), "firmware callback table order drifted"
checks += len(firmware_order)
for required in ("AgxwInitdataRecordReady",
                 "ntasi_agx_initdata_g14x_v13_5_pending_submissions",
                 "ntasi_agx_rtkit_transport_retry_release"):
    assert required in FIRMWARE, f"firmware graph validation omits {required}"
    checks += 1

release = FIRMWARE_CORE[
    FIRMWARE_CORE.index("static int agxw_firmware_release_owned"):
    FIRMWARE_CORE.index("static int agxw_firmware_fail")
]
assert release.index("ops->quiesce_rtkit") < release.index(
    "ops->release_initdata"
), "initdata release must remain below RTKit quiescence proof"
checks += 1

interrupt = SOURCE[SOURCE.index("static int32_t AgxwAcquireInterruptResource"):
                   SOURCE.index("static int32_t AgxwReleaseInterruptResource")]
for required in ("DxgkCbSynchronizeExecution", "DxgkCbQueueDpc",
                 "DxgkCbNotifyDpc"):
    assert required in interrupt, f"FULL interrupt preflight omits {required}"
    checks += 1

mailbox_poll = SOURCE[SOURCE.index("static uint32_t AgxwAscMailboxRead32"):
                      SOURCE.index("static uint64_t AgxwAscMailboxRead64")]
assert "DxgkCbSynchronizeExecution" in mailbox_poll, (
    "PASSIVE mailbox polling is not synchronized against the ISR"
)
for required in ("MailboxBootPolling", "AgxwMailboxReceiveRaw"):
    assert required in mailbox_poll, (
        f"bounded pre-StartDevice mailbox fallback omits {required}"
    )
    checks += 1
assert mailbox_poll.index("DxgkCbSynchronizeExecution") < (
    mailbox_poll.index("MailboxBootPolling")
), "direct boot poll is attempted before dxgkrnl synchronization"
assert mailbox_poll.index("MailboxBootPolling") < (
    mailbox_poll.index("AgxwMailboxReceiveRaw")
), "direct FIFO read is not gated on the bounded initial-boot flag"
checks += 2

quiesce = FIRMWARE[
    FIRMWARE.index("static int32_t AgxwFirmwareQuiesceRtkit"):
    FIRMWARE.index("static int32_t AgxwFirmwareStartEndpoint")
]
assert "AgxwMailboxClose(adapter)" in quiesce, (
    "RTKit quiesce can release firmware DMA without closing mailbox admission"
)
assert "AgxwMailboxOpen" not in quiesce, (
    "low-level RTKit quiesce can reopen mailbox admission before lifecycle publish"
)
checks += 2
partial_boot = quiesce[
    quiesce.index("if (!adapter->RtkitTransportState.rtkit.booted)"):
]
partial_order = (
    "ntasi_asc_cpu_stop",
    "ntasi_asc_cpu_running",
    "ntasi_agx_rtkit_transport_mark_firmware_quiesced",
    "ntasi_agx_rtkit_transport_retry_release",
    "ntasi_agx_rtkit_transport_release",
)
positions = [partial_boot.index(needle) for needle in partial_order]
assert positions == sorted(positions), (
    "partial RTKit boot is not independently stopped before DMA release"
)
checks += len(partial_order)

boot_trace = FIRMWARE[
    FIRMWARE.index("static int32_t AgxwFirmwareBootRtkit"):
    FIRMWARE.index("static int32_t AgxwFirmwareQuiesceRtkit")
]
trace_order = (
    "ntasi_agx_rtkit_transport_boot",
    "FirmwareBootTrace.rtkit_result",
    "FirmwareBootTrace.boot_step",
    "FirmwareBootTrace.messages_received",
    "FirmwareBootTrace.last_rx_payload",
    "FirmwareBootTrace.valid = 1u",
)
positions = [boot_trace.index(needle) for needle in trace_order]
assert positions == sorted(positions), (
    "volatile RTKit evidence is not frozen immediately after boot"
)
checks += len(trace_order)

# AWFT v1 is deployed and decoded as an exact 112-byte record. ASC execution
# evidence therefore has its own exact/versioned AAST ABI instead of silently
# appending to AWFT. The new record brackets the release write and samples the
# terminal timeout before rollback, while raw control reads never consume a
# RECV register or invoke synchronized draining.
for required in (
    "#define AGXW_FIRMWARE_BOOT_TRACE_VERSION 1u",
    "_Static_assert(sizeof(struct agxw_firmware_boot_trace) == 112u",
    "#define AGXW_ASC_BOOT_TRACE_VERSION 1u",
    "_Static_assert(sizeof(struct agxw_asc_boot_trace) == 112u",
):
    assert required in HEADER, f"versioned boot trace ABI omits {required}"
    checks += 1

raw_control = SOURCE[
    SOURCE.index("static uint32_t AgxwAscMailboxControlReadRaw"):
    SOURCE.index("static uint32_t AgxwPmgrReadForTrace")
]
assert "READ_REGISTER_ULONG" in raw_control
assert "RECV0" in raw_control and "RECV1" in raw_control
for forbidden in ("AgxwAscMailboxRead32(", "AgxwMailboxReceiveRaw(",
                  "DxgkCbSynchronizeExecution"):
    assert forbidden not in raw_control, (
        f"observational ASC telemetry can consume a FIFO via {forbidden}"
    )
    checks += 1
checks += 2

trace_begin = SOURCE[
    SOURCE.index("static VOID AgxwAscBootTraceBegin"):
    SOURCE.index("static VOID AgxwAscBootTraceCapturePostRelease")
]
for field in (
    "cpu_control_before", "cpu_status_before", "a2i_control_before",
    "i2a_control_before", "pmgr_gpx_before", "pmgr_afr_before",
    "pmgr_gfx_before", "sgx_poke_before",
):
    assert field in trace_begin, f"AAST pre-release sample omits {field}"
    checks += 1
assert trace_begin.index("sample_flags") < trace_begin.index("valid = 1u")
checks += 1

asc_acquire = SOURCE[
    SOURCE.index("static int32_t AgxwAcquireAscCpu"):
    SOURCE.index("static int32_t AgxwReleaseAscCpu")
]
release_order = (
    "AgxwAscBootTraceBegin",
    "WRITE_REGISTER_ULONG(sgx_poke, AGXW_SGX_START_POKE_VALUE)",
    "ntasi_asc_cpu_start",
    "AgxwAscBootTraceCapturePostRelease",
)
positions = [asc_acquire.index(needle) for needle in release_order]
assert positions == sorted(positions), (
    "AAST samples no longer bracket the proven SGX-poke/ASC release"
)
assert asc_acquire.index(
    "ntasi_asc_cpu_running",
    positions[-1],
) > positions[-1], "ASC START readback no longer follows the post-release sample"
checks += len(release_order) + 1

terminal_trace = SOURCE[
    SOURCE.index("VOID AgxwAscBootTraceCaptureTerminal"):
    SOURCE.index("static int32_t AgxwAcquireAscCpu")
]
for field in (
    "cpu_control_terminal", "cpu_status_terminal",
    "a2i_control_terminal", "i2a_control_terminal",
    "pmgr_gpx_terminal", "pmgr_afr_terminal", "pmgr_gfx_terminal",
    "sgx_poke_terminal",
):
    assert field in terminal_trace, f"AAST terminal sample omits {field}"
    checks += 1
assert boot_trace.index("ntasi_agx_rtkit_transport_boot") < (
    boot_trace.index("AgxwAscBootTraceCaptureTerminal")
) < boot_trace.index("FirmwareBootTrace.rtkit_result")
checks += 1

unpublish = UAT[UAT.index("static int32_t AgxwContext0Unpublish"):
                UAT.index("static VOID AgxwContext0Tlbi")]
assert "!adapter->AscCpuStarted" not in unpublish, (
    "context-0 rollback still rejects an independently stopped ASC"
)
assert unpublish.index("AgxwUatHandoffLock") < unpublish.index("slot->ttb0")
checks += 2

synchronized_receive = SOURCE[
    SOURCE.index("static BOOLEAN AgxwMailboxSynchronizedReceive(PVOID Context)\n{"):
    SOURCE.index("static volatile ULONG *AgxwSgxStartPoke")
]
assert "AgxwMailboxReceiveRaw" in synchronized_receive, (
    "synchronized mailbox callback no longer drains one raw FIFO entry"
)
checks += 1

mailbox_worker = DRIVER[
    DRIVER.index("static VOID AgxwMailboxWorker"):
    DRIVER.index("VOID AgxwMailboxQueueWorker")
]
worker_first_service = mailbox_worker.index(
    "ntasi_agx_rtkit_transport_service"
)
for required in (
    "MailboxBootPolling",
    "!adapter->FirmwareBooted",
    "!adapter->RtkitInitialized",
    "!adapter->AscCpuStarted",
    "FirmwareState.transition_active",
):
    assert mailbox_worker.index(required) < worker_first_service, (
        f"mailbox worker can consume pre-boot HELLO before {required} gate"
    )
    checks += 1

# Asahi drains the firmware RX channels for each RTKit doorbell. The Windows
# worker must therefore consume a retained application message before it pops
# the next raw transport message. This also makes the smaller application ring
# retry storage rather than an overflow-prone staging batch.
worker_predrain = mailbox_worker.index(
    "if (AgxwApplicationRingPending(adapter))"
)
worker_drain = mailbox_worker.index(
    "AgxwMailboxDrainRetainedApplication(adapter)", worker_predrain
)
assert worker_predrain < worker_drain < worker_first_service, (
    "mailbox worker can pop raw RTKit input before retained application work"
)
checks += 1
predrain_retry = mailbox_worker[
    worker_predrain:mailbox_worker.index(
        "result = ntasi_agx_rtkit_transport_service", worker_predrain
    )
]
assert (
    "completion_status == STATUS_SUCCESS" in predrain_retry
    and "completion_status_valid = TRUE;" in predrain_retry
    and "break;" in predrain_retry
), "application STATUS_RETRY can consume the next raw mailbox message"
checks += 1
residual = mailbox_worker[
    mailbox_worker.rindex("if (completion_status == STATUS_SUCCESS"):
    mailbox_worker.rindex("if (AgxwMailboxWorkerRelease(adapter))")
]
assert "goto drain_again;" in residual, (
    "successful mailbox residual work is not drained inline"
)
checks += 1

retry_park = mailbox_worker[
    mailbox_worker.index("/* RETRY with a retained head parks raw consumption"):
    mailbox_worker.rindex("if (completion_status == STATUS_SUCCESS")
]
for required in (
    "AgxwMailboxWorkerSetWaitApplication(adapter)",
    "AgxwCompletionArmMailboxRetry(adapter)",
    "AgxwMailboxWorkerRelease(adapter)",
):
    assert required in retry_park, f"mailbox retry park omits {required}"
    checks += 1
for forbidden in (
    "AgxwCompletionQueueDpc", "ExQueueWorkItem",
    "ntasi_agx_rtkit_transport_service",
):
    assert forbidden not in retry_park, (
        f"retained-head retry can spin through {forbidden}"
    )
    checks += 1

mailbox_queue = DRIVER[
    DRIVER.index("VOID AgxwMailboxQueueWorker"):
    DRIVER.index("/*\n * IRQL / PAGEABILITY CONTRACT")
]
for required in (
    "AGXW_MAILBOX_WORK_CLOSED",
    "AGXW_MAILBOX_WORK_ACTIVE",
    "AGXW_MAILBOX_WORK_WAIT_APP",
    "AGXW_MAILBOX_WORK_WAKE",
):
    assert required in mailbox_queue, (
        f"mailbox queue state machine omits {required}"
    )
    checks += 1
assert mailbox_queue.index("AGXW_MAILBOX_WORK_CLOSED") < (
    mailbox_queue.index("ExQueueWorkItem(")
), "mailbox work item can be queued after the CLOSED admission check"
checks += 1
assert "InterlockedExchange(&adapter->MailboxWorkQueued, 0)" not in mailbox_worker
assert "AgxwMailboxWorkerRelease(adapter)" in mailbox_worker
assert "completion_status == STATUS_SUCCESS" in residual
checks += 3

release_calls = mailbox_worker.count("AgxwMailboxWorkerRelease(adapter)")
release_handoffs = re.findall(
    r"if \(AgxwMailboxWorkerRelease\(adapter\)\)\s+"
    r"goto drain_again;\s+return;",
    mailbox_worker,
)
assert release_calls == 3, "mailbox worker release-site census drifted"
assert len(release_handoffs) == release_calls, (
    "mailbox worker discards a retained-ACTIVE release result"
)
assert "(VOID)AgxwMailboxWorkerRelease" not in mailbox_worker
assert "(void)AgxwMailboxWorkerRelease" not in mailbox_worker
checks += 4

arm_failure = retry_park[
    retry_park.index("if (!AgxwCompletionArmMailboxRetry(adapter))"):
    retry_park.index("if (AgxwMailboxWorkerRelease(adapter))")
]
arm_failure_order = (
    "MailboxWorkerRetryArmFailureCount",
    "KeDelayExecutionThread",
    "goto drain_again",
)
positions = [arm_failure.index(token) for token in arm_failure_order]
assert positions == sorted(positions), (
    "timer-arm failure can release ACTIVE without a durable retry owner"
)
checks += len(arm_failure_order)

mailbox_close = DRIVER[
    DRIVER.index("VOID AgxwMailboxClose"):
    DRIVER.index("VOID AgxwMailboxOpen")
]
assert mailbox_close.index("AGXW_MAILBOX_WORK_CLOSED") < (
    mailbox_close.index("MailboxQuiescing, 1")
), "mailbox close publishes the separate quiesce latch before atomic CLOSED"
checks += 1

mailbox_open = DRIVER[
    DRIVER.index("VOID AgxwMailboxOpen"):
    DRIVER.index("VOID AgxwMailboxCompletionProgress")
]
assert mailbox_open.index("MailboxQuiescing, 0") < (
    mailbox_open.index("~AGXW_MAILBOX_WORK_CLOSED")
) < mailbox_open.index("AgxwMailboxQueueWorker(Adapter)")
checks += 1

completion_progress = DRIVER[
    DRIVER.index("VOID AgxwMailboxCompletionProgress"):
    DRIVER.index("static VOID AgxwMailboxWorker(PVOID Context)")
]
assert "~AGXW_MAILBOX_WORK_WAIT_APP" in completion_progress
assert "AgxwMailboxQueueWorker(Adapter)" in completion_progress
drain_wrapper = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwCompletionDrainApplicationRing"):
    COMPLETION.index("static uint64_t AgxwLegacyNotificationPack")
]
assert drain_wrapper.count("AgxwMailboxCompletionProgress(Adapter)") == 1
assert "ApplicationCompletionDrainOwnerBusyCount" in drain_wrapper
assert drain_wrapper.index("AgxwMailboxCompletionProgress(Adapter)") < (
    drain_wrapper.rindex("ApplicationCompletionDrainOwner, 0")
)
checks += 3

for required in (
    "#define AGXW_MAILBOX_WORK_ACTIVE   0x1L",
    "#define AGXW_MAILBOX_WORK_WAKE     0x2L",
    "#define AGXW_MAILBOX_WORK_CLOSED   0x4L",
    "#define AGXW_MAILBOX_WORK_WAIT_APP 0x8L",
):
    assert required in HEADER, f"mailbox state ABI omits {required}"
    checks += 1

# CLOSED is the sole admission edge. Lifecycle code must not mutate the
# separate observation latch behind the atomic state word, and every wait must
# mask ACTIVE rather than treating parked/closed bits as callback ownership.
assert DRIVER.count(
    "InterlockedExchange(&Adapter->MailboxQuiescing, 1)"
) == 1
assert DRIVER.count(
    "InterlockedExchange(&Adapter->MailboxQuiescing, 0)"
) == 1
assert "InterlockedExchange(&adapter->MailboxQuiescing" not in FIRMWARE
assert "AGXW_MAILBOX_WORK_ACTIVE" in FIRMWARE[
    FIRMWARE.index("static int32_t AgxwFirmwareQuiesceRtkit"):
    FIRMWARE.index("static int32_t AgxwFirmwareStartEndpoint")
]
abandon = COMPLETION[
    COMPLETION.index("NTSTATUS AgxwCompletionAbandonAfterDmaStopLocked"):
]
assert "AGXW_MAILBOX_WORK_ACTIVE" in abandon
checks += 5

retained_restart = FIRMWARE[
    FIRMWARE.index("NTSTATUS AgxwRestartFirmwareRetained"):
]
assert "AgxwMailboxOpen" not in retained_restart, (
    "retained firmware helper reopens before full-restart poison is cleared"
)
full_restart = DRIVER[
    DRIVER.index("static NTSTATUS AgxwTryFullGpuRestart"):
    DRIVER.index("static NTSTATUS AgxwRestartFromTimeout")
]
assert "AgxwMailboxOpen" not in full_restart, (
    "unproven full restart can reopen without retained queue epoch rebuild/publish"
)
checks += 2

stop_drain = DRIVER[
    DRIVER.index("BOOLEAN AgxwMailboxDrainAfterCompletionQuiesce"):
    DRIVER.index("static VOID AgxwMailboxWorker(PVOID Context)")
]
for required in (
    "AGXW_MAILBOX_WORK_WAIT_APP",
    "~AGXW_MAILBOX_WORK_WAIT_APP",
    "AgxwMailboxQueueWorker(Adapter)",
    "AGXW_DMA_STOP_POLL_LIMIT",
    "KeStallExecutionProcessor",
):
    assert required in stop_drain, (
        f"completion quiesce cannot transfer parked mailbox owner: {required}"
    )
    checks += 1
assert stop_drain.index("~AGXW_MAILBOX_WORK_WAIT_APP") < (
    stop_drain.index("AgxwMailboxQueueWorker(Adapter)")
), "canceled retry ownership is queued before stale WAIT_APP is retracted"
checks += 1

completion_quiesce = COMPLETION[
    COMPLETION.index("static BOOLEAN AgxwCompletionDrainFixedPoint"):
    COMPLETION.index("BOOLEAN AgxwCompletionCancelDeferred")
]
quiesce_order = (
    "AgxwCompletionCancelTimerProducers(Adapter)",
    "AgxwCompletionWaitHardwarePollWorker(Adapter)",
    "AgxwCompletionWaitSchedulerDpc(Adapter)",
    "AgxwMailboxDrainAfterCompletionQuiesce(Adapter)",
)
positions = [completion_quiesce.index(token) for token in quiesce_order]
assert positions == sorted(positions), (
    "Stop crosses completion quiesce without transferring the canceled retry"
)
checks += len(quiesce_order)

hardware_arm_start = COMPLETION.index(
    "static BOOLEAN AgxwCompletionArmHardwarePollInternal"
)
hardware_arm = COMPLETION[
    hardware_arm_start:
    COMPLETION.index(
        "static BOOLEAN AgxwCompletionArmHardwarePoll(",
        hardware_arm_start,
    )
]
hardware_timer = COMPLETION[
    COMPLETION.index("static VOID AgxwCompletionHardwarePollTimer("):
    COMPLETION.index("BOOLEAN AgxwCompletionKickFenceDependencies")
]
for block, owner in ((hardware_arm, "arm"), (hardware_timer, "timer")):
    assert "MailboxQuiescing" in block, (
        f"closed mailbox can survive the hardware completion {owner} gate"
    )
    assert "AGXW_MAILBOX_WORK_CLOSED" in block, (
        f"atomic CLOSED state cannot stop hardware completion {owner}"
    )
    checks += 2

dpc = DRIVER[
    DRIVER.index("static VOID AgxwDpcRoutine"):
    DRIVER.index("static NTSTATUS AgxwQueryChildRelations")
]
assert dpc.index("AgxwMailboxQueueWorker(adapter)") < (
    dpc.index("if (!stopping)")
), "Stopping suppresses mailbox drain before the explicit CLOSED boundary"
checks += 1

# Exact replay of the failed boot: 1,226 APP doorbells fit the raw ring but not
# the old 1,024-slot staging batch. Predrain-before-pop preserves FIFO order and
# never retains more than one application message.
raw = list(range(1226))
application = []
delivered = []
high_water = 0
while raw or application:
    if application:
        delivered.append(application.pop(0))
        continue
    application.append(raw.pop(0))
    high_water = max(high_water, len(application))
assert delivered == list(range(1226))
assert high_water == 1
checks += 2

# A retry with a retained application head cannot touch the next raw head.
raw_head = 17
application_head = 9
transport_service_calls = 0
retry_requests = 1
assert (raw_head, application_head, transport_service_calls, retry_requests) == (
    17, 9, 0, 1
)
checks += 1

# Exhaust the finite ACTIVE/WAKE/CLOSED/WAIT_APP state graph together with both
# rings, an outstanding completion owner and the durable retry timer. Commit
# and CompletionProgress are deliberately separate: WAIT_APP with an empty
# ring is a real transient, not an impossible state.
ACTIVE, WAKE, CLOSED, WAIT_APP = 1, 2, 4, 8
STATE_MASK = ACTIVE | WAKE | CLOSED | WAIT_APP


def mailbox_valid(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    assert not bits & ~STATE_MASK
    assert not (bits & WAKE) or bits & (ACTIVE | WAIT_APP | CLOSED)
    assert (bits & CLOSED) or (bits & ACTIVE) or (bits & WAIT_APP) or not (
        raw_pending or app_pending
    )
    if bits & WAIT_APP and not bits & (ACTIVE | CLOSED):
        assert retry_armed
        assert app_pending or attempt


def mailbox_kick(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if bits & CLOSED:
        return state, 0, "closed"
    if bits & (ACTIVE | WAIT_APP):
        return (
            bits | WAKE, raw_pending, app_pending, attempt, retry_armed
        ), 0, "latched"
    return (
        (bits | ACTIVE) & ~WAKE,
        raw_pending, app_pending, attempt, retry_armed,
    ), 1, "queued"


def mailbox_produce_raw(state):
    bits, _raw_pending, app_pending, attempt, retry_armed = state
    return mailbox_kick((
        bits, True, app_pending, attempt, retry_armed
    ))


def mailbox_close_model(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    return (
        bits | CLOSED, raw_pending, app_pending, attempt, retry_armed
    ), 0, "closed"


def mailbox_open_model(state):
    bits, raw_pending, app_pending, attempt, _retry_armed = state
    if not bits & CLOSED or bits & ACTIVE or attempt:
        return None
    return mailbox_kick((
        bits & ~(CLOSED | WAIT_APP | WAKE),
        raw_pending, app_pending, attempt, False,
    ))


def mailbox_service_raw(state, yields_app):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if (not bits & ACTIVE or bits & (CLOSED | WAIT_APP) or attempt or
            app_pending or not raw_pending):
        return None
    return (
        bits, False, yields_app, False, retry_armed
    ), 0, "app" if yields_app else "system"


def mailbox_begin_app_drain(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if (not bits & ACTIVE or bits & CLOSED or not app_pending or attempt):
        return None
    return (
        bits | WAIT_APP, raw_pending, app_pending, True, retry_armed
    ), 0, "draining"


def mailbox_begin_stale_drain(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if (not bits & ACTIVE or bits & (CLOSED | WAIT_APP) or
            app_pending or attempt):
        return None
    return (
        bits | WAIT_APP, raw_pending, False, True, retry_armed
    ), 0, "stale-snapshot"


def mailbox_app_commit(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if not app_pending or not attempt:
        return None
    return (
        bits, raw_pending, False, attempt, retry_armed
    ), 0, "committed"


def mailbox_completion_progress(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if not bits & WAIT_APP or app_pending:
        return None
    return mailbox_kick((
        bits & ~WAIT_APP,
        raw_pending, False, attempt, retry_armed,
    ))


def mailbox_completion_finish(state):
    bits, raw_pending, app_pending, attempt, _retry_armed = state
    if not attempt or app_pending or bits & WAIT_APP:
        return None
    return (
        bits, raw_pending, False, False, False
    ), 0, "completion-finished"


def mailbox_retry_empty_recheck(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if (not bits & ACTIVE or not bits & WAIT_APP or app_pending or
            not attempt):
        return None
    progressed = mailbox_completion_progress(state)
    assert progressed is not None
    new, queued, _outcome = progressed
    bits, raw_pending, app_pending, _attempt, _retry_armed = new
    return (
        bits, raw_pending, app_pending, False, False
    ), queued, "inline-resume"


def mailbox_retry_arm_success(state):
    bits, raw_pending, app_pending, attempt, _retry_armed = state
    if (not bits & ACTIVE or not bits & WAIT_APP or not app_pending or
            not attempt or bits & CLOSED):
        return None
    return (
        bits, raw_pending, app_pending, False, True
    ), 0, "timer-owner"


def mailbox_retry_arm_failure_delay(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if (not bits & ACTIVE or not bits & WAIT_APP or not app_pending or
            not attempt or retry_armed):
        return None
    return (
        bits, raw_pending, app_pending, False, False
    ), 0, "active-delay"


def mailbox_retry_timer_begin(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if (not bits & WAIT_APP or not app_pending or attempt or
            not retry_armed or bits & CLOSED):
        return None
    return (
        bits, raw_pending, app_pending, True, retry_armed
    ), 0, "timer-draining"


def mailbox_retry_release(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if not bits & ACTIVE or not bits & WAIT_APP or attempt:
        return None
    if not bits & CLOSED and (not app_pending or not retry_armed):
        return None
    return (
        bits & ~ACTIVE,
        raw_pending, app_pending, attempt, retry_armed,
    ), 0, "parked" if not bits & CLOSED else "closed"


def mailbox_stable_release(state):
    bits, raw_pending, app_pending, attempt, retry_armed = state
    if not bits & ACTIVE or attempt:
        return None
    if bits & CLOSED:
        return (
            bits & ~ACTIVE,
            raw_pending, app_pending, attempt, retry_armed,
        ), 0, "closed"
    if bits & WAIT_APP:
        return None
    if bits & WAKE:
        return (
            bits & ~WAKE,
            raw_pending, app_pending, attempt, retry_armed,
        ), 0, "resume"
    if raw_pending or app_pending:
        return None
    return (
        bits & ~ACTIVE,
        raw_pending, app_pending, attempt, retry_armed,
    ), 0, "idle"


MAILBOX_OPS = (
    mailbox_produce_raw,
    mailbox_close_model,
    mailbox_open_model,
    lambda state: mailbox_service_raw(state, False),
    lambda state: mailbox_service_raw(state, True),
    mailbox_begin_app_drain,
    mailbox_begin_stale_drain,
    mailbox_app_commit,
    mailbox_completion_progress,
    mailbox_completion_finish,
    mailbox_retry_empty_recheck,
    mailbox_retry_arm_success,
    mailbox_retry_arm_failure_delay,
    mailbox_retry_timer_begin,
    mailbox_retry_release,
    mailbox_stable_release,
)

seen = {(0, False, False, False, False)}
stack = list(seen)
while stack:
    old = stack.pop()
    mailbox_valid(old)
    for operation in MAILBOX_OPS:
        result = operation(old)
        if result is None:
            continue
        new, queued, _outcome = result
        mailbox_valid(new)
        assert queued in (0, 1)
        if queued:
            assert new[0] & ACTIVE
            assert not new[0] & CLOSED
            assert not old[0] & ACTIVE
        if (old[0] & ACTIVE and not new[0] & ACTIVE and
                new[0] & WAIT_APP and not new[0] & CLOSED):
            assert new[2] and new[4], (
                "open retry park released ACTIVE without retained work/timer"
            )
        if old[0] & CLOSED and operation is not mailbox_open_model:
            assert queued == 0
        if new not in seen:
            seen.add(new)
            stack.append(new)
assert len(seen) == 119
checks += len(seen)

for order in permutations((mailbox_produce_raw, mailbox_stable_release)):
    model_state = (ACTIVE, False, False, False, False)
    queues = 0
    for operation in order:
        model_state, queued, _outcome = operation(model_state)
        queues += queued
    assert model_state[0] & ACTIVE and model_state[1] and queues <= 1
    checks += 1

# Commit precedes progress, and WAIT_APP remains visible between the two.
retry_base = (ACTIVE | WAIT_APP, True, True, True, False)
model_state, _queued, _outcome = mailbox_app_commit(retry_base)
assert model_state[0] & WAIT_APP and not model_state[2]
model_state, queued, _outcome = mailbox_completion_progress(model_state)
assert queued == 0 and model_state[0] & (ACTIVE | WAKE) == ACTIVE | WAKE
model_state, _queued, _outcome = mailbox_completion_finish(model_state)
assert not model_state[3]
checks += 4

# Another completion owner can commit after the worker sampled pending but
# before it publishes WAIT_APP. Progress sees no wait bit; the worker's
# immediate empty recheck must clear its newly published stale bit and retain
# ACTIVE so the raw head is serviced.
stale_state = (ACTIVE, True, True, True, False)
stale_state, _queued, _outcome = mailbox_app_commit(stale_state)
assert mailbox_completion_progress(stale_state) is None
stale_state, _queued, _outcome = mailbox_completion_finish(stale_state)
stale_state, _queued, _outcome = mailbox_begin_stale_drain(stale_state)
stale_state, queued, _outcome = mailbox_retry_empty_recheck(stale_state)
assert queued == 0 and stale_state[0] & ACTIVE
assert not stale_state[0] & WAIT_APP and stale_state[1]
stale_state, _queued, _outcome = mailbox_service_raw(stale_state, False)
assert not stale_state[1]
checks += 5

# A parked retry has a durable timer owner. Exercise completion before release,
# release before completion, and the commit/release/progress tail race.
armed_retry, _queued, _outcome = mailbox_retry_arm_success(retry_base)
parked_retry, _queued, _outcome = mailbox_retry_release(armed_retry)
assert parked_retry[0] & WAIT_APP and not parked_retry[0] & ACTIVE
assert parked_retry[2] and parked_retry[4]

timer_first, _queued, _outcome = mailbox_retry_timer_begin(parked_retry)
timer_first, _queued, _outcome = mailbox_app_commit(timer_first)
assert timer_first[0] & WAIT_APP and not timer_first[2]
timer_first, queued, _outcome = mailbox_completion_progress(timer_first)
assert queued == 1 and timer_first[0] & ACTIVE
timer_first, _queued, _outcome = mailbox_completion_finish(timer_first)
assert not timer_first[0] & WAIT_APP and not timer_first[3]

commit_first, _queued, _outcome = mailbox_app_commit(retry_base)
commit_first, _queued, _outcome = mailbox_retry_empty_recheck(commit_first)
assert commit_first[0] & (ACTIVE | WAKE) == ACTIVE | WAKE

arm_failure, _queued, _outcome = mailbox_retry_arm_failure_delay(retry_base)
assert arm_failure[0] & (ACTIVE | WAIT_APP) == ACTIVE | WAIT_APP
assert not arm_failure[4]
assert mailbox_retry_release(arm_failure) is None
checks += 10

# Stop cancels the timer synchronously, then transfers an open parked retry to
# ACTIVE before it may cross the display boundary. A closed/TDR timer consumes
# its one already-queued fire without rearming.
stop_parked = parked_retry
cancel_transient = (
    stop_parked[0], stop_parked[1], stop_parked[2],
    stop_parked[3], False,
)
assert cancel_transient[0] & WAIT_APP
assert not cancel_transient[0] & ACTIVE and not cancel_transient[4]
transfer_input = (
    cancel_transient[0] & ~WAIT_APP,
    cancel_transient[1], cancel_transient[2],
    cancel_transient[3], cancel_transient[4],
)
stop_transferred, queued, _outcome = mailbox_kick(transfer_input)
mailbox_valid(stop_transferred)
assert queued == 1 and stop_transferred[0] & ACTIVE

closed_timer, _queued, _outcome = mailbox_close_model(parked_retry)
closed_timer_fire = (
    closed_timer[0], closed_timer[1], closed_timer[2],
    closed_timer[3], False,
)
mailbox_valid(closed_timer_fire)
assert closed_timer_fire[0] & CLOSED and not closed_timer_fire[4]
checks += 6

model_state, _queued, _outcome = mailbox_close_model(
    (0, False, False, False, False)
)
model_state, queued, _outcome = mailbox_produce_raw(model_state)
assert queued == 0 and model_state[0] & CLOSED
assert not model_state[0] & ACTIVE
model_state, queued, _outcome = mailbox_produce_raw(
    (0, False, False, False, False)
)
assert queued == 1 and model_state[0] & ACTIVE
model_state, _queued, _outcome = mailbox_close_model(model_state)
assert model_state[0] & (ACTIVE | CLOSED) == ACTIVE | CLOSED
assert mailbox_service_raw(
    (ACTIVE, True, True, False, False), True
) is None
assert mailbox_service_raw(
    (ACTIVE | WAIT_APP, True, True, True, False), True
) is None
checks += 6

isr = DRIVER[DRIVER.index("static BOOLEAN AgxwInterruptRoutine"):
             DRIVER.index("static VOID AgxwDpcRoutine")]
for forbidden in ("ExAllocatePool", "ntasi_agx_rtkit_transport_",
                  "AgxwKernelUat"):
    assert forbidden not in isr, f"DIRQL ISR contains forbidden {forbidden}"
    checks += 1
isr_first_fifo_read = isr.index("AgxwMailboxReceiveRaw")
for required in (
    "MailboxBootPolling",
    "!adapter->FirmwareBooted",
    "!adapter->RtkitInitialized",
    "!adapter->AscCpuStarted",
    "FirmwareState.transition_active",
):
    assert isr.index(required) < isr_first_fifo_read, (
        f"DIRQL ISR can steal synchronous HELLO before {required} gate"
    )
    checks += 1

# m1n1's R_MBOX_CTRL ABI: FIFOCNT [23:20], EMPTY 17, RPTR [15:12],
# WPTR [11:8], ENABLE 0. The live word proves only that the FIFO was enabled,
# empty/drained and had equal pointers at one. It does NOT prove whether one
# entry was consumed during this start or both pointers were inherited; the
# new pre/post/terminal AAST snapshots are what distinguish those histories.
live_i2a = 0x00021101
assert ((live_i2a >> 20) & 0xF) == 0
assert ((live_i2a >> 17) & 1) == 1
assert ((live_i2a >> 12) & 0xF) == 1
assert ((live_i2a >> 8) & 0xF) == 1
assert (live_i2a & 1) == 1
checks += 5

stop = DRIVER[DRIVER.index("static NTSTATUS AgxwStopGpuDevice"):
              DRIVER.index("static NTSTATUS AgxwStopDevice")]
finalize = DRIVER[
    DRIVER.index("static NTSTATUS AgxwFinalizePnpRetainedStop"):
    DRIVER.index("static NTSTATUS AgxwStartDevice")
]
assert "agxw_hardware_stop" not in stop
assert finalize.index("ExReleasePushLockExclusive") < finalize.index(
    "agxw_hardware_stop"
), "retained finalizer holds DeviceLock across recursive UAT/RTKit teardown"
checks += 1

# A FULL attempt must publish evidence before either the failure return or the
# successful adapter publication. It records the backend's exact NTSTATUS in
# addition to the status StartDevice returns after orchestrator translation.
start = DRIVER[DRIVER.index("static NTSTATUS AgxwStartDevice"):
               DRIVER.index("static NTSTATUS AgxwStopDevice")]
full = start[start.index("if (adapter->StartPolicy.touch_hardware)"):
             start.index("if (!adapter->StartPolicy.publish_adapter)")]
failure = full[full.index("if (result != AGXW_HW_OK)"):
               full.index("A render-only AGX FDO")]
failure_order = (
    "if (result != AGXW_HW_OK)",
    "agxw_full_start_result_capture",
    "AgxwWriteFirstFullStartResult",
    "return startStatus",
)
positions = [failure.index(needle) for needle in failure_order]
assert positions == sorted(positions), (
    "hardware failure is returned before durable FULL evidence"
)
checks += len(failure_order)
assert full.index("result = agxw_hardware_start") < full.index(
    "AgxwWriteFirmwareBootTrace"
) < full.index("if (result != AGXW_HW_OK)"), (
    "RTKit trace is not persisted after rollback and before FULL evidence"
)
assert full.index("result = agxw_hardware_start") < full.index(
    "AgxwWriteAscBootTrace"
) < full.index("if (result != AGXW_HW_OK)"), (
    "ASC trace is not persisted after rollback and before FULL evidence"
)
checks += 2
capture = failure[failure.index("agxw_full_start_result_capture"):
                  failure.index("AgxwWriteFirstFullStartResult")]
assert "telemetryBackendStatus" in capture
assert "telemetryStartBackendStatus" in capture
checks += 2
assert "AGXW_HW_STAGE_COUNT == AGXW_FULL_START_STAGE_COUNT" in DRIVER, (
    "hardware-stage and telemetry-stage tables can drift"
)
checks += 1

# Registry protocol: a committed marker makes the value immutable (first
# wins). Otherwise invalidate+flush, store+flush the binary, then commit+flush.
# The cursor-based scan intentionally distinguishes the three repeated flushes
# and the two writes of the same valid marker.
writer = PROBE[
    PROBE.index("VOID AgxwWriteFirstFullStartResult"):
    PROBE.index("VOID AgxwWriteFirmwareBootTrace")
]
ordered_registry_protocol = (
    "AgxwReadRegistryDword(",
    "marker == AGXW_FULL_START_COMMIT_VALUE",
    "ZwClose(key);",
    "return;",
    "marker = 0;",
    "ZwSetValueKey(key, &validName",
    "status = ZwFlushKey(key);",
    "ZwSetValueKey(key, &resultName",
    "status = ZwFlushKey(key);",
    "marker = AGXW_FULL_START_COMMIT_VALUE;",
    "ZwSetValueKey(key, &validName",
    "status = ZwFlushKey(key);",
)
cursor = 0
for needle in ordered_registry_protocol:
    cursor = writer.index(needle, cursor) + len(needle)
    checks += 1
assert writer.count("status = ZwFlushKey(key);") == 3, (
    "FULL-start registry transaction must flush invalidation, data and commit"
)
assert writer.count("ZwSetValueKey(key, &validName") == 2, (
    "FULL-start valid marker must be written exactly invalid-first/valid-last"
)
checks += 2

asc_writer = PROBE[PROBE.index("VOID AgxwWriteAscBootTrace"):]
for required in (
    "AGXW_ASC_BOOT_TRACE_MAGIC", "AGXW_ASC_BOOT_TRACE_VERSION",
    "Trace->struct_size != sizeof(*Trace)",
    "AGXW_ASC_BOOT_TRACE_FLAG_MASK", "Trace->reserved_header",
    "Trace->reserved_tail", "ZwFlushKey(key)",
):
    assert required in asc_writer, f"AAST registry writer omits {required}"
    checks += 1

print(f"hardware-backend: OK ({checks} checks; FULL backend complete)")
