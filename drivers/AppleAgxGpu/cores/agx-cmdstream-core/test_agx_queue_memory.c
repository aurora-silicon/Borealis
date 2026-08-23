/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_queue_memory.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-queue-memory: FAIL: %s\n", what);
        exit(1);
    }
}

static const struct ntasi_agx_queue_global_memory_spec *find_global(
    const struct ntasi_agx_queue_memory_plan *plan,
    uint16_t role,
    uint8_t pipe)
{
    uint32_t i;

    for (i = 0; i < plan->global_count; i++) {
        if (plan->global[i].role == role && plan->global[i].pipe == pipe)
            return &plan->global[i];
    }
    return NULL;
}

static void test_exact_plan(void)
{
    struct ntasi_agx_queue_memory_plan plan;
    const struct ntasi_agx_queue_global_memory_spec *spec;
    uint32_t i;

    check(ntasi_agx_queue_memory_plan_build(&plan) ==
                  NTASI_AGX_QUEUE_MEMORY_OK &&
              plan.global_count == 21 && plan.vm_count == 10 &&
              plan.initial_tvb_blocks == 8 && plan.max_tvb_blocks == 6579,
          "exact persistent object counts and TVB bounds");
    check(NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE == 0x19b30 &&
              NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE == 0xcd98,
          "exact u32 page/block list extents");
    check(plan.global[0].role == NTASI_AGX_QUEUE_MEMORY_NOTIFIER_LIST &&
              plan.global[0].heap_class == NTASI_AGX_HEAP_SHARED &&
              plan.global[1].role == NTASI_AGX_QUEUE_MEMORY_THRESHOLD &&
              plan.global[2].role == NTASI_AGX_QUEUE_MEMORY_NOTIFIER &&
              plan.global[2].heap_class == NTASI_AGX_HEAP_PRIVATE,
          "Queue notifier allocation order and classes");
    check(plan.vm[0].role == NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST &&
              plan.vm[0].heap_class == NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE &&
              plan.vm[0].size == 0x19b30 &&
              plan.vm[1].role == NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST &&
              plan.vm[1].heap_class == NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE &&
              plan.vm[1].size == 0xcd98,
          "Buffer index arrays use the cached GPU/FW-private VM heap");
    for (i = 0; i < 8; i++) {
        check(plan.vm[2 + i].role == NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK &&
                  plan.vm[2 + i].heap_class ==
                      NTASI_AGX_VM_HEAP_GPU_SHARED &&
                  plan.vm[2 + i].size == 0x20000 &&
                  plan.vm[2 + i].instance == i,
              "eight ordered uncached initial TVB blocks");
    }
    spec = find_global(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO, UINT8_MAX);
    check(spec != NULL && spec->heap_class == NTASI_AGX_HEAP_PRIVATE &&
              spec->size == 0xc0,
          "BufferInfo is private and exact-sized");
    spec = find_global(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS, UINT8_MAX);
    check(spec != NULL && spec->heap_class == NTASI_AGX_HEAP_SHARED &&
              spec->size == 0x40,
          "Buffer stats are firmware shared");
    for (i = 0; i < NTASI_AGX_G14X_PIPE_COUNT; i++) {
        spec = find_global(&plan, NTASI_AGX_QUEUE_MEMORY_PIPE_GPU_BUFFER,
                           (uint8_t)i);
        check(spec != NULL && spec->heap_class == NTASI_AGX_HEAP_PRIVATE &&
                  spec->size == 0x2c18,
              "pipe GPU scratch is private");
        spec = find_global(&plan, NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE,
                           (uint8_t)i);
        check(spec != NULL && spec->heap_class == NTASI_AGX_HEAP_SHARED &&
                  spec->size == 0x70,
              "pipe RingState is shared including host free pointer");
        spec = find_global(&plan, NTASI_AGX_QUEUE_MEMORY_PIPE_RING,
                           (uint8_t)i);
        check(spec != NULL && spec->heap_class == NTASI_AGX_HEAP_SHARED &&
                  spec->size == 0x2800,
              "pipe ring has 0x500 u64 entries");
        spec = find_global(&plan, NTASI_AGX_QUEUE_MEMORY_PIPE_INFO,
                           (uint8_t)i);
        check(spec != NULL && spec->heap_class == NTASI_AGX_HEAP_PRIVATE &&
                  spec->size == 0xb0,
              "production QueueInfo is private");
    }
}

static void test_argument_failure_is_atomic(void)
{
    struct ntasi_agx_queue_memory_plan before;
    struct ntasi_agx_queue_memory_plan after;

    memset(&before, 0xa5, sizeof(before));
    after = before;
    check(ntasi_agx_queue_memory_plan_build(NULL) ==
                  NTASI_AGX_QUEUE_MEMORY_ERR_ARGUMENT &&
              memcmp(&before, &after, sizeof(before)) == 0,
          "null-output failure has no side effect");
}

int main(void)
{
    test_exact_plan();
    test_argument_failure_is_atomic();
    printf("agx-queue-memory: exact persistent Queue/Buffer plan passed\n");
    return 0;
}
