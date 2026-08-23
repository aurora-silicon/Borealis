/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "vgic_acpi.h"

#include <string.h>

/* Offsets within the common 36-byte ACPI SDT header (ACPI 6.5 SS5.2.8),
 * shared by MADT and GTDT. */
enum {
    ACPI_LENGTH_OFFSET = 4,
    ACPI_REVISION_OFFSET = 8,
    ACPI_CHECKSUM_OFFSET = 9,
    ACPI_OEM_ID_OFFSET = 10,
    ACPI_OEM_TABLE_ID_OFFSET = 16,
    ACPI_OEM_REVISION_OFFSET = 24,
    ACPI_CREATOR_ID_OFFSET = 28,
    ACPI_CREATOR_REVISION_OFFSET = 32,
};

/* GTDT body field offsets (relative to table start), from
 * struct ntasi_gtdt_table (ACPI 6.5 SS5.2.24). */
enum {
    GTDT_CNT_CONTROL_BASE_OFFSET = 36,
    GTDT_RESERVED0_OFFSET = 44,
    GTDT_SECURE_PL1_GSIV_OFFSET = 48,
    GTDT_SECURE_PL1_FLAGS_OFFSET = 52,
    GTDT_NS_PL1_GSIV_OFFSET = 56,
    GTDT_NS_PL1_FLAGS_OFFSET = 60,
    GTDT_VIRTUAL_GSIV_OFFSET = 64,
    GTDT_VIRTUAL_FLAGS_OFFSET = 68,
    GTDT_NS_PL2_GSIV_OFFSET = 72,
    GTDT_NS_PL2_FLAGS_OFFSET = 76,
    GTDT_CNT_READ_BASE_OFFSET = 80,
    GTDT_PLATFORM_TIMER_COUNT_OFFSET = 88,
    GTDT_PLATFORM_TIMER_OFFSET_OFFSET = 92,
    GTDT_VIRTUAL_PL2_GSIV_OFFSET = 96,
    GTDT_VIRTUAL_PL2_FLAGS_OFFSET = 100,
};

static void put_u16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put_u32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_u64(uint8_t *p, uint64_t value)
{
    put_u32(p, (uint32_t)value);
    put_u32(p + 4, (uint32_t)(value >> 32));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (uint32_t)p[3] << 24;
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | (uint64_t)get_u32(p + 4) << 32;
}

uint8_t ntasi_acpi_checksum(const uint8_t *data, size_t length)
{
    uint8_t sum = 0;
    size_t i;

    if (data == NULL)
        return UINT8_MAX;
    for (i = 0; i < length; ++i)
        sum = (uint8_t)(sum + data[i]);
    return sum;
}

static void put_sdt_header(uint8_t *table, const char signature[4],
                            uint32_t length, uint8_t revision,
                            const char oem_table_id[8])
{
    memcpy(table, signature, 4);
    put_u32(table + ACPI_LENGTH_OFFSET, length);
    table[ACPI_REVISION_OFFSET] = revision;
    table[ACPI_CHECKSUM_OFFSET] = 0;
    memcpy(table + ACPI_OEM_ID_OFFSET, "NTASI ", 6);
    memcpy(table + ACPI_OEM_TABLE_ID_OFFSET, oem_table_id, 8);
    put_u32(table + ACPI_OEM_REVISION_OFFSET, 1);
    memcpy(table + ACPI_CREATOR_ID_OFFSET, "NTAS", 4);
    put_u32(table + ACPI_CREATOR_REVISION_OFFSET, 1);
}

static int check_sdt_header(const uint8_t *table, size_t table_length,
                             const char signature[4], uint8_t revision)
{
    if (table_length < NTASI_ACPI_SDT_HEADER_SIZE)
        return NTASI_VGIC_ERR_SIZE;
    if (memcmp(table, signature, 4) != 0)
        return NTASI_VGIC_ERR_HEADER;
    if (get_u32(table + ACPI_LENGTH_OFFSET) != (uint32_t)table_length)
        return NTASI_VGIC_ERR_HEADER;
    if (table[ACPI_REVISION_OFFSET] != revision)
        return NTASI_VGIC_ERR_HEADER;
    if (ntasi_acpi_checksum(table, table_length) != 0)
        return NTASI_VGIC_ERR_CHECKSUM;
    return NTASI_VGIC_OK;
}

/* ---------------------------------------------------------------------
 * MADT
 * --------------------------------------------------------------------- */

int ntasi_vgic_madt_build(uint8_t *table, size_t capacity,
                           const struct ntasi_vgic_madt_config *cfg,
                           size_t *table_length)
{
    uint32_t n;
    uint32_t length;
    uint8_t *p;
    uint32_t i;

    if (table == NULL || cfg == NULL || table_length == NULL || cfg->cpus == NULL)
        return NTASI_VGIC_ERR_ARGUMENT;

    n = cfg->num_cpus;
    if (n == 0 || n > NTASI_VGIC_MAX_CPUS)
        return NTASI_VGIC_ERR_CPU_COUNT;
    if (cfg->gicd_version != NTASI_MADT_GIC_V3)
        return NTASI_VGIC_ERR_ARGUMENT;

    length = NTASI_MADT_TABLE_SIZE(n);
    if (capacity < length)
        return NTASI_VGIC_ERR_SIZE;

    memset(table, 0, length);
    put_sdt_header(table, "APIC", length, NTASI_MADT_REVISION, "T605MADT");

    /* MADT-specific header tail (ACPI 6.5 SS5.2.12): LocalApicAddress = 0,
     * Flags = 0 (drivers/AppleAic/README.md:104). */
    put_u32(table + NTASI_ACPI_SDT_HEADER_SIZE + 0, 0);
    put_u32(table + NTASI_ACPI_SDT_HEADER_SIZE + 4, 0);

    p = table + NTASI_MADT_HEADER_SIZE;
    for (i = 0; i < n; ++i) {
        const struct ntasi_vgic_cpu *cpu = &cfg->cpus[i];

        p[0] = NTASI_MADT_GICC_TYPE;
        p[1] = (uint8_t)NTASI_MADT_GICC_SIZE;
        put_u16(p + 2, 0);
        put_u32(p + 4, i);  /* CPU Interface Number == logical index */
        put_u32(p + 8, i);  /* ACPI Processor UID == logical index */
        put_u32(p + 12, NTASI_MADT_GICC_FLAG_ENABLED);
        put_u32(p + 16, 0); /* Parking Protocol Version: fixed, PSCI platform */
        put_u32(p + 20, 0); /* Performance Interrupt GSIV: PMU not exposed */
        put_u64(p + 24, 0); /* Parked Address */
        put_u64(p + 32, 0); /* Physical Base Address (GICC): 0, GICv3 sysreg CPU I/F */
        put_u64(p + 40, 0); /* GICV */
        put_u64(p + 48, 0); /* GICH */
        put_u32(p + 56, 0); /* VGIC Maintenance Interrupt */
        put_u64(p + 60, 0); /* GICR Base Address: 0, discovery via GICR structure */
        put_u64(p + 68, cpu->mpidr);
        p[76] = cpu->efficiency_class;
        p[77] = 0;
        put_u16(p + 78, 0); /* SPE Overflow Interrupt */
        p += NTASI_MADT_GICC_SIZE;
    }

    /* GICD (ACPI 6.5 SS5.2.12.15). */
    p[0] = NTASI_MADT_GICD_TYPE;
    p[1] = (uint8_t)NTASI_MADT_GICD_SIZE;
    put_u16(p + 2, 0);
    put_u32(p + 4, 0); /* GIC ID */
    put_u64(p + 8, cfg->gicd_base);
    put_u32(p + 16, 0); /* System Vector Base */
    p[20] = cfg->gicd_version;
    p[21] = 0;
    p[22] = 0;
    p[23] = 0;
    p += NTASI_MADT_GICD_SIZE;

    /* GICR (ACPI 6.5 SS5.2.12.17). */
    p[0] = NTASI_MADT_GICR_TYPE;
    p[1] = (uint8_t)NTASI_MADT_GICR_SIZE;
    put_u16(p + 2, 0);
    put_u64(p + 4, cfg->gicr_base);
    put_u32(p + 12, NTASI_VGIC_GICR_STRIDE * n);
    p += NTASI_MADT_GICR_SIZE;

    table[ACPI_CHECKSUM_OFFSET] =
        (uint8_t)(0u - ntasi_acpi_checksum(table, length));
    *table_length = length;
    return NTASI_VGIC_OK;
}

int ntasi_vgic_madt_parse(const uint8_t *table, size_t table_length,
                           struct ntasi_vgic_madt_parsed *out)
{
    uint32_t offset;
    uint32_t length;
    uint32_t gicd_count = 0;
    uint32_t gicr_count = 0;
    int rc;

    if (table == NULL || out == NULL)
        return NTASI_VGIC_ERR_ARGUMENT;

    rc = check_sdt_header(table, table_length, "APIC", NTASI_MADT_REVISION);
    if (rc != NTASI_VGIC_OK)
        return rc;
    if (table_length < NTASI_MADT_HEADER_SIZE)
        return NTASI_VGIC_ERR_SIZE;

    /* MADT-specific header tail must be the fixed 0/0 this module emits. */
    if (get_u32(table + NTASI_ACPI_SDT_HEADER_SIZE + 0) != 0 ||
        get_u32(table + NTASI_ACPI_SDT_HEADER_SIZE + 4) != 0)
        return NTASI_VGIC_ERR_HEADER;

    length = (uint32_t)table_length;
    memset(out, 0, sizeof(*out));

    offset = NTASI_MADT_HEADER_SIZE;
    while (offset < length) {
        uint8_t type;
        uint8_t sublen;

        if (offset + 2 > length)
            return NTASI_VGIC_ERR_STRUCTURE;
        type = table[offset];
        sublen = table[offset + 1];
        if (sublen == 0 || offset + sublen > length)
            return NTASI_VGIC_ERR_STRUCTURE;

        if (type == NTASI_MADT_GICC_TYPE) {
            struct ntasi_vgic_madt_gicc *g;

            if (sublen != NTASI_MADT_GICC_SIZE)
                return NTASI_VGIC_ERR_STRUCTURE;
            if (out->num_gicc >= NTASI_VGIC_MAX_CPUS)
                return NTASI_VGIC_ERR_CPU_COUNT;
            g = &out->gicc[out->num_gicc];
            g->cpu_interface_number = get_u32(table + offset + 4);
            g->acpi_uid = get_u32(table + offset + 8);
            g->flags = get_u32(table + offset + 12);
            g->parking_protocol_version = get_u32(table + offset + 16);
            g->mpidr = get_u64(table + offset + 68);
            g->efficiency_class = table[offset + 76];
            out->num_gicc++;
        } else if (type == NTASI_MADT_GICD_TYPE) {
            if (sublen != NTASI_MADT_GICD_SIZE)
                return NTASI_VGIC_ERR_STRUCTURE;
            gicd_count++;
            out->gicd_base = get_u64(table + offset + 8);
            out->gicd_version = table[offset + 20];
        } else if (type == NTASI_MADT_GICR_TYPE) {
            if (sublen != NTASI_MADT_GICR_SIZE)
                return NTASI_VGIC_ERR_STRUCTURE;
            gicr_count++;
            out->gicr_base = get_u64(table + offset + 4);
            out->gicr_length = get_u32(table + offset + 12);
        } else if (type == NTASI_MADT_GIC_ITS_TYPE) {
            out->has_its = 1;
        }
        /* Any other structure type is skipped by its declared length; this
         * module only cares about GICC/GICD/GICR/ITS for T6050. */
        offset += sublen;
    }
    if (offset != length)
        return NTASI_VGIC_ERR_STRUCTURE;
    if (gicd_count != 1 || gicr_count != 1)
        return NTASI_VGIC_ERR_STRUCTURE;

    return NTASI_VGIC_OK;
}

/* ---------------------------------------------------------------------
 * GTDT
 * --------------------------------------------------------------------- */

int ntasi_vgic_gtdt_build(uint8_t *table, size_t capacity, size_t *table_length)
{
    if (table == NULL || table_length == NULL)
        return NTASI_VGIC_ERR_ARGUMENT;
    if (capacity < NTASI_GTDT_TABLE_SIZE)
        return NTASI_VGIC_ERR_SIZE;

    memset(table, 0, NTASI_GTDT_TABLE_SIZE);
    put_sdt_header(table, "GTDT", NTASI_GTDT_TABLE_SIZE, NTASI_GTDT_REVISION,
                    "T605GTDT");

    put_u64(table + GTDT_CNT_CONTROL_BASE_OFFSET, NTASI_GTDT_NO_FRAME);
    put_u32(table + GTDT_RESERVED0_OFFSET, 0);
    put_u32(table + GTDT_SECURE_PL1_GSIV_OFFSET, NTASI_VGIC_GTDT_SECURE_EL1_GSIV);
    put_u32(table + GTDT_SECURE_PL1_FLAGS_OFFSET, NTASI_GTDT_TIMER_FLAGS);
    put_u32(table + GTDT_NS_PL1_GSIV_OFFSET, NTASI_VGIC_GTDT_NS_EL1_GSIV);
    put_u32(table + GTDT_NS_PL1_FLAGS_OFFSET, NTASI_GTDT_TIMER_FLAGS);
    put_u32(table + GTDT_VIRTUAL_GSIV_OFFSET, NTASI_VGIC_GTDT_VIRTUAL_GSIV);
    put_u32(table + GTDT_VIRTUAL_FLAGS_OFFSET, NTASI_GTDT_TIMER_FLAGS);
    put_u32(table + GTDT_NS_PL2_GSIV_OFFSET, NTASI_VGIC_GTDT_NS_EL2_GSIV);
    put_u32(table + GTDT_NS_PL2_FLAGS_OFFSET, NTASI_GTDT_TIMER_FLAGS);
    put_u64(table + GTDT_CNT_READ_BASE_OFFSET, NTASI_GTDT_NO_FRAME);
    put_u32(table + GTDT_PLATFORM_TIMER_COUNT_OFFSET, 0); /* no SBSA watchdog */
    put_u32(table + GTDT_PLATFORM_TIMER_OFFSET_OFFSET, NTASI_GTDT_TABLE_SIZE);
    put_u32(table + GTDT_VIRTUAL_PL2_GSIV_OFFSET, 0);
    put_u32(table + GTDT_VIRTUAL_PL2_FLAGS_OFFSET, 0);

    table[ACPI_CHECKSUM_OFFSET] =
        (uint8_t)(0u - ntasi_acpi_checksum(table, NTASI_GTDT_TABLE_SIZE));
    *table_length = NTASI_GTDT_TABLE_SIZE;
    return NTASI_VGIC_OK;
}

int ntasi_vgic_gtdt_parse(const uint8_t *table, size_t table_length,
                           struct ntasi_vgic_gtdt_parsed *out)
{
    int rc;

    if (table == NULL || out == NULL)
        return NTASI_VGIC_ERR_ARGUMENT;

    rc = check_sdt_header(table, table_length, "GTDT", NTASI_GTDT_REVISION);
    if (rc != NTASI_VGIC_OK)
        return rc;
    if (table_length < NTASI_GTDT_TABLE_SIZE)
        return NTASI_VGIC_ERR_SIZE;

    out->secure_el1_gsiv = get_u32(table + GTDT_SECURE_PL1_GSIV_OFFSET);
    out->secure_el1_flags = get_u32(table + GTDT_SECURE_PL1_FLAGS_OFFSET);
    out->ns_el1_gsiv = get_u32(table + GTDT_NS_PL1_GSIV_OFFSET);
    out->ns_el1_flags = get_u32(table + GTDT_NS_PL1_FLAGS_OFFSET);
    out->virtual_gsiv = get_u32(table + GTDT_VIRTUAL_GSIV_OFFSET);
    out->virtual_flags = get_u32(table + GTDT_VIRTUAL_FLAGS_OFFSET);
    out->ns_el2_gsiv = get_u32(table + GTDT_NS_PL2_GSIV_OFFSET);
    out->ns_el2_flags = get_u32(table + GTDT_NS_PL2_FLAGS_OFFSET);
    out->platform_timer_count = get_u32(table + GTDT_PLATFORM_TIMER_COUNT_OFFSET);
    out->platform_timer_offset = get_u32(table + GTDT_PLATFORM_TIMER_OFFSET_OFFSET);
    return NTASI_VGIC_OK;
}

/* ---------------------------------------------------------------------
 * Gate
 * --------------------------------------------------------------------- */

int ntasi_vgic_acpi_gate(const uint8_t *madt, size_t madt_length,
                          const uint8_t *gtdt, size_t gtdt_length,
                          const struct ntasi_vgic_gate_expect *expect)
{
    struct ntasi_vgic_madt_parsed m;
    struct ntasi_vgic_gtdt_parsed g;
    uint8_t seen[NTASI_VGIC_MAX_CPUS];
    uint32_t i;

    if (madt == NULL || gtdt == NULL || expect == NULL || expect->mpidrs == NULL)
        return NTASI_VGIC_GATE_ERR_ARGUMENT;
    if (expect->num_cpus == 0 || expect->num_cpus > NTASI_VGIC_MAX_CPUS)
        return NTASI_VGIC_GATE_ERR_ARGUMENT;

    if (ntasi_vgic_madt_parse(madt, madt_length, &m) != NTASI_VGIC_OK)
        return NTASI_VGIC_GATE_ERR_MADT_PARSE;
    if (ntasi_vgic_gtdt_parse(gtdt, gtdt_length, &g) != NTASI_VGIC_OK)
        return NTASI_VGIC_GATE_ERR_GTDT_PARSE;

    /* 4. no MADT GIC ITS structure present. */
    if (m.has_its)
        return NTASI_VGIC_GATE_ERR_ITS_PRESENT;

    /* 1. count(GICC) == expect->num_cpus == len(expect->mpidrs). */
    if (m.num_gicc != expect->num_cpus)
        return NTASI_VGIC_GATE_ERR_CPU_COUNT_MISMATCH;

    /* 3. exactly one GICD (base + version); exactly one GICR (base + length). */
    if (m.gicd_base != expect->gicd_base || m.gicd_version != expect->gicd_version)
        return NTASI_VGIC_GATE_ERR_GICD;
    if (m.gicr_base != expect->gicr_base ||
        m.gicr_length != NTASI_VGIC_GICR_STRIDE * expect->num_cpus)
        return NTASI_VGIC_GATE_ERR_GICR;

    /* 2. UIDs unique/dense 0..N-1, MPIDRs unique and equal in order to the
     * manifest; every GICC enabled with parking-protocol version 0. */
    memset(seen, 0, sizeof(seen));
    for (i = 0; i < m.num_gicc; ++i) {
        const struct ntasi_vgic_madt_gicc *c = &m.gicc[i];

        if ((c->flags & NTASI_MADT_GICC_FLAG_ENABLED) == 0)
            return NTASI_VGIC_GATE_ERR_NOT_ENABLED;
        if (c->parking_protocol_version != 0)
            return NTASI_VGIC_GATE_ERR_PARKING;
        if (c->acpi_uid >= expect->num_cpus ||
            c->cpu_interface_number != c->acpi_uid)
            return NTASI_VGIC_GATE_ERR_UID_NOT_DENSE;
        if (seen[c->acpi_uid])
            return NTASI_VGIC_GATE_ERR_DUP_UID;
        seen[c->acpi_uid] = 1;
        if (c->mpidr != expect->mpidrs[c->acpi_uid])
            return NTASI_VGIC_GATE_ERR_MPIDR_MISMATCH;
    }
    for (i = 0; i < m.num_gicc; ++i) {
        if (!seen[i])
            return NTASI_VGIC_GATE_ERR_UID_NOT_DENSE;
    }

    /* 5. GTDT NS-EL1 GSIV == 17, Virtual GSIV == 18, both level/active-high. */
    if (g.ns_el1_gsiv != NTASI_VGIC_GTDT_NS_EL1_GSIV ||
        (g.ns_el1_flags & (NTASI_GTDT_TIMER_FLAG_EDGE | NTASI_GTDT_TIMER_FLAG_ACTIVE_LOW)) != 0)
        return NTASI_VGIC_GATE_ERR_GTDT_GSIV;
    if (g.virtual_gsiv != NTASI_VGIC_GTDT_VIRTUAL_GSIV ||
        (g.virtual_flags & (NTASI_GTDT_TIMER_FLAG_EDGE | NTASI_GTDT_TIMER_FLAG_ACTIVE_LOW)) != 0)
        return NTASI_VGIC_GATE_ERR_GTDT_GSIV;

    /* 6. checksums valid: enforced by ntasi_vgic_madt_parse/gtdt_parse above. */

    return NTASI_VGIC_GATE_OK;
}

/* ---------------------------------------------------------------------
 * T6050/J714s provisional fixture
 * --------------------------------------------------------------------- */

void ntasi_vgic_t6050_j714s_fixture_cpus(struct ntasi_vgic_cpu *out, uint32_t count)
{
    uint32_t i;
    uint32_t limit = count < NTASI_VGIC_T6050_J714S_NUM_CPUS
                         ? count
                         : NTASI_VGIC_T6050_J714S_NUM_CPUS;

    if (out == NULL)
        return;

    for (i = 0; i < limit; ++i) {
        uint32_t cluster = i / NTASI_VGIC_T6050_CORES_PER_CLUSTER;
        uint32_t core = i % NTASI_VGIC_T6050_CORES_PER_CLUSTER;

        /*
         * PROVISIONAL MPIDR = Aff3:Aff2:Aff1:Aff0 = 0:0:cluster:core.
         * Aff1 (cluster) and Aff0 (core) are VERIFIED from the T6050
         * J714s ADT capture's `reg` values (0x000..0x005, 0x100..0x105,
         * 0x200..0x205; drivers/AppleAic/README.md:58). Aff2 is
         * UNKNOWN(HW): this fixture sets it to 0 as a documented
         * placeholder pending one boot-log capture of all 18 live
         * MPIDR_EL1 values (drivers/AppleAic/README.md:120,203).
         */
        out[i].mpidr = ((uint64_t)cluster << 8) | (uint64_t)core;
        out[i].efficiency_class =
            (cluster == NTASI_VGIC_T6050_P_CLUSTER_INDEX) ? UINT8_C(1) : UINT8_C(0);
    }
}

/* ---------------------------------------------------------------------
 * T8103/M1 provisional fixture
 * --------------------------------------------------------------------- */

void ntasi_vgic_t8103_fixture_cpus(struct ntasi_vgic_cpu *out, uint32_t count)
{
    uint32_t i;
    uint32_t limit = count < NTASI_VGIC_T8103_NUM_CPUS
                         ? count
                         : NTASI_VGIC_T8103_NUM_CPUS;

    if (out == NULL)
        return;

    for (i = 0; i < limit; ++i) {
        uint32_t cluster = i / NTASI_VGIC_T8103_CORES_PER_CLUSTER;
        uint32_t core = i % NTASI_VGIC_T8103_CORES_PER_CLUSTER;

        /*
         * PROVISIONAL MPIDR = Aff3:Aff2:Aff1:Aff0 = 0:0:cluster:core.
         * Aff1 (cluster) and Aff0 (core) follow the publicly documented
         * T8103 topology (cluster 0 = 4 Icestorm E-cores, cluster 1 = 4
         * Firestorm P-cores), not a live capture from this repo's sources.
         * Aff2 is UNKNOWN(HW): this fixture sets it to 0 as a documented
         * placeholder pending one boot-log capture of all 8 live
         * MPIDR_EL1 values on the M1 test machine (same caveat as
         * ntasi_vgic_t6050_j714s_fixture_cpus() above).
         */
        out[i].mpidr = ((uint64_t)cluster << 8) | (uint64_t)core;
        out[i].efficiency_class =
            (cluster == NTASI_VGIC_T8103_P_CLUSTER_INDEX) ? UINT8_C(1) : UINT8_C(0);
    }
}

/* ---------------------------------------------------------------------
 * T6020/M2 Pro fixture (full 12-core shape VERIFIED; binned trims INFERRED)
 * --------------------------------------------------------------------- */

void ntasi_vgic_t6020_fixture_cpus(struct ntasi_vgic_cpu *out, uint32_t count)
{
    uint32_t i;
    uint32_t limit = count < NTASI_VGIC_T6020_FULL_NUM_CPUS
                         ? count
                         : NTASI_VGIC_T6020_FULL_NUM_CPUS;

    if (out == NULL)
        return;

    for (i = 0; i < limit; ++i) {
        uint32_t aff2, aff1, aff0;

        if (i < NTASI_VGIC_T6020_E_CORES_PER_CLUSTER) {
            /*
             * E-cluster (Blizzard): Aff2=0, Aff1=0, Aff0 = core index 0..3.
             * VERIFIED by cross-source agreement (Linux t602x-common.dtsi
             * `reg = <0x0 0x0..0x3>`; Project Mu MADT_Static.aslc
             * GET_MPIDR(0,0,0,0..3)) -- see the header comment on
             * NTASI_VGIC_T6020_E_CORES_PER_CLUSTER.
             */
            aff2 = 0;
            aff1 = 0;
            aff0 = i;
            out[i].efficiency_class = UINT8_C(0);
        } else {
            /*
             * P-clusters (Avalanche): Aff2=1, Aff1 = 1 + sub-cluster index
             * (0 or 1), Aff0 = core-in-sub-cluster 0..3. VERIFIED for the
             * full 12-core shape (Linux `reg = <0x0 0x10100..0x10103>` /
             * `<0x0 0x10200..0x10203>`; Mu GET_MPIDR(0,1,1,0..3) /
             * GET_MPIDR(0,1,2,0..3)). For a `limit` < 12 (the binned 10-core
             * SKU), this trims the *end* of the second sub-cluster first
             * (highest Aff0 dropped last-in-first-out as `limit` shrinks) --
             * an INFERENCE, not a verified fact; see the caveat on
             * ntasi_vgic_t6020_fixture_cpus() in vgic_acpi.h.
             */
            uint32_t pidx = i - NTASI_VGIC_T6020_E_CORES_PER_CLUSTER;
            uint32_t subcluster = pidx / NTASI_VGIC_T6020_P_CORES_PER_CLUSTER;

            aff2 = 1;
            aff1 = 1 + subcluster;
            aff0 = pidx % NTASI_VGIC_T6020_P_CORES_PER_CLUSTER;
            out[i].efficiency_class = UINT8_C(1);
        }

        /* MPIDR = Aff3:Aff2:Aff1:Aff0, Aff3 = 0 (matches the GET_MPIDR()
         * packing used by Project Mu's MADT_Static.aslc,
         * AppleSiliconPkg/Include/Acpi/AcpiHeader.h:46-50). */
        out[i].mpidr = ((uint64_t)aff2 << 16) | ((uint64_t)aff1 << 8) | (uint64_t)aff0;
    }
}

/* ---------------------------------------------------------------------
 * T600x/M1 Pro/Max/Ultra fixture (die-0 10-core shape VERIFIED for T6000 and
 * T6001; dual-die 20-core shape VERIFIED for T6002; the M1 Pro 8-core bin's
 * trim is INFERRED -- see the header comment on NTASI_VGIC_T600X_CORES_PER_DIE
 * and ntasi_vgic_t600x_fixture_cpus() for the full evidence trail).
 * --------------------------------------------------------------------- */

void ntasi_vgic_t600x_fixture_cpus(struct ntasi_vgic_cpu *out, uint32_t count, uint32_t num_dies)
{
    uint32_t dies = (num_dies == 2) ? 2u : 1u; /* clamp: no shipping T600x part has 0 or >2 dies */
    uint32_t max_cpus = dies * NTASI_VGIC_T600X_CORES_PER_DIE;
    uint32_t limit = count < max_cpus ? count : max_cpus;
    uint32_t i;

    if (out == NULL)
        return;

    for (i = 0; i < limit; ++i) {
        uint32_t die = i / NTASI_VGIC_T600X_CORES_PER_DIE;
        uint32_t local = i % NTASI_VGIC_T600X_CORES_PER_DIE;
        uint32_t die_aff1_offset = die * NTASI_VGIC_T6002_DIE_AFF1_STRIDE;
        uint32_t aff2, aff1, aff0;

        if (local < NTASI_VGIC_T600X_E_CORES_PER_DIE) {
            /*
             * E-cluster (Icestorm): Aff2=0, Aff1=0 (+die offset), Aff0 =
             * core index 0..1. VERIFIED (t600x-common.dtsi cpu_e00/cpu_e01
             * `reg = <0x0 0x0>`/`<0x0 0x1>`; t6002.dtsi cpu_e10/cpu_e11
             * `reg = <0x0 0x800>`/`<0x0 0x801>` for die 1).
             */
            aff2 = 0;
            aff1 = 0 + die_aff1_offset;
            aff0 = local;
            out[i].efficiency_class = UINT8_C(0);
        } else {
            /*
             * P-sub-clusters (Firestorm): Aff2=1, Aff1 = 1 + sub-cluster
             * index (0 or 1) (+die offset), Aff0 = core-in-sub-cluster
             * 0..3. VERIFIED (t600x-common.dtsi cpu_p00..p03/cpu_p10..p13
             * `reg = <0x0 0x10100..0x10103>`/`<0x0 0x10200..0x10203>`;
             * t6002.dtsi cpu_p20..p23/cpu_p30..p33 for die 1). For
             * num_dies==1 and `count` < 10 (the M1 Pro 8-core bin), this
             * trims the *end* of the second P sub-cluster first, same
             * convention as ntasi_vgic_t6020_fixture_cpus() -- an
             * INFERENCE for that specific case, not a verified fact; see
             * the header comment.
             */
            uint32_t pidx = local - NTASI_VGIC_T600X_E_CORES_PER_DIE;
            uint32_t subcluster = pidx / NTASI_VGIC_T600X_P_CORES_PER_SUBCLUSTER;

            aff2 = 1;
            aff1 = 1 + subcluster + die_aff1_offset;
            aff0 = pidx % NTASI_VGIC_T600X_P_CORES_PER_SUBCLUSTER;
            out[i].efficiency_class = UINT8_C(1);
        }

        /* MPIDR = Aff3:Aff2:Aff1:Aff0, Aff3 = 0, same packing as the T6020
         * fixture above. */
        out[i].mpidr = ((uint64_t)aff2 << 16) | ((uint64_t)aff1 << 8) | (uint64_t)aff0;
    }
}
