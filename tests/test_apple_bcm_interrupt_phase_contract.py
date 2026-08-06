"""The interrupt-dependent bring-up phase contract.

KMDF connects a device's interrupts AFTER EvtDevicePrepareHardware and AFTER
EvtDeviceD0Entry, immediately before EvtDeviceD0EntryPostInterruptsEnabled:

    EvtDevicePrepareHardware
    EvtDeviceD0Entry
    <framework calls IoConnectInterruptEx for every WDFINTERRUPT>
    EvtInterruptEnable
    EvtDeviceD0EntryPostInterruptsEnabled

Both radios used to do their entire bring-up -- firmware boot, doorbells,
mailbox unmask, and every command that waits for an answer -- inside
EvtDevicePrepareHardware. With the interrupt provably not connected in that
window, those waits could ONLY ever complete by polling. That made every
"no MSI delivery within N ms; falling back to polling" line structural rather
than measured, and it meant a message-signaled interrupt could not have been
observed on this platform even if every other part of the stack were perfect.

These tests pin the split so it cannot silently regress. They are deliberately
structural (which function contains which call) rather than behavioural,
because the failure they guard against is a refactor that moves one wait back
across the boundary -- which no host test of behaviour would catch.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WIFI_C = ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.c"
BT_C = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.c"
WIFI_H = ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.h"
BT_H = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.h"
COMMON = ROOT / "drivers" / "AppleBcmCommon"
WIFI_BUILD = ROOT / "tools" / "internal" / "driver" / "build-apple-bcm-wifi-macos.sh"
BT_BUILD = ROOT / "tools" / "internal" / "driver" / "build-apple-bcm-bluetooth-macos.sh"


def strip_c_comments(source: str) -> str:
    """Drop /* */ and // comments.

    Structural tests match on tokens, and this file has now been broken three
    times by a COMMENT that mentions the very construct the test forbids --
    including comments written specifically to explain why the construct was
    removed. Prose about code must not be able to fail a test about code.
    """
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


def function_body(source: str, name: str) -> str:
    """Return the brace-balanced body of the definition of `name`.

    Matches the definition, not a call or a forward declaration: the opening
    brace must follow the parameter list directly.
    """
    pattern = re.compile(r"\b" + re.escape(name) + r"\s*\(")
    for match in pattern.finditer(source):
        cursor = source.find("(", match.end() - 1)
        depth = 0
        for index in range(cursor, len(source)):
            if source[index] == "(":
                depth += 1
            elif source[index] == ")":
                depth -= 1
                if depth == 0:
                    cursor = index + 1
                    break
        tail = source[cursor:cursor + 200].lstrip()
        if not tail.startswith("{"):
            continue  # a declaration, not a definition
        start = source.index("{", cursor)
        depth = 0
        for index in range(start, len(source)):
            if source[index] == "{":
                depth += 1
            elif source[index] == "}":
                depth -= 1
                if depth == 0:
                    return source[start:index + 1]
    raise AssertionError(f"no definition of {name} found")


class CallbackRegistrationTests(unittest.TestCase):
    def test_both_radios_register_the_post_interrupts_callback(self):
        for path, callback in (
            (WIFI_C, "AppleBcmWifiEvtD0EntryPostInterruptsEnabled"),
            (BT_C, "AppleBcmBtEvtD0EntryPostInterruptsEnabled"),
        ):
            source = path.read_text()
            self.assertIn(
                "callbacks.EvtDeviceD0EntryPostInterruptsEnabled =",
                source,
                f"{path.name} must register a post-interrupts-enabled callback; "
                "without it there is no point in the driver's lifetime at which "
                "an interrupt is known to be connected",
            )
            self.assertIn(callback, source)

    def test_both_headers_declare_it_with_the_wdf_role_type(self):
        for path in (WIFI_H, BT_H):
            self.assertIn(
                "EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED",
                path.read_text(),
                f"{path.name} must declare the callback with its WDF role type "
                "so the signature cannot drift from what the framework calls",
            )


class WifiPhaseSplitTests(unittest.TestCase):
    def setUp(self):
        source = WIFI_C.read_text()
        self.prepare = function_body(source, "AppleBcmWifiEvtPrepareHardwarePhysical")
        self.d0 = function_body(source, "AppleBcmWifiEvtD0Entry")
        self.phase2 = function_body(source, "AppleBcmWifiStartInterruptDependentPhase")
        self.boot = function_body(
            source, "AppleBcmWifiBootFirmwareAfterInterruptConnect"
        )

    def test_prepare_hardware_never_starts_the_datapath(self):
        """Posting buffers, unmasking the mailbox and ringing host-ready are
        the moment the device may first signal. All three live in
        AppleBcmWifiHwStartDatapath and must not run before the connect."""
        self.assertNotIn("AppleBcmWifiHwStartDatapath", self.prepare)
        self.assertIn("AppleBcmWifiHwStartDatapath", self.phase2)

    def test_prepare_hardware_never_waits_for_a_firmware_answer(self):
        for call in ("AppleBcmWifiHwQueryFirmwareVersion", "APPLE_BCM_WIFI_C_UP"):
            self.assertNotIn(
                call,
                self.prepare,
                f"{call} waits on a firmware completion and must run with the "
                "interrupt connected, or the wait is a poll by construction",
            )
            self.assertIn(call, self.phase2)

    def test_firmware_release_and_rings_wait_for_interrupt_connect(self):
        """Firmware can signal boot by MSI, so CA7 release and every structure
        discovered from the running image belong after IoConnectInterruptEx."""
        for call in (
            "AppleBcmWifiHwDownloadFirmware",
            "AppleBcmWifiHwReadSharedInfo",
            "AppleBcmWifiHwInitRings",
        ):
            self.assertNotIn(call, self.prepare)
            self.assertIn(call, self.boot)
        self.assertIn("AppleBcmWifiBootFirmwareAfterInterruptConnect", self.phase2)

    def test_attach_reset_runs_in_d0_before_interrupt_connect(self):
        """The passive/watchdog/passive attach reset must follow the real
        device-power transition and precede pci.sys's interrupt connect."""
        self.assertNotIn("AppleBcmWifiHwSetPassive", self.prepare)
        self.assertIn("AppleBcmWifiHwSetPassive", self.d0)
        self.assertNotIn("AppleBcmWifiHwSetPassive", self.boot)
        self.assertIn("callbacks.EvtDeviceD0Entry =", WIFI_C.read_text())
        self.assertIn("AppleBcmWifiPublishTelemetry", self.d0)

        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        attach = function_body(hardware, "AppleBcmWifiHwSetPassive")
        first_passive = attach.index("AppleBcmWifiHwSetPassiveCores")
        watchdog = attach.index("AppleBcmWifiHwWatchdogReset")
        second_passive = attach.index(
            "AppleBcmWifiHwSetPassiveCores", first_passive + 1)
        sysmem_rearm = attach.index("AppleBcmWifiHwRearmSysMemDecoderForD0")
        raminfo = attach.index("AppleBcmWifiHwRefreshRamInfoAfterReset")
        self.assertLess(first_passive, watchdog)
        self.assertLess(watchdog, second_passive)
        self.assertLess(second_passive, sysmem_rearm)
        self.assertLess(sysmem_rearm, raminfo)

        rearm = function_body(
            hardware, "AppleBcmWifiHwRearmSysMemDecoderForD0")
        self.assertNotIn("AppleBcmWifiCoreReset", rearm)
        self.assertNotIn("AppleBcmWifiCoreDisable", rearm)
        self.assertGreaterEqual(rearm.count("AppleBcmWifiReadCoreState"), 2)
        self.assertIn("APPLE_BCM_WIFI_AI_IOCTL_FGC |", rearm)
        self.assertNotIn("TcmRead", rearm)
        self.assertNotIn("TcmWrite", rearm)

    def test_the_sys_mem_reset_assert_is_unconditional(self):
        """MEASURED 2026-08-06 in m1n1: this core is found HELD IN RESET and
        the reset->up edge is what makes BAR2 decode. Windows inherits it
        already out of reset, so 0.39's "deassert only a reset that was
        already present" guard performed NO transition and still reported
        success. The assert must therefore not be conditional on the state
        Windows finds, and it must be proven to have landed."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        rearm = function_body(
            hardware, "AppleBcmWifiHwRearmSysMemDecoderForD0")
        self.assertNotIn("if ((resetCtlPre & APPLE_BCM_WIFI_AI_RESET) != 0u)",
                         rearm,
                         "the pre-state must not gate the assert")
        assert_write = rearm.index("APPLE_BCM_WIFI_AI_RESET_CTL,\n"
                                   "        APPLE_BCM_WIFI_AI_RESET)")
        asserted = rearm.index("d0_sys_mem_reset_asserted")
        performed = rearm.index("d0_sys_mem_edge_performed")
        self.assertLess(assert_write, asserted,
                        "the assert must be read back before it is believed")
        self.assertLess(asserted, performed,
                        "the edge receipt must follow the assert receipt")

    def test_the_tcm_route_requires_the_measured_edge(self):
        """The direct BAR2 route's precondition is a completed, verified
        reset->up edge -- not arithmetic, not upstream precedent, and not a
        registry knob on its own."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        probe = function_body(hardware, "AppleBcmWifiHwProbeTcmAperture")
        edge = probe.index("d0_sys_mem_edge_performed == 0u")
        proven = probe.index("hw->TcmDecodeProven = TRUE")
        self.assertLess(edge, proven)

    def test_tcm_offset_zero_is_never_passed_by_either_planner(self):
        """MEASURED 2026-08-06 with the aperture proven open: BAR2+0x000000
        and BAR2+0x100000 abort while 0x200000 upward returns SRAM. Offset 0
        is outside the decode, so upstream's unconditional
        write_tcm32(0, rstvec) must be refused, not exempted."""
        core = (ROOT / "drivers" / "AppleBcmWifi" /
                "AppleBcmWifiCore.c").read_text()
        for name in ("AppleBcmWifiPlanTcmAccess",
                     "AppleBcmWifiPlanTcmBackplaneAccess"):
            try:
                body = function_body(core, name)
            except ValueError:
                continue
            self.assertNotIn("Offset + Length <= "
                             "APPLE_BCM_WIFI_TCM_RESET_VECTOR_BYTES", body)
            self.assertNotIn("Offset + Length > "
                             "APPLE_BCM_WIFI_TCM_RESET_VECTOR_BYTES", body)

    def test_prepare_hardware_does_not_claim_completion(self):
        source = WIFI_C.read_text()
        wrapper = function_body(source, "AppleBcmWifiEvtPrepareHardware")
        self.assertIn(
            "context->SyntheticDevice",
            wrapper,
            "the physical path is only half done when PrepareHardware returns, "
            "so STAGE_COMPLETE may only be claimed for the synthetic transport",
        )

    def test_release_hardware_returns_the_dart_client(self):
        source = WIFI_C.read_text()
        release = function_body(source, "AppleBcmWifiEvtReleaseHardware")
        self.assertIn(
            "AppleBcmWifiReleaseDartClient",
            release,
            "leaving SID-1 mappings behind would strand PTEs for a device that "
            "is no longer driven, and the next start would then reject the "
            "carveout as a corrupt handoff",
        )
        self.assertIn("AppleBcmWifiHwStop", release)

    def test_power_domain_is_sampled_on_both_sides_of_the_attach_reset(self):
        """The clock/power-domain bank is only useful as a DIFFERENCE.

        A single reading of CLK_CTL/PWR_CTL proves nothing: the hypothesis is
        that the domain behind BAR2 is gated in the Windows state and not in
        the m1n1 live state. So the sample must bracket the attach reset --
        one before, one after -- and be taken again at the instant the
        aperture is either about to work or about to abort.
        """
        self.assertIn("APPLE_BCM_WIFI_POWER_SLOT_PREPARE", self.prepare)
        self.assertIn("APPLE_BCM_WIFI_POWER_SLOT_D0_PRE", self.d0)
        self.assertIn("APPLE_BCM_WIFI_POWER_SLOT_D0_POST", self.d0)
        pre = self.d0.index("APPLE_BCM_WIFI_POWER_SLOT_D0_PRE")
        reset = self.d0.index("AppleBcmWifiHwSetPassive")
        post = self.d0.index("APPLE_BCM_WIFI_POWER_SLOT_D0_POST")
        self.assertLess(pre, reset)
        self.assertLess(reset, post)

        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        sampler = function_body(hardware, "AppleBcmWifiHwSamplePowerDomain")
        self.assertIn("APPLE_BCM_WIFI_PCIE2_CLK_CTL", sampler)
        self.assertIn("APPLE_BCM_WIFI_PCIE2_PWR_CTL", sampler)
        self.assertIn("APPLE_BCM_WIFI_PCI_CFG_CLK_CTL_ST", sampler)
        # Read-only until a dead-vs-live difference is measured. A write here
        # would be one more untested reset choreography.
        for banned in ("Pcie2Write32", "AppleBcmWifiBackplaneWrite32",
                       "AppleBcmWifiConfigWrite32"):
            self.assertNotIn(banned, sampler)
        # Nothing in the sampler may touch BAR2; that is the aperture under
        # suspicion and the whole point is to observe it without provoking it.
        for banned in ("TcmRead", "TcmWrite", "Context->Bar2"):
            self.assertNotIn(banned, sampler)

    def test_a_flushed_record_precedes_the_first_tcm_transaction(self):
        """MEASURED 2026-08-06: a record that stopped at stage 9 with
        tcm_gate NOT_REACHED could not distinguish "the download never ran"
        from "the download ran and the machine died in it", because nothing
        published between AppleBcmWifiHwRecordTcmPlan() and the first BAR2
        access. Pin the flush that closes that window."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        download = function_body(hardware, "AppleBcmWifiHwDownloadFirmware")
        marker = download.index("APPLE_BCM_WIFI_DOWNLOAD_ARMED")
        publish = download.index("AppleBcmWifiHwPublishTelemetryNow", marker)
        sample = download.index("APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD")
        copy = download.index("TcmCopyIn(Context, hw->RamBase")
        self.assertLess(sample, marker)
        self.assertLess(marker, publish)
        self.assertLess(publish, copy,
                        "the flush must precede the first BAR2 transaction, "
                        "or a fault erases the evidence it exists to leave")

    def test_the_direct_bar2_route_refuses_readably(self):
        """MEASURED 2026-08-06: asserting TcmDecodeProven from arithmetic made
        every boot end in an external abort inside HwRead32(), with the guest
        hung at the hypervisor before SSH came up -- an experiment that
        destroys its own instrumentation.

        The assertion is now conditioned on the measured sys_mem edge, and
        every refusal path must flush a record BEFORE it gives up, so a boot
        that refuses still returns its measurement instead of costing a boot
        for nothing."""
        hardware = (ROOT / "drivers" / "AppleBcmWifi" /
                    "AppleBcmWifiHardware.c").read_text()
        probe = function_body(hardware, "AppleBcmWifiHwProbeTcmAperture")
        self.assertEqual(probe.count("hw->TcmDecodeProven = TRUE"), 1)
        sample = probe.index("APPLE_BCM_WIFI_POWER_SLOT_PREDOWNLOAD")
        flush = probe.index("AppleBcmWifiHwPublishTelemetryNow")
        proven = probe.index("hw->TcmDecodeProven = TRUE")
        self.assertLess(sample, flush,
                        "the power-domain sample must be in the record the "
                        "refusal flushes")
        self.assertLess(flush, proven,
                        "a refused boot must have flushed its record")
        self.assertIn("APPLE_BCM_WIFI_TCM_GATE_DIRECT_NOT_ARMED", probe)
        self.assertIn("return STATUS_DEVICE_NOT_READY", probe)
        # The knob survives only as an explicit opt-OUT. Its default is now 1
        # because the edge is measured; a default of 0 would mean the driver
        # could never work without hand-editing the registry.
        self.assertIn("APPLE_BCM_WIFI_REG_TCM_DIRECT_ARMED, 1u", probe)

    def test_the_bar2_config_writeback_is_never_issued(self):
        """The REG_BAR2_CONFIG (0x4E0) write-back is READ-ONLY now.

        It was falsified as unnecessary three independent ways, and MEASURED
        2026-08-06 (0.41, generation 26) it is the only write to a
        BAR2-decode register anywhere between the sys_mem edge and the first
        TCM access -- the gap in which the aperture is opened and closed
        again. The read stays because its value is real telemetry; the write
        does not get to stay on the strength of an upstream comment.
        """
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        sizing = strip_c_comments(
            function_body(source, "AppleBcmWifiHwSizeNativeTcmAperture"))

        # Exactly one CONFIGDATA touch: the read. A second would be the
        # write-back coming back.
        self.assertEqual(
            sizing.count("pageOffset + APPLE_BCM_WIFI_PCIE2_CONFIGDATA"), 1,
            "CONFIGDATA must be touched exactly once, and it must be a read")
        read_at = sizing.index("pageOffset + APPLE_BCM_WIFI_PCIE2_CONFIGDATA")
        # The call spans two lines, so look back far enough to catch the
        # opening token rather than just the current line.
        self.assertIn("HwRead32", sizing[max(0, read_at - 120):read_at],
                      "the surviving CONFIGDATA access must be the read")
        # Exactly one store survives in the whole function: CONFIGADDR.
        self.assertEqual(sizing.count("HwWrite32"), 1)
        self.assertIn("APPLE_BCM_WIFI_PCIE2_CONFIGADDR",
                      sizing[sizing.index("HwWrite32"):])
        self.assertIn("APPLE_BCM_WIFI_PCIE2_CFGREG_BAR2_CONFIG", sizing)
        self.assertIn("tcm_native_size_applied = 0u", sizing,
                      "the record must not claim a write-back that no "
                      "longer happens")

    def test_the_bisection_probe_flushes_before_it_reads(self):
        """The probe read IS the instruction that kills the machine. Its only
        value is that the record naming it is already on disk when it issues,
        so a boot that dies inside a probe says which probe. Stamp, flush,
        THEN read -- any other order loses the measurement."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        probe = strip_c_comments(
            function_body(source, "AppleBcmWifiHwProbeTcmRamBase"))
        attempted = probe.index("tcm_probe_attempted |= Slot")
        flush = probe.index("AppleBcmWifiHwPublishTelemetryNow", attempted)
        read = probe.index("HwRead32(Context->Bar2", flush)
        succeeded = probe.index("tcm_probe_succeeded |= Slot", read)
        self.assertLess(attempted, flush)
        self.assertLess(flush, read,
                        "the record must be flushed BEFORE the dangerous read")
        self.assertLess(read, succeeded,
                        "success may only be claimed after the read returns")
        # It must bound its own access: the planner gate is not armed this
        # early, so the bounds check cannot be delegated.
        self.assertIn("Context->Bar2Length", probe)
        # It must be OPT-IN, on its own knob, defaulting off. MEASURED
        # 2026-08-06: riding on TcmDirectArmed (default 1) fired the
        # AFTER_D0_EDGE slot inside EvtDeviceD0Entry on every armed start, and
        # on a cold boot that read ends the boot at stage 9 before the TCM
        # gate is even reached. A probe that can kill the machine is default-on
        # only while it is the primary question.
        # Whitespace-collapsed: the call wraps across lines.
        flat = " ".join(probe.split())
        self.assertIn("APPLE_BCM_WIFI_REG_TCM_PROBE_ARMED, 0u) & Slot", flat,
                      "the knob is a per-slot bitmask: slot 0x1 is measured to "
                      "fault warm AND cold, so arming the useful slots must "
                      "not require arming the one that ends the boot")
        self.assertNotIn("APPLE_BCM_WIFI_REG_TCM_DIRECT_ARMED", flat)

    def test_the_probe_brackets_both_candidate_intervals(self):
        """Three points, or the bisection does not bisect: immediately after
        each edge, and once after the interrupt connect."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        passive = function_body(source, "AppleBcmWifiHwSetPassive")
        download = function_body(source, "AppleBcmWifiHwDownloadFirmware")

        # After the D0 edge, before RefreshRamInfoAfterReset touches the
        # backplane.
        edge = passive.index("AppleBcmWifiHwRearmSysMemDecoderForD0")
        probe = passive.index("APPLE_BCM_WIFI_TCM_PROBE_AFTER_D0_EDGE", edge)
        refresh = passive.index("AppleBcmWifiHwRefreshRamInfoAfterReset", edge)
        self.assertLess(edge, probe)
        self.assertLess(probe, refresh)

        self.assertIn("APPLE_BCM_WIFI_TCM_PROBE_DOWNLOAD_ENTRY", download)
        self.assertIn("APPLE_BCM_WIFI_TCM_PROBE_AFTER_REEDGE", download)
        entry = download.index("APPLE_BCM_WIFI_TCM_PROBE_DOWNLOAD_ENTRY")
        reedge = download.index("APPLE_BCM_WIFI_TCM_PROBE_AFTER_REEDGE")
        copy = download.index("TcmCopyIn(Context, hw->RamBase")
        self.assertLess(entry, reedge)
        self.assertLess(reedge, copy)

    def test_the_arm_core_state_is_captured_either_side_of_the_release(self):
        """MEASURED 2026-08-06 in m1n1: the CA7 wrapper answers from cold
        (IOCTL 0, RESET_CTL 1) and is INDEPENDENT of sys_mem -- the edge that
        opens BAR2 leaves it in reset. So the 0.20.0.0 sentinel is retired and
        the real state is read either side of the release, because "CoreReset
        returned success" and "the core is running" are different claims."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        stripped = strip_c_comments(source)
        self.assertNotIn("firmware_arm_ioctl_post = 0xffffffffu", stripped,
                         "the not-attempted sentinel must not be re-stamped")

        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        before = download.index("AppleBcmWifiHwCaptureArmCoreState(Context, FALSE)")
        reset = download.index("AppleBcmWifiCoreReset(Context, hw->ArmCore", before)
        after = download.index("AppleBcmWifiHwCaptureArmCoreState(Context, TRUE)", reset)
        self.assertLess(before, reset)
        self.assertLess(reset, after)

        capture = strip_c_comments(
            function_body(source, "AppleBcmWifiHwCaptureArmCoreState"))
        # The window must be proven to have moved, or the values are some
        # other core's registers wearing the ARM core's name.
        self.assertIn("APPLE_BCM_WIFI_PHYS_BAR0_PCIE2_OFFSET", capture)
        self.assertIn("windowed != fixed", capture)
        # Same edge discipline as every other BAR0-window access.
        self.assertIn("APPLE_BCM_WIFI_ARM_STATE_SKIPPED_NO_EDGE", capture)
        # Read-only: releasing the core is the caller's job, not the probe's.
        for banned in ("AppleBcmWifiBackplaneWrite32", "AppleBcmWifiCoreReset",
                       "HwWrite32"):
            self.assertNotIn(banned, capture)

    def test_the_first_write_receipt_is_actually_written(self):
        """MEASURED 2026-08-06: tcm_first_write_performed had been declared,
        documented and cleared since v9, and NOTHING ever set it to 1. It read
        0 on every record ever taken, and was then read as proof the copy had
        not started. A receipt with no setter is worse than no receipt."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        stripped = strip_c_comments(source)
        self.assertIn("tcm_first_write_performed = 1u", stripped,
                      "the receipt must have a setter, not just a clearer")

        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        copy = download.index("TcmCopyIn(Context, hw->RamBase")
        stamp = download.index("tcm_first_write_performed = 1u", copy)
        flush = download.index("AppleBcmWifiHwPublishTelemetryNow", stamp)
        readback = download.index("TcmRead32", flush)
        self.assertLess(copy, stamp,
                        "the receipt may only be claimed once the copy returned")
        self.assertLess(stamp, flush)
        self.assertLess(flush, readback,
                        "and it must be on disk before the read-back, which is "
                        "the instruction that ends the machine")

    def test_the_download_publishes_its_progress(self):
        """MEASURED 2026-08-06, 0.48 gen 57: the backplane route carried the
        whole image and the record still could not say what happened next,
        because the last publish sat 316 lines before the function's end. Every
        step after the copy must stamp and flush, or a failure downstream is
        indistinguishable from one that never got there -- the same trap
        tcm_first_write_performed set one stage up."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        marker = strip_c_comments(
            function_body(source, "AppleBcmWifiHwMarkDownloadStep"))
        stamp = marker.index("download_step = Step")
        flush = marker.index("AppleBcmWifiHwPublishTelemetryNow", stamp)
        self.assertLess(stamp, flush, "stamp then flush, never the reverse")

        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        order = [
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_IMAGE_COPIED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_READBACK_VERIFIED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_TRAILER_BUILT",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_CA7_RELEASE_ISSUED",
            "APPLE_BCM_WIFI_DOWNLOAD_STEP_WAIT_ENTERED",
        ]
        at = [download.index(name) for name in order]
        self.assertEqual(at, sorted(at),
                         "the markers must appear in bring-up order")
        # The read-back failure path carries the whole diagnosis; it must not
        # depend on a caller publishing later.
        self.assertIn("APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_NOT_RESIDENT", download)
        fail = download.index("APPLE_BCM_WIFI_SIGNED_STEP_IMAGE_NOT_RESIDENT")
        self.assertLess(
            download.index("AppleBcmWifiHwPublishTelemetryNow", fail),
            download.index("return STATUS_DEVICE_NOT_READY", fail))

    def test_sram_is_sampled_either_side_of_the_ca7_release(self):
        """MEASURED 2026-08-06, 0.49 gen 66: image verified in SRAM, CA7
        released with CPUHALT cleared, a full minute of waiting, and the
        shared-info word never moved -- with the guest alive throughout. The
        record could not say whether the core was running and writing
        elsewhere or had never started, and those need different fixes."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        before = download.index("AppleBcmWifiHwSamplePostRelease(Context, FALSE)")
        release = download.index("AppleBcmWifiCoreReset(Context, hw->ArmCore",
                                 before)
        after = download.index("AppleBcmWifiHwSamplePostRelease(Context, TRUE)",
                               release)
        self.assertLess(before, release,
                        "the baseline must precede the release")
        self.assertLess(release, after)

        sample = strip_c_comments(
            function_body(source, "AppleBcmWifiHwSamplePostRelease"))
        # Route-following, so the backplane path issues no BAR2 transaction.
        self.assertIn("TcmRead32", sample)
        self.assertNotIn("HwRead32(Context->Bar2", sample)
        # A refused read must not be recorded as a zero.
        self.assertIn("continue", sample)
        self.assertIn("post_release_changed |=", sample)

    def test_the_verdict_read_is_not_gated_on_a_route_it_does_not_use(self):
        """MEASURED 2026-08-06, 0.50 gen 67: post_release_sampled came back 0,
        so AppleBcmWifiReadVerificationStatus() never ran either -- and
        firmware_vstatus reading forty zero bytes was UNREAD, not the
        bootloader's silence. The gate protects BAR2; the backplane route
        issues no BAR2 transaction and is self-protecting, so it must not be
        held behind it. And the record must say which reads were attempted."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        gate = download.index("AppleBcmWifiReadVerificationStatus")
        window = download[max(0, gate - 400):gate]
        self.assertIn("APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE", window,
                      "the backplane route must not be held behind the BAR2 "
                      "liveness gate")
        self.assertIn("APPLE_BCM_WIFI_POST_RELEASE_VSTATUS_READ", download,
                      "the record must distinguish an unread verdict area "
                      "from a zero one")

    def test_the_firmware_poll_does_not_wait_on_an_msi(self):
        """MEASURED: no MSI has ever been delivered on this platform --
        InterruptCount is 0 in every record ever taken, for both functions of
        the die, and Bluetooth works only because a poll timer drains its
        ring. Gating the top-of-RAM read on a boot interrupt meant the loop
        spun its whole timeout without ever reading the word it exists to
        watch, then reported that the firmware published nothing.

        brcmfmac polls this word on a timer (pcie.c:2109-2118). The MSI is an
        observation, not a precondition."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = strip_c_comments(
            function_body(source, "AppleBcmWifiHwDownloadFirmware"))
        # The old shape: bail out of the iteration when no interrupt arrived.
        self.assertNotIn("if (bootInterruptsAfter <= bootInterruptsBefore) {",
                         download,
                         "the poll must not skip its read when no MSI came")
        observe = download.index("bootInterruptsAfter > bootInterruptsBefore")
        probe = download.index("AppleBcmWifiHwProbeLiveness", observe)
        read = download.index("TcmRead32(Context, sharedAddressWordOffset",
                              probe)
        self.assertLess(observe, probe)
        self.assertLess(probe, read,
                        "liveness must be probed before the read it guards")

    def test_the_edge_is_repeated_with_zero_gap_before_the_copy(self):
        """MEASURED 2026-08-06 (0.41, generation 26): the D0Entry edge
        completed and verified, all 23 sys_mem banks read back, the window
        was derived and decode proven -- and the first BAR2 access still
        aborted. So the aperture is opened and closed again before use. The
        edge is therefore repeated at the last instruction where it is still
        safe, with nothing between it and the copy."""
        source = (ROOT / "drivers" / "AppleBcmWifi" /
                  "AppleBcmWifiHardware.c").read_text()
        download = function_body(source, "AppleBcmWifiHwDownloadFirmware")

        reedge = download.index("AppleBcmWifiHwRearmSysMemDecoderForD0")
        refresh = download.index("AppleBcmWifiHwRefreshRamInfoAfterReset",
                                 reedge)
        flush = download.index("AppleBcmWifiHwPublishTelemetryNow", refresh)
        copy = download.index("TcmCopyIn(Context, hw->RamBase", flush)
        self.assertLess(reedge, refresh)
        self.assertLess(refresh, flush)
        self.assertLess(flush, copy)

        # Between the re-edge and the copy there must be no config-space or
        # PCIe2 register traffic at all -- that is what "zero gap" means.
        gap = download[refresh:copy]
        for banned in ("AppleBcmWifiConfigWrite32", "Pcie2Write32",
                       "AppleBcmWifiHwSizeNativeTcmAperture",
                       "AppleBcmWifiHwEnterDownloadState"):
            self.assertNotIn(banned, gap)

        # Both edges must survive in the record; the second must not
        # overwrite the first.
        self.assertIn("tcm_reedge_performed", download)
        self.assertIn("savedPerformed", download)


class BluetoothPhaseSplitTests(unittest.TestCase):
    def setUp(self):
        source = BT_C.read_text()
        self.prepare = function_body(source, "AppleBcmBtPrepareHardwarePhysical")
        self.phase2 = function_body(source, "AppleBcmBtStartInterruptDependentPhase")

    def test_prepare_hardware_never_boots_the_controller(self):
        for call in (
            "AppleBcmBtBootFirmware",
            "AppleBcmBtSetupRti",
            "AppleBcmBtSetupHciRings",
            "AppleBcmBtRunHciInit",
        ):
            self.assertNotIn(
                call,
                self.prepare,
                f"{call} waits on the controller and must run with the "
                "interrupt connected",
            )
            self.assertIn(call, self.phase2)

    def test_dart_client_is_acquired_before_the_split(self):
        """Acquiring the DART client waits on a sibling driver, not on the
        controller, so it belongs in PrepareHardware where its failure is
        attributable to the provider rather than to the radio."""
        self.assertIn("AppleBcmDartClientAcquire", self.prepare)
        self.assertNotIn("AppleBcmDartClientAcquire", self.phase2)

    def test_prepare_hardware_does_not_claim_a_connected_message(self):
        self.assertNotIn(
            "one MSI message connected",
            BT_C.read_text(),
            "PrepareHardware cannot know that a message interrupt was "
            "connected: the framework has not connected anything yet, and "
            "IoConnectInterruptEx may still fall back to a line interrupt "
            "behind KMDF's FallBackServiceRoutine",
        )

    def test_the_physical_path_publishes_its_hci_child(self):
        """A healthy transport with no child PDO is indistinguishable from a
        missing radio: nothing binds MS_BTHX_BTHMINI and bthport never sees a
        controller. The synthetic path always published one; the physical path
        did not, so a fully working controller would still have looked like
        'Windows has no Bluetooth'."""
        self.assertIn("AppleBcmBtCreateChild", self.phase2)

    def test_line_based_connect_is_refused_a_second_time(self):
        self.assertIn(
            "ConnectedMessageSignaled",
            self.phase2,
            "a resource-level check cannot catch a silent IoConnectInterruptEx "
            "fallback; the connected state must be checked independently",
        )


class GateInstrumentationTests(unittest.TestCase):
    def test_gates_one_and_two_run_in_prepare_hardware(self):
        for path, name in (
            (WIFI_C, "AppleBcmWifiEvtPrepareHardwarePhysical"),
            (BT_C, "AppleBcmBtPrepareHardwarePhysical"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("AppleBcmInterruptDiagReadPolicy", body)
            self.assertIn("AppleBcmInterruptDiagDescribeResources", body)

    def test_gates_three_and_four_run_after_the_connect(self):
        for path, name in (
            (WIFI_C, "AppleBcmWifiStartInterruptDependentPhase"),
            (BT_C, "AppleBcmBtStartInterruptDependentPhase"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("AppleBcmInterruptDiagDescribeConnected", body)
            self.assertIn("AppleBcmInterruptDiagReportMsi", body)

    def test_the_msi_address_expectation_is_live_not_compiled_in(self):
        """The address pci.sys programmed is compared against the doorbell IOVA
        the DART provider reported for THIS boot. Comparing against a constant
        would pass even if the provider and the HAL disagreed, which is the
        exact drift that makes every message fault in the DART."""
        for path, name in (
            (WIFI_C, "AppleBcmWifiStartInterruptDependentPhase"),
            (BT_C, "AppleBcmBtStartInterruptDependentPhase"),
        ):
            body = function_body(path.read_text(), name)
            self.assertIn("MsiDoorbellIova", body)

    def test_each_driver_summarizes_the_gate_ladder_once(self):
        for path in (WIFI_C, BT_C):
            source = path.read_text()
            self.assertEqual(
                source.count("AppleBcmInterruptDiagSummarize"),
                1,
                f"{path.name} must emit exactly one MSI-GATES verdict per start",
            )


class SharedSourceTests(unittest.TestCase):
    def test_the_diagnostics_core_is_portable(self):
        """AppleBcmMsiDiag.c must stay host-testable: no kernel headers."""
        source = (COMMON / "AppleBcmMsiDiag.c").read_text()
        for forbidden in ("<ntddk.h>", "<wdf.h>", "<wdm.h>"):
            self.assertNotIn(forbidden, source)

    def test_both_builds_compile_the_shared_diagnostics(self):
        for path in (WIFI_BUILD, BT_BUILD):
            script = path.read_text()
            for source in ("AppleBcmMsiDiag.c", "AppleBcmInterruptDiag.c"):
                self.assertIn(
                    source,
                    script,
                    f"{path.name} must compile {source} or the driver will not "
                    "link",
                )

    def test_the_mirrored_line_base_is_guarded_by_a_static_assert(self):
        test_source = (COMMON / "tests" / "AppleBcmMsiDiagTests.c").read_text()
        self.assertIn("NTASI_AIC2_T6020_MSI_ADDRESS == NTASI_DART_MSI_DOORBELL_IOVA",
                      test_source)
        self.assertIn(
            "NTASI_APPLE_BCM_MSI_AIC_LINE_BASE == NTASI_AIC2_T6020_MSI_FIRST",
            test_source,
        )


class VersionTests(unittest.TestCase):
    def test_both_radios_moved_off_the_version_that_never_ran(self):
        """0.4.0.0 is the signed build whose bring-up ran entirely before the
        interrupt was connected. The behaviour change is large enough that the
        two must be distinguishable in a deploy log.

        Asserts "strictly newer than 0.4.0.0", NOT a literal version.

        This used to pin the string "0.5.0.0". That fought the one thing this
        INF value exists to do: `dism /Add-Driver` will NOT replace a package
        in the driver store whose DriverVer is unchanged, so a bump is
        MANDATORY whenever the INF's content changes. MEASURED 2026-07-31:
        AppleBcmWifi's INF gained a ManifestPath AddReg, was deployed twice
        with DriverVer still 07/30/2026,0.5.0.0, and Windows kept serving the
        OLD package -- the devnode never got ManifestPath and stayed at
        0xC0000182 through an uninstall + rescan. A literal pin here would
        have made the necessary fix look like a test regression.
        """
        floor = (0, 4, 0, 0)
        for path in (
            ROOT / "drivers" / "AppleBcmWifi" / "AppleBcmWifi.inx",
            ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.inx",
        ):
            line = next(
                text for text in path.read_text().splitlines()
                if text.startswith("DriverVer")
            )
            version = tuple(int(part) for part in line.split(",")[1].split("."))
            self.assertGreater(
                version, floor, f"{path.name}: {line} is not newer than 0.4.0.0"
            )


if __name__ == "__main__":
    unittest.main()
