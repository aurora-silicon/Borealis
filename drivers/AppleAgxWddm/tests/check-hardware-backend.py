#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon

"""Static gates for the complete FULL-mode hardware backend."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "km" / "AppleAgxWddmHardware.c").read_text()
FIRMWARE = (ROOT / "km" / "AppleAgxWddmFirmware.c").read_text()
DRIVER = (ROOT / "km" / "AppleAgxWddm.c").read_text()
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
