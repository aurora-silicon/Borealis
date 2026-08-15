#!/usr/bin/env python3
"""Keep every J813 AIC alias carrier holding the SAME {published, physical} pair.

J813 publishes three devices whose real AIC lines are illegal Windows GSIVs
(1024..4095 is GIC's reserved INTID gap): dockchannel-mtp on 1277, ans on 1155,
and usb-drd0 on 1511.  Each is published to Windows under a legal alias, and
the renumbering is
performed by whichever carrier is live for that boot -- m1n1's emulated GICv3
for the storage and input images, or HalExtAppleInterruptController reading the
CSRT's ALI2 tail for the AIC-HAL image.

NOTHING RESOLVES THESE AGAINST EACH OTHER AT RUNTIME.  Mu publishes a number,
m1n1 renumbers by a compiled-in table, and the CSRT states a third copy in raw
table bytes.  A disagreement is not a build error and not a boot error: it
delivers some other device's interrupts under this device's INTID, or none at
all, and the first evidence is a device that never works on hardware.  So the
copies are compared here instead.
"""

from pathlib import Path
import re
import unittest


REPO = Path(__file__).resolve().parents[1]
MU = REPO.parent / "mu"
M1N1 = REPO.parent / "m1n1"

J813_DSC = (
    MU / "Platform" / "MacBookAir2026Pkg" / "MacBookAir2026.dsc"
).read_text(encoding="utf-8")
ALIAS_C = (M1N1 / "src" / "hv_aic_alias.c").read_text(encoding="utf-8")
CSRT_C = (
    MU / "Silicon" / "Apple" / "T8142FamilyPkg" / "AcpiTables" / "CSRT.aslc"
).read_text(encoding="utf-8")
J813_FDF = (
    MU / "Platform" / "MacBookAir2026Pkg" / "MacBookAir2026.fdf"
).read_text(encoding="utf-8")

# The pairs this SoC ships, as {published GSIV: physical AIC line}.
MTP = (995, 1277)
ANS = (996, 1155)
# usb-drd0 = the LEFT Type-C port. 1511 is interrupts[0] of /arm-io/usb-drd0,
# the DWC3/xHCI controller line. usb-drd1 (the right port) is deliberately NOT
# aliased: it carries the debug proxy's own cable, and m1n1 removes its ADT
# node from the guest device tree so nothing downstream can claim it.
USB = (997, 1511)

ALIASES = [MTP, ANS, USB]


def csrt_alias_pairs():
    """Decode the ALI2 tail out of the CSRT's raw initialiser bytes.

    Parsed rather than string-matched because the table is a byte array: a
    comment claiming 996 -> 1155 costs nothing to write and the HAL extension
    never reads it.
    """
    body = CSRT_C[CSRT_C.index("ALI2 alias tail"):]
    octets = [int(value, 16) for value in re.findall(r"0x([0-9a-fA-F]{2})\b", body)]
    signature = bytes(octets[:4])
    if signature != b"ALI2":
        raise AssertionError("ALI2 tail does not start with its signature: %r" % signature)
    count = int.from_bytes(bytes(octets[8:12]), "little")
    pairs = []
    for index in range(count):
        base = 16 + index * 8
        published = int.from_bytes(bytes(octets[base:base + 4]), "little")
        physical = int.from_bytes(bytes(octets[base + 4:base + 8]), "little")
        pairs.append((published, physical))
    return pairs


def m1n1_alias_pairs():
    table = ALIAS_C[ALIAS_C.index("hv_aic_aliases_t8142[] = {"):]
    table = table[:table.index("};")]
    return [
        (int(published), int(physical))
        for published, physical in re.findall(r"\{\s*(\d+)\s*,\s*(\d+)\s*\}", table)
    ]


class J813AicAliasAgreementTests(unittest.TestCase):
    def test_mu_publishes_the_ans_pair_the_dsc_records(self):
        self.assertIn(
            "gAppleSiliconPkgTokenSpaceGuid.PcdAppleAnsPublishedInterrupt|%d" % ANS[0],
            J813_DSC,
        )
        self.assertIn(
            "gAppleSiliconPkgTokenSpaceGuid.PcdAppleAnsExpectedPhysicalInterrupt|%d"
            % ANS[1],
            J813_DSC,
        )

    def test_m1n1_renumbers_every_aliased_device(self):
        self.assertEqual(m1n1_alias_pairs(), ALIASES)

    def test_csrt_ali2_tail_matches_m1n1(self):
        # Byte-for-byte the same mapping, so a boot that hands the AIC to the
        # HAL extension renumbers identically to one that does not.
        self.assertEqual(csrt_alias_pairs(), m1n1_alias_pairs())

    def test_no_published_alias_collides_with_a_physical_line(self):
        # Injection is the identity on an alias miss, so a published number
        # that is also a live physical line silently delivers the wrong
        # device's interrupts.  Both directions, over the whole table.
        pairs = m1n1_alias_pairs()
        published = {pair[0] for pair in pairs}
        physical = {pair[1] for pair in pairs}
        self.assertEqual(published & physical, set())
        self.assertEqual(len(published), len(pairs), "duplicate published GSIV")
        self.assertEqual(len(physical), len(pairs), "duplicate physical line")

    def test_published_aliases_are_legal_windows_gsivs(self):
        # The whole reason the aliases exist: 1024..4095 is GIC's reserved
        # INTID range and a devnode naming one comes up CM_PROB_NO_VALID_LOG_CONFIG.
        for pair in m1n1_alias_pairs():
            self.assertTrue(32 <= pair[0] < 1020, "published %d is not arbiter-legal" % pair[0])
            self.assertGreaterEqual(pair[1], 1024, "physical %d needs no alias" % pair[1])

    def test_the_csrt_is_actually_built_into_this_platform(self):
        # A correct ALI2 tail in a table nothing builds is not a contract.
        self.assertIn("T8142FamilyPkg/AcpiTables/CPUAcpiTables.inf", J813_FDF)
        inf = (
            MU / "Silicon" / "Apple" / "T8142FamilyPkg" / "AcpiTables" / "CPUAcpiTables.inf"
        ).read_text(encoding="utf-8")
        self.assertIn("CSRT.aslc", inf)


if __name__ == "__main__":
    unittest.main()
