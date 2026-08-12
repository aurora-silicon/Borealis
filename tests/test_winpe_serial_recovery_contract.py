from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
AGENT = (ROOT / "tools/winpe-serial/aurora-winpe-agent.c").read_text()
BUILDER = (ROOT / "tools/build-j414s-serial-recovery-winpe.sh").read_text()
LAUNCH = (
    ROOT / "integration/hardware/m2-pro/serial-recovery/launch.cmd"
).read_text()


class WinpeSerialRecoveryContractTests(unittest.TestCase):
    def test_agent_authenticates_and_bounds_every_execution(self):
        for token in (
            "BCRYPT_ALG_HANDLE_HMAC_FLAG",
            "constant_time_hex_equal",
            "strcmp(fields[1], g_session)",
            "MAX_REQUEST_BYTES 65536u",
            "OUTPUT_LIMIT (16u * 1024u * 1024u)",
            "JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE",
            "TerminateJobObject(job, 124u)",
            'strcmp(verb, "CMD")',
            'strcmp(verb, "PS")',
            'drain_pipe(stdout_read, sequence, "OUT"',
            'drain_pipe(stderr_read, sequence, "ERR"',
            "send_done(sequence",
        ):
            self.assertIn(token, AGENT)
        self.assertLess(
            AGENT.index("constant_time_hex_equal"),
            AGENT.index("field_count = split_fields"),
        )
        self.assertLess(
            AGENT.index("field_count = split_fields"),
            AGENT.index("execute_command(sequence"),
        )

    def test_builder_reuses_verified_full_windows_driver_and_reads_back(self):
        for token in (
            "verify-apple-serial-package.sh",
            "build/apple-serial-stage",
            "AppleSerial.inf",
            "AppleSerial.sys",
            "AppleSerial.cat",
            "wimlib-imagex verify",
            "wimlib-imagex extract",
            "cmp -s",
            "chmod 600",
            "WINPE_BOOT_BCD",
        ):
            self.assertIn(token, BUILDER)
        self.assertNotIn("qemu-system", BUILDER.lower())
        self.assertNotIn("aic-hal-candidate", BUILDER)

    def test_launch_trusts_package_before_drvload_and_agent(self):
        trust = LAUNCH.index("certutil.exe -addstore")
        load = LAUNCH.index("drvload.exe")
        agent = LAUNCH.rindex('"%ROOT%\\aurora-winpe-agent.exe"')
        self.assertLess(trust, load)
        self.assertLess(load, agent)
        self.assertIn("AppleSerial\\AppleSerial.inf", LAUNCH)
        self.assertNotIn("shutdown", LAUNCH.lower())
        self.assertNotIn("wpeutil reboot", LAUNCH.lower())


if __name__ == "__main__":
    unittest.main()
