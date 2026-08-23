/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_QUEUE_H
#define AGXW_QUEUE_H

/*
 * Persistent G14X queue graph usable by WDDM CreateContext.
 *
 * Queue::new() owns both the three WorkQueues and one persistent Buffer/TVB
 * object.  The latter is not per-submission: every overlapping render Scene
 * reuses it, and InitBuffer names its page/block lists and active slot.  Keep
 * the original 16 queue-object indices stable for the compute path, with the
 * five global Buffer objects and ten per-VM Buffer objects in explicit side
 * plans.  The bytes are initialized by the same source-pinned cores used by
 * AppleAgxGpu.
 */

#include <stddef.h>
#include <stdint.h>

#include "agx_event_backing.h"
#include "agx_buffer_backing.h"
#include "agx_heap_set.h"
#include "agx_queue_memory.h"
#include "agx_queue_backing.h"
#include "agx_vm_heap.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_QUEUE_OBJECT_COUNT 16u
#define AGXW_QUEUE_EVENT_OBJECT_COUNT 2u
#define AGXW_QUEUE_BUFFER_OBJECT_COUNT 5u
#define AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT \
    NTASI_AGX_QUEUE_MEMORY_VM_COUNT
#define AGXW_QUEUE_NO_PIPE UINT8_MAX

enum agxw_queue_status {
    AGXW_QUEUE_OK = 0,
    AGXW_QUEUE_ERR_ARGUMENT = -1,
    AGXW_QUEUE_ERR_LAYOUT = -2,
    AGXW_QUEUE_ERR_BACKING = -3,
    AGXW_QUEUE_ERR_ID_EXHAUSTED = -4
};

#define AGXW_QUEUE_ROLE_NOTIFIER_LIST NTASI_AGX_QUEUE_MEMORY_NOTIFIER_LIST
#define AGXW_QUEUE_ROLE_THRESHOLD NTASI_AGX_QUEUE_MEMORY_THRESHOLD
#define AGXW_QUEUE_ROLE_NOTIFIER NTASI_AGX_QUEUE_MEMORY_NOTIFIER
#define AGXW_QUEUE_ROLE_GPU_CONTEXT NTASI_AGX_QUEUE_MEMORY_GPU_CONTEXT
#define AGXW_QUEUE_ROLE_PIPE_GPU_BUFFER NTASI_AGX_QUEUE_MEMORY_PIPE_GPU_BUFFER
#define AGXW_QUEUE_ROLE_PIPE_RING_STATE NTASI_AGX_QUEUE_MEMORY_PIPE_RING_STATE
#define AGXW_QUEUE_ROLE_PIPE_RING NTASI_AGX_QUEUE_MEMORY_PIPE_RING
#define AGXW_QUEUE_ROLE_PIPE_INFO NTASI_AGX_QUEUE_MEMORY_PIPE_INFO

enum agxw_queue_buffer_role {
    AGXW_QUEUE_BUFFER_ROLE_BLOCK_CONTROL =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_CONTROL,
    AGXW_QUEUE_BUFFER_ROLE_COUNTER =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_COUNTER,
    AGXW_QUEUE_BUFFER_ROLE_INFO =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_INFO,
    AGXW_QUEUE_BUFFER_ROLE_KERNEL =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_KERNEL,
    AGXW_QUEUE_BUFFER_ROLE_STATS =
        NTASI_AGX_QUEUE_MEMORY_BUFFER_STATS
};

struct agxw_queue_object_spec {
    uint64_t size;
    uint64_t alignment;
    uint16_t role;
    uint8_t heap_class;
    uint8_t pipe;
};

struct agxw_queue_object_view {
    uint64_t dva;
    uint8_t *cpu;
    size_t size;
    uint16_t role;
    uint8_t heap_class;
    uint8_t pipe;
};

struct agxw_queue_vm_object_spec {
    uint64_t size;
    uint64_t alignment;
    uint16_t role;
    uint8_t heap_class;
    uint8_t reserved;
    uint16_t instance;
    uint16_t reserved2;
};

struct agxw_queue_vm_object_view {
    uint64_t dva;
    uint8_t *cpu;
    size_t size;
    uint16_t role;
    uint8_t heap_class;
    uint8_t reserved;
    uint16_t instance;
    uint16_t reserved2;
};

struct agxw_queue_materialized {
    struct ntasi_agx_g14x_queue_backing_config config;
};

struct agxw_queue_buffer_materialized {
    struct ntasi_agx_g14x_buffer_backing_config config;
    uint64_t info_dva;
    uint64_t kernel_dva;
    uint64_t stats_dva;
    uint32_t tvb_block_count;
    uint32_t reserved;
};

void agxw_queue_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_OBJECT_COUNT]);
void agxw_queue_event_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_EVENT_OBJECT_COUNT]);
void agxw_queue_buffer_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_BUFFER_OBJECT_COUNT]);
void agxw_queue_buffer_vm_plan_build(
    struct agxw_queue_vm_object_spec
        out[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT]);

/* Reserve one firmware-global Queue identity. IDs 0 and 1 are reserved by
 * Asahi; the counter is intentionally 64-bit so 32-bit exhaustion cannot
 * wrap into an older live identity. */
int agxw_queue_firmware_id_reserve(
    uint64_t *next_id, uint32_t *out_id);

int agxw_queue_materialize(
    uint32_t queue_id,
    uint32_t priority,
    const struct agxw_queue_object_view views[AGXW_QUEUE_OBJECT_COUNT],
    struct agxw_queue_materialized *out);

int agxw_queue_event_materialize(
    const struct agxw_queue_object_view
        views[AGXW_QUEUE_EVENT_OBJECT_COUNT],
    struct ntasi_agx_event_backing_config *out);

int agxw_queue_buffer_materialize(
    const struct agxw_queue_object_view
        global_views[AGXW_QUEUE_BUFFER_OBJECT_COUNT],
    const struct agxw_queue_vm_object_view
        vm_views[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT],
    struct agxw_queue_buffer_materialized *out);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_QUEUE_H */
