/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Regression tests for the BAR2 (TCM) aperture contract:
 *
 *     AppleBcmWifiPlanTcmAccess()   -- the ONE choke point
 *     AppleBcmWifiAdjustRamSize()   -- brcmf_pcie_adjust_ramsize()
 *
 * THE MEASURED FAULT these exist for
 * =================================
 * 2026-07-31, build/m2-pro-readiness/logs/boot-boot-agw-batt.log:959-971:
 *
 *   HV: stage 1 translation failed at VA 0x5c14dfffc
 *   ELR = 0xfffff8038e6dde04   AppleBcmWifi.sys + 0xde04 -- the
 *                              READ_REGISTER_ULONG inside HwRead32()
 *   ESR = 0x92000010           EC=0x24 DABORT_LOWER, ISS=0x10, i.e. a
 *                              synchronous EXTERNAL abort, NOT a translation
 *                              fault
 *   x0  = 0xffffdff159e00000   the mapped BAR2 base
 *   x1  = 0x00000000004dfffc   the offset
 *   x2  = 0x0000000000000004   the length
 *   x30 = 0xfffff8038e6dfddc   AppleBcmWifi.sys + 0xfddc -- the return address
 *                              inside TcmRead32()
 *
 * and, from the SAME boot, the resource list PnP actually granted this
 * function (PCI\VEN_14E4&DEV_4434, service AppleBcmWifi, resources_translated):
 *
 *   BAR0  raw '0301800000000fc2050000000000010000000000'
 *         -> start 0x5C20F0000, length 0x00010000
 *   BAR2  raw '03018000000000c1050000000000000100000000'
 *         -> start 0x5C1000000, length 0x01000000
 *
 * 0xffffdff159e00000 + 0x4dfffc == the faulting VA, and 0x5C1000000 +
 * 0x4dfffc == the faulting PA, so the driver mapped precisely what it was
 * granted and the access was 4.87 MiB INSIDE its own 16 MiB aperture.
 *
 * That is the whole lesson: fitting inside the granted BAR is NECESSARY AND
 * NOT SUFFICIENT. A PCIe endpoint claims every address inside a BAR it
 * decodes and answers the ones it does not back with an Unsupported Request,
 * which on this platform is a synchronous external abort, which m1n1 traps,
 * which stops the entire guest and costs a physical reboot.
 *
 * (The 0xC0000000/16 MiB BAR2 that an earlier reading of this fault attributed
 * to the Wi-Fi function belongs to PCI\VEN_14E4&DEV_5F72 -- fn1, the Bluetooth
 * controller -- in the same resource dump. TestGrantedGeometryIsTheWifiOne()
 * below pins that down so the conflation cannot come back.)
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

/* MEASURED, 2026-07-31, from the translated resource list quoted above. */
#define J414S_WIFI_BAR2_LENGTH 0x01000000u
#define J414S_WIFI_BAR2_BUS_BASE 0xC1000000u
#define J414S_BT_BAR2_BUS_BASE 0xC0000000u
/* m1n1 WLANBackplane4388, trace_wlan.py:459-460. */
#define J414S_RAM_BASE 0x00200000u
#define J414S_RAM_SIZE 0x002e0000u
/* The offset in x1 at the fault: RamBase + RamSize - 4. */
#define J414S_FAULT_OFFSET 0x004dfffcu
/* BAR0's granted length from the same resource list -- the aperture the
 * backplane route's 4 KiB window lives at the bottom of. */
#define J414S_WIFI_BAR0_LENGTH 0x00010000u

static struct apple_bcm_wifi_tcm_bounds
ProvenBounds(void)
{
    struct apple_bcm_wifi_tcm_bounds bounds;

    bounds.bar2_length = J414S_WIFI_BAR2_LENGTH;
    bounds.ram_base = J414S_RAM_BASE;
    bounds.ram_size = J414S_RAM_SIZE;
    bounds.window_proven = 1;
    return bounds;
}

/* ------------------------------------------------------------------ */
/* The fault itself                                                    */
/* ------------------------------------------------------------------ */

/*
 * THE TEST THAT FAILS AGAINST THE OLD SOURCE.
 *
 * The old TcmInRange() was
 *     Bar2 != NULL && Length <= Bar2Length && Offset <= Bar2Length - Length
 * and with Bar2Length = 0x1000000 that ACCEPTS offset 0x4dfffc. It is the
 * accept that froze the guest. An unproven window must refuse it.
 */
static void
TestUnprovenWindowRefusesTheAccessThatFroze(void)
{
    struct apple_bcm_wifi_tcm_bounds bounds = ProvenBounds();
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_OK;

    bounds.window_proven = 0;
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_FAULT_OFFSET, 4, &verdict),
          "TCM+0x4dfffc must be refused while the RAM window is unproven");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN,
          "the refusal must be attributed to the unproven window");

    /* And it must refuse the accesses that PRECEDED it on that boot, which
     * were writes and therefore posted and therefore silent: the firmware
     * copy at RamBase, the top-of-RAM zero, and the reset vector at 0. */
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_RAM_BASE, 0x1000, NULL),
          "the firmware copy must be refused while the window is unproven");
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_FAULT_OFFSET, 4, NULL),
          "the top-of-RAM zero must be refused while the window is unproven");
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 0, 4, NULL),
          "even the reset vector must be refused while the window is "
          "unproven");
}

/* Once the window IS proven, the same access is exactly the one that must be
 * allowed -- otherwise the fix has simply broken bring-up instead. */
static void
TestProvenWindowAllowsTheTopOfRamWord(void)
{
    struct apple_bcm_wifi_tcm_bounds bounds = ProvenBounds();
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_UNMAPPED;

    CHECK(AppleBcmWifiPlanTcmAccess(&bounds, J414S_FAULT_OFFSET, 4, &verdict),
          "a proven window must allow the top-of-RAM shared-address word");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OK, "and say so");
    CHECK(AppleBcmWifiPlanTcmAccess(&bounds, J414S_RAM_BASE, 4, NULL),
          "a proven window must allow the base of RAM");
    CHECK(AppleBcmWifiPlanTcmAccess(&bounds, J414S_RAM_BASE,
                                    J414S_RAM_SIZE, NULL),
          "a proven window must allow the whole firmware image copy");
}

static void
TestNativeTcmBackendSelection(void)
{
    struct apple_bcm_wifi_tcm_bounds bounds = ProvenBounds();

    CHECK(AppleBcmWifiSelectTcmBackend(&bounds, 0) ==
              APPLE_BCM_WIFI_TCM_BACKEND_BAR2,
          "a full derived RAM window inside BAR2 selects direct BAR2");
    CHECK(AppleBcmWifiSelectTcmBackend(NULL, 0) ==
              APPLE_BCM_WIFI_TCM_BACKEND_NONE,
          "a missing geometry selects no route");
    bounds.window_proven = 0;
    CHECK(AppleBcmWifiSelectTcmBackend(&bounds, 0) ==
              APPLE_BCM_WIFI_TCM_BACKEND_NONE,
          "an underived RAM window selects no route");
    bounds = ProvenBounds();
    bounds.bar2_length = bounds.ram_base + bounds.ram_size - 1u;
    CHECK(AppleBcmWifiSelectTcmBackend(&bounds, 0) ==
              APPLE_BCM_WIFI_TCM_BACKEND_NONE,
          "a translated BAR2 grant one byte short selects no route");
    bounds = ProvenBounds();
    bounds.ram_size = 0u;
    CHECK(AppleBcmWifiSelectTcmBackend(&bounds, 0) ==
              APPLE_BCM_WIFI_TCM_BACKEND_NONE,
          "zero RAM selects no route");

    /* The backplane route needs a derived RAM window and NOTHING about BAR2:
     * it never issues a BAR2 transaction. MEASURED 2026-08-06 in m1n1, both
     * directions, after the sys_mem edge. */
    bounds = ProvenBounds();
    bounds.bar2_length = 0x1000u;
    CHECK(AppleBcmWifiSelectTcmBackend(&bounds, 1) ==
              APPLE_BCM_WIFI_TCM_BACKEND_BACKPLANE,
          "the backplane route ignores a BAR2 grant too small for the window");
    bounds.window_proven = 0;
    CHECK(AppleBcmWifiSelectTcmBackend(&bounds, 1) ==
              APPLE_BCM_WIFI_TCM_BACKEND_NONE,
          "but it still requires a RAM window derived from the memory core");
    bounds = ProvenBounds();
    bounds.ram_size = 0u;
    CHECK(AppleBcmWifiSelectTcmBackend(&bounds, 1) ==
              APPLE_BCM_WIFI_TCM_BACKEND_NONE,
          "and zero RAM selects no route on either path");
}

static void
TestMsiClaimSemantics(void)
{
    const uint32_t understood = 0x0000ffffu;

    CHECK(AppleBcmWifiShouldClaimInterrupt(1, 1, 0u, understood),
          "a dedicated MSI is claimed after firmware clears mailbox status");
    CHECK(AppleBcmWifiShouldClaimInterrupt(1, 0, 0u, understood),
          "a dedicated MSI does not depend on a BAR read");
    CHECK(AppleBcmWifiShouldClaimInterrupt(1, 1, 0x80000000u, understood),
          "a dedicated MSI cannot belong to a sharing partner");
    CHECK(!AppleBcmWifiShouldClaimInterrupt(0, 1, 0u, understood),
          "a shared line with zero status is not claimed");
    CHECK(!AppleBcmWifiShouldClaimInterrupt(0, 0, 1u, understood),
          "a shared line with an unreadable status is not claimed");
    CHECK(!AppleBcmWifiShouldClaimInterrupt(0, 1, 0x80000000u, understood),
          "a shared line with no understood bit is not claimed");
    CHECK(AppleBcmWifiShouldClaimInterrupt(0, 1, 1u, understood),
          "a shared line with an understood bit is claimed");
}

/*
 * The reset vector goes to TCM offset ZERO, outside [rambase, rambase+size)
 * -- brcmf_pcie_buscore_activate(), pcie.c:1900-1906. It used to be the one
 * exemption here.
 *
 * MEASURED 2026-08-06, and the exemption is now REFUSED. With the aperture
 * proven open in m1n1 by the sys_mem reset->up edge, the whole window was
 * swept: BAR2+0x000000 and BAR2+0x100000 abort, while BAR2+0x200000
 * (0xdd404082), +0x280000 and +0x3ffffc return varied SRAM. The aperture is
 * live from RamBase upward and DEAD BELOW IT even when everything works, so
 * offset 0 is not "the base of RAM" -- it is outside the decode. Upstream's
 * unconditional write_tcm32(0, rstvec) would be a posted write into nothing,
 * which this driver has already seen hang a machine once.
 */
static void
TestResetVectorAtOffsetZeroIsRefused(void)
{
    struct apple_bcm_wifi_tcm_bounds bounds = ProvenBounds();
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_UNMAPPED;

    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 0, 4, &verdict),
          "TCM offset 0 is outside the measured decode and must be refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW, "and say so");

    /* But only those four bytes. Everything else below rambase is not a
     * documented access and must not become one by accident. */
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 4, 4, &verdict),
          "TCM+4 is not the reset vector and is below the RAM window");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW,
          "and must be attributed to the RAM window, not the aperture");
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 0, 8, NULL),
          "an 8-byte access at offset 0 straddles out of the exception");
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_RAM_BASE - 4, 4, NULL),
          "the word just below the RAM window must be refused");
}

/* ------------------------------------------------------------------ */
/* The aperture bound -- necessary, if not sufficient                  */
/* ------------------------------------------------------------------ */

/*
 * The bound is the length from the TRANSLATED resource list. This test is
 * written against a hypothetical over-large RAM window precisely because the
 * brief that commissioned this work expected one: a ramsize that runs past
 * the granted BAR2 must be refused, not clamped and not issued.
 */
static void
TestRamWindowLargerThanTheGrantedBarIsRefused(void)
{
    struct apple_bcm_wifi_tcm_bounds bounds = ProvenBounds();
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_OK;

    /* 0x12e0000 is the size that WOULD have put the top-of-RAM word at
     * BAR2 + 0x14dfffc, which is what the fault was first read as. */
    bounds.ram_size = 0x012e0000u;
    CHECK(bounds.ram_base + bounds.ram_size > J414S_WIFI_BAR2_LENGTH,
          "this fixture must actually overhang the aperture");

    /* Inside the claimed RAM window, outside the granted BAR: the aperture
     * bound has to win, and it has to win before the RAM-window bound is even
     * consulted. */
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 0x014dfffcu, 4, &verdict),
          "an offset past the granted BAR2 must be refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OUT_OF_APERTURE,
          "and must be attributed to the aperture");

    /* A window that overhangs is not a window. Even an offset that DOES fit
     * inside the aperture must be refused while the geometry is incoherent,
     * because a size that cannot be true says nothing about what is backed. */
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_RAM_BASE, 4, &verdict),
          "an incoherent RAM window must not authorise anything");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN,
          "an overhanging window is not a proven window");
}

static void
TestApertureEdgeArithmetic(void)
{
    struct apple_bcm_wifi_tcm_bounds bounds = ProvenBounds();
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_OK;

    /* Make the RAM window cover the whole aperture so the aperture bound is
     * the only thing under test. */
    bounds.ram_base = 0;
    bounds.ram_size = J414S_WIFI_BAR2_LENGTH;

    CHECK(AppleBcmWifiPlanTcmAccess(&bounds, J414S_WIFI_BAR2_LENGTH - 4, 4,
                                    NULL),
          "the last word of the aperture is inside it");
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_WIFI_BAR2_LENGTH - 3, 4,
                                     &verdict),
          "a word straddling the end of the aperture must be refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OUT_OF_APERTURE, "and say so");
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_WIFI_BAR2_LENGTH, 4, NULL),
          "one past the end must be refused");

    /* offset + length must not be computed in a way that can wrap. */
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 0xfffffffcu, 8, &verdict),
          "an offset near ULONG_MAX must be refused, not wrapped");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OUT_OF_APERTURE, "and say so");
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 0xffffffffu, 0xffffffffu, NULL),
          "a maximal offset and length must be refused");
}

static void
TestDegenerateInputsFailClosed(void)
{
    struct apple_bcm_wifi_tcm_bounds bounds = ProvenBounds();
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_OK;

    CHECK(!AppleBcmWifiPlanTcmAccess(NULL, 0, 4, &verdict),
          "a NULL bounds must be refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_UNMAPPED,
          "and read as an unmapped aperture");

    /* A NULL verdict pointer must be tolerated, not dereferenced. */
    CHECK(!AppleBcmWifiPlanTcmAccess(NULL, 0, 4, NULL),
          "a NULL verdict must not turn a refusal into an accept");

    bounds = ProvenBounds();
    bounds.bar2_length = 0;
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 0, 4, &verdict),
          "a zero-length BAR2 is an unmapped BAR2");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_UNMAPPED, "and say so");

    bounds = ProvenBounds();
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_RAM_BASE, 0, &verdict),
          "a zero-length access must be refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_BAD_LENGTH, "and say so");
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, 0,
                                     J414S_WIFI_BAR2_LENGTH + 1u, &verdict),
          "a length larger than the whole aperture must be refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_BAD_LENGTH, "and say so");

    bounds = ProvenBounds();
    bounds.ram_size = 0;
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, J414S_RAM_BASE, 4, &verdict),
          "a proven window with a zero size is a contradiction");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN, "and say so");
}

/*
 * Exhaustive over a scaled-down aperture: no input may produce an accept
 * whose byte range escapes either bound. This is the property the driver
 * actually depends on; the cases above are just the interesting witnesses.
 */
static void
TestNoAcceptEverEscapesEitherBound(void)
{
    const uint32_t bar2 = 4096;
    uint32_t base;
    uint32_t size;
    uint32_t offset;
    uint32_t length;
    int escapes = 0;

    for (base = 0; base <= bar2; base += 256) {
        for (size = 0; size <= bar2; size += 256) {
            struct apple_bcm_wifi_tcm_bounds bounds;

            bounds.bar2_length = bar2;
            bounds.ram_base = base;
            bounds.ram_size = size;
            bounds.window_proven = 1;

            for (offset = 0; offset <= bar2 + 8; offset += 4) {
                for (length = 0; length <= 8; length++) {
                    enum apple_bcm_wifi_tcm_verdict verdict =
                        APPLE_BCM_WIFI_TCM_UNMAPPED;

                    if (!AppleBcmWifiPlanTcmAccess(&bounds, offset, length,
                                                   &verdict))
                        continue;
                    if (verdict != APPLE_BCM_WIFI_TCM_OK) {
                        escapes++;
                        continue;
                    }
                    /* Inside the aperture, always. */
                    if (length == 0 || length > bar2 ||
                        offset > bar2 - length) {
                        escapes++;
                        continue;
                    }
                    /* And either the reset vector, or inside the RAM. */
                    if (offset + length <=
                        APPLE_BCM_WIFI_TCM_RESET_VECTOR_BYTES)
                        continue;
                    if (size == 0 || base > bar2 || size > bar2 - base) {
                        escapes++;
                        continue;
                    }
                    if (offset < base || offset > base + size - length)
                        escapes++;
                }
            }
        }
    }
    CHECK(escapes == 0,
          "no accepted TCM access may escape the aperture or the RAM window");
}

/* ------------------------------------------------------------------ */
/* brcmf_pcie_adjust_ramsize()                                         */
/* ------------------------------------------------------------------ */

static void
PutLe32(uint8_t *Buffer, uint32_t Value)
{
    Buffer[0] = (uint8_t)(Value & 0xffu);
    Buffer[1] = (uint8_t)((Value >> 8) & 0xffu);
    Buffer[2] = (uint8_t)((Value >> 16) & 0xffu);
    Buffer[3] = (uint8_t)((Value >> 24) & 0xffu);
}

/*
 * pcie.c:1595-1614. The record is 'SMAR' at +0x6c followed by the size at
 * +0x70, and it is only read when the image is long enough to contain it
 * (BRCMF_RAMSIZE_OFFSET + 8).
 */
static void
TestAdjustRamSizeMatchesBrcmfmac(void)
{
    uint8_t image[256];
    uint32_t size;

    memset(image, 0, sizeof(image));
    size = 0xdeadbeefu;
    CHECK(!AppleBcmWifiAdjustRamSize(image, sizeof(image), &size),
          "an image with no SMAR record must not adjust the ramsize");
    CHECK(size == 0xdeadbeefu, "and must leave the caller's value alone");

    PutLe32(image + APPLE_BCM_WIFI_RAMSIZE_OFFSET,
            APPLE_BCM_WIFI_RAMSIZE_MAGIC);
    PutLe32(image + APPLE_BCM_WIFI_RAMSIZE_OFFSET + 4, 0x002e0000u);
    size = 0;
    CHECK(AppleBcmWifiAdjustRamSize(image, sizeof(image), &size),
          "an image with a SMAR record must adjust the ramsize");
    CHECK(size == 0x002e0000u, "to the little-endian word that follows it");

    /* Too short to hold the record: mainline returns before reading it, and
     * so must this, or a 0x6c-byte image reads off the end. */
    size = 0;
    CHECK(!AppleBcmWifiAdjustRamSize(image,
                                     APPLE_BCM_WIFI_RAMSIZE_OFFSET + 7u,
                                     &size),
          "an image one byte too short must not be parsed");
    CHECK(AppleBcmWifiAdjustRamSize(image, APPLE_BCM_WIFI_RAMSIZE_OFFSET + 8u,
                                    &size),
          "an image exactly long enough must be parsed");

    /* A wrong magic is not a record. */
    PutLe32(image + APPLE_BCM_WIFI_RAMSIZE_OFFSET,
            APPLE_BCM_WIFI_RAMSIZE_MAGIC ^ 1u);
    size = 0x11111111u;
    CHECK(!AppleBcmWifiAdjustRamSize(image, sizeof(image), &size),
          "a near-miss magic must not be treated as a record");
    CHECK(size == 0x11111111u, "and must leave the caller's value alone");

    CHECK(!AppleBcmWifiAdjustRamSize(NULL, sizeof(image), &size),
          "a NULL image must fail closed");
    CHECK(!AppleBcmWifiAdjustRamSize(image, sizeof(image), NULL),
          "a NULL out-parameter must fail closed");
}

/*
 * The case the brief asked for, end to end: an image whose ramsize record
 * runs past the granted BAR2. brcmf_pcie_adjust_ramsize() assigns it
 * unconditionally (pcie.c:1613); here the assignment must be refused, and the
 * refusal must be visible as a planner verdict rather than as an address.
 */
static void
TestImageRamSizeLargerThanTheGrantedBarIsRefused(void)
{
    uint8_t image[256];
    struct apple_bcm_wifi_tcm_bounds bounds = ProvenBounds();
    uint32_t size = J414S_RAM_SIZE;
    uint32_t topOfRam;
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_OK;

    memset(image, 0, sizeof(image));
    PutLe32(image + APPLE_BCM_WIFI_RAMSIZE_OFFSET,
            APPLE_BCM_WIFI_RAMSIZE_MAGIC);
    /* 32 MiB: larger than the 16 MiB BAR2 PnP granted, and larger than
     * BRCMF_CHIP_MAX_MEMSIZE (chip.c:805-808). */
    PutLe32(image + APPLE_BCM_WIFI_RAMSIZE_OFFSET + 4, 0x02000000u);

    CHECK(AppleBcmWifiAdjustRamSize(image, sizeof(image), &size),
          "the oversized record must still be recognised as a record");
    CHECK(size == 0x02000000u, "and reported verbatim");
    CHECK(size > APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE,
          "the driver must have a reference bound to reject it against");
    CHECK(bounds.ram_base + size > bounds.bar2_length,
          "and it must genuinely overhang the granted aperture");

    /*
     * Had it been taken, the very next access would have been the top-of-RAM
     * word at rambase + ramsize - 4 (pcie.c:1716). Drive exactly that through
     * the choke point and require a refusal rather than an address.
     */
    bounds.ram_size = size;
    topOfRam = bounds.ram_base + size - 4u;
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, topOfRam, 4, &verdict),
          "the top-of-RAM word of an oversized image must be refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OUT_OF_APERTURE,
          "and refused for running past the granted BAR2");

    /* And with the size left where the sys_mem core put it, the same image
     * simply does not fit in RAM -- also a refusal, never a truncated copy. */
    bounds.ram_size = J414S_RAM_SIZE;
    CHECK(!AppleBcmWifiPlanTcmAccess(&bounds, topOfRam, 4, NULL),
          "and it must stay refused once the derived size is restored");
}

/* ------------------------------------------------------------------ */
/* The latched BAR0 window bound                                       */
/* ------------------------------------------------------------------ */

/*
 * The bound this replaces was `Offset + sizeof(ULONG) > granule`. Written as
 * an addition it WRAPS, and a wrapped sum is <= any bound, so the guard
 * passed and the dereference went ahead. Latent -- every caller passes a
 * constant <= 0xc34 -- but identical in shape to the bound that froze the
 * guest, so it gets a test rather than a promise.
 */
static void
TestLatchedAccessBoundCannotWrap(void)
{
    const uint32_t bar0 = 0x10000u;
    uint32_t offset;

    /* The witness. In 32-bit arithmetic 0xfffffffc + 4 == 0, which is <=
     * 0x1000; assert that here so the test states the defect, not just the
     * fix. */
    CHECK((uint32_t)(0xfffffffcu + 4u) == 0u,
          "the addition form really does wrap -- this is the defect");
    CHECK(!AppleBcmWifiPlanLatchedAccess(0xfffffffcu, 4, bar0),
          "an offset of 0xfffffffc must be refused, not wrapped to 0");
    CHECK(!AppleBcmWifiPlanLatchedAccess(0xffffffffu, 4, bar0),
          "nor may 0xffffffff be accepted");
    CHECK(!AppleBcmWifiPlanLatchedAccess(0xfffff000u, 0x1000u, bar0),
          "nor a maximal offset with a full-granule length");

    /* The real registers, which must all still be accepted: every
     * APPLE_BCM_WIFI_PCIE2_* offset is <= 0xc34. */
    CHECK(AppleBcmWifiPlanLatchedAccess(0xc34u, 4, bar0),
          "the highest real register must remain reachable");
    CHECK(AppleBcmWifiPlanLatchedAccess(0, 4, bar0),
          "and so must offset 0");

    /* Edges of the granule. */
    CHECK(AppleBcmWifiPlanLatchedAccess(0x1000u - 4u, 4, bar0),
          "the last word of the granule is inside it");
    CHECK(!AppleBcmWifiPlanLatchedAccess(0x1000u - 3u, 4, bar0),
          "a word straddling the end of the granule must be refused");
    CHECK(!AppleBcmWifiPlanLatchedAccess(0x1000u, 4, bar0),
          "one past the granule must be refused");
    CHECK(!AppleBcmWifiPlanLatchedAccess(0x8000u, 4, bar0),
          "BAR0's length is NOT the bound: 0x8000 is a different aperture");

    /* Degenerate inputs. */
    CHECK(!AppleBcmWifiPlanLatchedAccess(0, 0, bar0),
          "a zero-length access must be refused");
    CHECK(!AppleBcmWifiPlanLatchedAccess(0, 0x1001u, bar0),
          "a length larger than the granule must be refused");
    CHECK(!AppleBcmWifiPlanLatchedAccess(0, 4, 0x800u),
          "a BAR0 shorter than one granule cannot host the window");

    /* Exhaustive across the granule and just past it. */
    for (offset = 0; offset <= 0x1010u; offset++) {
        int allowed = AppleBcmWifiPlanLatchedAccess(offset, 4, bar0);
        int expected = offset <= 0x1000u - 4u;

        if (allowed != expected) {
            CHECK(0, "latched bound disagrees with offset <= granule - 4");
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Provenance                                                          */
/* ------------------------------------------------------------------ */

/*
 * fn0 and fn1 of this device BOTH have a 16 MiB BAR2, at 0xC1000000 and
 * 0xC0000000 respectively. The first reading of the 2026-07-31 fault took the
 * Bluetooth function's base for the Wi-Fi function's and concluded the access
 * was 5.9 MiB past the end of the aperture; it was 4.87 MiB inside it, and the
 * two diagnoses call for opposite fixes. Pin the arithmetic so the conflation
 * cannot recur.
 */
static void
TestGrantedGeometryIsTheWifiOne(void)
{
    const uint64_t faultPhysical = 0x5c14dfffcull;
    const uint64_t wifiBar2Physical = 0x5c1000000ull;

    CHECK(wifiBar2Physical + J414S_FAULT_OFFSET == faultPhysical,
          "the fault PA must decompose as the Wi-Fi BAR2 base plus 0x4dfffc");
    CHECK(J414S_FAULT_OFFSET < J414S_WIFI_BAR2_LENGTH,
          "and that offset is INSIDE the 16 MiB the Wi-Fi function was "
          "granted -- the access was never out of aperture");
    CHECK(J414S_FAULT_OFFSET == J414S_RAM_BASE + J414S_RAM_SIZE - 4u,
          "and it is exactly rambase + ramsize - 4, the top-of-RAM word");
    CHECK(J414S_WIFI_BAR2_BUS_BASE != J414S_BT_BAR2_BUS_BASE,
          "fn0 and fn1 do not share a BAR2 base");
    CHECK(J414S_BT_BAR2_BUS_BASE + 0x14dfffcu ==
              J414S_WIFI_BAR2_BUS_BASE + J414S_FAULT_OFFSET,
          "0xC0000000 + 0x14dfffc is the same address by the wrong route -- "
          "this identity is what made the misattribution look consistent");
}


/*
 * ==========================================================================
 * THE BAR0-WINDOW ROUTE (0.27.0.0): AppleBcmWifiPlanTcmBackplaneAccess().
 * ==========================================================================
 *
 * The route exists because BAR2 cannot be probed from inside Windows at all:
 * a read at an address the endpoint does not claim aborts, and a write to the
 * same address does not retire and WEDGED this machine on 2026-08-01. The
 * planner below is what stands between a 2 270 871-byte copy and an address
 * nobody has established the silicon backs, so it gets the same treatment the
 * BAR2 planner got: every boundary, every degenerate input, and the specific
 * arithmetic shape that caused the original freeze.
 *
 * WHAT IS DELIBERATELY NOT TESTED HERE, because it cannot be: whether
 * backplane 0x200000 IS the firmware RAM. That is a measurement, it is what
 * the six-access round trip in AppleBcmWifiHwProbeBackplaneTcm() exists to
 * take, and no host test can substitute for it. These tests only guarantee
 * that if the base is wrong, the driver computes a WRONG ADDRESS RATHER THAN
 * AN OUT-OF-BOUNDS ONE -- so the failure is a mismatch the record can name
 * instead of a stray write into some other core's registers.
 */
static void
TestBackplaneRouteTranslatesTheFlatModel(void)
{
    uint32_t address = 0xdeadbeefu;
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_UNMAPPED;

    /* Base 0: TCM offset X is backplane X, which is what m1n1's tracer and
     * brcmfmac's SDIO path between them imply for this part. */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(0u, J414S_RAM_BASE, J414S_RAM_SIZE,
                                             J414S_RAM_BASE, 4u, &address,
                                             &verdict) == 1,
          "RamBase plans under the flat model");
    CHECK(address == J414S_RAM_BASE,
          "and TCM offset RamBase is backplane RamBase");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OK, "with an OK verdict");

    /* The top-of-RAM word -- the exact offset that froze the guest through
     * BAR2 -- must plan, because the download's last store lands there. */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(
              0u, J414S_RAM_BASE, J414S_RAM_SIZE,
              J414S_RAM_BASE + J414S_RAM_SIZE - 4u, 4u, &address,
              &verdict) == 1,
          "the top-of-RAM word plans");
    CHECK(address == J414S_FAULT_OFFSET,
          "and it is the same offset BAR2 aborted on, now expressed as a "
          "backplane address");

    /* A non-zero base shifts every address by exactly that much and nothing
     * else. This is the whole point of the base being a Parameter: an
     * alternative costs one boot, not one build. */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(0x18000000u, J414S_RAM_BASE,
                                             J414S_RAM_SIZE, J414S_RAM_BASE,
                                             4u, &address, &verdict) == 1,
          "a shifted base still plans");
    CHECK(address == 0x18000000u + J414S_RAM_BASE,
          "and shifts the backplane address by exactly the base");
}

static void
TestBackplaneRouteKeepsTheRamWindowRule(void)
{
    uint32_t address = 0xdeadbeefu;
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_OK;

    /* One byte below the window. The BAR2 planner refuses this; the two
     * routes must agree about what is legal, or a route switch becomes a new
     * bug. */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(0u, J414S_RAM_BASE, J414S_RAM_SIZE,
                                             J414S_RAM_BASE - 4u, 4u, &address,
                                             &verdict) == 0,
          "an offset below RamBase is refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW,
          "and named as outside the RAM window");
    CHECK(address == 0u, "and no address is produced");

    /* One byte past the end. */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(
              0u, J414S_RAM_BASE, J414S_RAM_SIZE,
              J414S_RAM_BASE + J414S_RAM_SIZE - 3u, 4u, &address,
              &verdict) == 0,
          "an access straddling the top of the window is refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_OUT_OF_RAM_WINDOW,
          "and named");

    /* Offset 0 is refused on BOTH routes as of 0.41.0.0, for the same
     * measured reason: the aperture does not decode below RamBase even when
     * it is fully open. The two planners must agree, and they must agree on
     * what was measured rather than on what upstream assumes. */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(0u, J414S_RAM_BASE, J414S_RAM_SIZE,
                                             0u, 4u, &address, &verdict) == 0,
          "TCM offset 0 is refused on the backplane route too");
}

static void
TestBackplaneRouteCannotWrapOrAlias(void)
{
    uint32_t address = 0xdeadbeefu;
    enum apple_bcm_wifi_tcm_verdict verdict = APPLE_BCM_WIFI_TCM_OK;

    /*
     * A base that pushes the top of the RAM window past 0xffffffff would
     * silently ALIAS to a low backplane address -- and the low backplane is
     * where the RAM itself lives, so the aliased write would land somewhere
     * plausible and be indistinguishable from a correct one. This is the
     * failure mode the BAR2 planner never had to consider, because BAR2 is
     * bounded by a length rather than by a 32-bit address space.
     */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(
              0xffff0000u, J414S_RAM_BASE, J414S_RAM_SIZE,
              J414S_RAM_BASE + J414S_RAM_SIZE - 4u, 4u, &address,
              &verdict) == 0,
          "a base that would wrap 32 bits is refused");
    CHECK(address == 0u, "and produces no address to alias with");

    /* The wrapping addition shape that caused the 2026-07-31 freeze: an
     * offset near the top with a length that makes Offset + Length roll over
     * to a small number, which compares <= every bound and PASSES. */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(0u, J414S_RAM_BASE, J414S_RAM_SIZE,
                                             0xfffffffcu, 8u, &address,
                                             &verdict) == 0,
          "offset 0xfffffffc with length 8 must not wrap into a pass");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_BAD_LENGTH, "and is named a bad length");

    /* Zero length, a zero-sized window, and a NULL out-pointer all fail
     * closed with a verdict rather than by writing through a null. */
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(0u, J414S_RAM_BASE, J414S_RAM_SIZE,
                                             J414S_RAM_BASE, 0u, &address,
                                             &verdict) == 0,
          "zero length is refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_BAD_LENGTH, "and named");
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(0u, J414S_RAM_BASE, 0u,
                                             J414S_RAM_BASE, 4u, &address,
                                             &verdict) == 0,
          "an underived RAM window is refused");
    CHECK(verdict == APPLE_BCM_WIFI_TCM_WINDOW_UNPROVEN, "and named");
    CHECK(AppleBcmWifiPlanTcmBackplaneAccess(0u, J414S_RAM_BASE, J414S_RAM_SIZE,
                                             J414S_RAM_BASE, 4u, NULL,
                                             &verdict) == 0,
          "a NULL address pointer is refused rather than dereferenced");
}

/*
 * THE PROPERTY THE DOWNLOAD LOOP DEPENDS ON, stated as arithmetic.
 *
 * TcmBackplaneChunk() splits every transfer at the 4 KiB window granule and
 * re-plans each chunk. That split is only correct if the page offset the
 * window planner returns is congruent to the backplane address modulo 4096 --
 * otherwise the three-phase alignment prologue would align the page offset
 * while leaving the backplane address unaligned, which is the 0.12.0.0
 * STATUS_DATATYPE_MISALIGNMENT all over again on a different aperture.
 *
 * It holds because AppleBcmWifiPlanWindowedAccess() computes the page offset
 * as `address & (granule - 1)` by construction. Sweeping the whole granule
 * proves it for every residue rather than for the one the image happens to
 * produce.
 */
static void
TestBackplaneChunkAlignmentIsCongruent(void)
{
    uint32_t residue;
    int mismatches = 0;

    for (residue = 0; residue < APPLE_BCM_WIFI_BAR0_WINDOW_BYTES; residue++) {
        uint32_t address = J414S_RAM_BASE + residue;
        uint32_t pageBase = 0;
        uint32_t pageOffset = 0;

        if (!AppleBcmWifiPlanWindowedAccess(address, 1u, J414S_WIFI_BAR0_LENGTH,
                                            &pageBase, &pageOffset)) {
            mismatches++;
            continue;
        }
        if ((pageOffset & 3u) != (address & 3u))
            mismatches++;
        if (pageBase + pageOffset != address)
            mismatches++;
    }
    CHECK(mismatches == 0,
          "the window page offset is congruent to the backplane address "
          "modulo the granule for every residue, so the copy loop's alignment "
          "prologue aligns both at once");
}

int
main(void)
{
    TestUnprovenWindowRefusesTheAccessThatFroze();
    TestProvenWindowAllowsTheTopOfRamWord();
    TestNativeTcmBackendSelection();
    TestMsiClaimSemantics();
    TestResetVectorAtOffsetZeroIsRefused();
    TestRamWindowLargerThanTheGrantedBarIsRefused();
    TestApertureEdgeArithmetic();
    TestDegenerateInputsFailClosed();
    TestNoAcceptEverEscapesEitherBound();
    TestAdjustRamSizeMatchesBrcmfmac();
    TestImageRamSizeLargerThanTheGrantedBarIsRefused();
    TestLatchedAccessBoundCannotWrap();
    TestGrantedGeometryIsTheWifiOne();
    TestBackplaneRouteTranslatesTheFlatModel();
    TestBackplaneRouteKeepsTheRamWindowRule();
    TestBackplaneRouteCannotWrapOrAlias();
    TestBackplaneChunkAlignmentIsCongruent();

    if (failures != 0) {
        printf("AppleBcmWifi TCM tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("AppleBcmWifi TCM tests: all checks passed\n");
    return 0;
}
