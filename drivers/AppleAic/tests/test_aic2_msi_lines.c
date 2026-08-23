/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../aic2_platform.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void assert_standard(
    const struct ntasi_aic2_hal_line_range *range, uint32_t controller,
    uint32_t min_line, uint32_t max_line)
{
    assert(range->controller_id == controller);
    assert(range->min_line == min_line);
    assert(range->max_line == max_line);
    assert(range->type == UINT32_C(2));
    assert(range->type == NTASI_AIC2_HAL_LINE_STANDARD_PIN);
    assert(range->subtype == NTASI_AIC2_HAL_LINE_SUBTYPE_NONE);
    assert(range->gsi_base == min_line);
    assert(range->msi_address == 0);
    assert(range->msi_data == 0);
    assert(range->requires_generate_message == 0);
}

static void assert_msi(const struct ntasi_aic2_hal_line_range *range,
                       uint32_t controller)
{
    assert(range->controller_id == controller);
    assert(range->min_line == UINT32_C(1672));
    assert(range->max_line == UINT32_C(1704));
    assert(range->max_line - range->min_line == UINT32_C(32));
    assert(range->type == UINT32_C(7));
    assert(range->type == NTASI_AIC2_HAL_LINE_MSI);
    assert(range->subtype == UINT32_C(1));
    assert(range->subtype == NTASI_AIC2_HAL_LINE_SUBTYPE_V2M);
    assert(range->gsi_base == UINT32_C(1672));
    assert(range->msi_address == UINT64_C(0xfffff000));
    assert(range->msi_data == 0);
    assert(range->requires_generate_message == 0);
}

static void test_initial_partition(void)
{
    struct ntasi_aic2_hal_line_range
        ranges[NTASI_AIC2_T6020_LINE_RANGE_COUNT];

    assert(ntasi_aic2_t6020_build_initial_line_partition(
               UINT32_C(1), ranges,
               NTASI_AIC2_T6020_LINE_RANGE_COUNT) == 0);
    assert_standard(&ranges[0], UINT32_C(1), UINT32_C(4), UINT32_C(1672));
    assert_msi(&ranges[1], UINT32_C(1));
    assert_standard(&ranges[2], UINT32_C(1), UINT32_C(1704),
                    UINT32_C(1961));
    assert(ranges[0].max_line == ranges[1].min_line);
    assert(ranges[1].max_line == ranges[2].min_line);
    assert(ranges[0].controller_id_for_output == UINT32_C(1));
    assert(ranges[1].controller_id_for_output == UINT32_C(1));
    assert(ranges[2].controller_id_for_output == UINT32_C(1));
}

static void test_post_graft_partition(void)
{
    struct ntasi_aic2_hal_line_range
        ranges[NTASI_AIC2_T6020_LINE_RANGE_COUNT];

    assert(ntasi_aic2_t6020_build_initial_line_partition(
               UINT32_C(1), ranges,
               NTASI_AIC2_T6020_LINE_RANGE_COUNT) == 0);
    assert(ntasi_aic2_t6020_graft_line_partition(
               ranges, NTASI_AIC2_T6020_LINE_RANGE_COUNT,
               UINT32_C(1024), UINT32_C(0)) == 0);

    assert(NTASI_AIC2_T6020_CARRIER_MIN == UINT32_C(32));
    assert(NTASI_AIC2_T6020_CARRIER_MAX == UINT32_C(1024));
    assert_standard(&ranges[0], UINT32_C(0), UINT32_C(1024),
                    UINT32_C(1672));
    assert(NTASI_AIC2_T6020_CARRIER_MAX == ranges[0].min_line);
    assert_msi(&ranges[1], UINT32_C(0));
    assert_standard(&ranges[2], UINT32_C(0), UINT32_C(1704),
                    UINT32_C(1961));
    /* Ignored for input records; graft changes ControllerId only. */
    assert(ranges[0].controller_id_for_output == UINT32_C(1));
    assert(ranges[1].controller_id_for_output == UINT32_C(1));
    assert(ranges[2].controller_id_for_output == UINT32_C(1));
}

static void test_partition_fails_closed(void)
{
    struct ntasi_aic2_hal_line_range
        ranges[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    struct ntasi_aic2_hal_line_range before[NTASI_AIC2_T6020_LINE_RANGE_COUNT];

    memset(ranges, 0xa5, sizeof(ranges));
    memcpy(before, ranges, sizeof(before));
    assert(ntasi_aic2_t6020_build_initial_line_partition(
               UINT32_C(1), ranges,
               NTASI_AIC2_T6020_LINE_RANGE_COUNT - 1) != 0);
    assert(memcmp(ranges, before, sizeof(ranges)) == 0);

    assert(ntasi_aic2_t6020_build_initial_line_partition(
               UINT32_C(1), ranges,
               NTASI_AIC2_T6020_LINE_RANGE_COUNT) == 0);
    memcpy(before, ranges, sizeof(before));
    assert(ntasi_aic2_t6020_graft_line_partition(
               ranges, NTASI_AIC2_T6020_LINE_RANGE_COUNT,
               UINT32_C(288), UINT32_C(0)) != 0);
    assert(memcmp(ranges, before, sizeof(ranges)) == 0);

    ranges[1].type = NTASI_AIC2_HAL_LINE_STANDARD_PIN;
    memcpy(before, ranges, sizeof(before));
    assert(ntasi_aic2_t6020_graft_line_partition(
               ranges, NTASI_AIC2_T6020_LINE_RANGE_COUNT,
               UINT32_C(1024), UINT32_C(0)) != 0);
    assert(memcmp(ranges, before, sizeof(ranges)) == 0);
}

static void test_aliases_never_overlap_msi(void)
{
    struct ntasi_aic2_csrt_alias_entry_v1
        aliases[NTASI_AIC2_T6020_FIXED_ALIAS_COUNT];
    size_t count;

    assert(ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        NTASI_AIC2_T6020_XHCI_PUBLISHED_GSIV,
        NTASI_AIC2_T6020_XHCI_PHYSICAL_IRQ));
    assert(ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        NTASI_AIC2_T6020_ANS_PUBLISHED_GSIV,
        NTASI_AIC2_T6020_ANS_PHYSICAL_IRQ));
    assert(ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        NTASI_AIC2_T6020_XHCI_RIGHT_PUBLISHED_GSIV,
        NTASI_AIC2_T6020_XHCI_RIGHT_PHYSICAL_IRQ));
    assert(ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        NTASI_AIC2_T6020_UART_PUBLISHED_GSIV,
        NTASI_AIC2_T6020_UART_PHYSICAL_IRQ));
    assert(ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        UINT32_C(1671), UINT32_C(1704)));
    assert(!ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        UINT32_C(1672), UINT32_C(1274)));
    assert(!ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        UINT32_C(1703), UINT32_C(1274)));
    assert(!ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        UINT32_C(37), UINT32_C(1672)));
    assert(!ntasi_aic2_t6020_alias_is_disjoint_from_msi(
        UINT32_C(37), UINT32_C(1703)));

    count = ntasi_aic2_t6020_m2_pro_aliases(
        aliases, NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
    assert(count == NTASI_AIC2_T6020_FIXED_ALIAS_COUNT);
    assert(ntasi_aic2_t6020_aliases_are_wellformed(aliases, count));
    assert(aliases[3].published_gsiv == NTASI_AIC2_T6020_UART_PUBLISHED_GSIV);
    assert(aliases[3].physical_irq == NTASI_AIC2_T6020_UART_PHYSICAL_IRQ);
}

static void test_j316s_profile_is_unchanged(void)
{
    struct ntasi_aic2_csrt_v1 j316s = ntasi_aic2_t6000_j316s_fixture();
    struct ntasi_aic2_csrt_v1 t6020 = ntasi_aic2_t6020_m2_pro_fixture();

    assert(!ntasi_aic2_is_t6020_m2_pro_msi_profile(
        j316s.aic_version, j316s.chip_id, j316s.nr_irq));
    assert(j316s.chip_id == UINT32_C(0x6000));
    assert(j316s.nr_irq == UINT32_C(1806));
    assert(ntasi_aic2_is_t6020_m2_pro_msi_profile(
        t6020.aic_version, t6020.chip_id, t6020.nr_irq));
    assert(!ntasi_aic2_is_t6020_m2_pro_msi_profile(
        t6020.aic_version, t6020.chip_id, UINT32_C(1960)));
}

int main(void)
{
    test_initial_partition();
    test_post_graft_partition();
    test_partition_fails_closed();
    test_aliases_never_overlap_msi();
    test_j316s_profile_is_unchanged();
    puts("aic2-msi-lines: T6020 initial/grafted partitions passed");
    return 0;
}
