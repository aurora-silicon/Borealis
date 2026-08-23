/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_buffer_backing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-buffer-backing: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64le(const uint8_t *p)
{
    return get_u32le(p) | ((uint64_t)get_u32le(p + 4) << 32);
}

static void fixture(struct ntasi_agx_g14x_buffer_backing_config *config,
                    struct ntasi_agx_g14x_buffer_backing_buffers *buffers,
                    uint8_t *storage,
                    size_t storage_size)
{
    size_t offset = 0;

    memset(config, 0, sizeof(*config));
    memset(buffers, 0, sizeof(*buffers));
    memset(storage, 0xa5, storage_size);
    config->page_list = UINT64_C(0x140000000);
    config->block_list = UINT64_C(0x140020000);
    config->block_control = UINT64_C(0xffffffa100010000);
    config->counter = UINT64_C(0xffffffa100010080);
    for (uint32_t i = 0; i < 8; i++)
        config->tvb_blocks[i] = UINT64_C(0x100000000) +
                                (uint64_t)i * UINT64_C(0x20000);

#define SET_BLOB(member, required)                                            \
    do {                                                                       \
        buffers->member.data = storage + offset;                              \
        buffers->member.size = (required);                                    \
        offset += (required) + 16u;                                           \
    } while (0)
    SET_BLOB(info, NTASI_AGX_G14X_BUFFER_INFO_SIZE);
    SET_BLOB(page_list, NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE);
    SET_BLOB(block_list, NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE);
    SET_BLOB(block_control, NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE);
    SET_BLOB(counter, NTASI_AGX_G14X_BUFFER_COUNTER_SIZE);
    SET_BLOB(kernel_buffer, NTASI_AGX_G14X_BUFFER_KERNEL_SIZE);
    SET_BLOB(stats, NTASI_AGX_G14X_BUFFER_STATS_SIZE);
#undef SET_BLOB
    check(offset <= storage_size, "fixture storage capacity");
}

static void test_exact_initialization(void)
{
    struct ntasi_agx_g14x_buffer_backing_config config;
    struct ntasi_agx_g14x_buffer_backing_buffers buffers;
    size_t storage_size = 0x30000;
    uint8_t *storage = malloc(storage_size);

    check(storage != NULL, "allocate fixture storage");
    fixture(&config, &buffers, storage, storage_size);
    check(ntasi_agx_g14x_buffer_backing_init(&config, &buffers) ==
              NTASI_AGX_BUFFER_BACKING_OK,
          "initialize persistent Buffer objects");
    check(get_u32le(buffers.block_control.data) == 8 &&
              get_u32le(buffers.block_control.data + 4) == 8 &&
              get_u32le(buffers.block_control.data + 8) == 0,
          "initial TVB block control");
    for (uint32_t i = 0; i < 8; i++) {
        uint32_t page = (uint32_t)(config.tvb_blocks[i] >> 15);

        check(get_u32le(buffers.block_list.data + i * 8u) == page &&
                  get_u32le(buffers.block_list.data + i * 8u + 4u) == 0,
              "block-list even entry and zero companion");
        for (uint32_t j = 0; j < 4; j++) {
            check(get_u32le(buffers.page_list.data +
                            (i * 4u + j) * 4u) == page + j,
                  "page-list expansion for a 128-KiB TVB block");
        }
    }
    check(get_u32le(buffers.page_list.data + 32u * 4u) == 0 &&
              get_u32le(buffers.block_list.data + 8u * 8u) == 0,
          "unused list capacity is zero");
    check(get_u32le(buffers.info.data + 0x0c) == UINT32_MAX &&
              get_u64le(buffers.info.data + 0x20) == config.page_list &&
              get_u32le(buffers.info.data + 0x28) == 0x19b30 &&
              get_u32le(buffers.info.data + 0x2c) == 32 &&
              get_u32le(buffers.info.data + 0x30) == 6579 &&
              get_u32le(buffers.info.data + 0x34) == 8 &&
              get_u32le(buffers.info.data + 0x4c) == 31,
          "BufferInfo identity and page/block counts");
    check(get_u64le(buffers.info.data + 0x3c) == config.block_list &&
              get_u64le(buffers.info.data + 0x44) == config.block_control &&
              get_u32le(buffers.info.data + 0x5c) == 0x20000 &&
              get_u64le(buffers.info.data + 0x68) == config.counter &&
              get_u32le(buffers.info.data + 0x80) == 1 &&
              get_u32le(buffers.info.data + 0x84) == 26316 &&
              get_u32le(buffers.info.data + 0x88) == 8772,
          "packed BufferInfo pointers and source-pinned maxima");
    check(get_u32le(buffers.stats.data + 0x20) == 1 &&
              get_u32le(buffers.stats.data) == 0 &&
              get_u32le(buffers.kernel_buffer.data) == 0,
          "stats reset and zero kernel scratch");
    free(storage);
}

static void test_validation_is_atomic(void)
{
    struct ntasi_agx_g14x_buffer_backing_config config;
    struct ntasi_agx_g14x_buffer_backing_buffers buffers;
    size_t storage_size = 0x30000;
    uint8_t *storage = malloc(storage_size);
    uint8_t before[0xc0];

    check(storage != NULL, "allocate invalid fixture storage");
    fixture(&config, &buffers, storage, storage_size);
    memcpy(before, buffers.info.data, sizeof(before));
    config.tvb_blocks[1] = config.tvb_blocks[0];
    check(ntasi_agx_g14x_buffer_backing_init(&config, &buffers) ==
                  NTASI_AGX_BUFFER_BACKING_ERR_OVERLAP &&
              memcmp(before, buffers.info.data, sizeof(before)) == 0,
          "overlapping TVB block rejection is non-mutating");
    config.tvb_blocks[1] = UINT64_C(0x100020000) + 1u;
    check(ntasi_agx_g14x_buffer_backing_init(&config, &buffers) ==
                  NTASI_AGX_BUFFER_BACKING_ERR_RANGE &&
              memcmp(before, buffers.info.data, sizeof(before)) == 0,
          "misaligned TVB block rejection is non-mutating");
    free(storage);
}

static void test_render_counter_transaction(void)
{
    uint8_t counter[NTASI_AGX_G14X_BUFFER_COUNTER_SIZE];
    struct ntasi_agx_buffer_counter_txn txn;

    memset(counter, 0, sizeof(counter));
    ntasi_agx_buffer_counter_txn_init(&txn);
    check(ntasi_agx_buffer_counter_stage(
              counter, sizeof(counter), 3u, &txn) ==
              NTASI_AGX_BUFFER_BACKING_OK &&
              ntasi_agx_buffer_counter_read(counter) == 3u,
          "multi-render submit advances once per render");
    for (unsigned retry = 0u; retry < 64u; retry++) {
        check(ntasi_agx_buffer_counter_stage(
                  counter, sizeof(counter), 3u, &txn) ==
                  NTASI_AGX_BUFFER_BACKING_OK,
              "publication retry accepts an already-staged transaction");
    }
    check(ntasi_agx_buffer_counter_read(counter) == 3u,
          "publication retries never double-increment");
    check(ntasi_agx_buffer_counter_rollback(
              counter, sizeof(counter), &txn) ==
              NTASI_AGX_BUFFER_BACKING_OK &&
              ntasi_agx_buffer_counter_read(counter) == 0u,
          "invisible rollback restores the exact prior generation");
    check(ntasi_agx_buffer_counter_rollback(NULL, 0u, &txn) ==
              NTASI_AGX_BUFFER_BACKING_OK,
          "rollback before staging is a no-op");

    check(ntasi_agx_buffer_counter_stage(
              counter, sizeof(counter), 2u, &txn) ==
              NTASI_AGX_BUFFER_BACKING_OK &&
              ntasi_agx_buffer_counter_commit(&txn) ==
              NTASI_AGX_BUFFER_BACKING_OK &&
              ntasi_agx_buffer_counter_rollback(
                  counter, sizeof(counter), &txn) ==
              NTASI_AGX_BUFFER_BACKING_ERR_STATE &&
              ntasi_agx_buffer_counter_read(counter) == 2u,
          "irreversible publication can never subtract its generations");

    ntasi_agx_buffer_counter_txn_init(&txn);
    check(ntasi_agx_buffer_counter_read(counter) == 2u &&
              txn.state == NTASI_AGX_BUFFER_COUNTER_EMPTY,
          "no-render submission leaves the counter untouched");

    memset(counter, 0xff, sizeof(uint32_t));
    check(ntasi_agx_buffer_counter_stage(
              counter, sizeof(counter), 1u, &txn) ==
              NTASI_AGX_BUFFER_BACKING_ERR_STATE &&
              ntasi_agx_buffer_counter_read(counter) == UINT32_MAX &&
              txn.state == NTASI_AGX_BUFFER_COUNTER_EMPTY,
          "overflow fails closed before visibility");
    memset(counter, 0, sizeof(counter));
    check(ntasi_agx_buffer_counter_stage(
              counter, sizeof(counter), 1u, &txn) ==
              NTASI_AGX_BUFFER_BACKING_OK &&
              ntasi_agx_buffer_counter_stage(
                  counter, sizeof(counter), 2u, &txn) ==
              NTASI_AGX_BUFFER_BACKING_ERR_STATE &&
              ntasi_agx_buffer_counter_read(counter) == 1u,
          "retry cannot change its claimed render count");
}

int main(void)
{
    test_exact_initialization();
    test_validation_is_atomic();
    test_render_counter_transaction();
    printf("agx-buffer-backing: exact persistent TVB Buffer layout passed\n");
    return 0;
}
