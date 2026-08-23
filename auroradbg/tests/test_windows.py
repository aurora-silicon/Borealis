# Copyright (c) 2026 Aurora Silicon

import hashlib
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock

from auroradbg.windows import WindowsFacade
from auroradbg.ssh_transport import SshUnavailable


class FakeHV:
    def __init__(self, size, *, win_push=True):
        self.size = size
        self.win_push = win_push
        self.socket_path = Path("/tmp/fake-managed-hv")
        self.calls = []
        self.continues = 0

    def status(self):
        return {
            "state": "running",
            "capabilities": {
                "debug": ["win_push"] if self.win_push else [],
            },
        }

    def call(self, scope, method, args, kwargs=None, timeout=0):
        self.calls.append((scope, method, args, kwargs or {}, timeout))
        return {"value": self.size, "output": f"win_push: wrote {self.size} bytes"}

    def methods(self):
        return {
            "value": {
                "debug": [
                    {"name": "win_pnp", "signature": "(pattern=None, limit=50)"}
                ],
                "fault": [],
                "storage": [],
            }
        }

    def continue_guest(self):
        self.continues += 1
        return {"state": "running"}


class FakeSerial:
    def __init__(self, size, digest):
        self.size = size
        self.digest = digest
        self.commands = []

    @staticmethod
    def _ps_quote(value):
        return "'" + value.replace("'", "''") + "'"

    def call(self, verb, payload="", **_kwargs):
        self.commands.append((verb, payload))
        if verb == "INFO":
            return "VERSION=aurora-test PROTOCOL=REQ-RSP-1 BOUNDED=1"
        if " alloc " in payload:
            return f"VA=12340000 PID=77 SIZE={self.size}"
        if " save " in payload:
            return f"SAVED C:\\stage\\driver.sys {self.size} {self.digest}"
        if verb == "PING":
            return "PONG"
        raise AssertionError(f"unexpected serial request: {verb} {payload}")


class WindowsTransferTests(unittest.TestCase):
    def test_agent_update_is_single_attempt_and_waits_for_new_ready(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "aurora-agent.ps1"
            source.write_text("Write-Host 'replacement'\n", encoding="utf-8")
            serial = Mock()
            serial.agent_generation = 7
            serial.call.side_effect = [
                ("VERSION=old PROTOCOL=REQ-RSP-1 BOUNDED=1 UPDATE=1 "
                 r"PATH=C:\AuroraSilicon\serial\aurora-agent.ps1"),
                "UPDATED SHA256=abc",
                "VERSION=new PROTOCOL=REQ-RSP-1 BOUNDED=1",
            ]
            serial.wait_for_new_agent.return_value = "AGENT READY version=new pid=2"

            result = WindowsFacade(FakeHV(0), serial).update_agent(source)

            self.assertEqual(result["version"], "new")
            self.assertEqual(result["banner"], "AGENT READY version=new pid=2")
            update = serial.call.call_args_list[1]
            self.assertEqual(update.args[0], "UPDATE")
            self.assertIn(r"C:\AuroraSilicon\serial\aurora-agent.ps1.next", update.args[1])
            self.assertIn(result["sha256"], update.args[1])
            self.assertEqual(update.kwargs["attempts"], 1)
            serial.push.assert_called_once()
            serial.wait_for_new_agent.assert_called_once_with(7, 90)

    def test_agent_update_uses_legacy_supervisor_path_when_agent_does_not_advertise_one(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "aurora-agent.ps1"
            source.write_text("Write-Host 'replacement'\n", encoding="utf-8")
            serial = Mock()
            serial.agent_generation = 3
            serial.call.side_effect = [
                "VERSION=old PROTOCOL=REQ-RSP-1 BOUNDED=1 UPDATE=1",
                "UPDATED SHA256=abc",
                "VERSION=new PROTOCOL=REQ-RSP-1 BOUNDED=1",
            ]
            serial.wait_for_new_agent.return_value = "AGENT READY version=new pid=2"

            WindowsFacade(FakeHV(0), serial).update_agent(source)

            update = serial.call.call_args_list[1]
            self.assertIn(r"C:\AuroraSilicon\serial\aurora-agent.ps1.next", update.args[1])

    def test_diagnostic_catalog_reports_live_preload_availability(self):
        diagnostics = WindowsFacade(FakeHV(0), Mock()).diagnostics()

        self.assertTrue(diagnostics["pnp"]["available"])
        self.assertEqual(
            diagnostics["pnp"]["signature"], "(pattern=None, limit=50)"
        )
        self.assertFalse(diagnostics["modules"]["available"])

    def test_powershell_captures_write_host_and_all_other_streams(self):
        serial = Mock()
        serial.call.return_value = "Hi\r\n"
        result = WindowsFacade(FakeHV(0), serial).powershell('Write-Host "Hi"')

        self.assertEqual(result, {"output": "Hi\r\n", "transport": "serial"})
        serial.call.assert_called_once_with(
            "PS", '& {\nWrite-Host "Hi"\n} *>&1', wait=60, idle=15
        )

    def test_slow_powershell_uses_explicit_bounded_long_verb(self):
        serial = Mock()
        serial.call.return_value = "done\r\n"

        WindowsFacade(FakeHV(0), serial).powershell("Get-WinEvent", slow=True)

        serial.call.assert_called_once_with(
            "PSL", "& {\nGet-WinEvent\n} *>&1", wait=300, idle=300
        )

    def test_bluetooth_diagnostic_is_read_only_bounded_and_structured(self):
        serial = Mock()
        serial.call.return_value = (
            '{"schema":1,"read_only":true,"devices":[],"system_events":[]}'
        )

        result = WindowsFacade(FakeHV(0), serial).bluetooth_diagnostics()

        self.assertEqual(result["diagnostic"], "bluetooth")
        self.assertTrue(result["value"]["read_only"])
        request = serial.call.call_args
        self.assertEqual(request.args[0], "PSL")
        self.assertIn("Win32_PnPEntity", request.args[1])
        self.assertIn("Win32_PnPSignedDriver", request.args[1])
        self.assertIn("BTHMINI", request.args[1])
        self.assertIn("SystemSettings", request.args[1])
        self.assertNotIn("Set-Item", request.args[1])
        self.assertNotIn("Restart-", request.args[1])
        self.assertEqual(request.kwargs, {"wait": 300, "idle": 300})

    def test_bluetooth_diagnostic_preserves_non_json_agent_output(self):
        serial = Mock()
        serial.call.return_value = "PowerShell unavailable\r\n"

        result = WindowsFacade(FakeHV(0), serial).bluetooth_diagnostics()

        self.assertEqual(result["output"], "PowerShell unavailable\r\n")
        self.assertNotIn("value", result)

    def test_shutdown_requests_a_non_hybrid_full_shutdown(self):
        serial = Mock()
        serial.call.return_value = "EXIT=0\n"

        result = WindowsFacade(FakeHV(0), serial).shutdown()

        self.assertEqual(result["requested"], "full-shutdown")
        serial.call.assert_called_once_with(
            "RUN", "shutdown.exe /s /f /t 0", wait=60, idle=15
        )

    def test_shutdown_rejection_never_claims_a_request_was_submitted(self):
        serial = Mock()
        serial.call.return_value = "EXIT=1\nUsage: shutdown.exe ...\r\n"

        with self.assertRaisesRegex(RuntimeError, "rejected.*exit 1"):
            WindowsFacade(FakeHV(0), serial).shutdown()

    def test_shutdown_without_exit_status_is_unconfirmed(self):
        serial = Mock()
        serial.call.return_value = ""

        with self.assertRaisesRegex(RuntimeError, "unconfirmed"):
            WindowsFacade(FakeHV(0), serial).shutdown()

    def test_command_has_a_bounded_guest_execution_deadline(self):
        serial = Mock()
        serial.call.return_value = "EXIT=0\n"

        WindowsFacade(FakeHV(0), serial).command("where.exe cmd")

        serial.call.assert_called_once_with(
            "RUN", "where.exe cmd", wait=90, idle=15
        )

    def test_proxy_push_uses_programmatic_hv_call_and_resumes_once(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "driver.sys"
            source.write_bytes(b"apple-silicon-driver" * 400)
            digest = hashlib.sha256(source.read_bytes()).hexdigest()
            hv = FakeHV(source.stat().st_size)
            serial = FakeSerial(source.stat().st_size, digest)

            result = WindowsFacade(hv, serial).push(
                source, r"C:\stage\driver.sys", transport="proxy"
            )

            self.assertEqual(result["transport"], "proxy")
            self.assertEqual(result["sha256"], digest)
            self.assertEqual(hv.continues, 1)
            scope, method, args, _kwargs, _timeout = hv.calls[0]
            self.assertEqual((scope, method), ("debug", "win_push"))
            self.assertEqual(args[0:2], [0x12340000, source.stat().st_size])
            self.assertEqual(args[2], str(source.resolve()))
            self.assertEqual(args[3], 77)
            self.assertEqual(serial.commands[0][0], "INFO")
            self.assertEqual(serial.commands[1][0], "PSL")
            self.assertEqual(serial.commands[-1][0], "PSL")

    def test_proxy_push_rejects_unbounded_agent_before_allocating(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "driver.sys"
            source.write_bytes(b"driver")
            serial = Mock()
            serial.call.return_value = (
                "VERSION=aurora-2026.08.02.1 PROTOCOL=REQ-RSP-1"
            )

            with self.assertRaisesRegex(RuntimeError, "bounded Aurora"):
                WindowsFacade(FakeHV(source.stat().st_size), serial).push(
                    source, r"C:\stage\driver.sys", transport="proxy"
                )

            serial.call.assert_called_once_with(
                "INFO", wait=5, idle=3, attempts=1
            )

    def test_auto_push_falls_back_to_serial_without_dpush_capability(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "driver.sys"
            source.write_bytes(b"driver")
            serial = Mock()
            serial.push.return_value = {
                "transport": "serial",
                "bytes": source.stat().st_size,
            }

            result = WindowsFacade(FakeHV(0, win_push=False), serial).push(
                source, r"C:\stage\driver.sys", transport="auto"
            )

            self.assertEqual(result["transport"], "serial")
            serial.push.assert_called_once_with(
                source.resolve(), r"C:\stage\driver.sys"
            )

    def test_explicit_proxy_fails_before_guest_allocation_when_unavailable(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "driver.sys"
            source.write_bytes(b"driver")
            serial = Mock()

            with self.assertRaisesRegex(RuntimeError, "dpush/proxy is unavailable"):
                WindowsFacade(FakeHV(0, win_push=False), serial).push(
                    source, r"C:\stage\driver.sys", transport="proxy"
                )

            serial.call.assert_not_called()

    def test_pull_never_overwrites_local_evidence(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "evidence.bin"
            target.write_bytes(b"keep")
            facade = WindowsFacade(FakeHV(0), FakeSerial(0, "0" * 64))
            with self.assertRaises(FileExistsError):
                facade.pull(r"C:\bugcheck.bin", target, transport="serial")


def _ssh(available=True):
    ssh = Mock()
    ssh.available.return_value = available
    return ssh


class TransportSelection(unittest.TestCase):
    """SSH is preferred when it is up, but it is never required.

    The guest has no network until late in boot, and on this target the
    network drivers are themselves under development, so every one of these
    paths has to survive SSH simply not being there.
    """

    def test_auto_prefers_ssh_when_the_guest_is_reachable(self):
        serial, ssh = Mock(), _ssh(True)
        ssh.run.return_value = "EXIT=0\nhello\r\n"

        result = WindowsFacade(FakeHV(0), serial, ssh).command("echo hello")

        self.assertEqual(result["transport"], "ssh")
        self.assertEqual(result["output"], "EXIT=0\nhello\r\n")
        serial.call.assert_not_called()

    def test_auto_falls_back_to_serial_when_ssh_is_unreachable(self):
        serial, ssh = Mock(), _ssh(False)
        serial.call.return_value = "EXIT=0\n"

        result = WindowsFacade(FakeHV(0), serial, ssh).command("echo hello")

        self.assertEqual(result["transport"], "serial")
        ssh.run.assert_not_called()
        serial.call.assert_called_once_with("RUN", "echo hello", wait=90, idle=15)

    def test_serial_is_used_when_no_ssh_transport_is_configured(self):
        serial = Mock()
        serial.call.return_value = "EXIT=0\n"

        result = WindowsFacade(FakeHV(0), serial).command("echo hello")

        self.assertEqual(result["transport"], "serial")

    def test_a_link_that_drops_mid_call_falls_back_rather_than_failing(self):
        serial, ssh = Mock(), _ssh(True)
        ssh.powershell.side_effect = SshUnavailable("link went away")
        serial.call.return_value = "recovered\r\n"

        result = WindowsFacade(FakeHV(0), serial, ssh).powershell("Get-Date")

        self.assertEqual(result["transport"], "serial")
        self.assertEqual(result["output"], "recovered\r\n")
        ssh.invalidate.assert_called_once()

    def test_explicitly_requested_ssh_never_silently_uses_serial(self):
        serial, ssh = Mock(), _ssh(False)

        with self.assertRaisesRegex(RuntimeError, "not reachable over SSH"):
            WindowsFacade(FakeHV(0), serial, ssh).command(
                "echo hello", transport="ssh"
            )

        serial.call.assert_not_called()

    def test_explicit_ssh_propagates_a_mid_call_drop_instead_of_falling_back(self):
        serial, ssh = Mock(), _ssh(True)
        ssh.run.side_effect = SshUnavailable("link went away")

        with self.assertRaises(SshUnavailable):
            WindowsFacade(FakeHV(0), serial, ssh).command(
                "echo hello", transport="ssh"
            )

        serial.call.assert_not_called()

    def test_push_prefers_ssh_over_the_hypervisor_proxy(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "driver.sys"
            source.write_bytes(b"payload")
            ssh = _ssh(True)
            ssh.push.return_value = {"bytes": 7, "sha256": "a" * 64}

            result = WindowsFacade(FakeHV(7), Mock(), ssh).push(
                source, r"C:\stage\driver.sys"
            )

            self.assertEqual(result["transport"], "ssh")
            ssh.push.assert_called_once()

    def test_push_over_ssh_falls_back_when_the_link_drops(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "driver.sys"
            source.write_bytes(b"payload")
            ssh = _ssh(True)
            ssh.push.side_effect = SshUnavailable("link went away")
            serial = Mock()
            serial.push.return_value = {"bytes": 7, "sha256": "a" * 64}

            result = WindowsFacade(FakeHV(0, win_push=False), serial, ssh).push(
                source, r"C:\stage\driver.sys"
            )

            self.assertEqual(result["transport"], "serial")
            serial.push.assert_called_once()

    def test_pull_over_ssh_still_refuses_to_overwrite_local_evidence(self):
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "evidence.bin"
            target.write_bytes(b"keep")
            ssh = _ssh(True)

            with self.assertRaises(FileExistsError):
                WindowsFacade(FakeHV(0), Mock(), ssh).pull(
                    r"C:\bugcheck.bin", target
                )

            ssh.pull.assert_not_called()

    def test_an_unknown_transport_is_refused(self):
        with self.assertRaisesRegex(ValueError, "transport must be"):
            WindowsFacade(FakeHV(0), Mock()).command("echo", transport="carrier-pigeon")


if __name__ == "__main__":
    unittest.main()
