# Copyright (c) 2026 Aurora Silicon

import unittest

from auroradbg.device_wait import DeviceCycle


class DeviceCycleTests(unittest.TestCase):
    def test_same_node_is_not_a_completed_cycle(self):
        cycle = DeviceCycle("1:2:3")
        self.assertFalse(cycle.observe("1:2:3"))

    def test_departure_then_return_completes_cycle(self):
        cycle = DeviceCycle("1:2:3")
        self.assertFalse(cycle.observe(None))
        self.assertTrue(cycle.observe("1:2:3"))

    def test_new_device_identity_completes_coalesced_cycle(self):
        cycle = DeviceCycle("1:2:3")
        self.assertTrue(cycle.observe("1:9:3"))

    def test_already_absent_waits_only_for_arrival(self):
        cycle = DeviceCycle(None)
        self.assertFalse(cycle.observe(None))
        self.assertTrue(cycle.observe("1:9:3"))


if __name__ == "__main__":
    unittest.main()


class SettledIdentityTests(unittest.TestCase):
    """A node must stay put, not merely appear.

    Guards the 2026-08-06 regression where `wait_for_cycle` returned on first
    sight and chainload.py's next open() got ENOENT.
    """

    def _patch_identity(self, sequence):
        from auroradbg import device_wait

        calls = iter(sequence)
        original = device_wait.device_identity
        device_wait.device_identity = lambda _path: next(calls, sequence[-1])
        self.addCleanup(setattr, device_wait, "device_identity", original)

    def test_stable_node_is_reported(self):
        from auroradbg.device_wait import settled_identity
        from pathlib import Path
        import time

        self._patch_identity(["1:2:3"] * 50)
        self.assertEqual(
            settled_identity(Path("/dev/null"), "1:2:3", 0.15,
                             time.monotonic() + 30),
            "1:2:3",
        )

    def test_node_that_vanishes_mid_window_is_refused(self):
        from auroradbg.device_wait import settled_identity
        from pathlib import Path
        import time

        self._patch_identity(["1:2:3", None, None])
        self.assertIsNone(
            settled_identity(Path("/dev/null"), "1:2:3", 0.5,
                             time.monotonic() + 30)
        )

    def test_republished_under_new_inode_is_refused(self):
        from auroradbg.device_wait import settled_identity
        from pathlib import Path
        import time

        self._patch_identity(["1:2:3", "1:9:3", "1:9:3"])
        self.assertIsNone(
            settled_identity(Path("/dev/null"), "1:2:3", 0.5,
                             time.monotonic() + 30)
        )

    def test_zero_settle_restores_first_sight_behaviour(self):
        from auroradbg.device_wait import settled_identity
        from pathlib import Path
        import time

        self._patch_identity([None])
        self.assertEqual(
            settled_identity(Path("/dev/null"), "1:2:3", 0.0,
                             time.monotonic() + 30),
            "1:2:3",
        )
