#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Structural release contract for the gated Windows brightness-v1 path."""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "AppleDisplay.c").read_text()
INF = (ROOT / "AppleDisplay.inx").read_text()
PLATFORM = (ROOT / "AppleDisplayRtkitPlatform.c").read_text()
DCPEP = (ROOT.parent / "AppleDcp/AppleDcpDcpepCore.c").read_text()


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"brightness-v1 contract: {message}")


gate = re.search(
    r"^\s*HKR,\s*Parameters,\s*EnableBrightnessV1,"
    r"\s*0x00010001,\s*(\d+)\s*$",
    INF,
    re.M,
)
require(gate is not None, "INF must provision Parameters\\EnableBrightnessV1")
require(gate.group(1) == "0", "brightness must ship fail-closed")
require(
    'AppleDisplayParameterEnabled(Device, L"EnableBrightnessV1")' in DISPLAY,
    "driver must read the fail-closed brightness gate",
)
require(
    "TakeoverActive && Device->DcpPlatform.Rtkit.DcpepReady &&\n"
    "        BrightnessV1Enabled" in DISPLAY,
    "interface gate must additionally prove takeover and dcpep",
)
require(
    "GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE" in DISPLAY
    and "0xFDE5BBA4u" in DISPLAY,
    "byte-identical standard brightness GUID not queried",
)
require(
    "QueryInterface->Version !=\n               "
    "DXGK_BRIGHTNESS_INTERFACE_VERSION_1" in DISPLAY,
    "QueryInterface must accept exactly brightness v1",
)
require("PDXGK_BRIGHTNESS_INTERFACE_2" not in DISPLAY, "v2 must remain absent")
require("PDXGK_BRIGHTNESS_INTERFACE_3" not in DISPLAY, "v3 must remain absent")
for callback in (
    "GetPossibleBrightness",
    "SetBrightness",
    "GetBrightness",
):
    require(callback in DISPLAY, f"missing {callback} callback")
require(
    "AppleDisplayBrightnessApplyDesiredLocked" in DISPLAY
    and "AppleDisplayBrightnessMarkPendingLocked" in DISPLAY,
    "D3/D0 cache/replay helpers are missing",
)
require(
    "Platform->CurrentSurfaceDva" in PLATFORM
    and "Platform->BrightnessUpdatePending = TRUE" in PLATFORM,
    "brightness must re-present the current surface and remain dirty on failure",
)
require(
    "config->use_backlight ? config->backlight_dac" in DCPEP,
    "A408 must carry the desired DAC",
)

print("AppleDisplay brightness-v1 structural contract passed")
