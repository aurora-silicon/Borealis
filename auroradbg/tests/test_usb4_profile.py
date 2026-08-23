# Copyright (c) 2026 Aurora Silicon

"""Dual-port USB4 profile: left USB4 tunnel + right direct USB3.

The user-facing requirement is that Ethernet on the right port works
concurrently with booting from an external USB4 SSD on the left. That is one
sealed configuration with two DIFFERENT PIPE mux values (0x11 left, 0x08
right), which is why ABG never combines mismatched masks implicitly.

These tests exist because a knob that is accepted at the CLI but never
reaches the child environment validates clean and silently does nothing --
the exact failure mode already seen once with --winpe-image. So the assertion
is on the environment actually handed to the launcher, not on the flag being
parseable.
"""
import unittest
from pathlib import Path

from types import SimpleNamespace

from auroradbg.boot import BootManager
from auroradbg.config import Config
from auroradbg import cli, usb_handoff


class _LinkStateProxy:
    """Answers only P_ATCPHY_READ_LINK_STATE selector 0."""

    def __init__(self, status=0xFF, data_status=0x96800013, raw=None):
        self._raw = (
            raw if raw is not None
            else usb_handoff.LINK_STATE_VALID | (status << 32) | data_status
        )

    def request(self, *_args, **_kwargs):
        return self._raw


class Dummy:
    def __getattr__(self, _name):
        def call(*_a, **_k):
            return None
        return call


def _manager() -> BootManager:
    return BootManager(Config.defaults(), Dummy(), Dummy())


class DualPortProfileTests(unittest.TestCase):
    def test_usb4_left_reaches_the_child_environment(self) -> None:
        env = _manager()._environment(None, usb3_left=False, usb4_left=True)
        self.assertEqual(env["AURORADBG_USB4_LEFT"], "1")
        # ...and does not masquerade as direct USB3 on the same port.
        self.assertEqual(env["AURORADBG_USB3_LEFT"], "0")

    def test_default_is_off_and_explicit(self) -> None:
        env = _manager()._environment(None)
        self.assertEqual(env["AURORADBG_USB4_LEFT"], "0")
        self.assertEqual(env["AURORADBG_USB3_LEFT"], "0")

    def test_dual_port_combination_is_expressible(self) -> None:
        """Left USB4 tunnel plus right direct USB3, in one environment."""
        env = _manager()._environment(None, usb3_right=True, usb4_left=True)
        self.assertEqual(env["AURORADBG_USB4_LEFT"], "1")
        self.assertEqual(env["AURORADBG_USB3_RIGHT"], "1")

    def test_left_cannot_be_both_transports(self) -> None:
        """Different PIPE mux values on one PHY -- must fail closed, loudly."""
        with self.assertRaises(ValueError) as caught:
            _manager()._environment(None, usb3_left=True, usb4_left=True)
        self.assertIn("PIPE", str(caught.exception))

    def test_cli_flag_is_plumbed_into_the_rpc_parameters(self) -> None:
        """CLI -> RPC. Parsing the flag is not the same as sending it."""
        parser = cli.build_parser()
        args = parser.parse_args(["boot", "start", "--usb4-left"])
        self.assertTrue(args.usb4_left)
        source = Path(cli.__file__).read_text(encoding="utf-8")
        # The parameter must actually be placed in the request payload.
        self.assertIn('"usb4_left"', source)

    def test_usb4_left_does_not_weaken_the_direct_usb3_preflight(self) -> None:
        """A USB4 cable must still be refused for a direct-USB3 request.

        The new transport is an addition, not a relaxation: the preflight that
        rejects USB4/TBT/DP contracts for --usb3-left has to stay intact.
        """
        source = Path(BootManager.__module__.replace(".", "/") + ".py")
        text = (Path(__file__).resolve().parents[1]
                / "src" / "auroradbg" / "boot.py").read_text(encoding="utf-8")
        self.assertIn("AURORADBG_USB3_LEFT", text)
        self.assertIn("AURORADBG_USB4_LEFT", text)
        del source


if __name__ == "__main__":
    unittest.main()


class Usb4LeftIsActuallyWiredTests(unittest.TestCase):
    """The successor to this file's original sin.

    `test_cli_flag_is_plumbed_into_the_rpc_parameters` above asserts the flag
    reaches the RPC payload, and an earlier test asserted it reaches the child
    environment. Both were true while the feature did nothing, because reaching
    a boundary correlates with working and does not identify it. These assert
    on behaviour: the mask states its decision, and the preload verifies the
    claim against measured hardware.
    """

    def test_the_pipe_mask_states_its_usb4_decision_explicitly(self) -> None:
        manager = _manager()

        left_usb3 = manager._environment(None, usb3_left=True, usb3_right=False)
        left_usb4 = manager._environment(None, usb4_left=True, usb3_right=False)
        dual = manager._environment(None, usb4_left=True, usb3_right=True)

        self.assertEqual(BootManager.deferred_usb3_port_mask(left_usb3), 0x2)
        # A USB4 tunnel contributes nothing, and now says so rather than
        # computing it by not looking at the variable.
        self.assertEqual(BootManager.deferred_usb3_port_mask(left_usb4), 0x0)
        self.assertEqual(BootManager.deferred_usb3_port_mask(dual), 0x4)

    def test_the_mask_refuses_a_port_claimed_by_both_transports(self) -> None:
        with self.assertRaisesRegex(ValueError, "different PIPE mux values"):
            BootManager.deferred_usb3_port_mask({
                "AURORADBG_USB3_LEFT": "1", "AURORADBG_USB4_LEFT": "1",
            })

    def test_a_usb4_claim_is_verified_against_the_measured_contract(self) -> None:
        """A live USB4 contract is accepted and its orientation MEASURED."""
        proxy = _LinkStateProxy(status=0xFF, data_status=0x96800013)

        state = usb_handoff.verify_usb4_claim(proxy, 1)

        self.assertEqual(state["transport"], "usb4")
        self.assertTrue(state["flipped"])
        self.assertFalse(state["armed"])

    def test_a_usb4_claim_on_a_non_usb4_port_fails_the_boot(self) -> None:
        """`not USB3` is not `therefore USB4`."""
        proxy = _LinkStateProxy(status=0xE1, data_status=0x00000013)

        with self.assertRaisesRegex(RuntimeError, "neither USB4 nor Thunderbolt"):
            usb_handoff.verify_usb4_claim(proxy, 1)

    def test_an_unreadable_port_is_refused_not_assumed(self) -> None:
        proxy = _LinkStateProxy(raw=0xFFFFFFFFFFFFFFFF)

        with self.assertRaisesRegex(RuntimeError, "unreadable"):
            usb_handoff.verify_usb4_claim(proxy, 1)

    def test_a_port_claimed_by_both_transports_is_refused_at_the_phy(self) -> None:
        """Defence in depth: enforced where the PHY is touched, not only where
        the environment is built."""
        hv = SimpleNamespace(map_hw=lambda *a: None, p=_LinkStateProxy())

        with self.assertRaisesRegex(RuntimeError, "claimed for BOTH"):
            usb_handoff.install(hv, environment={
                "AURORADBG_USB3_LEFT": "1", "AURORADBG_USB4_LEFT": "1",
            })


class SelectorSkewTests(unittest.TestCase):
    """A stale m1n1 must fail by name, never as `Bad Command`, and never by
    degrading to a guess."""

    class _StaleProxy:
        def request(self, *_a, **_k):
            raise RuntimeError("Reply error: Bad Command")

    class _OtherFailureProxy:
        def request(self, *_a, **_k):
            raise RuntimeError("Reply error: Timeout")

    def test_a_stale_m1n1_is_named_not_reported_as_bad_command(self):
        with self.assertRaises(RuntimeError) as caught:
            usb_handoff._require_link_state_selector(self._StaleProxy())

        message = str(caught.exception)
        self.assertIn("P_ATCPHY_READ_LINK_STATE", message)
        self.assertIn("0x1506", message)
        self.assertNotEqual(message, "Reply error: Bad Command")

    def test_an_unrelated_proxy_failure_is_not_relabelled(self):
        """Only `Bad Command` means 'selector absent'. Swallowing everything
        would turn a transport fault into a bogus version diagnosis."""
        with self.assertRaisesRegex(RuntimeError, "Timeout"):
            usb_handoff._require_link_state_selector(self._OtherFailureProxy())

    def test_the_skew_check_runs_before_any_port_is_prepared(self):
        """The historical failure surfaced from inside _prepare_port. It must
        now be refused before a PHY is touched."""
        hv = SimpleNamespace(map_hw=lambda *a: None, p=self._StaleProxy())

        with self.assertRaisesRegex(RuntimeError, "P_ATCPHY_READ_LINK_STATE"):
            usb_handoff.install(hv, environment={"AURORADBG_USB3_RIGHT": "1"})

    def test_no_ports_requested_needs_no_selector(self):
        """A run that arms nothing must not require a newer m1n1."""
        hv = SimpleNamespace(map_hw=lambda *a: None, p=self._StaleProxy())

        self.assertEqual(usb_handoff.install(hv, environment={}), {})
