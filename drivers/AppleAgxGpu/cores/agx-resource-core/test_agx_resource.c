/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_resource.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-resource: FAIL: %s\n", what);
        exit(1);
    }
}

static void valid_ranges(struct ntasi_agx_resource_range *ranges)
{
    ranges[NTASI_AGX_RESOURCE_ASC] = (struct ntasi_agx_resource_range){
        NTASI_AGX_T6020_ASC_BASE, NTASI_AGX_T6020_ASC_SIZE};
    ranges[NTASI_AGX_RESOURCE_SGX] = (struct ntasi_agx_resource_range){
        NTASI_AGX_T6020_SGX_BASE, NTASI_AGX_T6020_SGX_SIZE};
    ranges[NTASI_AGX_RESOURCE_TTBS] = (struct ntasi_agx_resource_range){
        UINT64_C(0x800000000), UINT64_C(0x4000)};
    ranges[NTASI_AGX_RESOURCE_PAGETABLES] =
        (struct ntasi_agx_resource_range){
            UINT64_C(0x800004000), UINT64_C(0x8000)};
    ranges[NTASI_AGX_RESOURCE_HANDOFF] = (struct ntasi_agx_resource_range){
        UINT64_C(0x80000c000), UINT64_C(0x4000)};
    ranges[NTASI_AGX_RESOURCE_HWDATA_A] =
        (struct ntasi_agx_resource_range){
            UINT64_C(0x800010000),
            NTASI_AGX_T6020_HWDATA_A_RESERVATION_SIZE};
    ranges[NTASI_AGX_RESOURCE_HWDATA_B] =
        (struct ntasi_agx_resource_range){
            UINT64_C(0x800018000),
            NTASI_AGX_T6020_HWDATA_B_RESERVATION_SIZE};
    ranges[NTASI_AGX_RESOURCE_GLOBALS] =
        (struct ntasi_agx_resource_range){
            UINT64_C(0x80001c000),
            NTASI_AGX_T6020_GLOBALS_RESERVATION_SIZE};
}

int main(void)
{
    struct ntasi_agx_resource_range ranges[NTASI_AGX_RESOURCE_COUNT];

    valid_ranges(ranges);
    check(ntasi_agx_t6020_resources_validate(
              ranges, NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_OK,
          "shipped fixed topology plus dynamic carveouts accepted");
    check(ntasi_agx_t6020_resources_validate(NULL,
              NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_ERR_ARGUMENT,
          "null resource vector rejected");
    check(ntasi_agx_t6020_resources_validate(ranges,
              NTASI_AGX_RESOURCE_COUNT - 1u) == NTASI_AGX_RESOURCE_ERR_COUNT,
          "missing resource rejected");

    valid_ranges(ranges);
    ranges[NTASI_AGX_RESOURCE_ASC].start += NTASI_AGX_RESOURCE_PAGE_SIZE;
    check(ntasi_agx_t6020_resources_validate(
              ranges, NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_ERR_FIXED,
          "unexpected fixed ASC aperture rejected");
    valid_ranges(ranges);
    ranges[NTASI_AGX_RESOURCE_TTBS].start++;
    check(ntasi_agx_t6020_resources_validate(
              ranges, NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_ERR_ALIGN,
          "unaligned dynamic carveout rejected");
    valid_ranges(ranges);
    ranges[NTASI_AGX_RESOURCE_HANDOFF].length = UINT64_C(0x1000);
    check(ntasi_agx_t6020_resources_validate(
              ranges, NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_ERR_SIZE,
          "undersized handoff carveout rejected");
    valid_ranges(ranges);
    ranges[NTASI_AGX_RESOURCE_HANDOFF].start =
        ranges[NTASI_AGX_RESOURCE_PAGETABLES].start;
    check(ntasi_agx_t6020_resources_validate(
              ranges, NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_ERR_OVERLAP,
          "overlapping dynamic carveouts rejected");
    valid_ranges(ranges);
    ranges[NTASI_AGX_RESOURCE_HWDATA_A].length = UINT64_C(0x4000);
    check(ntasi_agx_t6020_resources_validate(
              ranges, NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_ERR_SIZE,
          "short HwDataA calibration reservation rejected");
    valid_ranges(ranges);
    ranges[NTASI_AGX_RESOURCE_GLOBALS].length = UINT64_C(0x1c000);
    check(ntasi_agx_t6020_resources_validate(
              ranges, NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_ERR_SIZE,
          "oversized Globals calibration reservation rejected");
    valid_ranges(ranges);
    ranges[NTASI_AGX_RESOURCE_HANDOFF].start = UINT64_MAX - UINT64_C(0x3fff);
    check(ntasi_agx_t6020_resources_validate(
              ranges, NTASI_AGX_RESOURCE_COUNT) == NTASI_AGX_RESOURCE_ERR_OVERFLOW,
          "wrapping carveout rejected");

    check(NTASI_AGX_T6020_MAILBOX_OFFSET + NTASI_AGX_T6020_MAILBOX_SIZE <=
              NTASI_AGX_T6020_ASC_SIZE,
          "mailbox subrange lies inside fixed ASC aperture");
    check(NTASI_AGX_T6020_PMGR_OFFSET + NTASI_AGX_T6020_PMGR_SIZE <=
              NTASI_AGX_T6020_SGX_SIZE,
          "PMGR subrange lies inside fixed SGX aperture");
    check(NTASI_AGX_T6020_PMGR_GPX_PS_OFFSET + sizeof(uint32_t) <=
              NTASI_AGX_T6020_PMGR_SIZE &&
              NTASI_AGX_T6020_PMGR_AFR_PS_OFFSET + sizeof(uint32_t) <=
              NTASI_AGX_T6020_PMGR_SIZE &&
              NTASI_AGX_T6020_PMGR_GFX_PS_OFFSET + sizeof(uint32_t) <=
              NTASI_AGX_T6020_PMGR_SIZE,
          "GPX/AFR/GFX PS registers lie inside PMGR subrange");
    check(NTASI_AGX_T6020_RECV_NOT_EMPTY_AIC_LINE == 1146u,
          "T6020 recv-not-empty line is pinned separately from GPU IRQs");
    puts("agx-resource: fixed topology and dynamic carveout contract passed");
    return 0;
}
