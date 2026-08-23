/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_LIFECYCLE_H
#define AGXW_LIFECYCLE_H

#include <stdint.h>

/*
 * Portable ownership state for the composite AGX + DCP PnP transaction.
 *
 * The WDK layer still owns synchronization.  These transitions are pure and
 * intentionally small so every failure edge can be exhaustively host-tested.
 * In particular, once display quiesce has been entered, a failed StopDevice
 * may not reopen public DDIs: DCP power/RTKit quiesce is not a reversible
 * software-only gate.
 */
enum agxw_lifecycle_phase {
    AGXW_LIFECYCLE_COLD = 0,
    AGXW_LIFECYCLE_STARTING = 1,
    AGXW_LIFECYCLE_LIVE = 2,
    AGXW_LIFECYCLE_STOPPING = 3,
    AGXW_LIFECYCLE_STOP_FAILED_CLOSED = 4,
    AGXW_LIFECYCLE_RETAINED = 5,
    AGXW_LIFECYCLE_FINALIZING = 6,
    AGXW_LIFECYCLE_REMOVING = 7,
    AGXW_LIFECYCLE_REMOVED = 8,
};

enum agxw_lifecycle_stop_boundary {
    AGXW_LIFECYCLE_BOUNDARY_NONE = 0,
    AGXW_LIFECYCLE_BOUNDARY_COMPLETION_CLOSED = 1,
    AGXW_LIFECYCLE_BOUNDARY_DISPLAY_ENTERED = 2,
    AGXW_LIFECYCLE_BOUNDARY_DISPLAY_QUIESCED = 3,
    AGXW_LIFECYCLE_BOUNDARY_DMA_STOPPED = 4,
    AGXW_LIFECYCLE_BOUNDARY_DISPLAY_RELEASED = 5,
};

enum agxw_lifecycle_result {
    AGXW_LIFECYCLE_OK = 0,
    AGXW_LIFECYCLE_ALREADY = 1,
    AGXW_LIFECYCLE_ERR_STATE = -1,
    AGXW_LIFECYCLE_ERR_ARGUMENT = -2,
};

struct agxw_lifecycle_state {
    uint32_t phase;
    uint32_t stop_boundary;
    uint32_t epoch;
    int32_t last_status;
};

void agxw_lifecycle_init(struct agxw_lifecycle_state *state);

int agxw_lifecycle_begin_start(struct agxw_lifecycle_state *state);
int agxw_lifecycle_begin_retained_start(
    struct agxw_lifecycle_state *state);
int agxw_lifecycle_start_succeeded(struct agxw_lifecycle_state *state);
int agxw_lifecycle_start_failed(struct agxw_lifecycle_state *state,
                                int32_t status,
                                uint32_t ownership_retained);
int agxw_lifecycle_retained_start_failed(
    struct agxw_lifecycle_state *state, int32_t status);

int agxw_lifecycle_begin_stop(struct agxw_lifecycle_state *state);
int agxw_lifecycle_advance_stop(
    struct agxw_lifecycle_state *state,
    enum agxw_lifecycle_stop_boundary boundary);
int agxw_lifecycle_stop_failed(struct agxw_lifecycle_state *state,
                               int32_t status);
int agxw_lifecycle_stop_fail_closed(struct agxw_lifecycle_state *state,
                                    int32_t status);
int agxw_lifecycle_stop_succeeded_cold(
    struct agxw_lifecycle_state *state);
int agxw_lifecycle_stop_retained(struct agxw_lifecycle_state *state);

int agxw_lifecycle_begin_finalize(struct agxw_lifecycle_state *state);
int agxw_lifecycle_finalize_failed(struct agxw_lifecycle_state *state,
                                   int32_t status);
int agxw_lifecycle_finalize_succeeded(struct agxw_lifecycle_state *state);

int agxw_lifecycle_begin_remove(struct agxw_lifecycle_state *state);
int agxw_lifecycle_remove_failed(struct agxw_lifecycle_state *state,
                                 int32_t status);
int agxw_lifecycle_remove_succeeded(struct agxw_lifecycle_state *state);

#endif
