/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../ApplePcieCore.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-pcie: FAIL: %s\n", what);
        exit(1);
    }
}

/* ------------------------------------------------------------------------
 * ECAM bit layout: reg[11:0], fn[14:12], dev[19:15], bus[27:20].
 * ------------------------------------------------------------------------ */

static void test_ecam_layout(void)
{
    check(NTASI_PCIE_ECAM_REG_MASK == 0xFFFull, "reg mask 0xFFF");
    check(NTASI_PCIE_ECAM_FUNC_MASK == 0x7000ull, "fn mask 0x7000");
    check(NTASI_PCIE_ECAM_DEV_MASK == 0xF8000ull, "dev mask 0xF8000");
    check(NTASI_PCIE_ECAM_BUS_MASK == 0xFF00000ull, "bus mask 0xFF00000");

    check(NTASI_PCIE_ECAM_REG_SHIFT == 0, "reg shift 0");
    check(NTASI_PCIE_ECAM_FUNC_SHIFT == 12, "fn shift 12");
    check(NTASI_PCIE_ECAM_DEV_SHIFT == 15, "dev shift 15");
    check(NTASI_PCIE_ECAM_BUS_SHIFT == 20, "bus shift 20");

    /* The four fields exactly tile the ADT-declared 0x10000000-byte ECAM
     * window (pcie.c ADT comment, reg[0] "ECAM" size field). */
    uint64_t all = NTASI_PCIE_ECAM_REG_MASK | NTASI_PCIE_ECAM_FUNC_MASK |
                    NTASI_PCIE_ECAM_DEV_MASK | NTASI_PCIE_ECAM_BUS_MASK;
    check(all == (NTASI_PCIE_ECAM_WINDOW_SIZE - 1), "fields cover full ECAM window");
    check(NTASI_PCIE_ECAM_WINDOW_SIZE == 0x10000000ull, "ECAM window is 256 MiB");
}

/* ------------------------------------------------------------------------
 * Hand-computed ECAM offsets for several (bus, dev, fn, reg) tuples.
 * ------------------------------------------------------------------------ */

static void expect_offset(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t reg,
                           uint64_t expected, const char *tag)
{
    uint64_t off = 0xdeadbeefull;
    check(ntasi_pcie_ecam_offset(bus, dev, fn, reg, &off) == NTASI_PCIE_OK, tag);
    if (off != expected) {
        printf("apple-pcie: FAIL %s: got 0x%" PRIx64 " want 0x%" PRIx64 "\n", tag, off, expected);
        exit(1);
    }
}

static void test_ecam_offsets(void)
{
    /* (0,0,0,0) -> 0 */
    expect_offset(0, 0, 0, 0, 0x0000000ull, "bdf 0,0,0,0");
    /* reg alone */
    expect_offset(0, 0, 0, 4, 0x0000004ull, "bdf 0,0,0,4");
    expect_offset(0, 0, 0, 0x70, 0x0000070ull, "bdf 0,0,0,0x70 (PCIE_CAP_BASE)");
    /* fn field starts at bit 12 */
    expect_offset(0, 0, 1, 0, 0x0001000ull, "bdf 0,0,1,0");
    expect_offset(0, 0, 7, 0, 0x0007000ull, "bdf 0,0,7,0 (max fn)");
    /* dev field starts at bit 15 */
    expect_offset(0, 1, 0, 0, 0x0008000ull, "bdf 0,1,0,0");
    expect_offset(0, 31, 0, 0, 0x00F8000ull, "bdf 0,31,0,0 (max dev)");
    /* bus field starts at bit 20 */
    expect_offset(1, 0, 0, 0, 0x0100000ull, "bdf 1,0,0,0");
    expect_offset(255, 0, 0, 0, 0xFF00000ull, "bdf 255,0,0,0 (max bus)");
    /* a mixed tuple, hand-computed: (2<<20)+(5<<15)+(3<<12)+0x70
     *  = 0x200000 + 0x28000 + 0x3000 + 0x70 = 0x22B070 */
    expect_offset(2, 5, 3, 0x70, 0x022B070ull, "bdf 2,5,3,0x70");
    /* full-range max: bus=255,dev=31,fn=7,reg=0xffc (last aligned reg) */
    expect_offset(255, 31, 7, 0xffc, 0xFFFFFFCull, "bdf 255,31,7,0xffc (max)");
}

static void test_ecam_address(void)
{
    /* ADT-declared ECAM base for the primary controller (pcie.c ADT comment:
     * "0: 90000000 00000006 10000000 00000000 ECAM" -> addr = 0x6_90000000). */
    const uint64_t ecam_base = 0x690000000ull;
    uint64_t addr = 0;

    check(ntasi_pcie_ecam_address(ecam_base, 0, 0, 0, 0x70, &addr) == NTASI_PCIE_OK,
          "ecam_address ok");
    check(addr == ecam_base + 0x70, "ecam_address == base + offset");

    /* Overflow: a base so large that adding any nonzero offset wraps. */
    check(ntasi_pcie_ecam_address(UINT64_MAX, 0, 1, 0, 0, &addr) == NTASI_PCIE_ERR_OVERFLOW,
          "ecam_address overflow rejected");
}

/* ------------------------------------------------------------------------
 * Bounds rejection.
 * ------------------------------------------------------------------------ */

static void test_ecam_bounds(void)
{
    uint64_t off = 0;

    check(ntasi_pcie_ecam_offset(256, 0, 0, 0, &off) == NTASI_PCIE_ERR_BUS_RANGE,
          "reject bus 256");
    check(ntasi_pcie_ecam_offset(0, 32, 0, 0, &off) == NTASI_PCIE_ERR_DEV_RANGE,
          "reject dev 32");
    check(ntasi_pcie_ecam_offset(0, 0, 8, 0, &off) == NTASI_PCIE_ERR_FUNC_RANGE,
          "reject fn 8");
    check(ntasi_pcie_ecam_offset(0, 0, 0, 4096, &off) == NTASI_PCIE_ERR_REG_RANGE,
          "reject reg 4096");
    check(ntasi_pcie_ecam_offset(0, 0, 0, 1, &off) == NTASI_PCIE_ERR_REG_ALIGN,
          "reject reg 1 (unaligned)");
    check(ntasi_pcie_ecam_offset(0, 0, 0, 4095, &off) == NTASI_PCIE_ERR_REG_ALIGN,
          "reject reg 4095 (unaligned, in range)");
    check(ntasi_pcie_ecam_offset(0, 0, 0, 0, NULL) == NTASI_PCIE_ERR_ARGUMENT,
          "reject NULL offset");

    /* In-range boundary values must NOT be rejected. */
    check(ntasi_pcie_ecam_offset(255, 31, 7, 0xffc, &off) == NTASI_PCIE_OK,
          "accept max in-range tuple");
}

/* ------------------------------------------------------------------------
 * Port config-space offset math: config_base += (1 << 15) per port
 * (pcie.c:804), which is the ECAM device-slot stride for (bus=0, fn=0).
 * ------------------------------------------------------------------------ */

static void test_port_config_offset(void)
{
    check(NTASI_PCIE_PORT_CONFIG_STRIDE == 0x8000ull, "port stride is 1<<15");

    for (uint32_t port = 0; port < NTASI_PCIE_MAX_PORTS; port++) {
        uint64_t port_off = 0, ecam_off = 0;
        check(ntasi_pcie_port_config_offset(port, &port_off) == NTASI_PCIE_OK,
              "port_config_offset ok");
        check(ntasi_pcie_ecam_offset(0, port, 0, 0, &ecam_off) == NTASI_PCIE_OK,
              "ecam_offset(0,port,0,0) ok");
        if (port_off != ecam_off) {
            printf("apple-pcie: FAIL port %u: port_config_offset=0x%" PRIx64
                   " != ecam_offset(0,port,0,0)=0x%" PRIx64 "\n",
                   port, port_off, ecam_off);
            exit(1);
        }
        check(port_off == (uint64_t)port * 0x8000ull, "port offset == port * 0x8000");
    }

    uint64_t off = 0;
    check(ntasi_pcie_port_config_offset(NTASI_PCIE_MAX_PORTS, &off) ==
              NTASI_PCIE_ERR_PORT_RANGE,
          "reject port == MAX_PORTS");

    uint64_t addr = 0;
    const uint64_t base = 0x690000000ull;
    check(ntasi_pcie_port_config_address(base, 2, &addr) == NTASI_PCIE_OK,
          "port_config_address ok");
    check(addr == base + 2 * 0x8000ull, "port_config_address == base + port*stride");
    check(ntasi_pcie_port_config_address(UINT64_MAX, 1, &addr) == NTASI_PCIE_ERR_OVERFLOW,
          "port_config_address overflow rejected");
}

/* ------------------------------------------------------------------------
 * PHY / PHY-IP block offset math (pcie.c:102-103, 369-370, 219).
 * ------------------------------------------------------------------------ */

static void test_phy_offsets(void)
{
    check(NTASI_PCIE_PHY_STRIDE == 0x4000ull, "PHY_STRIDE");
    check(NTASI_PCIE_PHYIP_STRIDE == 0x40000ull, "PHYIP_STRIDE");
    check(NTASI_PCIE_MAX_PHYS == 4u, "MAX_PHYS");

    static const uint64_t phy_expected[NTASI_PCIE_MAX_PHYS] = {0x0, 0x4000, 0x8000, 0xC000};
    static const uint64_t phyip_expected[NTASI_PCIE_MAX_PHYS] = {0x0, 0x40000, 0x80000, 0xC0000};

    for (uint32_t phy = 0; phy < NTASI_PCIE_MAX_PHYS; phy++) {
        uint64_t off = 0;
        check(ntasi_pcie_phy_offset(phy, &off) == NTASI_PCIE_OK, "phy_offset ok");
        check(off == phy_expected[phy], "phy_offset value");

        check(ntasi_pcie_phyip_offset(phy, &off) == NTASI_PCIE_OK, "phyip_offset ok");
        check(off == phyip_expected[phy], "phyip_offset value");
    }

    uint64_t off = 0;
    check(ntasi_pcie_phy_offset(NTASI_PCIE_MAX_PHYS, &off) == NTASI_PCIE_ERR_PHY_RANGE,
          "reject phy == MAX_PHYS");
    check(ntasi_pcie_phyip_offset(NTASI_PCIE_MAX_PHYS, &off) == NTASI_PCIE_ERR_PHY_RANGE,
          "reject phyip phy == MAX_PHYS");

    uint64_t addr = 0;
    const uint64_t phy_base0 = 0x680084000ull; /* port 0 PHY, ADT comment line 8 */
    check(ntasi_pcie_phy_address(phy_base0, 1, &addr) == NTASI_PCIE_OK, "phy_address ok");
    check(addr == phy_base0 + 0x4000ull, "phy_address == base + stride");
    check(ntasi_pcie_phy_address(UINT64_MAX, 1, &addr) == NTASI_PCIE_ERR_OVERFLOW,
          "phy_address overflow rejected");

    const uint64_t phyip_base0 = 0x6800c8000ull; /* port 0 PHY IP, ADT comment line 9 */
    check(ntasi_pcie_phyip_address(phyip_base0, 2, &addr) == NTASI_PCIE_OK, "phyip_address ok");
    check(addr == phyip_base0 + 2 * 0x40000ull, "phyip_address == base + 2*stride");
}

/* ------------------------------------------------------------------------
 * Constants vs literals: pin every pure register/bit constant to the exact
 * numeric literal pcie.c uses, so a future edit can't silently drift.
 * ------------------------------------------------------------------------ */

static void test_constants(void)
{
    /* Port control registers, pcie.c:56-71. */
    check(NTASI_APCIE_PORT_LINKSTS == 0x208u, "APCIE_PORT_LINKSTS");
    check(NTASI_APCIE_PORT_LINKSTS_UP == 0x1u, "LINKSTS_UP = BIT(0)");
    check(NTASI_APCIE_PORT_LINKSTS_BUSY == 0x4u, "LINKSTS_BUSY = BIT(2)");
    check(NTASI_APCIE_PORT_LINKSTS_L2 == 0x40u, "LINKSTS_L2 = BIT(6)");
    check(NTASI_APCIE_PORT_APPCLK == 0x800u, "APCIE_PORT_APPCLK");
    check(NTASI_APCIE_PORT_APPCLK_EN == 0x1u, "APPCLK_EN = BIT(0)");
    check(NTASI_APCIE_PORT_STATUS == 0x804u, "APCIE_PORT_STATUS");
    check(NTASI_APCIE_PORT_STATUS_RUN == 0x1u, "STATUS_RUN = BIT(0)");
    check(NTASI_APCIE_PORT_RESET == 0x814u, "APCIE_PORT_RESET");
    check(NTASI_APCIE_PORT_RESET_DIS == 0x1u, "RESET_DIS = BIT(0)");
    check(NTASI_APCIE_T602X_PORT_RESET == 0x82cu, "T602X_PORT_RESET");
    check(NTASI_APCIE_T602X_PORT_MSIMAP == 0x3800u, "T602X_PORT_MSIMAP");

    /* PCIe capability registers, pcie.c:74-81. */
    check(NTASI_PCIE_CAP_BASE == 0x70u, "PCIE_CAP_BASE");
    check(NTASI_PCIE_LNKCAP == 0x0cu, "PCIE_LNKCAP");
    check(NTASI_PCIE_LNKCAP_SLS == 0xFull, "LNKCAP_SLS = GENMASK(3,0)");
    check(NTASI_PCIE_LNKCAP_MLW == 0x3F0ull, "LNKCAP_MLW = GENMASK(9,4)");
    check(NTASI_PCIE_LNKCAP2 == 0x2cu, "PCIE_LNKCAP2");
    check(NTASI_PCIE_LNKCAP2_SLS == 0x7Eull, "LNKCAP2_SLS = GENMASK(6,1)");
    check(NTASI_PCIE_LNKCTL2 == 0x30u, "PCIE_LNKCTL2");
    check(NTASI_PCIE_LNKCTL2_TLS == 0xFull, "LNKCTL2_TLS = GENMASK(3,0)");

    /* DesignWare DBI registers, pcie.c:83-100. */
    check(NTASI_DWC_DBI_RO_WR == 0x8bcu, "DWC_DBI_RO_WR");
    check(NTASI_DWC_DBI_RO_WR_EN == 0x1u, "DWC_DBI_RO_WR_EN = BIT(0)");
    check(NTASI_DWC_DBI_PORT_LINK_CONTROL == 0x710u, "DWC_DBI_PORT_LINK_CONTROL");
    check(NTASI_DWC_DBI_PORT_LINK_DLL_LINK_EN == 0x20u, "DLL_LINK_EN = BIT(5)");
    check(NTASI_DWC_DBI_PORT_LINK_FAST_LINK_MODE == 0x80u, "FAST_LINK_MODE = BIT(7)");
    check(NTASI_DWC_DBI_PORT_LINK_MODE == 0x3F0000ull, "LINK_MODE = GENMASK(21,16)");
    check(NTASI_DWC_DBI_PORT_LINK_MODE_1_LANE == 0x1u, "LINK_MODE_1_LANE");
    check(NTASI_DWC_DBI_PORT_LINK_MODE_2_LANES == 0x3u, "LINK_MODE_2_LANES");
    check(NTASI_DWC_DBI_PORT_LINK_MODE_4_LANES == 0x7u, "LINK_MODE_4_LANES");
    check(NTASI_DWC_DBI_PORT_LINK_MODE_8_LANES == 0xfu, "LINK_MODE_8_LANES");
    check(NTASI_DWC_DBI_PORT_LINK_MODE_16_LANES == 0x1fu, "LINK_MODE_16_LANES");
    check(NTASI_DWC_DBI_LINK_WIDTH_SPEED_CONTROL == 0x80cu, "LINK_WIDTH_SPEED_CONTROL");
    check(NTASI_DWC_DBI_LINK_WIDTH == 0x1F00ull, "LINK_WIDTH = GENMASK(12,8)");
    check(NTASI_DWC_DBI_SPEED_CHANGE == 0x20000u, "SPEED_CHANGE = BIT(17)");

    /* Strides / bounds. */
    check(NTASI_PCIE_PHY_STRIDE == 0x4000ull, "PHY_STRIDE");
    check(NTASI_PCIE_PHYIP_STRIDE == 0x40000ull, "PHYIP_STRIDE");
}

/* ------------------------------------------------------------------------
 * FIELD_PREP/FIELD_GET, exercised against the two live m1n1 call sites:
 *   mask32(config_base + DWC_DBI_PORT_LINK_CONTROL, DWC_DBI_PORT_LINK_MODE,
 *          FIELD_PREP(DWC_DBI_PORT_LINK_MODE, lane_mode));            (pcie.c:781-782)
 *   mask32(config_base + PCIE_CAP_BASE + PCIE_LNKCAP, PCIE_LNKCAP_MLW,
 *          FIELD_PREP(PCIE_LNKCAP_MLW, link_width));                  (pcie.c:785-786)
 * ------------------------------------------------------------------------ */

static void test_field_prep_get(void)
{
    check(ntasi_pcie_field_shift(NTASI_PCIE_LNKCAP_MLW) == 4, "LNKCAP_MLW shift 4");
    check(ntasi_pcie_field_shift(NTASI_DWC_DBI_PORT_LINK_MODE) == 16, "LINK_MODE shift 16");
    check(ntasi_pcie_field_shift(NTASI_DWC_DBI_LINK_WIDTH) == 8, "LINK_WIDTH shift 8");

    /* apcie-ge 16-lane config: lane_mode = DWC_DBI_PORT_LINK_MODE_16_LANES (0x1f),
     * link_width = 16 (pcie.c:298-301). */
    uint64_t v = ntasi_pcie_field_prep(NTASI_DWC_DBI_PORT_LINK_MODE,
                                       NTASI_DWC_DBI_PORT_LINK_MODE_16_LANES);
    check(v == 0x1F0000ull, "FIELD_PREP(LINK_MODE, 16_LANES) == 0x1f << 16");

    v = ntasi_pcie_field_prep(NTASI_DWC_DBI_LINK_WIDTH, 16);
    check(v == 0x1000ull, "FIELD_PREP(LINK_WIDTH, 16) == 16 << 8");

    v = ntasi_pcie_field_prep(NTASI_PCIE_LNKCAP_MLW, 16);
    check(v == 0x100ull, "FIELD_PREP(LNKCAP_MLW, 16) == 16 << 4");

    /* Gen3 max link speed (max_speed=3): PCIE_LNKCAP_SLS <- 3, PCIE_LNKCAP2_SLS
     * <- (1 << 3) - 1 = 7 (pcie.c:768-772). */
    v = ntasi_pcie_field_prep(NTASI_PCIE_LNKCAP_SLS, 3);
    check(v == 0x3ull, "FIELD_PREP(LNKCAP_SLS, 3) == 3 (shift 0)");
    v = ntasi_pcie_field_prep(NTASI_PCIE_LNKCAP2_SLS, (1u << 3) - 1);
    check(v == 0x0Eull, "FIELD_PREP(LNKCAP2_SLS, 7) == 7 << 1");

    /* Round trip through FIELD_GET. */
    uint64_t reg = ntasi_pcie_field_prep(NTASI_DWC_DBI_PORT_LINK_MODE, 0x1f);
    check(ntasi_pcie_field_get(NTASI_DWC_DBI_PORT_LINK_MODE, reg) == 0x1full,
          "FIELD_GET inverts FIELD_PREP");
}

int main(void)
{
    test_ecam_layout();
    test_ecam_offsets();
    test_ecam_address();
    test_ecam_bounds();
    test_port_config_offset();
    test_phy_offsets();
    test_constants();
    test_field_prep_get();
    printf("apple-pcie: ECAM/port/PHY offset + register contract passed\n");
    return 0;
}
