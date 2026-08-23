# Copyright (c) 2026 Aurora Silicon

import unittest
from types import SimpleNamespace
from unittest.mock import Mock

from auroradbg.hv_control import HVControlAdapter, _Command, _FaultScope


class FaultScopeTests(unittest.TestCase):
    def test_expired_queued_command_is_discarded_before_execution(self):
        hv = SimpleNamespace(
            shell_locals={}, run_shell=lambda: None, xfer_dev=None,
        )
        adapter = HVControlAdapter(hv, "/tmp/test-auroradbg-hv.sock")
        adapter._execute = Mock()
        expired = _Command({"id": "expired", "method": "eval"})
        expired.cancelled.set()
        resume = _Command({"id": "resume", "method": "continue"})
        adapter.queue.put(expired)
        adapter.queue.put(resume)

        adapter.run_shell()

        self.assertTrue(expired.done.is_set())
        self.assertEqual(
            expired.response["error"]["code"], "CancelledError",
        )
        adapter._execute.assert_not_called()
        self.assertTrue(resume.started.is_set())

    def test_compact_storage_object_is_a_first_class_scope(self):
        storage = object()
        hv = SimpleNamespace(
            p=object(),
            u=object(),
            iface=object(),
            shell_locals={"auroradbg_storage": storage},
            run_shell=lambda: None,
            xfer_dev=None,
        )

        scopes = HVControlAdapter(hv, "/tmp/test-auroradbg-hv.sock").scopes()

        self.assertIs(scopes["storage"], storage)

    def test_status_advertises_debug_capabilities_without_pausing(self):
        hv = SimpleNamespace(
            ctx=None,
            exc_reason=None,
            exc_code=None,
            is_fault=False,
            shell_locals={"win_push": lambda: None, "not_public": lambda: None},
            run_shell=lambda: None,
            xfer_dev=None,
        )
        adapter = HVControlAdapter(hv, "/tmp/test-auroradbg-hv.sock")

        result = adapter.status()["result"]

        self.assertEqual(result["capabilities"]["debug"], ["win_push"])
        self.assertEqual(result["state"], "running")

    def hypervisor(self, *, reset=True, code=0x7B):
        registers = [0] * 31
        registers[0] = 0x84000009 if reset else 0
        registers[21] = code
        ctx = SimpleNamespace(
            cpu_id=1,
            regs=registers,
            elr=0xFFFFF80171C261D8,
            elr_phys=0x100434261D8,
            far=0xFFFFF7C1C0005000,
            far_phys=0,
            spsr=SimpleNamespace(value=0x600000C4),
            esr=SimpleNamespace(value=0x5E000000),
            sp=[0, 0xFFFFC78423607F50, 0, 0],
            sp_phys=0x103D423BF50,
        )
        hv = Mock()
        hv.ctx = ctx
        hv.exc_reason = "EXCEPTION_LOWER"
        hv.exc_code = "SYNC"
        hv.is_fault = True
        return hv

    def test_snapshot_is_symbol_free_and_machine_readable(self):
        result = _FaultScope(self.hypervisor()).snapshot()

        self.assertEqual(result["cpu"], 1)
        self.assertEqual(result["registers"]["x21"], 0x7B)
        self.assertEqual(result["esr"], 0x5E000000)

    def test_psci_reset_x21_is_only_a_suspected_bugcheck(self):
        result = _FaultScope(self.hypervisor()).bugcheck_hint()

        self.assertEqual(result["classification"], "suspected-bugcheck")
        self.assertEqual(result["code"], 0x7B)
        self.assertEqual(result["name"], "INACCESSIBLE_BOOT_DEVICE")
        self.assertIn("not nt!KiBugCheckData", result["provenance"])

    def test_non_reset_stop_is_not_classified_from_x21(self):
        result = _FaultScope(self.hypervisor(reset=False)).bugcheck_hint()

        self.assertEqual(result["classification"], "not-classified")
        self.assertIsNone(result["code"])


if __name__ == "__main__":
    unittest.main()
