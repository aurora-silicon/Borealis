/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_FIRMWARE_H
#define AGXW_FIRMWARE_H

/*
 * Portable ownership transaction for the final WDDM hardware stage.
 *
 * The platform builds the firmware graph and owns the actual mailbox/UAT/
 * PMGR operations.  This core pins the source-verified order and, critically,
 * refuses to release DMA-visible initdata until RTKit has proved quiescence.
 */

#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

enum agxw_firmware_status {
    AGXW_FIRMWARE_OK = 0,
    AGXW_FIRMWARE_ERR_ARGUMENT = -1,
    AGXW_FIRMWARE_ERR_BACKEND_UNAVAILABLE = -2,
    AGXW_FIRMWARE_ERR_STATE = -3,
    AGXW_FIRMWARE_ERR_PLATFORM = -4,
    AGXW_FIRMWARE_ERR_RELEASE = -5,
    AGXW_FIRMWARE_ERR_RECOVERY_REQUIRED = -6
};

typedef int32_t (*agxw_firmware_simple_fn)(void *context);
typedef int32_t (*agxw_firmware_build_fn)(void *context,
                                           uint64_t *root_device_address);
typedef int32_t (*agxw_firmware_send_init_fn)(void *context,
                                               uint64_t root_device_address);

struct agxw_firmware_ops {
    void *context;
    agxw_firmware_build_fn build_initdata;
    agxw_firmware_simple_fn release_initdata;
    agxw_firmware_simple_fn initialize_heaps;
    agxw_firmware_simple_fn release_heaps;
    agxw_firmware_simple_fn boot_rtkit;
    agxw_firmware_simple_fn quiesce_rtkit;
    agxw_firmware_simple_fn enable_power_auto;
    agxw_firmware_simple_fn start_firmware_endpoint;
    agxw_firmware_simple_fn start_doorbell_endpoint;
    agxw_firmware_send_init_fn send_init;
    agxw_firmware_simple_fn send_device_control_doorbell;
    agxw_firmware_simple_fn send_kick_firmware_doorbell;
    agxw_firmware_simple_fn commit_power;
};

struct agxw_firmware_state {
    uint64_t root_device_address;
    int32_t platform_status;
    int32_t release_status;
    uint8_t initdata_ready;
    uint8_t heaps_ready;
    uint8_t rtkit_booted;
    uint8_t power_auto_enabled;
    uint8_t firmware_endpoint_started;
    uint8_t doorbell_endpoint_started;
    uint8_t init_published;
    uint8_t device_control_sent;
    uint8_t kick_firmware_sent;
    uint8_t power_committed;
    uint8_t started;
    uint8_t transition_active;
    uint8_t recovery_required;
};

void agxw_firmware_state_init(struct agxw_firmware_state *state);
int agxw_firmware_start(struct agxw_firmware_state *state,
                        const struct agxw_firmware_ops *ops);
/* Restart the firmware-facing tail while retaining already allocated
 * initdata and heap backing. The platform must physically stop the old ASC
 * epoch and rebuild every retained firmware-visible byte before entry. A
 * failed restart quiesces the partial new RTKit epoch but never releases the
 * retained graph. */
int agxw_firmware_restart_retained(
    struct agxw_firmware_state *state,
    const struct agxw_firmware_ops *ops);
int agxw_firmware_stop(struct agxw_firmware_state *state,
                       const struct agxw_firmware_ops *ops);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_FIRMWARE_H */
