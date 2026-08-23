/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * The per-access MMIO planner and the variant table.
 *
 * WHY THIS SUITE EXISTS
 *
 * On J414s an MMIO access to an address the PCIe fabric does not decode is
 * completed as an Unsupported Request and arrives at the CPU as a synchronous
 * external abort (ESR EC=0x24, DFSC 0b010000). m1n1 traps it and the entire
 * guest stops until the machine is physically power-cycled. Three of those have
 * already been paid for. The only affordable place to get this arithmetic wrong
 * is here, on the host, so every branch of the refusal is exercised.
 *
 * Everything asserted below is either pure arithmetic or a constant cited to
 * hci_bcm4377.c in
 *   the Linux/Asahi M5 reference tree
 *     drivers/bluetooth/hci_bcm4377.c
 */
#include "../AppleBcmBluetoothCore.h"
#include "../AppleBcmBluetoothOtp.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

/* Register constants, transcribed here rather than included, so that a change
 * to AppleBcmBluetooth.h shows up as a failure instead of two headers quietly
 * agreeing on a new wrong value. (That header is KMDF-only and cannot be
 * compiled on the host.) */
#define TEST_BAR2_BOOTSTAGE        0x200454u /* hci_bcm4377.c:78 */
#define TEST_BAR2_RTI_STATUS       0x20045cu /* hci_bcm4377.c:87 */
#define TEST_BAR2_RTI_WINDOW_SIZE  0x20049cu /* hci_bcm4377.c:90 */
#define TEST_BAR0_DOORBELL         0x174u    /* hci_bcm4377.c:69 */
#define TEST_BAR0_HOST_WINDOW_SIZE 0x598u    /* hci_bcm4377.c:76 */

/*
 * Geometry measured on THIS machine by Mu's PciBusDxe (_TRA = +0x500000000):
 *   PCI [01|00|01:10]  BT BAR0  bus 0xC2010000  len 0x8000
 * A second measurement (live write-all-ones/read-back) reported 0x10000 for the
 * same BAR. The disagreement is unresolved and is recorded rather than papered
 * over; both are exercised because the planner must behave correctly for either.
 */
#define TEST_BAR0_LEN_PCIBUSDXE 0x8000u
#define TEST_BAR0_LEN_READBACK  0x10000u
#define TEST_BAR2_LEN_REAL      0x1000000u /* 16 MiB */

static void
TestPlanAcceptsEveryOffsetTheDriverActuallyTouches(void)
{
    /* BAR0: the highest register write plus the OTP window's last byte. */
    assert(AppleBcmBtPlanBarAccess(TEST_BAR0_LEN_PCIBUSDXE, TEST_BAR0_DOORBELL,
                                   4u));
    assert(AppleBcmBtPlanBarAccess(TEST_BAR0_LEN_PCIBUSDXE,
                                   TEST_BAR0_HOST_WINDOW_SIZE, 4u));
    assert(AppleBcmBtPlanBarAccess(TEST_BAR0_LEN_PCIBUSDXE,
                                   APPLE_BCM_BT_4388_OTP_OFFSET,
                                   APPLE_BCM_BT_OTP_SIZE));
    assert(AppleBcmBtPlanBarAccess(TEST_BAR0_LEN_READBACK,
                                   APPLE_BCM_BT_4388_OTP_OFFSET,
                                   APPLE_BCM_BT_OTP_SIZE));

    /* BAR2: the two-part sum, against the real 16 MiB aperture. */
    assert(AppleBcmBtPlanBar2Access(TEST_BAR2_LEN_REAL, 0x200000u,
                                    TEST_BAR2_BOOTSTAGE, 4u, NULL));
    assert(AppleBcmBtPlanBar2Access(TEST_BAR2_LEN_REAL, 0x200000u,
                                    TEST_BAR2_RTI_WINDOW_SIZE, 4u, NULL));
}

/*
 * THE HEADLINE CASE. An access whose offset is past the end of the mapping
 * must be REFUSED, and the refusal must be visible as a refusal -- never as an
 * address the caller then goes on to use.
 *
 * The numbers are the second measured freeze, transposed onto this function:
 * that one was a read at BAR2 + 0x14DFFFC against a BAR2 of 0x1000000, ~5.9 MiB
 * past the end.
 */
static void
TestPlanRefusesAnOffsetPastTheMappedBar(void)
{
    uint32_t effective = 0xdeadbeefu;

    /* Exactly the measured out-of-aperture read. */
    assert(!AppleBcmBtPlanBarAccess(0x1000000u, 0x14dfffcu, 4u));

    /* And through the BAR2 planner, where the offset is a sum: a register
     * constant that would be fine on its own becomes fatal once the variant
     * offset is added to a BAR2 that is only just big enough for the constant.
     * This is the two-part-addressing mistake, caught before it is issued. */
    assert(!AppleBcmBtPlanBar2Access(0x201000u /* BAR2 barely > 0x200454 */,
                                     0x200000u, TEST_BAR2_BOOTSTAGE, 4u,
                                     &effective));
    /* Refused means REFUSED: the out parameter must not have been written with
     * the very address that would have frozen the machine. */
    assert(effective == 0xdeadbeefu);

    /* Still refused when the sum itself is fine but the aperture is not. */
    assert(!AppleBcmBtPlanBar2Access(0x400000u, 0x200000u, TEST_BAR2_BOOTSTAGE,
                                     4u, &effective));
    assert(effective == 0xdeadbeefu);
}

static void
TestPlanIsExactAtTheBoundary(void)
{
    uint32_t effective = 0;

    /* Last fully-contained dword. */
    assert(AppleBcmBtPlanBarAccess(0x8000u, 0x7ffcu, 4u));
    /* One byte further and the access straddles the end. */
    assert(!AppleBcmBtPlanBarAccess(0x8000u, 0x7ffdu, 4u));
    assert(!AppleBcmBtPlanBarAccess(0x8000u, 0x8000u, 4u));

    /* A byte range that ends exactly on the boundary is fine... */
    assert(AppleBcmBtPlanBarAccess(0x423cu, APPLE_BCM_BT_4388_OTP_OFFSET,
                                   APPLE_BCM_BT_OTP_SIZE));
    /* ...and one byte short of it is not. This is the OTP read, which is the
     * FIRST BAR access the driver ever makes. */
    assert(!AppleBcmBtPlanBarAccess(0x423bu, APPLE_BCM_BT_4388_OTP_OFFSET,
                                    APPLE_BCM_BT_OTP_SIZE));

    /* Same, through the BAR2 sum. */
    assert(AppleBcmBtPlanBar2Access(0x2004a0u + 0x200000u, 0x200000u,
                                    TEST_BAR2_RTI_WINDOW_SIZE, 4u,
                                    &effective));
    assert(effective == 0x40049cu);
    assert(!AppleBcmBtPlanBar2Access(0x2004a0u + 0x200000u - 1u, 0x200000u,
                                     TEST_BAR2_RTI_WINDOW_SIZE, 4u, NULL));
}

/*
 * `Offset + Length <= MappedLength` is the obvious way to write this check and
 * it is WRONG: it wraps. A driver that used it would accept an offset near the
 * top of the address space and then issue the access.
 */
static void
TestPlanDoesNotWrapAround(void)
{
    assert(!AppleBcmBtPlanBarAccess(0x1000u, 0xfffffffcu, 8u));
    assert(!AppleBcmBtPlanBarAccess(0x1000u, 0xffffffffu, 4u));
    assert(!AppleBcmBtPlanBarAccess(0xffffffffu, 0xfffffffeu, 4u));
    /* The BAR2 sum must not wrap either. 0xffffff00 + 0x200454 exceeds 32 bits
     * and must be refused rather than truncated into a plausible offset. */
    assert(!AppleBcmBtPlanBar2Access(0x1000000u, 0xffffff00u,
                                     TEST_BAR2_BOOTSTAGE, 4u, NULL));
}

static void
TestPlanRefusesDegenerateInput(void)
{
    /* A zero-length access is a caller bug, not a free pass. */
    assert(!AppleBcmBtPlanBarAccess(0x8000u, 0u, 0u));
    assert(!AppleBcmBtPlanBar2Access(0x1000000u, 0x200000u,
                                     TEST_BAR2_BOOTSTAGE, 0u, NULL));
    /* An unmapped BAR is recorded as length 0, so every offset must refuse --
     * this is how the accessors' NULL/teardown case reaches the same answer. */
    assert(!AppleBcmBtPlanBarAccess(0u, 0u, 4u));
    assert(!AppleBcmBtPlanBarAccess(0u, 0x174u, 4u));
    /* A length larger than the whole mapping refuses even at offset 0. */
    assert(!AppleBcmBtPlanBarAccess(0x10u, 0u, 0x20u));
}

/*
 * The two-part sum must happen in exactly one place and must produce the value
 * the reference driver computes: bar2 + hw->bar2_offset + BCM4377_BAR2_<reg>
 * (hci_bcm4377.c:843-844). On BCM4388 BOOTSTAGE is at 0x400454, NOT 0x200454.
 */
static void
TestBar2SumMatchesTheReferenceDriver(void)
{
    uint32_t effective = 0;

    assert(AppleBcmBtPlanBar2Access(TEST_BAR2_LEN_REAL, 0x200000u,
                                    TEST_BAR2_BOOTSTAGE, 4u, &effective));
    assert(effective == 0x400454u);

    assert(AppleBcmBtPlanBar2Access(TEST_BAR2_LEN_REAL, 0x200000u,
                                    TEST_BAR2_RTI_STATUS, 4u, &effective));
    assert(effective == 0x40045cu);

    /* A variant with bar2_offset 0 (BCM4377/4378/4387) lands at 0x200454. The
     * planner must not fold BCM4388's offset in for everyone. */
    assert(AppleBcmBtPlanBar2Access(TEST_BAR2_LEN_REAL, 0u,
                                    TEST_BAR2_BOOTSTAGE, 4u, &effective));
    assert(effective == 0x200454u);
}

/* ------------------------------------------------------------------ *
 * The variant table: constants ENUMERATED from the PCI device id, not known.
 * ------------------------------------------------------------------ */

static void
TestVariantIsIdentifiedFromConfigurationSpace(void)
{
    /* Configuration dword 0x00 is vendor in the low half, device in the high
     * half. A live J414s Bluetooth function reads 14e4:5f72. */
    assert(AppleBcmBtDeviceIdFromConfigDword(0x5f7214e4u) ==
           APPLE_BCM4388_BT_DEVICE_ID);
    assert(AppleBcmBtDeviceIdFromConfigDword(0x5f7114e4u) ==
           APPLE_BCM4387_BT_DEVICE_ID);
    /* The all-ones read a function mid-FLR produces must not decode to a real
     * device id by accident -- and 0xffff has no table entry. */
    assert(AppleBcmBtGetVariant(
               AppleBcmBtDeviceIdFromConfigDword(0xffffffffu)) == NULL);
}

static void
TestBcm4388VariantCarriesTheMeasuredConstants(void)
{
    const APPLE_BCM_BT_VARIANT *variant =
        AppleBcmBtGetVariant(APPLE_BCM4388_BT_DEVICE_ID);

    assert(variant != NULL);
    /* hci_bcm4377.c bcm4377_hw_variants[BCM4388]: .id = 0x4388,
     * .otp_offset = 0x415c, .bar2_offset = 0x200000. */
    assert(variant->ChipId == 0x4388u);
    assert(variant->OtpOffset == 0x415cu);
    assert(variant->Bar2Offset == 0x200000u);

    /* The chip id is what the BD_ADDR placeholder test needs -- NOT the PCI
     * device id. bcm4377_is_valid_bdaddr() compares against hw->id, so a
     * placeholder 93:76:00:xx:88:43 must be recognised. */
    assert(variant->ChipId == APPLE_BCM_BT_CHIP_ID);
    assert(variant->ChipId != APPLE_BCM4388_BT_DEVICE_ID);
    {
        const uint8_t placeholder[6] = { 0x93, 0x76, 0x00, 0x11, 0x88, 0x43 };

        assert(AppleBcmBtIsPlaceholderBdAddr(placeholder, variant->ChipId));
        /* ...and the PCI device id must NOT match it, which is the bug this
         * pairing is here to keep fixed. */
        assert(!AppleBcmBtIsPlaceholderBdAddr(placeholder,
                                              APPLE_BCM4388_BT_DEVICE_ID));
    }

    /* And the table's own constants must plan inside the measured apertures. */
    assert(AppleBcmBtPlanBarAccess(TEST_BAR0_LEN_PCIBUSDXE, variant->OtpOffset,
                                   APPLE_BCM_BT_OTP_SIZE));
    assert(AppleBcmBtPlanBar2Access(TEST_BAR2_LEN_REAL, variant->Bar2Offset,
                                    TEST_BAR2_RTI_WINDOW_SIZE, 4u, NULL));
}

/*
 * BCM4387 is bound by the INF and must be REFUSED, not silently given
 * BCM4388's numbers.
 *
 * The test also proves why: 4387's own constants (hci_bcm4377.c
 * bcm4377_hw_variants[BCM4387], .otp_offset = 0x413c, no .bar2_offset) differ
 * from 4388's in exactly the two places that decide where an MMIO access
 * lands.
 */
static void
TestUnsupportedVariantsFailClosed(void)
{
    const uint32_t bcm4387OtpOffset = 0x413cu; /* hci_bcm4377.c:2494 */
    const uint32_t bcm4387Bar2Offset = 0u;     /* absent from the 4387 entry */

    assert(AppleBcmBtGetVariant(APPLE_BCM4387_BT_DEVICE_ID) == NULL);
    assert(AppleBcmBtGetVariant(0x0000u) == NULL);
    assert(AppleBcmBtGetVariant(0xffffu) == NULL);
    /* Wi-Fi function ids are not Bluetooth variants either. */
    assert(AppleBcmBtGetVariant(0x4434u) == NULL);

    /* The two constants really do differ, so "close enough" was never true. */
    assert(bcm4387OtpOffset != APPLE_BCM_BT_4388_OTP_OFFSET);
    assert(bcm4387Bar2Offset != 0x200000u);
    /* Running BCM4388's BAR2 offset on a 4387 addresses 0x400454 where the
     * register is at 0x200454 -- 2 MiB of wrong, and outside the aperture
     * entirely if 4387's BAR2 is the same 4 MiB the offsets suggest. */
    {
        uint32_t wrong = 0;
        uint32_t right = 0;

        assert(AppleBcmBtPlanBar2Access(0x1000000u, 0x200000u,
                                        TEST_BAR2_BOOTSTAGE, 4u, &wrong));
        assert(AppleBcmBtPlanBar2Access(0x1000000u, bcm4387Bar2Offset,
                                        TEST_BAR2_BOOTSTAGE, 4u, &right));
        assert(wrong != right);
        assert(wrong - right == 0x200000u);
        /* And on an aperture sized for the 4387 layout, the 4388 sum is
         * refused rather than issued -- fail closed, exactly as intended. */
        assert(!AppleBcmBtPlanBar2Access(0x201000u, 0x200000u,
                                         TEST_BAR2_BOOTSTAGE, 4u, NULL));
        assert(AppleBcmBtPlanBar2Access(0x201000u, bcm4387Bar2Offset,
                                        TEST_BAR2_BOOTSTAGE, 4u, NULL));
    }
}

/*
 * The whole-driver coverage gate and the per-access planner must agree about
 * the same geometry. They are independent code paths on purpose (one is a
 * hand-maintained high-water mark, the other cannot drift), so their agreement
 * is worth asserting rather than assuming.
 */
static void
TestCoverageGateAndPerAccessPlannerAgree(void)
{
    const APPLE_BCM_BT_VARIANT *variant =
        AppleBcmBtGetVariant(APPLE_BCM4388_BT_DEVICE_ID);
    const uint32_t bar2Highest = 0x2004a0u; /* RTI_WINDOW_SIZE + 4 */

    assert(variant != NULL);

    /* Whenever the coverage gate accepts, every access the driver makes must
     * plan; and at exactly one byte less it must refuse in BOTH places. */
    assert(AppleBcmBtValidateBarCoverage(0x423cu,
                                         variant->Bar2Offset + bar2Highest,
                                         variant->Bar2Offset));
    assert(AppleBcmBtPlanBarAccess(0x423cu, variant->OtpOffset,
                                   APPLE_BCM_BT_OTP_SIZE));
    assert(AppleBcmBtPlanBar2Access(variant->Bar2Offset + bar2Highest,
                                    variant->Bar2Offset,
                                    TEST_BAR2_RTI_WINDOW_SIZE, 4u, NULL));

    assert(!AppleBcmBtValidateBarCoverage(0x423bu,
                                          variant->Bar2Offset + bar2Highest,
                                          variant->Bar2Offset));
    assert(!AppleBcmBtPlanBarAccess(0x423bu, variant->OtpOffset,
                                    APPLE_BCM_BT_OTP_SIZE));

    assert(!AppleBcmBtValidateBarCoverage(
        0x423cu, variant->Bar2Offset + bar2Highest - 1u, variant->Bar2Offset));
    assert(!AppleBcmBtPlanBar2Access(variant->Bar2Offset + bar2Highest - 1u,
                                     variant->Bar2Offset,
                                     TEST_BAR2_RTI_WINDOW_SIZE, 4u, NULL));
}

int
main(void)
{
    TestPlanAcceptsEveryOffsetTheDriverActuallyTouches();
    TestPlanRefusesAnOffsetPastTheMappedBar();
    TestPlanIsExactAtTheBoundary();
    TestPlanDoesNotWrapAround();
    TestPlanRefusesDegenerateInput();
    TestBar2SumMatchesTheReferenceDriver();
    TestVariantIsIdentifiedFromConfigurationSpace();
    TestBcm4388VariantCarriesTheMeasuredConstants();
    TestUnsupportedVariantsFailClosed();
    TestCoverageGateAndPerAccessPlannerAgree();
    printf("AppleBcmBluetoothBarAccessTests: all tests passed\n");
    return 0;
}
