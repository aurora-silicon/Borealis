#!/usr/bin/env python3
"""Pin the FAST_MUTEX/APC_LEVEL contract for serialized DCP operations."""

from hashlib import sha256
import re
from pathlib import Path
import struct


ROOT = Path(__file__).resolve().parents[1]
DISPLAY = (ROOT / "AppleDisplay.c").read_text(encoding="utf-8")
PLATFORM = (ROOT / "AppleDisplayRtkitPlatform.c").read_text(encoding="utf-8")
PLATFORM_HEADER = (ROOT / "AppleDisplayRtkitPlatform.h").read_text(
    encoding="utf-8"
)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"rtkit-platform-irql: FAIL: {message}")


def source_block(source: str, start: str, end: str) -> str:
    return source[source.index(start):source.index(end, source.index(start))]


checks = 0

irql_helper = source_block(
    PLATFORM,
    "static BOOLEAN AppleDisplayRtkitPlatformIrqlTooHigh",
    "static NTSTATUS AppleDisplayRtkitPlatformValidateSurface",
)
require("return KeGetCurrentIrql() > APC_LEVEL;" in irql_helper,
        "serialized transport IRQL ceiling is not APC_LEVEL")
checks += 1
# One named helper per IRQL question, and no raw test at a decision site.
# The count is 2, not 1, because the DCPEP pump asks a genuinely different
# question: KeWaitForSingleObject on the high-resolution timer event is a
# PASSIVE-only wait, while the transport ceiling admits APC_LEVEL callers
# holding the runtime fast mutex. Collapsing them would be wrong either way.
IRQL_HELPERS = (
    "static BOOLEAN AppleDisplayRtkitPlatformIrqlTooHigh(VOID)\n{\n"
    "    return KeGetCurrentIrql() > APC_LEVEL;",
    "static BOOLEAN AppleDisplayDcpepPumpIrqlCanWait(VOID)\n{\n"
    "    return KeGetCurrentIrql() == PASSIVE_LEVEL;",
)
for helper in IRQL_HELPERS:
    require(helper in PLATFORM,
            "an IRQL helper is missing or no longer a single named test")
# Count CODE, not prose. A comment that names the API is documentation, and
# failing on it just teaches the next person to write a vaguer comment.
PLATFORM_CODE = re.sub(r"/\*.*?\*/", "", PLATFORM, flags=re.S)
PLATFORM_CODE = re.sub(r"//[^\n]*", "", PLATFORM_CODE)
require(PLATFORM_CODE.count("KeGetCurrentIrql()") == len(IRQL_HELPERS),
        "platform helpers bypass the shared serialized IRQL contract")
require("AppleDisplayDcpepPumpIrqlCanWait() &&\n"
        "        AppleDisplayDcpepPumpTimerReady()" in PLATFORM,
        "the DCPEP pump no longer gates its PASSIVE-only wait on the helper")
checks += 1

for start, end, name in (
    ("static NTSTATUS AppleDisplayRtkitPlatformValidateSurface",
     "static VOID AppleDisplayRtkitPlatformNotifySwap", "surface validator"),
    ("NTSTATUS AppleDisplayRtkitPlatformApplyBrightness",
     "VOID AppleDisplayRtkitPlatformSetSwapEventCallback", "brightness"),
    ("NTSTATUS AppleDisplayRtkitPlatformSetPanelPower",
     "NTSTATUS AppleDisplayRtkitPlatformBoot", "panel power"),
    ("NTSTATUS AppleDisplayRtkitPlatformBoot",
     "NTSTATUS AppleDisplayRtkitPlatformQuiesce", "boot/resume"),
):
    block = source_block(PLATFORM, start, end)
    require("AppleDisplayRtkitPlatformIrqlTooHigh()" in block,
            f"{name} does not use the shared APC_LEVEL ceiling")
    require("KeGetCurrentIrql() != PASSIVE_LEVEL" not in block,
            f"{name} still rejects its fast-mutex caller")
    checks += 2

for phrase in (
    "APC_LEVEL while the caller owns its serialization",
    "APC_LEVEL under the caller's serialization fast",
):
    require(phrase in PLATFORM_HEADER,
            f"public contract omits {phrase!r}")
    checks += 1

present = source_block(
    DISPLAY,
    "static NTSTATUS AppleDisplayPresentScanoutV3",
    "static NTSTATUS AppleDisplayRegisterPresentCompletion",
)
require(present.index("KeGetCurrentIrql() != PASSIVE_LEVEL") <
        present.index("ExAcquireFastMutex(&Device->DcpRuntimeLock)") <
        present.index("AppleDisplayRtkitPlatformPublishSurfaceV3") <
        present.index("ExReleaseFastMutex(&Device->DcpRuntimeLock)"),
        "v3 present no longer enters at PASSIVE then publishes under the mutex")
checks += 1

brightness_locked = source_block(
    DISPLAY,
    "static NTSTATUS AppleDisplayBrightnessApplyDesiredLocked",
    "static VOID AppleDisplayRuntimeTelemetrySnapshotLocked",
)
require("AppleDisplayRtkitPlatformApplyBrightness" in brightness_locked,
        "locked brightness helper no longer reaches the platform")
checks += 1
set_brightness = source_block(
    DISPLAY,
    "static NTSTATUS AppleDisplaySetBrightness(_In_ PVOID Context",
    "static NTSTATUS AppleDisplayGetBrightness",
)
require(set_brightness.index("KeGetCurrentIrql() != PASSIVE_LEVEL") <
        set_brightness.index("ExAcquireFastMutex(&Device->DcpRuntimeLock)") <
        set_brightness.index("AppleDisplayBrightnessApplyDesiredLocked") <
        set_brightness.index("ExReleaseFastMutex(&Device->DcpRuntimeLock)"),
        "brightness does not preserve PASSIVE entry and mutex serialization")
checks += 1

power = source_block(
    DISPLAY,
    "static NTSTATUS AppleDisplaySetPowerState",
    "static NTSTATUS AppleDisplayGetPossibleBrightness",
)
require(power.index("KeGetCurrentIrql() != PASSIVE_LEVEL") <
        power.index("ExAcquireFastMutex(&Device->DcpRuntimeLock)"),
        "D3/D0 path does not enter at PASSIVE before taking the mutex")
checks += 1
for call in (
    "AppleDisplayRtkitPlatformSetPanelPower",
    "AppleDisplayRtkitPlatformBoot",
    "AppleDisplayBrightnessApplyDesiredLocked",
):
    require(power.index("ExAcquireFastMutex(&Device->DcpRuntimeLock)") <
            power.index(call) <
            power.rindex("ExReleaseFastMutex(&Device->DcpRuntimeLock)"),
            f"D3/D0 {call} is not serialized by DcpRuntimeLock")
    checks += 1

# Preserve the exact binary proof for the live .291 failure when that local
# package is present.  The source contract above remains the portable CI gate.
artifact = (
    ROOT.parents[1] / "build" / "apple-agx-wddm-stage-291" /
    "package" / "AppleAgxWddm.sys"
)
if artifact.exists():
    image = artifact.read_bytes()
    require(sha256(image).hexdigest() ==
            "1398340704bf77010f255f79b2c432fd0e75ee4637a6ad48b927ca7d0a04d2f9",
            "local .291 package is not the audited live image")
    pe = struct.unpack_from("<I", image, 0x3C)[0]
    section_count = struct.unpack_from("<H", image, pe + 6)[0]
    optional_size = struct.unpack_from("<H", image, pe + 20)[0]
    section_table = pe + 24 + optional_size

    def rva_bytes(rva: int, size: int) -> bytes:
        for index in range(section_count):
            offset = section_table + index * 40
            virtual_size, virtual_address, raw_size, raw_offset = (
                struct.unpack_from("<IIII", image, offset + 8)
            )
            span = max(virtual_size, raw_size)
            if virtual_address <= rva < virtual_address + span:
                start = raw_offset + rva - virtual_address
                return image[start:start + size]
        raise SystemExit(f"rtkit-platform-irql: FAIL: RVA {rva:#x} unmapped")

    # PresentScanoutV3: PASSIVE check, then ExAcquireFastMutex, then PublishV3.
    require(rva_bytes(0x8A8C4, 16) == bytes.fromhex(
                "08 31 45 f9 00 01 3f d6 08 1c 00 12 88 02 00 35"),
            ".291 PresentScanoutV3 PASSIVE gate bytes changed")
    require(rva_bytes(0x8A8EC, 8) == bytes.fromhex(
                "08 09 44 f9 00 01 3f d6"),
            ".291 PresentScanoutV3 fast-mutex acquisition bytes changed")
    require(rva_bytes(0x8AA30, 8) == bytes.fromhex(
                "e6 03 14 aa e9 cb ff 97"),
            ".291 PresentScanoutV3 PublishV3 call bytes changed")
    # Inlined ValidateSurface: KeGetCurrentIrql, then nonzero -> C0000184.
    require(rva_bytes(0x7D430, 12) == bytes.fromhex(
                "da 30 80 52 29 01 40 f9 1a 00 b8 72"),
            ".291 transaction no longer materializes C0000186 baseline")
    require(rva_bytes(0x7D480, 4) == bytes.fromhex("08 31 45 f9") and
            rva_bytes(0x7D4A0, 4) == bytes.fromhex("00 01 3f d6") and
            rva_bytes(0x7D4A8, 12) == bytes.fromhex(
                "1f 1c 00 72 40 0b 00 51 a1 04 00 54"),
            ".291 validator IRQL-to-C0000184 branch bytes changed")
    checks += 6

print(f"rtkit-platform-irql: PASS ({checks} checks)")
