/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../aic_native_transport.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

#define CPU_COUNT UINT32_C(3)
#define CPU_STRIDE UINT32_C(64)
#define WIRE_SIZE \
    ((size_t)NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE + \
     (size_t)CPU_COUNT * (size_t)CPU_STRIDE)

static void put_le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static void put_le64(uint8_t *p, uint64_t value)
{
    uint32_t i;

    for (i = 0; i < 8; ++i)
        p[i] = (uint8_t)(value >> (i * 8u));
}

static void refresh_checksum(uint8_t *wire)
{
    uint32_t sum = 0;
    size_t i;

    wire[40] = 0;
    for (i = 0; i < WIRE_SIZE; ++i)
        sum = (sum + wire[i]) & UINT32_C(0xff);
    wire[40] = (uint8_t)(0u - sum);
}

static void build_valid_table(uint8_t *wire)
{
    static const uint64_t mpidrs[CPU_COUNT] = {0, 1, 2};
    static const uint32_t irqs[CPU_COUNT] = {1920, 1921, 1922};
    static const uint8_t targets[CPU_COUNT] = {4, 5, 6};
    uint32_t i;

    memset(wire, 0, WIRE_SIZE);
    put_le32(wire + 0, NTASI_AIC_NATIVE_TRANSPORT_SIGNATURE);
    put_le16(wire + 4, NTASI_AIC_NATIVE_TRANSPORT_VERSION);
    put_le16(wire + 6, NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE);
    put_le32(wire + 8, (uint32_t)WIRE_SIZE);
    put_le64(wire + 16, UINT64_C(0x400000));
    put_le32(wire + 24, UINT32_C(0x1000));
    put_le32(wire + 28, CPU_STRIDE);
    put_le32(wire + 32, CPU_COUNT);
    put_le32(wire + 36, CPU_COUNT);
    for (i = 0; i < CPU_COUNT; ++i) {
        size_t offset = (size_t)NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE +
                        (size_t)i * (size_t)CPU_STRIDE;

        put_le64(wire + offset, mpidrs[i]);
        put_le32(wire + offset + 8, irqs[i]);
        wire[offset + 12] = targets[i];
    }
    refresh_checksum(wire);
}

static void test_valid_table_and_lookup(void)
{
    uint8_t wire[WIRE_SIZE];
    struct ntasi_aic_native_transport_table table;
    struct ntasi_aic_native_private_range range = {1920, 1923};
    uint32_t flat_irq = 0;
    uint8_t target_code = 0;

    build_valid_table(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_OK);
    assert(table.shared_page_pa == UINT64_C(0x400000));
    assert(table.cpu_count == CPU_COUNT);
    assert(table.doorbell_count == CPU_COUNT);
    assert(ntasi_aic_native_transport_find_cpu(&table, 1, &flat_irq,
                                               &target_code) ==
           NTASI_AIC_NATIVE_TRANSPORT_OK);
    assert(flat_irq == 1921);
    assert(target_code == 5);
    assert(ntasi_aic_native_transport_find_cpu(&table, 99, &flat_irq,
                                               &target_code) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);
    assert(ntasi_aic_native_transport_validate_private_range(&table, &range,
                                                              1961) ==
           NTASI_AIC_NATIVE_TRANSPORT_OK);
}

static void test_parser_rejects_unsafe_shapes(void)
{
    uint8_t wire[WIRE_SIZE];
    struct ntasi_aic_native_transport_table table;
    size_t entry_offset = (size_t)NTASI_AIC_NATIVE_TRANSPORT_HEADER_SIZE;

    build_valid_table(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire) - 1, 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_SIZE);

    build_valid_table(wire);
    put_le32(wire + 0, UINT32_C(0xdeadbeef));
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT);

    build_valid_table(wire);
    wire[20] ^= 1;
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT);

    build_valid_table(wire);
    put_le32(wire + 8, (uint32_t)(WIRE_SIZE - 1));
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_SIZE);

    build_valid_table(wire);
    wire[41] = 1;
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT);

    build_valid_table(wire);
    put_le32(wire + 36, CPU_COUNT - 1);
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_FORMAT);

    build_valid_table(wire);
    put_le32(wire + 28, 32);
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);

    build_valid_table(wire);
    put_le64(wire + 16, UINT64_C(0x400001));
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);

    build_valid_table(wire);
    wire[entry_offset + 12] = 16;
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);

    build_valid_table(wire);
    put_le64(wire + entry_offset + CPU_STRIDE, 0);
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_COLLISION);

    build_valid_table(wire);
    put_le32(wire + entry_offset + CPU_STRIDE + 8, 1920);
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_COLLISION);

    build_valid_table(wire);
    wire[entry_offset + CPU_STRIDE + 12] = 4;
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_COLLISION);

    build_valid_table(wire);
    put_le32(wire + entry_offset + 8, 3);
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);

    build_valid_table(wire);
    put_le32(wire + 32, 0);
    put_le32(wire + 36, 0);
    refresh_checksum(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);
}

static void test_private_range_carving(void)
{
    const struct ntasi_aic_native_irq_interval occupied[] = {
        {4, 1704},
        {1900, 1961},
    };
    const struct ntasi_aic_native_irq_interval overlap[] = {
        {4, 100},
        {99, 200},
    };
    struct ntasi_aic_native_private_range range;

    assert(ntasi_aic_native_carve_private_range(
               1961, 32, 64, NULL, 0, &range) ==
           NTASI_AIC_NATIVE_TRANSPORT_OK);
    assert(range.first == 1920 && range.last == 1952);
    assert(ntasi_aic_native_carve_private_range(
               1961, 4, 4, occupied, 2, &range) ==
           NTASI_AIC_NATIVE_TRANSPORT_OK);
    assert(range.first == 1896 && range.last == 1900);
    assert(ntasi_aic_native_carve_private_range(
               1961, 4, 4, overlap, 2, &range) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_COLLISION);
    assert(ntasi_aic_native_carve_private_range(
               1961, 4, 3, NULL, 0, &range) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_ARGUMENT);
    assert(ntasi_aic_native_carve_private_range(
               1961, 4, 4, occupied, 2, NULL) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_ARGUMENT);
    {
        const struct ntasi_aic_native_irq_interval all_lines = {4, 1961};

        assert(ntasi_aic_native_carve_private_range(
                   1961, 4, 4, &all_lines, 1, &range) ==
               NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);
    }
}

static void test_private_range_requires_full_coverage(void)
{
    uint8_t wire[WIRE_SIZE];
    struct ntasi_aic_native_transport_table table;
    struct ntasi_aic_native_private_range range = {1920, 1923};

    build_valid_table(wire);
    assert(ntasi_aic_native_transport_parse(wire, sizeof(wire), 1961,
                                             &table) ==
           NTASI_AIC_NATIVE_TRANSPORT_OK);
    table.cpus[2].flat_irq = 1923;
    assert(ntasi_aic_native_transport_validate_private_range(&table, &range,
                                                              1961) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);
    table.cpus[2].flat_irq = 1922;
    range.last = 1924;
    assert(ntasi_aic_native_transport_validate_private_range(&table, &range,
                                                              1961) ==
           NTASI_AIC_NATIVE_TRANSPORT_ERR_RANGE);
}

int main(void)
{
    test_valid_table_and_lookup();
    test_parser_rejects_unsafe_shapes();
    test_private_range_carving();
    test_private_range_requires_full_coverage();
    return 0;
}
