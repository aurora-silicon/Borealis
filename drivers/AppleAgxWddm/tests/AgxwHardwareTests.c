/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_hardware.h"

static int g_checks;

static void check(int condition, const char *what)
{
    g_checks++;
    if (!condition) {
        printf("agxw-hardware: FAIL: %s\n", what);
        exit(1);
    }
}

struct backend {
    uint32_t events[64];
    uint32_t event_count;
    uint32_t fail_acquire;
    uint32_t retain_acquire;
    uint32_t fail_release;
};

static int32_t acquire_stage(struct backend *backend, uint32_t stage)
{
    backend->events[backend->event_count++] = stage;
    if (backend->retain_acquire == stage) {
        return AGXW_HW_BACKEND_ACQUIRE_RETAINED;
    }
    if (backend->fail_acquire == stage) {
        return -(int32_t)(100u + stage);
    }
    return 0;
}

static int32_t release_stage(struct backend *backend, uint32_t stage)
{
    backend->events[backend->event_count++] = 100u + stage;
    if (backend->fail_release == stage) {
        return -(int32_t)(200u + stage);
    }
    return 0;
}

#define DEFINE_STAGE_CALLBACKS(N)                                               \
    static int32_t acquire_##N(void *context)                                   \
    {                                                                            \
        return acquire_stage((struct backend *)context, (uint32_t)(N));          \
    }                                                                            \
    static int32_t release_##N(void *context)                                   \
    {                                                                            \
        return release_stage((struct backend *)context, (uint32_t)(N));          \
    }

DEFINE_STAGE_CALLBACKS(0)
DEFINE_STAGE_CALLBACKS(1)
DEFINE_STAGE_CALLBACKS(2)
DEFINE_STAGE_CALLBACKS(3)
DEFINE_STAGE_CALLBACKS(4)
DEFINE_STAGE_CALLBACKS(5)
DEFINE_STAGE_CALLBACKS(6)
DEFINE_STAGE_CALLBACKS(7)
DEFINE_STAGE_CALLBACKS(8)

static void init_backend(struct backend *backend, struct agxw_hardware_ops *ops)
{
    static const agxw_hardware_stage_fn acquire[] = {
        acquire_0, acquire_1, acquire_2, acquire_3, acquire_4,
        acquire_5, acquire_6, acquire_7, acquire_8,
    };
    static const agxw_hardware_stage_fn release[] = {
        release_0, release_1, release_2, release_3, release_4,
        release_5, release_6, release_7, release_8,
    };
    uint32_t i;

    memset(backend, 0, sizeof(*backend));
    memset(ops, 0, sizeof(*ops));
    backend->fail_acquire = AGXW_HW_NO_STAGE;
    backend->retain_acquire = AGXW_HW_NO_STAGE;
    backend->fail_release = AGXW_HW_NO_STAGE;
    ops->context = backend;
    for (i = 0; i < (uint32_t)AGXW_HW_STAGE_COUNT; i++) {
        ops->acquire[i] = acquire[i];
        ops->release[i] = release[i];
    }
}

static uint32_t all_stage_mask(void)
{
    return (UINT32_C(1) << (uint32_t)AGXW_HW_STAGE_COUNT) - 1u;
}

static void test_complete_start_and_reverse_stop(void)
{
    struct agxw_hardware_state state;
    struct agxw_hardware_ops ops;
    struct backend backend;
    uint32_t i;

    init_backend(&backend, &ops);
    agxw_hardware_state_init(&state);
    check(state.failed_stage == AGXW_HW_NO_STAGE, "init has no failed stage");
    check(agxw_hardware_start(&state, &ops) == AGXW_HW_OK,
          "complete backend starts");
    check(state.started == 1u && state.acquired_mask == all_stage_mask(),
          "successful start owns every stage");
    check(backend.event_count == (uint32_t)AGXW_HW_STAGE_COUNT,
          "each acquire called once");
    for (i = 0; i < (uint32_t)AGXW_HW_STAGE_COUNT; i++) {
        check(backend.events[i] == i, "acquire order is forward");
    }

    check(agxw_hardware_start(&state, &ops) == AGXW_HW_ERR_STATE,
          "a live adapter cannot be started twice");
    check(agxw_hardware_stop(&state, &ops) == AGXW_HW_OK,
          "complete backend stops");
    check(state.started == 0u && state.acquired_mask == 0u,
          "successful stop releases every stage");
    for (i = 0; i < (uint32_t)AGXW_HW_STAGE_COUNT; i++) {
        uint32_t event = (uint32_t)AGXW_HW_STAGE_COUNT + i;
        uint32_t stage = (uint32_t)AGXW_HW_STAGE_COUNT - 1u - i;
        check(backend.events[event] == 100u + stage,
              "release order is reverse");
    }
    check(agxw_hardware_stop(&state, &ops) == AGXW_HW_OK,
          "stop is idempotent once no hardware is owned");
}

static void test_preflight_is_inert(void)
{
    struct agxw_hardware_state state;
    struct agxw_hardware_ops ops;
    struct backend backend;

    init_backend(&backend, &ops);
    agxw_hardware_state_init(&state);
    ops.acquire[AGXW_HW_STAGE_KERNEL_UAT] = NULL;
    check(agxw_hardware_start(&state, &ops) ==
              AGXW_HW_ERR_BACKEND_UNAVAILABLE,
          "incomplete backend is rejected");
    check(backend.event_count == 0u && state.acquired_mask == 0u,
          "backend preflight rejects before touching hardware");
    check(agxw_hardware_start(NULL, &ops) == AGXW_HW_ERR_ARGUMENT,
          "NULL state rejected");
    check(agxw_hardware_start(&state, NULL) == AGXW_HW_ERR_ARGUMENT,
          "NULL ops rejected");
}

static void test_start_failure_rolls_back(void)
{
    struct agxw_hardware_state state;
    struct agxw_hardware_ops ops;
    struct backend backend;
    uint32_t expected[] = {0u, 1u, 2u, 3u, 4u, 103u, 102u, 101u, 100u};
    uint32_t i;

    init_backend(&backend, &ops);
    backend.fail_acquire = AGXW_HW_STAGE_POWER_DOMAINS;
    agxw_hardware_state_init(&state);
    check(agxw_hardware_start(&state, &ops) == AGXW_HW_ERR_START,
          "acquire failure is reported");
    check(state.started == 0u && state.acquired_mask == 0u,
          "acquire failure rolls completed stages back");
    check(state.failed_stage == AGXW_HW_STAGE_POWER_DOMAINS &&
              state.backend_status == -104 && state.start_backend_status == -104,
          "original failing stage and backend status retained");
    check(backend.event_count == sizeof(expected) / sizeof(expected[0]),
          "failure has expected callback count");
    for (i = 0; i < backend.event_count; i++) {
        check(backend.events[i] == expected[i], "failure callback order exact");
    }
}

static void test_failed_rollback_preserves_prerequisites(void)
{
    struct agxw_hardware_state state;
    struct agxw_hardware_ops ops;
    struct backend backend;

    init_backend(&backend, &ops);
    backend.fail_acquire = AGXW_HW_STAGE_POWER_DOMAINS;
    backend.fail_release = AGXW_HW_STAGE_CARVEOUT_CONTRACT;
    agxw_hardware_state_init(&state);
    check(agxw_hardware_start(&state, &ops) == AGXW_HW_ERR_ROLLBACK,
          "rollback failure is distinct");
    check(state.acquired_mask == 0x3u,
          "failed stage and lower prerequisites remain owned");
    check(state.failed_stage == AGXW_HW_STAGE_CARVEOUT_CONTRACT &&
              state.backend_status == -201 && state.start_backend_status == -104,
          "rollback preserves both cleanup and original start errors");

    backend.fail_acquire = AGXW_HW_NO_STAGE;
    backend.fail_release = AGXW_HW_NO_STAGE;
    check(agxw_hardware_stop(&state, &ops) == AGXW_HW_OK,
          "residual rollback state can be safely retried");
    check(state.acquired_mask == 0u, "retry releases residual prerequisites");
}

static void test_stop_failure_does_not_tear_dependencies(void)
{
    struct agxw_hardware_state state;
    struct agxw_hardware_ops ops;
    struct backend backend;

    init_backend(&backend, &ops);
    agxw_hardware_state_init(&state);
    check(agxw_hardware_start(&state, &ops) == AGXW_HW_OK,
          "stop-failure setup starts");
    backend.fail_release = AGXW_HW_STAGE_KERNEL_UAT;
    check(agxw_hardware_stop(&state, &ops) == AGXW_HW_ERR_STOP,
          "stop failure reported");
    check(state.acquired_mask == 0x7fu && state.started == 1u,
          "kernel-UAT stop failure preserves it and all prerequisites");
    check(state.failed_stage == AGXW_HW_STAGE_KERNEL_UAT &&
              state.backend_status == -206,
          "stop failure records exact backend gate");

    backend.fail_release = AGXW_HW_NO_STAGE;
    check(agxw_hardware_stop(&state, &ops) == AGXW_HW_OK,
          "failed stop can be retried");
    check(state.acquired_mask == 0u && state.started == 0u,
          "retry completes teardown");
}

static void test_partial_acquire_retains_live_prerequisites(void)
{
    struct agxw_hardware_state state;
    struct agxw_hardware_ops ops;
    struct backend backend;

    init_backend(&backend, &ops);
    backend.retain_acquire = AGXW_HW_STAGE_POWER_DOMAINS;
    backend.fail_release = AGXW_HW_STAGE_POWER_DOMAINS;
    agxw_hardware_state_init(&state);
    check(agxw_hardware_start(&state, &ops) == AGXW_HW_ERR_ROLLBACK,
          "a retained partial acquire enters rollback");
    check(state.acquired_mask == 0x1fu,
          "failed partial-stage release preserves it and all prerequisites");
    check(state.failed_stage == AGXW_HW_STAGE_POWER_DOMAINS &&
              state.backend_status == -204 &&
              state.start_backend_status ==
                  AGXW_HW_BACKEND_ACQUIRE_RETAINED,
          "retained acquire preserves cleanup and original status");
    check(backend.event_count == 6u && backend.events[4] == 4u &&
              backend.events[5] == 104u,
          "rollback first releases the partially acquired stage");

    backend.retain_acquire = AGXW_HW_NO_STAGE;
    backend.fail_release = AGXW_HW_NO_STAGE;
    check(agxw_hardware_stop(&state, &ops) == AGXW_HW_OK,
          "retained hardware can be released by a later retry");
    check(state.acquired_mask == 0u,
          "retry releases the stage and every prerequisite");
}

int main(void)
{
    test_complete_start_and_reverse_stop();
    test_preflight_is_inert();
    test_start_failure_rolls_back();
    test_failed_rollback_preserves_prerequisites();
    test_stop_failure_does_not_tear_dependencies();
    test_partial_acquire_retains_live_prerequisites();
    printf("agxw-hardware: OK (%d checks)\n", g_checks);
    return 0;
}
