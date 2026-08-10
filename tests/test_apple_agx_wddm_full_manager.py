#!/usr/bin/env python3
"""Contracts for the bounded NTAS0024 AppleAgxWddm deployment tool."""

import json
from pathlib import Path
import shutil
import struct
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = (
    ROOT
    / "integration"
    / "hardware"
    / "m2-pro"
    / "agx-wddm"
    / "manage-apple-agx-wddm-full.ps1"
)


def region(text: str, start: str, end: str) -> str:
    begin = text.index(start)
    return text[begin:text.index(end, begin)]


class AppleAgxWddmFullManagerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.text = SCRIPT.read_text()

    def test_candidate_identity_is_fully_pinned(self):
        for value in (
            '"0.1.132.0"',
            '"08/10/2026"',
            '"ACPI\\NTAS0024"',
            '"6de5ab6a0cdbcc0aac376e4aeba9be7c0d46c8026158542458347fe03feb264e"',
            '"fa0e3c00166290290448ced28f48875d0df571901ed602ceb9e50058c2d46a2a"',
            '"c4e15c574ce8056e734758ea15d89f6dcc97ede951e81803a092ed4f359a87a0"',
            '"7e65e6c827bfce6b3269d9872e32af27466340a5b6af0486ebc27a6a842f0340"',
            '"bd70a72b46b990db5c0a8e3f5dbf7b21e1e1a5e863ab354dc97132401eb55ca2"',
            '"9d8d23a9a212b329f1d9375520366d32bb810b90de01dc7d89fbd3df86b85121"',
            '"397cc4d6937d97b2b606ceed64027d716c2886eed5f2ccdc9c8b21e1aaee754e"',
            '"e3d4e25b14f15c85b4a9e8405fadf6858f8ca2aa5607b1d3214d58c0e2a73e4f"',
        ):
            self.assertIn(value, self.text)
        self.assertIn("Get-FileHash -LiteralPath $path -Algorithm SHA256", self.text)
        self.assertIn("Get-AuthenticodeSignature -LiteralPath $signedPath", self.text)
        self.assertIn("Windows OEM Test Cert 2017 (TEST ONLY)", self.text)
        self.assertNotIn("AuroraDList.dll", self.text)

    def test_stage_is_store_only_and_install_is_explicit(self):
        stage = region(self.text, '"StagePackage" {', '"InstallNtas0024" {')
        install = region(self.text, '"InstallNtas0024" {', '"Status" {')
        self.assertIn('"/add-driver"', stage)
        self.assertNotIn('"/install"', stage)
        self.assertIn('"/add-driver"', install)
        self.assertIn('"/install"', install)
        self.assertIn("Assert-NoRootProbeDevice", install)
        self.assertIn("$legacyBefore = @(Get-LegacyBindingSnapshot)", install)
        self.assertIn("$legacyAfter = @(Get-LegacyBindingSnapshot)", install)
        self.assertIn("Ntas0023Unchanged = $true", install)
        self.assertIn("Set-ExactVulkanIcdRegistration", install)

    def test_install_enables_only_the_exact_vulkan_icd(self):
        icd = region(
            self.text,
            "function Set-ExactVulkanIcdRegistration",
            "function Invoke-PnpUtil",
        )
        self.assertIn("SOFTWARE\\Khronos\\Vulkan\\Drivers", icd)
        self.assertIn("asahi_d3dkmt_icd", icd)
        self.assertIn('$script:ExpectedHashes["vulkan_asahi.dll"]', icd)
        self.assertIn("Get-FileHash -LiteralPath $dll -Algorithm SHA256", icd)
        self.assertIn("if ($enable) { 0 } else { 1 }", icd)
        self.assertIn("$exact -ne 1", icd)

    def test_no_driver_package_or_legacy_device_is_removed(self):
        lowered = self.text.lower()
        self.assertNotIn("/delete-driver", lowered)
        self.assertNotIn("remove-pnpdevice", lowered)
        self.assertNotIn("devcon", lowered)
        # The only registry deletion operation is the four named telemetry
        # values, and it is a separate explicit action guarded by mode zero.
        clear = region(self.text, "function Clear-FirstResult", "function Emit-Result")
        self.assertEqual(clear.count("Remove-ItemProperty"), 1)
        self.assertIn("$script:FullResultName, $script:FullResultValidName,", clear)
        self.assertIn("$script:FirmwareBootTraceName", clear)
        self.assertIn("$script:AscBootTraceName", clear)
        self.assertIn("if ($mode -ne 0)", clear)

    def test_device_and_class_key_resolution_is_dynamic_and_bounded(self):
        resolver = region(self.text, "function Get-EnumDevice", "function Get-LegacyBindingSnapshot")
        self.assertIn("Expected exactly one $HardwareId instance", resolver)
        self.assertIn("$hardwareIds -notcontains $HardwareId", resolver)
        self.assertIn("$driverRelative", resolver)
        self.assertIn("Control\\Class\\", resolver)
        self.assertIn("[0-9]{4}", resolver)
        self.assertIn("MatchingDeviceId", resolver)
        self.assertIn("DriverVersion", resolver)

    def test_native_operations_have_a_real_deadline(self):
        native = region(self.text, "function Invoke-NativeBounded", "function Get-EnumDevice")
        self.assertIn("WaitForExit($NativeTimeoutSeconds * 1000)", native)
        self.assertIn("$process.Kill()", native)
        self.assertIn("ReadToEndAsync()", native)
        self.assertIn("$AllowedExitCodes -notcontains $exitCode", native)
        self.assertNotIn("Start-Sleep", self.text)

    def test_install_accepts_documented_pnputil_completion_codes(self):
        install = region(self.text, '"InstallNtas0024" {', '"Status" {')
        self.assertIn("-AllowedExitCodes @(0, 259, 3010)", install)

    def test_mode_two_is_fresh_one_attempt_and_restores_mode_zero(self):
        full = region(self.text, '"SetMode2AndRestart" {', '"DecodeFirstResult" {')
        order = [
            full.index("Assert-NoCommittedFirstResult"),
            full.index("Set-StartMode -Mode 2"),
            full.index("Restart-ExactDevice"),
            full.index("finally"),
            full.index("Set-StartMode -Mode 0"),
        ]
        self.assertEqual(order, sorted(order))
        self.assertIn("NextStartMode = 0", full)
        self.assertIn("FirstResultWasPreserved = $true", full)

    def test_registry_decoder_requires_valid_last_commit_before_binary(self):
        reader = region(self.text, "function Read-CommittedFullStartResult", "function Get-Status")
        order = [
            reader.index("FullResultValidName"),
            reader.index("$marker -ne $script:FullResultCommit"),
            reader.index("FullResultName"),
            reader.index("Convert-FullStartRecord"),
        ]
        self.assertEqual(order, sorted(order))
        decoder = region(self.text, "function Convert-FullStartRecord", "function Convert-HexToBytes")
        for contract in (
            "$Bytes.Length -ne 48",
            "$magic -ne [uint32]0x46574741",
            "$version -ne 1",
            "$structSize -ne 48",
            "$startMode -ne 2",
            "$stageCount -ne 9",
            "$reserved -ne 0",
            "$acquiredMask -shr 9",
            "$failedStage -ge 9",
        ):
            self.assertIn(contract, decoder)

    def test_firmware_trace_action_and_112_byte_contract_are_explicit(self):
        self.assertIn('"DecodeFirmwareBootTrace",', self.text)
        self.assertIn('"DecodeFirmwareBootTrace" {', self.text)
        reader = region(self.text, "function Read-FirmwareBootTrace", "function Get-Status")
        self.assertIn("$script:FirmwareBootTraceName", reader)
        self.assertIn("Convert-FirmwareBootTraceRecord", reader)
        decoder = region(
            self.text,
            "function Convert-FirmwareBootTraceRecord",
            "function Convert-HexToBytes",
        )
        for contract in (
            "$Bytes.Length -ne 112",
            "$magic -ne [uint32]0x54465741",
            "$version -ne 1",
            "$structSize -ne 112",
            "$valid -ne 1",
            "$reserved -ne 0",
            "$bootStep -ge [uint32]$script:RtkitBootStepNames.Count",
            "$firmwareFlags -shr $script:FirmwareFlagNames.Count",
            "$lastRxEndpoint -gt 255",
            "$runtimeBooted -gt 1",
            "$syncFailures -gt $syncCalls",
        ):
            self.assertIn(contract, decoder)

    def test_asc_trace_action_and_112_byte_contract_are_explicit(self):
        self.assertIn('"DecodeAscBootTrace",', self.text)
        self.assertIn('"DecodeAscBootTrace" {', self.text)
        reader = region(self.text, "function Read-AscBootTrace", "function Get-Status")
        self.assertIn("$script:AscBootTraceName", reader)
        self.assertIn("Convert-AscBootTraceRecord", reader)
        decoder = region(
            self.text,
            "function Convert-AscBootTraceRecord",
            "function Convert-HexToBytes",
        )
        for contract in (
            "$Bytes.Length -ne 112",
            "$magic -ne [uint32]0x54534141",
            "$version -ne 1",
            "$structSize -ne 112",
            "$valid -ne 1",
            "$reservedHeader -ne 0",
            "$reservedTail -ne 0",
            "$sampleFlags -shr 3",
            "$sampleFlags -band 1",
            "$terminalSampled -and -not $postSampled",
            "post-release fields are nonzero without the sample flag",
            "terminal fields are nonzero without the sample flag",
        ):
            self.assertIn(contract, decoder)

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_asc_trace_decodes_release_and_terminal_state_exactly(self):
        fields = [
            0x54534141, 1, 112, 1, 7, 0,
            0, 2, 0x00020001, 0x00020001,
            0x10, 1, 0x00020001, 0x00100101,
            0x10, 1, 0x00020001, 0x00021101,
            0x00040044, 0x000000FF, 0x000000FF,
            0x00040044, 0x000000FF, 0x000000FF,
            0, 0x00070001, 0x00070001, 0,
        ]
        raw = struct.pack("<28I", *fields)
        self.assertEqual(len(raw), 112)
        completed = subprocess.run(
            [
                shutil.which("pwsh"),
                "-NoLogo",
                "-NoProfile",
                "-File",
                str(SCRIPT),
                "-Action",
                "DecodeAscBootTrace",
                "-TelemetryHex",
                raw.hex(),
                "-Json",
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        decoded = json.loads(completed.stdout)
        self.assertEqual(decoded["Magic"], "AAST")
        self.assertEqual(decoded["Version"], 1)
        self.assertEqual(decoded["StructSize"], 112)
        self.assertEqual(
            decoded["ActiveSamples"],
            ["pre-release", "post-release", "boot-terminal"],
        )
        self.assertFalse(decoded["PreRelease"]["CpuControl"]["StartRequested"])
        self.assertTrue(decoded["PreRelease"]["CpuStatus"]["Stopped"])
        self.assertEqual(decoded["PreRelease"]["PmgrGpx"]["Minimum"], 4)
        self.assertEqual(decoded["PreRelease"]["PmgrGpx"]["Actual"], 4)
        self.assertTrue(decoded["PostRelease"]["CpuControl"]["StartRequested"])
        self.assertTrue(decoded["PostRelease"]["CpuStatus"]["Running"])
        self.assertTrue(decoded["PostRelease"]["I2aControl"]["Readable"])
        self.assertEqual(decoded["PostRelease"]["I2aControl"]["FifoCount"], 1)
        self.assertEqual(decoded["PostRelease"]["SgxPoke"], "0x00070001")
        terminal = decoded["BootTerminal"]
        self.assertTrue(terminal["CpuStatus"]["Running"])
        self.assertEqual(terminal["I2aControl"]["ReadPointer"], 1)
        self.assertEqual(terminal["I2aControl"]["WritePointer"], 1)
        self.assertTrue(terminal["I2aControl"]["Drained"])
        self.assertEqual(
            decoded["Assessment"],
            "CPU_STATUS.RUNNING is set and I2A is empty/drained at terminal",
        )

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_asc_trace_decoder_rejects_bad_size_flags_and_reserved_fields(self):
        fields = [
            0x54534141, 1, 112, 1, 7, 0,
            0, 2, 0x00020001, 0x00020001,
            0x10, 1, 0x00020001, 0x00100101,
            0x10, 1, 0x00020001, 0x00021101,
            0x00040044, 0x000000FF, 0x000000FF,
            0x00040044, 0x000000FF, 0x000000FF,
            0, 0x00070001, 0x00070001, 0,
        ]
        valid = struct.pack("<28I", *fields)
        cases = {"short": valid[:-1]}
        for name, index, replacement in (
            ("bad-magic", 0, 0),
            ("bad-version", 1, 2),
            ("not-valid", 3, 0),
            ("unknown-flags", 4, 1 << 3),
            ("missing-pre", 4, 2),
            ("terminal-without-post", 4, 5),
            ("reserved-header", 5, 1),
            ("reserved-tail", 27, 1),
        ):
            mutated = fields.copy()
            mutated[index] = replacement
            cases[name] = struct.pack("<28I", *mutated)
        no_post = fields.copy()
        no_post[4] = 1
        cases["post-fields-without-flag"] = struct.pack("<28I", *no_post)
        no_terminal = fields.copy()
        no_terminal[4] = 3
        cases["terminal-fields-without-flag"] = struct.pack("<28I", *no_terminal)

        for name, record in cases.items():
            with self.subTest(name=name):
                completed = subprocess.run(
                    [
                        shutil.which("pwsh"),
                        "-NoLogo",
                        "-NoProfile",
                        "-File",
                        str(SCRIPT),
                        "-Action",
                        "DecodeAscBootTrace",
                        "-TelemetryHex",
                        record.hex(),
                        "-Json",
                    ],
                    check=False,
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(completed.returncode, 0)

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_live_016_firmware_trace_decodes_exactly(self):
        raw = (
            "41574654010000007000000001000000EAFFFFFFB50000C0"
            "000000000000000003000000400D03000000000000000000"
            "000000000000000000000000000000000000000000000000"
            "000000000000000000000000400D03000000000000000000"
            "01110200000000000000000000000000"
        )
        self.assertEqual(len(bytes.fromhex(raw)), 112)
        completed = subprocess.run(
            [
                shutil.which("pwsh"),
                "-NoLogo",
                "-NoProfile",
                "-File",
                str(SCRIPT),
                "-Action",
                "DecodeFirmwareBootTrace",
                "-TelemetryHex",
                raw,
                "-Json",
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        decoded = json.loads(completed.stdout)
        self.assertEqual(decoded["Magic"], "AWFT")
        self.assertEqual(decoded["StructSize"], 112)
        self.assertEqual(decoded["RtkitResult"]["Signed"], -22)
        self.assertEqual(decoded["RtkitResult"]["Name"], "ERR_TIMEOUT")
        self.assertEqual(decoded["PlatformStatus"]["Hex"], "0xC00000B5")
        self.assertEqual(decoded["PlatformStatus"]["Name"], "STATUS_IO_TIMEOUT")
        self.assertEqual(decoded["ReleaseStatus"]["Name"], "STATUS_SUCCESS")
        self.assertEqual(decoded["FirmwareFlags"], "0x00000000")
        self.assertEqual(decoded["BootStep"], 3)
        self.assertEqual(decoded["BootStepName"], "WAIT_HELLO")
        self.assertEqual(decoded["PollAttempts"], 200000)
        self.assertEqual(decoded["MessagesReceived"], 0)
        self.assertEqual(decoded["MessagesSent"], 0)
        self.assertEqual(decoded["LastSyncStatus"]["Name"], "STATUS_SUCCESS")
        self.assertEqual(decoded["SyncCalls"], 200000)
        self.assertEqual(decoded["SyncFailures"], 0)
        self.assertEqual(decoded["DirectFallbackMessages"], 0)
        self.assertFalse(decoded["RuntimeBooted"])
        self.assertFalse(decoded["RuntimeCrashed"])
        control = decoded["RawI2aControl"]
        self.assertEqual(control["Hex"], "0x00021101")
        self.assertEqual(control["FifoCount"], 0)
        self.assertEqual(control["ReadPointer"], 1)
        self.assertEqual(control["WritePointer"], 1)
        self.assertTrue(control["Empty"])
        self.assertFalse(control["Consumable"])
        self.assertTrue(control["Drained"])
        self.assertEqual(
            control["ReceiveDecision"],
            "EMPTY bit set: do not read RECV0/RECV1",
        )

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_firmware_trace_decoder_rejects_bad_size_and_v1_invariants(self):
        fmt = "<IIIIiiiIIIIIIIIIQQiIIIIIII"
        fields = [
            0x54465741, 1, 112, 1,
            -22, -1073741643, 0,
            0, 3, 200000, 0, 0, 0, 0, 0, 0,
            0, 0,
            0, 200000, 0, 0, 0x21101, 0, 0, 0,
        ]
        valid = struct.pack(fmt, *fields)
        cases = {"short": valid[:-1]}
        for name, index, replacement in (
            ("bad-magic", 0, 0),
            ("not-valid", 3, 0),
            ("unknown-result", 4, -19),
            ("bad-boot-step", 8, 14),
            ("unknown-flags", 7, 1 << 13),
            ("noncanonical-booted", 23, 2),
            ("nonzero-reserved", 25, 1),
        ):
            mutated = fields.copy()
            mutated[index] = replacement
            cases[name] = struct.pack(fmt, *mutated)

        for name, record in cases.items():
            with self.subTest(name=name):
                completed = subprocess.run(
                    [
                        shutil.which("pwsh"),
                        "-NoLogo",
                        "-NoProfile",
                        "-File",
                        str(SCRIPT),
                        "-Action",
                        "DecodeFirmwareBootTrace",
                        "-TelemetryHex",
                        record.hex(),
                        "-Json",
                    ],
                    check=False,
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(completed.returncode, 0)

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_decoder_preserves_exact_statuses_and_stage_ownership(self):
        record = struct.pack(
            "<IIIIiIIiiiII",
            0x46574741,
            1,
            48,
            2,
            -5,
            5,
            0x1F,
            -1073741643,  # 0xc00000b5
            -1073741435,  # 0xc0000185
            -1073741823,  # 0xc0000001
            9,
            0,
        )
        completed = subprocess.run(
            [
                shutil.which("pwsh"),
                "-NoLogo",
                "-NoProfile",
                "-File",
                str(SCRIPT),
                "-Action",
                "DecodeHex",
                "-TelemetryHex",
                record.hex(),
                "-Json",
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        decoded = json.loads(completed.stdout)
        self.assertEqual(decoded["FailedStageName"], "asc-cpu")
        self.assertEqual(decoded["AcquiredMask"], "0x0000001F")
        self.assertEqual(decoded["BackendStatus"]["Hex"], "0xC00000B5")
        self.assertEqual(decoded["StartBackendStatus"]["Hex"], "0xC0000185")
        self.assertEqual(decoded["ReturnedStatus"]["Hex"], "0xC0000001")
        self.assertEqual(
            decoded["AcquiredStages"],
            [
                "resource-contract",
                "carveout-contract",
                "apertures",
                "interrupt-resource",
                "power-domains",
            ],
        )

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_decoder_rejects_unknown_stage(self):
        record = struct.pack(
            "<IIIIiIIiiiII",
            0x46574741, 1, 48, 2, -4, 9, 0, -1, -1, -1, 9, 0,
        )
        completed = subprocess.run(
            [
                shutil.which("pwsh"),
                "-NoLogo",
                "-NoProfile",
                "-File",
                str(SCRIPT),
                "-Action",
                "DecodeHex",
                "-TelemetryHex",
                record.hex(),
                "-Json",
            ],
            check=False,
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(completed.returncode, 0)
        self.assertIn("failed stage is out of range", completed.stderr)


if __name__ == "__main__":
    unittest.main()
