# Copyright (c) 2026 Aurora Silicon

from __future__ import annotations

import base64
import hashlib
import hmac
import os
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

from auroradbg.cli import build_parser, execute
from auroradbg.serial_agent import SerialAgentManager


class WinpeRecoverySerialTests(unittest.TestCase):
    KEY = bytes(range(32))
    SESSION = "00112233445566778899aabbccddeeff"

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        root = Path(self.temporary.name)
        self.key_file = root / "recovery.key"
        self.key_file.write_text(self.KEY.hex() + "\n", encoding="ascii")
        self.key_file.chmod(0o600)
        config = SimpleNamespace(
            state_dir=root,
            vuart_device="/dev/null",
            serial_poll_seconds=0.01,
            refresh_unresolved_serial_pair=lambda: None,
        )
        self.manager = SerialAgentManager(config)
        self.manager.port = object()
        self.manager.winpe_ready = (1.0, "READY2")
        self.manager._winpe_session = self.SESSION

    def tearDown(self):
        self.temporary.cleanup()

    @classmethod
    def tagged(cls, prefix: str) -> str:
        tag = hmac.new(cls.KEY, prefix.encode("ascii"), hashlib.sha256).hexdigest()
        return f"{prefix}|{tag}"

    def test_authenticated_request_streams_stdout_stderr_and_done(self):
        request_pieces = []

        def write(frame: bytes):
            line = frame.decode("ascii").strip()
            prefix, supplied = line.rsplit("|", 1)
            self.assertEqual(
                supplied,
                hmac.new(self.KEY, prefix.encode("ascii"), hashlib.sha256).hexdigest(),
            )
            fields = prefix.split("|")
            self.assertEqual(fields[:4], ["REQ2", self.SESSION, fields[2], "CMD"])
            sequence = int(fields[2])
            request_pieces.append(fields[6])
            waiter = self.manager._waiters[sequence]
            waiter.put(self.tagged(f"ACK2|{self.SESSION}|{sequence}|{fields[4]}"))
            if fields[4] == fields[5]:
                waiter.put(self.tagged(
                    f"RSP2|{self.SESSION}|{sequence}|OUT|1|"
                    + base64.b64encode(b"hello\n").decode("ascii")
                ))
                waiter.put(self.tagged(
                    f"RSP2|{self.SESSION}|{sequence}|ERR|2|"
                    + base64.b64encode(b"warning\n").decode("ascii")
                ))
                waiter.put(self.tagged(
                    f"DONE2|{self.SESSION}|{sequence}|7|ok|14|0"
                ))

        self.manager._write_wire_frame = Mock(side_effect=write)
        result = self.manager.winpe_call(
            self.key_file, "CMD", "echo " + ("x" * 900), timeout=2,
        )
        self.assertEqual(
            base64.b64decode("".join(request_pieces)).decode("utf-8"),
            "echo " + ("x" * 900),
        )
        self.assertEqual(result["stdout"], "hello\n")
        self.assertEqual(result["stderr"], "warning\n")
        self.assertEqual(result["exit_code"], 7)
        self.assertEqual(result["reason"], "ok")
        self.assertEqual(result["transport"], "serial-winpe-authenticated")
        self.assertGreater(self.manager._write_wire_frame.call_count, 1)

    def test_response_authentication_fails_closed(self):
        line = self.tagged(f"ACK2|{self.SESSION}|5|1")
        fields = SerialAgentManager._verify_winpe_line(self.KEY, line)
        self.assertEqual(fields, ["ACK2", self.SESSION, "5", "1"])
        with self.assertRaisesRegex(IOError, "HMAC"):
            SerialAgentManager._verify_winpe_line(
                self.KEY, line[:-1] + ("0" if line[-1] != "0" else "1")
            )

    def test_key_permissions_and_width_fail_closed(self):
        self.key_file.chmod(0o644)
        with self.assertRaises(PermissionError):
            SerialAgentManager._load_winpe_key(self.key_file)
        self.key_file.chmod(0o600)
        self.key_file.write_text("00\n", encoding="ascii")
        with self.assertRaisesRegex(ValueError, "64 hex"):
            SerialAgentManager._load_winpe_key(self.key_file)

    def test_ready2_routes_without_starting_full_windows_clock_sync(self):
        events = Mock()
        manager = SerialAgentManager(self.manager.config, events=events)
        manager._console = Mock()
        manager._route_line(
            f"READY2|{self.SESSION}|aurora-winpe-2026.08.12.1|65536|120|CMD,PS\r\n".encode()
        )
        self.assertEqual(manager._winpe_session, self.SESSION)
        self.assertIsNotNone(manager.winpe_ready)
        self.assertIsNone(manager.agent_ready)
        events.publish.assert_called_once_with(
            "windows.recovery.ready",
            {"banner": manager.winpe_ready[1]},
        )

    def test_cli_keeps_recovery_authority_explicit(self):
        client = Mock()
        client.request.return_value = {"exit_code": 0}
        args = build_parser().parse_args([
            "windows", "recovery-run", "dir", "--key-file", str(self.key_file),
            "--timeout", "42",
        ])
        execute(args, client)
        client.request.assert_called_once_with(
            "windows.recovery.run",
            {
                "key_file": str(self.key_file.resolve()),
                "timeout": 42.0,
                "command": "dir",
            },
            timeout=62.0,
        )


if __name__ == "__main__":
    unittest.main()
