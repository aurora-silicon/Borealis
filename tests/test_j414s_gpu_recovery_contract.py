#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source contracts for AGX firmware recovery and DRAM-carveout safety.

Two independent findings are pinned here so neither can silently regress.

1. DEVICE-CONTROL OPCODE SHIFT AT FIRMWARE 13.3.
   `DeviceControlMsg` gains a `#[ver(V >= V13_3)] Unk0d` variant, and because
   the enum is `#[repr(C, u32)]` every later discriminant shifts by one. The
   J414s target runs G14X + firmware 13.5, so `Initialize` is 0x1a. The driver
   previously hardcoded 0x19, which on 13.5 is `Write32` -- an arbitrary
   32-bit store, not initialization -- and it sat on the firmware-boot path.
   Anchors that agree: linux-asahi drivers/gpu/drm/asahi/fw/channels.rs
   (variant list) and m1n1 proxyclient/m1n1/fw/agx/channels.py (three
   explicitly Ver()-gated msg_type constants: DestroyContext 0x17->0x18,
   Write32 0x18->0x19, Init 0x19->0x1a).

2. DRAM-BACKED CARVEOUTS MUST BE PROVEN RESERVED BEFORE MAPPING.
   GPU _CRS descriptors 2..7 are system DRAM. Mu reserves only the three UAT
   regions (non-fatally), and explicitly does not reserve hw_data_a/hw_data_b/
   globals at all. Mapping OS-owned DRAM would create a non-cacheable alias of
   OS memory and hand live kernel pages to GPU firmware DMA.
"""

import re
import shutil
import subprocess
import unittest
from pathlib import Path

def _flatten(text):
    """Collapse C comment leaders and whitespace so prose assertions do not
    depend on where a line happens to wrap."""
    stripped = re.sub(r"\n\s*\*\s?", " ", text)
    return re.sub(r"\s+", " ", stripped)


REPO = Path(__file__).resolve().parents[1]
DRIVER = REPO / "drivers" / "AppleAgxGpu"
CORES = DRIVER / "cores"
CMDSTREAM_C = CORES / "agx-cmdstream-core" / "agx_cmdstream.c"
CMDSTREAM_H = CORES / "agx-cmdstream-core" / "agx_cmdstream.h"
RECOVERY_H = CORES / "agx-recovery-core" / "agx_recovery.h"
RECOVERY_C = CORES / "agx-recovery-core" / "agx_recovery.c"
CARVEOUT_H = CORES / "agx-carveout-core" / "agx_carveout.h"
CARVEOUT_C = CORES / "agx-carveout-core" / "agx_carveout.c"
DRIVER_RECOVERY = DRIVER / "src" / "driver" / "recovery.c"
DEVICE_C = DRIVER / "src" / "driver" / "device.c"
COMPLETION_C = DRIVER / "src" / "driver" / "completion.c"
HOST_TESTS = DRIVER / "tests" / "run-host-tests.sh"
BUILD_SH = DRIVER / "build-macos.sh"
VCXPROJ = DRIVER / "AppleAgxGpu.vcxproj"


class DeviceControlOpcodeTests(unittest.TestCase):
    def setUp(self):
        self.source = CMDSTREAM_C.read_text()
        self.header = CMDSTREAM_H.read_text()

    def test_initialize_opcode_is_version_gated(self):
        self.assertIn("devctrl_shifted", self.source)
        self.assertIn("return fw_ge(v, 13, 3);", self.source)
        self.assertIn(
            "return devctrl_shifted(v) ? 0x1au : 0x19u;", self.source
        )

    def test_recover_channel_opcode_is_version_gated(self):
        self.assertIn(
            "return devctrl_shifted(v) ? 0x0fu : 0x0eu;", self.source
        )

    def test_initialize_no_longer_hardcodes_the_pre_13_3_opcode(self):
        # The bug was a literal 0x19 written straight into the message.
        self.assertNotIn("put_u32le(buf, 0x19u);", self.source)
        self.assertIn(
            "put_u32le(buf, ntasi_agx_devctrl_opcode_initialize(v));",
            self.source,
        )

    def test_opcode_accessors_are_exported(self):
        self.assertIn(
            "uint32_t ntasi_agx_devctrl_opcode_initialize(", self.header
        )
        self.assertIn(
            "uint32_t ntasi_agx_devctrl_opcode_recover_channel(", self.header
        )

    def test_recover_channel_payload_is_documented_and_guarded(self):
        # GpuWeakPointer is NonZeroU64; a null queue must never be sent.
        self.assertIn("work_queue_dva == 0", self.source)
        self.assertIn("0x08 u64 work_queue", self.header)
        self.assertIn("0x10 u32 event_value", self.header)

    def test_both_anchors_are_cited(self):
        for anchor in ("fw/channels.rs", "channels.py"):
            self.assertIn(anchor, self.source)


class RecoveryCoreContractTests(unittest.TestCase):
    def setUp(self):
        self.header = RECOVERY_H.read_text()
        self.source = RECOVERY_C.read_text()

    def test_cites_the_exact_asahi_recover_function(self):
        self.assertIn("gpu.rs:1058-1091", self.header)

    def test_reproduces_the_100ms_halt_budget(self):
        self.assertIn("gpu.rs:139", self.header)
        self.assertIn(
            "#define NTASI_AGX_RECOVERY_HALT_POLL_LIMIT_1US 100000u",
            self.header,
        )

    def test_unrecoverable_firmware_writes_nothing(self):
        # gpu.rs:1088 logs "Cannot recover." and performs no store.
        self.assertIn("gpu.rs:1088", self.source)
        self.assertIn("NTASI_AGX_RECOVERY_STATE_UNRECOVERABLE", self.source)

    def test_ordered_writes_are_separate_authorized_actions(self):
        self.assertIn("NTASI_AGX_RECOVERY_ACTION_CLEAR_HALTED", self.header)
        self.assertIn("NTASI_AGX_RECOVERY_ACTION_SET_RESUME", self.header)
        self.assertIn("gpu.rs:1085-1086", self.source)

    def test_halt_count_is_telemetry_not_a_verdict(self):
        self.assertIn("DELIBERATELY NOT CLAIMED", self.header)
        flat = _flatten(self.header)
        self.assertIn("recovery success is NOT gated on it", flat)
        self.assertIn("counters are telemetry, not a verdict", flat)

    def test_channel_error_does_not_run_halt_resume(self):
        flat = _flatten(self.header)
        self.assertIn("gpu.rs:1459-1524 does NOT call", flat)
        self.assertIn("two distinct recoveries", flat)


class CarveoutCoreContractTests(unittest.TestCase):
    def setUp(self):
        self.header = CARVEOUT_H.read_text()
        self.source = CARVEOUT_C.read_text()

    def test_records_that_mu_does_not_reserve_the_data_regions(self):
        flat = _flatten(self.header)
        self.assertIn("NOT AT ALL", flat)
        self.assertIn("NtasiLogGpuHandoffDataGap", flat)

    def test_records_the_live_failure_that_motivated_it(self):
        # The Mu-side crash: hw_data_a contained Mu's own live SP_EL1.
        self.assertIn("0x103db29ba10", self.header)
        self.assertIn("ESR 0x82000007", self.header)

    def test_only_reserved_is_safe(self):
        self.assertIn(
            "return verdict == NTASI_AGX_CARVEOUT_VERDICT_RESERVED;",
            self.source,
        )

    def test_empty_os_range_list_is_unverifiable_not_safe(self):
        self.assertIn("NTASI_AGX_CARVEOUT_VERDICT_UNVERIFIABLE", self.source)
        self.assertIn("is not a pass", self.source)

    def test_adjacency_is_not_treated_as_overlap(self):
        self.assertIn("Adjacency is NOT overlap", self.source)


class DriverWiringContractTests(unittest.TestCase):
    def setUp(self):
        self.device = DEVICE_C.read_text()
        self.completion = COMPLETION_C.read_text()
        self.recovery = DRIVER_RECOVERY.read_text()

    def test_carveout_gate_runs_before_any_mapping_or_power(self):
        gate = self.device.index("AgxkmdVerifyCarveoutsNotOsOwned(ranges)")
        first_map = self.device.index("devCtx->AscCpuBase = (PUCHAR)AgxkmdMapResource")
        self.assertLess(
            gate,
            first_map,
            "carveouts must be proven reserved before any resource is mapped",
        )

    def test_carveout_gate_uses_the_os_physical_range_query(self):
        self.assertIn("MmGetPhysicalMemoryRanges()", self.device)
        self.assertIn("ntasi_agx_carveout_classify(", self.device)

    def test_all_six_dram_descriptors_are_checked(self):
        for role in (
            "NTASI_AGX_RESOURCE_TTBS",
            "NTASI_AGX_RESOURCE_PAGETABLES",
            "NTASI_AGX_RESOURCE_HANDOFF",
            "NTASI_AGX_RESOURCE_HWDATA_A",
            "NTASI_AGX_RESOURCE_HWDATA_B",
            "NTASI_AGX_RESOURCE_GLOBALS",
        ):
            self.assertIn(role, self.device)
        for name in ("uat_ttbs", "hw_data_a", "hw_data_b", "globals"):
            self.assertIn(f'"{name}"', self.device)

    def test_failed_or_empty_query_is_fatal(self):
        self.assertIn(
            "MmGetPhysicalMemoryRanges failed", self.device
        )
        self.assertIn("unverifiable", self.device)

    def test_recovery_is_attempted_for_fault_and_timeout(self):
        self.assertIn("AgxkmdCompletionTryRecoverFirmware", self.completion)
        self.assertIn("AgxkmdRecoveryHaltResume", self.completion)

    def test_channel_error_recovers_exact_owner_or_fails_closed(self):
        self.assertIn("channelQueueInfoDva", self.completion)
        self.assertIn("AgxkmdCompletionTryRecoverChannel", self.completion)
        self.assertIn(
            "recoveryStatus = channelRecoveryCandidate ?", self.completion
        )
        self.assertIn(": STATUS_NOT_FOUND;", self.completion)
        self.assertIn("AgxkmdRecoveryRecoverChannel", self.completion)
        self.assertIn("NTASI_AGX_QUEUE_FAULT_RESET", self.completion)
        self.assertIn("QueueInfoDva", self.completion)

    def test_recovery_is_bounded_per_d0_cycle(self):
        self.assertIn(
            "#define AGXKMD_RECOVERY_ATTEMPT_BUDGET", self.completion
        )
        self.assertIn("RecoveryAttempts = 0", self.device)

    def test_build_time_disable_switch_mirrors_asahi(self):
        self.assertIn("AGXKMD_DISABLE_GPU_RECOVERY", self.completion)
        self.assertIn("NoGpuRecovery", self.completion)

    def test_firmware_shared_words_are_volatile(self):
        self.assertIn(
            "volatile struct ntasi_agx_initdata_fw_status *", self.recovery
        )

    def test_recovery_requires_passive_level(self):
        self.assertIn("KeGetCurrentIrql() != PASSIVE_LEVEL", self.recovery)

    def test_channel_recovery_rejects_bad_cache_and_ring_geometry(self):
        self.assertIn("sharedRecord->Backing.CacheType != MmNonCached",
                      self.recovery)
        self.assertIn("channel->message_count >", self.recovery)
        self.assertIn("channel->state_size < NTASI_AGX_CHANSTATE_WPTR",
                      self.recovery)

    def test_success_is_not_overclaimed(self):
        flat = _flatten(self.recovery)
        self.assertIn('not "the GPU is proven healthy"', flat)
        self.assertIn("must not treat success as a guarantee", flat)


class BuildRegistrationTests(unittest.TestCase):
    def test_new_sources_are_in_both_build_systems(self):
        build = BUILD_SH.read_text()
        vcx = VCXPROJ.read_text()
        for fragment in ("recovery.c", "agx_carveout.c", "agx_recovery.c"):
            self.assertIn(fragment, build, f"{fragment} missing from build-macos.sh")
            self.assertIn(fragment, vcx, f"{fragment} missing from vcxproj")

    def test_build_asserts_the_fw_status_offsets_and_store_order(self):
        build = BUILD_SH.read_text()
        # RE'd offsets are verified in the emitted machine code, not trusted
        # from a header: halt_count@0x10, halted@0x20, resume@0x30.
        self.assertIn("#0x10", build)
        self.assertIn("#0x20", build)
        self.assertIn("#0x30", build)
        self.assertIn(
            "recovery.obj stores resume (+0x30) before clearing halted (+0x20)",
            build,
        )

    def test_new_cores_are_in_the_host_test_gate(self):
        gate = HOST_TESTS.read_text()
        self.assertIn('run_suite "agx-recovery-core"', gate)
        self.assertIn('run_suite "agx-carveout-core"', gate)


class HostTestExecutionTests(unittest.TestCase):
    """Actually run the two new C suites when a compiler is available."""

    def _run(self, core):
        compiler = shutil.which("cc") or shutil.which("clang")
        if compiler is None:
            self.skipTest("no C compiler available")
        result = subprocess.run(
            ["make", "test"],
            cwd=str(CORES / core),
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            result.returncode,
            0,
            f"{core} host tests failed:\n{result.stdout}\n{result.stderr}",
        )
        return result.stdout

    def test_recovery_core_host_tests_pass(self):
        self.assertIn("passed", self._run("agx-recovery-core"))

    def test_carveout_core_host_tests_pass(self):
        self.assertIn("passed", self._run("agx-carveout-core"))

    def test_cmdstream_core_host_tests_pass(self):
        # Covers the new opcode assertions across the 13.3 boundary.
        self.assertIn("passed", self._run("agx-cmdstream-core"))


if __name__ == "__main__":
    unittest.main()
