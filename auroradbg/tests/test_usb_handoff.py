# Copyright (c) 2026 Aurora Silicon

import unittest

from auroradbg.usb_handoff import (
    ATCPHY_PIPE_POLICY_DEFER,
    ORIENTATION_FLIPPED,
    ORIENTATION_PLUG_PRESENT,
    ORIENTATION_VALID,
    P_ATCPHY_APPLY_MODE,
    P_ATCPHY_ARM_GUEST_MODE,
    P_ATCPHY_GET_REG_BASE,
    P_ATCPHY_READ_ORIENTATION,
    P_ATCPHY_READ_LINK_STATE,
    LINK_STATE_VALID,
    install,
)
from auroradbg.config import Config
from auroradbg.target import TargetSpec


class FakeProxy:
    def __init__(self, orientation):
        self.orientation = orientation
        self.calls = []
        self.core = 0x200000
        self.pipe = 0x300000

    def request(self, opcode, *args, **kwargs):
        self.calls.append((opcode, args, kwargs))
        if opcode == P_ATCPHY_READ_LINK_STATE:
            return self.orientation
        if opcode == P_ATCPHY_GET_REG_BASE:
            return self.core if args[1] == 1 else self.pipe
        return 0

    def read32(self, address):
        if address == self.core + 0x20000:
            return 0x1B
        if address == self.pipe + 0x0C:
            return 0x22
        raise AssertionError(hex(address))


class FakeHv:
    def __init__(self, proxy):
        self.p = proxy
        self.maps = []

    def map_hw(self, guest, physical, size):
        self.maps.append((guest, physical, size))


class UsbHandoffTests(unittest.TestCase):
    def test_disabled_still_installs_required_windows_aliases(self):
        proxy = FakeProxy(0)
        hv = FakeHv(proxy)

        state = install(hv, environment={"AURORADBG_USB3_RIGHT": "0"})

        self.assertEqual(state, {})
        self.assertEqual(
            hv.maps,
            [
                entry[1:]
                for entry in TargetSpec.load(Config.defaults()).usb_xhci_aliases
            ] + [TargetSpec.load(Config.defaults()).mtp_staging_alias],
        )
        self.assertEqual(proxy.calls, [])

    def test_mtp_alias_covers_only_the_published_staging_megabyte(self):
        self.assertEqual(
            TargetSpec.load(Config.defaults()).mtp_staging_alias,
            (0x1800000, 0x10020000000, 0x100000),
        )

    def test_environment_ports_cannot_override_the_selected_target(self):
        proxy = FakeProxy(0)
        hv = FakeHv(proxy)

        with self.assertRaisesRegex(RuntimeError, "disagrees with selected target"):
            install(
                hv,
                environment={
                    "AURORADBG_USB3_RIGHT": "0",
                    "AURORADBG_USB_LEFT_PORT": "31",
                },
            )

        self.assertEqual(proxy.calls, [])
        self.assertEqual(hv.maps, [])

    def test_no_plug_fails_before_arm_or_apply(self):
        proxy = FakeProxy(LINK_STATE_VALID)
        hv = FakeHv(proxy)

        with self.assertRaisesRegex(RuntimeError, "no plug"):
            install(hv, environment={"AURORADBG_USB3_RIGHT": "1"})

        # Assert the PROPERTY (nothing was armed or applied), not an exact
        # call list. The exact-sequence form broke the moment a version-skew
        # probe was added ahead of the read -- a brittle assertion that had to
        # be edited for a change that did not violate what it was protecting.
        # Every request must still be the read-only link-state opcode.
        opcodes = [call[0] for call in proxy.calls]
        self.assertEqual(set(opcodes), {P_ATCPHY_READ_LINK_STATE})
        self.assertNotIn(P_ATCPHY_ARM_GUEST_MODE, opcodes)
        self.assertNotIn(P_ATCPHY_APPLY_MODE, opcodes)

    def test_measured_flipped_port_arms_and_applies_deferred(self):
        raw = LINK_STATE_VALID | (0xF1 << 32) | 0x21
        proxy = FakeProxy(raw)
        hv = FakeHv(proxy)

        state = install(hv, environment={"AURORADBG_USB3_RIGHT": "1"})

        self.assertTrue(state[2].enabled)
        self.assertTrue(state[2].flipped)
        self.assertEqual(state[2].data_status, 0x21)
        arm = next(call for call in proxy.calls if call[0] == P_ATCPHY_ARM_GUEST_MODE)
        apply = next(call for call in proxy.calls if call[0] == P_ATCPHY_APPLY_MODE)
        self.assertEqual(arm[1][4], ATCPHY_PIPE_POLICY_DEFER)
        self.assertEqual(apply[1][3], ATCPHY_PIPE_POLICY_DEFER)
        self.assertEqual(state[2].power_ctrl, 0x1B)
        self.assertEqual(state[2].mux_ctrl, 0x22)

    def test_left_and_right_ports_are_each_prepared_once(self):
        raw = LINK_STATE_VALID | (0xE1 << 32) | 0x21
        proxy = FakeProxy(raw)
        hv = FakeHv(proxy)

        state = install(
            hv,
            environment={
                "AURORADBG_USB3_LEFT": "1",
                "AURORADBG_USB3_RIGHT": "1",
            },
        )

        self.assertEqual(set(state), {1, 2})
        arms = [call for call in proxy.calls if call[0] == P_ATCPHY_ARM_GUEST_MODE]
        self.assertEqual([call[1][0] for call in arms], [1, 2])

    def test_invalid_left_flag_fails_before_touching_phy(self):
        proxy = FakeProxy(LINK_STATE_VALID | (0xE1 << 32) | 0x21)
        hv = FakeHv(proxy)

        with self.assertRaisesRegex(RuntimeError, "AURORADBG_USB3_LEFT must be 0 or 1"):
            install(
                hv,
                environment={
                    "AURORADBG_USB3_LEFT": "yes",
                    "AURORADBG_USB3_RIGHT": "0",
                },
            )

        self.assertEqual(proxy.calls, [])

    def test_usb4_contract_fails_before_arm_or_apply(self):
        raw = LINK_STATE_VALID | (0xF1 << 32) | 0x96800013
        proxy = FakeProxy(raw)
        hv = FakeHv(proxy)

        with self.assertRaisesRegex(RuntimeError, "negotiated USB4"):
            install(hv, environment={"AURORADBG_USB3_RIGHT": "1"})

        opcodes = [call[0] for call in proxy.calls]
        self.assertEqual(set(opcodes), {P_ATCPHY_READ_LINK_STATE})
        self.assertNotIn(P_ATCPHY_ARM_GUEST_MODE, opcodes)
        self.assertNotIn(P_ATCPHY_APPLY_MODE, opcodes)


if __name__ == "__main__":
    unittest.main()
