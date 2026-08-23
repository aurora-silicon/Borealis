/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_queue_memory.h"

#include <string.h>

_Static_assert(NTASI_AGX_QUEUE_MEMORY_TVB_MAX_SIZE %
                       NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE ==
                   0,
               "Linux Asahi TVB maximum is an exact block multiple");
_Static_assert(NTASI_AGX_QUEUE_MEMORY_TVB_MAX_SIZE /
                       NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE ==
                   NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS,
               "source-pinned TVB maximum block count");
_Static_assert(NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE == UINT64_C(0x19b30),
               "source-pinned page-list extent");
_Static_assert(NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE == UINT64_C(0xcd98),
               "source-pinned block-list extent");

static void add_global(struct ntasi_agx_queue_memory_plan *plan,
                       uint16_t role,
                       enum ntasi_agx_heap_class heap_class,
                       uint64_t size,
                       uint8_t pipe)
{
    struct ntasi_agx_queue_global_memory_spec *spec =
        &plan->global[plan->global_count++];

    spec->size = size;
    spec->alignment = 0x80;
    spec->role = role;
    spec->heap_class = (uint8_t)heap_class;
    spec->pipe = pipe;
}

static void add_vm(struct ntasi_agx_queue_memory_plan *plan,
                   uint16_t role,
                   enum ntasi_agx_vm_heap_class heap_class,
                   uint64_t size,
                   uint16_t instance)
{
    struct ntasi_agx_queue_vm_memory_spec *spec =
        &plan->vm[plan->vm_count++];

    spec->size = size;
    spec->alignment = NTASI_AGX_VM_HEAP_MIN_ALIGNMENT;
    spec->role = role;
    spec->heap_class = (uint8_t)heap_class;
    spec->pipe = UINT8_MAX;
    spec->instance = instance;
}

int ntasi_agx_queue_memory_plan_build(
    struct ntasi_agx_queue_memory_plan *out)
{
    struct ntasi_agx_queue_memory_plan plan;
    uint32_t pipe;
    uint32_t block;

    if (out == NULL)
        return NTASI_AGX_QUEUE_MEMORY_ERR_ARGUMENT;
    memset(&plan, 0, sizeof(plan));
    plan.initial_tvb_blocks = NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
    plan.max_tvb_blocks = (uint32_t)NTASI_AGX_QUEUE_MEMORY_TVB_MAX_BLOCKS;

    /* Queue::new, followed by Buffer::new and GpuContext::new. */
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_NOTIFIER_LIST,
               NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_NOTIFIER_LIST_SIZE,
               UINT8_MAX);
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_THRESHOLD,
               NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_THRESHOLD_SIZE,
               UINT8_MAX);
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_NOTIFIER,
               NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_NOTIFIER_SIZE,
               UINT8_MAX);
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_CONTROL,
               NTASI_AGX_HEAP_SHARED,
               NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE, UINT8_MAX);
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_COUNTER,
               NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_BUFFER_COUNTER_SIZE,
               UINT8_MAX);
    add_vm(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST,
           NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE,
           NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE, 0);
    add_vm(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST,
           NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE,
           NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE, 0);
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO,
               NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_BUFFER_INFO_SIZE,
               UINT8_MAX);
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_KERNEL,
               NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_BUFFER_KERNEL_SIZE,
               UINT8_MAX);
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS,
               NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_BUFFER_STATS_SIZE,
               UINT8_MAX);
    add_global(&plan, NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT,
               NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_GPU_CONTEXT_SIZE,
               UINT8_MAX);

    /* Queue::new immediately grows the Buffer by the module default. */
    for (block = 0; block < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
         block++) {
        add_vm(&plan, NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK,
               NTASI_AGX_VM_HEAP_GPU_SHARED,
               NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE, (uint16_t)block);
    }

    /* WorkQueue::new runs vertex, fragment, then compute. Production keeps
     * QueueInfo private; the shared VerboseFaults debug variant is excluded. */
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        add_global(&plan, NTASI_AGX_QUEUE_MEMORY_PIPE_GPU_BUFFER,
                   NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_GPU_BUF_SIZE,
                   (uint8_t)pipe);
        add_global(&plan, NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE, (uint8_t)pipe);
        add_global(&plan, NTASI_AGX_QUEUE_MEMORY_PIPE_RING,
                   NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_RING_BYTES,
                   (uint8_t)pipe);
        add_global(&plan, NTASI_AGX_QUEUE_MEMORY_PIPE_INFO,
                   NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_QUEUE_INFO_SIZE,
                   (uint8_t)pipe);
    }

    if (plan.global_count != NTASI_AGX_QUEUE_MEMORY_GLOBAL_COUNT ||
        plan.vm_count != NTASI_AGX_QUEUE_MEMORY_VM_COUNT)
        return NTASI_AGX_QUEUE_MEMORY_ERR_ARGUMENT;
    *out = plan;
    return NTASI_AGX_QUEUE_MEMORY_OK;
}
