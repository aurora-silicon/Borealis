#!/usr/bin/env python3
"""Lock AppleDisplay to the proven disp0/iBoot reply semantics."""

from __future__ import annotations

import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
PLATFORM = REPO / "drivers" / "AppleDisplay" / "AppleDisplayRtkitPlatform.c"
RUNTIME = REPO / "drivers" / "AppleDcp" / "AppleDcpIbootRuntimeCore.c"


class AppleDisplayIbootReplyContractTests(unittest.TestCase):
    def test_write_only_commands_use_no_response_runtime(self) -> None:
        source = PLATFORM.read_text(encoding="utf-8")
        helper_start = source.index("static NTSTATUS AppleDisplayIbootCommandNoPayload")
        helper_end = source.index("static NTSTATUS AppleDisplayIbootCommand(", helper_start)
        helper = source[helper_start:helper_end]

        self.assertIn("asi_dcp_iboot_runtime_command_no_response", helper)
        self.assertNotIn("ResponseSize", helper)

    def test_hpd_length_is_total_message_length(self) -> None:
        source = PLATFORM.read_text(encoding="utf-8")
        boot_start = source.index("NTSTATUS AppleDisplayRtkitPlatformBoot(")
        boot = source[boot_start:]

        self.assertIn("ReplyLength != ResponseSize", boot)
        self.assertNotIn(
            "ReplyLength + ASI_DCP_IB_RXHDR_SIZE != ResponseSize", boot
        )

    def test_runtime_accepts_exact_zero_length_write_reply(self) -> None:
        source = RUNTIME.read_text(encoding="utf-8")

        self.assertIn("no_response != 0 && rx_length == 0", source)
        self.assertIn("reply_length != rx_length", source)


if __name__ == "__main__":
    unittest.main()
