/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_vm_heap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-vm-heap: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_exact_split(void)
{
    struct ntasi_agx_vm_heap_set set;
    struct ntasi_agx_vm_heap_class_info gpu;
    struct ntasi_agx_vm_heap_class_info gpufw;

    check(ntasi_agx_vm_heap_set_init(
              &set, UINT64_C(0x100004000), UINT64_C(0x18000c000)) ==
              NTASI_AGX_VM_HEAP_OK,
          "align and split a UAT-page-aligned VM kernel range");
    check(ntasi_agx_vm_heap_class_query(
              &set, NTASI_AGX_VM_HEAP_GPU_SHARED, &gpu) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_class_query(
                  &set, NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE, &gpufw) ==
                  NTASI_AGX_VM_HEAP_OK,
          "query both per-VM classes");
    check(gpu.range_base == UINT64_C(0x100008000) &&
              gpu.range_end == UINT64_C(0x140008000) &&
              gpufw.range_base == gpu.range_end &&
              gpufw.range_end == UINT64_C(0x180008000),
          "32-KiB aligned exact half split");
    check(gpu.block_size == NTASI_AGX_VM_HEAP_GPU_BLOCK_SIZE &&
              gpu.access == NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW &&
              !gpu.cached &&
              gpufw.block_size == NTASI_AGX_VM_HEAP_GPU_FW_BLOCK_SIZE &&
              gpufw.access ==
                  NTASI_AGX_VM_HEAP_ACCESS_GPU_FW_PRIVATE_RW &&
              gpufw.cached,
          "per-VM block/cache/protection contract");
    check(set.heaps[0].config.page_size == 0x4000 &&
              set.heaps[0].config.min_alignment == 0x8000 &&
              set.heaps[0].config.cpu_mapped &&
              !set.heaps[0].config.keep_garbage,
          "both classes use CPU-mapped nonquarantined heap semantics");

    check(ntasi_agx_vm_heap_set_init(
              &set, UINT64_C(0x100001000), UINT64_C(0x18000c000)) ==
              NTASI_AGX_VM_HEAP_ERR_ARGUMENT,
          "reject non-UAT-page-aligned kernel range");
    check(ntasi_agx_vm_heap_set_init(
              &set, UINT64_C(0x100004000), UINT64_C(0x10000c000)) ==
              NTASI_AGX_VM_HEAP_ERR_ARGUMENT,
          "reject range too small for two 32-KiB halves");
}

static void test_transaction_lifecycle(void)
{
    struct ntasi_agx_vm_heap_set set;
    struct ntasi_agx_vm_heap_transaction *tx;
    struct ntasi_agx_vm_heap_transaction_allocation shared;
    struct ntasi_agx_vm_heap_transaction_allocation private;
    struct ntasi_agx_vm_heap_backing_request request;
    enum ntasi_agx_heap_node_state state;

    tx = calloc(1, sizeof(*tx));
    check(tx != NULL && ntasi_agx_vm_heap_set_init(
              &set, UINT64_C(0x100000000), UINT64_C(0x180000000)) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_begin(&set, tx) ==
                  NTASI_AGX_VM_HEAP_OK,
          "begin two-class VM transaction");
    check(ntasi_agx_vm_heap_transaction_reserve(
              &set, tx, NTASI_AGX_VM_HEAP_GPU_SHARED, 10, 0x10080,
              0x8000, &shared) == NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE, 11,
                  0xc000, 0x8000, &private) == NTASI_AGX_VM_HEAP_OK,
          "reserve scene and TPC objects across VM classes");
    check(shared.allocation.dva == UINT64_C(0x100000000) &&
              shared.allocation.size == 0x18000 &&
              private.allocation.dva == UINT64_C(0x140000000) &&
              private.allocation.size == 0x10000,
          "objects use 32-KiB alignment and remain inside class halves");
    check(ntasi_agx_vm_heap_transaction_new_backing_count(&set, tx) == 2 &&
              ntasi_agx_vm_heap_transaction_new_backing(
                  &set, tx, 0, &request) == NTASI_AGX_VM_HEAP_OK &&
              request.heap_class == NTASI_AGX_VM_HEAP_GPU_SHARED &&
              request.size == 0x80000 && !request.cached &&
              request.access == NTASI_AGX_VM_HEAP_ACCESS_GPU_SHARED_RW,
          "uncached 512-KiB shared backing request");
    check(ntasi_agx_vm_heap_transaction_new_backing(
              &set, tx, 1, &request) == NTASI_AGX_VM_HEAP_OK &&
              request.heap_class == NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE &&
              request.size == 0x10000 && request.cached &&
              request.access ==
                  NTASI_AGX_VM_HEAP_ACCESS_GPU_FW_PRIVATE_RW,
          "cached 64-KiB GPU/FW-private backing request");
    check(ntasi_agx_vm_heap_transaction_publish(&set, tx) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_heap_lookup(
                  &set.heaps[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE],
                  private.allocation.token, NULL, &state) ==
                  NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_PUBLISHED,
          "publish both VM classes atomically");
    check(ntasi_agx_vm_heap_transaction_retire(&set, tx) ==
                  NTASI_AGX_VM_HEAP_OK &&
              set.heaps[0].active_count == 0 &&
              set.heaps[1].active_count == 0 &&
              set.heaps[0].quarantine_count == 0 &&
              set.heaps[1].quarantine_count == 0,
          "per-VM objects retire without global-firmware quarantine");
    free(tx);
}

static void test_atomic_rollback_and_abort(void)
{
    struct ntasi_agx_vm_heap_set set;
    struct ntasi_agx_vm_heap_transaction *first;
    struct ntasi_agx_vm_heap_transaction *second;
    struct ntasi_agx_vm_heap_transaction_allocation a;
    struct ntasi_agx_vm_heap_transaction_allocation b;
    uint64_t old_top[2];

    first = calloc(1, sizeof(*first));
    second = calloc(1, sizeof(*second));
    check(first != NULL && second != NULL &&
              ntasi_agx_vm_heap_set_init(
                  &set, UINT64_C(0x100000000), UINT64_C(0x180000000)) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_begin(&set, first) ==
                  NTASI_AGX_VM_HEAP_OK,
          "begin VM rollback fixture");
    old_top[0] = set.heaps[0].top;
    old_top[1] = set.heaps[1].top;
    check(ntasi_agx_vm_heap_transaction_reserve(
              &set, first, NTASI_AGX_VM_HEAP_GPU_SHARED, 1, 0x100, 0,
              &a) == NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_reserve(
                  &set, first, NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE, 2,
                  0x100, 0, &b) == NTASI_AGX_VM_HEAP_OK,
          "reserve both VM heaps for rollback");
    first->tokens[1][0].generation++;
    check(ntasi_agx_vm_heap_transaction_rollback(&set, first) ==
                  NTASI_AGX_VM_HEAP_ERR_HEAP &&
              set.heaps[0].block_count == 1 &&
              set.heaps[1].block_count == 1,
          "later stale VM class prevents earlier rollback mutation");
    first->tokens[1][0] = b.allocation.token;
    check(ntasi_agx_vm_heap_transaction_rollback(&set, first) ==
                  NTASI_AGX_VM_HEAP_OK &&
              set.heaps[0].top == old_top[0] &&
              set.heaps[1].top == old_top[1] &&
              set.heaps[0].block_count == 0 &&
              set.heaps[1].block_count == 0,
          "valid VM rollback restores both heaps exactly");

    memset(first, 0, sizeof(*first));
    check(ntasi_agx_vm_heap_transaction_begin(&set, first) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_reserve(
                  &set, first, NTASI_AGX_VM_HEAP_GPU_SHARED, 1, 0x100,
                  0, &a) == NTASI_AGX_VM_HEAP_OK,
          "prepare VM abort fixture");
    old_top[0] = set.heaps[0].top;
    check(ntasi_agx_vm_heap_transaction_begin(&set, second) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_abort(&set, first) ==
                  NTASI_AGX_VM_HEAP_OK &&
              set.heaps[0].top == old_top[0] &&
              set.heaps[0].block_count == 1,
          "normal abort retains provisioned per-VM backing");
    check(ntasi_agx_vm_heap_transaction_rollback(&set, second) ==
              NTASI_AGX_VM_HEAP_ERR_HEAP,
          "abort invalidates older VM growth checkpoint");
    free(second);
    free(first);
}

static void test_compact_published_allocation_retirement(void)
{
    struct ntasi_agx_vm_heap_set set;
    struct ntasi_agx_vm_heap_transaction *tx;
    struct ntasi_agx_vm_heap_transaction_allocation tpc = {0};
    struct ntasi_agx_vm_heap_transaction_allocation stale;
    enum ntasi_agx_heap_node_state state;

    tx = calloc(1, sizeof(*tx));
    check(tx != NULL && ntasi_agx_vm_heap_set_init(
              &set, UINT64_C(0x100000000), UINT64_C(0x180000000)) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_begin(&set, tx) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_reserve(
                  &set, tx, NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE, 18,
                  0xc000, 0x8000, &tpc) == NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_publish(&set, tx) ==
                  NTASI_AGX_VM_HEAP_OK,
          "publish a queue-owned TPC allocation");
    stale = tpc;
    stale.allocation.size += 0x8000;
    check(ntasi_agx_vm_heap_allocation_retire(&set, &stale) ==
                  NTASI_AGX_VM_HEAP_ERR_STATE &&
              ntasi_agx_heap_lookup(
                  &set.heaps[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE],
                  tpc.allocation.token, NULL, &state) ==
                  NTASI_AGX_HEAP_OK &&
              state == NTASI_AGX_HEAP_NODE_PUBLISHED,
          "reject a forged compact record without changing heap state");
    check(ntasi_agx_vm_heap_allocation_retire(&set, &tpc) ==
                  NTASI_AGX_VM_HEAP_OK &&
              set.heaps[NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE].active_count == 0,
          "retire the copied TPC record after discarding its transaction");
    check(ntasi_agx_vm_heap_allocation_retire(&set, &tpc) ==
              NTASI_AGX_VM_HEAP_ERR_HEAP,
          "reject stale compact TPC retirement");
    free(tx);
}

int main(void)
{
    test_exact_split();
    test_transaction_lifecycle();
    test_atomic_rollback_and_abort();
    test_compact_published_allocation_retirement();
    printf("agx-vm-heap: exact split and transaction contract passed\n");
    return 0;
}
