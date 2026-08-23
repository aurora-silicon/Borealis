/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_buffer_growth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-buffer-growth: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct fixture {
    uint8_t info[NTASI_AGX_G14X_BUFFER_INFO_SIZE];
    uint8_t page_list[NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE];
    uint8_t block_list[NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE];
    uint8_t control[NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE];
    struct ntasi_agx_buffer_growth_buffers buffers;
};

static void fixture_init(struct fixture *f)
{
    memset(f, 0, sizeof(*f));
    f->buffers.info.data = f->info;
    f->buffers.info.size = sizeof(f->info);
    f->buffers.page_list.data = f->page_list;
    f->buffers.page_list.size = sizeof(f->page_list);
    f->buffers.block_list.data = f->block_list;
    f->buffers.block_list.size = sizeof(f->block_list);
    f->buffers.block_control.data = f->control;
    f->buffers.block_control.size = sizeof(f->control);
}

static void test_growth_idle(void)
{
    struct ntasi_agx_buffer_growth_state state;
    struct ntasi_agx_buffer_growth_plan plan;
    struct fixture f;
    uint64_t dva = UINT64_C(0x280000000);

    fixture_init(&f);
    check(ntasi_agx_buffer_growth_init(&state, 8) ==
              NTASI_AGX_BUFFER_GROWTH_OK,
          "initialize growth state");
    check(ntasi_agx_buffer_growth_prepare(&state, 16, &plan) ==
              NTASI_AGX_BUFFER_GROWTH_OK &&
              plan.add_blocks == 8 &&
              plan.allocation_size == UINT64_C(0x100000),
          "prepare exact minimum growth");
    check(ntasi_agx_buffer_growth_write_lists(
              &state, &plan, dva, &f.buffers) ==
              NTASI_AGX_BUFFER_GROWTH_OK,
          "append block and page lists");
    for (uint32_t block = 8; block < 16; block++) {
        uint32_t page = (uint32_t)((dva + (block - 8u) * UINT64_C(0x20000)) >> 15);

        check(get_u32le(f.block_list + block * 8u) == page,
              "block list page number");
        check(get_u32le(f.block_list + block * 8u + 4u) == 0,
              "block list second word remains zero");
        for (uint32_t j = 0; j < 4; j++)
            check(get_u32le(f.page_list + (block * 4u + j) * 4u) ==
                      page + j,
                  "page list sequence");
    }
    check(ntasi_agx_buffer_growth_write_counters(
              &state, &plan, &f.buffers, true) ==
              NTASI_AGX_BUFFER_GROWTH_OK,
          "publish idle counters");
    check(get_u32le(f.control) == 16 &&
              get_u32le(f.control + 4) == 16 &&
              get_u32le(f.info + NTASI_AGX_G14X_BUFFER_INFO_PAGE_COUNT) == 64 &&
              get_u32le(f.info + NTASI_AGX_G14X_BUFFER_INFO_BLOCK_COUNT) == 16 &&
              get_u32le(f.info +
                        NTASI_AGX_G14X_BUFFER_INFO_LAST_PAGE) == 63,
          "idle BufferInfo and BlockControl values");
    check(ntasi_agx_buffer_growth_publish(&state, &plan) ==
              NTASI_AGX_BUFFER_GROWTH_OK &&
              state.current_blocks == 16 && !state.prepared,
          "commit growth state");
    check(ntasi_agx_buffer_growth_prepare(&state, 12, &plan) ==
              NTASI_AGX_BUFFER_GROWTH_UNCHANGED &&
              plan.current_blocks == 16 && plan.target_blocks == 16,
          "already sufficient is a no-op");
}

static void test_active_scene_and_abort(void)
{
    struct ntasi_agx_buffer_growth_state state;
    struct ntasi_agx_buffer_growth_plan plan;
    struct fixture f;

    fixture_init(&f);
    memset(f.info, 0xa5, sizeof(f.info));
    check(ntasi_agx_buffer_growth_init(&state, 8) == 0 &&
              ntasi_agx_buffer_growth_prepare(&state, 10, &plan) == 0 &&
              ntasi_agx_buffer_growth_write_lists(
                  &state, &plan, UINT64_C(0x300000000), &f.buffers) == 0 &&
              ntasi_agx_buffer_growth_write_counters(
                  &state, &plan, &f.buffers, false) == 0,
          "active-scene growth phases");
    check(get_u32le(f.control) == 10 && get_u32le(f.control + 4) == 10,
          "active-scene control grows");
    for (size_t i = 0; i < sizeof(f.info); i++)
        check(f.info[i] == 0xa5, "active-scene BufferInfo stays untouched");
    check(ntasi_agx_buffer_growth_publish(&state, &plan) == 0 &&
              state.current_blocks == 10 && !state.prepared,
          "publish active-scene growth");
    check(ntasi_agx_buffer_growth_prepare(&state, 12, &plan) == 0 &&
              ntasi_agx_buffer_growth_abort(&state, &plan) == 0 &&
              state.current_blocks == 10 && !state.prepared,
          "pre-write abort preserves committed count");
    check(ntasi_agx_buffer_growth_prepare(&state, 11, &plan) == 0 &&
              ntasi_agx_buffer_growth_write_lists(
                  &state, &plan, UINT64_C(0x400000000), &f.buffers) == 0 &&
              ntasi_agx_buffer_growth_abort(&state, &plan) ==
                  NTASI_AGX_BUFFER_GROWTH_ERR_STATE &&
              ntasi_agx_buffer_growth_fail(&state, &plan) == 0 &&
              state.faulted && !state.prepared,
          "post-list failure poisons instead of rolling back bytes");
    check(ntasi_agx_buffer_growth_prepare(&state, 12, &plan) ==
              NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT,
          "faulted growth state cannot be reused");
}

static void test_fail_closed(void)
{
    struct ntasi_agx_buffer_growth_state state;
    struct ntasi_agx_buffer_growth_plan plan;
    struct fixture f;
    uint8_t page_before[sizeof(f.page_list)];
    uint8_t block_before[sizeof(f.block_list)];

    fixture_init(&f);
    check(ntasi_agx_buffer_growth_init(&state, 8) == 0 &&
              ntasi_agx_buffer_growth_prepare(&state, 9, &plan) == 0,
          "prepare fail-closed fixture");
    f.page_list[8u * 4u * 4u + 8u] = 1;
    memcpy(page_before, f.page_list, sizeof(page_before));
    memcpy(block_before, f.block_list, sizeof(block_before));
    check(ntasi_agx_buffer_growth_write_lists(
              &state, &plan, UINT64_C(0x400000000), &f.buffers) ==
              NTASI_AGX_BUFFER_GROWTH_ERR_DIRTY,
          "dirty tail rejected");
    check(memcmp(page_before, f.page_list, sizeof(page_before)) == 0 &&
              memcmp(block_before, f.block_list, sizeof(block_before)) == 0,
          "dirty-tail failure is byte-atomic");
    check(ntasi_agx_buffer_growth_write_lists(
              &state, &plan, UINT64_C(0x400000001), &f.buffers) ==
              NTASI_AGX_BUFFER_GROWTH_ERR_RANGE,
          "misaligned growth DVA rejected");
    check(ntasi_agx_buffer_growth_abort(&state, &plan) == 0,
          "abort rejected growth");
    check(ntasi_agx_buffer_growth_prepare(
              &state, (uint32_t)NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS + 1u,
              &plan) == NTASI_AGX_BUFFER_GROWTH_ERR_ARGUMENT,
          "source maximum enforced");
}

int main(void)
{
    test_growth_idle();
    test_active_scene_and_abort();
    test_fail_closed();
    printf("agx-buffer-growth: transactional TVB append contract passed\n");
    return 0;
}
