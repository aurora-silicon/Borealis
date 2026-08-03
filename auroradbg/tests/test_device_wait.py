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
