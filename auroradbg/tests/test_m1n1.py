# Copyright (c) 2026 Aurora Silicon

import unittest
from types import SimpleNamespace

from auroradbg.config import Config
from auroradbg.m1n1 import M1N1Manager


class M1N1ProtocolProbeTests(unittest.TestCase):
    def manager(self):
        manager = M1N1Manager(Config.defaults())
        manager.proxy = object()
        manager.iface = SimpleNamespace(nop=lambda: None)
        manager.connected_at = 1.0
        manager._connected.set()
        return manager

    def test_probe_requires_a_live_framed_nop(self):
        manager = self.manager()

        status = manager.probe()

        self.assertEqual(status["state"], "connected")

    def test_failed_probe_invalidates_cached_connection(self):
        manager = self.manager()
        manager.iface = SimpleNamespace(
            nop=lambda: (_ for _ in ()).throw(TimeoutError("no reply")),
            dev=SimpleNamespace(close=lambda: None),
        )

        with self.assertRaisesRegex(RuntimeError, "protocol probe failed"):
            manager.probe()

        self.assertIsNone(manager.proxy)
        self.assertIsNone(manager.iface)
        self.assertFalse(manager._connected.is_set())
        self.assertIn("TimeoutError", manager.last_error)


if __name__ == "__main__":
    unittest.main()
