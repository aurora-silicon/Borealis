# Copyright (c) 2026 Aurora Silicon

import base64
import queue
import tempfile
import threading
import time
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from auroradbg.config import Config
from auroradbg.errors import BusyError
from auroradbg.serial_agent import (
    AgentRequestTimeout,
    SerialAgentManager,
    _crc32,
)


class SerialTests(unittest.TestCase):
    def test_native_put_uses_one_in_process_transfer_without_powershell_fragments(self):
        class LoopbackManager(SerialAgentManager):
            def __init__(self, config):
                super().__init__(config)
                self.path = None
                self.encoded = []
                self.written = None

            def _write_wire_frame(self, frame):
                fields = frame.decode("ascii").strip().split("|")
                seq = int(fields[1])
                index, total = int(fields[3]), int(fields[4])
                argument = base64.b64decode(fields[5]).decode("utf-8")
                self._route_line(f"ACK|{seq}\r\n".encode())
                if index == 1:
                    self.path = argument
                else:
                    self.encoded.append(argument)
                if index == total:
                    self.written = base64.b64decode("".join(self.encoded))
                    reply = base64.b64encode(
                        f"WROTE {self.path} {len(self.written)} bytes".encode()
                    ).decode()
                    self._route_line(
                        f"RSP|{seq}|1|1|{reply}|{_crc32(reply)}\r\n".encode()
                    )
                else:
                    self._route_line(
                        f"RSP|{seq}|{index}|{total}||00000000\r\n".encode()
                    )

        manager = LoopbackManager(Config.defaults())
        raw = bytes(range(256)) * 8
        reply = manager._native_put(raw, r"C:\stage\driver.dll", fragment_size=37)

        self.assertEqual(manager.path, r"C:\stage\driver.dll")
        self.assertEqual(manager.written, raw)
        self.assertIn("WROTE C:\\stage\\driver.dll 2048 bytes", reply)

    def test_put2_replays_the_identical_chunk_after_lost_acknowledged_response(self):
        class ReplayManager(SerialAgentManager):
            def __init__(self, config):
                super().__init__(config)
                self.frames = []
                self.awaited = []

            def _write_wire_frame(self, frame):
                self.frames.append(frame)

            def _await_put_chunk(self, waiter, seq, index, total, *, final, timeout=30):
                self.awaited.append(index)
                if index == 2 and self.awaited.count(index) == 1:
                    raise AgentRequestTimeout("lost PUT reply", acknowledged=True)
                return "WROTE C:\\stage\\x.bin 3 bytes" if final else ""

        manager = ReplayManager(Config.defaults())
        reply = manager._native_put(
            b"abc", r"C:\stage\x.bin", fragment_size=300, idempotent=True,
        )

        self.assertEqual(reply, r"WROTE C:\stage\x.bin 3 bytes")
        self.assertEqual(manager.awaited, [1, 2, 2])
        self.assertEqual(manager.frames[1], manager.frames[2])
        self.assertEqual(manager._waiters, {})
        self.assertIsNone(manager._active_request)

    def test_pre_put2_native_transfer_never_replays_an_ambiguous_chunk(self):
        class LostManager(SerialAgentManager):
            def __init__(self, config):
                super().__init__(config)
                self.frames = []

            def _write_wire_frame(self, frame):
                self.frames.append(frame)

            def _await_put_chunk(self, *args, **kwargs):
                raise AgentRequestTimeout("lost PUT reply", acknowledged=True)

        manager = LostManager(Config.defaults())
        with self.assertRaises(AgentRequestTimeout):
            manager._native_put(b"abc", r"C:\stage\x.bin", idempotent=False)
        self.assertEqual(len(manager.frames), 1)

    def test_port_open_has_a_bounded_write_timeout(self):
        manager = SerialAgentManager(Config.defaults())
        port = object()
        constructor = Mock(return_value=port)
        fake_serial = SimpleNamespace(Serial=constructor)
        with patch("auroradbg.serial_agent.Path.exists", return_value=True), patch(
            "auroradbg.serial_agent.external_vuart_owners", return_value=[]
        ), patch.dict("sys.modules", {"serial": fake_serial}):
            self.assertTrue(manager._open_port())
        constructor.assert_called_once_with(
            manager.config.vuart_device,
            115200,
            timeout=0.2,
            write_timeout=5.0,
        )

    def test_concurrent_request_fails_fast_with_active_request_identity(self):
        manager = SerialAgentManager(Config.defaults())
        manager._request_lock.acquire()
        manager._active_request = (41, "RUN", __import__("time").monotonic())
        try:
            with self.assertRaisesRegex(BusyError, r"41 \(RUN\)"):
                manager.call("PING", acquire_timeout=0.001)
        finally:
            manager._request_lock.release()

    def test_acknowledged_timeout_is_not_replayed_and_marks_guest_unavailable(self):
        class Port:
            def __init__(self):
                self.writes = []

            def write(self, data):
                self.writes.append(data)
                return len(data)

            def flush(self):
                pass

        class HungManager(SerialAgentManager):
            def _await(self, waiter, seq, wait, idle):
                raise AgentRequestTimeout("guest command hung", acknowledged=True)

        manager = HungManager(Config.defaults())
        manager.port = Port()
        manager.agent_ready = (1.0, "AGENT READY test")
        with self.assertRaisesRegex(AgentRequestTimeout, "hung"):
            manager.call("RUN", "where", attempts=4)
        self.assertEqual(len(manager.port.writes), 1)
        self.assertIsNone(manager.agent_ready)
        self.assertIsNone(manager._active_request)

    def test_short_host_write_fails_and_disconnects_the_serial_port(self):
        port = Mock()
        port.write.return_value = 0
        manager = SerialAgentManager(Config.defaults())
        manager.port = port

        with self.assertRaisesRegex(IOError, "short Windows vUART write"):
            manager.call("PING", attempts=1)

        self.assertIsNone(manager.port)
        port.close.assert_called_once_with()

    def test_late_expired_response_schedules_one_recovery_probe(self):
        manager = SerialAgentManager(Config.defaults())
        manager._expired_requests.add(12)
        manager._blocked_request = (12, "PS", __import__("time").monotonic())
        with patch.object(manager, "_schedule_recovery_probe") as schedule:
            manager._route_line(b"RSP|12|1|1||00000000\r\n")
        schedule.assert_called_once_with()
        self.assertNotIn(12, manager._expired_requests)
        self.assertIsNone(manager._blocked_request)

    def test_wait_for_recovery_is_woken_by_late_completion(self):
        manager = SerialAgentManager(Config.defaults())
        manager.agent_ready = (1.0, "AGENT READY test")
        manager._blocked_request = (12, "PS", time.monotonic())
        manager._expired_requests.add(12)

        def complete():
            time.sleep(0.01)
            manager._route_line(b"RSP|12|1|1||00000000\r\n")

        with patch.object(manager, "_schedule_recovery_probe"):
            worker = threading.Thread(target=complete)
            worker.start()
            self.assertTrue(manager.wait_for_recovery(12, 1))
            worker.join()

    def test_acknowledged_timeout_blocks_queueing_until_late_completion(self):
        manager = SerialAgentManager(Config.defaults())
        manager._blocked_request = (12, "PS", __import__("time").monotonic())

        with self.assertRaisesRegex(BusyError, "will probe and recover"):
            manager.call("PING", acquire_timeout=0.001)

    def test_reassembles_out_of_order_chunks(self):
        config = Config.defaults()
        manager = SerialAgentManager(config)
        waiter = queue.Queue()
        payload = base64.b64encode(b"hello world").decode()
        pieces = [payload[:5], payload[5:]]
        waiter.put(f"RSP|7|2|2|{pieces[1]}|{_crc32(pieces[1])}")
        waiter.put(f"RSP|7|1|2|{pieces[0]}|{_crc32(pieces[0])}")
        self.assertEqual(manager._await(waiter, 7, 1, 1), "hello world")

    def test_crc_failure_is_reported(self):
        manager = SerialAgentManager(Config.defaults())
        waiter = queue.Queue()
        waiter.put("RSP|8|1|1|AAAA|deadbeef")
        with self.assertRaises(IOError):
            manager._await(waiter, 8, 1, 1)

    def test_routes_ack_to_the_matching_request(self):
        manager = SerialAgentManager(Config.defaults())
        waiter = queue.Queue()
        manager._waiters[9] = waiter
        manager._route_line(b"ACK|9\r\n")
        self.assertEqual(waiter.get_nowait(), "ACK|9")

    def test_ack_suppresses_the_idle_retry_window(self):
        manager = SerialAgentManager(Config.defaults())
        waiter = queue.Queue()
        waiter.put("ACK|10")
        with self.assertRaisesRegex(TimeoutError, "incomplete serial response"):
            manager._await(waiter, 10, wait=0.01, idle=0.001)

    def test_retry_reuses_sequence_and_cleans_waiter(self):
        class Port:
            def __init__(self):
                self.writes = []

            def write(self, data):
                self.writes.append(data)
                return len(data)

            def flush(self):
                pass

        class RetryingManager(SerialAgentManager):
            def __init__(self, config):
                super().__init__(config)
                self.await_count = 0

            def _await(self, waiter, seq, wait, idle):
                self.await_count += 1
                if self.await_count == 1:
                    raise TimeoutError("lost response")
                return "replayed"

        manager = RetryingManager(Config.defaults())
        manager.port = Port()
        with patch("auroradbg.serial_agent.time.sleep"):
            self.assertEqual(manager.call("RUN", "whoami", attempts=2), "replayed")
        self.assertEqual(manager.port.writes[0], manager.port.writes[1])
        self.assertEqual(manager._waiters, {})

    def test_guest_request_crc_error_retries_same_frame(self):
        class Port:
            def __init__(self):
                self.writes = []

            def write(self, data):
                self.writes.append(data)
                return len(data)

            def flush(self):
                pass

        class CrcRetryManager(SerialAgentManager):
            def __init__(self, config):
                super().__init__(config)
                self.await_count = 0

            def _await(self, waiter, seq, wait, idle):
                self.await_count += 1
                if self.await_count == 1:
                    encoded = base64.b64encode(b"crc mismatch on PS chunk 1/1").decode()
                    waiter.put(f"ERR|{seq}|{encoded}|ignored")
                    return super()._await(waiter, seq, wait, idle)
                return "accepted"

        manager = CrcRetryManager(Config.defaults())
        manager.port = Port()
        with patch("auroradbg.serial_agent.time.sleep"):
            self.assertEqual(manager.call("PS", "'ok'", attempts=2), "accepted")
        self.assertEqual(manager.port.writes[0], manager.port.writes[1])


if __name__ == "__main__":
    unittest.main()
