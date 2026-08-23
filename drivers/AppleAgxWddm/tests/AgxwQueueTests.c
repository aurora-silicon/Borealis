/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_queue.h"
#include "agx_queue.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static unsigned failures;

static void check(int condition, const char *message)
{
    checks++;
    if (!condition) {
        failures++;
        fprintf(stderr, "FAIL: %s\n", message);
    }
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get_u64le(const uint8_t *p)
{
    return get_u32le(p) | (uint64_t)get_u32le(p + 4) << 32;
}

static void fill_views(const struct agxw_queue_object_spec *specs,
                       struct agxw_queue_object_view *views, uint32_t count,
                       uint64_t base)
{
    uint32_t index;

    for (index = 0; index < count; index++) {
        views[index].cpu = (uint8_t *)malloc((size_t)specs[index].size);
        check(views[index].cpu != NULL, "test allocation succeeds");
        if (views[index].cpu != NULL)
            memset(views[index].cpu, 0xa5, (size_t)specs[index].size);
        views[index].dva = base + (uint64_t)index * UINT64_C(0x10000);
        views[index].size = (size_t)specs[index].size;
        views[index].role = specs[index].role;
        views[index].heap_class = specs[index].heap_class;
        views[index].pipe = specs[index].pipe;
    }
}

static void free_views(struct agxw_queue_object_view *views, uint32_t count)
{
    uint32_t index;

    for (index = 0; index < count; index++)
        free(views[index].cpu);
}

static void fill_vm_views(
    const struct agxw_queue_vm_object_spec *specs,
    struct agxw_queue_vm_object_view *views, uint32_t count, uint64_t base)
{
    uint32_t index;

    for (index = 0; index < count; index++) {
        views[index].cpu = (uint8_t *)malloc((size_t)specs[index].size);
        check(views[index].cpu != NULL, "per-VM test allocation succeeds");
        if (views[index].cpu != NULL)
            memset(views[index].cpu, 0xa5, (size_t)specs[index].size);
        views[index].dva = base + (uint64_t)index * UINT64_C(0x40000);
        views[index].size = (size_t)specs[index].size;
        views[index].role = specs[index].role;
        views[index].heap_class = specs[index].heap_class;
        views[index].instance = specs[index].instance;
    }
}

static void free_vm_views(struct agxw_queue_vm_object_view *views,
                          uint32_t count)
{
    uint32_t index;

    for (index = 0; index < count; index++)
        free(views[index].cpu);
}

static void test_plan_and_materialize(void)
{
    struct agxw_queue_object_spec specs[AGXW_QUEUE_OBJECT_COUNT];
    struct agxw_queue_object_view views[AGXW_QUEUE_OBJECT_COUNT];
    struct agxw_queue_materialized materialized;
    uint32_t pipe;

    memset(views, 0, sizeof(views));
    agxw_queue_plan_build(specs);
    check(specs[0].role == AGXW_QUEUE_ROLE_NOTIFIER_LIST &&
              specs[0].heap_class == NTASI_AGX_HEAP_SHARED,
          "notifier list is shared");
    check(specs[2].role == AGXW_QUEUE_ROLE_NOTIFIER &&
              specs[2].heap_class == NTASI_AGX_HEAP_PRIVATE,
          "notifier is firmware-private");
    check(specs[3].role == AGXW_QUEUE_ROLE_GPU_CONTEXT &&
              specs[3].size == NTASI_AGX_G14X_GPU_CONTEXT_SIZE,
          "one per-context GpuContextData object");
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        uint32_t first = 4u + pipe * 4u;
        check(specs[first].pipe == pipe &&
                  specs[first + 3u].pipe == pipe,
              "every firmware pipe has exact queue objects");
        check(specs[first + 2u].size == NTASI_AGX_G14X_RING_BYTES,
              "every work queue owns a 0x500-entry ring");
    }
    fill_views(specs, views, AGXW_QUEUE_OBJECT_COUNT,
               UINT64_C(0xffffffa100000000));
    check(agxw_queue_materialize(7u, 2u, views, &materialized) ==
              AGXW_QUEUE_OK,
          "exact queue graph materializes");
    check(materialized.config.gpu_context == views[3].dva,
          "materialized graph exposes GpuContextData DVA");
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        uint32_t first = 4u + pipe * 4u;
        uint8_t *info = views[first + 3u].cpu;
        uint8_t *state = views[first + 1u].cpu;

        check(get_u64le(info + NTASI_AGX_G14X_QI_STATE) ==
                  views[first + 1u].dva,
              "QueueInfo points at its RingState");
        check(get_u64le(info + NTASI_AGX_G14X_QI_RING) ==
                  views[first + 2u].dva,
              "QueueInfo points at its ring");
        check(get_u32le(state + NTASI_AGX_G14X_RING_RB_SIZE) ==
                  NTASI_AGX_G14X_WQ_ENTRY_COUNT,
              "RingState pins exact entry count");
    }
    views[8].pipe = 0u;
    check(agxw_queue_materialize(7u, 2u, views, &materialized) ==
              AGXW_QUEUE_ERR_LAYOUT,
          "pipe-role mismatch is rejected before mutation");
    views[8].pipe = specs[8].pipe;
    views[5].dva = views[4].dva;
    check(agxw_queue_materialize(7u, 2u, views, &materialized) ==
              AGXW_QUEUE_ERR_BACKING,
          "overlapping DVA ranges are rejected by proven backing core");
    free_views(views, AGXW_QUEUE_OBJECT_COUNT);
}

static void test_firmware_queue_identity(void)
{
    uint64_t next = 2u;
    uint32_t first = 0u;
    uint32_t second = 0u;
    uint32_t unchanged = 0xfeedu;

    check(agxw_queue_firmware_id_reserve(&next, &first) ==
              AGXW_QUEUE_OK &&
              first == 2u && next == 3u &&
              agxw_queue_firmware_id_reserve(&next, &second) ==
              AGXW_QUEUE_OK &&
              second == 3u && next == 4u,
          "firmware queue identities are global and monotonic");
    next = UINT32_MAX;
    check(agxw_queue_firmware_id_reserve(&next, &first) ==
              AGXW_QUEUE_OK &&
              first == UINT32_MAX && next == (UINT64_C(1) << 32),
          "last 32-bit firmware identity is issued exactly once");
    check(agxw_queue_firmware_id_reserve(&next, &unchanged) ==
              AGXW_QUEUE_ERR_ID_EXHAUSTED &&
              next == (UINT64_C(1) << 32) && unchanged == 0xfeedu,
          "firmware queue identity exhaustion never wraps or mutates output");
    next = 1u;
    check(agxw_queue_firmware_id_reserve(&next, &unchanged) ==
              AGXW_QUEUE_ERR_ID_EXHAUSTED &&
              next == 1u && unchanged == 0xfeedu,
          "reserved firmware identities fail closed");
}

static void test_events(void)
{
    struct agxw_queue_object_spec specs[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    struct agxw_queue_object_view views[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    struct ntasi_agx_event_backing_config config;

    memset(views, 0, sizeof(views));
    agxw_queue_event_plan_build(specs);
    check(specs[0].role == NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS &&
              specs[0].heap_class == NTASI_AGX_HEAP_SHARED,
          "driver-visible stamps are shared");
    check(specs[1].role == NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS &&
              specs[1].heap_class == NTASI_AGX_HEAP_PRIVATE,
          "firmware-private stamps are private");
    fill_views(specs, views, AGXW_QUEUE_EVENT_OBJECT_COUNT,
               UINT64_C(0xffffffa200000000));
    check(agxw_queue_event_materialize(views, &config) == AGXW_QUEUE_OK,
          "event arrays materialize");
    check(config.driver_stamps_dva == views[0].dva &&
              config.firmware_stamps_dva == views[1].dva,
          "event DVA contract is retained");
    check(get_u32le(views[0].cpu + 127u * 4u) == UINT32_C(0x7f000000),
          "all 128 driver stamps carry source-pinned slot ids");
    check(get_u32le(views[1].cpu + 127u * 4u) == 0u,
          "firmware-private stamp array is zeroed");
    free_views(views, AGXW_QUEUE_EVENT_OBJECT_COUNT);
}

static void test_persistent_buffer(void)
{
    struct agxw_queue_object_spec
        global_specs[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    struct agxw_queue_object_view
        global_views[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    struct agxw_queue_vm_object_spec
        vm_specs[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT];
    struct agxw_queue_vm_object_view
        vm_views[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT];
    struct agxw_queue_buffer_materialized materialized;
    uint32_t block;

    memset(global_views, 0, sizeof(global_views));
    memset(vm_views, 0, sizeof(vm_views));
    agxw_queue_buffer_plan_build(global_specs);
    agxw_queue_buffer_vm_plan_build(vm_specs);
    check(global_specs[0].role == AGXW_QUEUE_BUFFER_ROLE_BLOCK_CONTROL &&
              global_specs[0].heap_class == NTASI_AGX_HEAP_SHARED,
          "Buffer block control is persistent shared state");
    check(global_specs[2].role == AGXW_QUEUE_BUFFER_ROLE_INFO &&
              global_specs[2].heap_class == NTASI_AGX_HEAP_PRIVATE,
          "BufferInfo is persistent firmware-private state");
    check(vm_specs[0].role == NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST &&
              vm_specs[0].heap_class == NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE,
          "Buffer page list belongs to the user VM firmware-private heap");
    check(vm_specs[1].role == NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST &&
              vm_specs[1].size == NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE,
          "Buffer block-list extent is source-pinned");
    for (block = 0u; block < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
         block++) {
        check(vm_specs[block + 2u].role ==
                  NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK &&
              vm_specs[block + 2u].instance == block &&
              vm_specs[block + 2u].heap_class ==
                  NTASI_AGX_VM_HEAP_GPU_SHARED,
              "every initial TVB block is persistent per-VM shared state");
    }

    fill_views(global_specs, global_views, AGXW_QUEUE_BUFFER_OBJECT_COUNT,
               UINT64_C(0xffffffa300000000));
    fill_vm_views(vm_specs, vm_views, AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT,
                  UINT64_C(0x0000006000000000));
    check(agxw_queue_buffer_materialize(
              global_views, vm_views, &materialized) == AGXW_QUEUE_OK,
          "persistent Buffer/TVB graph materializes exactly");
    check(materialized.config.block_control == global_views[0].dva &&
              materialized.config.counter == global_views[1].dva &&
              materialized.config.page_list == vm_views[0].dva &&
              materialized.config.block_list == vm_views[1].dva,
          "materialized Buffer retains global and per-VM DVA identity");
    check(materialized.info_dva == global_views[2].dva &&
              materialized.kernel_dva == global_views[3].dva &&
              materialized.stats_dva == global_views[4].dva &&
              materialized.tvb_block_count ==
                  NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS,
          "materialized Buffer exports submission resource identity");
    check(get_u64le(global_views[2].cpu +
                        NTASI_AGX_G14X_BUFFER_INFO_PAGE_LIST) ==
              vm_views[0].dva &&
              get_u64le(global_views[2].cpu +
                        NTASI_AGX_G14X_BUFFER_INFO_BLOCK_CONTROL) ==
              global_views[0].dva,
          "BufferInfo names the exact retained lists and block control");
    check(get_u32le(vm_views[0].cpu) ==
              (uint32_t)(vm_views[2].dva >> 15) &&
              get_u32le(vm_views[1].cpu) ==
              (uint32_t)(vm_views[2].dva >> 15),
          "initial TVB page/block lists name the first retained block");
    check(get_u32le(global_views[4].cpu + 0x20u) == 1u,
          "persistent Buffer statistics are initialized");

    vm_views[9].instance = 0u;
    check(agxw_queue_buffer_materialize(
              global_views, vm_views, &materialized) ==
              AGXW_QUEUE_ERR_LAYOUT,
          "TVB instance alias is rejected before mutation");
    vm_views[9].instance = vm_specs[9].instance;
    vm_views[3].dva = vm_views[2].dva;
    check(agxw_queue_buffer_materialize(
              global_views, vm_views, &materialized) ==
              AGXW_QUEUE_ERR_BACKING,
          "overlapping TVB blocks are rejected by the backing core");

    free_vm_views(vm_views, AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT);
    free_views(global_views, AGXW_QUEUE_BUFFER_OBJECT_COUNT);
}

static void test_shared_role_namespace(void)
{
    struct agxw_queue_object_spec queue[AGXW_QUEUE_OBJECT_COUNT];
    struct agxw_queue_object_spec buffer[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    uint32_t queue_index;
    uint32_t buffer_index;

    agxw_queue_plan_build(queue);
    agxw_queue_buffer_plan_build(buffer);
    check(AGXW_QUEUE_ROLE_GPU_CONTEXT ==
              NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT,
          "GpuContextData uses the shared queue-memory role");
    check(AGXW_QUEUE_ROLE_PIPE_INFO ==
              NTASI_AGX_QUEUE_MEMORY_PIPE_INFO,
          "pipe objects use the shared queue-memory role namespace");
    for (queue_index = 0u; queue_index < AGXW_QUEUE_OBJECT_COUNT;
         queue_index++) {
        for (buffer_index = 0u;
             buffer_index < AGXW_QUEUE_BUFFER_OBJECT_COUNT;
             buffer_index++) {
            check(queue[queue_index].role != buffer[buffer_index].role,
                  "queue and persistent Buffer roles never alias");
        }
    }
}

static void test_heap_transaction_and_generation_ledger(void)
{
    struct ntasi_agx_heap_set *heaps =
        (struct ntasi_agx_heap_set *)calloc(1, sizeof(*heaps));
    struct ntasi_agx_heap_transaction *transaction =
        (struct ntasi_agx_heap_transaction *)calloc(1,
                                                    sizeof(*transaction));
    struct agxw_queue_object_spec specs[AGXW_QUEUE_OBJECT_COUNT];
    struct ntasi_agx_queue_store *store =
        (struct ntasi_agx_queue_store *)calloc(1, sizeof(*store));
    uint32_t generation1 = 0;
    uint32_t generation2 = 0;
    uint32_t active = 0;
    uint32_t index;

    check(heaps != NULL && transaction != NULL && store != NULL,
          "transaction test storage allocates");
    if (heaps == NULL || transaction == NULL || store == NULL)
        goto out;
    check(ntasi_agx_heap_set_init(heaps, NULL) == NTASI_AGX_HEAP_SET_OK,
          "kernel heap set initializes");
    check(ntasi_agx_heap_transaction_begin(heaps, transaction) ==
              NTASI_AGX_HEAP_SET_OK,
          "queue heap transaction begins");
    agxw_queue_plan_build(specs);
    for (index = 0; index < AGXW_QUEUE_OBJECT_COUNT; index++) {
        struct ntasi_agx_heap_transaction_allocation allocation;

        check(ntasi_agx_heap_transaction_reserve(
                  heaps, transaction,
                  (enum ntasi_agx_heap_class)specs[index].heap_class,
                  specs[index].role, specs[index].size,
                  specs[index].alignment, &allocation) ==
                  NTASI_AGX_HEAP_SET_OK,
              "every exact queue object reserves transactionally");
    }
    check(transaction->allocation_count == AGXW_QUEUE_OBJECT_COUNT,
          "transaction owns exactly the queue plan");
    check(ntasi_agx_heap_transaction_new_backing_count(heaps, transaction) ==
              2u,
          "first queue needs one persistent private and one shared block");
    check(ntasi_agx_heap_transaction_publish(heaps, transaction) ==
              NTASI_AGX_HEAP_SET_OK,
          "fully prepared queue transaction publishes atomically");
    for (index = 0; index < NTASI_AGX_HEAP_CLASS_COUNT; index++)
        active += heaps->heaps[index].active_count;
    check(active == AGXW_QUEUE_OBJECT_COUNT,
          "published heap ledger owns all 16 objects");

    ntasi_agx_queue_store_init(store);
    check(ntasi_agx_queue_create(store, 9u,
                                 NTASI_AGX_G14X_WQ_ENTRY_COUNT,
                                 &generation1) == NTASI_AGX_QUEUE_OK &&
              generation1 != 0u,
          "queue identity publishes after backing");
    check(ntasi_agx_queue_can_destroy(store, 9u) == NTASI_AGX_QUEUE_OK,
          "idle queue may be destroyed");
    check(ntasi_agx_heap_transaction_discard_unobserved(
              heaps, transaction) == NTASI_AGX_HEAP_SET_OK,
          "unobserved backing discards without firmware quarantine");
    check(ntasi_agx_queue_destroy(store, 9u) == NTASI_AGX_QUEUE_OK,
          "queue identity retires after backing");
    active = 0;
    for (index = 0; index < NTASI_AGX_HEAP_CLASS_COUNT; index++)
        active += heaps->heaps[index].active_count;
    check(active == 0u, "transactional destroy releases every object");
    check(ntasi_agx_queue_create(store, 9u,
                                 NTASI_AGX_G14X_WQ_ENTRY_COUNT,
                                 &generation2) == NTASI_AGX_QUEUE_OK &&
              generation2 != generation1,
          "logical-id reuse advances the queue generation");
    check(ntasi_agx_queue_destroy(store, 9u) == NTASI_AGX_QUEUE_OK,
          "recycled idle queue destroys cleanly");

out:
    free(store);
    free(transaction);
    free(heaps);
}

int main(void)
{
    test_firmware_queue_identity();
    test_plan_and_materialize();
    test_events();
    test_persistent_buffer();
    test_shared_role_namespace();
    test_heap_transaction_and_generation_ledger();
    printf("AgxwQueueTests: %u checks, %u failures\n", checks, failures);
    return failures == 0u ? 0 : 1;
}
