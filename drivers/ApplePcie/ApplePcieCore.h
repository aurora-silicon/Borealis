/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_PCIE_H
#define NTASI_APPLE_PCIE_H

/*
 * Apple PCIe host-controller config-space + port-register contract,
 * host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/pcie.c, +
 * src/pcie.h, + src/types.h for BIT/GENMASK/FIELD_PREP). Windows uses inbox
 * PCIe over ACPI MCFG where the host bridge is standard enough (see
 * the driver roadmap row 13); this seam locks the pure arithmetic an
 * MCFG-based enumerator/port-bringup shim needs to agree with m1n1 on:
 * ECAM config-address math, per-port/per-PHY register-block offset math, and
 * the register/bitfield constants m1n1 pokes. It has NO MMIO, ADT, DART, or
 * PHY/link-training logic — those stay runtime-only (see README "left to
 * runtime").
 *
 * --- ECAM config-address layout -----------------------------------------
 *
 * m1n1's pcie.c never hand-rolls a generic (bus, device, function, register)
 * -> address encoder: on this platform m1n1's job is to bring the root
 * complex and ports up and then hand off to the OS's standard PCIe
 * enumerator, which walks the ECAM window itself. But pcie.c's own numbers
 * pin the standard PCI Express ECAM layout precisely, in two independent
 * places:
 *
 *   1. The ADT register-set comment at the top of pcie.c (lines ~10-13)
 *      labels ADT reg[0] "ECAM" with a declared size of 0x10000000 bytes
 *      (256 MiB, i.e. exactly 2^28). Every reg_info variant in pcie.c
 *      (regs_t8xxx_t600x, regs_t602x, regs_t8122, regs_t6031) sets
 *      `.config_idx = 0`, so that ECAM reg is always where "config_base"
 *      starts (pcie.c:322, `adt_get_reg(..., config_idx, &config_base, ...)`).
 *      2^28 bytes is exactly the size of a full 256-bus PCIe extended
 *      config space (256 buses x 32 devices x 8 functions x 4096 bytes).
 *
 *   2. Inside the per-port loop, after programming one port's Designware
 *      DBI/config registers, pcie.c advances to the next port with:
 *
 *          config_base += (1 << 15);   /^ pcie.c:804, comment: "Move to the
 *                                          next PCIe device on this bus." ^/
 *
 *      Apple's root complex exposes each port as its own ECAM *device*
 *      (function 0) on bus 0, so "next device" == "next port" here, and the
 *      literal 1<<15 is only correct if the device field of the ECAM address
 *      starts at bit 15 -- exactly where the standard layout puts it
 *      (dev[19:15], i.e. 8 functions x 4096-byte config space = 2^15 bytes
 *      per device).
 *
 * Both facts independently confirm pcie.c is operating over a *standard*
 * PCIe ECAM window:
 *
 *      bit:     27           20 19        15 14      12 11         0
 *             +----------------+------------+----------+------------+
 *             |   bus (8 bits) | dev (5 bit)| fn (3 bit)| reg (12 bit)|
 *             +----------------+------------+----------+------------+
 *
 *      offset = (bus << 20) | (dev << 15) | (fn << 12) | reg
 *
 * ntasi_pcie_ecam_offset() below implements exactly this, and is bounds
 * checked to reject bus >= 256, dev >= 32, fn >= 8, reg >= 4096, and
 * misaligned reg, rather than silently masking/truncating out-of-range
 * inputs (see NTASI_PCIE_ECAM_REG_ALIGN doc below for why 4-byte alignment).
 *
 * --- Port config-space / PHY register-block offset math ------------------
 *
 * ntasi_pcie_port_config_offset() models `config_base += (1 << 15)`
 * (pcie.c:804) directly: config space for port N is at ECAM device slot N,
 * function 0, bus 0 -- i.e. ntasi_pcie_port_config_offset(n) ==
 * ntasi_pcie_ecam_offset(0, n, 0, 0), which the test suite asserts for every
 * modeled port. NTASI_PCIE_MAX_PORTS (8) mirrors `state->port_base[8]`
 * (pcie.c:230).
 *
 * ntasi_pcie_phy_offset() / ntasi_pcie_phyip_offset() model the per-PHY
 * register block strides used for multi-lane (Gen0/Gen1) controllers:
 *
 *      state->phy_base[phy]    = state->phy_base[0]    + PHY_STRIDE * phy;
 *      state->phy_ip_base[phy] = state->phy_ip_base[0] + PHYIP_STRIDE * phy;
 *                                                          (pcie.c:369-370)
 *
 * with PHY_STRIDE == 0x4000 and PHYIP_STRIDE == 0x40000 (pcie.c:102-103),
 * bounded by MAX_PHYS == 4 (pcie.c:219).
 *
 * NOTE: the per-port control-register block base itself (state->port_base,
 * holding APCIE_PORT_LINKSTS/APPCLK/STATUS/RESET) is *not* computed by a
 * stride in pcie.c -- each port's base is read directly out of a distinct
 * ADT "reg" entry (pcie.c:554-568). That ADT-driven lookup is platform data,
 * not arithmetic, and is intentionally left to runtime/firmware-table
 * parsing, not modeled here. What *is* pure and is modeled: the register
 * *offsets within* that per-port block (APCIE_PORT_LINKSTS etc. below).
 */

#include <stdbool.h>
#include <stdint.h>

/* GENMASK(h,l): contiguous bit field, bits l..h inclusive (m1n1 types.h:54). */
#define NTASI_PCIE_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & \
     (((uint64_t)~0ull) >> (63 - (h))))

/* ------------------------------------------------------------------------
 * ECAM config-address layout: reg[11:0], fn[14:12], dev[19:15], bus[27:20].
 * Standard PCIe ECAM; see the file-header derivation above for how pcie.c's
 * own numbers (ADT-declared 0x10000000-byte ECAM window; `config_base +=
 * (1 << 15)` at pcie.c:804) confirm this exact layout.
 * ------------------------------------------------------------------------ */

#define NTASI_PCIE_ECAM_REG_BITS  12u
#define NTASI_PCIE_ECAM_FUNC_BITS 3u
#define NTASI_PCIE_ECAM_DEV_BITS  5u
#define NTASI_PCIE_ECAM_BUS_BITS  8u

#define NTASI_PCIE_ECAM_REG_SHIFT  0u
#define NTASI_PCIE_ECAM_FUNC_SHIFT NTASI_PCIE_ECAM_REG_BITS
#define NTASI_PCIE_ECAM_DEV_SHIFT  (NTASI_PCIE_ECAM_FUNC_SHIFT + NTASI_PCIE_ECAM_FUNC_BITS)
#define NTASI_PCIE_ECAM_BUS_SHIFT  (NTASI_PCIE_ECAM_DEV_SHIFT + NTASI_PCIE_ECAM_DEV_BITS)

#define NTASI_PCIE_ECAM_REG_MASK  NTASI_PCIE_GENMASK(11, 0)
#define NTASI_PCIE_ECAM_FUNC_MASK NTASI_PCIE_GENMASK(14, 12)
#define NTASI_PCIE_ECAM_DEV_MASK  NTASI_PCIE_GENMASK(19, 15)
#define NTASI_PCIE_ECAM_BUS_MASK  NTASI_PCIE_GENMASK(27, 20)

#define NTASI_PCIE_ECAM_BUS_COUNT  256u
#define NTASI_PCIE_ECAM_DEV_COUNT  32u
#define NTASI_PCIE_ECAM_FUNC_COUNT 8u
#define NTASI_PCIE_ECAM_REG_SIZE   4096u /* bytes of extended config space per function */

/*
 * Config-space registers pcie.c touches are all poked with 32-bit accessors
 * (write32/mask32/set32/clear32; the one 16-bit access, mask16 on
 * PCIE_LNKCTL2 at pcie.c:774, still lands on offset 0x30, itself 4-byte
 * aligned). We model that as a dword-alignment requirement on `reg` rather
 * than allow arbitrary byte offsets real PCI config space technically
 * permits -- this contract's scope is the address math pcie.c actually
 * exercises, not the full PCI config-access-size rules.
 */
#define NTASI_PCIE_ECAM_REG_ALIGN 4u

/* ADT-declared ECAM window size (pcie.c comment, ADT reg[0] "ECAM": ... 10000000 ...). */
#define NTASI_PCIE_ECAM_WINDOW_SIZE 0x10000000ull

_Static_assert(NTASI_PCIE_ECAM_REG_MASK == 0xFFFull, "reg field is bits[11:0]");
_Static_assert(NTASI_PCIE_ECAM_FUNC_MASK == 0x7000ull, "fn field is bits[14:12]");
_Static_assert(NTASI_PCIE_ECAM_DEV_MASK == 0xF8000ull, "dev field is bits[19:15]");
_Static_assert(NTASI_PCIE_ECAM_BUS_MASK == 0xFF00000ull, "bus field is bits[27:20]");
_Static_assert((NTASI_PCIE_ECAM_REG_MASK & NTASI_PCIE_ECAM_FUNC_MASK) == 0, "reg/fn disjoint");
_Static_assert((NTASI_PCIE_ECAM_FUNC_MASK & NTASI_PCIE_ECAM_DEV_MASK) == 0, "fn/dev disjoint");
_Static_assert((NTASI_PCIE_ECAM_DEV_MASK & NTASI_PCIE_ECAM_BUS_MASK) == 0, "dev/bus disjoint");
_Static_assert((NTASI_PCIE_ECAM_REG_MASK | NTASI_PCIE_ECAM_FUNC_MASK | NTASI_PCIE_ECAM_DEV_MASK |
                NTASI_PCIE_ECAM_BUS_MASK) == (NTASI_PCIE_ECAM_WINDOW_SIZE - 1),
              "reg|fn|dev|bus masks exactly cover the ADT-declared 0x10000000 ECAM window");
_Static_assert(NTASI_PCIE_ECAM_FUNC_SHIFT == 12u, "fn shift");
_Static_assert(NTASI_PCIE_ECAM_DEV_SHIFT == 15u, "dev shift");
_Static_assert(NTASI_PCIE_ECAM_BUS_SHIFT == 20u, "bus shift");

/* ------------------------------------------------------------------------
 * Port config-space stride: pcie.c:804 `config_base += (1 << 15)`.
 * ------------------------------------------------------------------------ */

#define NTASI_PCIE_PORT_CONFIG_STRIDE 0x8000ull /* == 1 << 15, pcie.c:804 */
#define NTASI_PCIE_MAX_PORTS          8u        /* state->port_base[8], pcie.c:230 */

_Static_assert(NTASI_PCIE_PORT_CONFIG_STRIDE == (1ull << NTASI_PCIE_ECAM_DEV_SHIFT),
              "port config stride == 1 << dev-field shift: pcie.c:804's literal 1<<15 IS "
              "the ECAM per-device stride");

/* ------------------------------------------------------------------------
 * Per-PHY register-block strides: pcie.c:102-103, applied at pcie.c:369-370.
 * ------------------------------------------------------------------------ */

#define NTASI_PCIE_PHY_STRIDE   0x4000ull  /* PHY_STRIDE, pcie.c:102 */
#define NTASI_PCIE_PHYIP_STRIDE 0x40000ull /* PHYIP_STRIDE, pcie.c:103 */
#define NTASI_PCIE_MAX_PHYS     4u         /* MAX_PHYS, pcie.c:219 */

/* ------------------------------------------------------------------------
 * Port control-register offsets/bits (pcie.c:56-71).
 * ------------------------------------------------------------------------ */

#define NTASI_APCIE_PORT_LINKSTS      0x208u
#define NTASI_APCIE_PORT_LINKSTS_UP   (1u << 0)
#define NTASI_APCIE_PORT_LINKSTS_BUSY (1u << 2)
#define NTASI_APCIE_PORT_LINKSTS_L2   (1u << 6)

#define NTASI_APCIE_PORT_APPCLK    0x800u
#define NTASI_APCIE_PORT_APPCLK_EN (1u << 0)

#define NTASI_APCIE_PORT_STATUS     0x804u
#define NTASI_APCIE_PORT_STATUS_RUN (1u << 0)

#define NTASI_APCIE_PORT_RESET     0x814u
#define NTASI_APCIE_PORT_RESET_DIS (1u << 0)

#define NTASI_APCIE_T602X_PORT_RESET  0x82cu
#define NTASI_APCIE_T602X_PORT_MSIMAP 0x3800u

/* ------------------------------------------------------------------------
 * PCIe capability registers, offset from the function's PCIe Capability
 * structure base (pcie.c:74-81).
 * ------------------------------------------------------------------------ */

#define NTASI_PCIE_CAP_BASE 0x70u

#define NTASI_PCIE_LNKCAP     0x0cu
#define NTASI_PCIE_LNKCAP_SLS NTASI_PCIE_GENMASK(3, 0)
#define NTASI_PCIE_LNKCAP_MLW NTASI_PCIE_GENMASK(9, 4)

#define NTASI_PCIE_LNKCAP2     0x2cu
#define NTASI_PCIE_LNKCAP2_SLS NTASI_PCIE_GENMASK(6, 1)

#define NTASI_PCIE_LNKCTL2     0x30u
#define NTASI_PCIE_LNKCTL2_TLS NTASI_PCIE_GENMASK(3, 0)

/* ------------------------------------------------------------------------
 * DesignWare PCIe Core (DBI) registers pcie.c programs directly (pcie.c:83-100).
 * ------------------------------------------------------------------------ */

#define NTASI_DWC_DBI_RO_WR    0x8bcu
#define NTASI_DWC_DBI_RO_WR_EN (1u << 0)

#define NTASI_DWC_DBI_PORT_LINK_CONTROL        0x710u
#define NTASI_DWC_DBI_PORT_LINK_DLL_LINK_EN    (1u << 5)
#define NTASI_DWC_DBI_PORT_LINK_FAST_LINK_MODE (1u << 7)
#define NTASI_DWC_DBI_PORT_LINK_MODE           NTASI_PCIE_GENMASK(21, 16)
#define NTASI_DWC_DBI_PORT_LINK_MODE_1_LANE    0x1u
#define NTASI_DWC_DBI_PORT_LINK_MODE_2_LANES   0x3u
#define NTASI_DWC_DBI_PORT_LINK_MODE_4_LANES   0x7u
#define NTASI_DWC_DBI_PORT_LINK_MODE_8_LANES   0xfu
#define NTASI_DWC_DBI_PORT_LINK_MODE_16_LANES  0x1fu

#define NTASI_DWC_DBI_LINK_WIDTH_SPEED_CONTROL 0x80cu
#define NTASI_DWC_DBI_LINK_WIDTH               NTASI_PCIE_GENMASK(12, 8)
#define NTASI_DWC_DBI_SPEED_CHANGE             (1u << 17)

enum ntasi_pcie_status {
    NTASI_PCIE_OK = 0,
    NTASI_PCIE_ERR_ARGUMENT   = -1, /* NULL out-param */
    NTASI_PCIE_ERR_BUS_RANGE  = -2, /* bus >= 256 */
    NTASI_PCIE_ERR_DEV_RANGE  = -3, /* dev >= 32 */
    NTASI_PCIE_ERR_FUNC_RANGE = -4, /* fn >= 8 */
    NTASI_PCIE_ERR_REG_RANGE  = -5, /* reg >= 4096 */
    NTASI_PCIE_ERR_REG_ALIGN  = -6, /* reg not 4-byte aligned */
    NTASI_PCIE_ERR_PORT_RANGE = -7, /* port >= NTASI_PCIE_MAX_PORTS */
    NTASI_PCIE_ERR_PHY_RANGE  = -8, /* phy >= NTASI_PCIE_MAX_PHYS */
    NTASI_PCIE_ERR_OVERFLOW   = -9, /* base + offset would wrap uint64_t */
};

/*
 * Compose the ECAM byte offset for (bus, dev, fn, reg) within an ECAM
 * window, per the layout derived above. Rejects out-of-range/misaligned
 * inputs instead of masking/truncating them. Does not add a base address --
 * see ntasi_pcie_ecam_address() for that.
 */
int ntasi_pcie_ecam_offset(uint32_t bus, uint32_t dev, uint32_t fn, uint32_t reg,
                           uint64_t *offset);

/* ecam_base + ntasi_pcie_ecam_offset(...), rejecting uint64_t overflow. */
int ntasi_pcie_ecam_address(uint64_t ecam_base, uint32_t bus, uint32_t dev, uint32_t fn,
                            uint32_t reg, uint64_t *address);

/*
 * Byte offset of port N's config space within the ECAM window: N *
 * NTASI_PCIE_PORT_CONFIG_STRIDE, modeling pcie.c:804's `config_base +=
 * (1 << 15)` walked from port 0. Equal to
 * ntasi_pcie_ecam_offset(0, port, 0, 0).
 */
int ntasi_pcie_port_config_offset(uint32_t port, uint64_t *offset);

/* ecam_base + ntasi_pcie_port_config_offset(port), rejecting overflow. */
int ntasi_pcie_port_config_address(uint64_t ecam_base, uint32_t port, uint64_t *address);

/* Byte offset of PHY N's register block: N * NTASI_PCIE_PHY_STRIDE (pcie.c:369). */
int ntasi_pcie_phy_offset(uint32_t phy, uint64_t *offset);

/* phy_base0 + ntasi_pcie_phy_offset(phy), rejecting overflow. */
int ntasi_pcie_phy_address(uint64_t phy_base0, uint32_t phy, uint64_t *address);

/* Byte offset of PHY-IP block N: N * NTASI_PCIE_PHYIP_STRIDE (pcie.c:370). */
int ntasi_pcie_phyip_offset(uint32_t phy, uint64_t *offset);

/* phyip_base0 + ntasi_pcie_phyip_offset(phy), rejecting overflow. */
int ntasi_pcie_phyip_address(uint64_t phyip_base0, uint32_t phy, uint64_t *address);

/* Lowest set bit of a contiguous mask = the FIELD_PREP/FIELD_GET shift. */
uint32_t ntasi_pcie_field_shift(uint64_t mask);

/* Equivalent to m1n1's FIELD_PREP(mask, val) (types.h:56), via shift. */
uint64_t ntasi_pcie_field_prep(uint64_t mask, uint64_t val);

/* Equivalent to m1n1's FIELD_GET(mask, val) (types.h:57), via shift. */
uint64_t ntasi_pcie_field_get(uint64_t mask, uint64_t val);

#endif
