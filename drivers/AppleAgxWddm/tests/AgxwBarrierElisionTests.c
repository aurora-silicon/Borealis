/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include "agxw_barrier_elision.h"

#include "agx_submission_bindings.h"
#include "agx_submission_materialize.h"
#include "agx_submission_memory.h"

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

struct policy_fixture {
    struct ntasi_agx_submit_plan plan;
    struct ntasi_agx_queue_store queues;
    struct agxw_barrier_source_snapshot snapshot;
    struct agxw_barrier_terminal_receipt receipt;
};

static void policy_fixture_init(struct policy_fixture *fixture)
{
    struct ntasi_agx_queue_state *queue;

    memset(fixture, 0, sizeof(*fixture));
    fixture->plan.hardware_command_count = 1u;
    fixture->plan.command_count[2] = 2u;
    fixture->plan.event_count[2] = 1u;
    fixture->plan.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_COMPUTE;
    fixture->plan.commands[0].explicit_barrier_mask = 1u;
    fixture->plan.commands[0].explicit_barrier_index[0] = 0u;

    queue = &fixture->queues.queues[6];
    queue->in_use = true;
    queue->generation = 3u;
    queue->prepared_record = NTASI_AGX_QUEUE_NO_RECORD;
    queue->live_records = 1u;
    queue->pipes[1].event_slot = 5u;
    queue->pipes[1].submitted_stamp = UINT32_C(0xffffff80);
    queue->pipes[1].completed_stamp = UINT32_C(0x00000080);
    fixture->queues.slots[5].in_use = true;
    fixture->queues.slots[5].queue_id = 7u;
    fixture->queues.slots[5].queue_generation = 3u;
    fixture->queues.slots[5].pipe = 1u;

    fixture->snapshot.backing_invalidated = true;
    fixture->snapshot.source_pipe = 1u;
    fixture->snapshot.source_slot = 5u;
    fixture->snapshot.source_queue_id = 7u;
    fixture->snapshot.source_queue_generation = 3u;
    fixture->snapshot.source_target_stamp = UINT32_C(0xffffff80);
    fixture->snapshot.driver_stamp = UINT32_C(0x00000080);
    fixture->snapshot.firmware_stamp = UINT32_C(0x00000180);
    check(agxw_barrier_terminal_receipt_publish(
              &fixture->receipt, UINT64_C(42), UINT32_C(0x1234), 7u, 3u,
              UINT32_C(0xffffff80), 1u, true, true, true, false),
          "successful post-notify commit publishes terminal receipt");
    fixture->snapshot.source_terminal_token = fixture->receipt.token;
    fixture->snapshot.source_scheduler_fence_id =
        fixture->receipt.scheduler_fence_id;
}

static enum agxw_barrier_elision_reason apply_kind(
    struct policy_fixture *fixture, uint32_t kind)
{
    enum agxw_barrier_elision_reason reason =
        AGXW_BARRIER_ELISION_REASON_NONE;

    (void)agxw_barrier_elision_apply(
        &fixture->plan, 0u, kind, &fixture->snapshot,
        &fixture->queues, &fixture->receipt, &reason);
    return reason;
}

static enum agxw_barrier_elision_reason apply(struct policy_fixture *fixture)
{
    return apply_kind(fixture, 0u);
}

static void test_exact_proof(void)
{
    struct policy_fixture fixture;
    enum agxw_barrier_elision_reason reason;

    policy_fixture_init(&fixture);
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_ELIDED &&
              fixture.plan.commands[0].explicit_barrier_mask == 0u &&
              fixture.plan.command_count[2] == 1u,
          "paired wrap-safe stamps plus exact retired terminal elide");

    policy_fixture_init(&fixture);
    fixture.snapshot.backing_invalidated = false;
    reason = apply(&fixture);
    check(reason ==
              AGXW_BARRIER_ELISION_REASON_BACKING_NOT_INVALIDATED &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u &&
              fixture.plan.command_count[2] == 2u,
          "missing cache invalidation preserves plan exactly");

    policy_fixture_init(&fixture);
    fixture.snapshot.driver_stamp = UINT32_C(0xfffffe80);
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_STAMPS_NOT_REACHED &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "shared DRIVER stamp alone can veto elision");

    policy_fixture_init(&fixture);
    fixture.snapshot.firmware_stamp = UINT32_C(0xfffffe80);
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_STAMPS_NOT_REACHED &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "private firmware stamp alone can veto elision");

    policy_fixture_init(&fixture);
    fixture.queues.slots[5].queue_generation = 4u;
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_SOURCE_IDENTITY &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "reused slot generation preserves stale dependency");

    policy_fixture_init(&fixture);
    fixture.queues.slots[5].pipe = 2u;
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_SOURCE_IDENTITY &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "slot pipe-owner mismatch preserves dependency");

    policy_fixture_init(&fixture);
    fixture.receipt.valid = false;
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_SOURCE_NOT_RETIRED &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "missing post-commit scheduler receipt preserves dependency");

    policy_fixture_init(&fixture);
    fixture.receipt.token++;
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_SOURCE_NOT_RETIRED &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "stale terminal token preserves dependency");

    policy_fixture_init(&fixture);
    fixture.receipt.scheduler_fence_id++;
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_SOURCE_NOT_RETIRED &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "stale scheduler fence preserves dependency");

    policy_fixture_init(&fixture);
    fixture.receipt.target_stamp = UINT32_C(0xfffffe80);
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_SOURCE_NOT_RETIRED &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "stale terminal target preserves dependency");

    policy_fixture_init(&fixture);
    fixture.receipt.queue_generation++;
    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_SOURCE_NOT_RETIRED &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "stale receipt generation preserves dependency");

    policy_fixture_init(&fixture);
    fixture.plan.commands[0].explicit_barrier_index[0] = 1u;
    reason = apply(&fixture);
    check(reason ==
              AGXW_BARRIER_ELISION_REASON_NOT_PRIOR_SUBMISSION &&
              fixture.plan.commands[0].explicit_barrier_mask == 1u,
          "same-submit barrier is never eligible");

    /* The live failure shape is compute -> CPU Map -> render: a CDM source
     * dependency removed from the destination vertex ring. */
    policy_fixture_init(&fixture);
    fixture.plan.commands[0].cmd_type = NTASI_KMD_UAPI_CMD_RENDER;
    fixture.plan.commands[0].explicit_barrier_mask = 2u;
    fixture.plan.commands[0].explicit_barrier_index[1] = 0u;
    fixture.plan.command_count[2] = 0u;
    fixture.plan.event_count[2] = 0u;
    fixture.plan.command_count[0] = 2u;
    fixture.plan.command_count[1] = 2u;
    fixture.plan.event_count[0] = 1u;
    fixture.plan.event_count[1] = 1u;
    fixture.queues.queues[6].pipes[1].event_slot =
        NTASI_AGX_QUEUE_NO_SLOT;
    fixture.queues.queues[6].pipes[2] =
        fixture.queues.queues[6].pipes[1];
    fixture.queues.queues[6].pipes[2].event_slot = 5u;
    fixture.queues.queues[6].pipes[2].submitted_stamp =
        UINT32_C(0xffffff80);
    fixture.queues.queues[6].pipes[2].completed_stamp =
        UINT32_C(0x00000080);
    fixture.queues.slots[5].pipe = 2u;
    fixture.snapshot.source_pipe = 2u;
    check(agxw_barrier_terminal_receipt_publish(
              &fixture.receipt, UINT64_C(42), UINT32_C(0x1234), 7u, 3u,
              UINT32_C(0xffffff80), 2u, true, true, true, false),
          "compute terminal publishes its exact pipe receipt");
    fixture.snapshot.source_terminal_token = fixture.receipt.token;
    fixture.snapshot.source_scheduler_fence_id =
        fixture.receipt.scheduler_fence_id;
    reason = apply_kind(&fixture, 1u);
    check(reason == AGXW_BARRIER_ELISION_REASON_ELIDED &&
              fixture.plan.commands[0].explicit_barrier_mask == 0u &&
              fixture.plan.command_count[0] == 1u &&
              fixture.plan.command_count[1] == 2u,
          "terminal compute dependency removes only render vertex CDM entry");
}

static void test_receipt_publication_lifecycle(void)
{
    struct agxw_barrier_terminal_receipt receipt;
    struct agxw_barrier_terminal_receipt saved;

    memset(&receipt, 0, sizeof(receipt));
    check(!agxw_barrier_terminal_receipt_publish(
              &receipt, 1u, 2u, 7u, 3u, 0x70000100u, 2u,
              false, true, true, false) && !receipt.valid,
          "pre-notify terminal never publishes receipt");
    check(!agxw_barrier_terminal_receipt_publish(
              &receipt, 1u, 2u, 7u, 3u, 0x70000100u, 2u,
              true, false, true, false) && !receipt.valid,
          "pre-commit terminal never publishes receipt");
    check(!agxw_barrier_terminal_receipt_publish(
              &receipt, 1u, 2u, 7u, 3u, 0x70000100u, 2u,
              true, true, false, true) && !receipt.valid,
          "failed/faulted terminal never publishes receipt");
    check(agxw_barrier_terminal_receipt_publish(
              &receipt, 1u, 2u, 7u, 3u, 0x70000100u, 2u,
              true, true, true, false) && receipt.valid,
          "successful notified+committed terminal publishes receipt");
    saved = receipt;
    check(!agxw_barrier_terminal_receipt_publish(
              &receipt, 2u, 3u, 7u, 3u, 0x70000200u, 2u,
              true, true, false, true) &&
              memcmp(&receipt, &saved, sizeof(receipt)) == 0,
          "later fault cannot overwrite prior receipt before clear");
    agxw_barrier_terminal_receipt_clear(&receipt);
    check(!receipt.valid && receipt.token == 0u &&
              receipt.scheduler_fence_id == 0u,
          "destroy/reset clear invalidates complete receipt identity");
}

static uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

static int binding_init(struct ntasi_agx_submission_binding *binding,
                        uint64_t dva, uint64_t size, uint64_t alignment,
                        uint16_t role, uint16_t command_index,
                        uint8_t memory_class, uint8_t lifetime)
{
    uint64_t cpu_alignment = alignment < 0x80u ? 0x80u : alignment;
    uint64_t reserved = align_up(size, cpu_alignment);
    void *cpu;

    if (reserved > SIZE_MAX || cpu_alignment > SIZE_MAX)
        return -1;
    cpu = aligned_alloc((size_t)cpu_alignment, (size_t)reserved);
    if (cpu == NULL)
        return -1;
    memset(binding, 0, sizeof(*binding));
    binding->dva = align_up(dva, alignment);
    binding->reserved_size = reserved;
    binding->size = size;
    binding->cpu_address = (uintptr_t)cpu;
    binding->role = role;
    binding->command_index = command_index;
    binding->memory_class = memory_class;
    binding->lifetime = lifetime;
    memset(cpu, 0, (size_t)reserved);
    return 0;
}

static void check_materialized_order(
    const struct ntasi_agx_submit_plan *plan, uint32_t expected_count,
    int expect_barrier)
{
    struct ntasi_agx_submission_memory_options options;
    struct ntasi_agx_submission_memory_plan *memory;
    struct ntasi_agx_submission_binding *global;
    struct ntasi_agx_submission_indexed_binding *vm;
    struct ntasi_agx_submission_binding_set *bindings;
    struct ntasi_agx_submission_materialized *materialized;
    struct ntasi_agx_submission_materialize_diag diag;
    struct ntasi_agx_queue_reservation reservation;
    struct ntasi_agx_submission_queue_resources resources;
    struct ntasi_agx_submission_user_timestamps timestamps[
        NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    uint32_t scene_slot[NTASI_AGX_SUBMIT_MAX_HW_COMMANDS];
    uint64_t global_dva = UINT64_C(0x100000000);
    uint64_t vm_dva = UINT64_C(0x200000000);
    uint64_t barrier_dva = 0u;
    uint64_t work_dva = 0u;
    uint32_t vm_count = 0u;
    uint32_t index;
    int rc = -1;

    memory = calloc(1, sizeof(*memory));
    global = calloc(
        NTASI_AGX_HEAP_SET_MAX_ALLOCATIONS, sizeof(*global));
    vm = calloc(
        NTASI_AGX_SUBMISSION_MAX_VM_ALLOCATIONS, sizeof(*vm));
    bindings = calloc(1, sizeof(*bindings));
    materialized = calloc(1, sizeof(*materialized));
    check(memory != NULL && global != NULL && vm != NULL &&
              bindings != NULL && materialized != NULL,
          "materialization fixture allocates");
    if (memory == NULL || global == NULL || vm == NULL ||
        bindings == NULL || materialized == NULL)
        goto out;
    memset(&options, 0, sizeof(options));
    options.measured_clusters = 2u;
    if (ntasi_agx_submission_memory_plan_build(
            plan, &options, memory) != NTASI_AGX_SUBMISSION_MEMORY_OK)
        goto out;
    for (index = 0u; index < memory->global_count; index++) {
        const struct ntasi_agx_submission_global_spec *spec =
            &memory->global[index];

        if (binding_init(
                &global[index], global_dva, spec->size, spec->alignment,
                spec->role, spec->command_index, spec->heap_class,
                NTASI_AGX_MEMORY_LIFETIME_SUBMISSION) != 0)
            goto out;
        if (spec->role == NTASI_AGX_MEMORY_EXPLICIT_VDM_BARRIER)
            barrier_dva = global[index].dva;
        if (spec->role == NTASI_AGX_MEMORY_COMPUTE_WORK)
            work_dva = global[index].dva;
        global_dva = global[index].dva +
                     global[index].reserved_size + UINT64_C(0x10000);
    }
    for (index = 0u; index < memory->vm_count; index++) {
        const struct ntasi_agx_submission_vm_spec *spec =
            &memory->vm[index];
        struct ntasi_agx_submission_indexed_binding *indexed;

        if (spec->lifetime != NTASI_AGX_MEMORY_LIFETIME_SUBMISSION)
            continue;
        indexed = &vm[vm_count++];
        indexed->plan_index = (uint16_t)index;
        if (binding_init(
                &indexed->binding, vm_dva, spec->size, spec->alignment,
                spec->role, spec->command_index, spec->memory_class,
                spec->lifetime) != 0)
            goto out;
        vm_dva = indexed->binding.dva + indexed->binding.reserved_size +
                 UINT64_C(0x10000);
    }
    if (ntasi_agx_submission_binding_set_build(
            memory, global, memory->global_count, vm, vm_count,
            NULL, bindings) != NTASI_AGX_SUBMISSION_BINDINGS_OK)
        goto out;
    memset(&reservation, 0, sizeof(reservation));
    reservation.token = 1u;
    reservation.queue_id = 7u;
    reservation.queue_generation = 3u;
    reservation.pipe_mask = NTASI_AGX_QUEUE_PIPE_COMPUTE_BIT;
    reservation.event_slot[0] = NTASI_AGX_QUEUE_NO_SLOT;
    reservation.event_slot[1] = NTASI_AGX_QUEUE_NO_SLOT;
    reservation.event_slot[2] = 6u;
    reservation.prior_event_valid[0] = true;
    reservation.prior_event_slot[0] = 5u;
    reservation.prior_event_stamp[0] = UINT32_C(0xffffff80);
    reservation.command_count[2] = plan->command_count[2];
    reservation.event_count[2] = 1u;
    reservation.start_stamp[2] = ntasi_agx_stamp_init(6u);
    reservation.target_stamp[2] =
        ntasi_agx_stamp_next(reservation.start_stamp[2]);
    memset(&resources, 0, sizeof(resources));
    resources.queue_id = 7u;
    resources.firmware_queue_id = 0x1234u;
    resources.vm_slot = 6u;
    resources.counter_base = 100u;
    resources.notifier_dva = UINT64_C(0x500000000);
    resources.queue_info_dva[2] = UINT64_C(0x500010000);
    resources.stats_dva[2] = UINT64_C(0x500020000);
    resources.usc_exec_base = UINT64_C(0x500030000);
    resources.tvb_block_count = 1u;
    resources.events.driver_stamps_dva = UINT64_C(0x500040000);
    resources.events.firmware_stamps_dva = UINT64_C(0x500050000);
    memset(timestamps, 0, sizeof(timestamps));
    for (index = 0u; index < NTASI_AGX_SUBMIT_MAX_HW_COMMANDS; index++)
        scene_slot[index] = UINT32_MAX;
    memset(&diag, 0, sizeof(diag));
    rc = ntasi_agx_submission_materialize_ex(
        plan, memory, bindings, &reservation, &resources, timestamps,
        scene_slot, materialized, &diag);
    check(rc == NTASI_AGX_SUBMISSION_MATERIALIZE_OK &&
              materialized->ring_count[2] == expected_count,
          "materialized ring count matches post-policy reservation");
    if (rc == NTASI_AGX_SUBMISSION_MATERIALIZE_OK) {
        if (expect_barrier) {
            check(barrier_dva != 0u && work_dva != 0u &&
                      materialized->ring_dva[2][0] == barrier_dva &&
                      materialized->ring_dva[2][1] == work_dva,
                  "preserved barrier remains before compute work");
        } else {
            check(barrier_dva == 0u && work_dva != 0u &&
                      materialized->ring_dva[2][0] == work_dva,
                  "elided plan materializes compute work with no ring hole");
        }
    }

out:
    if (memory != NULL && global != NULL) {
        for (index = 0u; index < memory->global_count; index++)
            free((void *)global[index].cpu_address);
    }
    if (vm != NULL) {
        for (index = 0u; index < vm_count; index++)
            free((void *)vm[index].binding.cpu_address);
    }
    free(materialized);
    free(bindings);
    free(vm);
    free(global);
    free(memory);
}

static void test_materialized_ring_order(void)
{
    struct policy_fixture fixture;
    enum agxw_barrier_elision_reason reason;

    policy_fixture_init(&fixture);
    fixture.plan.commands[0].payload.compute.cdm_ctrl_stream_base =
        UINT64_C(0x1500010000);
    fixture.plan.commands[0].payload.compute.cdm_ctrl_stream_end =
        UINT64_C(0x1500014000);
    check_materialized_order(&fixture.plan, 2u, 1);

    reason = apply(&fixture);
    check(reason == AGXW_BARRIER_ELISION_REASON_ELIDED,
          "materialized-order plan passes exact elision proof");
    check_materialized_order(&fixture.plan, 1u, 0);
}

int main(void)
{
    test_exact_proof();
    test_receipt_publication_lifecycle();
    test_materialized_ring_order();
    printf("AgxwBarrierElisionTests: %u checks, %u failures\n",
           checks, failures);
    return failures == 0u ? 0 : 1;
}
