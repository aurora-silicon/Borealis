# Copyright (c) 2026 Aurora Silicon

import socket
import struct
import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import patch

from auroradbg.errors import NotConnectedError
from auroradbg.vdm import MAGIC, VdmClient


class VdmTests(unittest.TestCase):
    def test_missing_helpers_report_not_installed(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            socket_path = root / "auroradbg-vdm.sock"
            client = VdmClient(
                socket_path,
                legacy_socket=root / "legacy.sock",
                legacy_client=root / "vdmctl",
            )
            with self.assertRaises(NotConnectedError):
                client.request("nop")
            self.assertEqual(
                client.status(),
                {
                    "installed": False,
                    "socket": str(socket_path),
                    "backend": None,
                    "integrated_socket": str(socket_path),
                },
            )

    def test_mode_selecting_reboots_are_forbidden(self):
        client = VdmClient(
            Path("/missing"),
            legacy_socket=Path("/also-missing"),
            legacy_client=Path("/missing-vdmctl"),
        )
        for command in ("reboot serial", "reboot debugusb", "recovery", "dfu"):
            with self.subTest(command=command), self.assertRaises(ValueError):
                client.request(command)

    def test_bounded_normal_reboot_recovery_is_allowed(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "vdm.sock"
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(str(path))
            server.listen(1)
            received = []

            def respond():
                conn, _ = server.accept()
                with conn:
                    received.append(conn.recv(1024))
                    output = b"normal reboot requested\n"
                    conn.sendall(struct.pack("!III", MAGIC, 0, len(output)) + output)
                server.close()

            thread = threading.Thread(target=respond)
            thread.start()
            try:
                result = VdmClient(path).request("recover-reboot")
            finally:
                thread.join(timeout=2)

            self.assertEqual(received, [b"recover-reboot\n"])
            self.assertEqual(result["command"], "recover-reboot")

    def test_nonzero_helper_status_is_a_cli_failure(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "vdm.sock"
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(str(path))
            server.listen(1)

            def respond():
                conn, _ = server.accept()
                with conn:
                    while conn.recv(1024):
                        pass
                    output = b"device unavailable\n"
                    conn.sendall(struct.pack("!III", MAGIC, 69, len(output)) + output)
                server.close()

            thread = threading.Thread(target=respond)
            thread.start()
            try:
                with self.assertRaisesRegex(RuntimeError, "status 69"):
                    VdmClient(path).request("nop")
            finally:
                thread.join(timeout=2)

    def test_legacy_normal_reboot_service_is_an_internal_fallback(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            legacy_socket = root / "legacy.sock"
            legacy_socket.touch()
            legacy_client = root / "vdmctl"
            legacy_client.write_text("#!/bin/sh\nprintf 'normal reboot requested\\n'\n")
            legacy_client.chmod(0o755)
            client = VdmClient(
                root / "integrated.sock",
                legacy_socket=legacy_socket,
                legacy_client=legacy_client,
            )
            self.assertEqual(client.status()["backend"], "legacy-migration")
            result = client.request("reboot")
            self.assertEqual(result["backend"], "legacy-migration")
            self.assertIn("normal reboot requested", result["output"])

    def test_integrated_helper_reply_has_a_bounded_timeout(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "vdm.sock"
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(str(path))
            server.listen(1)
            release = threading.Event()

            def stall():
                conn, _ = server.accept()
                with conn:
                    release.wait(1)
                server.close()

            thread = threading.Thread(target=stall)
            thread.start()
            try:
                with self.assertRaises(TimeoutError):
                    VdmClient(path, request_timeout=0.05).request("nop")
            finally:
                release.set()
                thread.join(timeout=2)

    def test_legacy_helper_uses_the_same_five_second_slice(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            legacy_socket = root / "legacy.sock"
            legacy_socket.touch()
            legacy_client = root / "vdmctl"
            legacy_client.touch()
            client = VdmClient(
                root / "integrated.sock",
                legacy_socket=legacy_socket,
                legacy_client=legacy_client,
            )
            with patch("auroradbg.vdm.subprocess.run") as run:
                run.return_value.returncode = 0
                run.return_value.stdout = "OK\n"
                client.request("reboot")

            self.assertEqual(run.call_args.kwargs["timeout"], 5.0)


if __name__ == "__main__":
    unittest.main()
