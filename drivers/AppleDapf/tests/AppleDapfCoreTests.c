/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleDapfCore.h"

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-dapf: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_register_constants(void)
{
    check(NTASI_DAPF_REG_R0 == 0x00u, "REG_R0 (dapf.c:39,80)");
    check(NTASI_DAPF_REG_R4 == 0x04u, "REG_R4 (dapf.c:36,77)");
    check(NTASI_DAPF_REG_START == 0x08u, "REG_START (dapf.c:37,78)");
    check(NTASI_DAPF_REG_END == 0x10u, "REG_END (dapf.c:38,79)");
    check(NTASI_DAPF_REG_R20 == 0x20u, "REG_R20 (dapf.c:81)");
    check(NTASI_DAPF_ENTRY_STRIDE == 0x40u, "ENTRY_STRIDE (dapf.c:40,82)");
}

static void test_struct_layout(void)
{
    check(sizeof(struct ntasi_dapf_t8020_config) == 24, "sizeof t8020_config (dapf.c:12-20)");
    check(sizeof(struct ntasi_dapf_t8110_config) == 52, "sizeof t8110_config (dapf.c:45-56)");
}

static void test_entry_offset(void)
{
    check(ntasi_dapf_entry_offset(0) == 0x000ull, "entry_offset(0)");
    check(ntasi_dapf_entry_offset(1) == 0x040ull, "entry_offset(1)");
    check(ntasi_dapf_entry_offset(5) == 0x140ull, "entry_offset(5)");
    check(ntasi_dapf_entry_offset(10) == 0x280ull, "entry_offset(10)");

    /* Every entry's registers land strictly within its own 0x40 slot: the
     * highest offset any register program touches (REG_R20 + 4, or REG_END
     * + 8) never reaches the next entry's base. */
    for (uint32_t i = 0; i < 8; i++) {
        uint64_t base = ntasi_dapf_entry_offset(i);
        uint64_t next = ntasi_dapf_entry_offset(i + 1);
        check(base + NTASI_DAPF_REG_END + 8 <= next, "end write stays within entry slot");
        check(base + NTASI_DAPF_REG_R20 + 4 <= next, "r20 write stays within entry slot");
    }
}

static void test_r0_value(void)
{
    check(ntasi_dapf_r0_value(0x0, 0x0) == 0x00u, "r0_value(0,0)");
    check(ntasi_dapf_r0_value(0xF, 0xF) == 0xFFu, "r0_value(f,f)");
    check(ntasi_dapf_r0_value(0x1, 0x2) == 0x12u, "r0_value(1,2)");
    check(ntasi_dapf_r0_value(0xA, 0x5) == 0xA5u, "r0_value(a,5)");
    /* dapf.c:39,80 does not mask r0_lo to 4 bits before OR'ing -- neither
     * does this port; a caller passing r0_lo > 0xF gets exactly what m1n1's
     * raw `(r0_hi << 4) | r0_lo` would: (0x1 << 4) | 0xFF == 0x10 | 0xFF ==
     * 0xFF (the low nibble's high bits collide with r0_hi's shifted bits). */
    check(ntasi_dapf_r0_value(0x1, 0xFF) == 0xFFu, "r0_value overlap matches raw m1n1 formula");
}

static void test_t8020_config_count(void)
{
    size_t count = 0;

    check(ntasi_dapf_t8020_config_count(0, &count) == NTASI_DAPF_ERR_EMPTY, "t8020 zero length");
    check(ntasi_dapf_t8020_config_count(24, &count) == NTASI_DAPF_OK, "t8020 one record ok");
    check(count == 1, "t8020 one record count");
    check(ntasi_dapf_t8020_config_count(48, &count) == NTASI_DAPF_OK, "t8020 two records ok");
    check(count == 2, "t8020 two records count");
    check(ntasi_dapf_t8020_config_count(25, &count) == NTASI_DAPF_ERR_LENGTH,
          "t8020 misaligned length (dapf.c:28)");
    check(ntasi_dapf_t8020_config_count(240, NULL) == NTASI_DAPF_ERR_ARGUMENT,
          "t8020 NULL count out param");
}

static void test_t8110_config_count(void)
{
    size_t count = 0;

    check(ntasi_dapf_t8110_config_count(0, &count) == NTASI_DAPF_ERR_EMPTY,
          "t8110 zero length (dapf.c:64)");
    check(ntasi_dapf_t8110_config_count(52, &count) == NTASI_DAPF_OK, "t8110 one record ok");
    check(count == 1, "t8110 one record count");
    check(ntasi_dapf_t8110_config_count(104, &count) == NTASI_DAPF_OK, "t8110 two records ok");
    check(count == 2, "t8110 two records count");
    check(ntasi_dapf_t8110_config_count(53, &count) == NTASI_DAPF_ERR_LENGTH,
          "t8110 misaligned length (dapf.c:69)");
    check(ntasi_dapf_t8110_config_count(520, NULL) == NTASI_DAPF_ERR_ARGUMENT,
          "t8110 NULL count out param");
}

static void test_generation_dispatch(void)
{
    check(ntasi_dapf_generation_from_compatible("dart,t8020") == NTASI_DAPF_GEN_T8020,
          "dispatch t8020 (dapf.c:109)");
    check(ntasi_dapf_generation_from_compatible("dart,t6000") == NTASI_DAPF_GEN_T6000,
          "dispatch t6000 (dapf.c:111)");
    check(ntasi_dapf_generation_from_compatible("dart,t8110") == NTASI_DAPF_GEN_T8110,
          "dispatch t8110 (dapf.c:113)");
    check(ntasi_dapf_generation_from_compatible("dart,t1234") == NTASI_DAPF_GEN_UNKNOWN,
          "dispatch unknown (dapf.c:115-117)");
    check(ntasi_dapf_generation_from_compatible(NULL) == NTASI_DAPF_GEN_UNKNOWN,
          "dispatch NULL fails closed");

    check(ntasi_dapf_generation_uses_t8020_layout(NTASI_DAPF_GEN_T8020), "t8020 uses t8020 layout");
    check(ntasi_dapf_generation_uses_t8020_layout(NTASI_DAPF_GEN_T6000),
          "t6000 uses t8020 layout (dapf.c:111-112)");
    check(!ntasi_dapf_generation_uses_t8020_layout(NTASI_DAPF_GEN_T8110),
          "t8110 does not use t8020 layout");
    check(!ntasi_dapf_generation_uses_t8020_layout(NTASI_DAPF_GEN_UNKNOWN),
          "unknown does not use t8020 layout");
}

static void test_known_entries(void)
{
    check(ntasi_dapf_known_entry_count == 5, "5 known DAPF instances (dapf.c:134-136)");

    check(ntasi_dapf_reg_index_for_path("/arm-io/dart-aop") == 1, "dart-aop reg index");
    check(ntasi_dapf_reg_index_for_path("/arm-io/dart-mtp") == 1, "dart-mtp reg index");
    check(ntasi_dapf_reg_index_for_path("/arm-io/dart-pmp") == 1, "dart-pmp reg index");
    check(ntasi_dapf_reg_index_for_path("/arm-io/dart-isp") == 5, "dart-isp reg index");
    check(ntasi_dapf_reg_index_for_path("/arm-io/dart-isp0") == 5, "dart-isp0 reg index");
    check(ntasi_dapf_reg_index_for_path("/arm-io/dart-unknown") == -1, "unknown path rejected");
    check(ntasi_dapf_reg_index_for_path("") == -1, "empty path rejected");
    check(ntasi_dapf_reg_index_for_path(NULL) == -1, "NULL path rejected");
}

int main(void)
{
    test_register_constants();
    test_struct_layout();
    test_entry_offset();
    test_r0_value();
    test_t8020_config_count();
    test_t8110_config_count();
    test_generation_dispatch();
    test_known_entries();
    printf("apple-dapf: DAPF config contract passed\n");
    return 0;
}
