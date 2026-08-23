/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_START_GUARD_H
#define NTASI_AGX_START_GUARD_H

/*
 * Pure, host-tested bring-up stage gate.
 *
 * The directory and header retain their historical names to avoid needless
 * build-system churn. The persistent start-refusal record formerly colocated
 * here has been retired. This seam now contains only opt-in diagnostic caps;
 * when a gate is absent every stage is allowed.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct ntasi_agx_start_stage_gate {
    uint32_t max_stage;
    bool present;
};

void ntasi_agx_start_stage_gate_init(struct ntasi_agx_start_stage_gate *gate,
                                     bool present, uint32_t raw_value);

/* True when `stage` is inside the inclusive cap or the gate is absent. */
bool ntasi_agx_start_stage_gate_allows(
    const struct ntasi_agx_start_stage_gate *gate, uint32_t stage);

/* True only when this gate is what stops `stage`. */
bool ntasi_agx_start_stage_gate_stops_at(
    const struct ntasi_agx_start_stage_gate *gate, uint32_t stage);

#endif
