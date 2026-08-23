/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#include "agx_start_guard.h"

void ntasi_agx_start_stage_gate_init(struct ntasi_agx_start_stage_gate *gate,
                                     bool present, uint32_t raw_value)
{
    if (gate == NULL)
        return;
    gate->present = present;
    gate->max_stage = present ? raw_value : 0u;
}

bool ntasi_agx_start_stage_gate_allows(
    const struct ntasi_agx_start_stage_gate *gate, uint32_t stage)
{
    if (gate == NULL || !gate->present)
        return true;
    return stage <= gate->max_stage;
}

bool ntasi_agx_start_stage_gate_stops_at(
    const struct ntasi_agx_start_stage_gate *gate, uint32_t stage)
{
    return !ntasi_agx_start_stage_gate_allows(gate, stage);
}
