"""Guard the BCM4388 no-FLR restart policy."""

import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
DRIVER = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.c"
CORE_C = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetoothCore.c"
CORE_H = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetoothCore.h"
DEVICE_H = ROOT / "drivers" / "AppleBcmBluetooth" / "AppleBcmBluetooth.h"


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", "", text)


def function_body(source: str, name: str) -> str:
    match = re.search(rf"\b{re.escape(name)}\s*\([^;]*?\)\s*\{{", source, re.S)
    if match is None:
        raise ValueError(f"function not found: {name}")
    brace = match.end() - 1
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[brace:end]


class AppleBcmBluetoothResetPolicyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.driver = DRIVER.read_text()
        cls.compiled_code = strip_comments(
            "\n".join(
                path.read_text() for path in (DRIVER, CORE_C, CORE_H, DEVICE_H)
            )
        )

    def test_compiled_driver_has_no_raw_flr_path(self) -> None:
        for token in (
            "APPLE_BCM_BT_PCIE_INITIATE_FLR",
            "FunctionLevelDeviceReset",
            "GUID_DEVICE_RESET_INTERFACE_STANDARD",
            "AppleBcmBtGuidDeviceResetInterfaceStandard",
            "AppleBcmBtResetFunction",
        ):
            self.assertNotIn(token, self.compiled_code)

    def test_compiled_driver_has_no_config_snapshot_path(self) -> None:
        for token in (
            "AppleBcmBtSaveConfigSpace",
            "AppleBcmBtRestoreConfigSpace",
            "AppleBcmBtVerifyConfigIntact",
            "APPLE_BCM_BT_CONFIG_SNAPSHOT_DWORDS",
        ):
            self.assertNotIn(token, self.compiled_code)

    def test_decode_and_presence_guards_remain(self) -> None:
        self.assertIn("AppleBcmBtEnsureMemoryDecodeEnabled", self.driver)
        self.assertIn("AppleBcmBtVerifyFunctionPresent", self.driver)
        for site in (
            "pre-start-path",
            "pre-otp",
            "pre-firmware-boot",
            "prepare-hardware-complete",
        ):
            self.assertIn(f'"{site}"', self.driver)

    def test_prepare_accepts_only_cold_or_retained_warm_state(self) -> None:
        body = function_body(self.driver, "AppleBcmBtPrepareHardwarePhysical")
        self.assertIn("Context->WarmTransportRetained", body)
        self.assertIn("AppleBcmBtStartPathWarmRunning", body)
        self.assertIn("AppleBcmBtStartPathCold", body)
        self.assertIn("AppleBcmBtPreconditionWarmStateNotRetained", body)

    def test_warm_start_resumes_retained_transport_without_reset(self) -> None:
        body = function_body(self.driver, "AppleBcmBtStartInterruptDependentPhase")
        self.assertIn("AppleBcmBtResumeRetainedTransport(Context)", body)
        self.assertNotRegex(body, r"Reset(Function|Device|Bus|Pci|PCI|FLR)")


if __name__ == "__main__":
    unittest.main()
