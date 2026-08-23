# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT

from __future__ import annotations

import importlib.util
import os
import pathlib
import shutil
import struct
import subprocess
import tempfile
import unittest


DRIVER_ROOT = pathlib.Path(__file__).resolve().parents[1]
REPO_ROOT = DRIVER_ROOT.parents[1]
BUILD_SCRIPT = (
    REPO_ROOT / "tools" / "internal" / "driver" /
    "build-aurora-usb-bot-package-macos.sh"
)

# The script under test is #!/bin/zsh. On a host without zsh, subprocess raises
# FileNotFoundError for the missing interpreter rather than for the script, so
# say what is actually missing. The macOS CI leg has zsh and runs these.
ZSH = shutil.which("zsh")
requires_zsh = unittest.skipIf(
    ZSH is None, "build-aurora-usb-bot-package-macos.sh needs zsh")
SPEC = importlib.util.spec_from_file_location(
    "aurora_usb_bot_package_gate", DRIVER_ROOT / "validate-package.py"
)
MODULE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(MODULE)


def device_descriptor() -> bytes:
    return struct.pack(
        "<BBHBBBBHHHBBBB",
        18,
        1,
        0x0320,
        0,
        0,
        0,
        9,
        0x310E,
        0x3930,
        0x0100,
        1,
        2,
        3,
        1,
    )


def bot_configuration() -> bytes:
    interface = bytes((9, 4, 0, 0, 2, 8, 6, 0x50, 0))
    endpoint_out = struct.pack("<BBBBHB", 7, 5, 0x01, 2, 1024, 0)
    endpoint_in = struct.pack("<BBBBHB", 7, 5, 0x82, 2, 1024, 0)
    total = 9 + len(interface) + len(endpoint_out) + len(endpoint_in)
    header = struct.pack("<BBHBBBBB", 9, 2, total, 1, 1, 0, 0x80, 0)
    return header + interface + endpoint_out + endpoint_in


@requires_zsh
class PackageTests(unittest.TestCase):
    def test_template_is_exact_id_and_has_no_protocol_claim(self) -> None:
        text = (DRIVER_ROOT / "AuroraUsbBot.inx").read_text(encoding="utf-8")
        self.assertIn(r"USB\VID_310E&PID_3930", text)
        self.assertNotIn("Prot_50", text)
        self.assertNotIn("Class_08", text)
        self.assertNotIn(".sys", text.casefold())

    def test_builds_inf_only_candidate_package(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            output = pathlib.Path(temporary) / "package"
            subprocess.run(
                [str(BUILD_SCRIPT), "--out", str(output)],
                cwd=REPO_ROOT,
                check=True,
                text=True,
                capture_output=True,
            )
            self.assertTrue((output / "AuroraUsbBot.inf").is_file())
            self.assertTrue((output / "AuroraUsbBot.cdf").is_file())
            self.assertTrue((output / "PACKAGE-STATIC-VALIDATION.json").is_file())
            self.assertTrue((output / "DESCRIPTOR-GATE-REQUIRED.txt").is_file())
            self.assertFalse(any(output.rglob("*.sys")))
            result = MODULE.validate(
                output / "AuroraUsbBot.inf",
                output / "AuroraUsbBot.cdf",
                output,
            )
            self.assertEqual(result["binary_payloads"], [])

    def test_validator_rejects_protocol_compatible_match(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            output = pathlib.Path(temporary) / "package"
            subprocess.run(
                [str(BUILD_SCRIPT), "--out", str(output)],
                cwd=REPO_ROOT,
                check=True,
                text=True,
                capture_output=True,
            )
            inf = output / "AuroraUsbBot.inf"
            inf.write_text(
                inf.read_text(encoding="utf-8")
                + "\n%DeviceDesc%=AuroraUsbBot_Install,"
                + r"USB\Class_08&SubClass_06&Prot_50"
                + "\n",
                encoding="utf-8",
            )
            with self.assertRaisesRegex(MODULE.PackageError, "protocol-compatible"):
                MODULE.validate(inf, output / "AuroraUsbBot.cdf", output)

    def test_validator_rejects_sys_payload(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            output = pathlib.Path(temporary) / "package"
            subprocess.run(
                [str(BUILD_SCRIPT), "--out", str(output)],
                cwd=REPO_ROOT,
                check=True,
                text=True,
                capture_output=True,
            )
            (output / "forbidden.sys").write_bytes(b"not a driver")
            with self.assertRaisesRegex(MODULE.PackageError, "binary payloads"):
                MODULE.validate(
                    output / "AuroraUsbBot.inf",
                    output / "AuroraUsbBot.cdf",
                    output,
                )

    def test_validator_rejects_non_arm64_models_section(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            output = pathlib.Path(temporary) / "package"
            subprocess.run(
                [str(BUILD_SCRIPT), "--out", str(output)],
                cwd=REPO_ROOT,
                check=True,
                text=True,
                capture_output=True,
            )
            inf = output / "AuroraUsbBot.inf"
            inf.write_text(
                inf.read_text(encoding="utf-8")
                + "\n[Models.NTAMD64]\n"
                + r"%DeviceDesc%=AuroraUsbBot_Install,USB\VID_310E&PID_3930"
                + "\n",
                encoding="utf-8",
            )
            with self.assertRaisesRegex(MODULE.PackageError, "ARM64 models section"):
                MODULE.validate(inf, output / "AuroraUsbBot.cdf", output)

    def test_validator_rejects_extra_catalog_member(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            output = pathlib.Path(temporary) / "package"
            subprocess.run(
                [str(BUILD_SCRIPT), "--out", str(output)],
                cwd=REPO_ROOT,
                check=True,
                text=True,
                capture_output=True,
            )
            cdf = output / "AuroraUsbBot.cdf"
            cdf.write_text(
                cdf.read_text(encoding="utf-8")
                + "<HASH>forbidden.sys=forbidden.sys\n",
                encoding="utf-8",
            )
            with self.assertRaisesRegex(MODULE.PackageError, "catalog must hash only"):
                MODULE.validate(output / "AuroraUsbBot.inf", cdf, output)

    def test_deployment_ready_build_requires_descriptors(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            output = pathlib.Path(temporary) / "package"
            result = subprocess.run(
                [str(BUILD_SCRIPT), "--out", str(output), "--deployment-ready"],
                cwd=REPO_ROOT,
                check=False,
                text=True,
                capture_output=True,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("requires --device-descriptor", result.stderr)

    def test_deployment_ready_build_records_passed_descriptor_gate(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            temporary_path = pathlib.Path(temporary)
            output = temporary_path / "package"
            device = temporary_path / "device.bin"
            configuration = temporary_path / "configuration.bin"
            device.write_bytes(device_descriptor())
            configuration.write_bytes(bot_configuration())
            subprocess.run(
                [
                    str(BUILD_SCRIPT),
                    "--out",
                    str(output),
                    "--deployment-ready",
                    "--device-descriptor",
                    str(device),
                    "--configuration-descriptor",
                    str(configuration),
                ],
                cwd=REPO_ROOT,
                check=True,
                text=True,
                capture_output=True,
            )
            self.assertTrue((output / "DESCRIPTOR-GATE.json").is_file())
            self.assertFalse((output / "DESCRIPTOR-GATE-REQUIRED.txt").exists())
            self.assertFalse(any(output.rglob("*.sys")))


if __name__ == "__main__":
    unittest.main()
