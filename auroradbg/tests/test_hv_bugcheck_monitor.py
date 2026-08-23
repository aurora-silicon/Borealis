# Copyright (c) 2026 Aurora Silicon

import json
import inspect
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from auroradbg.service import AuroraService, _classify_hv_bugcheck_sample


def _cpu(cpu_id, *symbols, pc=None, registers=None):
    return {
        "cpu": cpu_id,
        "pc": pc if pc is not None else 0xFFFF0000 + cpu_id,
        "pc_symbol": symbols[0],
        "registers": registers or {},
        "backtrace": [
            {"address": 0xFFFF1000 + index, "symbol": symbol}
            for index, symbol in enumerate(symbols)
        ],
    }


class HvBugcheckClassifierTests(unittest.TestCase):
    def test_background_monitor_never_interrupts_unreachable_guest(self):
        source = inspect.getsource(AuroraService._monitor_hv_bugchecks)
        self.assertNotIn("_check_hv_bugcheck_once", source)
        self.assertNotIn("win_cpu_states", source)
        self.assertIn("unreachable-passive", source)

    def ipi_watchdog_dump_failure_sample(self):
        return {
            "cpus": [
                _cpu(
                    0,
                    "nt!PpmUnlockProcessors+0xc0",
                    "nt!PpmIdleExecuteTransition+0x8cc",
                    registers={"x21": 0x80000011},
                    pc=0x1DB000,
                ),
                _cpu(
                    3,
                    "nt!xHalHaltSystem",
                    "nt!KeBugCheck2+0xbc8",
                    "nt!KeBugCheckEx+0x10",
                    "dump_storport.sys+0x32c8",
                    "dump_AppleNvme.sys+0x16c0",
                    "crashdmp.sys+0x21dc",
                    "nt!IoWriteCrashDump+0x4a8",
                    "nt!IoRetryAsMiniDump+0xd4",
                    "nt!KeBugCheck2+0xba8",
                    registers={"x21": 0x2C},
                    pc=0x2C003,
                ),
                _cpu(1, "nt!KiCheckStall+0xa4", registers={"x21": 1}),
                _cpu(2, "nt!KiCheckStall+0xa4", registers={"x21": 1}),
            ]
        }

    def system_service_exception_sample(self):
        return {
            "cpus": [
                _cpu(
                    1,
                    "nt!KiKernelExceptionHandler+0x18",
                    "nt!RtlRaiseStatus+0x34",
                    "nt!RtlUnwindEx+0x118",
                    "nt!__C_specific_handler+0xac",
                    "nt!RtlDispatchException+0x1a0",
                    pc=0x3B001,
                ),
                _cpu(
                    2,
                    "nt!KiSystemServiceException+0xdc",
                    "nt!KiSystemServiceExit+0x20",
                    pc=0x3B002,
                ),
                _cpu(0, "nt!KiCheckStall+0xa4", registers={"x21": 1}),
                _cpu(3, "nt!KiCheckStall+0xa4", registers={"x21": 1}),
            ]
        }

    def test_recursing_system_service_exception_is_bugcheck_3b(self):
        verdict = _classify_hv_bugcheck_sample(
            self.system_service_exception_sample()
        )

        self.assertEqual(verdict["code"], 0x3B)
        self.assertEqual(verdict["name"], "SYSTEM_SERVICE_EXCEPTION")
        self.assertEqual(
            verdict["signature"],
            "system-service-exception-multicpu-halt",
        )
        self.assertEqual(verdict["primary_cpu"], 1)
        self.assertEqual(verdict["system_service_cpus"], [2])
        self.assertEqual(verdict["exception_dispatch_cpus"], [1])
        self.assertEqual(verdict["frozen_cpus"], [0, 3])
        self.assertEqual(verdict["freeze_token_register"], "x21=1")
        self.assertEqual(verdict["confidence"], "corroborated")

    def test_single_live_system_service_exception_does_not_match(self):
        sample = self.system_service_exception_sample()
        sample["cpus"][3] = _cpu(3, "nt!KiIdleLoop+0x44")

        self.assertIsNone(_classify_hv_bugcheck_sample(sample))

    def test_dispatch_without_system_service_frame_does_not_match(self):
        sample = self.system_service_exception_sample()
        sample["cpus"][1] = _cpu(2, "nt!KiExceptionDispatch+0x80")

        self.assertIsNone(_classify_hv_bugcheck_sample(sample))

    def test_stalled_cpu_without_freeze_token_does_not_match(self):
        sample = self.system_service_exception_sample()
        sample["cpus"][3]["registers"]["x21"] = 0

        self.assertIsNone(_classify_hv_bugcheck_sample(sample))

    def test_existing_xhal_halt_signature_still_decodes_x21(self):
        sample = {
            "cpus": [
                _cpu(
                    0,
                    "nt!xHalHaltSystem",
                    "nt!KeBugCheck2+0xbc8",
                    registers={"x21": 0x101},
                ),
                _cpu(1, "nt!KiCheckStall+0xa4", registers={"x21": 1}),
            ]
        }

        verdict = _classify_hv_bugcheck_sample(sample)
        self.assertEqual(verdict["code"], 0x101)
        self.assertEqual(verdict["name"], "CLOCK_WATCHDOG_TIMEOUT")
        self.assertEqual(verdict["register"], "x21")

    def test_direct_ipi_watchdog_x21_is_named_without_inference(self):
        sample = {
            "cpus": [
                _cpu(
                    3,
                    "nt!xHalHaltSystem",
                    "nt!KeBugCheck2+0xbc8",
                    registers={"x21": 0x1DB},
                ),
                _cpu(1, "nt!KiCheckStall+0xa4", registers={"x21": 1}),
            ]
        }

        verdict = _classify_hv_bugcheck_sample(sample)
        self.assertEqual(verdict["code"], 0x1DB)
        self.assertEqual(verdict["name"], "IPI_WATCHDOG_TIMEOUT")
        self.assertNotIn("secondary_bugcheck", verdict)

    def test_ipi_watchdog_survives_secondary_dump_bugcheck(self):
        verdict = _classify_hv_bugcheck_sample(
            self.ipi_watchdog_dump_failure_sample()
        )

        self.assertEqual(verdict["code"], 0x1DB)
        self.assertEqual(verdict["name"], "IPI_WATCHDOG_TIMEOUT")
        self.assertEqual(
            verdict["signature"], "ipi-watchdog-nested-dump-failure"
        )
        self.assertEqual(verdict["primary_cpu"], 0)
        self.assertEqual(verdict["ipi_unlock_stall_cpus"], [0])
        self.assertEqual(verdict["frozen_cpus"], [1, 2])
        self.assertEqual(verdict["secondary_bugcheck"]["code"], 0x2C)
        self.assertEqual(
            verdict["secondary_bugcheck"]["name"], "PORT_DRIVER_INTERNAL"
        )

    def test_plain_port_driver_bugcheck_is_not_relabelled_ipi_watchdog(self):
        sample = self.ipi_watchdog_dump_failure_sample()
        sample["cpus"][0] = _cpu(0, "nt!KiIdleLoop+0xa4")

        verdict = _classify_hv_bugcheck_sample(sample)
        self.assertEqual(verdict["code"], 0x2C)
        self.assertEqual(verdict["name"], "PORT_DRIVER_INTERNAL")
        self.assertNotIn("secondary_bugcheck", verdict)

    def test_ipi_watchdog_requires_complete_apple_nvme_dump_stack(self):
        sample = self.ipi_watchdog_dump_failure_sample()
        sample["cpus"][1]["backtrace"] = [
            frame for frame in sample["cpus"][1]["backtrace"]
            if "AppleNvme" not in frame["symbol"]
        ]

        verdict = _classify_hv_bugcheck_sample(sample)
        self.assertEqual(verdict["code"], 0x2C)

    def test_ipi_watchdog_detection_persists_original_and_secondary_codes(self):
        sample = self.ipi_watchdog_dump_failure_sample()
        with tempfile.TemporaryDirectory() as temp_dir:
            service = AuroraService.__new__(AuroraService)
            service.config = SimpleNamespace(state_dir=Path(temp_dir))
            service.hv = Mock()
            service.hv.status.return_value = {"state": "running"}
            service._transient_hv_call = Mock(return_value={"value": sample})
            service.boot = Mock()
            service.boot.status.return_value = {"pid": 4242}
            service.events = Mock()
            service._hv_monitor_lock = threading.Lock()
            service._hv_monitor_status = {}
            service._hv_monitor_fingerprint = None

            with patch("auroradbg.service.time.time", return_value=5678.5):
                verdict = service._check_hv_bugcheck_once()

            evidence = json.loads(
                Path(verdict["path"]).read_text(encoding="utf-8")
            )
            self.assertEqual(evidence["verdict"]["code"], 0x1DB)
            self.assertEqual(
                evidence["verdict"]["secondary_bugcheck"]["code"], 0x2C
            )
            self.assertEqual(evidence["cpu_sample"], sample)
            service.boot.mark_hv_bugcheck.assert_called_once_with(verdict)
            service._transient_hv_call.assert_called_once_with(
                service.hv.call,
                "debug",
                "win_cpu_states",
                [True, 16],
                {},
                timeout=20,
            )

    def test_detection_persists_sample_and_updates_boot_outcome(self):
        sample = self.system_service_exception_sample()
        with tempfile.TemporaryDirectory() as temp_dir:
            service = AuroraService.__new__(AuroraService)
            service.config = SimpleNamespace(state_dir=Path(temp_dir))
            service.hv = Mock()
            service.hv.status.return_value = {"state": "running"}
            service._transient_hv_call = Mock(return_value={"value": sample})
            service.boot = Mock()
            service.boot.status.return_value = {"pid": 31337}
            service.events = Mock()
            service._hv_monitor_lock = threading.Lock()
            service._hv_monitor_status = {}
            service._hv_monitor_fingerprint = None

            with patch("auroradbg.service.time.time", return_value=1234.5):
                verdict = service._check_hv_bugcheck_once()

            evidence_path = Path(verdict["path"])
            self.assertTrue(evidence_path.is_file())
            evidence = json.loads(evidence_path.read_text(encoding="utf-8"))
            self.assertEqual(evidence["verdict"]["code"], 0x3B)
            self.assertEqual(evidence["cpu_sample"], sample)
            self.assertEqual(verdict["boot_pid"], 31337)
            service.boot.mark_hv_bugcheck.assert_called_once_with(verdict)
            service.events.publish.assert_called_once_with(
                "hv.bugcheck.detected", verdict, level="error"
            )
            self.assertEqual(
                service._hv_monitor_status["last_detection"]["code"], 0x3B
            )


if __name__ == "__main__":
    unittest.main()
