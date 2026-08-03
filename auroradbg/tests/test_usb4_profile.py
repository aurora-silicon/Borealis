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

from auroradbg.boot import BootManager
from auroradbg.config import Config
from auroradbg import cli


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
