/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_heap_set.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-heap-set: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_exact_classes(void)
{
    struct ntasi_agx_heap_set set;
    struct ntasi_agx_heap_class_info info;

    check(ntasi_agx_heap_set_init(&set, NULL) == NTASI_AGX_HEAP_SET_OK,
          "initialize canonical Asahi heap set");
    check(ntasi_agx_heap_class_query(NTASI_AGX_HEAP_PRIVATE, &info) ==
                  NTASI_AGX_HEAP_SET_OK &&
              info.range_base == UINT64_C(0xffffffa000000000) &&
              info.range_end == UINT64_C(0xffffffa600000000) &&
              info.block_size == 0x100000 && info.cached &&
              info.keep_garbage,
          "private class range/cache/block/quarantine contract");
    check(ntasi_agx_heap_class_query(NTASI_AGX_HEAP_GPU_RO, &info) ==
                  NTASI_AGX_HEAP_SET_OK &&
              info.access == NTASI_AGX_HEAP_ACCESS_GPU_RO_FW_PRIVATE_RW &&
              info.cached && info.keep_garbage,
          "GPU-RO class has distinct cached firmware-RW protection");
    check(ntasi_agx_heap_class_query(NTASI_AGX_HEAP_SHARED_RO, &info) ==
                  NTASI_AGX_HEAP_SET_OK &&
              info.block_size == 0x10000 && !info.cached &&
              !info.keep_garbage,
          "shared-RO class uses 64-KiB uncached blocks");
}

static void test_transaction_lifecycle(void)
{
    struct ntasi_agx_heap_set set;
    struct ntasi_agx_heap_transaction *tx;
    struct ntasi_agx_heap_transaction_allocation private_alloc;
    struct ntasi_agx_heap_transaction_allocation work_alloc;
    struct ntasi_agx_heap_transaction_allocation timestamp_alloc;
    struct ntasi_agx_heap_backing_request request;
    enum ntasi_agx_heap_node_state state;

    tx = calloc(1, sizeof(*tx));
    check(tx != NULL, "allocate non-stack transaction fixture");
    check(ntasi_agx_heap_set_init(&set, NULL) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_begin(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK,
          "begin five-heap transaction");
    check(ntasi_agx_heap_transaction_reserve(
              &set, tx, NTASI_AGX_HEAP_PRIVATE, 1, 0x270, 0x80,
              &private_alloc) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_HEAP_GPU_RO, 2, 0xc44, 0x80,
                  &work_alloc) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_HEAP_SHARED, 3, 0x20, 0x80,
                  &timestamp_alloc) == NTASI_AGX_HEAP_SET_OK,
          "reserve microsequence/work/timestamp across exact heap classes");
    check(ntasi_agx_heap_transaction_new_backing_count(&set, tx) == 3,
          "one backing request emitted for each newly used class");
    check(ntasi_agx_heap_transaction_new_backing(&set, tx, 1, &request) ==
                  NTASI_AGX_HEAP_SET_OK &&
              request.heap_class == NTASI_AGX_HEAP_GPU_RO && request.cached &&
              request.access == NTASI_AGX_HEAP_ACCESS_GPU_RO_FW_PRIVATE_RW &&
              request.size == 0x100000,
          "backing request carries exact Windows cache/protection metadata");
    check(ntasi_agx_heap_transaction_publish(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_lookup(&set.heaps[NTASI_AGX_HEAP_GPU_RO],
                                    work_alloc.allocation.token, NULL,
                                    &state) == NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_PUBLISHED,
          "multi-heap publication occurs after backing enumeration");
    check(ntasi_agx_heap_transaction_rollback(&set, tx) ==
              NTASI_AGX_HEAP_SET_ERR_STATE,
          "published multi-heap transaction cannot roll back");
    check(ntasi_agx_heap_transaction_retire(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              set.heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count == 1 &&
              set.heaps[NTASI_AGX_HEAP_GPU_RO].quarantine_count == 1 &&
              set.heaps[NTASI_AGX_HEAP_SHARED].quarantine_count == 0,
          "retirement quarantines only firmware-cached classes");
    free(tx);
}

static void test_atomic_cross_heap_rollback(void)
{
    struct ntasi_agx_heap_set set;
    struct ntasi_agx_heap_transaction *tx;
    struct ntasi_agx_heap_transaction_allocation a;
    struct ntasi_agx_heap_transaction_allocation b;
    uint64_t old_private_top;
    uint64_t old_shared_top;

    tx = calloc(1, sizeof(*tx));
    check(tx != NULL &&
              ntasi_agx_heap_set_init(&set, NULL) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_begin(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK,
          "begin rollback fixture");
    old_private_top = set.heaps[NTASI_AGX_HEAP_PRIVATE].top;
    old_shared_top = set.heaps[NTASI_AGX_HEAP_SHARED].top;
    check(ntasi_agx_heap_transaction_reserve(
              &set, tx, NTASI_AGX_HEAP_PRIVATE, 1, 0x100, 0, &a) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_HEAP_SHARED, 2, 0x100, 0, &b) ==
                  NTASI_AGX_HEAP_SET_OK,
          "reserve two heaps for rollback");
    tx->tokens[NTASI_AGX_HEAP_SHARED][0].generation++;
    check(ntasi_agx_heap_transaction_rollback(&set, tx) ==
                  NTASI_AGX_HEAP_SET_ERR_HEAP &&
              set.heaps[NTASI_AGX_HEAP_PRIVATE].block_count == 1 &&
              set.heaps[NTASI_AGX_HEAP_SHARED].block_count == 1,
          "later stale heap preflight prevents earlier heap mutation");
    tx->tokens[NTASI_AGX_HEAP_SHARED][0] = b.allocation.token;
    check(ntasi_agx_heap_transaction_rollback(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              set.heaps[NTASI_AGX_HEAP_PRIVATE].top == old_private_top &&
              set.heaps[NTASI_AGX_HEAP_SHARED].top == old_shared_top &&
              set.heaps[NTASI_AGX_HEAP_PRIVATE].block_count == 0 &&
              set.heaps[NTASI_AGX_HEAP_SHARED].block_count == 0,
          "complete cross-heap rollback restores all growth exactly");
    free(tx);
}

static void test_runtime_prefixes(void)
{
    struct ntasi_agx_heap_set set;
    struct ntasi_agx_heap_runtime_starts starts;

    memset(&starts, 0, sizeof(starts));
    starts.dva[NTASI_AGX_HEAP_PRIVATE] = UINT64_C(0xffffffa000200000);
    check(ntasi_agx_heap_set_init(&set, &starts) == NTASI_AGX_HEAP_SET_OK &&
              set.heaps[NTASI_AGX_HEAP_PRIVATE].top ==
                  starts.dva[NTASI_AGX_HEAP_PRIVATE],
          "runtime start safely reserves initdata prefix");
    starts.dva[NTASI_AGX_HEAP_GPU_RO] = UINT64_C(0xffffffa500000000);
    check(ntasi_agx_heap_set_init(&set, &starts) ==
              NTASI_AGX_HEAP_SET_ERR_ARGUMENT,
          "runtime prefix cannot cross a class boundary");
}

static void test_abort_keeps_backing(void)
{
    struct ntasi_agx_heap_set set;
    struct ntasi_agx_heap_transaction *first;
    struct ntasi_agx_heap_transaction *second;
    struct ntasi_agx_heap_transaction_allocation allocation;
    uint64_t top;

    first = calloc(1, sizeof(*first));
    second = calloc(1, sizeof(*second));
    check(first != NULL && second != NULL &&
              ntasi_agx_heap_set_init(&set, NULL) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_begin(&set, first) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, first, NTASI_AGX_HEAP_SHARED, 1, 0x100, 0,
                  &allocation) == NTASI_AGX_HEAP_SET_OK,
          "prepare ordinary abort fixture");
    top = set.heaps[NTASI_AGX_HEAP_SHARED].top;
    check(ntasi_agx_heap_transaction_begin(&set, second) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_abort(&set, first) ==
                  NTASI_AGX_HEAP_SET_OK &&
              set.heaps[NTASI_AGX_HEAP_SHARED].top == top &&
              set.heaps[NTASI_AGX_HEAP_SHARED].block_count == 1,
          "post-prepare abort keeps mapped backing despite later checkpoint");
    check(ntasi_agx_heap_transaction_rollback(&set, second) ==
              NTASI_AGX_HEAP_SET_ERR_HEAP,
          "intervening abort invalidates an older growth checkpoint");
    free(second);
    free(first);
}

static void test_compact_allocation_retire(void)
{
    struct ntasi_agx_heap_set set;
    struct ntasi_agx_heap_transaction *tx;
    struct ntasi_agx_heap_transaction_allocation private_alloc;
    struct ntasi_agx_heap_transaction_allocation shared_alloc;
    struct ntasi_agx_heap_transaction_allocation stale;
    enum ntasi_agx_heap_node_state state;

    memset(&private_alloc, 0, sizeof(private_alloc));
    memset(&shared_alloc, 0, sizeof(shared_alloc));
    tx = calloc(1, sizeof(*tx));
    check(tx != NULL &&
              ntasi_agx_heap_set_init(&set, NULL) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_begin(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_HEAP_PRIVATE, 1, 0x100, 0,
                  &private_alloc) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_HEAP_SHARED, 2, 0x100, 0,
                  &shared_alloc) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_publish(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK,
          "publish compact-retirement fixture");
    stale = shared_alloc;
    stale.allocation.real_size++;
    check(ntasi_agx_heap_allocation_retire(&set, &stale) ==
                  NTASI_AGX_HEAP_SET_ERR_STATE &&
              ntasi_agx_heap_lookup(
                  &set.heaps[NTASI_AGX_HEAP_SHARED],
                  shared_alloc.allocation.token, NULL, &state) ==
                  NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_PUBLISHED,
          "stale compact record cannot mutate published allocation");
    check(ntasi_agx_heap_allocation_retire(&set, &shared_alloc) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_allocation_retire(&set, &private_alloc) ==
                  NTASI_AGX_HEAP_SET_OK &&
              set.heaps[NTASI_AGX_HEAP_SHARED].active_count == 0 &&
              set.heaps[NTASI_AGX_HEAP_PRIVATE].active_count == 0 &&
              set.heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count == 1,
          "compact records retire exact allocation and quarantine policy");
    check(ntasi_agx_heap_allocation_retire(&set, &shared_alloc) ==
              NTASI_AGX_HEAP_SET_ERR_HEAP,
          "compact record is single-use");
    free(tx);
}

static void test_unobserved_publication_reuse(void)
{
    struct ntasi_agx_heap_set set;
    struct ntasi_agx_heap_transaction *tx;
    struct ntasi_agx_heap_transaction_allocation allocation;
    struct ntasi_agx_heap_transaction_allocation private_allocation;
    struct ntasi_agx_heap_transaction_allocation shared_allocation;
    enum ntasi_agx_heap_node_state state;
    uint32_t iteration;
    uint32_t item;

    tx = calloc(1, sizeof(*tx));
    check(tx != NULL &&
              ntasi_agx_heap_set_init(&set, NULL) == NTASI_AGX_HEAP_SET_OK,
          "initialize unobserved-publication reuse fixture");
    check(ntasi_agx_heap_transaction_begin(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_HEAP_PRIVATE, 1, 0x100, 0x80,
                  &private_allocation) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_HEAP_SHARED, 2, 0x100, 0x80,
                  &shared_allocation) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_publish(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK,
          "publish atomic unobserved-discard fixture");
    tx->tokens[NTASI_AGX_HEAP_SHARED][0].generation++;
    check(ntasi_agx_heap_transaction_discard_unobserved(&set, tx) ==
                  NTASI_AGX_HEAP_SET_ERR_HEAP &&
              ntasi_agx_heap_lookup(
                  &set.heaps[NTASI_AGX_HEAP_PRIVATE],
                  private_allocation.allocation.token, NULL, &state) ==
                  NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_PUBLISHED,
          "stale later heap prevents partial unobserved discard");
    tx->tokens[NTASI_AGX_HEAP_SHARED][0] =
        shared_allocation.allocation.token;
    check(ntasi_agx_heap_transaction_discard_unobserved(&set, tx) ==
              NTASI_AGX_HEAP_SET_OK,
          "valid exact token set discards atomically");
    for (iteration = 0; iteration < 128; iteration++) {
        check(ntasi_agx_heap_transaction_begin(&set, tx) ==
                  NTASI_AGX_HEAP_SET_OK,
              "begin repeated unobserved publication");
        for (item = 0; item < 8; item++)
            check(ntasi_agx_heap_transaction_reserve(
                      &set, tx, NTASI_AGX_HEAP_PRIVATE,
                      (uint16_t)(item + 1u), 0x100, 0x80,
                      &allocation) == NTASI_AGX_HEAP_SET_OK,
                  "reserve repeated firmware-private queue backing");
        check(ntasi_agx_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_HEAP_GPU_RO, 9, 0x100, 0x80,
                  &allocation) == NTASI_AGX_HEAP_SET_OK &&
                  ntasi_agx_heap_transaction_reserve(
                      &set, tx, NTASI_AGX_HEAP_SHARED, 10, 0x100, 0x80,
                      &allocation) == NTASI_AGX_HEAP_SET_OK &&
                  ntasi_agx_heap_transaction_publish(&set, tx) ==
                      NTASI_AGX_HEAP_SET_OK &&
                  ntasi_agx_heap_transaction_discard_unobserved(&set, tx) ==
                      NTASI_AGX_HEAP_SET_OK,
              "discard repeated queue backing before firmware visibility");
        check(set.heaps[NTASI_AGX_HEAP_PRIVATE].active_count == 0 &&
                  set.heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count == 0 &&
                  set.heaps[NTASI_AGX_HEAP_GPU_RO].active_count == 0 &&
                  set.heaps[NTASI_AGX_HEAP_GPU_RO].quarantine_count == 0 &&
                  set.heaps[NTASI_AGX_HEAP_SHARED].active_count == 0,
              "unobserved discard leaves no active or quarantined nodes");
    }
    free(tx);
}

static void test_cache_flush_snapshot_boundary(void)
{
    struct ntasi_agx_heap_set set;
    struct ntasi_agx_heap_transaction *old_tx;
    struct ntasi_agx_heap_transaction *new_tx;
    struct ntasi_agx_heap_transaction_allocation old_private;
    struct ntasi_agx_heap_transaction_allocation old_gpu_ro;
    struct ntasi_agx_heap_transaction_allocation new_private;
    struct ntasi_agx_heap_transaction_allocation new_gpu_ro;
    struct ntasi_agx_heap_garbage_snapshot snapshot;
    enum ntasi_agx_heap_node_state state;

    old_tx = calloc(1, sizeof(*old_tx));
    new_tx = calloc(1, sizeof(*new_tx));
    check(old_tx != NULL && new_tx != NULL &&
              ntasi_agx_heap_set_init(&set, NULL) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_begin(&set, old_tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, old_tx, NTASI_AGX_HEAP_PRIVATE, 1, 0x100, 0x80,
                  &old_private) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, old_tx, NTASI_AGX_HEAP_GPU_RO, 2, 0x200, 0x80,
                  &old_gpu_ro) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_publish(&set, old_tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_retire(&set, old_tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_garbage_snapshot(&set, &snapshot) ==
                  NTASI_AGX_HEAP_SET_OK &&
              snapshot.private_count == 1 && snapshot.gpu_ro_count == 1 &&
              snapshot.private_bytes == 0x100 &&
              snapshot.gpu_ro_bytes == 0x200,
          "snapshot exact pre-flush firmware-cache garbage");

    /* Model an allocation retiring while DeviceControl is in flight.  It was
     * not visible to the command's pre-publication snapshot and must survive
     * this collection even though it is quarantined before the ack arrives. */
    check(ntasi_agx_heap_transaction_begin(&set, new_tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, new_tx, NTASI_AGX_HEAP_PRIVATE, 3, 0x180, 0x80,
                  &new_private) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_reserve(
                  &set, new_tx, NTASI_AGX_HEAP_GPU_RO, 4, 0x280, 0x80,
                  &new_gpu_ro) == NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_publish(&set, new_tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_transaction_retire(&set, new_tx) ==
                  NTASI_AGX_HEAP_SET_OK &&
              ntasi_agx_heap_garbage_collect(&set, &snapshot) ==
                  NTASI_AGX_HEAP_SET_OK,
          "acknowledged flush collects the captured prefix only");
    check(ntasi_agx_heap_lookup(
              &set.heaps[NTASI_AGX_HEAP_PRIVATE],
              old_private.allocation.token, NULL, &state) ==
                  NTASI_AGX_HEAP_ERR_STALE &&
              ntasi_agx_heap_lookup(
                  &set.heaps[NTASI_AGX_HEAP_GPU_RO],
                  old_gpu_ro.allocation.token, NULL, &state) ==
                  NTASI_AGX_HEAP_ERR_STALE &&
              ntasi_agx_heap_lookup(
                  &set.heaps[NTASI_AGX_HEAP_PRIVATE],
                  new_private.allocation.token, NULL, &state) ==
                  NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_QUARANTINED &&
              ntasi_agx_heap_lookup(
                  &set.heaps[NTASI_AGX_HEAP_GPU_RO],
                  new_gpu_ro.allocation.token, NULL, &state) ==
                  NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_QUARANTINED &&
              set.heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count == 1 &&
              set.heaps[NTASI_AGX_HEAP_GPU_RO].quarantine_count == 1,
          "post-snapshot garbage remains quarantined for a later flush");

    free(new_tx);
    free(old_tx);
}

static void test_cache_flush_pressure(void)
{
    struct ntasi_agx_heap_set set;
    uint32_t required[NTASI_AGX_HEAP_CLASS_COUNT];
    bool flush_required = false;

    memset(required, 0, sizeof(required));
    check(ntasi_agx_heap_set_init(&set, NULL) == NTASI_AGX_HEAP_SET_OK,
          "pressure set init");
    set.heaps[NTASI_AGX_HEAP_PRIVATE].active_count = 3u;
    set.heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count =
        NTASI_AGX_HEAP_MAX_NODES - 3u;
    required[NTASI_AGX_HEAP_PRIVATE] = 1u;
    check(ntasi_agx_heap_garbage_flush_required(
              &set, required, &flush_required) == NTASI_AGX_HEAP_SET_OK &&
              flush_required,
          "quarantined node pressure requires firmware cache flush");
    required[NTASI_AGX_HEAP_PRIVATE] = 0u;
    check(ntasi_agx_heap_garbage_flush_required(
              &set, required, &flush_required) == NTASI_AGX_HEAP_SET_OK &&
              !flush_required,
          "no requested nodes does not require cache flush");
    set.heaps[NTASI_AGX_HEAP_PRIVATE].active_count =
        NTASI_AGX_HEAP_MAX_NODES;
    set.heaps[NTASI_AGX_HEAP_PRIVATE].quarantine_count = 1u;
    check(ntasi_agx_heap_garbage_flush_required(
              &set, required, &flush_required) ==
              NTASI_AGX_HEAP_SET_ERR_STATE,
          "impossible heap accounting is rejected");
}

int main(void)
{
    test_exact_classes();
    test_transaction_lifecycle();
    test_atomic_cross_heap_rollback();
    test_runtime_prefixes();
    test_abort_keeps_backing();
    test_compact_allocation_retire();
    test_unobserved_publication_reuse();
    test_cache_flush_snapshot_boundary();
    test_cache_flush_pressure();
    printf("agx-heap-set: exact classes and cross-heap transaction passed\n");
    return 0;
}
