/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* See agxw_startmode.h for why caps-probe mode exists and why it is off by
 * default. */

#include "agxw_startmode.h"

#include "agxw_contract.h"

enum agxw_start_mode agxw_start_mode_from_registry(uint32_t raw_value,
                                                   int value_present)
{
    if (!value_present) {
        return AGXW_START_MODE_DISABLED;
    }
    switch (raw_value) {
    case AGXW_START_MODE_CAPS_PROBE:
        return AGXW_START_MODE_CAPS_PROBE;
    case AGXW_START_MODE_FULL:
        /* StartDevice's transactional hardware-backend preflight is now the
         * fail-closed gate. FULL may resolve, but cannot publish an adapter
         * until every required hardware stage succeeds. */
        return AGXW_START_MODE_FULL;
    default:
        return AGXW_START_MODE_DISABLED;
    }
}

int agxw_start_policy_for_mode(enum agxw_start_mode mode,
                               struct agxw_start_policy *out_policy)
{
    if (out_policy == NULL) {
        return -1;
    }

    /* Everything forbidden unless positively enabled below. A DDI added later
     * is refused by default rather than silently permitted in probe mode. */
    out_policy->publish_adapter = 0;
    out_policy->answer_capability_queries = 0;
    out_policy->touch_hardware = 0;
    out_policy->connect_interrupt = 0;
    out_policy->create_devices = 0;
    out_policy->create_allocations = 0;
    out_policy->submit_work = 0;
    out_policy->answer_escapes = 0;

    switch (mode) {
    case AGXW_START_MODE_DISABLED:
        return 0;

    case AGXW_START_MODE_CAPS_PROBE:
        /*
         * Exactly two capabilities, and no more. In particular NOT
         * create_devices: D3DKMTCreateDevice would let something allocate, and
         * an allocation with no GPU behind it is a lie the OS will act on.
         * The probe only needs adapter-scoped queries.
         */
        out_policy->publish_adapter = 1;
        out_policy->answer_capability_queries = 1;
        return 0;

    case AGXW_START_MODE_FULL:
        /* These permissions become observable only after the complete
         * hardware transaction succeeds. Individual DDIs retain their own
         * readiness checks as a second fail-closed boundary. */
        out_policy->publish_adapter = 1;
        out_policy->answer_capability_queries = 1;
        out_policy->touch_hardware = 1;
        out_policy->connect_interrupt = 1;
        out_policy->create_devices = 1;
        out_policy->create_allocations = 1;
        out_policy->submit_work = 1;
        out_policy->answer_escapes = 1;
        return 0;

    default:
        return -1;
    }
}

void agxw_full_start_result_capture(
    struct agxw_full_start_result *result,
    int32_t orchestrator_status,
    uint32_t failed_stage,
    uint32_t acquired_mask,
    int32_t backend_status,
    int32_t start_backend_status,
    int32_t returned_status)
{
    unsigned char *bytes;
    uint32_t i;

    if (result == NULL) {
        return;
    }
    bytes = (unsigned char *)result;
    for (i = 0; i < (uint32_t)sizeof(*result); i++) {
        bytes[i] = 0;
    }
    result->magic = AGXW_FULL_START_MAGIC;
    result->version = AGXW_FULL_START_VERSION;
    result->struct_size = (uint32_t)sizeof(*result);
    result->start_mode = (uint32_t)AGXW_START_MODE_FULL;
    result->orchestrator_status = orchestrator_status;
    result->failed_stage = failed_stage;
    result->acquired_mask = acquired_mask;
    result->backend_status = backend_status;
    result->start_backend_status = start_backend_status;
    result->returned_status = returned_status;
    result->stage_count = AGXW_FULL_START_STAGE_COUNT;
}

int agxw_full_start_result_valid(
    const struct agxw_full_start_result *result)
{
    const uint32_t complete_mask =
        (UINT32_C(1) << AGXW_FULL_START_STAGE_COUNT) - UINT32_C(1);

    if (result == NULL || result->magic != AGXW_FULL_START_MAGIC ||
        result->version != AGXW_FULL_START_VERSION ||
        result->struct_size != (uint32_t)sizeof(*result) ||
        result->start_mode != (uint32_t)AGXW_START_MODE_FULL ||
        result->stage_count != AGXW_FULL_START_STAGE_COUNT ||
        result->reserved != 0u ||
        (result->acquired_mask & ~complete_mask) != 0u) {
        return 0;
    }
    if (result->failed_stage != AGXW_FULL_START_NO_STAGE &&
        result->failed_stage >= AGXW_FULL_START_STAGE_COUNT) {
        return 0;
    }
    return 1;
}

void agxw_probe_init(struct agxw_probe_result *result,
                     enum agxw_start_mode mode)
{
    uint32_t i;
    unsigned char *bytes;

    if (result == NULL) {
        return;
    }
    bytes = (unsigned char *)result;
    for (i = 0; i < sizeof(*result); i++) {
        bytes[i] = 0;
    }

    result->magic = AGXW_PROBE_MAGIC;
    result->version = AGXW_PROBE_VERSION;
    result->struct_size = (uint32_t)sizeof(*result);
    result->start_mode = (uint32_t)mode;

    /* Echo what we report, so the record is self-describing: a reader can tell
     * intent from outcome without the source in front of them. */
    result->reported_va_bits = AGXW_VA_BITS;
    result->reported_pt_levels = AGXW_PAGE_TABLE_LEVELS;
    result->reported_page_size = (uint32_t)AGXW_PAGE_SIZE;
    result->reported_wddm_version = 0x2000u; /* DXGKDDI_WDDMv2 */
    result->reported_segment_count = AGXW_SEGMENT_COUNT;
}

void agxw_probe_note_query(struct agxw_probe_result *result,
                           enum agxw_probe_qai_bit which)
{
    if (result == NULL) {
        return;
    }
    if ((uint32_t)which >= (uint32_t)AGXW_PROBE_QAI_BIT_COUNT) {
        return;
    }
    result->qai_types_requested |= (uint32_t)1u << (uint32_t)which;
}

void agxw_probe_note_unsupported_query(struct agxw_probe_result *result,
                                       uint32_t raw_type)
{
    if (result == NULL) {
        return;
    }
    if (result->unsupported_query_type_count == 0u) {
        result->unsupported_query_type0 = raw_type;
        result->unsupported_query_type_count = 1u;
    } else if (result->unsupported_query_type_count == 1u) {
        result->unsupported_query_type1 = raw_type;
        result->unsupported_query_type_count = 2u;
    }
    result->unsupported_queries++;
}

void agxw_probe_note_query_call(struct agxw_probe_result *result,
                                uint32_t raw_type,
                                uint32_t input_size,
                                uint32_t output_size,
                                int32_t status)
{
    uint32_t index;

    if (result == NULL) {
        return;
    }
    index = result->query_call_count;
    if (index < UINT32_MAX) {
        result->query_call_count = index + 1u;
    }
    if (index >= AGXW_PROBE_QUERY_TRACE_COUNT) {
        return;
    }
    result->query_trace[index].raw_type = raw_type;
    result->query_trace[index].input_size = input_size;
    result->query_trace[index].output_size = output_size;
    result->query_trace[index].status = status;
}

void agxw_probe_note_pagetable_level(struct agxw_probe_result *result,
                                     uint32_t level)
{
    if (result == NULL) {
        return;
    }
    /* Guard the shift rather than letting an out-of-range level be undefined
     * behaviour. A level we do not report is itself worth not recording. */
    if (level >= 32u) {
        return;
    }
    result->pagetable_levels_requested |= 1u << level;
}

int agxw_probe_gpummu_engaged(const struct agxw_probe_result *result)
{
    const uint32_t gpummu = 1u << AGXW_PROBE_QAI_GPUMMUCAPS;
    const uint32_t leveldesc = 1u << AGXW_PROBE_QAI_PAGETABLELEVELDESC;
    const uint32_t drivercaps = 1u << AGXW_PROBE_QAI_DRIVERCAPS;

    if (result == NULL || result->magic != AGXW_PROBE_MAGIC ||
        result->version != AGXW_PROBE_VERSION ||
        result->struct_size != (uint32_t)sizeof(*result)) {
        return -1;
    }

    /*
     * DRIVERCAPS alone proves only that dxgkrnl started asking. GpuMmu is
     * established only if it went on to ask BOTH for the MMU capabilities and
     * for the per-level page-table geometry -- the second is what shows it
     * intends to drive our page tables rather than merely noting we claimed to
     * have some.
     */
    if ((result->qai_types_requested & drivercaps) == 0) {
        return 0;
    }
    if ((result->qai_types_requested & gpummu) == 0) {
        return 0;
    }
    if ((result->qai_types_requested & leveldesc) == 0) {
        return 0;
    }
    return 1;
}
