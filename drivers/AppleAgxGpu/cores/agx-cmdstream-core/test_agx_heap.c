/* SPDX-License-Identifier: MIT */
#include "agx_heap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-heap: FAIL: %s\n", what);
        exit(1);
    }
}

static struct ntasi_agx_heap_config standard_config(bool keep_garbage)
{
    struct ntasi_agx_heap_config config;

    memset(&config, 0, sizeof(config));
    config.base = UINT64_C(0xffffffa600000000);
    config.end = UINT64_C(0xffffffa600100000);
    config.page_size = 0x4000;
    config.min_alignment = 0x80;
    config.block_size = 0x8000;
    config.cpu_mapped = true;
    config.keep_garbage = keep_garbage;
    return config;
}

static void test_growth_alignment_and_reuse(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation b;
    struct ntasi_agx_heap_allocation c;
    struct ntasi_agx_heap_token aborts[1];

    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "initialize GPU-RO heap");
    check(ntasi_agx_heap_reserve(&heap, 0x81, 0, &a) == NTASI_AGX_HEAP_OK,
          "reserve first minimum-aligned object");
    check(a.dva == config.base && a.size == 0x100 && a.real_size == 0x81 &&
              a.block == 0 && heap.block_count == 1 &&
              heap.blocks[0].size == 0x8000 &&
              heap.top == config.base + 0xc000,
          "first object grows one mapped block plus CPU guard page");
    check(ntasi_agx_heap_reserve(&heap, 0x400, 0x1000, &b) ==
              NTASI_AGX_HEAP_OK && b.dva == config.base + 0x1000 &&
              b.size == 0x1000 && b.block == 0,
          "larger alignment stays within one CPU-mapped backing block");

    aborts[0] = a.token;
    check(ntasi_agx_heap_abort_many(&heap, aborts, 1) == NTASI_AGX_HEAP_OK,
          "abort unpublished first object");
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &c) == NTASI_AGX_HEAP_OK &&
              c.dva == config.base,
          "best-fit allocator immediately reuses unpublished rollback gap");
    check(heap.allocated_bytes == b.real_size + c.real_size &&
              heap.active_count == 2 && heap.quarantine_count == 0,
          "active byte/count accounting excludes aborted object");
}

static void test_reserve_scan_census(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation first;
    struct ntasi_agx_heap_allocation second;

    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "initialize heap scan census");
    check(!heap.reserve_census && heap.reserve_calls == 0 &&
              heap.reserve_node_scans == 0 && heap.reserve_gap_scans == 0 &&
              heap.reserve_free_slot_scans == 0,
          "heap scan census defaults to disabled and empty");
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &first) ==
              NTASI_AGX_HEAP_OK && heap.reserve_calls == 0 &&
              heap.reserve_node_scans == 0 && heap.reserve_gap_scans == 0 &&
              heap.reserve_free_slot_scans == 0,
          "disabled heap scan census does not mutate telemetry");
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "reset heap before enabling scan census");
    heap.reserve_census = true;
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &first) ==
              NTASI_AGX_HEAP_OK,
          "first scan-census reservation grows an empty heap");
    check(heap.reserve_calls == 1 &&
              heap.reserve_free_slot_scans == 1 &&
              heap.reserve_gap_scans == 0 &&
              heap.reserve_node_scans == 0,
          "empty heap records one free-slot probe and no gap walk");
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &second) ==
              NTASI_AGX_HEAP_OK,
          "second scan-census reservation reuses the mapped block");
    check(heap.reserve_calls == 2 &&
              heap.reserve_free_slot_scans == 3 &&
              heap.reserve_gap_scans == 2 &&
              heap.reserve_node_scans ==
                  2u * NTASI_AGX_HEAP_MAX_NODES,
          "occupied prefix reports exact free-slot, gap and node scans");

    config.cpu_mapped = false;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "initialize contiguous GPU heap scan census");
    heap.reserve_census = true;
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &first) ==
              NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x80, 0, &second) ==
              NTASI_AGX_HEAP_OK && heap.reserve_calls == 2 &&
              heap.reserve_free_slot_scans == 3 &&
              heap.reserve_gap_scans == 3 &&
              heap.reserve_node_scans ==
                  3u * NTASI_AGX_HEAP_MAX_NODES,
          "contiguous GPU heap reports exact whole-range scans");
}

static void test_atomic_publish_and_abort(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation b;
    struct ntasi_agx_heap_token tokens[2];
    struct ntasi_agx_heap_token bad;
    enum ntasi_agx_heap_node_state state;

    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0, &a) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0, &b) ==
                  NTASI_AGX_HEAP_OK,
          "reserve atomic token fixture");
    tokens[0] = a.token;
    bad = b.token;
    bad.generation++;
    tokens[1] = bad;
    check(ntasi_agx_heap_publish_many(&heap, tokens, 2) ==
              NTASI_AGX_HEAP_ERR_STALE,
          "stale later publish token rejected");
    check(ntasi_agx_heap_lookup(&heap, a.token, NULL, &state) ==
                  NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_RESERVED,
          "failed publish preflight leaves earlier token unpublished");

    tokens[1] = b.token;
    check(ntasi_agx_heap_publish_many(&heap, tokens, 2) == NTASI_AGX_HEAP_OK,
          "publish complete reservation set");
    check(ntasi_agx_heap_abort_many(&heap, tokens, 2) ==
              NTASI_AGX_HEAP_ERR_STATE,
          "published objects cannot take unpublished rollback path");
    check(ntasi_agx_heap_retire(&heap, a.token) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_retire(&heap, b.token) == NTASI_AGX_HEAP_OK &&
              heap.active_count == 0 && heap.allocated_bytes == 0,
          "non-quarantined heap retires published objects immediately");
    check(ntasi_agx_heap_lookup(&heap, a.token, NULL, NULL) ==
              NTASI_AGX_HEAP_ERR_STALE,
          "generation rejects a token after retirement");
}

static void test_quarantine_and_collection(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(true);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation blocked;
    struct ntasi_agx_heap_allocation reused;

    config.end = config.base + 0x8000; /* one 0x4000 block + one guard */
    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x4000, 0, &a) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_publish_many(&heap, &a.token, 1) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_retire(&heap, a.token) == NTASI_AGX_HEAP_OK,
          "retire firmware-visible object into cache quarantine");
    check(heap.active_count == 0 && heap.quarantine_count == 1 &&
              heap.allocated_bytes == 0x4000 &&
              heap.quarantined_bytes == 0x4000,
          "quarantined object retains allocation accounting");
    memset(&blocked, 0xa5, sizeof(blocked));
    check(ntasi_agx_heap_reserve(&heap, 0x4000, 0, &blocked) ==
              NTASI_AGX_HEAP_ERR_CAPACITY,
          "quarantined address cannot be reused before firmware flush");
    check(((const uint8_t *)&blocked)[0] == 0xa5 &&
              ((const uint8_t *)&blocked)[sizeof(blocked) - 1] == 0xa5,
          "failed reserve leaves caller output untouched");
    check(ntasi_agx_heap_collect_garbage(&heap, 1) == 1 &&
              heap.quarantine_count == 0 && heap.allocated_bytes == 0,
          "cache flush collection releases oldest quarantined object");
    check(ntasi_agx_heap_reserve(&heap, 0x4000, 0, &reused) ==
                  NTASI_AGX_HEAP_OK &&
              reused.dva == config.base &&
              reused.token.generation != a.token.generation,
          "collected DVA is generation-safely reusable");
}

static void test_block_boundaries(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation b;

    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x3f80, 0x80, &a) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0x80, &b) ==
                  NTASI_AGX_HEAP_OK,
          "grow second backing block when object cannot straddle CPU maps");
    check(a.block == 0 && b.block == 1 &&
              heap.blocks[1].dva == config.base + 0x8000 &&
              b.dva == config.base + 0x8000 &&
              heap.top == config.base + 0x10000,
          "guard page separates CPU-mapped backing blocks");
}

static void test_gpu_only_block_straddling(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation a;
    struct ntasi_agx_heap_allocation b;

    config.cpu_mapped = false;
    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x3f80, 0x80, &a) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0x80, &b) ==
                  NTASI_AGX_HEAP_OK,
          "reserve across contiguous GPU-only backing blocks");
    check(a.block == 0 && b.block == 0 &&
              b.dva == config.base + 0x3f80 && heap.block_count == 2 &&
              heap.blocks[1].dva == config.base + 0x4000 &&
              heap.top == config.base + 0x8000,
          "GPU-only heap has no artificial backing-boundary hole");
}

static void test_checkpoint_growth_rollback(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_checkpoint checkpoint;
    struct ntasi_agx_heap_allocation seed;
    struct ntasi_agx_heap_allocation gap;
    struct ntasi_agx_heap_allocation growth;
    struct ntasi_agx_heap_token tokens[2];
    uint64_t checkpoint_bytes;
    uint32_t checkpoint_active;

    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0, &seed) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_abort_many(&heap, &seed.token, 1) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_checkpoint(&heap, &checkpoint) ==
                  NTASI_AGX_HEAP_OK,
          "establish backing rollback checkpoint");
    checkpoint_bytes = heap.allocated_bytes;
    checkpoint_active = heap.active_count;
    check(ntasi_agx_heap_reserve(&heap, 0x80, 0, &gap) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x4000, 0, &growth) ==
                  NTASI_AGX_HEAP_OK &&
              heap.block_count == checkpoint.block_count + 1,
          "transaction consumes an old gap and appends a backing block");
    tokens[0] = gap.token;
    tokens[1] = growth.token;
    check(ntasi_agx_heap_rollback_to_checkpoint(&heap, &checkpoint, tokens,
                                                 1) ==
                  NTASI_AGX_HEAP_ERR_STATE &&
              heap.block_count == checkpoint.block_count + 1,
          "incomplete rollback token set is rejected without truncation");
    check(ntasi_agx_heap_rollback_to_checkpoint(&heap, &checkpoint, tokens,
                                                 2) ==
                  NTASI_AGX_HEAP_OK &&
              heap.block_count == checkpoint.block_count &&
              heap.top == checkpoint.top &&
              heap.allocated_bytes == checkpoint_bytes &&
              heap.active_count == checkpoint_active &&
              heap.blocks[checkpoint.block_count].dva == 0,
          "backing failure rolls reservations and heap growth back exactly");
    check(ntasi_agx_heap_lookup(&heap, gap.token, NULL, NULL) ==
                  NTASI_AGX_HEAP_ERR_STALE &&
              ntasi_agx_heap_lookup(&heap, growth.token, NULL, NULL) ==
                  NTASI_AGX_HEAP_ERR_STALE,
          "rolled-back transaction tokens are generation-stale");
}

static void test_checkpoint_rejects_published_transaction(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_checkpoint checkpoint;
    struct ntasi_agx_heap_allocation allocation;

    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_checkpoint(&heap, &checkpoint) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_reserve(&heap, 0x100, 0, &allocation) ==
                  NTASI_AGX_HEAP_OK &&
              ntasi_agx_heap_publish_many(&heap, &allocation.token, 1) ==
                  NTASI_AGX_HEAP_OK,
          "publish post-checkpoint fixture");
    check(ntasi_agx_heap_rollback_to_checkpoint(
              &heap, &checkpoint, &allocation.token, 1) ==
              NTASI_AGX_HEAP_ERR_ARGUMENT,
          "published transaction cannot use backing-failure rollback");
}

static void test_large_minimum_alignment_guard(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation allocation;

    config.min_alignment = 0x8000;
    config.block_size = 0x4000;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK &&
              heap.config.block_size == 0x8000 &&
              ntasi_agx_heap_reserve(&heap, 1, 0, &allocation) ==
                  NTASI_AGX_HEAP_OK &&
              allocation.size == 0x8000 &&
              heap.top == config.base + 0x10000,
          "CPU guard and block size honor minimum alignment above page size");
}

static void test_argument_guards(void)
{
    struct ntasi_agx_heap heap;
    struct ntasi_agx_heap_config config = standard_config(false);
    struct ntasi_agx_heap_allocation allocation;

    config.min_alignment = 0x81;
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_ERR_ARGUMENT,
          "non-power-of-two minimum alignment rejected");
    config = standard_config(false);
    check(ntasi_agx_heap_init(&heap, &config) == NTASI_AGX_HEAP_OK,
          "restore valid heap");
    check(ntasi_agx_heap_reserve(&heap, 0, 0, &allocation) ==
              NTASI_AGX_HEAP_ERR_ARGUMENT,
          "zero-sized allocation rejected");
    check(ntasi_agx_heap_reserve(&heap, 0x100, 3, &allocation) ==
              NTASI_AGX_HEAP_ERR_ARGUMENT,
          "non-power-of-two requested alignment rejected");
}

int main(void)
{
    test_growth_alignment_and_reuse();
    test_reserve_scan_census();
    test_atomic_publish_and_abort();
    test_quarantine_and_collection();
    test_block_boundaries();
    test_gpu_only_block_straddling();
    test_checkpoint_growth_rollback();
    test_checkpoint_rejects_published_transaction();
    test_large_minimum_alignment_guard();
    test_argument_guards();
    printf("agx-heap: transactional growth/quarantine/generation contract passed\n");
    return 0;
}
