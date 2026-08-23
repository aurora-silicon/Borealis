/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_queue_tpc.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-queue-tpc: FAIL: %s\n", what);
        exit(1);
    }
}

static struct ntasi_agx_vm_heap_transaction_allocation
publish_tpc(struct ntasi_agx_vm_heap_set *set,
            struct ntasi_agx_vm_heap_transaction *tx,
            uint64_t size)
{
    struct ntasi_agx_vm_heap_transaction_allocation allocation = {0};

    check(ntasi_agx_vm_heap_transaction_begin(set, tx) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_reserve(
                  set, tx, NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE, 18, size,
                  0x8000, &allocation) == NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_vm_heap_transaction_publish(set, tx) ==
                  NTASI_AGX_VM_HEAP_OK,
          "publish TPC fixture");
    return allocation;
}

static void test_generation_lifetime(void)
{
    struct ntasi_agx_queue_tpc_tracker tracker;
    struct ntasi_agx_vm_heap_set set;
    struct ntasi_agx_vm_heap_transaction *tx1;
    struct ntasi_agx_vm_heap_transaction *tx2;
    struct ntasi_agx_vm_heap_transaction_allocation first;
    struct ntasi_agx_vm_heap_transaction_allocation second;
    struct ntasi_agx_vm_heap_transaction_allocation retire;
    struct ntasi_agx_vm_heap_transaction_allocation selected;

    tx1 = calloc(1, sizeof(*tx1));
    tx2 = calloc(1, sizeof(*tx2));
    check(tx1 != NULL && tx2 != NULL &&
              ntasi_agx_vm_heap_set_init(
                  &set, UINT64_C(0x100000000), UINT64_C(0x180000000)) ==
                  NTASI_AGX_VM_HEAP_OK,
          "initialize generation fixture");
    ntasi_agx_queue_tpc_init(&tracker);
    first = publish_tpc(&set, tx1, 0xc000);
    check(ntasi_agx_queue_tpc_prepare(&tracker, 1, 0xc000, &first) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_prepared_allocation(
                  &tracker, 1, &selected) == NTASI_AGX_QUEUE_TPC_OK &&
              selected.allocation.dva == first.allocation.dva &&
              ntasi_agx_queue_tpc_publish(&tracker, 1) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_current_size(&tracker) == 0xc000,
          "publish first queue-owned generation");
    check(ntasi_agx_queue_tpc_prepare(&tracker, 2, 0x8000, NULL) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_prepared_allocation(
                  &tracker, 2, &selected) == NTASI_AGX_QUEUE_TPC_OK &&
              selected.allocation.dva == first.allocation.dva &&
              ntasi_agx_queue_tpc_publish(&tracker, 2) ==
                  NTASI_AGX_QUEUE_TPC_OK,
          "reference current generation without a new allocation");

    second = publish_tpc(&set, tx2, 0x18000);
    check(ntasi_agx_queue_tpc_prepare(&tracker, 3, 0x18000, &second) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_publish(&tracker, 3) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_current_size(&tracker) == 0x18000 &&
              ntasi_agx_queue_tpc_retirement_peek(&tracker, &retire) ==
                  NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND,
          "replacement keeps referenced old generation alive");
    check(ntasi_agx_queue_tpc_complete(&tracker, 1) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_retirement_peek(&tracker, &retire) ==
                  NTASI_AGX_QUEUE_TPC_ERR_NOT_FOUND &&
              ntasi_agx_queue_tpc_complete(&tracker, 2) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_retirement_peek(&tracker, &retire) ==
                  NTASI_AGX_QUEUE_TPC_OK,
          "last old-scene completion exposes retirement");
    check(ntasi_agx_queue_tpc_retirement_peek(&tracker, &retire) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_vm_heap_allocation_retire(&set, &retire) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_queue_tpc_retirement_confirm(&tracker, &retire) ==
                  NTASI_AGX_QUEUE_TPC_OK,
          "platform retirement confirms old generation removal");

    check(ntasi_agx_queue_tpc_shutdown(&tracker) ==
                  NTASI_AGX_QUEUE_TPC_ERR_BUSY &&
              ntasi_agx_queue_tpc_complete(&tracker, 3) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_shutdown(&tracker) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              !ntasi_agx_queue_tpc_drained(&tracker) &&
              ntasi_agx_queue_tpc_retirement_peek(&tracker, &retire) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_vm_heap_allocation_retire(&set, &retire) ==
                  NTASI_AGX_VM_HEAP_OK &&
              ntasi_agx_queue_tpc_retirement_confirm(&tracker, &retire) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_drained(&tracker),
          "queue shutdown drains current generation through two-phase retire");
    free(tx2);
    free(tx1);
}

static void test_abort_and_validation(void)
{
    struct ntasi_agx_queue_tpc_tracker tracker;
    struct ntasi_agx_vm_heap_transaction_allocation allocation = {0};

    ntasi_agx_queue_tpc_init(&tracker);
    allocation.heap_class = NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE;
    allocation.allocation.token.slot = 1;
    allocation.allocation.token.generation = 1;
    allocation.allocation.dva = 0x140000000;
    allocation.allocation.size = 0x10000;
    allocation.allocation.real_size = 0xc000;
    check(ntasi_agx_queue_tpc_prepare(&tracker, 10, 0xc000, &allocation) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_prepare(&tracker, 11, 0xc000, &allocation) ==
                  NTASI_AGX_QUEUE_TPC_ERR_BUSY &&
              ntasi_agx_queue_tpc_abort(&tracker, 10) ==
                  NTASI_AGX_QUEUE_TPC_OK &&
              ntasi_agx_queue_tpc_current_size(&tracker) == 0,
          "aborted growth never becomes the current generation");
    allocation.heap_class = NTASI_AGX_VM_HEAP_GPU_SHARED;
    check(ntasi_agx_queue_tpc_prepare(&tracker, 12, 0xc000, &allocation) ==
              NTASI_AGX_QUEUE_TPC_ERR_ARGUMENT,
          "reject TPC outside the cached GPU/FW-private VM heap");
}

int main(void)
{
    test_generation_lifetime();
    test_abort_and_validation();
    printf("agx-queue-tpc: queue Buffer generation lifetime passed\n");
    return 0;
}
