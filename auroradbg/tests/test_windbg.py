# Copyright (c) 2026 Aurora Silicon

import json
import socket
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace

from auroradbg.serial_agent import SerialAgentManager
from auroradbg.windbg import JsonRpcConnection, WindbgManager, _common_qemu_args


class JsonRpcConnectionTests(unittest.TestCase):
    def test_response_and_async_event_share_one_connection(self):
        client_socket, server_socket = socket.socketpair()
        events = []

        def server():
            reader = server_socket.makefile("rb")
            request = json.loads(reader.readline())
            server_socket.sendall(b'{"event":"output","text":"0: kd>"}\n')
            server_socket.sendall((json.dumps({
                "id": request["id"], "ok": True, "result": {"accepted": True}
            }) + "\n").encode())
            reader.close()
            server_socket.close()

        thread = threading.Thread(target=server, daemon=True)
        thread.start()
        connection = JsonRpcConnection(client_socket, on_event=events.append)
        self.assertEqual(
            connection.request("exec", {"command": "lm"}),
            {"accepted": True},
        )
        thread.join(1)
        connection.close()
        self.assertEqual(events, [{"event": "output", "text": "0: kd>"}])


class SerialKdByteTests(unittest.TestCase):
    def test_kd_mode_forwards_binary_bytes_without_readline(self):
        class FakePort:
            in_waiting = 3

            def read(self, size):
                self.size = size
                manager._stop.set()
                return b"\x00\xff\n"

            def readline(self):
                raise AssertionError("KD mode must not call readline")

        class Capture:
            def __init__(self):
                self.data = []

            def from_target(self, data):
                self.data.append(data)

        config = SimpleNamespace(
            vuart_device="/dev/null",
            state_dir=Path(tempfile.mkdtemp()),
            serial_poll_seconds=0.01,
        )
        manager = SerialAgentManager(config)
        manager.port = FakePort()
        manager.mode = "kd"
        manager._kd = Capture()
        manager._open_port = lambda: True
        manager._loop()
        self.assertEqual(manager._kd.data, [b"\x00\xff\n"])


class WindbgCommandTests(unittest.TestCase):
    def test_qemu_command_connects_com1_to_a_chardev_and_control_network(self):
        args = _common_qemu_args(
            "/qemu",
            firmware=Path("/firmware.fd"),
            disk=Path("/debugger.qcow2"),
            memory="4G",
            smp=2,
            serial="chardev:kd",
            name="aurora-windbg",
            accel="tcg",
            network="user,model=e1000,hostfwd=tcp:127.0.0.1:50001-:5959",
            extra=("-chardev", "socket,id=kd,path=/tmp/kd,server=off,wait=off"),
        )
        self.assertIn("-serial", args)
        self.assertIn("chardev:kd", args)
        self.assertIn("-chardev", args)
        self.assertTrue(any("hostfwd=tcp:127.0.0.1:50001-:5959" in item for item in args))

    def test_qemu_target_requires_a_separate_target_disk(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            firmware = root / "firmware.fd"
            debugger = root / "debugger.qcow2"
            firmware.touch()
            debugger.touch()
            manager = WindbgManager(SimpleNamespace(state_dir=root))
            with self.assertRaisesRegex(ValueError, "target disk is required"):
                manager._make_options({
                    "target": "qemu",
                    "debugger_disk": debugger,
                    "debugger_firmware": firmware,
                    "qemu": "/qemu",
                })

    def test_hvf_flag_matches_stock_and_patched_qemu(self):
        common = {
            "firmware": Path("/firmware.fd"),
            "disk": Path("/debugger.qcow2"),
            "memory": "2G",
            "smp": 1,
            "serial": "none",
            "name": "aurora-windbg",
            "accel": "hvf",
            "network": "none",
            "extra": (),
        }
        stock = _common_qemu_args("/opt/homebrew/bin/qemu-system-aarch64", **common)
        patched = _common_qemu_args(
            "/build/qemu-hvf-native-gic/qemu-system-aarch64-acpitable", **common
        )
        self.assertEqual(stock[stock.index("-accel") + 1], "hvf")
        self.assertEqual(
            patched[patched.index("-accel") + 1], "hvf,kernel-irqchip=off"
        )


if __name__ == "__main__":
    unittest.main()
