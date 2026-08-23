/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../vgic_acpi.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define T6050_N NTASI_VGIC_T6050_J714S_NUM_CPUS
#define T8103_N NTASI_VGIC_T8103_NUM_CPUS
#define T6020_FULL_N NTASI_VGIC_T6020_FULL_NUM_CPUS
#define T6020_BASE_N NTASI_VGIC_T6020_BASE_NUM_CPUS
#define T6000_FULL_N NTASI_VGIC_T6000_FULL_NUM_CPUS
#define T6000_BASE_N NTASI_VGIC_T6000_BASE_NUM_CPUS
#define T6001_N NTASI_VGIC_T6001_NUM_CPUS
#define T6002_N NTASI_VGIC_T6002_NUM_CPUS

static void fill_t6050_config(struct ntasi_vgic_cpu cpus[T6050_N],
                               struct ntasi_vgic_madt_config *cfg)
{
    ntasi_vgic_t6050_j714s_fixture_cpus(cpus, T6050_N);
    cfg->num_cpus = T6050_N;
    cfg->cpus = cpus;
    cfg->gicd_base = NTASI_VGIC_T6050_DIST_BASE;
    cfg->gicd_version = NTASI_VGIC_T6050_GICD_VERSION;
    cfg->gicr_base = NTASI_VGIC_T6050_REDIST_BASE;
}

static void fill_expect(const struct ntasi_vgic_cpu cpus[T6050_N],
                         uint64_t mpidrs[T6050_N],
                         struct ntasi_vgic_gate_expect *expect)
{
    uint32_t i;

    for (i = 0; i < T6050_N; ++i)
        mpidrs[i] = cpus[i].mpidr;
    expect->num_cpus = T6050_N;
    expect->mpidrs = mpidrs;
    expect->gicd_base = NTASI_VGIC_T6050_DIST_BASE;
    expect->gicd_version = NTASI_VGIC_T6050_GICD_VERSION;
    expect->gicr_base = NTASI_VGIC_T6050_REDIST_BASE;
}

static void fill_t8103_config(struct ntasi_vgic_cpu cpus[T8103_N],
                               struct ntasi_vgic_madt_config *cfg)
{
    ntasi_vgic_t8103_fixture_cpus(cpus, T8103_N);
    cfg->num_cpus = T8103_N;
    cfg->cpus = cpus;
    cfg->gicd_base = NTASI_VGIC_T8103_DIST_BASE;
    cfg->gicd_version = NTASI_VGIC_T8103_GICD_VERSION;
    cfg->gicr_base = NTASI_VGIC_T8103_REDIST_BASE;
}

static void fill_t8103_expect(const struct ntasi_vgic_cpu cpus[T8103_N],
                               uint64_t mpidrs[T8103_N],
                               struct ntasi_vgic_gate_expect *expect)
{
    uint32_t i;

    for (i = 0; i < T8103_N; ++i)
        mpidrs[i] = cpus[i].mpidr;
    expect->num_cpus = T8103_N;
    expect->mpidrs = mpidrs;
    expect->gicd_base = NTASI_VGIC_T8103_DIST_BASE;
    expect->gicd_version = NTASI_VGIC_T8103_GICD_VERSION;
    expect->gicr_base = NTASI_VGIC_T8103_REDIST_BASE;
}

static void fill_t6020_config(struct ntasi_vgic_cpu cpus[T6020_FULL_N], uint32_t n,
                               struct ntasi_vgic_madt_config *cfg)
{
    ntasi_vgic_t6020_fixture_cpus(cpus, n);
    cfg->num_cpus = n;
    cfg->cpus = cpus;
    cfg->gicd_base = NTASI_VGIC_T6020_DIST_BASE;
    cfg->gicd_version = NTASI_VGIC_T6020_GICD_VERSION;
    cfg->gicr_base = NTASI_VGIC_T6020_REDIST_BASE;
}

static void fill_t6020_expect(const struct ntasi_vgic_cpu cpus[T6020_FULL_N], uint32_t n,
                               uint64_t mpidrs[T6020_FULL_N],
                               struct ntasi_vgic_gate_expect *expect)
{
    uint32_t i;

    for (i = 0; i < n; ++i)
        mpidrs[i] = cpus[i].mpidr;
    expect->num_cpus = n;
    expect->mpidrs = mpidrs;
    expect->gicd_base = NTASI_VGIC_T6020_DIST_BASE;
    expect->gicd_version = NTASI_VGIC_T6020_GICD_VERSION;
    expect->gicr_base = NTASI_VGIC_T6020_REDIST_BASE;
}

/* _Static_assert coverage lives in vgic_acpi.h itself (compiled in via the
 * include above); this just proves the header was actually pulled in and
 * the sizes line up with what the test file computes by hand below. */
_Static_assert(NTASI_MADT_GICC_SIZE == 80, "GICC must be 80 bytes (ACPI 6.5 SS5.2.12.14)");
_Static_assert(NTASI_MADT_GICD_SIZE == 24, "GICD must be 24 bytes (ACPI 6.5 SS5.2.12.15)");
_Static_assert(NTASI_MADT_GICR_SIZE == 16, "GICR must be 16 bytes (ACPI 6.5 SS5.2.12.17)");
_Static_assert(NTASI_GTDT_TABLE_SIZE == 104, "GTDT fixed portion must be 104 bytes (ACPI 6.5 SS5.2.24)");
_Static_assert(NTASI_MADT_HEADER_SIZE == 44, "MADT header must be 44 bytes (ACPI 6.5 SS5.2.12)");
_Static_assert(NTASI_ACPI_SDT_HEADER_SIZE == 36, "SDT header must be 36 bytes (ACPI 6.5 SS5.2.8)");

static void test_t6050_madt_round_trip_and_gate(void)
{
    struct ntasi_vgic_cpu cpus[T6050_N];
    struct ntasi_vgic_madt_config cfg = {0};
    struct ntasi_vgic_madt_parsed parsed;
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;
    uint64_t mpidrs[T6050_N];
    struct ntasi_vgic_gate_expect expect = {0};
    uint32_t i;

    fill_t6050_config(cpus, &cfg);

    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    assert(madt_length == NTASI_MADT_TABLE_SIZE(T6050_N));
    assert(ntasi_acpi_checksum(madt, madt_length) == 0);

    assert(ntasi_vgic_madt_parse(madt, madt_length, &parsed) == NTASI_VGIC_OK);
    assert(parsed.num_gicc == T6050_N);
    assert(parsed.has_its == 0);
    assert(parsed.gicd_base == NTASI_VGIC_T6050_DIST_BASE);
    assert(parsed.gicd_version == NTASI_MADT_GIC_V3);
    assert(parsed.gicr_base == NTASI_VGIC_T6050_REDIST_BASE);
    assert(parsed.gicr_length == UINT32_C(0x240000)); /* 0x20000 * 18 */

    for (i = 0; i < T6050_N; ++i) {
        assert(parsed.gicc[i].cpu_interface_number == i);
        assert(parsed.gicc[i].acpi_uid == i);
        assert(parsed.gicc[i].flags == NTASI_MADT_GICC_FLAG_ENABLED);
        assert(parsed.gicc[i].parking_protocol_version == 0);
        assert(parsed.gicc[i].mpidr == cpus[i].mpidr);
        assert(parsed.gicc[i].efficiency_class == cpus[i].efficiency_class);
    }

    assert(ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) == NTASI_VGIC_OK);
    assert(gtdt_length == NTASI_GTDT_TABLE_SIZE);
    assert(ntasi_acpi_checksum(gtdt, gtdt_length) == 0);

    {
        struct ntasi_vgic_gtdt_parsed g;

        assert(ntasi_vgic_gtdt_parse(gtdt, gtdt_length, &g) == NTASI_VGIC_OK);
        assert(g.ns_el1_gsiv == UINT32_C(17));
        assert(g.virtual_gsiv == UINT32_C(18));
        assert(g.ns_el1_flags == 0); /* level, active-high */
        assert(g.virtual_flags == 0);
        assert(g.platform_timer_count == 0);
    }

    fill_expect(cpus, mpidrs, &expect);
    assert(ntasi_vgic_acpi_gate(madt, madt_length, gtdt, gtdt_length, &expect) ==
           NTASI_VGIC_GATE_OK);
}

/*
 * M1 (T8103) is the confirmed physical test machine
 * (the driver roadmap:41), so this is the primary positive case in
 * this suite, mirroring test_t6050_madt_round_trip_and_gate() above but
 * with the 8-CPU/36-bit-class M1 fixture instead of the 18-CPU/42-bit
 * T6050 one.
 */
static void test_t8103_madt_round_trip_and_gate(void)
{
    struct ntasi_vgic_cpu cpus[T8103_N];
    struct ntasi_vgic_madt_config cfg = {0};
    struct ntasi_vgic_madt_parsed parsed;
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;
    uint64_t mpidrs[T8103_N];
    struct ntasi_vgic_gate_expect expect = {0};
    uint32_t i;

    fill_t8103_config(cpus, &cfg);

    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    assert(madt_length == NTASI_MADT_TABLE_SIZE(T8103_N));
    assert(ntasi_acpi_checksum(madt, madt_length) == 0);

    assert(ntasi_vgic_madt_parse(madt, madt_length, &parsed) == NTASI_VGIC_OK);
    assert(parsed.num_gicc == T8103_N);
    assert(parsed.has_its == 0);
    assert(parsed.gicd_base == NTASI_VGIC_T8103_DIST_BASE);
    assert(parsed.gicd_version == NTASI_MADT_GIC_V3);
    assert(parsed.gicr_base == NTASI_VGIC_T8103_REDIST_BASE);
    assert(parsed.gicr_length == UINT32_C(0x100000)); /* 0x20000 * 8 */

    for (i = 0; i < T8103_N; ++i) {
        assert(parsed.gicc[i].cpu_interface_number == i);
        assert(parsed.gicc[i].acpi_uid == i);
        assert(parsed.gicc[i].flags == NTASI_MADT_GICC_FLAG_ENABLED);
        assert(parsed.gicc[i].parking_protocol_version == 0);
        assert(parsed.gicc[i].mpidr == cpus[i].mpidr);
        assert(parsed.gicc[i].efficiency_class == cpus[i].efficiency_class);
    }

    assert(ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) == NTASI_VGIC_OK);
    assert(gtdt_length == NTASI_GTDT_TABLE_SIZE);
    assert(ntasi_acpi_checksum(gtdt, gtdt_length) == 0);

    {
        struct ntasi_vgic_gtdt_parsed g;

        assert(ntasi_vgic_gtdt_parse(gtdt, gtdt_length, &g) == NTASI_VGIC_OK);
        assert(g.ns_el1_gsiv == UINT32_C(17));
        assert(g.virtual_gsiv == UINT32_C(18));
        assert(g.ns_el1_flags == 0); /* level, active-high */
        assert(g.virtual_flags == 0);
        assert(g.platform_timer_count == 0);
    }

    fill_t8103_expect(cpus, mpidrs, &expect);
    assert(ntasi_vgic_acpi_gate(madt, madt_length, gtdt, gtdt_length, &expect) ==
           NTASI_VGIC_GATE_OK);
}

/*
 * T6020 (M2 Pro) fixture shape: pins the exact Aff2/Aff1/Aff0 values the
 * cross-source-verified 12-core layout must produce, and the "trim the end
 * of the second P sub-cluster" contract for the 10-core binned shape --
 * independent of the round-trip tests below, so a regression in the affinity
 * formula itself (not just in MADT build/parse) is caught directly.
 */
static void test_t6020_fixture_shape(void)
{
    struct ntasi_vgic_cpu full[T6020_FULL_N];
    struct ntasi_vgic_cpu base[T6020_BASE_N];

    ntasi_vgic_t6020_fixture_cpus(full, T6020_FULL_N);
    /* E-cluster: Aff2=0, Aff1=0, Aff0=0..3. */
    assert(full[0].mpidr == UINT64_C(0x000000));
    assert(full[3].mpidr == UINT64_C(0x000003));
    assert(full[0].efficiency_class == 0 && full[3].efficiency_class == 0);
    /* First P sub-cluster: Aff2=1, Aff1=1, Aff0=0..3. */
    assert(full[4].mpidr == UINT64_C(0x010100));
    assert(full[7].mpidr == UINT64_C(0x010103));
    assert(full[4].efficiency_class == 1 && full[7].efficiency_class == 1);
    /* Second P sub-cluster: Aff2=1, Aff1=2, Aff0=0..3 (full 12-core only). */
    assert(full[8].mpidr == UINT64_C(0x010200));
    assert(full[11].mpidr == UINT64_C(0x010203));
    assert(full[11].efficiency_class == 1);

    ntasi_vgic_t6020_fixture_cpus(base, T6020_BASE_N);
    /* Binned 10-core shape: E-cluster and first P sub-cluster identical to
     * the full shape; second P sub-cluster has only Aff0=0..1 (trimmed). */
    assert(base[0].mpidr == full[0].mpidr);
    assert(base[3].mpidr == full[3].mpidr);
    assert(base[4].mpidr == full[4].mpidr);
    assert(base[7].mpidr == full[7].mpidr);
    assert(base[8].mpidr == UINT64_C(0x010200)); /* Aff1=2, Aff0=0 */
    assert(base[9].mpidr == UINT64_C(0x010201)); /* Aff1=2, Aff0=1 */

    /* count == 0 / NULL out must not crash. */
    ntasi_vgic_t6020_fixture_cpus(NULL, T6020_FULL_N);
    ntasi_vgic_t6020_fixture_cpus(full, 0);
}

/*
 * T6020 (M2 Pro) MADT/GTDT round trip + gate, run for both publicly
 * documented CPU bins (12-core unbinned, 10-core binned) via the same
 * `ntasi_vgic_t6020_fixture_cpus(..., n)` entry point the vGIC init patch
 * (integration/m1n1/0006-vgic-t6020-init.patch) relies on `smp_cpu_count()`
 * to select between at runtime.
 */
static void run_t6020_madt_round_trip_and_gate(uint32_t n)
{
    struct ntasi_vgic_cpu cpus[T6020_FULL_N];
    struct ntasi_vgic_madt_config cfg = {0};
    struct ntasi_vgic_madt_parsed parsed;
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;
    uint64_t mpidrs[T6020_FULL_N];
    struct ntasi_vgic_gate_expect expect = {0};
    uint32_t i;

    fill_t6020_config(cpus, n, &cfg);

    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    assert(madt_length == NTASI_MADT_TABLE_SIZE(n));
    assert(ntasi_acpi_checksum(madt, madt_length) == 0);

    assert(ntasi_vgic_madt_parse(madt, madt_length, &parsed) == NTASI_VGIC_OK);
    assert(parsed.num_gicc == n);
    assert(parsed.has_its == 0);
    assert(parsed.gicd_base == NTASI_VGIC_T6020_DIST_BASE);
    assert(parsed.gicd_version == NTASI_MADT_GIC_V3);
    assert(parsed.gicr_base == NTASI_VGIC_T6020_REDIST_BASE);
    assert(parsed.gicr_length == NTASI_VGIC_GICR_STRIDE * n);

    for (i = 0; i < n; ++i) {
        assert(parsed.gicc[i].cpu_interface_number == i);
        assert(parsed.gicc[i].acpi_uid == i);
        assert(parsed.gicc[i].flags == NTASI_MADT_GICC_FLAG_ENABLED);
        assert(parsed.gicc[i].parking_protocol_version == 0);
        assert(parsed.gicc[i].mpidr == cpus[i].mpidr);
        assert(parsed.gicc[i].efficiency_class == cpus[i].efficiency_class);
    }

    assert(ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) == NTASI_VGIC_OK);
    assert(gtdt_length == NTASI_GTDT_TABLE_SIZE);
    assert(ntasi_acpi_checksum(gtdt, gtdt_length) == 0);

    {
        struct ntasi_vgic_gtdt_parsed g;

        assert(ntasi_vgic_gtdt_parse(gtdt, gtdt_length, &g) == NTASI_VGIC_OK);
        assert(g.ns_el1_gsiv == UINT32_C(17));
        assert(g.virtual_gsiv == UINT32_C(18));
        assert(g.ns_el1_flags == 0); /* level, active-high */
        assert(g.virtual_flags == 0);
        assert(g.platform_timer_count == 0);
    }

    fill_t6020_expect(cpus, n, mpidrs, &expect);
    assert(ntasi_vgic_acpi_gate(madt, madt_length, gtdt, gtdt_length, &expect) ==
           NTASI_VGIC_GATE_OK);
}

static void test_t6020_full_madt_round_trip_and_gate(void)
{
    run_t6020_madt_round_trip_and_gate(T6020_FULL_N);
}

static void test_t6020_base_madt_round_trip_and_gate(void)
{
    run_t6020_madt_round_trip_and_gate(T6020_BASE_N);
}

/* ---------------------------------------------------------------------
 * T600x (M1 Pro/Max/Ultra) fixture shape + MADT/GTDT round-trip/gate.
 * --------------------------------------------------------------------- */

/*
 * Pins the exact Aff2/Aff1/Aff0 values the VERIFIED T600x shapes must
 * produce (T6001 10-core single-die, T6002 20-core dual-die), plus the
 * M1 Pro 8-core bin's INFERRED trim -- independent of the round-trip tests
 * below, mirroring test_t6020_fixture_shape()'s rationale.
 */
static void test_t600x_fixture_shape(void)
{
    struct ntasi_vgic_cpu die1[T6001_N];
    struct ntasi_vgic_cpu base8[T6000_BASE_N];
    struct ntasi_vgic_cpu dual[T6002_N];

    /* T6001 (M1 Max) / T6000 full (M1 Pro 10-core bin): single die, 2E + 8P. */
    ntasi_vgic_t600x_fixture_cpus(die1, T6001_N, 1);
    assert(die1[0].mpidr == UINT64_C(0x000000)); /* E-cluster Aff2=0,Aff1=0,Aff0=0 */
    assert(die1[1].mpidr == UINT64_C(0x000001));
    assert(die1[0].efficiency_class == 0 && die1[1].efficiency_class == 0);
    assert(die1[2].mpidr == UINT64_C(0x010100)); /* P0: Aff2=1,Aff1=1,Aff0=0 */
    assert(die1[5].mpidr == UINT64_C(0x010103)); /* P0: Aff0=3 */
    assert(die1[6].mpidr == UINT64_C(0x010200)); /* P1: Aff2=1,Aff1=2,Aff0=0 */
    assert(die1[9].mpidr == UINT64_C(0x010203)); /* P1: Aff0=3 */
    assert(die1[2].efficiency_class == 1 && die1[9].efficiency_class == 1);

    /* T6000 base (M1 Pro 8-core bin, INFERRED): E-cluster and P0 identical
     * to the 10-core shape; P1 trimmed to its first 2 cores. */
    ntasi_vgic_t600x_fixture_cpus(base8, T6000_BASE_N, 1);
    assert(base8[0].mpidr == die1[0].mpidr);
    assert(base8[5].mpidr == die1[5].mpidr);
    assert(base8[6].mpidr == UINT64_C(0x010200)); /* P1 Aff0=0 */
    assert(base8[7].mpidr == UINT64_C(0x010201)); /* P1 Aff0=1, then trimmed */

    /* T6002 (M1 Ultra): die 0 identical to the T6001 shape; die 1 repeats it
     * with Aff1 += NTASI_VGIC_T6002_DIE_AFF1_STRIDE (8). */
    ntasi_vgic_t600x_fixture_cpus(dual, T6002_N, 2);
    assert(dual[0].mpidr == die1[0].mpidr);
    assert(dual[9].mpidr == die1[9].mpidr);
    assert(dual[10].mpidr == UINT64_C(0x000800)); /* die1 E: Aff2=0,Aff1=8,Aff0=0 */
    assert(dual[11].mpidr == UINT64_C(0x000801));
    assert(dual[10].efficiency_class == 0 && dual[11].efficiency_class == 0);
    assert(dual[12].mpidr == UINT64_C(0x010900)); /* die1 P0: Aff2=1,Aff1=9,Aff0=0 */
    assert(dual[15].mpidr == UINT64_C(0x010903));
    assert(dual[16].mpidr == UINT64_C(0x010a00)); /* die1 P1: Aff2=1,Aff1=0xa,Aff0=0 */
    assert(dual[19].mpidr == UINT64_C(0x010a03));
    assert(dual[19].efficiency_class == 1);

    /* Cross-generation consistency: T6002's die-0 cores are byte-identical
     * (MPIDR and efficiency class) to the single-die T6001 fixture -- the
     * shared per-die layout must not silently diverge between the two
     * entry points. */
    {
        uint32_t i;
        for (i = 0; i < T6001_N; ++i) {
            assert(dual[i].mpidr == die1[i].mpidr);
            assert(dual[i].efficiency_class == die1[i].efficiency_class);
        }
    }

    /* num_dies clamps to 1 for any value other than 2 (defensive). */
    {
        struct ntasi_vgic_cpu clamped[T6001_N];
        ntasi_vgic_t600x_fixture_cpus(clamped, T6001_N, 0);
        assert(clamped[9].mpidr == die1[9].mpidr);
        ntasi_vgic_t600x_fixture_cpus(clamped, T6001_N, 3);
        assert(clamped[9].mpidr == die1[9].mpidr);
    }

    /* count == 0 / NULL out must not crash. */
    ntasi_vgic_t600x_fixture_cpus(NULL, T6002_N, 2);
    ntasi_vgic_t600x_fixture_cpus(dual, 0, 2);
}

static void fill_t600x_config(struct ntasi_vgic_cpu cpus[T6002_N], uint32_t n, uint32_t num_dies,
                               struct ntasi_vgic_madt_config *cfg)
{
    ntasi_vgic_t600x_fixture_cpus(cpus, n, num_dies);
    cfg->num_cpus = n;
    cfg->cpus = cpus;
    cfg->gicd_base = NTASI_VGIC_T600X_DIST_BASE;
    cfg->gicd_version = NTASI_VGIC_T600X_GICD_VERSION;
    cfg->gicr_base = NTASI_VGIC_T600X_REDIST_BASE;
}

static void fill_t600x_expect(const struct ntasi_vgic_cpu cpus[T6002_N], uint32_t n,
                               uint64_t mpidrs[T6002_N], struct ntasi_vgic_gate_expect *expect)
{
    uint32_t i;

    for (i = 0; i < n; ++i)
        mpidrs[i] = cpus[i].mpidr;
    expect->num_cpus = n;
    expect->mpidrs = mpidrs;
    expect->gicd_base = NTASI_VGIC_T600X_DIST_BASE;
    expect->gicd_version = NTASI_VGIC_T600X_GICD_VERSION;
    expect->gicr_base = NTASI_VGIC_T600X_REDIST_BASE;
}

/*
 * T600x MADT/GTDT round trip + gate, run for T6001 (M1 Max, 10-core single
 * die), T6000 base (M1 Pro, 8-core single die, INFERRED bin), and T6002
 * (M1 Ultra, 20-core dual die) -- the same entry point
 * `ntasi_vgic_t600x_fixture_cpus(..., n, num_dies)` a real vGIC init patch
 * would rely on `smp_cpu_count()` (num_dies from ADT `die-count`/topology)
 * to select between at runtime, mirroring T6020's run_t6020_madt_round_trip_and_gate().
 */
static void run_t600x_madt_round_trip_and_gate(uint32_t n, uint32_t num_dies)
{
    struct ntasi_vgic_cpu cpus[T6002_N];
    struct ntasi_vgic_madt_config cfg = {0};
    struct ntasi_vgic_madt_parsed parsed;
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;
    uint64_t mpidrs[T6002_N];
    struct ntasi_vgic_gate_expect expect = {0};
    uint32_t i;

    fill_t600x_config(cpus, n, num_dies, &cfg);

    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    assert(madt_length == NTASI_MADT_TABLE_SIZE(n));
    assert(ntasi_acpi_checksum(madt, madt_length) == 0);

    assert(ntasi_vgic_madt_parse(madt, madt_length, &parsed) == NTASI_VGIC_OK);
    assert(parsed.num_gicc == n);
    assert(parsed.has_its == 0);
    /* T600x shares the 42-bit-class GIC bases with T6020/T6050 -- a direct
     * cross-generation consistency check that the "42-bit class" grouping
     * this seam documents actually holds numerically, not just in prose. */
    assert(parsed.gicd_base == NTASI_VGIC_T600X_DIST_BASE);
    assert(parsed.gicd_base == NTASI_VGIC_T6020_DIST_BASE);
    assert(parsed.gicd_base == NTASI_VGIC_T6050_DIST_BASE);
    assert(parsed.gicd_version == NTASI_MADT_GIC_V3);
    assert(parsed.gicr_base == NTASI_VGIC_T600X_REDIST_BASE);
    assert(parsed.gicr_base == NTASI_VGIC_T6020_REDIST_BASE);
    assert(parsed.gicr_length == NTASI_VGIC_GICR_STRIDE * n);

    for (i = 0; i < n; ++i) {
        assert(parsed.gicc[i].cpu_interface_number == i);
        assert(parsed.gicc[i].acpi_uid == i);
        assert(parsed.gicc[i].flags == NTASI_MADT_GICC_FLAG_ENABLED);
        assert(parsed.gicc[i].parking_protocol_version == 0);
        assert(parsed.gicc[i].mpidr == cpus[i].mpidr);
        assert(parsed.gicc[i].efficiency_class == cpus[i].efficiency_class);
    }

    assert(ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) == NTASI_VGIC_OK);
    assert(gtdt_length == NTASI_GTDT_TABLE_SIZE);
    assert(ntasi_acpi_checksum(gtdt, gtdt_length) == 0);

    {
        struct ntasi_vgic_gtdt_parsed g;

        assert(ntasi_vgic_gtdt_parse(gtdt, gtdt_length, &g) == NTASI_VGIC_OK);
        assert(g.ns_el1_gsiv == UINT32_C(17));
        assert(g.virtual_gsiv == UINT32_C(18));
        assert(g.ns_el1_flags == 0); /* level, active-high */
        assert(g.virtual_flags == 0);
        assert(g.platform_timer_count == 0);
    }

    fill_t600x_expect(cpus, n, mpidrs, &expect);
    assert(ntasi_vgic_acpi_gate(madt, madt_length, gtdt, gtdt_length, &expect) ==
           NTASI_VGIC_GATE_OK);
}

static void test_t6001_madt_round_trip_and_gate(void)
{
    run_t600x_madt_round_trip_and_gate(T6001_N, 1);
}

static void test_t6000_base_madt_round_trip_and_gate(void)
{
    run_t600x_madt_round_trip_and_gate(T6000_BASE_N, 1);
}

static void test_t6002_madt_round_trip_and_gate(void)
{
    run_t600x_madt_round_trip_and_gate(T6002_N, 2);
}

/*
 * Boundary case: T6000's FULL (10-core) shape must byte-for-byte match the
 * T6001 fixture at num_dies==1 -- M1 Pro's larger CPU bin and M1 Max are the
 * SAME 8P+2E single-die topology (see the header's NTASI_VGIC_T600X_* block),
 * so the two entry points (T6000 FULL count vs. T6001's fixed count) must
 * produce identical MPIDR/efficiency-class sequences.
 */
static void test_t6000_full_matches_t6001(void)
{
    struct ntasi_vgic_cpu t6000_full[T6000_FULL_N];
    struct ntasi_vgic_cpu t6001[T6001_N];
    uint32_t i;

    _Static_assert(T6000_FULL_N == T6001_N, "T6000 FULL bin and T6001 share one CPU count");

    ntasi_vgic_t600x_fixture_cpus(t6000_full, T6000_FULL_N, 1);
    ntasi_vgic_t600x_fixture_cpus(t6001, T6001_N, 1);

    for (i = 0; i < T6000_FULL_N; ++i) {
        assert(t6000_full[i].mpidr == t6001[i].mpidr);
        assert(t6000_full[i].efficiency_class == t6001[i].efficiency_class);
    }
}

static void test_rejects_corrupted_checksum(void)
{
    struct ntasi_vgic_cpu cpus[T6050_N];
    struct ntasi_vgic_madt_config cfg = {0};
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE];
    size_t madt_length = 0;
    struct ntasi_vgic_madt_parsed parsed;

    fill_t6050_config(cpus, &cfg);
    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    madt[100] ^= UINT8_C(0x80);
    assert(ntasi_vgic_madt_parse(madt, madt_length, &parsed) ==
           NTASI_VGIC_ERR_CHECKSUM);
}

/* --- Negative gate cases: each must FAIL ntasi_vgic_acpi_gate(). --- */

static void test_gate_rejects_cpu_count_mismatch(void)
{
    struct ntasi_vgic_cpu cpus[T6050_N];
    struct ntasi_vgic_madt_config cfg = {0};
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;
    uint64_t mpidrs[T6050_N];
    struct ntasi_vgic_gate_expect expect = {0};

    fill_t6050_config(cpus, &cfg);
    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    assert(ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) == NTASI_VGIC_OK);

    fill_expect(cpus, mpidrs, &expect);
    expect.num_cpus = T6050_N - 1; /* manifest disagrees with the table */

    assert(ntasi_vgic_acpi_gate(madt, madt_length, gtdt, gtdt_length, &expect) ==
           NTASI_VGIC_GATE_ERR_CPU_COUNT_MISMATCH);
}

static void test_gate_rejects_duplicate_uid(void)
{
    struct ntasi_vgic_cpu cpus[T6050_N];
    struct ntasi_vgic_madt_config cfg = {0};
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;
    uint64_t mpidrs[T6050_N];
    struct ntasi_vgic_gate_expect expect = {0};
    uint8_t *last_gicc;

    fill_t6050_config(cpus, &cfg);
    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    assert(ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) == NTASI_VGIC_OK);

    /* Overwrite the last GICC's CPU Interface Number and ACPI UID (offsets
     * 4 and 8 within its 80-byte entry) so it duplicates entry 0's UID. */
    last_gicc = madt + NTASI_MADT_HEADER_SIZE + (T6050_N - 1) * NTASI_MADT_GICC_SIZE;
    last_gicc[4] = 0;
    last_gicc[5] = 0;
    last_gicc[6] = 0;
    last_gicc[7] = 0;
    last_gicc[8] = 0;
    last_gicc[9] = 0;
    last_gicc[10] = 0;
    last_gicc[11] = 0;
    madt[9] = 0;
    madt[9] = (uint8_t)(0u - ntasi_acpi_checksum(madt, madt_length));
    assert(ntasi_acpi_checksum(madt, madt_length) == 0);

    fill_expect(cpus, mpidrs, &expect);
    assert(ntasi_vgic_acpi_gate(madt, madt_length, gtdt, gtdt_length, &expect) ==
           NTASI_VGIC_GATE_ERR_DUP_UID);
}

static void test_gate_rejects_injected_its(void)
{
    struct ntasi_vgic_cpu cpus[T6050_N];
    struct ntasi_vgic_madt_config cfg = {0};
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE + NTASI_MADT_GIC_ITS_SIZE];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;
    uint64_t mpidrs[T6050_N];
    struct ntasi_vgic_gate_expect expect = {0};
    uint8_t *its;
    size_t new_length;

    fill_t6050_config(cpus, &cfg);
    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    assert(ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) == NTASI_VGIC_OK);

    /* Hand-append a type-0x0F GIC ITS structure (ACPI 6.5 SS5.2.12.18): the
     * ITS is mapped-but-unused in m1n1 and must never appear in the MADT. */
    its = madt + madt_length;
    its[0] = NTASI_MADT_GIC_ITS_TYPE;
    its[1] = (uint8_t)NTASI_MADT_GIC_ITS_SIZE;
    its[2] = 0;
    its[3] = 0;
    its[4] = 0; /* GicItsId */
    its[5] = 0;
    its[6] = 0;
    its[7] = 0;
    /* PhysicalBaseAddress = ITS_BASE_42_BIT (0x5200000000), for flavor. */
    its[8] = 0x00;
    its[9] = 0x00;
    its[10] = 0x00;
    its[11] = 0x00;
    its[12] = 0x52;
    its[13] = 0x00;
    its[14] = 0x00;
    its[15] = 0x00;
    its[16] = 0; /* Reserved2 */
    its[17] = 0;
    its[18] = 0;
    its[19] = 0;

    new_length = madt_length + NTASI_MADT_GIC_ITS_SIZE;
    madt[4] = (uint8_t)new_length;
    madt[5] = (uint8_t)(new_length >> 8);
    madt[6] = (uint8_t)(new_length >> 16);
    madt[7] = (uint8_t)(new_length >> 24);
    madt[9] = 0;
    madt[9] = (uint8_t)(0u - ntasi_acpi_checksum(madt, new_length));
    assert(ntasi_acpi_checksum(madt, new_length) == 0);

    fill_expect(cpus, mpidrs, &expect);
    assert(ntasi_vgic_acpi_gate(madt, new_length, gtdt, gtdt_length, &expect) ==
           NTASI_VGIC_GATE_ERR_ITS_PRESENT);
}

static void test_gate_rejects_wrong_gicd_base(void)
{
    struct ntasi_vgic_cpu cpus[T6050_N];
    struct ntasi_vgic_madt_config cfg = {0};
    uint8_t madt[NTASI_MADT_MAX_TABLE_SIZE];
    uint8_t gtdt[NTASI_GTDT_TABLE_SIZE];
    size_t madt_length = 0;
    size_t gtdt_length = 0;
    uint64_t mpidrs[T6050_N];
    struct ntasi_vgic_gate_expect expect = {0};
    uint8_t *gicd;

    fill_t6050_config(cpus, &cfg);
    assert(ntasi_vgic_madt_build(madt, sizeof(madt), &cfg, &madt_length) ==
           NTASI_VGIC_OK);
    assert(ntasi_vgic_gtdt_build(gtdt, sizeof(gtdt), &gtdt_length) == NTASI_VGIC_OK);

    /* Overwrite the GICD PhysicalBaseAddress (bytes 8..15 of the 24-byte
     * GICD structure) with the stale 36-bit-class constant
     * (DIST_BASE_36_BIT = 0xF00000000, hv_vgic.c:74) instead of the T6050
     * 42-bit-class base -- a realistic "wrong SoC constant" mistake.
     * Little-endian bytes of 0x0000000F00000000: 00 00 00 00 0F 00 00 00. */
    gicd = madt + NTASI_MADT_HEADER_SIZE + T6050_N * NTASI_MADT_GICC_SIZE;
    assert(gicd[0] == NTASI_MADT_GICD_TYPE);
    gicd[8] = 0x00;
    gicd[9] = 0x00;
    gicd[10] = 0x00;
    gicd[11] = 0x00;
    gicd[12] = 0x0F;
    gicd[13] = 0x00;
    gicd[14] = 0x00;
    gicd[15] = 0x00;
    madt[9] = 0;
    madt[9] = (uint8_t)(0u - ntasi_acpi_checksum(madt, madt_length));
    assert(ntasi_acpi_checksum(madt, madt_length) == 0);

    fill_expect(cpus, mpidrs, &expect);
    assert(ntasi_vgic_acpi_gate(madt, madt_length, gtdt, gtdt_length, &expect) ==
           NTASI_VGIC_GATE_ERR_GICD);
}

int main(void)
{
    test_t8103_madt_round_trip_and_gate();
    test_t6050_madt_round_trip_and_gate();
    test_t6020_fixture_shape();
    test_t6020_full_madt_round_trip_and_gate();
    test_t6020_base_madt_round_trip_and_gate();
    test_t600x_fixture_shape();
    test_t6001_madt_round_trip_and_gate();
    test_t6000_base_madt_round_trip_and_gate();
    test_t6002_madt_round_trip_and_gate();
    test_t6000_full_matches_t6001();
    test_rejects_corrupted_checksum();
    test_gate_rejects_cpu_count_mismatch();
    test_gate_rejects_duplicate_uid();
    test_gate_rejects_injected_its();
    test_gate_rejects_wrong_gicd_base();
    puts("vgic-acpi: MADT/GTDT round-trip (M1 T8103 + T6050 + T6020 12c/10c + T600x M1 Pro/Max/Ultra) + gate + negative cases passed");
    return 0;
}
