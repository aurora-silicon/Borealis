/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_VGIC_ACPI_H
#define NTASI_VGIC_ACPI_H

#include <stddef.h>
#include <stdint.h>

/*
 * T6050 (Mac17,9 / J714s / M5 Pro, 18 CPUs) vGIC MADT + GTDT: emit and
 * validate the two ACPI tables that describe m1n1's emulated GICv3 to a
 * Windows ARM64 guest. See drivers/AppleAic/README.md (GAP 2) for
 * the full evidence trail; the standard ACPI structure layouts below are
 * public spec (ACPI 6.5, Section 5), never guessed SoC constants.
 *
 * This directory intentionally has no UEFI/WDK/m1n1 dependency so the byte
 * layout and the validation gate can be exercised on the host, mirroring
 * src/aic3-core's CSRT split.
 */

/* ---------------------------------------------------------------------
 * ACPI 6.5 structure sizes (Section 5). These are the wire contract; the
 * packed structs below exist purely so a compiler can _Static_assert them
 * against the cited spec sizes. Encoding/decoding is done byte-by-byte in
 * vgic_acpi.c so the on-disk layout never depends on host struct padding
 * or endianness.
 * --------------------------------------------------------------------- */

/* ACPI 6.5 Section 5.2.8, "Description Header": common 36-byte SDT header
 * shared by every ACPI system description table (MADT and GTDT included). */
#define NTASI_ACPI_SDT_HEADER_SIZE UINT32_C(36)

/* ACPI 6.5 Section 5.2.12, "Multiple APIC Description Table (MADT)":
 * the MADT-specific header tail (LocalApicAddress + Flags) that follows
 * the common SDT header, before the first interrupt-controller structure. */
#define NTASI_MADT_HEADER_TAIL_SIZE UINT32_C(8)
#define NTASI_MADT_HEADER_SIZE \
    (NTASI_ACPI_SDT_HEADER_SIZE + NTASI_MADT_HEADER_TAIL_SIZE) /* 44 */

/* ACPI 6.5 Section 5.2.12, MADT revision carried by tables built with the
 * pre-6.5 (ACPI 6.3/6.4) 80-byte GICC structure below (see NTASI_MADT_GICC_SIZE). */
#define NTASI_MADT_REVISION UINT8_C(5)

/*
 * ACPI 6.5 Section 5.2.12.14, "GIC CPU Interface (GICC) Structure", type
 * 0x0B. 80 bytes is the ACPI 6.3/6.4 revision of this structure (MADT
 * revision 5); ACPI 6.5 itself appends a trailing TrbeInterrupt field,
 * making the structure 82 bytes under MADT revision 6. T6050 has no TRBE
 * PPI routed through this vGIC, and the spec (drivers/AppleAic/README.md:104-123)
 * pins the 80-byte layout, so that is what this module emits and validates.
 */
#define NTASI_MADT_GICC_TYPE UINT8_C(0x0B)
#define NTASI_MADT_GICC_SIZE UINT32_C(80)

/* ACPI 6.5 Section 5.2.12.15, "GIC Distributor (GICD) Structure", type 0x0C. */
#define NTASI_MADT_GICD_TYPE UINT8_C(0x0C)
#define NTASI_MADT_GICD_SIZE UINT32_C(24)

/* ACPI 6.5 Section 5.2.12.17, "GIC Redistributor (GICR) Structure", type 0x0E. */
#define NTASI_MADT_GICR_TYPE UINT8_C(0x0E)
#define NTASI_MADT_GICR_SIZE UINT32_C(16)

/* ACPI 6.5 Section 5.2.12.18, "GIC Interrupt Translation Service (ITS)
 * Structure", type 0x0F. T6050 must never publish this structure (the ITS
 * is mapped-but-unused in m1n1, hv_vgic.c:79-82,1886-1890); the constant
 * exists only so the negative "injected ITS" test can build one by hand. */
#define NTASI_MADT_GIC_ITS_TYPE UINT8_C(0x0F)
#define NTASI_MADT_GIC_ITS_SIZE UINT32_C(20)

/* GICC "Flags" field (ACPI 6.5 Section 5.2.12.14), bit 0. */
#define NTASI_MADT_GICC_FLAG_ENABLED UINT32_C(1)

/* GIC version values for the GICD "GIC Version" field (ACPI 6.5 Section 5.2.12.15). */
#define NTASI_MADT_GIC_V3 UINT8_C(3)

/* Per-CPU redistributor frame stride (VERIFIED, hv_vgic.c:1883; also the
 * value the ACPI 6.5 GICR "Discovery Range Length" must equal times N). */
#define NTASI_VGIC_GICR_STRIDE UINT32_C(0x20000)

/* ACPI 6.5 Section 5.2.24, "Generic Timer Description Table (GTDT)":
 * revision 3 fixed portion (header + body), no platform timer structures
 * appended (T6050 publishes PlatformTimerCount = 0). */
#define NTASI_GTDT_REVISION UINT8_C(3)
#define NTASI_GTDT_TABLE_SIZE UINT32_C(104)

/* GTDT "no memory-mapped frame" sentinel (ACPI 6.5 Section 5.2.24). */
#define NTASI_GTDT_NO_FRAME UINT64_C(0xFFFFFFFFFFFFFFFF)

/* GTDT timer flags bits (ACPI 6.5 Section 5.2.24, "Timer Flags"). */
#define NTASI_GTDT_TIMER_FLAG_EDGE       UINT32_C(1) /* bit0: 1 = edge, 0 = level */
#define NTASI_GTDT_TIMER_FLAG_ACTIVE_LOW UINT32_C(2) /* bit1: 1 = active-low, 0 = active-high */
#define NTASI_GTDT_TIMER_FLAG_ALWAYS_ON  UINT32_C(4) /* bit2: always-on capability */
/* T6050 GTDT timers: level-triggered, active-high, not always-on
 * (drivers/AppleAic/README.md:152,154). */
#define NTASI_GTDT_TIMER_FLAGS UINT32_C(0)

/* m1n1 vintid injection constants the GTDT GSIVs must equal (VERIFIED,
 * hv_exc.c:187-213,219-245; drivers/AppleAic/README.md:151,153). */
#define NTASI_VGIC_GTDT_SECURE_EL1_GSIV UINT32_C(19) /* placeholder PPI, never injected */
#define NTASI_VGIC_GTDT_NS_EL1_GSIV     UINT32_C(17) /* CNTP expiry vintid */
#define NTASI_VGIC_GTDT_VIRTUAL_GSIV    UINT32_C(18) /* CNTV expiry vintid */
#define NTASI_VGIC_GTDT_NS_EL2_GSIV     UINT32_C(20) /* guest has no EL2; never fires */

/* T6050 42-bit-class GIC base addresses (VERIFIED, hv_vgic.c:76-77;
 * drivers/AppleAic/README.md:41-52; Project Mu T602XFamilyPkg.dsc.inc:58-59). */
#define NTASI_VGIC_T6050_DIST_BASE   UINT64_C(0x5000000000) /* DIST_BASE_42_BIT */
#define NTASI_VGIC_T6050_REDIST_BASE UINT64_C(0x5100000000) /* REDIST_BASE_42_BIT */
#define NTASI_VGIC_T6050_GICD_VERSION NTASI_MADT_GIC_V3

/*
 * T8103 (M1, base) 36-bit-class GIC base addresses (VERIFIED,
 * upstream/NT-for-ASi/m1n1_windows-vgic-fixes/src/hv_vgic.c:74-75 for the
 * constants, hv_vgic.c:1808-1813 for the `case T8103: case T8112:` arm of
 * `hv_vgicv3_init()`'s `switch(chip_id)` that selects them and sets
 * num_cpus = 8). M1 is the confirmed physical test machine
 * (the driver roadmap:41), so this is the primary fixture in this
 * module, not a secondary one.
 */
#define NTASI_VGIC_T8103_DIST_BASE   UINT64_C(0xF00000000) /* DIST_BASE_36_BIT */
#define NTASI_VGIC_T8103_REDIST_BASE UINT64_C(0xF10000000) /* REDIST_BASE_36_BIT */
#define NTASI_VGIC_T8103_GICD_VERSION NTASI_MADT_GIC_V3

/* m1n1 MAX_CPUS bound (smp.h:9); every array in this module is sized to it. */
#define NTASI_VGIC_MAX_CPUS UINT32_C(24)

/* J714s-validated T6050 CPU count and cluster shape (VERIFIED, ADT capture;
 * drivers/AppleAic/README.md:56-63). 18 is the J714s expectation,
 * not a universal T6050 truth -- num_cpus is always an input, never a
 * hardcoded constant used by the build API itself. */
#define NTASI_VGIC_T6050_J714S_NUM_CPUS      UINT32_C(18)
#define NTASI_VGIC_T6050_CORES_PER_CLUSTER   UINT32_C(6)
#define NTASI_VGIC_T6050_NUM_CLUSTERS        UINT32_C(3)
#define NTASI_VGIC_T6050_P_CLUSTER_INDEX     UINT32_C(2) /* cluster 2 = 6 P-cores */

/* T8103 (M1, base) CPU count and cluster shape: num_cpus = 8 is VERIFIED
 * (hv_vgic.c:1813); 2 clusters of 4 cores (4 Icestorm E-cores + 4 Firestorm
 * P-cores) is the publicly documented T8103 topology (matches Apple's
 * shipping device tree / Asahi Linux `t8103.dtsi` cpu-map), not a value
 * read out of a proprietary source. As with T6050, this is a shape, not a
 * hardcoded num_cpus used by the build API itself. */
#define NTASI_VGIC_T8103_NUM_CPUS          UINT32_C(8)
#define NTASI_VGIC_T8103_CORES_PER_CLUSTER UINT32_C(4)
#define NTASI_VGIC_T8103_NUM_CLUSTERS      UINT32_C(2)
#define NTASI_VGIC_T8103_P_CLUSTER_INDEX   UINT32_C(1) /* cluster 1 = 4 Firestorm P-cores */

/*
 * T6020 (M2 Pro) 42-bit-class GIC base addresses. Same DIST_BASE_42_BIT /
 * REDIST_BASE_42_BIT constants T6050 and every other 42-bit chip in
 * hv_vgicv3_init()'s switch use (VERIFIED, hv_vgic.c:75-76; independently
 * confirmed for this exact chip family by Project Mu's
 * T602XFamilyPkg.dsc.inc:58-59). See drivers/AppleAic/README.md SS1.2.
 */
#define NTASI_VGIC_T6020_DIST_BASE    UINT64_C(0x5000000000) /* DIST_BASE_42_BIT */
#define NTASI_VGIC_T6020_REDIST_BASE  UINT64_C(0x5100000000) /* REDIST_BASE_42_BIT */
#define NTASI_VGIC_T6020_GICD_VERSION NTASI_MADT_GIC_V3

/*
 * M2 Pro ships in two publicly documented CPU bins that this same chip_id
 * (0x6020) cannot distinguish: 10-core (6 performance + 4 efficiency) and
 * 12-core (8 performance + 4 efficiency). Neither is "the" T6020 num_cpus --
 * see drivers/AppleAic/README.md SS1.3. Both are exposed here so
 * callers/tests can exercise either shape; num_cpus is always an input to
 * ntasi_vgic_t6020_fixture_cpus(), never a hardcoded constant baked into the
 * MADT/GTDT build API itself.
 */
#define NTASI_VGIC_T6020_FULL_NUM_CPUS UINT32_C(12) /* 8P + 4E, unbinned */
#define NTASI_VGIC_T6020_BASE_NUM_CPUS UINT32_C(10) /* 6P + 4E, binned */

/*
 * T6020 cluster shape (VERIFIED by cross-source agreement, not a single
 * proprietary capture): Linux's t602x-common.dtsi `reg` values (0x0..0x3 for
 * the 4 Blizzard/E-cores; 0x10100..0x10103 and 0x10200..0x10203 for the two
 * 4-wide Avalanche/P-core sub-clusters) and Project Mu's
 * T602XFamilyPkg/AcpiTables/MADT_Static.aslc GET_MPIDR() calls
 * (GET_MPIDR(0,0,0,0..3), GET_MPIDR(0,1,1,0..3), GET_MPIDR(0,1,2,0..3))
 * independently agree: Aff2 selects core type (0 = E/Blizzard, 1 = P/
 * Avalanche), Aff1 selects the sub-cluster within that type (0 for E; 1 or 2
 * for the two P sub-clusters), Aff0 is the core index within the
 * sub-cluster (0..3). This is the FULL 12-core (unbinned) shape. The 10-core
 * bin's exact populated/absent core IDs are NOT captured anywhere in this
 * workspace -- ntasi_vgic_t6020_fixture_cpus() fills a 10-core request by
 * trimming the *end* of the second P sub-cluster (the common Apple binning
 * convention: disable trailing cores, keep everything else identical), which
 * is an INFERENCE, not a verified fact. See
 * drivers/AppleAic/README.md SS1.3 for the full evidence trail and
 * what a real 10-core M2 Pro ADT capture would need to confirm or correct.
 */
#define NTASI_VGIC_T6020_E_CORES_PER_CLUSTER UINT32_C(4)
#define NTASI_VGIC_T6020_P_CORES_PER_CLUSTER UINT32_C(4)
#define NTASI_VGIC_T6020_P_SUBCLUSTERS       UINT32_C(2) /* Aff1 = 1, 2 */

/*
 * T600x (M1 Pro/Max/Ultra, T6000/T6001/T6002; G13X per this project's GPU
 * coherency research -- see drivers/AppleAgxGpu/README.md and
 * AppleAgxGpu/cores/kmd-uapi-core/test_kmd_uapi.c) 42-bit-class GIC base
 * addresses. Same DIST_BASE_42_BIT / REDIST_BASE_42_BIT constants T6020 and
 * T6050 use (VERIFIED, m1n1 hv_vgic.c:76-77); m1n1's `hv_vgicv3_init()`
 * switch gives T6000/T6001/T6002 their own `case` arm using exactly these
 * bases (hv_vgic.c:1884-1904, post-fix). That fix -- m1n1 commit 7c0df162
 * ("hv/vgic: fix T6000/T6001/T6002/T6021/T6022 fall-through that skipped
 * vGIC init") -- is the companion change this module's T600x hardening
 * responds to: before it, these three `case`s had no `break;` and fell
 * through the whole switch into `default:` ("unsupported chip_id"), so the
 * vGIC never initialized on ANY M1 Pro/Max/Ultra machine. num_cpus is
 * ALWAYS ADT-derived (`smp_cpu_count()`, hv_vgic.c:1901) there, never a
 * chip_id literal -- mirrored below: every T600x fixture function takes an
 * explicit CPU count, never assumes one.
 */
#define NTASI_VGIC_T600X_DIST_BASE   UINT64_C(0x5000000000) /* DIST_BASE_42_BIT */
#define NTASI_VGIC_T600X_REDIST_BASE UINT64_C(0x5100000000) /* REDIST_BASE_42_BIT */
#define NTASI_VGIC_T600X_GICD_VERSION NTASI_MADT_GIC_V3

/*
 * T600x CPU topology, VERIFIED against Asahi Linux's device tree (a
 * behavioral reference for the ADT this seam must match, per this project's
 * sourcing rules -- not code copied from Linux, GPL-licensed source used
 * only as a topology fact, same status as the T6020 dtsi citations above):
 *
 *   - T6001 (M1 Max): `t600x-common.dtsi` cpu-map (lines 21-64) + cpu@ reg
 *     values (lines 66-204) define ONE die of 2 Icestorm E-cores (Aff1=0,
 *     Aff0=0..1) + 2 Firestorm P-clusters of 4 cores each (Aff1=1, Aff0=0..3
 *     and Aff1=2, Aff0=0..3; Aff2=1 for both P-clusters, Aff2=0 for the
 *     E-cluster -- the same Aff2-encodes-core-type pattern independently
 *     confirmed for T6020 above). `t6001.dtsi` includes t600x-common.dtsi
 *     verbatim (line 23) and does not touch the cpu nodes, so this 10-core
 *     (8P+2E) shape is M1 Max's ONLY CPU configuration. `t6001-j314c.dts`
 *     (MacBook Pro 14" M1 Max) carries no cpu status/disable overrides,
 *     confirming this 10-core shape is what real M1 Max hardware reports.
 *   - T6000 (M1 Pro): `t6000.dtsi` (line 14) `#include`s t6001.dtsi WHOLE
 *     ("this chip is just a cut down version of t6001") and deletes only
 *     pmgr/GPU nodes (lines 20-41) -- it does NOT touch the cpu nodes
 *     either. Both captured M1 Pro board files, `t6000-j314s.dts` and
 *     `t6000-j316s.dts` (MacBook Pro 14"/16" M1 Pro), carry no cpu
 *     status/disable overrides -- i.e. every M1 Pro ADT capture in this
 *     evidence base shows the SAME 10-core (8P+2E) shape as M1 Max. M1 Pro
 *     is publicly documented to also ship an 8-core (6P+2E) bin, but NO
 *     capture of that bin's ADT exists in this workspace -- exactly the
 *     T6020 10-core-bin situation (SS1.3 above). Trimming to 8 cores below
 *     is therefore an INFERENCE (drop the end of the second P sub-cluster,
 *     the same convention used for T6020), not a verified fact.
 *   - T6002 (M1 Ultra): `t6002.dtsi` `#include`s t600x-common.dtsi for die 0
 *     (line 23) and defines a SECOND die's worth of cpu nodes itself (cpu-map
 *     lines 31-71, cpu@ reg values lines 73-211): 2 more E-cores (Aff2=0,
 *     Aff1=8, Aff0=0..1; reg=0x800/0x801) and 2 more 4-core P-clusters
 *     (Aff2=1, Aff1=9, Aff0=0..3, reg=0x10900..0x10903; Aff2=1, Aff1=0xa,
 *     Aff0=0..3, reg=0x10a00..0x10a03) -- i.e. die 1's Aff1 values are die
 *     0's plus a fixed +8 stride. Total: 4 E-cores + 16 P-cores = 20 cores,
 *     matching M1 Ultra's publicly documented 20-core (16P+4E) CPU. Captured
 *     via `t6002-j375d.dts` (Mac Studio M1 Ultra), which carries no cpu
 *     status/disable overrides -- this dual-die 20-core shape is VERIFIED,
 *     not inferred (M1 Ultra has no smaller publicly documented CPU bin).
 *
 * Evidence paths (relative to the Asahi Linux tree used for this audit):
 * arch/arm64/boot/dts/apple/{t600x-common.dtsi, t6000.dtsi, t6001.dtsi,
 * t6002.dtsi, t6000-j314s.dts, t6000-j316s.dts, t6001-j314c.dts,
 * t6002-j375d.dts}.
 */
#define NTASI_VGIC_T600X_CORES_PER_DIE            UINT32_C(10) /* 2E + 2*4P */
#define NTASI_VGIC_T600X_E_CORES_PER_DIE          UINT32_C(2)
#define NTASI_VGIC_T600X_P_CORES_PER_SUBCLUSTER   UINT32_C(4)
#define NTASI_VGIC_T600X_P_SUBCLUSTERS_PER_DIE    UINT32_C(2)
/* die 1's Aff1 = die 0's Aff1 + this stride (VERIFIED, t6002.dtsi reg values
 * above: E cluster Aff1 0->8, P0 Aff1 1->9, P1 Aff1 2->0xa). */
#define NTASI_VGIC_T6002_DIE_AFF1_STRIDE          UINT32_C(8)

/* M1 Max (T6001): single bin, 10-core (8P+2E), VERIFIED (see block above). */
#define NTASI_VGIC_T6001_NUM_CPUS UINT32_C(10)
/* M1 Pro (T6000): two publicly documented bins under one chip_id, same
 * "neither is THE T6000 num_cpus" situation as T6020 (SS1.3 above). FULL
 * (10-core, 8P+2E) is VERIFIED (both captured board files show it); BASE
 * (8-core, 6P+2E) is the publicly documented smaller bin, INFERRED shape
 * (no capture exists -- see block above). */
#define NTASI_VGIC_T6000_FULL_NUM_CPUS UINT32_C(10) /* 8P + 2E, unbinned */
#define NTASI_VGIC_T6000_BASE_NUM_CPUS UINT32_C(8)  /* 6P + 2E, binned */
/* M1 Ultra (T6002): dual-die, 20-core (16P+4E), VERIFIED (see block above). */
#define NTASI_VGIC_T6002_NUM_CPUS UINT32_C(20)

/* Total MADT table size for N GICC structures + 1 GICD + 1 GICR. */
#define NTASI_MADT_TABLE_SIZE(n)                                            \
    (NTASI_MADT_HEADER_SIZE + (uint32_t)(n) * NTASI_MADT_GICC_SIZE +        \
     NTASI_MADT_GICD_SIZE + NTASI_MADT_GICR_SIZE)
#define NTASI_MADT_MAX_TABLE_SIZE NTASI_MADT_TABLE_SIZE(NTASI_VGIC_MAX_CPUS)

/* ---------------------------------------------------------------------
 * Packed structs: exist solely to pin the wire sizes above via
 * _Static_assert against the cited ACPI 6.5 sections. Not used for I/O.
 * --------------------------------------------------------------------- */

#pragma pack(push, 1)

/* ACPI 6.5 Section 5.2.8, "Description Header" (EFI_ACPI_DESCRIPTION_HEADER). */
struct ntasi_acpi_sdt_header {
    uint32_t signature;
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    uint8_t oem_id[6];
    uint8_t oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
};

/* ACPI 6.5 Section 5.2.12, common MADT header. */
struct ntasi_madt_header {
    struct ntasi_acpi_sdt_header sdt;
    uint32_t local_apic_address;
    uint32_t flags;
};

/* ACPI 6.5 Section 5.2.12.14, GICC Structure, 80-byte (pre-6.5) revision. */
struct ntasi_madt_gicc {
    uint8_t type;
    uint8_t length;
    uint16_t reserved0;
    uint32_t cpu_interface_number;
    uint32_t acpi_processor_uid;
    uint32_t flags;
    uint32_t parking_protocol_version;
    uint32_t performance_interrupt_gsiv;
    uint64_t parked_address;
    uint64_t physical_base_address;
    uint64_t gicv;
    uint64_t gich;
    uint32_t vgic_maintenance_interrupt;
    uint64_t gicr_base_address;
    uint64_t mpidr;
    uint8_t processor_power_efficiency_class;
    uint8_t reserved1;
    uint16_t spe_overflow_interrupt;
};

/* ACPI 6.5 Section 5.2.12.15, GICD Structure. */
struct ntasi_madt_gicd {
    uint8_t type;
    uint8_t length;
    uint16_t reserved0;
    uint32_t gic_id;
    uint64_t physical_base_address;
    uint32_t system_vector_base;
    uint8_t gic_version;
    uint8_t reserved1[3];
};

/* ACPI 6.5 Section 5.2.12.17, GICR Structure. */
struct ntasi_madt_gicr {
    uint8_t type;
    uint8_t length;
    uint16_t reserved0;
    uint64_t discovery_range_base_address;
    uint32_t discovery_range_length;
};

/* ACPI 6.5 Section 5.2.12.18, GIC ITS Structure. Never emitted; only used
 * by the negative "injected ITS" test to hand-build one. */
struct ntasi_madt_gic_its {
    uint8_t type;
    uint8_t length;
    uint16_t reserved0;
    uint32_t gic_its_id;
    uint64_t physical_base_address;
    uint32_t reserved1;
};

/* ACPI 6.5 Section 5.2.24, Generic Timer Description Table, revision 3. */
struct ntasi_gtdt_table {
    struct ntasi_acpi_sdt_header sdt;
    uint64_t cnt_control_base_physical_address;
    uint32_t reserved0;
    uint32_t secure_pl1_timer_gsiv;
    uint32_t secure_pl1_timer_flags;
    uint32_t non_secure_pl1_timer_gsiv;
    uint32_t non_secure_pl1_timer_flags;
    uint32_t virtual_timer_gsiv;
    uint32_t virtual_timer_flags;
    uint32_t non_secure_pl2_timer_gsiv;
    uint32_t non_secure_pl2_timer_flags;
    uint64_t cnt_read_base_physical_address;
    uint32_t platform_timer_count;
    uint32_t platform_timer_offset;
    uint32_t virtual_pl2_timer_gsiv;
    uint32_t virtual_pl2_timer_flags;
};

#pragma pack(pop)

_Static_assert(sizeof(struct ntasi_acpi_sdt_header) == NTASI_ACPI_SDT_HEADER_SIZE,
               "ACPI 6.5 SS5.2.8 Description Header must be 36 bytes");
_Static_assert(sizeof(struct ntasi_madt_header) == NTASI_MADT_HEADER_SIZE,
               "ACPI 6.5 SS5.2.12 MADT header must be 44 bytes");
_Static_assert(sizeof(struct ntasi_madt_gicc) == NTASI_MADT_GICC_SIZE,
               "ACPI 6.5 SS5.2.12.14 GICC structure must be 80 bytes");
_Static_assert(offsetof(struct ntasi_madt_gicc, mpidr) == 68,
               "ACPI 6.5 SS5.2.12.14 GICC.MPIDR offset");
_Static_assert(sizeof(struct ntasi_madt_gicd) == NTASI_MADT_GICD_SIZE,
               "ACPI 6.5 SS5.2.12.15 GICD structure must be 24 bytes");
_Static_assert(sizeof(struct ntasi_madt_gicr) == NTASI_MADT_GICR_SIZE,
               "ACPI 6.5 SS5.2.12.17 GICR structure must be 16 bytes");
_Static_assert(sizeof(struct ntasi_madt_gic_its) == NTASI_MADT_GIC_ITS_SIZE,
               "ACPI 6.5 SS5.2.12.18 GIC ITS structure must be 20 bytes");
_Static_assert(sizeof(struct ntasi_gtdt_table) == NTASI_GTDT_TABLE_SIZE,
               "ACPI 6.5 SS5.2.24 GTDT (revision 3) fixed portion must be 104 bytes");

/* ---------------------------------------------------------------------
 * Status codes
 * --------------------------------------------------------------------- */

enum ntasi_vgic_status {
    NTASI_VGIC_OK = 0,
    NTASI_VGIC_ERR_ARGUMENT = -1,
    NTASI_VGIC_ERR_SIZE = -2,
    NTASI_VGIC_ERR_HEADER = -3,
    NTASI_VGIC_ERR_CHECKSUM = -4,
    NTASI_VGIC_ERR_STRUCTURE = -5,
    NTASI_VGIC_ERR_CPU_COUNT = -6,
};

enum ntasi_vgic_gate_status {
    NTASI_VGIC_GATE_OK = 0,
    NTASI_VGIC_GATE_ERR_ARGUMENT = -1,
    NTASI_VGIC_GATE_ERR_MADT_PARSE = -2,
    NTASI_VGIC_GATE_ERR_GTDT_PARSE = -3,
    NTASI_VGIC_GATE_ERR_ITS_PRESENT = -4,
    NTASI_VGIC_GATE_ERR_CPU_COUNT_MISMATCH = -5,
    NTASI_VGIC_GATE_ERR_GICD = -6,
    NTASI_VGIC_GATE_ERR_GICR = -7,
    NTASI_VGIC_GATE_ERR_NOT_ENABLED = -8,
    NTASI_VGIC_GATE_ERR_PARKING = -9,
    NTASI_VGIC_GATE_ERR_UID_NOT_DENSE = -10,
    NTASI_VGIC_GATE_ERR_DUP_UID = -11,
    NTASI_VGIC_GATE_ERR_MPIDR_MISMATCH = -12,
    NTASI_VGIC_GATE_ERR_GTDT_GSIV = -13,
};

/* ---------------------------------------------------------------------
 * Build / parse / gate API
 * --------------------------------------------------------------------- */

/*
 * Per-CPU input. MPIDR is always caller-supplied -- this module never
 * hardcodes it. On T6050/J714s it must come from the shared manifest's
 * ordered MPIDR list (drivers/AppleAic/README.md:176-193), which
 * in turn is sourced from a live MPIDR_EL1 capture, not invented here.
 */
struct ntasi_vgic_cpu {
    uint64_t mpidr;            /* Aff3:Aff2:Aff1:Aff0 packed as ACPI GICC.MPIDR */
    uint8_t efficiency_class;  /* ACPI 6.5 SS5.2.12.14; lower = more efficient */
};

/* MADT build input: N GICC (logical index == UID == CPU Interface Number),
 * one GICD, one GICR. */
struct ntasi_vgic_madt_config {
    uint32_t num_cpus;                   /* == manifest MPIDR-array length */
    const struct ntasi_vgic_cpu *cpus;   /* length num_cpus, index == logical CPU */
    uint64_t gicd_base;
    uint8_t gicd_version;                /* must be NTASI_MADT_GIC_V3 (3) */
    uint64_t gicr_base;
};

/* Emit a standards-conforming MADT: header + N GICC + 1 GICD + 1 GICR,
 * checksummed. Never emits a GIC ITS structure. */
int ntasi_vgic_madt_build(uint8_t *table, size_t capacity,
                           const struct ntasi_vgic_madt_config *cfg,
                           size_t *table_length);

/* One parsed GICC entry. */
struct ntasi_vgic_madt_gicc {
    uint32_t cpu_interface_number;
    uint32_t acpi_uid;
    uint32_t flags;
    uint32_t parking_protocol_version;
    uint64_t mpidr;
    uint8_t efficiency_class;
};

struct ntasi_vgic_madt_parsed {
    uint32_t num_gicc;
    struct ntasi_vgic_madt_gicc gicc[NTASI_VGIC_MAX_CPUS];
    uint64_t gicd_base;
    uint8_t gicd_version;
    uint64_t gicr_base;
    uint32_t gicr_length;
    int has_its; /* 1 if a type-0x0F GIC ITS structure was present */
};

/*
 * Validate the ACPI envelope (signature, length, revision, checksum) and
 * walk every interrupt-controller subtable structurally: exactly one GICD
 * and one GICR must be present, every GICC must decode to a full 80-byte
 * structure, and a GIC ITS structure (if any) is reported via has_its
 * rather than rejected outright, so the gate below can fail it loudly.
 */
int ntasi_vgic_madt_parse(const uint8_t *table, size_t table_length,
                           struct ntasi_vgic_madt_parsed *out);

/* Emit the fixed T6050 GTDT: GSIV 17 (NS-EL1 phys), 18 (virtual), no
 * memory-mapped timer frames, PlatformTimerCount = 0 (no SBSA watchdog). */
int ntasi_vgic_gtdt_build(uint8_t *table, size_t capacity, size_t *table_length);

struct ntasi_vgic_gtdt_parsed {
    uint32_t secure_el1_gsiv;
    uint32_t secure_el1_flags;
    uint32_t ns_el1_gsiv;
    uint32_t ns_el1_flags;
    uint32_t virtual_gsiv;
    uint32_t virtual_flags;
    uint32_t ns_el2_gsiv;
    uint32_t ns_el2_flags;
    uint32_t platform_timer_count;
    uint32_t platform_timer_offset;
};

int ntasi_vgic_gtdt_parse(const uint8_t *table, size_t table_length,
                           struct ntasi_vgic_gtdt_parsed *out);

/* The manifest values the gate checks the built tables against. */
struct ntasi_vgic_gate_expect {
    uint32_t num_cpus;
    const uint64_t *mpidrs; /* length num_cpus, index == ACPI UID == logical CPU */
    uint64_t gicd_base;
    uint8_t gicd_version;
    uint64_t gicr_base;
};

/*
 * Host-testable consistency gate (drivers/AppleAic/README.md:180-191):
 *   1. count(GICC, Flags.Enabled) == expect->num_cpus == len(expect->mpidrs);
 *   2. MPIDRs unique and exactly equal, in order, to expect->mpidrs;
 *      UIDs dense 0..N-1 in table order, CPU Interface Number == UID;
 *   3. exactly one GICD (base + version) and one GICR (base + length ==
 *      NTASI_VGIC_GICR_STRIDE * N);
 *   4. no MADT GIC ITS (type 0x0F) structure present;
 *   5. GTDT NS-EL1 GSIV == 17 and Virtual GSIV == 18, both level/active-high;
 *   6. both tables' ACPI checksums are valid (enforced by the parse calls
 *      this function makes internally).
 * Returns NTASI_VGIC_GATE_OK only if every assertion holds.
 */
int ntasi_vgic_acpi_gate(const uint8_t *madt, size_t madt_length,
                           const uint8_t *gtdt, size_t gtdt_length,
                           const struct ntasi_vgic_gate_expect *expect);

/* Shared ACPI checksum helper (sum of all table bytes must be 0). */
uint8_t ntasi_acpi_checksum(const uint8_t *data, size_t length);

/*
 * Fill `count` (<= NTASI_VGIC_T6050_J714S_NUM_CPUS) entries of a
 * PROVISIONAL T6050/J714s MPIDR + efficiency-class fixture: 3 clusters of
 * 6 cores, Aff1 = cluster (0..2), Aff0 = core-in-cluster (0..5), Aff2 = 0.
 *
 * Aff1/Aff0 are VERIFIED against the J714s ADT capture
 * (drivers/AppleAic/README.md:58, `reg` = 0x000..0x005/0x100..0x105/
 * 0x200..0x205). Aff2 is UNKNOWN(HW): no boot-log capture of the live
 * MPIDR_EL1 register (m1n1 vgic-fixes src/smp.c:68,335) exists yet for
 * T6050, so Aff2=0 here is a placeholder, not a verified hardware value
 * (drivers/AppleAic/README.md:120,203). Do not ship this fixture
 * to firmware; replace it with the real manifest once that capture lands.
 */
void ntasi_vgic_t6050_j714s_fixture_cpus(struct ntasi_vgic_cpu *out, uint32_t count);

/*
 * Fill `count` (<= NTASI_VGIC_T8103_NUM_CPUS) entries of a PROVISIONAL M1
 * (T8103) MPIDR + efficiency-class fixture: 2 clusters of 4 cores, Aff1 =
 * cluster (0..1), Aff0 = core-in-cluster (0..3), Aff2 = 0. M1 is the
 * confirmed physical test machine (the driver roadmap:41), so this
 * fixture is the primary one exercised by this module's tests.
 *
 * Aff1/Aff0 follow the publicly documented T8103 cluster shape (cluster 0 =
 * 4 Icestorm E-cores, cluster 1 = 4 Firestorm P-cores). Aff2 is
 * UNKNOWN(HW), exactly like the T6050 fixture's caveat above: no boot-log
 * capture of the live MPIDR_EL1 register (m1n1 vgic-fixes src/smp.c:68,335)
 * exists yet for this M1 unit, so Aff2=0 here is a placeholder, not a
 * verified hardware value. Do not ship this fixture to firmware; replace
 * it with the real manifest once that capture lands.
 */
void ntasi_vgic_t8103_fixture_cpus(struct ntasi_vgic_cpu *out, uint32_t count);

/*
 * Fill `count` (<= NTASI_VGIC_T6020_FULL_NUM_CPUS, i.e. <= 12) entries of a
 * T6020 (M2 Pro) MPIDR + efficiency-class fixture: 4 E-cores (Aff2=0,
 * Aff1=0, Aff0=0..3) followed by up to 8 P-cores split into two 4-wide
 * sub-clusters (Aff2=1, Aff1=1 then Aff1=2, Aff0=0..3 each).
 *
 * For `count == NTASI_VGIC_T6020_FULL_NUM_CPUS` (12) this is VERIFIED by
 * cross-source agreement between Linux's t602x-common.dtsi `reg` values and
 * Project Mu's MADT_Static.aslc GET_MPIDR() calls (see the header comment on
 * NTASI_VGIC_T6020_E_CORES_PER_CLUSTER above) -- unlike the T6050/T8103
 * fixtures below, Aff2 here is NOT a placeholder for the full-count case.
 *
 * For `count == NTASI_VGIC_T6020_BASE_NUM_CPUS` (10, the binned SKU) or any
 * other value between 4 and 12, the missing P-cores are trimmed from the end
 * of the second P sub-cluster (Aff1=2, highest Aff0 first). This is an
 * INFERENCE (the common Apple binning convention), not a verified fact: no
 * ADT capture of an actual 10-core M2 Pro exists in this workspace. Do not
 * ship this fixture to firmware for a binned unit without first confirming
 * against that unit's own ADT -- see drivers/AppleAic/README.md
 * SS1.3. `count < 4` is accepted (trims into the E-cluster too) but does not
 * correspond to any known shipping SKU.
 */
void ntasi_vgic_t6020_fixture_cpus(struct ntasi_vgic_cpu *out, uint32_t count);

/*
 * Fill `count` entries of a T600x (M1 Pro/Max/Ultra) MPIDR + efficiency-class
 * fixture, `num_dies` dies' worth of the shared T600x per-die layout (2
 * Icestorm E-cores then 2 four-wide Firestorm P-sub-clusters -- see the
 * NTASI_VGIC_T600X_* block above for the full evidence trail):
 *
 *   - num_dies == 1: T6000 (M1 Pro) or T6001 (M1 Max). `count` in
 *     [1, NTASI_VGIC_T6000_FULL_NUM_CPUS] (10). count == 10 is VERIFIED for
 *     both chips; count == NTASI_VGIC_T6000_BASE_NUM_CPUS (8) is the M1
 *     Pro-only INFERRED bin (trims the end of the second P sub-cluster,
 *     same convention as ntasi_vgic_t6020_fixture_cpus()); any other count
 *     between 1 and 10 is accepted but does not correspond to a known
 *     shipping SKU.
 *   - num_dies == 2: T6002 (M1 Ultra). `count` in
 *     [1, NTASI_VGIC_T6002_NUM_CPUS] (20); die 1 (Aff1 += 8) is reached only
 *     once die 0's 10 cores are filled, i.e. `count` <= 10 never touches
 *     die 1 at all. count == 20 is VERIFIED (M1 Ultra has one CPU shape).
 *
 * A `num_dies` other than 1 or 2 is clamped to 1 (defensive; no shipping
 * T600x part has 0 or >2 dies). `out == NULL` is a no-op, matching every
 * other fixture function in this header. Do not ship this fixture to
 * firmware without confirming against the target unit's own ADT -- the
 * 8-core M1 Pro bin's shape in particular is unverified (see above).
 */
void ntasi_vgic_t600x_fixture_cpus(struct ntasi_vgic_cpu *out, uint32_t count, uint32_t num_dies);

#endif
