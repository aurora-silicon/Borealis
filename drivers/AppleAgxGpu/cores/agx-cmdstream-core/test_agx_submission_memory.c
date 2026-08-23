/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_submission_memory.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-submission-memory: FAIL: %s\n", what);
        exit(1);
    }
}

static struct ntasi_kmd_uapi_cmd_render valid_render(void)
{
    struct ntasi_kmd_uapi_cmd_render render;

    memset(&render, 0, sizeof(render));
    render.width_px = 1920;
    render.height_px = 1080;
    render.layers = 1;
    render.utile_width_px = 32;
    render.utile_height_px = 32;
    render.samples = 1;
    render.sample_size_B = 4;
    return render;
}

static struct ntasi_agx_submission_memory_plan *new_plan(void)
{
    struct ntasi_agx_submission_memory_plan *plan = calloc(1, sizeof(*plan));

    check(plan != NULL, "allocate plan fixture");
    return plan;
}

static void check_global(
    const struct ntasi_agx_submission_global_spec *spec,
    uint16_t role, enum ntasi_agx_heap_class heap_class, uint64_t size,
    uint16_t command_index)
{
    check(spec->role == role && spec->heap_class == (uint8_t)heap_class &&
              spec->size == size && spec->alignment == 0x80 &&
              spec->command_index == command_index,
          "global allocation role/class/size/alignment/index");
}

static void check_vm(const struct ntasi_agx_submission_vm_spec *spec,
                     uint16_t role,
                     enum ntasi_agx_vm_memory_class memory_class,
                     enum ntasi_agx_submission_memory_lifetime lifetime,
                     uint64_t size, uint16_t command_index)
{
    check(spec->role == role &&
              spec->memory_class == (uint8_t)memory_class &&
              spec->lifetime == (uint8_t)lifetime &&
              spec->size == size &&
              spec->alignment == NTASI_AGX_VM_MIN_ALIGNMENT &&
              spec->command_index == command_index,
          "VM allocation role/class/size/alignment/index");
}

static void test_compute(void)
{
    struct ntasi_agx_submit_plan submit;
    struct ntasi_agx_submission_memory_options options;
    struct ntasi_agx_submission_memory_plan *plan = new_plan();

    memset(&submit, 0, sizeof(submit));
    memset(&options, 0, sizeof(options));
    submit.hardware_command_count = 1;
    submit.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    submit.commands[0].payload.compute.ts.start.handle = 7;
    submit.commands[0].explicit_barrier_mask = 3;
    options.measured_clusters = 2;

    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build compute allocation plan");
    check(plan->command_count == 1 && plan->global_count == 5 &&
              plan->vm_count == 1 && plan->final_tpc_size == 0,
          "compute plan totals");
    check(plan->commands[0].global_first == 0 &&
              plan->commands[0].global_count == 5 &&
              plan->commands[0].vm_first == 0 &&
              plan->commands[0].vm_count == 1 &&
              plan->commands[0].has_compute_timestamps &&
              plan->commands[0].explicit_barrier_mask == 3,
          "compute command allocation slice");
    check_global(&plan->global[0], NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER,
                 NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_BARRIER_SIZE, 0);
    check_global(&plan->global[1], NTASI_AGX_MEMORY_EXPLICIT_CDM_BARRIER,
                 NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_BARRIER_SIZE, 0);
    check_global(&plan->global[2], NTASI_AGX_MEMORY_COMPUTE_WORK,
                 NTASI_AGX_HEAP_GPU_RO, NTASI_AGX_G14X_COMPUTE_WORK_SIZE, 0);
    check_global(&plan->global[3], NTASI_AGX_MEMORY_COMPUTE_MICROSEQ,
                 NTASI_AGX_HEAP_PRIVATE,
                 NTASI_AGX_G14X_COMPUTE_MICROSEQ_TS_SIZE, 0);
    check_global(&plan->global[4], NTASI_AGX_MEMORY_COMPUTE_TIMESTAMPS,
                 NTASI_AGX_HEAP_SHARED,
                 NTASI_AGX_G14X_COMPUTE_TIMESTAMPS_SIZE, 0);
    check_vm(&plan->vm[0], NTASI_AGX_MEMORY_COMPUTE_PREEMPT,
             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
             NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
             NTASI_AGX_T6020_COMPUTE_PREEMPT_SIZE, 0);
    free(plan);
}

static void test_render(void)
{
    struct ntasi_agx_submit_plan submit;
    struct ntasi_agx_submission_memory_options options;
    struct ntasi_agx_submission_memory_plan *plan = new_plan();
    const struct ntasi_agx_g14x_render_tile_info *tile;

    memset(&submit, 0, sizeof(submit));
    memset(&options, 0, sizeof(options));
    submit.hardware_command_count = 1;
    submit.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    submit.commands[0].payload.render = valid_render();
    submit.commands[0].payload.render.ts_vtx.end.handle = 9;
    submit.commands[0].explicit_barrier_mask = 1;
    options.measured_clusters = 2;
    options.init_buffer_mask = 1;

    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build clustered render allocation plan");
    tile = &plan->commands[0].tile_info;
    check(plan->command_count == 1 && plan->global_count == 10 &&
              plan->vm_count == 8 && plan->final_tpc_size == 0xc000,
          "render plan totals");
    check(plan->commands[0].global_first == 0 &&
              plan->commands[0].global_count == 10 &&
              plan->commands[0].vm_first == 0 &&
              plan->commands[0].vm_count == 8 &&
              plan->commands[0].has_vertex_timestamps &&
              !plan->commands[0].has_fragment_timestamps &&
              plan->commands[0].emit_init_buffer &&
              plan->commands[0].explicit_barrier_mask == 1 && tile->clustering,
          "render command allocation slice and flags");
    check_global(&plan->global[0], NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER,
                 NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_BARRIER_SIZE, 0);
    check_global(&plan->global[1], NTASI_AGX_MEMORY_RENDER_INTERNAL_BARRIER,
                 NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_BARRIER_SIZE, 0);
    check_global(&plan->global[2], NTASI_AGX_MEMORY_RENDER_TIMESTAMPS,
                 NTASI_AGX_HEAP_SHARED,
                 NTASI_AGX_G14X_RENDER_TIMESTAMPS_SIZE, 0);
    check_global(&plan->global[3], NTASI_AGX_MEMORY_FRAGMENT_WORK,
                 NTASI_AGX_HEAP_GPU_RO, NTASI_AGX_G14X_FRAGMENT_WORK_SIZE, 0);
    check_global(&plan->global[4], NTASI_AGX_MEMORY_FRAGMENT_MICROSEQ,
                 NTASI_AGX_HEAP_PRIVATE,
                 NTASI_AGX_G14X_FRAGMENT_MICROSEQ_SIZE, 0);
    check_global(&plan->global[5], NTASI_AGX_MEMORY_VERTEX_WORK,
                 NTASI_AGX_HEAP_GPU_RO, NTASI_AGX_G14X_VERTEX_WORK_SIZE, 0);
    check_global(&plan->global[6], NTASI_AGX_MEMORY_VERTEX_MICROSEQ,
                 NTASI_AGX_HEAP_PRIVATE,
                 NTASI_AGX_G14X_VERTEX_MICROSEQ_TS_SIZE, 0);
    check_global(&plan->global[7], NTASI_AGX_MEMORY_INIT_BUFFER,
                 NTASI_AGX_HEAP_PRIVATE, NTASI_AGX_G14X_INIT_BUFFER_SIZE, 0);
    check_global(&plan->global[8], NTASI_AGX_MEMORY_SCENE,
                 NTASI_AGX_HEAP_SHARED, NTASI_AGX_G14X_SCENE_SIZE, 0);
    check_global(&plan->global[9], NTASI_AGX_MEMORY_CONTROL_WORD,
                 NTASI_AGX_HEAP_GPU_SHARED, sizeof(uint32_t), 0);
    check_vm(&plan->vm[0], NTASI_AGX_MEMORY_USER_BUFFER,
             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
             NTASI_AGX_MEMORY_LIFETIME_SUBMISSION, 0x10080, 0);
    check_vm(&plan->vm[1], NTASI_AGX_MEMORY_TVB_HEAPMETA,
             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
             NTASI_AGX_MEMORY_LIFETIME_SUBMISSION, tile->heapmeta_size, 0);
    check_vm(&plan->vm[2], NTASI_AGX_MEMORY_TVB_TILEMAP,
             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
             NTASI_AGX_MEMORY_LIFETIME_SUBMISSION, tile->tilemap_size, 0);
    check_vm(&plan->vm[3], NTASI_AGX_MEMORY_RENDER_PREEMPT,
             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
             NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
             NTASI_AGX_T6020_RENDER_PREEMPT_SIZE, 0);
    check_vm(&plan->vm[4], NTASI_AGX_MEMORY_TPC,
             NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW,
             NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER,
             tile->tpc_allocation_size, 0);
    check_vm(&plan->vm[5], NTASI_AGX_MEMORY_CLUSTER_TILEMAPS,
             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
             NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
             tile->cluster_tilemaps_size, 0);
    check_vm(&plan->vm[6], NTASI_AGX_MEMORY_CLUSTER_META,
             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
             NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
             tile->cluster_meta_size, 0);
    check_vm(&plan->vm[7], NTASI_AGX_MEMORY_AUX_FB,
             NTASI_AGX_VM_MEMORY_GPU_SHARED_RW,
             NTASI_AGX_MEMORY_LIFETIME_SUBMISSION,
             NTASI_AGX_G14X_AUX_FB_SIZE, 0);
    free(plan);
}

static void test_tpc_reuse_and_nonclustering(void)
{
    struct ntasi_agx_submit_plan submit;
    struct ntasi_agx_submission_memory_options options;
    struct ntasi_agx_submission_memory_plan *plan = new_plan();
    uint32_t i;
    uint32_t tpc_count;
    uint32_t cluster_count;

    memset(&submit, 0, sizeof(submit));
    memset(&options, 0, sizeof(options));
    submit.hardware_command_count = 2;
    for (i = 0; i < 2; i++) {
        submit.commands[i].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
        submit.commands[i].payload.render = valid_render();
    }
    options.measured_clusters = 2;
    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build repeated render plan");
    tpc_count = 0;
    for (i = 0; i < plan->vm_count; i++)
        if (plan->vm[i].role == NTASI_AGX_MEMORY_TPC) {
            check(plan->vm[i].lifetime ==
                      NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER,
                  "TPC is retained by the queue buffer across submissions");
            tpc_count++;
        }
    check(plan->global_count == 16 && plan->vm_count == 15 &&
              tpc_count == 1 && plan->final_tpc_size == 0xc000 &&
              plan->commands[0].vm_count == 8 &&
              plan->commands[1].vm_count == 7,
          "TPC capacity grows once and is reused");

    options.existing_tpc_size = 0xc000;
    options.debug_disable_clustering = true;
    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build nonclustered plan with existing TPC");
    tpc_count = 0;
    cluster_count = 0;
    for (i = 0; i < plan->vm_count; i++)
        if (plan->vm[i].role == NTASI_AGX_MEMORY_TPC)
            tpc_count++;
        else if (plan->vm[i].role == NTASI_AGX_MEMORY_CLUSTER_TILEMAPS ||
                 plan->vm[i].role == NTASI_AGX_MEMORY_CLUSTER_META)
            cluster_count++;
    check(plan->vm_count == 14 && tpc_count == 0 && cluster_count == 4 &&
              plan->final_tpc_size == 0xc000 &&
              !plan->commands[0].tile_info.clustering,
          "disabled clustering retains physical cluster buffers and reuses TPC");
    free(plan);
}

static void test_tpc_preallocates_submission_maximum(void)
{
    struct ntasi_agx_submit_plan submit;
    struct ntasi_agx_submission_memory_options options;
    struct ntasi_agx_submission_memory_plan *plan = new_plan();
    uint32_t tpc_count = 0;

    memset(&submit, 0, sizeof(submit));
    memset(&options, 0, sizeof(options));
    submit.hardware_command_count = 2;
    submit.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    submit.commands[0].payload.render = valid_render();
    submit.commands[0].payload.render.width_px = 1;
    submit.commands[0].payload.render.height_px = 1;
    submit.commands[1].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    submit.commands[1].payload.render = valid_render();
    options.measured_clusters = 2;

    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build monotonically growing TPC plan");
    for (uint32_t i = 0; i < plan->vm_count; i++) {
        if (plan->vm[i].role != NTASI_AGX_MEMORY_TPC)
            continue;
        tpc_count++;
        check(plan->vm[i].command_index == 0 &&
                  plan->vm[i].size ==
                      plan->commands[1].tile_info.tpc_allocation_size,
              "first growth preallocates the submission maximum TPC");
    }
    check(tpc_count == 1 && plan->final_tpc_size == 0xc000,
          "one retained TPC generation covers all commands");
    free(plan);
}

static void test_failures_are_atomic(void)
{
    struct ntasi_agx_submit_plan submit;
    struct ntasi_agx_submission_memory_options options;
    struct ntasi_agx_submission_memory_plan *plan = new_plan();
    unsigned char *bytes = (unsigned char *)plan;

    memset(&submit, 0, sizeof(submit));
    memset(&options, 0, sizeof(options));
    memset(plan, 0xa5, sizeof(*plan));
    submit.hardware_command_count = 1;
    submit.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    submit.commands[0].payload.render = valid_render();
    submit.commands[0].payload.render.width_px = 0;
    options.measured_clusters = 2;
    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_ERR_RENDER,
          "reject invalid render geometry");
    check(bytes[0] == 0xa5 && bytes[sizeof(*plan) - 1] == 0xa5,
          "render validation failure leaves output untouched");

    submit.commands[0].cmd_type = 0xffff;
    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_ERR_COMMAND,
          "reject unsupported hardware command");
    check(bytes[0] == 0xa5 && bytes[sizeof(*plan) - 1] == 0xa5,
          "command validation failure leaves output untouched");

    submit.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    options.init_buffer_mask = 2;
    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_ERR_ARGUMENT,
          "reject init bit beyond command count");
    check(bytes[0] == 0xa5 && bytes[sizeof(*plan) - 1] == 0xa5,
          "option validation failure leaves output untouched");
    free(plan);
}

static void test_maximum_render_submission(void)
{
    struct ntasi_agx_submit_plan submit;
    struct ntasi_agx_submission_memory_options options;
    struct ntasi_agx_submission_memory_plan *plan = new_plan();
    uint32_t i;

    memset(&submit, 0, sizeof(submit));
    memset(&options, 0, sizeof(options));
    submit.hardware_command_count = NTASI_AGX_SUBMIT_MAX_HW_COMMANDS;
    for (i = 0; i < submit.hardware_command_count; i++) {
        submit.commands[i].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
        submit.commands[i].payload.render = valid_render();
    }
    options.measured_clusters = 2;
    options.init_buffer_mask = UINT64_MAX;
    check(ntasi_agx_submission_memory_plan_build(&submit, &options, plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build 64-command all-init render plan without shift overflow");
    check(plan->global_count == 576 && plan->vm_count == 449 &&
              plan->commands[63].global_first == 567 &&
              plan->commands[63].global_count == 9 &&
              plan->commands[63].vm_count == 7,
          "maximum render submission counts fit fixed capacities");
    free(plan);
}

int main(void)
{
    test_compute();
    test_render();
    test_tpc_reuse_and_nonclustering();
    test_tpc_preallocates_submission_maximum();
    test_failures_are_atomic();
    test_maximum_render_submission();
    printf("agx-submission-memory: all tests passed\n");
    return 0;
}
