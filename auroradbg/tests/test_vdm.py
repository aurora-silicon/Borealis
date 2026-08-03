import socket
import struct
import tempfile
import threading
import unittest
from pathlib import Path

from auroradbg.errors import NotConnectedError
from auroradbg.vdm import MAGIC, VdmClient


class VdmTests(unittest.TestCase):
    def test_missing_helpers_report_not_installed(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            socket_path = root / "auroradbg-vdm.sock"
            client = VdmClient(socket_path)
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
        client = VdmClient(Path("/missing"))
        for command in ("reboot serial", "reboot debugusb", "recovery", "dfu"):
            with self.subTest(command=command), self.assertRaises(ValueError):
                client.request(command)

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


if __name__ == "__main__":
    unittest.main()
