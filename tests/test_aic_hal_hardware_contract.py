#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Source and artifact guards for hardware-only AIC HAL fixes."""

import os
import struct
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
SOURCE = REPO / "drivers/AicHal/HalExtAppleInterruptController.c"
TARGET_SOURCE = REPO / "drivers/AppleAic/aic_target.c"
NATIVE_SOURCE = REPO / "drivers/AppleAic/aic_native.c"
BUILDER = REPO / "tools/internal/driver/build-aic2-halext-macos.sh"
HARDWARE_DLL = Path(
    os.environ.get(
        "NTASI_AIC_HAL_ARTIFACT",
        REPO / "build/qemu-aic2/package/HalExtAppleInterruptController.dll",
    )
)


class FastIpiPublicationModel:
    """Host model of the HAL's class bitmap plus edge-wake contract."""

    def __init__(self):
        self.pending = 0
        self.rings = 0
        self.active = None

    def publish(self, ipi_class: int, prepare_ok: bool = True):
        if not prepare_ok:
            return False
        self.pending |= 1 << ipi_class
        self.rings += 1
        return True

    def accept(self):
        if not self.pending:
            return None
        bit = self.pending & -self.pending
        self.pending &= ~bit
        self.active = bit.bit_length() - 1
        return self.active

    def eoi(self):
        self.active = None
        if self.pending:
            self.rings += 1


def function_body(source: str, name: str, next_name: str) -> str:
    try:
        start = source.index(f"\n{name}(")
        end = source.index(f"\n{next_name}(", start)
    except ValueError:
        raise AssertionError(f"cannot isolate {name}")
    return source[start:end]


class AicHalHardwareContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = SOURCE.read_text(encoding="utf-8")
        cls.target_source = TARGET_SOURCE.read_text(encoding="utf-8")
        cls.native_source = NATIVE_SOURCE.read_text(encoding="utf-8")
        cls.builder = BUILDER.read_text(encoding="utf-8")
        cls.local_unit = function_body(
            cls.source,
            "AppleAicInitializeLocalUnit",
            "AppleAicDelayedGicInitializeLocalUnit",
        )
        cls.prepare_ipi = function_body(
            cls.source, "NtasiPrepareFastIpi", "NtasiIssuePreparedFastIpi"
        )
        cls.issue_ipi = function_body(
            cls.source, "NtasiIssuePreparedFastIpi", "NtasiQueueFastIpi"
        ).split("\nstatic NTSTATUS", 1)[0]
        cls.queue_ipi = function_body(
            cls.source, "NtasiQueueFastIpi", "NtasiPopPendingIpiClass"
        )
        cls.queue_local = function_body(
            cls.source, "NtasiQueueLocalRequest", "NtasiPopPendingLocalRequest"
        )
        cls.capture_carrier = function_body(
            cls.source,
            "NtasiCaptureCarrierLineState",
            "AppleAicCarrierSetLineState",
        )
        cls.replay_carrier = function_body(
            cls.source,
            "NtasiReplayCarrierLineStates",
            "static NTSTATUS AppleAicInitializeIoUnit",
        )
        cls.set_line = function_body(
            cls.source,
            "AppleAicSetLineState",
            "static VOID AppleAicSetPriority",
        )
        accept_start = cls.source.index("\nAppleAicAcceptAndGetSource(")
        eoi_start = cls.source.index(
            "\nstatic VOID AppleAicEndOfInterrupt(", accept_start
        )
        set_line_start = cls.source.index("\nAppleAicSetLineState(", eoi_start)
        cls.accept = cls.source[accept_start:eoi_start]
        cls.eoi = cls.source[eoi_start:set_line_start]

    def test_local_unit_id_is_compact_mpidr_not_logical_index(self):
        self.assertIn("Mpidr = _ReadStatusReg", self.local_unit)
        self.assertIn(
            "*LocalUnitId = ntasi_aic_compact_mpidr(Mpidr)",
            self.local_unit,
        )
        self.assertIn("mpidr & UINT64_C(0x00ffffff)", self.target_source)
        self.assertIn("(mpidr >> 8) & UINT64_C(0xff000000)", self.target_source)
        self.assertNotIn("*LocalUnitId = ProcessorNumber", self.local_unit)

    def test_hardware_build_is_the_default(self):
        self.assertIn(
            "enable_aic_diagnostics=${NTASI_AIC_DIAGNOSTICS:-0}",
            self.builder,
        )
        self.assertIn(
            "-DNTASI_AIC_DIAGNOSTICS=$enable_aic_diagnostics",
            self.builder,
        )
        self.assertIn(
            "enable_qemu_mmio_tracing=${NTASI_ENABLE_QEMU_MMIO_TRACING:-0}",
            self.builder,
        )
        self.assertIn(
            "enable_qemu_ipi_doorbell=${NTASI_ENABLE_QEMU_IPI_DOORBELL:-$enable_qemu_mmio_tracing}",
            self.builder,
        )
        self.assertIn(
            "-DNTASI_ENABLE_QEMU_IPI_DOORBELL=$enable_qemu_ipi_doorbell",
            self.builder,
        )
        self.assertIn(
            "enable_flat_interrupt_targeting=${NTASI_AIC_FLAT_INTERRUPT_TARGETING:-1}",
            self.builder,
        )

    def test_real_fast_ipi_is_not_controlled_by_trace_output(self):
        self.assertIn("if (NTASI_ENABLE_QEMU_IPI_DOORBELL)", self.issue_ipi)
        self.assertNotIn("NTASI_ENABLE_QEMU_MMIO_TRACING", self.issue_ipi)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 0, 0)", self.issue_ipi)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 0, 1)", self.issue_ipi)

    def test_every_ipi_publication_uses_prepared_infallible_wake(self):
        prepare = self.queue_ipi.index("NtasiPrepareFastIpi")
        publish = self.queue_ipi.index("InterlockedOr")
        issue = self.queue_ipi.index("NtasiIssuePreparedFastIpi", publish)
        self.assertLess(prepare, publish)
        self.assertLess(publish, issue)
        self.assertNotIn("if ((Previous & Bit) != 0)", self.queue_ipi)
        self.assertNotIn("NtasiTryAcquireIpiPublishLock", self.source)
        self.assertNotIn("STATUS_DEVICE_BUSY", self.queue_ipi)
        self.assertNotIn("InterlockedAnd", self.queue_ipi)
        self.assertNotIn("NTSTATUS", self.issue_ipi)
        self.assertNotIn("return STATUS_", self.issue_ipi)

        local_prepare = self.queue_local.index("NtasiPrepareFastIpi")
        local_publish = self.queue_local.index("InterlockedOr")
        local_issue = self.queue_local.index(
            "NtasiIssuePreparedFastIpi", local_publish
        )
        self.assertLess(local_prepare, local_publish)
        self.assertLess(local_publish, local_issue)
        self.assertNotIn("InterlockedAnd", self.queue_local)

    def test_failed_prepare_cannot_publish_or_erase_concurrent_work(self):
        model = FastIpiPublicationModel()
        self.assertTrue(model.publish(3))
        self.assertFalse(model.publish(3, prepare_ok=False))
        self.assertEqual(model.pending, 1 << 3)
        self.assertEqual(model.rings, 1)

    def test_duplicate_pending_class_keeps_a_new_wake_edge(self):
        model = FastIpiPublicationModel()
        model.publish(2)
        model.publish(2)
        self.assertEqual(model.pending, 1 << 2)
        self.assertEqual(model.rings, 2)

    def test_same_class_published_during_active_transaction_survives_eoi(self):
        model = FastIpiPublicationModel()
        model.publish(1)
        self.assertEqual(model.accept(), 1)
        model.publish(1)
        self.assertEqual(model.pending, 1 << 1)
        rings_before_eoi = model.rings
        model.eoi()
        self.assertEqual(model.pending, 1 << 1)
        self.assertEqual(model.rings, rings_before_eoi + 1)

    def test_aliased_carrier_lines_do_not_use_aic1_priority_gating_on_aic2(self):
        self.assertGreaterEqual(
            self.capture_carrier.count("NtasiLineStateShouldSignal"),
            2,
        )
        self.assertIn("Context->Layout.has_explicit_target", self.capture_carrier)

    def test_aic2_does_not_invent_a_cpu0_target(self):
        self.assertIn("NTASI_AIC_NO_TARGET_CPU", self.source)
        self.assertIn(
            "if (Enabled && Context->Layout.has_explicit_target)",
            self.capture_carrier,
        )
        self.assertNotIn("TargetCpu = 0;", self.capture_carrier)
        self.assertIn("TargetCpu = NTASI_AIC_NO_TARGET_CPU;", self.set_line)
        self.assertNotIn(
            "else if (Enabled && !Context->Layout.has_explicit_target)",
            self.set_line,
        )

        explicit = self.replay_carrier.index(
            "if (Context->Layout.has_explicit_target)"
        )
        self.assertNotIn("NtasiLineMaySignal", self.replay_carrier[:explicit])
        self.assertIn("NtasiLineMaySignal", self.replay_carrier[explicit:])

    def test_fast_ipi_is_active_until_controller_eoi(self):
        retry = self.accept.index("raw_event == Raw")
        local_pop = self.accept.index("NtasiPopPendingLocalRequest", retry)
        pop = self.accept.index("NtasiPopPendingIpiClass", local_pop)
        begin = self.accept.index("ntasi_aic_native_begin_ipi_event", pop)
        self.assertLess(retry, local_pop)
        self.assertLess(local_pop, pop)
        self.assertLess(pop, begin)
        self.assertIn("NTASI_AIC_EVENT_TYPE_IPI", self.eoi)
        self.assertIn("*Active = (struct ntasi_aic_native_active_event){0}", self.eoi)
        self.assertIn("NtasiFinishFastIpiTransport", self.eoi)
        self.assertIn("InterlockedCompareExchange(&Context->PendingIpiMask[Cpu]", self.eoi)
        self.assertIn(
            "InterlockedCompareExchange(&Context->PendingLocalRequestMask[Cpu]",
            self.eoi,
        )

    def test_nested_interrupts_use_a_per_cpu_lifo_token_stack(self):
        header = (
            REPO
            / "drivers/AicHal/HalExtAppleInterruptController.h"
        ).read_text(encoding="utf-8")
        self.assertIn("NTASI_AIC_MAX_ACTIVE_DEPTH 16u", header)
        self.assertIn(
            "Active[NTASI_AIC_MAX_CPUS][NTASI_AIC_MAX_ACTIVE_DEPTH]",
            header,
        )
        self.assertIn("ActiveDepth[NTASI_AIC_MAX_CPUS]", header)
        self.assertIn("Active = &Context->Active[Cpu][Depth]", self.accept)
        self.assertIn("Context->ActiveDepth[Cpu] = Depth + 1", self.accept)
        self.assertIn("Active = &Context->Active[Cpu][Depth - 1]", self.eoi)
        self.assertIn("Context->ActiveDepth[Cpu] = Depth - 1", self.eoi)

    def test_compatibility_timer_bridge_does_not_publish_aic_token(self):
        bridge_start = self.accept.index(
            "if (Result.flat_irq == NTASI_AIC_LINE_TIMER_VIRT"
        )
        bridge_end = self.accept.index(
            "A timer/PMU event can already be pending", bridge_start
        )
        bridge = self.accept[bridge_start:bridge_end]
        self.assertIn(
            "*Active = (struct ntasi_aic_native_active_event){0};", bridge
        )
        self.assertNotIn("goto AcceptLine", bridge)
        self.assertIn("return InterruptBeginLine", bridge)

    def test_classless_redundant_ipi_transport_is_retired(self):
        carrier = self.accept.index("Result.ipi_carrier")
        carrier_class = self.accept.index("IpiClass = 0", carrier)
        no_class = self.accept.index("!NtasiPopPendingIpiClass")
        commit = self.accept.index("NtasiCommitFastIpiTransport", no_class)
        spurious = self.accept.index("return InterruptBeginSpurious", commit)
        self.assertLess(carrier, carrier_class)
        self.assertLess(carrier_class, no_class)
        self.assertLess(no_class, commit)
        self.assertLess(commit, spurious)
        self.assertIn("ARM64_SYSREG(3, 5, 15, 1, 1)", self.source)
        self.assertIn("NTASI_AIC_IPI_PENDING", self.source)

    def test_processor_local_events_never_claim_hardware_eoi_stack(self):
        begin_start = self.native_source.index("ntasi_aic_native_begin_event(")
        begin_end = self.native_source.index(
            "int ntasi_aic_native_complete_event(", begin_start
        )
        begin = self.native_source[begin_start:begin_end]
        local_end = begin.index("if (type == NTASI_AIC_EVENT_TYPE_IPI)")
        local = begin[:local_end]
        self.assertIn("result->kind = NTASI_AIC_NATIVE_BEGIN_LINE", local)
        self.assertNotIn("active->valid = true", local)
        self.assertNotIn("raw_event = raw_event", local)

    def test_controller_eoi_rejects_local_tokens_before_stack_access(self):
        local_prefix = self.eoi[: self.eoi.index("Cpu = NtasiCurrentProcessor")]
        self.assertIn("((RawEvent >> 16) & UINT32_C(0xff)) == 0", local_prefix)
        self.assertIn("return;", local_prefix)
        self.assertNotIn("NtasiFinishFastIpiTransport", local_prefix)

    def test_forward_queue_has_exact_generation_ownership(self):
        self.assertIn("NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK", self.source)
        self.assertIn("NtasiTryAcquireForwardProducerLock", self.source)
        self.assertIn("Entry->RawEvent == RawEvent", self.source)
        self.assertIn(
            "NtasiReclaimForwardedLine(ForwardCpu, ForwardSlot, Raw,",
            self.accept,
        )
        self.assertIn("ForwardGeneration", self.accept)
        self.assertIn("ForwardDuplicate", self.accept)
        self.assertIn("dispatch the duplicate locally", self.accept)

    def test_fast_ipi_commit_is_raw_token_and_type_aware(self):
        commit_start = self.source.rindex(
            "static BOOLEAN NtasiCommitFastIpiTransport"
        )
        commit_end = self.source.index(
            "static BOOLEAN NtasiFinishFastIpiTransport", commit_start
        )
        commit = self.source[commit_start:commit_end]
        self.assertIn("NTASI_AIC_EVENT_TYPE_IPI", commit)
        self.assertIn("NtasiIpiTransportControlRaw(Control) != RawEvent", commit)
        self.assertIn("InterlockedCompareExchange64", commit)
        self.assertIn("NTASI_AIC_IPI_TRANSPORT_COMMITTED", commit)

    def test_native_aic_transaction_diagnostics_are_silent_and_token_aware(self):
        self.assertIn("gNtasiAicEoiMismatchCount", self.source)
        self.assertIn("gNtasiAicEoiLastExpectedRaw", self.source)
        self.assertIn("gNtasiAicIpiReplayCount", self.source)
        self.assertIn("NTASI_AIC_DIAG_INC(gNtasiAicEoiCount)", self.eoi)
        self.assertIn(
            "NTASI_AIC_DIAG_INC(gNtasiAicEoiMismatchCount)", self.eoi
        )
        self.assertNotIn("printf(", self.accept)
        self.assertNotIn("DbgPrint", self.accept)
        self.assertNotIn("__debugbreak", self.accept)

    def test_built_default_artifact_contains_fast_ipi_msrs(self):
        if not HARDWARE_DLL.exists():
            self.skipTest("default HAL artifact is absent")
        data = HARDWARE_DLL.read_bytes()
        words = struct.unpack(
            f"<{len(data) // 4}I", data[: len(data) // 4 * 4]
        )
        for opcode in (0xD51DF000, 0xD51DF020, 0xD51DF120):
            with self.subTest(opcode=hex(opcode)):
                self.assertGreater(
                    sum((word & ~0x1F) == opcode for word in words), 0
                )


if __name__ == "__main__":
    unittest.main()
