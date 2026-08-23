# Copyright (c) 2026 Aurora Silicon

import socket
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from auroradbg.config import Config
from auroradbg.daemon import Daemon


class DaemonRobustnessTests(unittest.TestCase):
    def test_shutdown_drains_reload_response_handler(self):
        daemon = Daemon.__new__(Daemon)
        daemon._handlers = set()
        daemon._handlers_lock = threading.Lock()
        release = threading.Event()
        completed = threading.Event()

        def handler():
            release.wait()
            completed.set()

        thread = threading.Thread(target=handler)
        with daemon._handlers_lock:
            daemon._handlers.add(thread)
        thread.start()

        drained = threading.Event()
        waiter = threading.Thread(
            target=lambda: (daemon._drain_handlers(), drained.set())
        )
        waiter.start()
        time.sleep(0.02)
        self.assertFalse(drained.is_set())
        release.set()
        thread.join(timeout=1)
        with daemon._handlers_lock:
            daemon._handlers.discard(thread)
        waiter.join(timeout=1)
        self.assertTrue(completed.is_set())
        self.assertTrue(drained.is_set())

    def test_retirement_unlinks_listener_before_hardware_drain(self):
        with tempfile.TemporaryDirectory() as temporary:
            config = Config.defaults()
            config.socket = Path(temporary) / "daemon.sock"
            config.state_dir = Path(temporary) / "state"
            stop_entered = threading.Event()
            release_stop = threading.Event()
            service = Mock()
            service.shutdown_requested = False
            service.start.return_value = None

            def stop():
                stop_entered.set()
                release_stop.wait(1)

            service.stop.side_effect = stop
            daemon = Daemon.__new__(Daemon)
            daemon.config = config
            daemon.service = service
            daemon.stop_event = threading.Event()
            daemon.server = None
            daemon._singleton_lock = None
            daemon._handlers = set()
            daemon._handlers_lock = threading.Lock()
            runner = threading.Thread(target=daemon.run)
            runner.start()
            deadline = time.monotonic() + 1
            while not config.socket.exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertTrue(config.socket.exists())

            daemon.stop_event.set()
            self.assertTrue(stop_entered.wait(1))
            self.assertFalse(config.socket.exists())

            contender = Daemon.__new__(Daemon)
            contender.config = config
            contender._singleton_lock = None
            self.assertFalse(contender._acquire_singleton(timeout=0.01))
            release_stop.set()
            runner.join(timeout=1)
            self.assertFalse(runner.is_alive())

    def test_existing_daemon_is_a_successful_noop(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "daemon.sock"
            listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            listener.bind(str(path))
            listener.listen(1)
            try:
                config = Config.defaults()
                config.socket = path
                config.state_dir = Path(temporary) / "state"
                daemon = Daemon(config)
                daemon.service.start = Mock()

                self.assertEqual(daemon.run(), 0)
                daemon.service.start.assert_not_called()
                self.assertTrue(path.exists())
            finally:
                listener.close()

    def test_process_lock_survives_socket_path_churn(self):
        with tempfile.TemporaryDirectory() as temporary:
            config = Config.defaults()
            config.state_dir = Path(temporary) / "state"
            config.socket = Path(temporary) / "daemon.sock"
            first = Daemon(config)
            second = Daemon(config)
            try:
                self.assertTrue(first._acquire_singleton(timeout=0.01))
                # There is deliberately no socket pathname: the lock itself
                # must still exclude a second hardware-owning daemon.
                self.assertFalse(second._acquire_singleton(timeout=0.01))
            finally:
                first._release_singleton()
                second._release_singleton()

    def test_disconnected_client_does_not_escape_handler(self):
        daemon = Daemon.__new__(Daemon)
        daemon.service = Mock()
        daemon.service.dispatch.return_value = {"ok": True}
        conn = Mock()
        conn.__enter__ = Mock(return_value=conn)
        conn.__exit__ = Mock(return_value=False)
        conn.makefile.return_value = Mock()
        conn.sendall.side_effect = BrokenPipeError(32, "Broken pipe")

        with patch("auroradbg.daemon.read_frame", return_value={
            "id": "request-1", "method": "system.status", "params": {}
        }):
            daemon._handle(conn)

        daemon.service.dispatch.assert_called_once_with("system.status", {})


if __name__ == "__main__":
    unittest.main()
