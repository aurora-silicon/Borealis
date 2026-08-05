"""AppleAgxGpu start-telemetry contract.

ACPI\\NTAS0023 sat at Device Manager code 10 / 0xC000009E with no way to tell
from the desktop WHICH of two entirely different failures had happened:

  (a) EvtDeviceD0Entry returned a real NTSTATUS and KMDF replaced it with the
      STATUS_DEVICE_POWER_FAILURE constant, or
  (b) EvtDeviceD0Entry returned STATUS_SUCCESS and KMDF's own
      PowerD0StartingConnectInterrupt step -- which runs AFTER D0Entry --
      failed, and stamped the very same constant.

These tests pin the record and the writer that close that gap.
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
GPU = ROOT / "drivers" / "AppleAgxGpu"
DRIVER = GPU / "src" / "driver"


def function_body(source: str, name: str) -> str:
    """Body of the DEFINITION of `name`.

    Anchored on a line-start occurrence so a forward declaration or a
    callback assignment earlier in the file cannot be mistaken for it.
    """
    match = re.search(r"^%s\(" % re.escape(name), source, re.MULTILINE)
    if match is None:
        raise AssertionError(f"no definition of {name}")
    start = match.start()
    brace = source.index("{", start)
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:index + 1]
    raise AssertionError(f"unterminated function {name}")


class J414sGpuStartTelemetryContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.header = (DRIVER / "AppleAgxGpuTelemetry.h").read_text()
        cls.writer = (DRIVER / "telemetry.c").read_text()
        cls.device = (DRIVER / "device.c").read_text()
        cls.firmware = (DRIVER / "firmware.c").read_text()
        cls.startguard = (DRIVER / "startguard.c").read_text()
        cls.agxkmd = (DRIVER / "agxkmd.h").read_text()
        cls.inf = (GPU / "AppleAgxGpu.inx").read_text()
        cls.cross_build = (GPU / "build-macos.sh").read_text()
        cls.project = (GPU / "AppleAgxGpu.vcxproj").read_text()
        cls.host_tests = (GPU / "tests" / "run-host-tests.sh").read_text()

    # ---------------- the record ----------------

    def test_record_has_a_magic_a_version_and_a_stable_value_name(self):
        self.assertIn("APPLE_AGX_GPU_TELEMETRY_SIGNATURE", self.header)
        self.assertIn("0x54475841", self.header)  # "AXGT"
        self.assertIn("#define APPLE_AGX_GPU_TELEMETRY_VERSION 6u",
                      self.header)
        self.assertIn(
            'L"AppleAgxGpuStartTelemetryV1"', self.header)

    def test_every_field_a_decoder_reads_is_offset_anchored(self):
        """This repo has been burned repeatedly by unverified struct offsets.
        A REG_BINARY blob read by hand is nothing BUT offsets."""
        self.assertIn(
            "_Static_assert(sizeof(struct apple_agx_gpu_start_telemetry_v1)"
            " == 480u,", self.header)
        # v2 through v6 APPEND. Byte 144 -- v1's whole size -- is where
        # v2 starts, byte 224 -- v2's whole size -- is where v3 starts,
        # byte 264 -- v3's whole size -- is where v4 starts, and byte 280 --
        # v4's whole size -- is where v5 starts. This is what makes every
        # saved hex dump still readable.
        self.assertIn("power_up_step) == 144u,", self.header)
        self.assertIn("start_guard_flags) == 224u,", self.header)
        self.assertIn("firmware_step) == 264u,", self.header)
        self.assertIn("devctrl_rptr) == 280u,", self.header)
        self.assertIn("asc_start_cpu_control_before) == 432u,", self.header)
        anchored = set(
            re.findall(
                r"offsetof\(struct apple_agx_gpu_start_telemetry_v1,\s*"
                r"(\w+)\)", self.header))
        for field in (
            "signature", "version", "size", "stage", "flags",
            "terminal_status", "d0_entry_status", "prepare_status",
            "firmware_status", "interrupt_vector", "interrupt_level",
            "interrupt_flags", "interrupt_share_disposition",
            "interrupt_count", "memory_count", "calibration_rc",
            "publish_count",
            # v2: the block that names a stage-10 power-up refusal.
            "power_up_step", "power_up_rc", "pmgr_gpx", "pmgr_afr",
            "pmgr_afr_after_min", "pmgr_gfx", "pmgr_observed",
            "pmgr_poll_us", "pmgr_offset", "pmgr_length", "handoff_flags",
            "preboot_handoff_present", "preboot_handoff_status",
            "hwdata_a_checksum", "hwdata_b_checksum", "globals_checksum",
            # v3: the block that names a refused or gated start.
            "start_guard_flags", "start_guard_attempts",
            "start_guard_unclean", "start_guard_refusals",
            "stage_gate_present", "stage_gate_max_stage",
            "gate_stopped_stage", "mailbox_interrupt_created",
            "start_guard_status",
            # v4: guarded firmware-sequence bisect.
            "firmware_step", "firmware_step_gate_present",
            "firmware_step_gate_max", "firmware_gate_stopped_step",
            # v5: the live boundary captured before fail-closed cleanup.
            "devctrl_rptr", "devctrl_wptr", "initdata_root_dva",
            "devctrl_state_dva", "devctrl_ring_dva", "uat_ttb0",
            "uat_ttb1", "sgx_fault_info", "rtkit_last_rx_payload",
            "rtkit_last_tx_payload", "devctrl_message0",
            "devctrl_poll_count", "devctrl_service_rc",
            "devctrl_app_messages", "rtkit_last_rx_endpoint",
            "rtkit_last_tx_endpoint", "asc_cpu_control",
            "asc_cpu_status", "asc_a2i_control", "asc_i2a_control",
            "fw_status_halted", "fw_status_resume", "fw_status_unk40",
            "fw_status_unk_ctr", "fw_status_halt_count",
            "rtkit_messages_received", "rtkit_messages_sent",
            "rtkit_boot_step", "rtkit_crashed",
            # v6: exact register state around CPU_CONTROL.RUN.
            "asc_start_cpu_control_before",
            "asc_start_cpu_status_before",
            "asc_start_a2i_control_before",
            "asc_start_i2a_control_before",
            "asc_start_cpu_control_after",
            "asc_start_cpu_status_after",
            "asc_start_a2i_control_after",
            "asc_start_i2a_control_after",
            "asc_start_pmgr_gpx", "asc_start_pmgr_afr",
            "asc_start_pmgr_gfx", "reserved3",
        ):
            self.assertIn(field, anchored, f"{field} offset is not anchored")

    def test_cap_12_stops_before_device_control_observation(self):
        """An inclusive cap of KICKFW must not enter the cap-13 observer."""
        boot = function_body(self.firmware, "AgxkmdFirmwareBoot")
        reached = boot.index(
            "APPLE_AGX_GPU_FW_STEP_KICKFW_DOORBELL_SENT);")
        gate = boot.index(
            "APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED)", reached)
        observe = boot.index(
            "AgxkmdFirmwareObserveDeviceControlInitialize(Dev)", gate)
        self.assertLess(reached, gate)
        self.assertLess(gate, observe)
        self.assertIn(
            '"step-gate:DevCtrl-initialize"', boot[gate:observe])

    def test_device_control_observation_is_nonblocking_and_reachable(self):
        body = function_body(
            self.firmware,
            "AgxkmdFirmwareObserveDeviceControlInitialize")
        self.assertIn("DeviceControlInitPending", body)
        self.assertIn("NTASI_AGX_CHANSTATE_RPTR", body)
        self.assertIn("NTASI_AGX_CHANSTATE_WPTR", body)
        self.assertIn("return STATUS_PENDING;", body)
        self.assertIn("APPLE_AGX_GPU_FW_STEP_DEVCTRL_INITIALIZED", body)
        self.assertNotIn("KeStallExecutionProcessor", body)
        self.assertNotIn("KeDelayExecutionThread", body)
        self.assertNotIn("ntasi_agx_rtkit_transport_service", body)
        self.assertNotIn("AgxkmdWaitForDeviceControlInitialize", self.firmware)

        for source_name in (
                "completion.c", "device.c", "publication.c",
                "recovery.c", "startguard.c"):
            source = (DRIVER / source_name).read_text()
            self.assertIn(
                "AgxkmdFirmwareObserveDeviceControlInitialize", source,
                f"{source_name} does not observe asynchronous init")

    def test_first_publication_reuses_the_bounded_passive_retry(self):
        publication = (DRIVER / "publication.c").read_text()
        submit = (DRIVER / "submit.c").read_text()
        commit = function_body(
            publication,
            "AgxkmdSubmissionPublicationCommitTransportLocked")
        observer = commit.index(
            "AgxkmdFirmwareObserveDeviceControlInitialize(Dev)")
        timeout = commit.index("return STATUS_IO_TIMEOUT;", observer)
        prepare = commit.index("ntasi_agx_transport_prepare(", observer)
        self.assertLess(observer, timeout)
        self.assertLess(timeout, prepare)
        self.assertIn("AGXKMD_ASC_RETRY_BUDGET_100NS", submit)
        self.assertIn("AGXKMD_ASC_RETRY_DELAY_100NS", submit)

    def test_all_firmware_failures_snapshot_before_peer_shutdown(self):
        body = function_body(self.firmware, "AgxkmdFirmwareBootFail")
        capture = body.index("AgxkmdCaptureFirmwareDiagnostics(")
        shutdown = body.index("AgxkmdRtkitPlatformShutdown(Dev, FALSE)")
        self.assertLess(capture, shutdown)
        self.assertIn(
            "ntasi_agx_initdata_g14x_v13_5_channel_layout_make(&layout)",
            body)

    def test_asc_release_snapshot_brackets_the_run_write(self):
        rtkit = (DRIVER / "rtkit.c").read_text()
        body = function_body(rtkit, "AgxkmdRtkitPlatformStartAsc")
        before = body.index("asc_start_cpu_control_before")
        start = body.index("ntasi_asc_cpu_start(&Dev->AscTransport)")
        after = body.index("asc_start_cpu_control_after")
        self.assertLess(before, start)
        self.assertLess(start, after)
        self.assertNotIn("ntasi_asc_cpu_start_exclusive", body)
        self.assertNotIn("ntasi_asc_receive", body[before:after])
        self.assertNotIn("KeStallExecutionProcessor", body[before:after])

    def test_gpu_releases_while_forced_active_then_waits_for_hello(self):
        rtkit = (DRIVER / "rtkit.c").read_text()
        firmware = (DRIVER / "firmware.c").read_text()
        start = function_body(rtkit, "AgxkmdRtkitPlatformStartAsc")
        initialize = function_body(rtkit, "AgxkmdRtkitPlatformInitialize")
        boot = function_body(firmware, "AgxkmdFirmwareBoot")
        self.assertEqual(start.count("ntasi_asc_cpu_start("), 1)
        self.assertNotIn("AgxkmdPowerEnableAuto", start)
        handshake = boot.index("ntasi_agx_rtkit_transport_boot(")
        auto = boot.index("AgxkmdPowerEnableAuto(Dev)")
        self.assertLess(handshake, auto)
        self.assertIn("NTASI_RTKIT_BOOT_MODE_ALREADY_RELEASED", initialize)
        self.assertNotIn("NTASI_RTKIT_BOOT_MODE_M1N1", initialize)
        self.assertNotIn("NTASI_RTKIT_BOOT_MODE_WAKE", initialize)
        self.assertNotIn("NTASI_RTKIT_BOOT_MODE_COLD", initialize)

    def test_stage_enum_is_documented_as_append_only(self):
        self.assertIn("APPENDED, NEVER INSERTED", self.header)
        self.assertIn("APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED = 15",
                      self.header)
        self.assertIn("APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED = 16",
                      self.header)
        self.assertIn(
            "_Static_assert((int)APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED"
            " == 15,", self.header)

    def test_d0entry_success_is_its_own_distinct_stage_and_flag(self):
        """Its presence, with INTERRUPTS_CONNECTED absent on a failed start, is
        what proves the failure was KMDF's own interrupt-connect step."""
        self.assertIn("APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED",
                      self.header)
        self.assertIn("APPLE_AGX_GPU_TELEMETRY_FLAG_INTERRUPT_CONNECTED",
                      self.header)
        self.assertIn(
            "APPLE_AGX_GPU_STAGE_D0_ENTRY_SUCCEEDED,\n                         "
            "STATUS_SUCCESS)", self.device)

    def test_record_carries_the_translated_interrupt_descriptor(self):
        for field in ("interrupt_vector", "interrupt_level",
                      "interrupt_flags", "interrupt_share_disposition",
                      "interrupt_affinity", "interrupt_count"):
            self.assertIn(field, self.header)
        self.assertIn("CM_RESOURCE_INTERRUPT_MESSAGE", self.writer)
        self.assertIn("CM_RESOURCE_INTERRUPT_LATCHED", self.writer)
        self.assertIn("CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT", self.writer)
        self.assertIn("CmResourceTypeInterrupt", self.writer)
        self.assertIn("CmResourceShareDeviceExclusive", self.writer)

    def test_a_stage_10_failure_names_its_own_substep(self):
        """The 2026-08-01 defect this version exists for.

        power.c AgxkmdPmgrStatus() maps EVERY apple-pmgr-core BLOCKED return
        onto STATUS_DEVICE_NOT_READY, and apple_pmgr_gpu_power_up() has five
        distinct BLOCKED sites. Without the (step, rc) pair and the raw PS
        registers, a live stage-10 / 0xC00000A3 record cannot say which check
        refused -- which is exactly what happened, and cost a boot."""
        power = (DRIVER / "power.c").read_text()
        # The driver must take the TRACED entry point, and must seed the
        # trace before its own precondition refusals so those are named too.
        self.assertIn("apple_pmgr_gpu_power_up_traced", power)
        self.assertIn("APPLE_PMGR_GPU_UP_STEP_ARGUMENT", power)
        body = function_body(power, "AgxkmdPowerUp")
        self.assertIn("Dev->GpuPowerTrace", body)
        # And the publisher must copy every forensic field out of it.
        publish = function_body(self.writer, "AgxkmdPublishStartTelemetry")
        for field in ("power_up_step", "power_up_rc", "pmgr_gpx", "pmgr_afr",
                      "pmgr_afr_after_min", "pmgr_gfx", "pmgr_observed",
                      "pmgr_poll_us", "pmgr_offset", "pmgr_length"):
            self.assertIn(field, publish, f"{field} is never published")

    def test_gpx_min_state_is_not_a_power_up_precondition(self):
        """apple,min-state=<4> is a Linux DT policy that Linux's own
        pmgr-pwrstate driver PROGRAMS at probe; m1n1's pmgr_set_mode() never
        touches PS_MIN. Demanding it on GPX -- a domain this driver
        deliberately never writes -- made power-up refuse every boot."""
        core = (GPU / "cores" / "apple-pmgr-core" / "apple_pmgr.c").read_text()
        up = core[core.index("int apple_pmgr_gpu_power_up_traced"):]
        up = up[:up.index("\nint apple_pmgr_gpu_power_commit")]
        self.assertNotIn("apple_pmgr_ps_min(gpx)", up)
        # The real readiness fact -- the parent is alive -- is still gated.
        self.assertIn("APPLE_PMGR_GPU_UP_STEP_GPX_ACTUAL", up)
        # And an all-ones read, which the retired gate caught by accident,
        # is now refused explicitly instead of as a side effect.
        self.assertIn("APPLE_PMGR_GPU_UP_STEP_GPX_DEAD", up)
        self.assertIn("0xffffffff", up)
        # GPX is still never written -- the fix relaxes a gate, it does not
        # start owning the always-on parent.
        self.assertNotIn("io->write(io->opaque, APPLE_PMGR_GPU_GPX", core)

    def test_calibration_blob_zeroness_is_measured_not_assumed(self):
        """Firmware's ntasp,preboot-handoff-present CLAIM and the measured
        contents are recorded separately, so 'Mu regressed' and 'the driver
        mis-mapped the aperture' are distinguishable in one read."""
        for name in ("hwdata_a_checksum", "hwdata_b_checksum",
                     "globals_checksum", "handoff_flags",
                     "preboot_handoff_present"):
            self.assertIn(name, self.header)
        # "Unknown" must not be spelled the same as firmware's "0".
        self.assertIn("APPLE_AGX_GPU_HANDOFF_PRESENT_UNKNOWN", self.header)
        self.assertIn("0xffffffff", self.header)
        self.assertIn("AgxkmdTelemetryRecordHandoff", self.writer)
        self.assertIn("AgxkmdTelemetryRecordHandoff", self.device)
        # It samples before anything is powered, and can never fail a start.
        prepare = function_body(self.device,
                                "AgxkmdEvtDevicePrepareHardware")
        self.assertIn("AgxkmdTelemetryRecordHandoff", prepare)
        handoff = function_body(self.writer, "AgxkmdTelemetryRecordHandoff")
        self.assertNotIn("return STATUS_", handoff)

    # ---------------- the writer ----------------

    def test_telemetry_goes_to_the_driver_key_not_the_device_key(self):
        """A documented defect in this project: telemetry written to
        PLUGPLAY_REGKEY_DEVICE was silently lost."""
        opens = re.findall(r"WdfDeviceOpenRegistryKey\([^;]*?,\s*(\w+)",
                           self.writer, re.S)
        self.assertGreaterEqual(len(opens), 1)
        self.assertTrue(all(key == "PLUGPLAY_REGKEY_DRIVER"
                            for key in opens))
        self.assertIn("REG_BINARY", self.writer)

    def test_no_publish_failure_is_swallowed(self):
        body = function_body(self.writer, "AgxkmdPublishStartTelemetry")
        # The property is "every early return says why", not a magic number:
        # counting DPFLTR_ERROR_LEVEL exactly broke the moment a legitimate
        # third failure path (the IRQL guard) was added. Assert the property.
        # Bare `return;` is allowed only for the NULL-argument guard, which
        # has no device to log against.
        returns = re.findall(r"\n\s+return;", body)
        self.assertGreaterEqual(len(returns), 3)
        self.assertGreaterEqual(body.count("DPFLTR_ERROR_LEVEL"),
                                len(returns) - 1)
        self.assertIn("ZwFlushKey", body)

    def test_registry_writers_refuse_at_raised_irql(self):
        """Fail closed instead of bugchecking.

        WdfDeviceOpenRegistryKey / WdfRegistryAssignValue / ZwFlushKey are
        PASSIVE_LEVEL-only and reach PAGED pool through the configuration
        manager. Running them at DISPATCH_LEVEL is an IRQL_NOT_LESS_OR_EQUAL
        inside the heap's LFH commit path -- the exact bugcheck this machine
        took once, unattributed, on 2026-08-01. NT_ASSERT would not help: it
        compiles out of the release build that ships to hardware with no
        kernel debugger. A runtime refusal turns a machine-killer into a
        skipped write and a log line.
        """
        for source, name in ((self.writer, "AgxkmdPublishStartTelemetry"),
                             (self.startguard, "AgxkmdStartGuardPersist")):
            body = function_body(source, name)
            self.assertIn("KeGetCurrentIrql() > PASSIVE_LEVEL", body,
                          f"{name} must refuse at raised IRQL")
            guard = body.split("KeGetCurrentIrql() > PASSIVE_LEVEL")[1]
            # The refusal must return BEFORE any registry call ...
            self.assertRegex(guard.split("}")[0] + "}", r"return;")
            # ... and must be loud, never silent.
            self.assertIn("DPFLTR_ERROR_LEVEL", guard.split("return;")[0])

    def test_settle_timer_states_passive_execution_level(self):
        """Stated, not inherited.

        The settle-timer callback writes the registry. It was passive only by
        inheritance from the WDFDEVICE, which is an argument that silently
        stops holding if ParentObject is ever dropped.
        """
        body = function_body(self.device, "AgxkmdCreateDevice")
        self.assertGreaterEqual(
            body.count("timerAttrs.ExecutionLevel = WdfExecutionLevelPassive"),
            2, "both WDFTIMERs must state their execution level")
        self.assertIn("deviceAttributes.ExecutionLevel = "
                      "WdfExecutionLevelPassive", body)

    def test_every_prepare_hardware_exit_publishes(self):
        body = function_body(self.device, "AgxkmdEvtDevicePrepareHardware")
        returns = [m for m in re.finditer(r"\n\s+return \w+;", body)]
        self.assertGreaterEqual(len(returns), 5)
        for match in returns:
            preceding = body[max(0, match.start() - 700):match.start()]
            self.assertIn(
                "AgxkmdTelemetryStage", preceding,
                f"PrepareHardware return at offset {match.start()} is silent")
        self.assertIn("APPLE_AGX_GPU_STAGE_PREPARE_COMPLETE", body)

    def test_every_d0entry_failure_exit_publishes_the_real_status(self):
        body = function_body(self.device, "AgxkmdEvtDeviceD0Entry")
        for stage in ("APPLE_AGX_GPU_STAGE_POWER_UP",
                      "APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED",
                      "APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED",
                      "APPLE_AGX_GPU_STAGE_FIRMWARE_FAIL_OPEN",
                      "APPLE_AGX_GPU_STAGE_POWER_COMMITTED"):
            self.assertIn(stage, body)
        # Failure exits use the dedicated helper, which also clears the
        # D0ENTRY_SUCCEEDED flag so it can never survive a later failure.
        self.assertGreaterEqual(body.count("AgxkmdTelemetryD0EntryFailed"), 5)
        failed = function_body(self.writer, "AgxkmdTelemetryD0EntryFailed")
        self.assertIn("~APPLE_AGX_GPU_TELEMETRY_FLAG_D0ENTRY_SUCCEEDED",
                      failed)
        self.assertIn("d0_entry_status = (int32_t)Status", failed)

    def test_interrupt_connected_stage_comes_from_kmdf_itself(self):
        """EvtDeviceD0EntryPostInterruptsEnabled is only invoked after
        NotifyResourceObjectsD0() connected every WDFINTERRUPT."""
        self.assertIn(
            "pnpPowerCallbacks.EvtDeviceD0EntryPostInterruptsEnabled =",
            self.device)
        body = function_body(
            self.device, "AgxkmdEvtDeviceD0EntryPostInterruptsEnabled")
        self.assertIn("APPLE_AGX_GPU_STAGE_INTERRUPTS_CONNECTED", body)
        self.assertIn("EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED",
                      self.agxkmd)

    # ---------------- packaging ----------------

    def test_telemetry_is_in_both_driver_builds_and_the_host_gate(self):
        self.assertIn('"$driver/src/driver/telemetry.c"', self.cross_build)
        self.assertIn(r"src\driver\telemetry.c", self.project)
        self.assertIn(r"src\driver\AppleAgxGpuTelemetry.h", self.project)
        self.assertIn("tests/telemetry", self.host_tests)

    def test_driver_version_moved_with_the_binary(self):
        """A stale DriverVer with changed .sys bytes is a live trap here:
        AppleDart shipped 0.4.0.0 twice and dism kept the old image."""
        self.assertIn("DriverVer=08/05/2026,0.8.20.0", self.inf)
        self.assertNotIn("DriverVer=07/31/2026,0.5.0.0", self.inf)
        self.assertEqual(self.inf.count("DriverVer="), 1)

    # ---------------- the 0.6.0.0 -> 0.7.0.0 0x144 fix ----------------

    def test_mailbox_interrupt_is_created_only_when_serviceable(self):
        """The 2026-08-01 BUGCODE_USB3_DRIVER (0x144) fix.

        KMDF connects -- and the AIC unmasks -- every WDFINTERRUPT the device
        owns as soon as EvtDeviceD0Entry returns success. 0.6.0.0 returned
        success on the fail-open path, i.e. with the ASC CPU never started,
        Dev->AscTransport all-zero, and the GFX domain that contains the ASC
        aperture put back to PWRGATE. The interrupt object must therefore not
        exist at all unless the mailbox can genuinely be serviced.
        """
        prepare = function_body(self.device,
                                "AgxkmdEvtDevicePrepareHardware")
        create = function_body(self.device, "AgxkmdCreateDevice")

        # Created in PrepareHardware, NEVER unconditionally in AddDevice.
        self.assertIn("WdfInterruptCreate(", prepare)
        self.assertNotIn("WdfInterruptCreate(", create)
        # ... and gated on the same calibration predicate AgxkmdFirmwareBoot
        # uses to decide whether to start the ASC at all.
        self.assertIn(
            "ntasi_agx_initdata_g14x_v13_5_handoff_validate(",
            prepare)
        self.assertIn("mailboxUsable", prepare)
        self.assertIn("ntasi_agx_start_stage_gate_allows(", prepare)
        # KMDF requires an interrupt created in PrepareHardware to be deleted
        # in ReleaseHardware.
        release = function_body(self.device,
                                "AgxkmdEvtDeviceReleaseHardware")
        self.assertIn("WdfObjectDelete(devCtx->MailboxInterrupt)", release)

    def test_fail_open_refuses_to_start_with_a_live_mailbox_line(self):
        d0 = function_body(self.device, "AgxkmdEvtDeviceD0Entry")
        self.assertIn("if (devCtx->MailboxInterrupt != NULL)", d0)

    def test_asc_cpu_is_never_started_without_a_drainer(self):
        firmware = (DRIVER / "firmware.c").read_text()
        boot = function_body(firmware, "AgxkmdFirmwareBoot")
        self.assertIn("Dev->MailboxInterrupt == NULL", boot)
        # The refusal must precede the ASC start, not follow it.
        self.assertLess(boot.index("Dev->MailboxInterrupt == NULL"),
                        boot.index("AgxkmdRtkitPlatformStartAsc"))

    def test_isr_tests_software_state_before_any_mmio(self):
        """ntasi_asc_can_receive() calls transport->ops.mailbox_read32 through
        transport->hw. Both are NULL on a transport that was never
        initialised, and the ASC aperture is inside the GFX power domain, so
        this order is the difference between a declined interrupt and an
        unrecoverable DIRQL fault."""
        completion = (DRIVER / "completion.c").read_text()
        isr = function_body(completion, "AgxkmdEvtInterruptIsr")
        self.assertIn("!AgxkmdAscTransportReadable(devCtx)", isr)
        # Compare the CALL SITES, not the prose above them.
        self.assertLess(
            isr.index("!AgxkmdAscTransportReadable(devCtx)"),
            isr.index("!ntasi_asc_can_receive(&devCtx->AscTransport)"))
        readable = function_body(completion, "AgxkmdAscTransportReadable")
        for guard in ("Dev->AscCpuStarted", "Dev->GpuPower.active",
                      "Dev->AscTransport.hw != NULL",
                      "Dev->AscTransport.ops.mailbox_read32 != NULL"):
            self.assertIn(guard, readable)

    # ---------------- the two new bring-up mechanisms ----------------

    def test_registry_stage_gate_exists_and_is_read(self):
        guard = (DRIVER / "startguard.c").read_text()
        self.assertIn("APPLE_AGX_GPU_MAX_INIT_STAGE_VALUE", guard)
        self.assertIn('L"AgxMaxInitStage"', self.header)
        self.assertIn("WdfRegistryQueryULong", guard)
        # The gate must actually be consulted along the start sequence, not
        # merely parsed.
        prepare = function_body(self.device,
                                "AgxkmdEvtDevicePrepareHardware")
        d0 = function_body(self.device, "AgxkmdEvtDeviceD0Entry")
        self.assertIn("AgxkmdStageAllowed(devCtx", prepare)
        for stage in ("APPLE_AGX_GPU_STAGE_POWER_UP",
                      "APPLE_AGX_GPU_STAGE_IDENTITY_MEASURED",
                      "APPLE_AGX_GPU_STAGE_FIRMWARE_BOOT_ATTEMPTED"):
            self.assertRegex(
                d0,
                r"AgxkmdStageAllowed\(devCtx,\s*%s\)" % re.escape(stage))
        self.assertIn("APPLE_AGX_GPU_TELEMETRY_FLAG_STAGE_GATED", self.header)

    def test_crash_once_then_refuse_guard_is_armed_before_the_danger(self):
        prepare = function_body(self.device,
                                "AgxkmdEvtDevicePrepareHardware")
        self.assertIn("AgxkmdStartGuardEvaluate(devCtx)", prepare)
        self.assertIn("NTASI_AGX_START_GUARD_REFUSE", prepare)
        self.assertIn("AgxkmdStartGuardArm(devCtx", prepare)
        # Armed BEFORE the first mapping, and refused before anything at all.
        self.assertLess(prepare.index("AgxkmdStartGuardEvaluate(devCtx)"),
                        prepare.index("AgxkmdStartGuardArm(devCtx"))
        self.assertLess(prepare.index("AgxkmdStartGuardArm(devCtx"),
                        prepare.index("AgxkmdMapResource("))

    def test_crash_marker_is_flushed_so_it_survives_a_bugcheck(self):
        guard = (DRIVER / "startguard.c").read_text()
        self.assertIn("ZwFlushKey", guard)
        self.assertIn("APPLE_AGX_GPU_START_GUARD_VALUE", guard)
        self.assertIn("REG_BINARY", guard)

    def test_guard_is_only_disarmed_after_the_start_survives(self):
        """The 0.6.0.0 failure happened AFTER EvtDeviceD0Entry returned, so no
        callback inside the start sequence may claim the start worked."""
        post = function_body(
            self.device, "AgxkmdEvtDeviceD0EntryPostInterruptsEnabled")
        self.assertIn("WdfTimerStart(devCtx->StartSettleTimer", post)
        self.assertNotIn("AgxkmdStartGuardDisarm", post)
        guard = (DRIVER / "startguard.c").read_text()
        settle = function_body(guard, "AgxkmdEvtStartSettleTimer")
        self.assertIn("AgxkmdStartGuardDisarm(devCtx)", settle)

        # A failed D0Entry is unwound through both callbacks. Neither may
        # classify that unwind as a successful start merely because it was
        # orderly.
        for callback in ("AgxkmdEvtDeviceD0Exit",
                         "AgxkmdEvtDeviceReleaseHardware"):
            body = function_body(self.device, callback)
            self.assertIn("if (devCtx->StartReachedPostInterrupts)", body)
            self.assertLess(
                body.index("if (devCtx->StartReachedPostInterrupts)"),
                body.index("AgxkmdStartGuardDisarm(devCtx)"))

    def test_first_d0_failure_survives_later_pnp_refusals(self):
        telemetry = (DRIVER / "telemetry.c").read_text()
        failed = function_body(telemetry, "AgxkmdTelemetryD0EntryFailed")
        guard = (DRIVER / "startguard.c").read_text()

        self.assertIn("APPLE_AGX_GPU_FIRST_FAILURE_TELEMETRY_VALUE",
                      self.header)
        self.assertIn("AgxkmdPublishFirstFailureTelemetry(Dev)", failed)
        self.assertIn("AgxkmdClearFirstFailureTelemetry(Dev)", guard)

    def test_new_sources_are_in_every_build(self):
        for text in (self.cross_build, self.project):
            self.assertIn("startguard.c", text)
            self.assertIn("agx_start_guard.c", text)
        self.assertIn("agx-start-guard-core", self.host_tests)


if __name__ == "__main__":
    unittest.main()
