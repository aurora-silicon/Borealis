/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_HARDWARE_H
#define AGXW_HARDWARE_H

/*
 * Transactional ordering for the AppleAgxGpu hardware lift.
 *
 * This core deliberately knows nothing about NT, WDF, ACPI, MMIO or RTKit.
 * A WDDM backend supplies one acquire/release pair for every stage.  The
 * orchestrator preflights the complete backend before the first callback,
 * starts in the order already proven by AppleAgxGpu, and unwinds in reverse.
 * That makes a partially ported backend fail before it can touch hardware.
 *
 * Dependencies: <stddef.h>/<stdint.h> only. Host-testable.
 */

#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_hardware_stage {
    AGXW_HW_STAGE_RESOURCE_CONTRACT = 0,
    AGXW_HW_STAGE_CARVEOUT_CONTRACT,
    AGXW_HW_STAGE_APERTURES,
    /* dxgkrnl owns ISR connection for a display miniport; this stage validates
     * the translated interrupt descriptor used by the registered ISR/DPC. */
    AGXW_HW_STAGE_INTERRUPT_RESOURCE,
    AGXW_HW_STAGE_POWER_DOMAINS,
    /* The UAT handoff magic is firmware-produced. ASC execution therefore
     * has an explicit lifetime below context-0 and above power. */
    AGXW_HW_STAGE_ASC_CPU,
    AGXW_HW_STAGE_KERNEL_UAT,
    AGXW_HW_STAGE_RTKIT_TRANSPORT,
    AGXW_HW_STAGE_FIRMWARE_HANDOFF,
    AGXW_HW_STAGE_COUNT
};

#define AGXW_HW_NO_STAGE UINT32_MAX

/* A stage that changed hardware but could not finish may return this one
 * positive sentinel. The orchestrator records that stage as acquired and
 * starts rollback with its release callback, so a release failure retains the
 * stage and every prerequisite instead of unmapping live hardware beneath it.
 * Ordinary backend failures remain negative platform status values. */
#define AGXW_HW_BACKEND_ACQUIRE_RETAINED INT32_C(1)

enum agxw_hardware_status {
    AGXW_HW_OK = 0,
    AGXW_HW_ERR_ARGUMENT = -1,
    AGXW_HW_ERR_BACKEND_UNAVAILABLE = -2,
    AGXW_HW_ERR_STATE = -3,
    AGXW_HW_ERR_START = -4,
    AGXW_HW_ERR_ROLLBACK = -5,
    AGXW_HW_ERR_STOP = -6
};

typedef int32_t (*agxw_hardware_stage_fn)(void *context);

struct agxw_hardware_ops {
    void *context;
    agxw_hardware_stage_fn acquire[AGXW_HW_STAGE_COUNT];
    agxw_hardware_stage_fn release[AGXW_HW_STAGE_COUNT];
};

struct agxw_hardware_state {
    uint32_t acquired_mask;
    uint32_t failed_stage;
    int32_t backend_status;
    int32_t start_backend_status;
    uint8_t started;
    uint8_t transition_active;
};

void agxw_hardware_state_init(struct agxw_hardware_state *state);

/* All callbacks are required. An incomplete backend is rejected before any
 * callback runs. A callback that fails must leave its own stage unacquired. */
int agxw_hardware_start(struct agxw_hardware_state *state,
                        const struct agxw_hardware_ops *ops);

/* Teardown stops on the first release failure. The failed stage and all lower
 * prerequisites remain acquired, so firmware can never lose live page tables
 * or power underneath it. A later call may retry the teardown. */
int agxw_hardware_stop(struct agxw_hardware_state *state,
                       const struct agxw_hardware_ops *ops);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_HARDWARE_H */
