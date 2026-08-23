/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_queue.h"

#include <string.h>

_Static_assert(AGXW_QUEUE_OBJECT_COUNT ==
                   4u + NTASI_AGX_G14X_PIPE_COUNT * 4u,
               "queue object plan count drift");
_Static_assert(AGXW_QUEUE_EVENT_OBJECT_COUNT == 2u,
               "event object plan count drift");
_Static_assert(AGXW_QUEUE_BUFFER_OBJECT_COUNT == 5u,
               "persistent Buffer global plan count drift");
_Static_assert(AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT == 10u,
               "persistent Buffer per-VM plan count drift");
_Static_assert((uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_BLOCK_CONTROL &&
               (uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_COUNTER &&
               (uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_INFO &&
               (uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_KERNEL &&
               (uint16_t)AGXW_QUEUE_ROLE_GPU_CONTEXT !=
                   (uint16_t)AGXW_QUEUE_BUFFER_ROLE_STATS,
               "GpuContextData role must be unique in the global heap transaction");

static void agxw_queue_add(struct agxw_queue_object_spec *out,
                           uint32_t *count, uint16_t role,
                           enum ntasi_agx_heap_class heap_class,
                           uint64_t size, uint8_t pipe)
{
    struct agxw_queue_object_spec *spec = &out[(*count)++];

    memset(spec, 0, sizeof(*spec));
    spec->size = size;
    spec->alignment = UINT64_C(0x80);
    spec->role = role;
    spec->heap_class = (uint8_t)heap_class;
    spec->pipe = pipe;
}

void agxw_queue_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_OBJECT_COUNT])
{
    uint32_t count = 0;
    uint32_t pipe;

    if (out == NULL)
        return;
    memset(out, 0,
           sizeof(struct agxw_queue_object_spec) * AGXW_QUEUE_OBJECT_COUNT);
    agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_NOTIFIER_LIST,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_NOTIFIER_LIST_SIZE, AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_THRESHOLD,
                   NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_THRESHOLD_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_NOTIFIER,
                   NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_NOTIFIER_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_GPU_CONTEXT,
                   NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_GPU_CONTEXT_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_PIPE_GPU_BUFFER,
                       NTASI_AGX_HEAP_PRIVATE,
                       NTASI_AGX_G14X_GPU_BUF_SIZE, (uint8_t)pipe);
        agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_PIPE_RING_STATE,
                       NTASI_AGX_HEAP_SHARED,
                       NTASI_AGX_G14X_RING_STATE_ALLOC_SIZE, (uint8_t)pipe);
        agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_PIPE_RING,
                       NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_RING_BYTES,
                       (uint8_t)pipe);
        agxw_queue_add(out, &count, AGXW_QUEUE_ROLE_PIPE_INFO,
                       NTASI_AGX_HEAP_PRIVATE,
                       NTASI_AGX_G14X_QUEUE_INFO_SIZE, (uint8_t)pipe);
    }
}

void agxw_queue_event_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_EVENT_OBJECT_COUNT])
{
    uint32_t count = 0;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(struct agxw_queue_object_spec) *
                       AGXW_QUEUE_EVENT_OBJECT_COUNT);
    agxw_queue_add(out, &count, NTASI_AGX_EVENT_MEMORY_DRIVER_STAMPS,
                   NTASI_AGX_HEAP_SHARED, NTASI_AGX_EVENT_ARRAY_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, NTASI_AGX_EVENT_MEMORY_FIRMWARE_STAMPS,
                   NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_EVENT_ARRAY_SIZE,
                   AGXW_QUEUE_NO_PIPE);
}

void agxw_queue_buffer_plan_build(
    struct agxw_queue_object_spec out[AGXW_QUEUE_BUFFER_OBJECT_COUNT])
{
    uint32_t count = 0;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out) * AGXW_QUEUE_BUFFER_OBJECT_COUNT);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_BLOCK_CONTROL,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_BUFFER_BLOCK_CONTROL_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_COUNTER,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_BUFFER_COUNTER_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_INFO,
                   NTASI_AGX_HEAP_PRIVATE,
                   NTASI_AGX_G14X_BUFFER_INFO_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_KERNEL,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_BUFFER_KERNEL_SIZE,
                   AGXW_QUEUE_NO_PIPE);
    agxw_queue_add(out, &count, AGXW_QUEUE_BUFFER_ROLE_STATS,
                   NTASI_AGX_HEAP_SHARED,
                   NTASI_AGX_G14X_BUFFER_STATS_SIZE,
                   AGXW_QUEUE_NO_PIPE);
}

static void agxw_queue_buffer_vm_add(
    struct agxw_queue_vm_object_spec *out, uint32_t *count,
    uint16_t role, enum ntasi_agx_vm_heap_class heap_class,
    uint64_t size, uint16_t instance)
{
    struct agxw_queue_vm_object_spec *spec = &out[(*count)++];

    memset(spec, 0, sizeof(*spec));
    spec->size = size;
    spec->alignment = NTASI_AGX_VM_HEAP_MIN_ALIGNMENT;
    spec->role = role;
    spec->heap_class = (uint8_t)heap_class;
    spec->instance = instance;
}

void agxw_queue_buffer_vm_plan_build(
    struct agxw_queue_vm_object_spec
        out[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT])
{
    uint32_t count = 0;
    uint32_t block;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out) * AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT);
    agxw_queue_buffer_vm_add(
        out, &count, NTASI_AGX_QUEUE_MEMORY_BUFFER_PAGE_LIST,
        NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE,
        NTASI_AGX_QUEUE_MEMORY_PAGE_LIST_SIZE, 0u);
    agxw_queue_buffer_vm_add(
        out, &count, NTASI_AGX_QUEUE_MEMORY_BUFFER_BLOCK_LIST,
        NTASI_AGX_VM_HEAP_GPU_FW_PRIVATE,
        NTASI_AGX_QUEUE_MEMORY_BLOCK_LIST_SIZE, 0u);
    for (block = 0u; block < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
         block++) {
        agxw_queue_buffer_vm_add(
            out, &count, NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK,
            NTASI_AGX_VM_HEAP_GPU_SHARED,
            NTASI_AGX_QUEUE_MEMORY_TVB_BLOCK_SIZE, (uint16_t)block);
    }
}

static int agxw_queue_view_matches(
    const struct agxw_queue_object_view *view,
    const struct agxw_queue_object_spec *spec)
{
    return view->cpu != NULL && view->dva != 0u &&
           view->size >= spec->size && view->role == spec->role &&
           view->heap_class == spec->heap_class && view->pipe == spec->pipe;
}

static int agxw_queue_vm_view_matches(
    const struct agxw_queue_vm_object_view *view,
    const struct agxw_queue_vm_object_spec *spec)
{
    return view->cpu != NULL && view->dva != 0u &&
           view->size >= spec->size && view->role == spec->role &&
           view->heap_class == spec->heap_class &&
           view->instance == spec->instance;
}

int agxw_queue_firmware_id_reserve(
    uint64_t *next_id, uint32_t *out_id)
{
    uint64_t next;

    if (next_id == NULL || out_id == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    next = *next_id;
    if (next < 2u || next > UINT32_MAX)
        return AGXW_QUEUE_ERR_ID_EXHAUSTED;
    *next_id = next + 1u;
    *out_id = (uint32_t)next;
    return AGXW_QUEUE_OK;
}

int agxw_queue_materialize(
    uint32_t queue_id, uint32_t priority,
    const struct agxw_queue_object_view views[AGXW_QUEUE_OBJECT_COUNT],
    struct agxw_queue_materialized *out)
{
    struct agxw_queue_object_spec specs[AGXW_QUEUE_OBJECT_COUNT];
    struct ntasi_agx_g14x_queue_backing_buffers buffers;
    struct ntasi_agx_g14x_queue_backing_config config;
    uint32_t pipe;
    uint32_t index;
    int result;

    if (views == NULL || out == NULL || queue_id == 0u || priority > 3u)
        return AGXW_QUEUE_ERR_ARGUMENT;
    agxw_queue_plan_build(specs);
    for (index = 0; index < AGXW_QUEUE_OBJECT_COUNT; index++)
        if (!agxw_queue_view_matches(&views[index], &specs[index]))
            return AGXW_QUEUE_ERR_LAYOUT;

    memset(&buffers, 0, sizeof(buffers));
    memset(&config, 0, sizeof(config));
    config.queue_id = queue_id;
    config.priority = priority;
    config.ring_entry_count = NTASI_AGX_G14X_WQ_ENTRY_COUNT;
    config.disable_compute_preemption = true;
    config.notifier_list = views[0].dva;
    config.threshold = views[1].dva;
    config.notifier = views[2].dva;
    config.gpu_context = views[3].dva;
    buffers.notifier_list.data = views[0].cpu;
    buffers.notifier_list.size = views[0].size;
    buffers.threshold.data = views[1].cpu;
    buffers.threshold.size = views[1].size;
    buffers.notifier.data = views[2].cpu;
    buffers.notifier.size = views[2].size;
    buffers.gpu_context.data = views[3].cpu;
    buffers.gpu_context.size = views[3].size;
    for (pipe = 0; pipe < NTASI_AGX_G14X_PIPE_COUNT; pipe++) {
        index = 4u + pipe * 4u;
        config.pipes[pipe].gpu_buf = views[index].dva;
        config.pipes[pipe].ring_state = views[index + 1u].dva;
        config.pipes[pipe].ring = views[index + 2u].dva;
        config.pipes[pipe].queue_info = views[index + 3u].dva;
        buffers.gpu_buf[pipe].data = views[index].cpu;
        buffers.gpu_buf[pipe].size = views[index].size;
        buffers.ring_state[pipe].data = views[index + 1u].cpu;
        buffers.ring_state[pipe].size = views[index + 1u].size;
        buffers.ring[pipe].data = views[index + 2u].cpu;
        buffers.ring[pipe].size = views[index + 2u].size;
        buffers.queue_info[pipe].data = views[index + 3u].cpu;
        buffers.queue_info[pipe].size = views[index + 3u].size;
    }
    result = ntasi_agx_g14x_queue_backing_init(&config, &buffers);
    if (result != NTASI_AGX_QUEUE_BACKING_OK)
        return AGXW_QUEUE_ERR_BACKING;
    out->config = config;
    return AGXW_QUEUE_OK;
}

int agxw_queue_event_materialize(
    const struct agxw_queue_object_view
        views[AGXW_QUEUE_EVENT_OBJECT_COUNT],
    struct ntasi_agx_event_backing_config *out)
{
    struct agxw_queue_object_spec specs[AGXW_QUEUE_EVENT_OBJECT_COUNT];
    struct ntasi_agx_event_backing_buffers buffers;
    struct ntasi_agx_event_backing_config config;
    uint32_t index;

    if (views == NULL || out == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    agxw_queue_event_plan_build(specs);
    for (index = 0; index < AGXW_QUEUE_EVENT_OBJECT_COUNT; index++)
        if (!agxw_queue_view_matches(&views[index], &specs[index]))
            return AGXW_QUEUE_ERR_LAYOUT;
    memset(&config, 0, sizeof(config));
    memset(&buffers, 0, sizeof(buffers));
    config.driver_stamps_dva = views[0].dva;
    config.firmware_stamps_dva = views[1].dva;
    buffers.driver_stamps.data = views[0].cpu;
    buffers.driver_stamps.size = views[0].size;
    buffers.firmware_stamps.data = views[1].cpu;
    buffers.firmware_stamps.size = views[1].size;
    if (ntasi_agx_event_backing_init(&config, &buffers) !=
        NTASI_AGX_EVENT_BACKING_OK)
        return AGXW_QUEUE_ERR_BACKING;
    *out = config;
    return AGXW_QUEUE_OK;
}

int agxw_queue_buffer_materialize(
    const struct agxw_queue_object_view
        global_views[AGXW_QUEUE_BUFFER_OBJECT_COUNT],
    const struct agxw_queue_vm_object_view
        vm_views[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT],
    struct agxw_queue_buffer_materialized *out)
{
    struct agxw_queue_object_spec global_specs[AGXW_QUEUE_BUFFER_OBJECT_COUNT];
    struct agxw_queue_vm_object_spec
        vm_specs[AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT];
    struct ntasi_agx_g14x_buffer_backing_config config;
    struct ntasi_agx_g14x_buffer_backing_buffers buffers;
    uint32_t index;

    if (global_views == NULL || vm_views == NULL || out == NULL)
        return AGXW_QUEUE_ERR_ARGUMENT;
    agxw_queue_buffer_plan_build(global_specs);
    agxw_queue_buffer_vm_plan_build(vm_specs);
    for (index = 0u; index < AGXW_QUEUE_BUFFER_OBJECT_COUNT; index++) {
        if (!agxw_queue_view_matches(&global_views[index],
                                     &global_specs[index]))
            return AGXW_QUEUE_ERR_LAYOUT;
    }
    for (index = 0u; index < AGXW_QUEUE_BUFFER_VM_OBJECT_COUNT; index++) {
        if (!agxw_queue_vm_view_matches(&vm_views[index], &vm_specs[index]))
            return AGXW_QUEUE_ERR_LAYOUT;
    }

    memset(&config, 0, sizeof(config));
    memset(&buffers, 0, sizeof(buffers));
    config.block_control = global_views[0].dva;
    config.counter = global_views[1].dva;
    buffers.block_control.data = global_views[0].cpu;
    buffers.block_control.size = global_views[0].size;
    buffers.counter.data = global_views[1].cpu;
    buffers.counter.size = global_views[1].size;
    buffers.info.data = global_views[2].cpu;
    buffers.info.size = global_views[2].size;
    buffers.kernel_buffer.data = global_views[3].cpu;
    buffers.kernel_buffer.size = global_views[3].size;
    buffers.stats.data = global_views[4].cpu;
    buffers.stats.size = global_views[4].size;
    config.page_list = vm_views[0].dva;
    config.block_list = vm_views[1].dva;
    buffers.page_list.data = vm_views[0].cpu;
    buffers.page_list.size = vm_views[0].size;
    buffers.block_list.data = vm_views[1].cpu;
    buffers.block_list.size = vm_views[1].size;
    for (index = 0u; index < NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
         index++)
        config.tvb_blocks[index] = vm_views[index + 2u].dva;

    if (ntasi_agx_g14x_buffer_backing_init(&config, &buffers) !=
        NTASI_AGX_BUFFER_BACKING_OK)
        return AGXW_QUEUE_ERR_BACKING;
    memset(out, 0, sizeof(*out));
    out->config = config;
    out->info_dva = global_views[2].dva;
    out->kernel_dva = global_views[3].dva;
    out->stats_dva = global_views[4].dva;
    out->tvb_block_count = NTASI_AGX_QUEUE_MEMORY_INITIAL_TVB_BLOCKS;
    return AGXW_QUEUE_OK;
}
