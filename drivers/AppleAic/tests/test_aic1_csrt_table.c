/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../aic1_csrt_table.h"
#include "../aic1_layout.h"
#include "../aic1_platform.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    struct ntasi_aic1_csrt_v1 input = ntasi_aic1_t8103_m1_fixture();
    struct ntasi_aic1_csrt_v1 output;
    struct ntasi_aic1_layout layout;
    uint8_t table[NTASI_AIC1_CSRT_TABLE_SIZE];
    size_t table_length = 0;

    assert(ntasi_aic1_csrt_build(table, sizeof(table), &input,
                                 &table_length) == NTASI_CSRT_OK);
    assert(table_length == sizeof(table));
    assert(memcmp(table, "CSRT", 4) == 0);
    assert(memcmp(table + 16, "T810AIC1", 8) == 0);
    assert(ntasi_acpi_checksum(table, table_length) == 0);
    assert(ntasi_aic1_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_OK);
    assert(memcmp(&input, &output, sizeof(input)) == 0);
    assert(ntasi_aic1_layout_from_csrt(&output, &layout) == NTASI_AIC1_OK);
    assert(layout.event_address == UINT64_C(0x23b102004));

    table[100] ^= UINT8_C(0x80);
    assert(ntasi_aic1_csrt_parse(table, table_length, &output) ==
           NTASI_CSRT_ERR_CHECKSUM);
    puts("aic1-csrt: complete T8103 table round-trip passed");
    return 0;
}
