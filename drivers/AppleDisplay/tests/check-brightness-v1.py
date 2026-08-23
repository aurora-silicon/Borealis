#!/usr/bin/env python3
# Copyright (c) 2026 Aurora Silicon
# SPDX-License-Identifier: MIT
"""Structural release contract for the Windows brightness path (v1/v2/v3).

Brightness is no longer a gated bring-up experiment: it is live on hardware and
Windows drives the panel through it. What this file pins is the set of
properties that each, on their own, silently disabled it -- every one of which
looked like "brightness is unimplemented" rather than a refusal.
"""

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
require(gate.group(1) == "1", "brightness must ship enabled")
# The knob must default to ENABLED when the value is missing. SetupAPI does not
# re-apply a new INF AddReg value to an existing device software key, so a
# code default that fails closed leaves brightness dead on every upgraded
# machine while the INF claims otherwise.
require(
    'AppleDisplayParameterDisabled(Device, L"EnableBrightnessV1")' in DISPLAY,
    "brightness gate must treat only an explicit 0 as disabled",
)
# The latch must not depend on a transient readiness bit: DcpepReady can still
# be false at StartDevice and true moments later, and the stale FALSE refused
# brightness for the whole boot.
require(
    "Device->BrightnessInterfaceEnabled =\n"
    "        TakeoverActive && BrightnessV1Enabled;" in DISPLAY,
    "interface latch must depend only on takeover and policy",
)
require(
    "GUID_APPLE_DISPLAY_BRIGHTNESS_INTERFACE" in DISPLAY
    and "0xFDE5BBA4u" in DISPLAY,
    "byte-identical standard brightness GUID not queried",
)
# v2 and v3 are queried under their OWN interface GUIDs, not the v1 GUID.
# Matching only the v1 GUID meant Windows' modern queries never reached the
# handler at all.
require("0x148A3C98u" in DISPLAY, "GUID_DEVINTERFACE_BRIGHTNESS_2 not matched")
require("0x197A4A6Eu" in DISPLAY, "GUID_DEVINTERFACE_BRIGHTNESS_3 not matched")
require("PDXGK_BRIGHTNESS_INTERFACE_2" in DISPLAY, "v2 interface missing")
require("PDXGK_BRIGHTNESS_INTERFACE_3" in DISPLAY, "v3 interface missing")
for callback in (
    "GetBrightnessCaps",
    "SetBrightnessState",
    "SetBacklightOptimization",
    "GetBacklightReduction",
    "GetNitRanges",
):
    require(callback in DISPLAY, f"missing v2/v3 {callback} callback")
# dxgkrnl queries ONCE at adapter start and never retries, so the query must
# not be gated on panel readiness.
require(
    "!Device->Started || !Device->DcpTakeoverActive ||\n"
    "               !Device->BrightnessInterfaceEnabled" not in DISPLAY,
    "interface query must not be gated on panel readiness",
)
# A single failed GetBrightness while dxgkrnl seeds its state makes it drop
# brightness for the entire boot, so reads must always succeed.
require(
    "*Brightness = (UCHAR)Device->DesiredBrightnessPercent;\n"
    "    Status = STATUS_SUCCESS;" in DISPLAY,
    "GetBrightness must never fail; it must report the cached level",
)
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
