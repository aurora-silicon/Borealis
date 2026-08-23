/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "../AppleNvmePrpCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-nvme-prp: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_inline_prps(void)
{
    struct ntasi_ans_dma_segment segments[] = {
        {UINT64_C(0x100123), 0xedd},
        {UINT64_C(0x101000), 0x2000},
    };
    struct ntasi_ans_prp_mapping mapping;

    check(ntasi_ans_prp_build(segments, 2, 0x800, NULL, 0,
                              &mapping) == 0,
          "unaligned single-page PRP builds");
    check(mapping.prp1 == UINT64_C(0x100123) && mapping.prp2 == 0 &&
              mapping.data_pages == 1 && mapping.list_pages_used == 0,
          "single-page mapping values");
    check(ntasi_ans_prp_build(segments, 2, 0x1800, NULL, 0,
                              &mapping) == 0,
          "two-page direct PRP builds");
    check(mapping.prp1 == UINT64_C(0x100123) &&
              mapping.prp2 == UINT64_C(0x101000) &&
              mapping.data_pages == 2,
          "PRP2 directly names the second data page");
}

static void test_list_and_sg_boundaries(void)
{
    struct ntasi_ans_dma_segment segments[] = {
        {UINT64_C(0x400000), 0x2000},
        {UINT64_C(0x900000), 0x2000},
    };
    uint64_t entries[NTASI_ANS_PRPS_PER_PAGE];
    struct ntasi_ans_prp_list_page page = {
        .entries = entries,
        .dma_address = UINT64_C(0x200000),
    };
    struct ntasi_ans_prp_mapping mapping;

    memset(entries, 0xa5, sizeof(entries));
    check(ntasi_ans_prp_build(segments, 2, 0x4000, &page, 1,
                              &mapping) == 0,
          "page-boundary-discontiguous SG maps");
    check(mapping.prp1 == UINT64_C(0x400000) &&
              mapping.prp2 == UINT64_C(0x200000) &&
              mapping.data_pages == 4 && mapping.list_pages_used == 1,
          "list mapping header");
    check(entries[0] == UINT64_C(0x401000) &&
              entries[1] == UINT64_C(0x900000) &&
              entries[2] == UINT64_C(0x901000) && entries[3] == 0,
          "PRP list follows SG pages and is zero-filled");
}

static void test_chained_lists(void)
{
    const size_t data_pages = 514;
    struct ntasi_ans_dma_segment segment = {
        .address = UINT64_C(0x10000000),
        .length = data_pages * NTASI_ANS_PRP_PAGE_SIZE,
    };
    uint64_t first[NTASI_ANS_PRPS_PER_PAGE];
    uint64_t second[NTASI_ANS_PRPS_PER_PAGE];
    struct ntasi_ans_prp_list_page pages[] = {
        {first, UINT64_C(0x300000)},
        {second, UINT64_C(0x301000)},
    };
    struct ntasi_ans_prp_mapping mapping;

    check(ntasi_ans_prp_list_pages_required(segment.address,
                                             segment.length) == 2,
          "514 data pages require two PRP-list pages");
    check(ntasi_ans_prp_build(&segment, 1, segment.length, pages, 2,
                              &mapping) == 0,
          "chained PRP lists build");
    check(mapping.list_pages_used == 2 &&
              mapping.prp2 == pages[0].dma_address,
          "mapping points at first list page");
    check(first[0] == UINT64_C(0x10001000) &&
              first[510] == UINT64_C(0x101ff000) &&
              first[511] == pages[1].dma_address,
          "first list holds 511 data pages then chain pointer");
    check(second[0] == UINT64_C(0x10200000) &&
              second[1] == UINT64_C(0x10201000) &&
              second[2] == 0,
          "second list holds remaining data pages");
}

static void test_rejections(void)
{
    struct ntasi_ans_dma_segment short_segment = {
        UINT64_C(0x100000), 0x1000,
    };
    struct ntasi_ans_dma_segment midpage_gap[] = {
        {UINT64_C(0x200000), 0x800},
        {UINT64_C(0x300000), 0x800},
    };
    struct ntasi_ans_dma_segment late_gap[] = {
        {UINT64_C(0x500000), 0x1800},
        {UINT64_C(0x600000), 0x800},
    };
    uint64_t entries[NTASI_ANS_PRPS_PER_PAGE];
    struct ntasi_ans_prp_list_page page = {
        entries, UINT64_C(0x400000),
    };
    struct ntasi_ans_prp_mapping mapping;

    check(ntasi_ans_prp_build(&short_segment, 1, 0x2000, NULL, 0,
                              &mapping) == NTASI_ANS_PRP_ERR_RANGE,
          "short SG list rejected");
    check(ntasi_ans_prp_build(midpage_gap, 2, 0x1000, NULL, 0,
                              &mapping) == NTASI_ANS_PRP_ERR_LAYOUT,
          "mid-page DMA discontinuity rejected");
    memset(&mapping, 0xa5, sizeof(mapping));
    check(ntasi_ans_prp_build(late_gap, 2, 0x2000, NULL, 0,
                              &mapping) == NTASI_ANS_PRP_ERR_LAYOUT,
          "late DMA discontinuity rejected");
    check(mapping.prp1 == 0 && mapping.prp2 == 0 &&
              mapping.data_pages == 0 && mapping.list_pages_used == 0,
          "failed build publishes no partial PRP mapping");
    check(ntasi_ans_prp_build(&short_segment, 1, 0x3000, NULL, 0,
                              &mapping) == NTASI_ANS_PRP_ERR_LIST_SPACE,
          "missing PRP list storage rejected before publication");
    page.dma_address++;
    short_segment.length = 0x3000;
    check(ntasi_ans_prp_build(&short_segment, 1, 0x3000, &page, 1,
                              &mapping) == NTASI_ANS_PRP_ERR_LIST_SPACE,
          "unaligned PRP-list DMA address rejected");
}

int main(void)
{
    test_inline_prps();
    test_list_and_sg_boundaries();
    test_chained_lists();
    test_rejections();
    puts("apple-nvme-prp: SG/direct/chained PRP mapping passed");
    return 0;
}
