/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxkmd_async_submit.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(bool condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "agxkmd-async-submit: FAIL: %s\n", message);
        exit(1);
    }
}

static struct ntasi_kmd_uapi_sync timeline(uint32_t handle, uint64_t point)
{
    struct ntasi_kmd_uapi_sync sync;

    memset(&sync, 0, sizeof(sync));
    sync.sync_type = NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ;
    sync.handle = handle;
    sync.timeline_value = point;
    return sync;
}

static struct ntasi_kmd_uapi_sync binary(uint32_t handle)
{
    struct ntasi_kmd_uapi_sync sync;

    memset(&sync, 0, sizeof(sync));
    sync.sync_type = NTASI_KMD_UAPI_SYNC_SYNCOBJ;
    sync.handle = handle;
    return sync;
}

static void test_materialize_chain_and_passive_fifo(void)
{
    struct agxkmd_async_bridge bridge;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_kmd_syncobj_store syncobjs;
    struct ntasi_kmd_syncobj_output_transaction transaction;
    struct agxkmd_async_accept_result producer, consumer;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_uapi_sync producer_sync, consumer_sync;
    uint32_t handle = 0, producer_generation = 0, consumer_generation = 0;
    bool enqueue;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 1, &producer_generation) == NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 2, &consumer_generation) == NTASI_AGX_ASYNC_OK,
          "prepare chained queues");
    producer_sync = timeline(handle, 5);
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              1, producer_generation, 10, (uintptr_t)0x1000,
              &producer_sync, 0, 1, &transaction, &producer) ==
                  AGXKMD_ASYNC_OK &&
              producer.enqueue_passive_worker &&
              syncobjs.objects[handle - 1u].submitted_point == 5 &&
              syncobjs.objects[handle - 1u].submission_refs == 1,
          "output is visible and retained at async acceptance");
    consumer_sync = timeline(handle, 5);
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              2, consumer_generation, 11, (uintptr_t)0x2000,
              &consumer_sync, 1, 0, NULL, &consumer) ==
                  AGXKMD_ASYNC_OK &&
              !consumer.enqueue_passive_worker,
          "consumer captures exact unsignaled producer payload");
    check(ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == producer.submission_token,
          "global passive worker takes producer first");
    output.kind = NTASI_KMD_SYNCOBJ_TIMELINE;
    output.handle = handle;
    output.point = 5;
    check(ntasi_kmd_syncobj_output_signal_many(
              &syncobjs, &output, 1) == NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, producer.submission_token,
                  &terminal) == NTASI_AGX_ASYNC_OK &&
              agxkmd_async_refresh(
                  &bridge, &scheduler, &fences, &syncobjs, &enqueue) ==
                  AGXKMD_ASYNC_OK &&
              ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == consumer.submission_token,
          "terminal output wakes dependent queue through passive drain");
    check(ntasi_agx_async_finish(
              &scheduler, &fences, consumer.submission_token,
              &terminal) == NTASI_AGX_ASYNC_OK,
          "consumer terminally retires");
}

static void test_wait_before_output_alias(void)
{
    struct agxkmd_async_bridge bridge;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_kmd_syncobj_store syncobjs;
    struct ntasi_kmd_syncobj_output_transaction transaction;
    struct agxkmd_async_accept_result waiter, producer;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_uapi_sync sync;
    uint32_t handle = 0, wait_generation = 0, producer_generation = 0;
    bool enqueue, alias_enqueue;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 1, &wait_generation) == NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 2, &producer_generation) == NTASI_AGX_ASYNC_OK,
          "prepare wait-before-output queues");
    sync = timeline(handle, 9);
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              1, wait_generation, 20, (uintptr_t)0x3000,
              &sync, 1, 0, NULL, &waiter) == AGXKMD_ASYNC_OK &&
              !waiter.enqueue_passive_worker,
          "future input imports an immutable unsignaled placeholder");
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              2, producer_generation, 21, (uintptr_t)0x4000,
              &sync, 0, 1, &transaction, &producer) == AGXKMD_ASYNC_OK &&
              producer.enqueue_passive_worker &&
              producer.superseded_wait_count == 1,
          "later producer retains superseded wait-before-submit payload");
    check(ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == producer.submission_token,
          "producer becomes passive-ready");
    output.kind = NTASI_KMD_SYNCOBJ_TIMELINE;
    output.handle = handle;
    output.point = 9;
    check(ntasi_kmd_syncobj_output_signal_many(
              &syncobjs, &output, 1) == NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, producer.submission_token,
                  &terminal) == NTASI_AGX_ASYNC_OK &&
              agxkmd_async_signal_superseded(
                  &scheduler, &fences, &producer, &alias_enqueue) ==
                  AGXKMD_ASYNC_OK && alias_enqueue &&
              agxkmd_async_refresh(
                  &bridge, &scheduler, &fences, &syncobjs, &enqueue) ==
                  AGXKMD_ASYNC_OK &&
              ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == waiter.submission_token,
          "producer completion resolves pre-existing placeholder exactly once");
    check(ntasi_agx_async_finish(
              &scheduler, &fences, waiter.submission_token,
              &terminal) == NTASI_AGX_ASYNC_OK,
          "wait-before-output submission retires");
}

static void test_invalid_output_rolls_back_sync_store(void)
{
    struct agxkmd_async_bridge bridge;
    struct agxkmd_async_bridge bridge_before;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_fence_store fences, fences_before;
    struct ntasi_kmd_syncobj_store syncobjs, before;
    struct ntasi_kmd_syncobj_output_transaction transaction;
    struct agxkmd_async_accept_result result;
    struct ntasi_kmd_uapi_sync syncs[2];
    uint32_t binary = 0, timeline_handle = 0, generation = 0;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_BINARY, 0, &binary) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_create(
                  &syncobjs, NTASI_KMD_SYNCOBJ_TIMELINE, 0,
                  &timeline_handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
                  NTASI_AGX_ASYNC_OK,
          "prepare atomic failure fixture");
    before = syncobjs;
    bridge_before = bridge;
    fences_before = fences;
    syncs[0] = timeline(timeline_handle, 7);
    syncs[1] = timeline(binary, 1);
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              1, generation, 30, (uintptr_t)0x5000,
              syncs, 1, 1, &transaction, &result) ==
                  AGXKMD_ASYNC_ERR_ARGUMENT &&
              memcmp(&syncobjs, &before, sizeof(syncobjs)) == 0 &&
              memcmp(&bridge, &bridge_before, sizeof(bridge)) == 0 &&
              memcmp(&fences, &fences_before, sizeof(fences)) == 0 &&
              scheduler.queues[0].count == 0,
          "late bad output kind rolls back imported input and all stores");
}

static void test_binary_input_requires_current_payload(void)
{
    struct agxkmd_async_bridge bridge, bridge_before;
    struct ntasi_agx_async_scheduler scheduler, scheduler_before;
    struct ntasi_agx_async_fence_store fences, fences_before;
    struct ntasi_kmd_syncobj_store syncobjs, syncobjs_before;
    struct agxkmd_async_accept_result result;
    struct ntasi_kmd_uapi_sync input;
    uint32_t handle = 0, generation = 0;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_BINARY, 0, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
                  NTASI_AGX_ASYNC_OK,
          "prepare unbound binary input");
    input = binary(handle);
    bridge_before = bridge;
    scheduler_before = scheduler;
    fences_before = fences;
    syncobjs_before = syncobjs;
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              1, generation, 40, (uintptr_t)0x6000,
              &input, 1, 0, NULL, &result) ==
                  AGXKMD_ASYNC_ERR_ARGUMENT &&
              memcmp(&bridge, &bridge_before, sizeof(bridge)) == 0 &&
              memcmp(&scheduler, &scheduler_before, sizeof(scheduler)) == 0 &&
              memcmp(&fences, &fences_before, sizeof(fences)) == 0 &&
              memcmp(&syncobjs, &syncobjs_before, sizeof(syncobjs)) == 0,
          "unsignaled binary input without a current payload fails atomically");
}

static void test_binary_output_busy_and_duplicate_rejected(void)
{
    struct agxkmd_async_bridge bridge, bridge_before;
    struct ntasi_agx_async_scheduler scheduler, scheduler_before;
    struct ntasi_agx_async_fence_store fences, fences_before;
    struct ntasi_kmd_syncobj_store syncobjs, syncobjs_before;
    struct ntasi_kmd_syncobj_output_transaction transaction;
    struct agxkmd_async_accept_result producer, rejected;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_uapi_sync syncs[2];
    uint32_t active = 0, duplicate = 0;
    uint32_t generation1 = 0, generation2 = 0, generation3 = 0;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_BINARY, 0, &active) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_kmd_syncobj_create(
                  &syncobjs, NTASI_KMD_SYNCOBJ_BINARY, 0, &duplicate) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &generation1) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(&scheduler, 2, &generation2) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(&scheduler, 3, &generation3) ==
                  NTASI_AGX_ASYNC_OK,
          "prepare binary output safety fixture");

    syncs[0] = binary(active);
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              1, generation1, 50, (uintptr_t)0x7000,
              syncs, 0, 1, &transaction, &producer) == AGXKMD_ASYNC_OK &&
              syncobjs.objects[active - 1u].submission_refs == 1 &&
              agxkmd_async_binary_mutation_preflight(&syncobjs, active) ==
                  AGXKMD_ASYNC_ERR_BUSY &&
              agxkmd_async_binary_reset_preflight(&syncobjs, active) ==
                  AGXKMD_ASYNC_OK &&
              agxkmd_async_binary_signal_replace(
                  &bridge, &fences, &syncobjs, active) ==
                  AGXKMD_ASYNC_ERR_BUSY,
          "active binary output blocks signal/transfer/re-output but permits consumption reset");

    bridge_before = bridge;
    scheduler_before = scheduler;
    fences_before = fences;
    syncobjs_before = syncobjs;
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              2, generation2, 51, (uintptr_t)0x7100,
              syncs, 0, 1, &transaction, &rejected) ==
                  AGXKMD_ASYNC_ERR_BUSY &&
              memcmp(&bridge, &bridge_before, sizeof(bridge)) == 0 &&
              memcmp(&scheduler, &scheduler_before, sizeof(scheduler)) == 0 &&
              memcmp(&fences, &fences_before, sizeof(fences)) == 0 &&
              memcmp(&syncobjs, &syncobjs_before, sizeof(syncobjs)) == 0,
          "binary re-output while retained fails atomically");

    syncs[0] = binary(duplicate);
    syncs[1] = binary(duplicate);
    bridge_before = bridge;
    scheduler_before = scheduler;
    fences_before = fences;
    syncobjs_before = syncobjs;
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              3, generation3, 52, (uintptr_t)0x7200,
              syncs, 0, 2, &transaction, &rejected) ==
                  AGXKMD_ASYNC_ERR_ARGUMENT &&
              memcmp(&bridge, &bridge_before, sizeof(bridge)) == 0 &&
              memcmp(&scheduler, &scheduler_before, sizeof(scheduler)) == 0 &&
              memcmp(&fences, &fences_before, sizeof(fences)) == 0 &&
              memcmp(&syncobjs, &syncobjs_before, sizeof(syncobjs)) == 0,
          "duplicate binary outputs fail before payload publication");

    check(ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == producer.submission_token,
          "take retained binary producer");
    output.kind = NTASI_KMD_SYNCOBJ_BINARY;
    output.handle = active;
    output.point = 0;
    check(ntasi_kmd_syncobj_output_signal_many(&syncobjs, &output, 1) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, producer.submission_token,
                  &terminal) == NTASI_AGX_ASYNC_OK &&
              syncobjs.objects[active - 1u].submission_refs == 0 &&
              agxkmd_async_binary_mutation_preflight(&syncobjs, active) ==
                  AGXKMD_ASYNC_OK,
          "terminal binary output releases the mutation gate");
}

static void test_binary_reset_preserves_captured_inflight_payload(void)
{
    struct agxkmd_async_bridge bridge;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_kmd_syncobj_store syncobjs;
    struct ntasi_kmd_syncobj_output_transaction transaction;
    struct agxkmd_async_accept_result producer, consumer;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_uapi_sync sync;
    uint32_t handle = 0, producer_generation = 0, consumer_generation = 0;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_BINARY, 0, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 1, &producer_generation) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_queue_open(
                  &scheduler, 2, &consumer_generation) ==
                  NTASI_AGX_ASYNC_OK,
          "prepare binary reset with captured producer payload");

    sync = binary(handle);
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              1, producer_generation, 80, (uintptr_t)0xa000,
              &sync, 0, 1, &transaction, &producer) == AGXKMD_ASYNC_OK &&
              agxkmd_async_accept_uapi(
                  &bridge, &scheduler, &fences, &syncobjs,
                  2, consumer_generation, 81, (uintptr_t)0xa100,
                  &sync, 1, 0, NULL, &consumer) == AGXKMD_ASYNC_OK &&
              syncobjs.objects[handle - 1u].submission_refs == 1 &&
              syncobjs.objects[handle - 1u].binary_output_attached &&
              agxkmd_async_binary_mutation_preflight(
                  &syncobjs, handle) == AGXKMD_ASYNC_ERR_BUSY &&
              agxkmd_async_binary_reset_preflight(
                  &syncobjs, handle) == AGXKMD_ASYNC_OK,
          "consumer captures immutable producer payload before reset");

    check(agxkmd_async_forget_handle(&bridge, &fences, handle) ==
              AGXKMD_ASYNC_OK &&
              ntasi_kmd_syncobj_reset(&syncobjs, handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              !bridge.identities[0].in_use &&
              syncobjs.objects[handle - 1u].submission_refs == 1 &&
              !syncobjs.objects[handle - 1u].binary_output_attached &&
              !syncobjs.objects[handle - 1u].binary_signaled,
          "reset detaches handle while old producer payload stays retained");

    output = (struct ntasi_kmd_syncobj_output){
        .kind = NTASI_KMD_SYNCOBJ_BINARY, .handle = handle, .point = 0};
    check(ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == producer.submission_token &&
              ntasi_kmd_syncobj_output_signal_many(
                  &syncobjs, &output, 1) == NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, producer.submission_token,
                  &terminal) == NTASI_AGX_ASYNC_OK &&
              syncobjs.objects[handle - 1u].submission_refs == 0 &&
              !syncobjs.objects[handle - 1u].binary_signaled &&
              ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == consumer.submission_token &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, consumer.submission_token,
                  &terminal) == NTASI_AGX_ASYNC_OK,
          "old completion wakes captured consumer without signaling reset handle");
}

static void test_direct_binary_signal_replaces_payload(void)
{
    struct agxkmd_async_bridge bridge;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_kmd_syncobj_store syncobjs;
    struct agxkmd_async_accept_result consumer;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    struct ntasi_kmd_uapi_sync input;
    uint64_t imported = 0, captured = 0, queried = 0;
    uint32_t handle = 0, generation = 0;
    bool enqueue = true, signaled = true;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_BINARY, 0, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_fence_create(
                  &fences, false, &imported) == NTASI_AGX_ASYNC_OK,
          "prepare directly-signaled binary payload");
    bridge.identities[0].in_use = true;
    bridge.identities[0].external_wait = true;
    bridge.identities[0].kind = NTASI_KMD_SYNCOBJ_BINARY;
    bridge.identities[0].handle = handle;
    bridge.identities[0].point = 0;
    bridge.identities[0].key = bridge.next_key++;
    check(ntasi_agx_async_output_bind(
              &fences, bridge.identities[0].key, imported) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_fence_release(&fences, imported) ==
                  NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_output_snapshot(
                  &fences, bridge.identities[0].key, &captured) ==
                  NTASI_AGX_ASYNC_OK,
          "bind and capture old binary payload");

    check(agxkmd_async_binary_signal_replace(
              &bridge, &fences, &syncobjs, handle) == AGXKMD_ASYNC_OK &&
              !bridge.identities[0].in_use &&
              ntasi_agx_async_output_query(
                  &fences, 1, &queried, &signaled) ==
                  NTASI_AGX_ASYNC_ERR_NOT_FOUND &&
              ntasi_agx_async_fence_is_signaled(
                  &fences, captured, &signaled) == NTASI_AGX_ASYNC_OK &&
              !signaled && syncobjs.objects[handle - 1u].binary_signaled,
          "direct signal replaces binding without signaling captured old payload");
    check(agxkmd_async_refresh(
              &bridge, &scheduler, &fences, &syncobjs, &enqueue) ==
                  AGXKMD_ASYNC_OK &&
              !enqueue &&
              ntasi_agx_async_fence_is_signaled(
                  &fences, captured, &signaled) == NTASI_AGX_ASYNC_OK &&
              !signaled,
          "generic refresh cannot resurrect replaced binary payload");

    input = binary(handle);
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              1, generation, 60, (uintptr_t)0x8000,
              &input, 1, 0, NULL, &consumer) == AGXKMD_ASYNC_OK &&
              consumer.enqueue_passive_worker &&
              ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK &&
              ready.submission_token == consumer.submission_token &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, consumer.submission_token,
                  &terminal) == NTASI_AGX_ASYNC_OK &&
              ntasi_agx_async_fence_release(&fences, captured) ==
                  NTASI_AGX_ASYNC_OK,
          "future binary input observes replacement's signaled state");
}

static void test_timeline_multi_output_remains_monotonic(void)
{
    struct agxkmd_async_bridge bridge;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_kmd_syncobj_store syncobjs;
    struct ntasi_kmd_syncobj_output_transaction transaction;
    struct agxkmd_async_accept_result producer;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    struct ntasi_kmd_syncobj_output outputs[2];
    struct ntasi_kmd_uapi_sync syncs[2];
    uint32_t handle = 0, generation = 0;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
                  NTASI_AGX_ASYNC_OK,
          "prepare monotonic timeline outputs");
    syncs[0] = timeline(handle, 3);
    syncs[1] = timeline(handle, 7);
    check(agxkmd_async_accept_uapi(
              &bridge, &scheduler, &fences, &syncobjs,
              1, generation, 70, (uintptr_t)0x9000,
              syncs, 0, 2, &transaction, &producer) == AGXKMD_ASYNC_OK &&
              syncobjs.objects[handle - 1u].submitted_point == 7 &&
              syncobjs.objects[handle - 1u].submission_refs == 1 &&
              ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                  NTASI_AGX_ASYNC_OK,
          "same timeline may publish multiple monotonic points");
    outputs[0].kind = NTASI_KMD_SYNCOBJ_TIMELINE;
    outputs[0].handle = handle;
    outputs[0].point = 3;
    outputs[1].kind = NTASI_KMD_SYNCOBJ_TIMELINE;
    outputs[1].handle = handle;
    outputs[1].point = 7;
    check(ntasi_kmd_syncobj_output_signal_many(&syncobjs, outputs, 2) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_finish(
                  &scheduler, &fences, producer.submission_token,
                  &terminal) == NTASI_AGX_ASYNC_OK &&
              syncobjs.objects[handle - 1u].signaled_point == 7 &&
              syncobjs.objects[handle - 1u].submission_refs == 0,
          "timeline completion clamps to maximum point and retires one ref");
}

static void test_completed_timeline_points_do_not_exhaust_bridge(void)
{
    struct agxkmd_async_bridge bridge;
    struct ntasi_agx_async_scheduler scheduler;
    struct ntasi_agx_async_fence_store fences;
    struct ntasi_kmd_syncobj_store syncobjs;
    struct ntasi_kmd_syncobj_output_transaction transaction;
    struct agxkmd_async_accept_result producer;
    struct ntasi_agx_async_ready ready;
    struct ntasi_agx_async_terminal terminal;
    struct ntasi_kmd_syncobj_output output;
    struct ntasi_kmd_uapi_sync sync;
    uint32_t handle = 0, generation = 0;
    uint32_t point;

    agxkmd_async_bridge_init(&bridge);
    ntasi_agx_async_scheduler_init(&scheduler);
    ntasi_agx_async_fence_store_init(&fences);
    ntasi_kmd_syncobj_store_init(&syncobjs);
    check(ntasi_kmd_syncobj_create(
              &syncobjs, NTASI_KMD_SYNCOBJ_TIMELINE, 0, &handle) ==
                  NTASI_KMD_SYNCOBJ_OK &&
              ntasi_agx_async_queue_open(&scheduler, 1, &generation) ==
                  NTASI_AGX_ASYNC_OK,
          "prepare long-lived timeline identity reclamation");

    for (point = 1; point <= AGXKMD_ASYNC_MAX_IDENTITIES * 2u; point++) {
        bool enqueue = true;

        sync = timeline(handle, point);
        output.kind = NTASI_KMD_SYNCOBJ_TIMELINE;
        output.handle = handle;
        output.point = point;
        check(agxkmd_async_accept_uapi(
                  &bridge, &scheduler, &fences, &syncobjs,
                  1, generation, 90, (uintptr_t)(0xb000u + point),
                  &sync, 0, 1, &transaction, &producer) ==
                      AGXKMD_ASYNC_OK &&
                  ntasi_agx_async_worker_take_next(&scheduler, &ready) ==
                      NTASI_AGX_ASYNC_OK &&
                  ntasi_kmd_syncobj_output_signal_many(
                      &syncobjs, &output, 1) == NTASI_KMD_SYNCOBJ_OK &&
                  ntasi_agx_async_finish(
                      &scheduler, &fences, producer.submission_token,
                      &terminal) == NTASI_AGX_ASYNC_OK &&
                  agxkmd_async_refresh(
                      &bridge, &scheduler, &fences, &syncobjs, &enqueue) ==
                      AGXKMD_ASYNC_OK &&
                  !bridge.identities[0].in_use,
              "completed timeline point releases bridge identity");
    }
    check(syncobjs.objects[handle - 1u].signaled_point ==
              AGXKMD_ASYNC_MAX_IDENTITIES * 2u,
          "more than one bridge generation completes monotonically");
}

int main(void)
{
    test_materialize_chain_and_passive_fifo();
    test_wait_before_output_alias();
    test_invalid_output_rolls_back_sync_store();
    test_binary_input_requires_current_payload();
    test_binary_output_busy_and_duplicate_rejected();
    test_binary_reset_preserves_captured_inflight_payload();
    test_direct_binary_signal_replaces_payload();
    test_timeline_multi_output_remains_monotonic();
    test_completed_timeline_points_do_not_exhaust_bridge();
    printf("agxkmd-async-submit: UAPI retention, binary payload safety, "
           "and passive FIFO passed\n");
    return 0;
}
