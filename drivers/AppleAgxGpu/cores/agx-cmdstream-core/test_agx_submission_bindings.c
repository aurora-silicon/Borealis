/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_submission_bindings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct binding_fixture {
    struct ntasi_agx_submission_memory_plan plan;
    struct ntasi_agx_submission_binding
        global[NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS];
    struct ntasi_agx_submission_indexed_binding
        vm[NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS];
    struct ntasi_agx_submission_binding tpc;
    struct ntasi_agx_submission_binding_set result;
    uint32_t vm_count;
};

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("agx-submission-bindings: FAIL: %s\n", what);
        exit(1);
    }
}

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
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

static struct binding_fixture *new_fixture(bool render, bool existing_tpc)
{
    struct binding_fixture *fixture = calloc(1, sizeof(*fixture));
    struct ntasi_agx_submit_plan *submit = calloc(1, sizeof(*submit));
    struct ntasi_agx_submission_memory_options options;
    uint64_t global_dva = UINT64_C(0x100000000);
    uintptr_t global_cpu = UINT64_C(0x1000000000);
    uint64_t vm_dva = UINT64_C(0x200000000);
    uintptr_t vm_cpu = UINT64_C(0x2000000000);

    check(fixture != NULL && submit != NULL, "allocate fixture");
    memset(&options, 0, sizeof(options));
    submit->hardware_command_count = render ? 2 : 1;
    if (render) {
        submit->commands[0].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
        submit->commands[0].payload.render = valid_render();
        submit->commands[1].cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
        options.init_buffer_mask = 1;
        options.existing_tpc_size = existing_tpc ? 0xc000 : 0;
    } else {
        submit->commands[0].cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    }
    options.measured_clusters = 2;
    check(ntasi_agx_submission_memory_plan_build(
              submit, &options, &fixture->plan) ==
              NTASI_AGX_SUBMISSION_MEMORY_OK,
          "build fixture memory plan");
    free(submit);

    for (uint32_t i = 0; i < fixture->plan.global_count; i++) {
        const struct ntasi_agx_submission_global_spec *spec =
            &fixture->plan.global[i];
        struct ntasi_agx_submission_binding *binding = &fixture->global[i];
        uint64_t reserved = align_up(spec->size, UINT64_C(0x8000));

        global_dva = align_up(global_dva, spec->alignment);
        global_cpu = (uintptr_t)align_up(global_cpu, spec->alignment);
        binding->dva = global_dva;
        binding->reserved_size = reserved;
        binding->size = spec->size;
        binding->cpu_address = global_cpu;
        binding->role = spec->role;
        binding->command_index = spec->command_index;
        binding->memory_class = spec->heap_class;
        binding->lifetime = NTASI_AGX_MEMORY_LIFETIME_SUBMISSION;
        global_dva += reserved + UINT64_C(0x8000);
        global_cpu += (uintptr_t)(reserved + UINT64_C(0x8000));
    }
    for (uint32_t i = 0; i < fixture->plan.vm_count; i++) {
        const struct ntasi_agx_submission_vm_spec *spec = &fixture->plan.vm[i];
        struct ntasi_agx_submission_indexed_binding *indexed;
        struct ntasi_agx_submission_binding *binding;
        uint64_t reserved;

        if (spec->lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION)
            continue;
        indexed = &fixture->vm[fixture->vm_count++];
        indexed->plan_index = (uint16_t)i;
        binding = &indexed->binding;
        reserved = align_up(spec->size, NTASI_AGX_VM_MIN_ALIGNMENT);
        vm_dva = align_up(vm_dva, spec->alignment);
        vm_cpu = (uintptr_t)align_up(vm_cpu, spec->alignment);
        binding->dva = vm_dva;
        binding->reserved_size = reserved;
        binding->size = spec->size;
        binding->cpu_address = vm_cpu;
        binding->role = spec->role;
        binding->command_index = spec->command_index;
        binding->memory_class = spec->memory_class;
        binding->lifetime = spec->lifetime;
        vm_dva += reserved + UINT64_C(0x8000);
        vm_cpu += (uintptr_t)(reserved + UINT64_C(0x8000));
    }
    fixture->tpc.dva = UINT64_C(0x300000000);
    fixture->tpc.reserved_size =
        align_up(fixture->plan.final_tpc_size, NTASI_AGX_VM_MIN_ALIGNMENT);
    fixture->tpc.size = fixture->plan.final_tpc_size;
    fixture->tpc.cpu_address = UINT64_C(0x3000000000);
    fixture->tpc.role = NTASI_AGX_MEMORY_TPC;
    fixture->tpc.command_index = 0;
    fixture->tpc.memory_class = NTASI_AGX_VM_MEMORY_GPU_FW_PRIVATE_RW;
    fixture->tpc.lifetime = NTASI_AGX_MEMORY_LIFETIME_QUEUE_BUFFER;
    return fixture;
}

static int build_fixture(struct binding_fixture *fixture,
                         const struct ntasi_agx_submission_binding *tpc)
{
    return ntasi_agx_submission_binding_set_build(
        &fixture->plan, fixture->global, fixture->plan.global_count,
        fixture->vm, fixture->vm_count, tpc, &fixture->result);
}

static void fill_sentinel(struct ntasi_agx_submission_binding_set *set)
{
    memset(set, 0xa5, sizeof(*set));
}

static void check_sentinel(const struct ntasi_agx_submission_binding_set *set,
                           const char *what)
{
    const unsigned char *bytes = (const unsigned char *)set;

    for (size_t i = 0; i < sizeof(*set); i++)
        check(bytes[i] == 0xa5, what);
}

static void test_render_and_compute_bindings(bool existing_tpc)
{
    struct binding_fixture *fixture = new_fixture(true, existing_tpc);
    struct ntasi_agx_submission_binding found;
    uint32_t planned_tpc = 0;

    for (uint32_t i = 0; i < fixture->plan.vm_count; i++)
        if (fixture->plan.vm[i].role == NTASI_AGX_MEMORY_TPC)
            planned_tpc++;
    check(planned_tpc == (existing_tpc ? 0u : 1u),
          "fixture selects new or retained TPC generation");
    check(build_fixture(fixture, &fixture->tpc) ==
              NTASI_AGX_SUBMISSION_BINDINGS_OK,
          "bind mixed render/compute submission");
    check(fixture->result.command_count == 2 &&
              fixture->result.global_count == fixture->plan.global_count &&
              fixture->result.vm_count == fixture->vm_count &&
              fixture->result.has_tpc &&
              fixture->result.render_command_mask == 1,
          "binding set records exact counts and render mask");
    check(ntasi_agx_submission_binding_find(
              &fixture->result, 0, NTASI_AGX_MEMORY_FRAGMENT_WORK, &found) ==
              NTASI_AGX_SUBMISSION_BINDINGS_OK &&
              found.role == NTASI_AGX_MEMORY_FRAGMENT_WORK &&
              found.command_index == 0,
          "find render global role");
    check(ntasi_agx_submission_binding_find(
              &fixture->result, 0, NTASI_AGX_MEMORY_TVB_TILEMAP, &found) ==
              NTASI_AGX_SUBMISSION_BINDINGS_OK &&
              found.role == NTASI_AGX_MEMORY_TVB_TILEMAP,
          "find indexed render VM role");
    check(ntasi_agx_submission_binding_find(
              &fixture->result, 0, NTASI_AGX_MEMORY_TPC, &found) ==
              NTASI_AGX_SUBMISSION_BINDINGS_OK &&
              found.dva == fixture->tpc.dva && found.command_index == 0,
          "find queue-owned TPC for render command");
    check(ntasi_agx_submission_binding_find(
              &fixture->result, 1, NTASI_AGX_MEMORY_TPC, &found) ==
              NTASI_AGX_SUBMISSION_BINDINGS_ERR_NOT_FOUND,
          "do not expose TPC to compute command");
    check(ntasi_agx_submission_binding_find(
              &fixture->result, 1, NTASI_AGX_MEMORY_COMPUTE_PREEMPT, &found) ==
              NTASI_AGX_SUBMISSION_BINDINGS_OK && found.command_index == 1,
          "find compute VM role");
    check(ntasi_agx_submission_binding_find(
              &fixture->result, 0, NTASI_AGX_MEMORY_COMPUTE_WORK, &found) ==
              NTASI_AGX_SUBMISSION_BINDINGS_ERR_NOT_FOUND,
          "reject role absent from command");
    free(fixture);
}

static void test_compute_without_tpc(void)
{
    struct binding_fixture *fixture = new_fixture(false, false);

    check(fixture->plan.final_tpc_size == 0 && fixture->vm_count == 1,
          "compute fixture has no TPC");
    check(build_fixture(fixture, NULL) == NTASI_AGX_SUBMISSION_BINDINGS_OK &&
              !fixture->result.has_tpc &&
              fixture->result.render_command_mask == 0,
          "bind compute-only submission without TPC");
    free(fixture);
}

static void test_cpu_mapping_alignment_is_not_gpu_va_alignment(void)
{
    struct binding_fixture *fixture = new_fixture(true, false);

    /* Windows maps an MDL at host PAGE_SIZE alignment.  The allocator then
     * adds the GPU-heap offset to that CPU view.  The DVA remains 32-KiB
     * aligned as required by firmware, but the unrelated CPU view is not
     * guaranteed to carry that alignment.  Materialization accesses these
     * mappings as byte buffers, so rejecting the valid DVA on account of its
     * CPU alias prevents render on otherwise-correct backing. */
    for (uint32_t i = 0; i < fixture->plan.global_count; i++)
        fixture->global[i].cpu_address += UINT64_C(0x1000);
    for (uint32_t i = 0; i < fixture->vm_count; i++)
        fixture->vm[i].binding.cpu_address += UINT64_C(0x1000);
    fixture->tpc.cpu_address += UINT64_C(0x1000);

    check(build_fixture(fixture, &fixture->tpc) ==
              NTASI_AGX_SUBMISSION_BINDINGS_OK,
          "accept page-aligned CPU aliases for GPU-aligned allocations");
    free(fixture);
}

static void test_failures_are_atomic(void)
{
    struct binding_fixture *fixture = new_fixture(true, false);
    uint16_t role;
    uint16_t plan_index;
    uint64_t alignment;
    uint64_t dva;
    uint64_t size;

    fill_sentinel(&fixture->result);
    role = fixture->global[0].role;
    fixture->global[0].role = NTASI_AGX_MEMORY_COMPUTE_WORK;
    check(build_fixture(fixture, &fixture->tpc) ==
              NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH,
          "reject global binding role mismatch");
    check_sentinel(&fixture->result, "role failure leaves output untouched");
    fixture->global[0].role = role;

    fill_sentinel(&fixture->result);
    alignment = fixture->plan.global[0].alignment;
    fixture->plan.global[0].alignment = 0;
    check(build_fixture(fixture, &fixture->tpc) ==
              NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH,
          "reject malformed zero alignment without underflow");
    check_sentinel(&fixture->result,
                   "malformed plan leaves output untouched");
    fixture->plan.global[0].alignment = alignment;

    fill_sentinel(&fixture->result);
    plan_index = fixture->vm[1].plan_index;
    fixture->vm[1].plan_index = fixture->vm[0].plan_index;
    check(build_fixture(fixture, &fixture->tpc) ==
              NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH,
          "reject duplicate VM plan index");
    check_sentinel(&fixture->result,
                   "duplicate index leaves output untouched");
    fixture->vm[1].plan_index = plan_index;

    fill_sentinel(&fixture->result);
    dva = fixture->vm[1].binding.dva;
    fixture->vm[1].binding.dva = fixture->vm[0].binding.dva;
    check(build_fixture(fixture, &fixture->tpc) ==
              NTASI_AGX_SUBMISSION_BINDINGS_ERR_OVERLAP,
          "reject overlapping VM DVA ranges");
    check_sentinel(&fixture->result, "overlap leaves output untouched");
    fixture->vm[1].binding.dva = dva;

    fill_sentinel(&fixture->result);
    size = fixture->tpc.size;
    fixture->tpc.size = NTASI_AGX_VM_MIN_ALIGNMENT;
    check(build_fixture(fixture, &fixture->tpc) ==
              NTASI_AGX_SUBMISSION_BINDINGS_ERR_MISMATCH,
          "reject undersized queue TPC generation");
    check_sentinel(&fixture->result,
                   "undersized TPC leaves output untouched");
    fixture->tpc.size = size;

    fill_sentinel(&fixture->result);
    dva = fixture->tpc.dva;
    fixture->tpc.dva = fixture->global[0].dva;
    check(build_fixture(fixture, &fixture->tpc) ==
              NTASI_AGX_SUBMISSION_BINDINGS_ERR_OVERLAP,
          "reject TPC overlap with global allocation");
    check_sentinel(&fixture->result, "TPC overlap leaves output untouched");
    fixture->tpc.dva = dva;

    fill_sentinel(&fixture->result);
    check(ntasi_agx_submission_binding_set_build(
              &fixture->plan, fixture->global, fixture->plan.global_count,
              fixture->vm, fixture->vm_count - 1, &fixture->tpc,
              &fixture->result) == NTASI_AGX_SUBMISSION_BINDINGS_ERR_COUNT,
          "reject incomplete submission VM set");
    check_sentinel(&fixture->result, "count failure leaves output untouched");
    free(fixture);
}

int main(void)
{
    test_render_and_compute_bindings(false);
    test_render_and_compute_bindings(true);
    test_compute_without_tpc();
    test_cpu_mapping_alignment_is_not_gpu_va_alignment();
    test_failures_are_atomic();
    printf("agx-submission-bindings: all tests passed\n");
    return 0;
}
