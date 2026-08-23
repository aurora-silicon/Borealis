# Copyright (c) 2026 Aurora Silicon

import threading
import unittest
from dataclasses import FrozenInstanceError, replace
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from auroradbg.boot import BootManager, BootRun, BootStartSpec
from auroradbg.config import Config
from auroradbg.service import AuroraService


class BootChainloadRetryTests(unittest.TestCase):
    @staticmethod
    def spec() -> BootStartSpec:
        return BootStartSpec(
            configuration="internal-storage",
            usb3_right=True,
            usb3_left=False,
            usb4_left=False,
            gpu_initdata=True,
            m1n1_artifacts=Path("/sealed/m1n1"),
            mu_artifacts=Path("/sealed/mu"),
            winpe_image=Path("/sealed/winpe.img"),
            winpe_image_sha256="abc123",
            command=("/sealed/launch-windows.sh", "--gpu-initdata"),
            environment=(("AURORADBG_GPU_INITDATA", "1"),),
        )

    @staticmethod
    def manager(callback=None) -> BootManager:
        if callback is None:
            callback = Mock()
        manager = BootManager(
            Config.defaults(), Mock(), Mock(), events=Mock(),
            on_chainload_transport_failure=callback,
        )
        manager.run = BootRun(
            "internal-storage", 101, 1.0, Path("/tmp/attempt1.log")
        )
        manager.run.milestones.add("m1n1")
        manager._start_spec = BootChainloadRetryTests.spec()
        manager._process = SimpleNamespace(pid=101, poll=lambda: 1)
        return manager

    def test_start_spec_is_immutable_and_records_every_exact_option(self):
        spec = self.spec()

        with self.assertRaises(FrozenInstanceError):
            spec.configuration = "different"

        self.assertEqual(spec.public(), {
            "configuration": "internal-storage",
            "usb3_right": True,
            "usb3_left": False,
            "usb4_left": False,
            "gpu_initdata": True,
            "m1n1_artifacts": "/sealed/m1n1",
            "mu_artifacts": "/sealed/mu",
            "winpe_image": "/sealed/winpe.img",
            "winpe_image_sha256": "abc123",
        })

    def test_exact_duplicate_active_start_is_an_immediate_status_read(self):
        manager = self.manager()
        manager._process = SimpleNamespace(pid=101, poll=lambda: None)
        manager._resolve_start_spec = Mock(return_value=self.spec())

        result = manager.matching_active_start("internal-storage")

        self.assertTrue(result["accepted"])
        self.assertTrue(result["idempotent"])
        self.assertEqual(result["pid"], 101)

    def test_exact_duplicate_pending_validation_does_not_wait_on_hash(self):
        manager = self.manager()
        manager._process = None
        manager.run = None
        manager._pending_spec = self.spec()
        manager._pending_started_at = 123.0
        manager._resolve_start_spec = Mock(return_value=self.spec())

        result = manager.matching_active_start("internal-storage")

        self.assertEqual(result["state"], "validating")
        self.assertTrue(result["idempotent"])
        self.assertEqual(result["started_at"], 123.0)

    def test_pre_mu_transport_exit_enters_recovery_and_wait_spans_it(self):
        callback_seen = threading.Event()
        callback_status = []

        def callback(_root_pid, _spec, status):
            callback_status.append(status)
            callback_seen.set()

        manager = self.manager(callback)
        process = SimpleNamespace(pid=101)
        started = manager._begin_chainload_transport_retry(
            process, 1,
            "Chainload failed twice after the confirmed USB cycle", self.spec(),
        )

        self.assertTrue(started)
        self.assertTrue(callback_seen.wait(1))
        self.assertEqual(manager.run.state, "recovering")
        self.assertIsNone(manager.run.outcome)
        self.assertEqual(manager.run.returncode, 1)

        completed = threading.Event()
        result = []

        def waiter():
            result.append(manager.wait(1))
            completed.set()

        thread = threading.Thread(target=waiter)
        thread.start()
        self.assertFalse(completed.wait(0.05))
        manager.mark_windows("ready after retry")
        self.assertTrue(completed.wait(1))
        thread.join(1)
        self.assertEqual(result[0]["outcome"], "windows")
        self.assertEqual(callback_status[0]["state"], "recovering")

    def test_retry_classification_is_pre_mu_nonzero_and_bounded(self):
        marker = "Chainload failed twice after the confirmed USB cycle"
        process = SimpleNamespace(pid=101)

        manager = self.manager()
        self.assertFalse(manager._begin_chainload_transport_retry(
            process, 0, marker, self.spec()
        ))

        manager = self.manager()
        manager.run.milestones.add("mu")
        self.assertFalse(manager._begin_chainload_transport_retry(
            process, 1, marker, self.spec()
        ))

        manager = self.manager()
        manager.run.attempt = 2
        self.assertTrue(manager._begin_chainload_transport_retry(
            process, 1, marker, self.spec()
        ))
        self.assertEqual(manager.run.detail["retry_attempt"], 3)
        self.assertEqual(manager.run.detail["max_attempts"], 3)

        manager = self.manager()
        manager.run.attempt = 3
        self.assertFalse(manager._begin_chainload_transport_retry(
            process, 1, marker, self.spec()
        ))

        manager = self.manager()
        self.assertFalse(manager._begin_chainload_transport_retry(
            process, 1, "unrelated launcher failure", self.spec()
        ))

    def test_retry_reuses_only_the_identical_pinned_spec(self):
        manager = self.manager()
        manager.run.state = "recovering"
        manager._spawn_locked = Mock(return_value={"state": "launching"})

        with patch("auroradbg.boot.external_proxy_owners", return_value=[]):
            result = manager.retry_chainload_transport(101, self.spec())

        self.assertEqual(result, {"state": "launching"})
        manager._spawn_locked.assert_called_once_with(self.spec(), attempt=2)

        manager._spawn_locked.reset_mock()
        with patch("auroradbg.boot.external_proxy_owners", return_value=[]):
            with self.assertRaisesRegex(RuntimeError, "start spec changed"):
                manager.retry_chainload_transport(
                    101, replace(self.spec(), usb3_left=True)
                )
        manager._spawn_locked.assert_not_called()

        manager.run.attempt = 3
        with self.assertRaisesRegex(RuntimeError, "already consumed"):
            manager.retry_chainload_transport(101, self.spec())

    def test_second_recovery_reuses_root_run_and_launches_attempt_three(self):
        manager = self.manager()
        manager.run.state = "recovering"
        manager.run.attempt = 2
        manager.run.pid = 202
        manager._process = SimpleNamespace(pid=202, poll=lambda: 1)
        manager._spawn_locked = Mock(return_value={
            "state": "launching", "root_pid": 101, "attempt": 3,
        })

        with patch("auroradbg.boot.external_proxy_owners", return_value=[]):
            result = manager.retry_chainload_transport(101, self.spec())

        self.assertEqual(result["root_pid"], 101)
        self.assertEqual(result["attempt"], 3)
        manager._spawn_locked.assert_called_once_with(self.spec(), attempt=3)

    def test_service_recovery_uses_managed_proxy_then_relaunches(self):
        service = AuroraService.__new__(AuroraService)
        service.events = Mock()
        service.boot = Mock()
        service.boot.retry_chainload_transport.return_value = {
            "state": "launching", "attempt": 2,
        }
        service._ensure_resident_proxy_for_boot = Mock()
        failed = {"state": "recovering", "attempt": 1}

        service._recover_chainload_transport_failure(101, self.spec(), failed)

        service._ensure_resident_proxy_for_boot.assert_called_once_with()
        service.boot.retry_chainload_transport.assert_called_once_with(
            101, self.spec()
        )
        service.boot.fail_chainload_transport_retry.assert_not_called()
        service.events.publish.assert_called_once()
        self.assertEqual(
            service.events.publish.call_args.args[0], "boot.retry.completed"
        )

    def test_service_recovery_failure_becomes_terminal(self):
        service = AuroraService.__new__(AuroraService)
        service.events = Mock()
        service.boot = Mock()
        service.boot.fail_chainload_transport_retry.return_value = {
            "state": "finished", "outcome": "launcher-exited",
        }
        service._ensure_resident_proxy_for_boot = Mock(
            side_effect=RuntimeError("proxy did not recover")
        )

        service._recover_chainload_transport_failure(
            101, self.spec(), {"state": "recovering"}
        )

        service.boot.retry_chainload_transport.assert_not_called()
        service.boot.fail_chainload_transport_retry.assert_called_once_with(
            101, "RuntimeError: proxy did not recover"
        )
        self.assertEqual(
            service.events.publish.call_args.args[0], "boot.retry.failed"
        )


if __name__ == "__main__":
    unittest.main()
