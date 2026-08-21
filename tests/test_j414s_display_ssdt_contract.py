#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The dynamic NTAS0070 <-> AppleDisplay resource contract, checked offline.

WHY THIS EXISTS

`AppleDisplayDcpResourceCore` validates six exact MMIO windows plus the one
boot-specific framebuffer ownership range emitted by Mu at runtime. The fixed
ASL copy remains the six-window provenance specification; AcpiPlatformDxe
appends the seventh range from boot_args.video.

`integration/hardware/m2-pro/display/DISP.asl` is the provenance copy of
`Platform/MacBookProEarly2023Pkg/AcpiTables/DISP.asl` in the Mu tree. Keeping a
copy here is what makes the contract checkable from this repository at all;
the test also asserts the copy still parses as the thing it claims to be.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
ASL = REPO / "integration/hardware/m2-pro/display/DISP.asl"
CORE = REPO / "drivers/AppleDisplay/AppleDisplayDcpResourceCore.h"
INF = REPO / "drivers/AppleDisplay/AppleDisplay.inx"
WDDM_INF = REPO / "drivers/AppleAgxWddm/AppleAgxWddm.inx"
PLATFORM = REPO / "drivers/AppleDisplay/AppleDisplayDcpPlatform.c"


def core_constants() -> dict[str, int]:
    text = CORE.read_text()
    out: dict[str, int] = {}
    for name, value in re.findall(
        r"#define\s+(ASI_DISP_\w+)\s+UINT64_C\(([0-9a-fA-Fx]+)\)", text
    ):
        out[name] = int(value, 0)
    for name, value in re.findall(r"#define\s+(ASI_DISP_\w+_IRQ\d?)\s+(\d+)u", text):
        out[name] = int(value)
    return out


def asl_memory_windows(text: str) -> list[tuple[int, int, int]]:
    """Return (min, max, length) for every QWordMemory descriptor."""
    windows = []
    for block in re.findall(r"QWordMemory\s*\((.*?)\)", text, re.S):
        numbers = [
            int(n, 16)
            for n in re.findall(r"0x([0-9A-Fa-f]{16})", block)
        ]
        # granularity, min, max, translation, length
        if len(numbers) == 5:
            windows.append((numbers[1], numbers[2], numbers[4]))
    return windows


def asl_interrupts(text: str) -> list[int]:
    match = re.search(r"Interrupt\s*\([^)]*\)\s*\{(.*?)\}", text, re.S)
    if not match:
        return []
    return [int(n) for n in re.findall(r"\b(\d+)\b", match.group(1))]


class DisplaySsdtContract(unittest.TestCase):
    def setUp(self) -> None:
        self.assertTrue(ASL.is_file(), f"missing provenance SSDT: {ASL}")
        self.text = ASL.read_text()
        self.core = core_constants()

    def test_device_identity_matches_the_inf(self) -> None:
        self.assertIn('Name (_HID, "NTAS0070")', self.text)
        # The INF's Models line must bind exactly the device the SSDT publishes,
        # or the driver is packaged for a device that will never appear.
        self.assertIn(r"ACPI\NTAS0070", INF.read_text())

    def test_six_memory_windows_match_the_driver_inventory(self) -> None:
        windows = asl_memory_windows(self.text)
        self.assertEqual(
            len(windows), 6, "the driver requires exactly six memory windows"
        )
        expected = {
            (self.core["ASI_DISP_DCP_REG0_BASE"], self.core["ASI_DISP_DCP_REG0_LENGTH"]),
            (self.core["ASI_DISP_DCP_DART_BASE"], self.core["ASI_DISP_DCP_DART_LENGTH"]),
            (
                self.core["ASI_DISP_DISP0_DART_BASE"],
                self.core["ASI_DISP_DISP0_DART_LENGTH"],
            ),
            (self.core["ASI_DISP_DCP_REG1_BASE"], self.core["ASI_DISP_DCP_REG1_LENGTH"]),
            (self.core["ASI_DISP_DCP_REG2_BASE"], self.core["ASI_DISP_DCP_REG2_LENGTH"]),
            (self.core["ASI_DISP_DCP_REG3_BASE"], self.core["ASI_DISP_DCP_REG3_LENGTH"]),
        }
        self.assertEqual({(w[0], w[2]) for w in windows}, expected)

    def test_window_max_is_consistent_with_base_and_length(self) -> None:
        # An off-by-one here is the classic ACPI resource bug: it still parses,
        # still starts the device, and hands the driver a short mapping.
        for minimum, maximum, length in asl_memory_windows(self.text):
            self.assertEqual(
                maximum,
                minimum + length - 1,
                f"window at {minimum:#x} declares max {maximum:#x} for length {length:#x}",
            )

    def test_asc_subranges_live_inside_reg3(self) -> None:
        # The driver reaches the ASC CPU block and mailbox by OFFSET into REG3
        # rather than as separate windows; if REG3 ever stopped containing
        # them, those offsets would address someone else's registers.
        reg3 = self.core["ASI_DISP_DCP_REG3_BASE"]
        reg3_end = reg3 + self.core["ASI_DISP_DCP_REG3_LENGTH"]
        for base, length in (
            (self.core["ASI_DISP_DCP_ASC_CPU_BASE"], self.core["ASI_DISP_DCP_ASC_CPU_LENGTH"]),
            (self.core["ASI_DISP_DCP_MAILBOX_BASE"], self.core["ASI_DISP_DCP_MAILBOX_LENGTH"]),
        ):
            self.assertGreaterEqual(base, reg3)
            self.assertLessEqual(base + length, reg3_end)

    def test_interrupts_are_gated_off_by_default(self) -> None:
        # Publishing a resource is a promise PnP must keep: an unroutable line
        # means NTAS0070 does not start at all, which would cost the working
        # rung-(a) path. The gate is the whole safety property.
        self.assertIn("#if NTASI_ENABLE_DISPLAY_INTERRUPTS", self.text)
        gated = re.search(
            r"#if NTASI_ENABLE_DISPLAY_INTERRUPTS(.*?)#endif", self.text, re.S
        )
        self.assertIsNotNone(gated, "the interrupt block must be preprocessor-gated")
        self.assertIn("Interrupt (", gated.group(1))
        # ...and nowhere else in the file.
        self.assertEqual(len(re.findall(r"Interrupt\s*\(\s*ResourceConsumer", self.text)), 1)

    def test_interrupt_set_is_exactly_what_the_driver_accepts(self) -> None:
        vectors = asl_interrupts(self.text)
        expected = [
            self.core["ASI_DISP_DCP_DART_IRQ"],
            self.core["ASI_DISP_DCP_MAILBOX_IRQ0"],
            self.core["ASI_DISP_DCP_MAILBOX_IRQ1"],
            self.core["ASI_DISP_DCP_MAILBOX_IRQ2"],
            self.core["ASI_DISP_DCP_MAILBOX_IRQ3"],
        ]
        # All-or-none: the validator accepts zero interrupts (polling) or
        # exactly this set, and rejects anything in between.
        self.assertEqual(sorted(vectors), sorted(expected))

    def test_interrupt_flags_match_what_the_driver_demands(self) -> None:
        # AppleDisplayDcpPlatform rejects latched and message-signalled
        # descriptors and requires CmResourceShareDeviceExclusive, so these
        # ASL keywords are a contract rather than a style choice. Level/
        # ActiveHigh also matches the device tree's IRQ_TYPE_LEVEL_HIGH.
        # Anchor on the descriptor's first flag: the file also mentions
        # "Interrupt()" in prose, and matching that would silently pass.
        match = re.search(r"Interrupt\s*\(\s*(ResourceConsumer[^)]*)\)", self.text)
        self.assertIsNotNone(match, "no Interrupt descriptor found")
        flags = [f.strip() for f in match.group(1).split(",")]
        self.assertEqual(flags[0], "ResourceConsumer")
        self.assertEqual(flags[1], "Level")
        self.assertEqual(flags[2], "ActiveHigh")
        self.assertEqual(flags[3], "Exclusive")

    def test_every_gsiv_is_a_plain_line_needing_no_alias(self) -> None:
        # Lines below the GIC carrier's 1019 limit are legal plain GSIVs with
        # no CSRT ALI2 translation entry -- the property AppleIsp relies on for
        # AIC 569. A line at or above it would need an alias, and publishing it
        # raw would silently mean a different interrupt.
        for vector in asl_interrupts(self.text):
            self.assertLess(vector, 1019, f"GSIV {vector} needs a carrier alias")

    def test_static_spec_has_only_fixed_mmio(self) -> None:
        # The provenance ASL cannot contain the dynamic address. The compiled
        # table is generated by Mu and appends it from boot_args.video.
        for minimum, _maximum, length in asl_memory_windows(self.text):
            self.assertNotEqual(length, 12096 * 1964)
            self.assertLess(
                minimum, 0x400000000, "no window should reach into DRAM carveouts"
            )
        self.assertIn("AcpiPlatformDxe generates NTAS0070", self.text)

    def test_driver_accepts_one_unmapped_framebuffer_resource(self) -> None:
        core = CORE.read_text()
        platform = PLATFORM.read_text()
        self.assertIn("ASI_DISP_DCP_MEMORY_RESOURCE_COUNT", core)
        self.assertIn("boot_framebuffer_present", core)
        self.assertIn("asi_disp_boot_framebuffer_matches", core)
        self.assertIn("Memory[ASI_DISP_DCP_MEMORY_RESOURCE_COUNT]", platform)
        self.assertIn("Role < ASI_DISP_DCP_RESOURCE_COUNT", platform)

    def test_dxgkrnl_post_fallback_is_restored_by_literal_abi_name(self) -> None:
        inf = WDDM_INF.read_text()
        self.assertIn("AppleAgxWddm_ObsoletePostPolicy", inf)
        self.assertIn("DisableAutoAcpiPostDeivce", inf)
        self.assertRegex(
            inf,
            r'(?m)^HKLM,"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",'
            r'"DisableAutoAcpiPostDeivce"\s*$',
        )
        self.assertNotRegex(
            inf,
            r'(?m)^HKLM,"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",'
            r'"DisableAutoAcpiPostDeivce"\s*,',
        )


if __name__ == "__main__":
    unittest.main()
