/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agxw_lifecycle.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

static void test_clean_cycle(void)
{
    struct agxw_lifecycle_state state;

    agxw_lifecycle_init(&state);
    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_succeeded(&state) == AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_LIVE);
    assert(state.epoch == 1u);
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_COMPLETION_CLOSED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DISPLAY_QUIESCED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_retained(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DISPLAY_RELEASED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_begin_finalize(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_finalize_succeeded(&state) ==
           AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_COLD);
    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_succeeded(&state) == AGXW_LIFECYCLE_OK);
    assert(state.epoch == 2u);
}

static void test_stop_failure_boundary(void)
{
    struct agxw_lifecycle_state state;

    agxw_lifecycle_init(&state);
    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_succeeded(&state) == AGXW_LIFECYCLE_OK);

    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_COMPLETION_CLOSED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_failed(&state, -1) == AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_LIVE);

    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_COMPLETION_CLOSED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_fail_closed(&state, -7) ==
           AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_STOP_FAILED_CLOSED);
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_failed(&state, -8) == AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_LIVE);

    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_failed(&state, -2) == AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_STOP_FAILED_CLOSED);
    assert(state.stop_boundary == AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED);

    /* A second StopDevice is a cleanup retry, not a public-path reopen. */
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_STOPPING);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DISPLAY_QUIESCED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_retained(&state) == AGXW_LIFECYCLE_OK);
}

static void test_failed_start_cleanup(void)
{
    struct agxw_lifecycle_state state;

    agxw_lifecycle_init(&state);
    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_failed(&state, -3, 0u) ==
           AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_COLD);

    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_failed(&state, -4, 1u) ==
           AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_STOP_FAILED_CLOSED);
    assert(agxw_lifecycle_begin_start(&state) ==
           AGXW_LIFECYCLE_ERR_STATE);
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
}

static void test_retained_restart_and_retry(void)
{
    struct agxw_lifecycle_state state;

    agxw_lifecycle_init(&state);
    assert(agxw_lifecycle_begin_retained_start(&state) ==
           AGXW_LIFECYCLE_ERR_STATE);
    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_succeeded(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_retained(&state) == AGXW_LIFECYCLE_OK);

    assert(agxw_lifecycle_begin_retained_start(&state) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_retained_start_failed(&state, -9) ==
           AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_RETAINED);
    assert(state.stop_boundary == AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED);
    assert(state.epoch == 1u);

    assert(agxw_lifecycle_begin_retained_start(&state) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_succeeded(&state) == AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_LIVE);
    assert(state.stop_boundary == AGXW_LIFECYCLE_BOUNDARY_NONE);
    assert(state.epoch == 2u);
}

static void test_finalize_retry_and_remove(void)
{
    struct agxw_lifecycle_state state;

    agxw_lifecycle_init(&state);
    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_succeeded(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_retained(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_begin_finalize(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_finalize_failed(&state, -5) ==
           AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_RETAINED);
    assert(agxw_lifecycle_begin_finalize(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_finalize_succeeded(&state) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_begin_remove(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_remove_failed(&state, -6) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_begin_remove(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_remove_succeeded(&state) ==
           AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_REMOVED);
}

static void test_invalid_and_monotonic_transitions(void)
{
    struct agxw_lifecycle_state state;

    agxw_lifecycle_init(&state);
    assert(agxw_lifecycle_start_succeeded(&state) ==
           AGXW_LIFECYCLE_ERR_STATE);
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_ALREADY);
    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_succeeded(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED) ==
           AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_advance_stop(
               &state, AGXW_LIFECYCLE_BOUNDARY_DISPLAY_QUIESCED) ==
           AGXW_LIFECYCLE_ERR_STATE);
    assert(agxw_lifecycle_start_succeeded(0) ==
           AGXW_LIFECYCLE_ERR_ARGUMENT);

    agxw_lifecycle_init(&state);
    assert(agxw_lifecycle_begin_start(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_start_succeeded(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_begin_stop(&state) == AGXW_LIFECYCLE_OK);
    assert(agxw_lifecycle_stop_succeeded_cold(&state) ==
           AGXW_LIFECYCLE_OK);
    assert(state.phase == AGXW_LIFECYCLE_COLD);
}

int main(void)
{
    test_clean_cycle();
    test_stop_failure_boundary();
    test_failed_start_cleanup();
    test_retained_restart_and_retry();
    test_finalize_retry_and_remove();
    test_invalid_and_monotonic_transitions();
    puts("agxw lifecycle tests: OK");
    return 0;
}
