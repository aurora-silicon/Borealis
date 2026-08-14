#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pin the durable evidence boundary around AppleDisplay's DCP takeover.

AppleDisplay 0.5.3.0 flushed ADST at DART_ADOPT immediately before calling
AppleDisplayRtkitPlatformBoot.  If boot failed and the subsequent release
also failed, StartDevice returned that cleanup status while the only durable
record remained STATUS_PENDING and carried neither result.  That exact shape
was measured on J414s as a boot-time Code 43.

This source contract does not guess at a firmware fix.  It proves the next
hardware run will preserve both raw statuses before any failure return.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
DRIVER = REPO / "drivers/AppleDisplay/AppleDisplay.c"
HEADER = REPO / "drivers/AppleDisplay/AppleDisplayStartTelemetry.h"
PLATFORM = REPO / "drivers/AppleDisplay/AppleDisplayRtkitPlatform.c"


def function_body(text: str, name: str) -> str:
    match = re.search(r"\b" + re.escape(name) + r"\s*\([^;]*?\)\s*\{", text, re.S)
    if match is None:
        raise AssertionError(f"could not locate {name}")
    start = match.end()
    depth = 1
    for index in range(start, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[start:index]
    raise AssertionError(f"unterminated {name}")


class DcpFailureTelemetry(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.driver = DRIVER.read_text()
        cls.header = HEADER.read_text()
        cls.platform = PLATFORM.read_text()
        cls.start = function_body(cls.driver, "AppleDisplayStartDevice")
        cls.boot = function_body(
            cls.platform, "AppleDisplayRtkitPlatformBoot"
        )
        cls.initialize = function_body(
            cls.driver, "AppleDisplayInitializeStartTelemetry"
        )

    def test_v3_and_v4_prefixes_survive_the_v5_append(self) -> None:
        self.assertIn("APPLE_DISPLAY_START_TELEMETRY_VERSION 5u", self.header)
        takeover = self.header.index("int32_t dcp_takeover_status;")
        cleanup = self.header.index("int32_t dcp_cleanup_status;")
        dcpep_ready = self.header.index("uint32_t dcpep_ready;")
        dcpep_status = self.header.index("int32_t dcpep_init_status;")
        dcpep_core_status = self.header.index("int32_t dcpep_core_status;")
        dcpep_first_payload = self.header.index("uint64_t dcpep_first_payload;")
        legacy_tail = self.header.index("uint32_t swap_complete_layout;")
        self.assertLess(legacy_tail, takeover)
        self.assertLess(takeover, cleanup)
        self.assertLess(cleanup, dcpep_ready)
        self.assertLess(dcpep_ready, dcpep_status)
        self.assertLess(dcpep_status, dcpep_core_status)
        self.assertLess(dcpep_core_status, dcpep_first_payload)

    def test_never_attempted_is_distinct_from_success(self) -> None:
        self.assertRegex(
            self.initialize,
            r"dcp_takeover_status\s*=\s*\n?\s*\(int32_t\)STATUS_NOT_SUPPORTED",
        )
        self.assertRegex(
            self.initialize,
            r"dcp_cleanup_status\s*=\s*\n?\s*\(int32_t\)STATUS_NOT_SUPPORTED",
        )
        self.assertIn(
            "APPLE_DISPLAY_DCPEP_CORE_NOT_ATTEMPTED", self.initialize
        )

    def test_boot_result_is_recorded_immediately(self) -> None:
        boot = self.start.index("AppleDisplayRtkitPlatformBoot")
        record = self.start.index("dcp_takeover_status", boot)
        branch = self.start.index("if (NT_SUCCESS(Status))", record)
        self.assertLess(boot, record)
        self.assertLess(record, branch)

    def test_dcpep_follows_rtkit_and_precedes_iboot_like_reference(self) -> None:
        rtkit = self.boot.index("asi_dcp_rtkit_transport_boot")
        dcpep = self.boot.index("ASI_DCPEP_ENDPOINT", rtkit)
        iboot = self.boot.index("ASI_DCP_IB_ENDPOINT", dcpep)
        afk = self.boot.index("NTASI_AFK_STATE_STARTED", iboot)
        discover = self.boot.index("asi_dcp_iboot_runtime_discover", afk)
        power = self.boot.index("AppleDisplayIbootSetPower", discover)
        hpd_ready = self.boot.index(
            "if (!Hpd || Platform->TimingCount == 0", power
        )
        timing = self.boot.index("APPLE_DISPLAY_DCP_BOOT_TIMING", hpd_ready)
        self.assertLess(rtkit, dcpep)
        self.assertLess(dcpep, iboot)
        self.assertLess(iboot, afk)
        self.assertLess(afk, discover)
        self.assertLess(discover, power)
        self.assertLess(power, hpd_ready)
        self.assertLess(hpd_ready, timing)

    def test_cleanup_failure_is_flushed_before_return(self) -> None:
        release = self.start.index("AppleDisplayDcpPlatformRelease", self.start.index("opt-in DCP takeover failed"))
        record = self.start.index("dcp_cleanup_status", release)
        publish = self.start.index("AppleDisplayPublishStartTelemetry", record)
        failure = self.start.index("if (!NT_SUCCESS(ReleaseStatus))", publish)
        returned = self.start.index("return ReleaseStatus;", failure)
        self.assertLess(release, record)
        self.assertLess(record, publish)
        self.assertLess(publish, failure)
        self.assertLess(failure, returned)
        publish_call = self.start[publish:failure]
        self.assertIn("NT_SUCCESS(ReleaseStatus) ? STATUS_PENDING : ReleaseStatus", publish_call)
        self.assertIn("TRUE", publish_call, "failure evidence must be flushed")


if __name__ == "__main__":
    unittest.main()
