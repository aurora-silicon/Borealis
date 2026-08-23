/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Regression tests for the two decisions that, taken together, issued the MMIO
 * read that froze the J414s guest on 2026-07-31:
 *
 *   1. WHERE the Wi-Fi OTP lives      -> AppleBcmWifiOtpPlanForChip()
 *                                        AppleBcmWifiOtpResolveRegion()
 *   2. WHETHER a windowed access is
 *      representable at all           -> AppleBcmWifiPlanWindowedAccess()
 *
 * The measured fault: config 0x80 = 0x18011000, access at BAR0 + 0x800, i.e.
 * backplane 0x18011800, ESR 0x92000010 (DFSC 0b010000, synchronous external
 * abort). That address came from
 *     APPLE_BCM_WIFI_GCI_CORE_BASE (0x18010000) + 0x1000
 * read for a whole 0x1000 bytes. Every test below that mentions 0x18011800
 * would have FAILED against that code, because it planned exactly that read.
 */
#include "AppleBcmWifiCore.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(condition, message)                                             \
    do {                                                                      \
        if (!(condition)) {                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, (message));        \
            failures++;                                                       \
        }                                                                     \
    } while (0)

/* ------------------------------------------------------------------ */
/* AppleBcmWifiPlanWindowedAccess                                      */
/* ------------------------------------------------------------------ */

/* The J414s BAR0, from Mu's PciBusDxe resource map and confirmed against the
 * live config space read at the fault (BAR0 was later rebased by Windows to
 * 0xC20F0000, same 0x10000 length). */
#define J414S_BAR0_LENGTH 0x10000u

static void
TestWindowSplitMatchesBrcmfmac(void)
{
    uint32_t base = 0;
    uint32_t offset = 0;

    /* brcmf_pcie_buscore_prep_addr(): offset = addr & 0xfff,
     * window = addr & ~0xfff (pcie.c:1844-1846). */
    CHECK(AppleBcmWifiPlanWindowedAccess(0x18000000u, 4u, J414S_BAR0_LENGTH,
                                         &base, &offset),
          "SI_ENUM_BASE + 0 must be plannable");
    CHECK(base == 0x18000000u && offset == 0u, "SI_ENUM_BASE splits to (base, 0)");

    CHECK(AppleBcmWifiPlanWindowedAccess(0x180000fcu, 4u, J414S_BAR0_LENGTH,
                                         &base, &offset),
          "eromptr must be plannable");
    CHECK(base == 0x18000000u && offset == 0xfcu, "eromptr splits to (base, 0xfc)");

    /* A core wrapper's RESET_CTL at wrapper + 0x800. */
    CHECK(AppleBcmWifiPlanWindowedAccess(0x18109800u, 4u, J414S_BAR0_LENGTH,
                                         &base, &offset),
          "wrapper + 0x800 must be plannable");
    CHECK(base == 0x18109000u && offset == 0x800u,
          "wrapper + 0x800 splits to (wrapper, 0x800)");
}

static void
TestWindowRefusesStraddlingAccess(void)
{
    uint32_t base = 0;
    uint32_t offset = 0;

    /* Exactly one full window is the largest legal access. */
    CHECK(AppleBcmWifiPlanWindowedAccess(0x18011000u, 0x1000u,
                                         J414S_BAR0_LENGTH, &base, &offset),
          "a page-aligned full-window read is legal");
    CHECK(base == 0x18011000u && offset == 0u, "full-window read starts at 0");

    /* One byte more is not, at any alignment. */
    CHECK(!AppleBcmWifiPlanWindowedAccess(0x18011000u, 0x1001u,
                                          J414S_BAR0_LENGTH, &base, &offset),
          "an access longer than the window must be refused");
    CHECK(!AppleBcmWifiPlanWindowedAccess(0x18011004u, 0x1000u,
                                          J414S_BAR0_LENGTH, &base, &offset),
          "a full-window access at a non-zero offset straddles and must be "
          "refused");
    CHECK(!AppleBcmWifiPlanWindowedAccess(0x18011ffcu, 8u, J414S_BAR0_LENGTH,
                                          &base, &offset),
          "an access crossing the window tail must be refused");
    /* A straddling access is not merely wrong at its tail: the window register
     * does not move mid-access, so the tail silently reads the WRONG BACKPLANE
     * PAGE. Refusing is the only correct answer. */
    CHECK(AppleBcmWifiPlanWindowedAccess(0x18011ffcu, 4u, J414S_BAR0_LENGTH,
                                         &base, &offset),
          "the last word of a window is still legal");
    CHECK(base == 0x18011000u && offset == 0xffcu, "last word splits to 0xffc");
}

static void
TestWindowRefusesDegenerateInputs(void)
{
    uint32_t base = 0;
    uint32_t offset = 0;

    CHECK(!AppleBcmWifiPlanWindowedAccess(0x18000000u, 0u, J414S_BAR0_LENGTH,
                                          &base, &offset),
          "a zero-length access has no window and must be refused");
    /* The bound that matters is the 4 KiB window, but BAR0 must at least be
     * able to hold it. A BAR shorter than a window is a different part. */
    CHECK(!AppleBcmWifiPlanWindowedAccess(0x18000000u, 4u, 0x800u, &base,
                                          &offset),
          "a BAR0 shorter than one window granule must be refused");
    CHECK(AppleBcmWifiPlanWindowedAccess(0x18000000u, 4u, 0x1000u, &base,
                                         &offset),
          "a BAR0 of exactly one granule is enough");
    CHECK(!AppleBcmWifiPlanWindowedAccess(0x18000000u, 4u, J414S_BAR0_LENGTH,
                                          NULL, &offset),
          "a NULL out-parameter must be refused, not dereferenced");
}

/*
 * BAR0's total length is NOT the bound. This is the check that would have
 * caught a "clamp to BAR0 length" fix: 0x8000 is comfortably inside the
 * 0x10000 BAR0 and is still not a legal windowed offset, because the window
 * is only 4 KiB and lives at BAR0 + 0.
 */
static void
TestBar0LengthIsNotTheBound(void)
{
    uint32_t base = 0;
    uint32_t offset = 0;

    CHECK(AppleBcmWifiPlanWindowedAccess(0x18018000u, 4u, J414S_BAR0_LENGTH,
                                         &base, &offset),
          "any 4-byte aligned backplane address is plannable");
    CHECK(offset < APPLE_BCM_WIFI_BAR0_WINDOW_BYTES,
          "a windowed offset is ALWAYS < 0x1000, whatever BAR0's length is");
    CHECK((base & (APPLE_BCM_WIFI_BAR0_WINDOW_BYTES - 1u)) == 0,
          "a window base is ALWAYS 4 KiB aligned");
}

/* Exhaustive over every offset in a page, for the two invariants the whole
 * design rests on. */
static void
TestWindowInvariantsHoldEverywhere(void)
{
    uint32_t byteOffset;

    for (byteOffset = 0; byteOffset < 0x1000u; byteOffset += 4u) {
        uint32_t base = 0xffffffffu;
        uint32_t offset = 0xffffffffu;

        CHECK(AppleBcmWifiPlanWindowedAccess(0x18011000u + byteOffset, 4u,
                                             J414S_BAR0_LENGTH, &base,
                                             &offset),
              "every aligned word of a page is plannable");
        CHECK(offset == byteOffset, "offset is addr & 0xfff");
        CHECK(base == 0x18011000u, "base is addr & ~0xfff");
    }
}

/* ------------------------------------------------------------------ */
/* AppleBcmWifiOtpPlanForChip -- brcmf_pcie_read_otp()'s table          */
/* ------------------------------------------------------------------ */

/*
 * SUPERSEDED 2026-08-01, and worth reading as a pair with what replaced it.
 *
 * This used to be "THE TEST THAT ENCODES THE BUG": it asserted that BCM4388
 * has NO OTP region, on the grounds that "the reference driver has no BCM4388
 * case; it falls through to `default: return 0`". That was true of MAINLINE
 * brcmfmac and false of the driver that actually runs this part. The
 * AsahiLinux tree (branch `asahi`, commit e8efe09, pcie.c:2429-2433) has:
 *
 *     case BRCM_CC_4388_CHIP_ID:
 *             coreid = BCMA_CORE_GCI;
 *             base   = 0x115c;
 *             words  = 0x150;
 *
 * and that agrees, independently, with this repository's own
 * drivers/AppleBcmWifi/README.md ("Read 0x150 16-bit words at GCI
 * +0x115c"). The consequence of the old belief was visible in the 2026-08-01
 * live telemetry: otp_status 0 with wifi_module/wifi_vendor/wifi_version all
 * EMPTY, because the read was never issued -- and therefore the
 * manifest-vs-OTP cross-check never ran either.
 *
 * The point the old test was defending is still defended: a plan may only
 * name an address the EROM enumerated, and TestResolvedRegionIsWindowLegal
 * (which 4388 now takes part in) still proves the region fits one window.
 */
static void
TestChip4388HasTheAsahiOtpRegion(void)
{
    struct apple_bcm_wifi_otp_plan plan;

    memset(&plan, 0xff, sizeof(plan));
    /* Note the full ChipCommon chipid word, revision nibble and all: the
     * lookup must key on the low 16 bits only. */
    CHECK(AppleBcmWifiOtpPlanForChip(0x10044388u, &plan),
          "BCM4388 has an OTP region (asahi pcie.c:2429-2433)");
    CHECK(plan.supported == 1, "the plan must be marked supported");
    CHECK(plan.core_id == APPLE_BCM_WIFI_CORE_ID_GCI, "4388 OTP is in GCI");
    CHECK(plan.core_offset == 0x115cu, "4388: GCI + 0x115c");
    CHECK(plan.word_count == 0x150u, "4388: 0x150 sixteen-bit words");
}

static void
TestSupportedChipsMatchTheReferenceTable(void)
{
    struct apple_bcm_wifi_otp_plan plan;

    CHECK(AppleBcmWifiOtpPlanForChip(APPLE_BCM_WIFI_CHIP_ID_4355, &plan),
          "4355 has an OTP region");
    CHECK(plan.core_id == APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON &&
              plan.core_offset == 0x8c0u && plan.word_count == 0xb2u,
          "4355: ChipCommon + 0x8c0, 0xb2 words");

    CHECK(AppleBcmWifiOtpPlanForChip(APPLE_BCM_WIFI_CHIP_ID_4364, &plan),
          "4364 has an OTP region");
    CHECK(plan.core_id == APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON &&
              plan.core_offset == 0x8c0u && plan.word_count == 0x1a0u,
          "4364: ChipCommon + 0x8c0, 0x1a0 words");

    CHECK(AppleBcmWifiOtpPlanForChip(APPLE_BCM_WIFI_CHIP_ID_4377, &plan),
          "4377 has an OTP region");
    CHECK(plan.core_id == APPLE_BCM_WIFI_CORE_ID_GCI &&
              plan.core_offset == 0x1120u && plan.word_count == 0x170u,
          "4377: GCI + 0x1120, 0x170 words");

    CHECK(AppleBcmWifiOtpPlanForChip(APPLE_BCM_WIFI_CHIP_ID_4378, &plan),
          "4378 has an OTP region");
    CHECK(plan.core_id == APPLE_BCM_WIFI_CORE_ID_GCI &&
              plan.core_offset == 0x1120u && plan.word_count == 0x170u,
          "4378: GCI + 0x1120, 0x170 words");

    CHECK(AppleBcmWifiOtpPlanForChip(APPLE_BCM_WIFI_CHIP_ID_4387, &plan),
          "4387 has an OTP region");
    CHECK(plan.core_id == APPLE_BCM_WIFI_CORE_ID_GCI &&
              plan.core_offset == 0x113cu && plan.word_count == 0x170u,
          "4387: GCI + 0x113c, 0x170 words");

    /* The revision nibble lives in bits[19:16] of chipid and must not change
     * the answer; only the low 16 bits select the chip. */
    CHECK(AppleBcmWifiOtpPlanForChip(0x00074387u, &plan) &&
              plan.core_offset == 0x113cu,
          "the chip field is chipid & 0xffff, revision is ignored");
}

/* ------------------------------------------------------------------ */
/* AppleBcmWifiOtpResolveRegion                                        */
/* ------------------------------------------------------------------ */

static void
SeedCore(struct apple_bcm_wifi_erom_result *Erom, uint16_t CoreId,
         uint32_t Base)
{
    struct apple_bcm_wifi_core_info *core = &Erom->cores[Erom->core_count];

    core->core_id = CoreId;
    core->manufacturer = APPLE_BCM_WIFI_EROM_MANUF_BCM;
    core->revision = 1;
    core->base_address = Base;
    core->wrapper_address = Base + 0x100000u;
    Erom->core_count++;
}

static void
TestResolveUsesTheEnumeratedCoreBase(void)
{
    struct apple_bcm_wifi_erom_result erom;
    struct apple_bcm_wifi_otp_plan plan;
    uint32_t address = 0;
    uint32_t bytes = 0;

    memset(&erom, 0, sizeof(erom));
    SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON, 0x18000000u);
    /* Deliberately NOT the hard-coded 0x18010000 the old code assumed: the
     * base must come from the table, whatever the table says. */
    SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_GCI, 0x18040000u);

    CHECK(AppleBcmWifiOtpPlanForChip(APPLE_BCM_WIFI_CHIP_ID_4387, &plan),
          "4387 plan");
    CHECK(AppleBcmWifiOtpResolveRegion(&erom, &plan, &address, &bytes),
          "the GCI core is present, so the region resolves");
    CHECK(address == 0x18040000u + 0x113cu,
          "the address is the ENUMERATED base + the table offset");
    CHECK(bytes == 0x170u * 2u, "0x170 sixteen-bit words is 0x2e0 bytes");
}

/*
 * The resolved region must be one the window planner will actually accept.
 * This ties the two halves together: a table entry that cannot be read in a
 * single window is a bug in the table, not something to paper over at the
 * access site.
 */
static void
TestResolvedRegionIsWindowLegal(void)
{
    static const uint32_t chips[] = {
        APPLE_BCM_WIFI_CHIP_ID_4355, APPLE_BCM_WIFI_CHIP_ID_4364,
        APPLE_BCM_WIFI_CHIP_ID_4377, APPLE_BCM_WIFI_CHIP_ID_4378,
        APPLE_BCM_WIFI_CHIP_ID_4387, APPLE_BCM_WIFI_CHIP_ID_4388,
    };
    size_t index;

    for (index = 0; index < sizeof(chips) / sizeof(chips[0]); index++) {
        struct apple_bcm_wifi_erom_result erom;
        struct apple_bcm_wifi_otp_plan plan;
        uint32_t address = 0;
        uint32_t bytes = 0;
        uint32_t base = 0;
        uint32_t offset = 0;

        memset(&erom, 0, sizeof(erom));
        SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON, 0x18000000u);
        SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_GCI, 0x18010000u);

        CHECK(AppleBcmWifiOtpPlanForChip(chips[index], &plan), "plan exists");
        CHECK(AppleBcmWifiOtpResolveRegion(&erom, &plan, &address, &bytes),
              "region resolves");
        CHECK(AppleBcmWifiPlanWindowedAccess(address, bytes, J414S_BAR0_LENGTH,
                                             &base, &offset),
              "every region in the reference table fits in ONE window");
    }
}

static void
TestResolveFailsClosedWithoutTheCore(void)
{
    struct apple_bcm_wifi_erom_result erom;
    struct apple_bcm_wifi_otp_plan plan;
    uint32_t address = 0xdeadbeefu;
    uint32_t bytes = 0xdeadbeefu;

    memset(&erom, 0, sizeof(erom));
    SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON, 0x18000000u);
    /* No GCI core in this table. brcmfmac: "No OTP core" -> -ENODEV. */

    CHECK(AppleBcmWifiOtpPlanForChip(APPLE_BCM_WIFI_CHIP_ID_4387, &plan),
          "4387 plan");
    CHECK(!AppleBcmWifiOtpResolveRegion(&erom, &plan, &address, &bytes),
          "a missing OTP core must fail closed, not fall back to a constant");

    /* An unsupported plan can never resolve, even with every core present.
     * 0x4321 is not in the reference table and never will be; 4388 used to
     * stand in here and no longer can (asahi pcie.c:2429-2433). */
    memset(&erom, 0, sizeof(erom));
    SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_GCI, 0x18010000u);
    CHECK(!AppleBcmWifiOtpPlanForChip(0x00004321u, &plan),
          "a chip outside the reference table has no plan");
    CHECK(!AppleBcmWifiOtpResolveRegion(&erom, &plan, &address, &bytes),
          "an unsupported plan must not resolve to any address");

    /* And the 4388 plan itself still fails closed when the GCI core is not
     * in the EROM: a table entry is a permission to read an ENUMERATED base,
     * never a permission to read a constant. */
    memset(&erom, 0, sizeof(erom));
    SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON, 0x18000000u);
    CHECK(AppleBcmWifiOtpPlanForChip(APPLE_BCM_WIFI_CHIP_ID_4388, &plan),
          "4388 plan");
    CHECK(!AppleBcmWifiOtpResolveRegion(&erom, &plan, &address, &bytes),
          "4388 with no GCI core must fail closed too");
}

/*
 * THE FREEZE, RE-ENACTED.
 *
 * 0x18011800 is the address the old code reached: GCI (0x18010000) + 0x1000
 * for 0x1000 bytes, so the read ran from GCI+0x1000 to GCI+0x1fff. Assert
 * that nothing the driver can now plan -- for any chip, with the GCI core
 * exactly where the old constant assumed it was -- covers that address.
 */
static void
TestNothingPlansTheAddressThatFroze(void)
{
    static const uint32_t chips[] = {
        APPLE_BCM_WIFI_CHIP_ID_4355, APPLE_BCM_WIFI_CHIP_ID_4364,
        APPLE_BCM_WIFI_CHIP_ID_4377, APPLE_BCM_WIFI_CHIP_ID_4378,
        APPLE_BCM_WIFI_CHIP_ID_4387, APPLE_BCM_WIFI_CHIP_ID_4388,
    };
    const uint32_t frozeAt = 0x18011800u;
    size_t index;

    for (index = 0; index < sizeof(chips) / sizeof(chips[0]); index++) {
        struct apple_bcm_wifi_erom_result erom;
        struct apple_bcm_wifi_otp_plan plan;
        uint32_t address = 0;
        uint32_t bytes = 0;

        memset(&erom, 0, sizeof(erom));
        SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_CHIPCOMMON, 0x18000000u);
        SeedCore(&erom, APPLE_BCM_WIFI_CORE_ID_GCI, 0x18010000u);

        if (!AppleBcmWifiOtpPlanForChip(chips[index], &plan))
            continue;
        if (!AppleBcmWifiOtpResolveRegion(&erom, &plan, &address, &bytes))
            continue;
        CHECK(frozeAt < address || frozeAt >= address + bytes,
              "no planned OTP read may cover backplane 0x18011800");
    }
}

int
main(void)
{
    TestWindowSplitMatchesBrcmfmac();
    TestWindowRefusesStraddlingAccess();
    TestWindowRefusesDegenerateInputs();
    TestBar0LengthIsNotTheBound();
    TestWindowInvariantsHoldEverywhere();
    TestChip4388HasTheAsahiOtpRegion();
    TestSupportedChipsMatchTheReferenceTable();
    TestResolveUsesTheEnumeratedCoreBase();
    TestResolvedRegionIsWindowLegal();
    TestResolveFailsClosedWithoutTheCore();
    TestNothingPlansTheAddressThatFroze();

    if (failures != 0) {
        printf("AppleBcmWifi window/OTP tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleBcmWifi window/OTP tests: all checks passed\n");
    return 0;
}
