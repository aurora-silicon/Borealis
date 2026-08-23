/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for start-mode policy and caps-probe telemetry.
 *
 * The property that matters most here is a NEGATIVE one: the default publishes
 * nothing, and caps probe never permits anything that touches hardware or lets
 * the OS allocate. FULL only grants permissions; StartDevice's transactional
 * backend gate still has to establish the real GPU before it can publish.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_startmode.h"

static int g_checks;

static void check(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        printf("agxw-startmode: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_mode_resolution(void)
{
    /* Absent value must mean disabled -- the fail-closed default. */
    check(agxw_start_mode_from_registry(0, 0) == AGXW_START_MODE_DISABLED,
          "an absent registry value resolves to DISABLED");
    check(agxw_start_mode_from_registry(1, 0) == AGXW_START_MODE_DISABLED,
          "value ignored when not present");

    check(agxw_start_mode_from_registry(0, 1) == AGXW_START_MODE_DISABLED,
          "0 resolves to DISABLED");
    check(agxw_start_mode_from_registry(1, 1) == AGXW_START_MODE_CAPS_PROBE,
          "1 resolves to CAPS_PROBE");

    /* FULL resolves now that StartDevice has a complete transactional backend
     * preflight. With no backend installed it still fails before touching
     * hardware; resolution no longer means unconditional publication. */
    check(agxw_start_mode_from_registry(AGXW_START_MODE_FULL, 1) ==
              AGXW_START_MODE_FULL,
          "FULL reaches the transactional hardware gate");

    /* Garbage must fail closed, not fall through to something permissive. */
    check(agxw_start_mode_from_registry(3, 1) == AGXW_START_MODE_DISABLED,
          "an unknown mode resolves to DISABLED");
    check(agxw_start_mode_from_registry(0xFFFFFFFFu, 1) ==
              AGXW_START_MODE_DISABLED,
          "a garbage mode resolves to DISABLED");
}

static void test_policy_is_deny_by_default(void)
{
    struct agxw_start_policy p;

    check(agxw_start_policy_for_mode(AGXW_START_MODE_DISABLED, &p) == 0,
          "disabled policy resolves");
    check(p.publish_adapter == 0, "DISABLED does not publish an adapter");
    check(p.answer_capability_queries == 0, "DISABLED answers nothing");
    check(p.touch_hardware == 0, "DISABLED touches no hardware");
    check(p.connect_interrupt == 0, "DISABLED connects no interrupt");
    check(p.create_devices == 0, "DISABLED creates no devices");
    check(p.create_allocations == 0, "DISABLED creates no allocations");
    check(p.submit_work == 0, "DISABLED submits nothing");
    check(p.answer_escapes == 0, "DISABLED answers no escapes");

    check(agxw_start_policy_for_mode(AGXW_START_MODE_CAPS_PROBE, &p) == 0,
          "caps-probe policy resolves");
    check(p.publish_adapter == 1, "CAPS_PROBE publishes an adapter");
    check(p.answer_capability_queries == 1, "CAPS_PROBE answers cap queries");

    /* The whole safety case for running this on a live machine. */
    check(p.touch_hardware == 0, "CAPS_PROBE maps no MMIO and boots no firmware");
    check(p.connect_interrupt == 0,
          "CAPS_PROBE connects no interrupt -- it cannot contribute to a "
          "CLOCK_WATCHDOG_TIMEOUT");
    check(p.create_devices == 0,
          "CAPS_PROBE refuses D3DKMTCreateDevice: a device would let something "
          "allocate against a GPU that is not there");
    check(p.create_allocations == 0, "CAPS_PROBE creates no allocations");
    check(p.submit_work == 0, "CAPS_PROBE submits no work");

    check(agxw_start_policy_for_mode(AGXW_START_MODE_FULL, &p) == 0,
          "full policy resolves");
    check(p.publish_adapter == 1 && p.answer_capability_queries == 1,
          "FULL may publish only after StartDevice succeeds");
    check(p.touch_hardware == 1 && p.connect_interrupt == 1,
          "FULL requests the complete hardware lift");
    check(p.create_devices == 1 && p.create_allocations == 1 &&
              p.submit_work == 1 && p.answer_escapes == 1,
          "FULL permits render DDIs after hardware readiness gates");

    /* Unknown mode must zero the policy AND report failure. */
    memset(&p, 0xFF, sizeof(p));
    check(agxw_start_policy_for_mode((enum agxw_start_mode)99, &p) == -1,
          "an unknown mode is rejected");
    check(p.publish_adapter == 0 && p.touch_hardware == 0,
          "a rejected mode still leaves the policy fully denied");

    check(agxw_start_policy_for_mode(AGXW_START_MODE_CAPS_PROBE, NULL) == -1,
          "NULL policy out-param rejected");
}

static void test_probe_record(void)
{
    struct agxw_probe_result r;

    agxw_probe_init(&r, AGXW_START_MODE_CAPS_PROBE);
    check(r.magic == AGXW_PROBE_MAGIC, "probe magic set");
    check(r.version == AGXW_PROBE_VERSION, "probe version set");
    check(r.struct_size == sizeof(r), "probe struct_size set");
    check(r.start_mode == AGXW_START_MODE_CAPS_PROBE, "probe mode recorded");
    check(r.qai_types_requested == 0, "no queries recorded yet");
    check(r.start_completed == 0, "start not yet complete");

    /* The record is self-describing: it echoes what we report. */
    check(r.reported_va_bits == 39, "record echoes 39 VA bits");
    check(r.reported_pt_levels == 3, "record echoes 3 page-table levels");
    check(r.reported_page_size == 16384, "record echoes a 16 KiB page");
    check(r.reported_wddm_version == 0x2000u,
          "record echoes WDDM 2.0 caps revision");
    check(r.reported_segment_count == 1, "record echoes one segment");

    agxw_probe_note_query(&r, AGXW_PROBE_QAI_DRIVERCAPS);
    check(r.qai_types_requested == (1u << AGXW_PROBE_QAI_DRIVERCAPS),
          "a query is recorded");
    agxw_probe_note_query(&r, AGXW_PROBE_QAI_DRIVERCAPS);
    check(r.qai_types_requested == (1u << AGXW_PROBE_QAI_DRIVERCAPS),
          "recording a query twice is idempotent");

    check(AGXW_PROBE_QAI_PHYSICALADAPTERCAPS == 7u,
          "physical-adapter caps keep stable telemetry bit 7");
    check(AGXW_PROBE_QAI_64BITONLYCAPS == 8u,
          "64-bit-only caps keep stable telemetry bit 8");
    check(AGXW_PROBE_QAI_DISPLAY_DRIVERCAPS_EXTENSION == 13u,
          "display-driver caps keep stable telemetry bit 13");
    agxw_probe_note_query(&r, AGXW_PROBE_QAI_PHYSICALADAPTERCAPS);
    agxw_probe_note_query(&r, AGXW_PROBE_QAI_64BITONLYCAPS);
    check(r.qai_types_requested ==
              ((1u << AGXW_PROBE_QAI_DRIVERCAPS) |
               (1u << AGXW_PROBE_QAI_PHYSICALADAPTERCAPS) |
               (1u << AGXW_PROBE_QAI_64BITONLYCAPS)),
          "physical-adapter and 64-bit-only queries are recorded");

    agxw_probe_note_query(&r, (enum agxw_probe_qai_bit)99);
    check(r.qai_types_requested ==
              ((1u << AGXW_PROBE_QAI_DRIVERCAPS) |
               (1u << AGXW_PROBE_QAI_PHYSICALADAPTERCAPS) |
               (1u << AGXW_PROBE_QAI_64BITONLYCAPS)),
          "an out-of-range query bit is ignored, not shifted out of range");
    agxw_probe_note_query(NULL, AGXW_PROBE_QAI_DRIVERCAPS); /* must not fault */

    agxw_probe_note_unsupported_query(&r, 16u);
    agxw_probe_note_unsupported_query(&r, 17u);
    agxw_probe_note_unsupported_query(&r, 0xFFFFFFFFu);
    check(r.unsupported_queries == 3u,
          "all unsupported queries contribute to the total");
    check(r.unsupported_query_type_count == 2u &&
              r.unsupported_query_type0 == 16u &&
              r.unsupported_query_type1 == 17u,
          "the first two raw unsupported QAI types are preserved exactly");
    agxw_probe_note_unsupported_query(NULL, 18u); /* must not fault */

    agxw_probe_note_query_call(&r, 5u, 8u, 12u, -1);
    agxw_probe_note_query_call(&r, 6u, 16u, 20u, 0);
    agxw_probe_note_query_call(&r, 7u, 24u, 28u, -2);
    agxw_probe_note_query_call(&r, 8u, 32u, 36u, -3);
    agxw_probe_note_query_call(&r, 9u, 40u, 44u, -4);
    check(r.query_call_count == 5u,
          "query trace preserves the total beyond retained capacity");
    check(r.query_trace[0].raw_type == 5u &&
              r.query_trace[0].input_size == 8u &&
              r.query_trace[0].output_size == 12u &&
              r.query_trace[0].status == -1,
          "query trace records exact type, sizes and status");
    check(r.query_trace[3].raw_type == 8u &&
              r.query_trace[3].status == -3,
          "query trace retains the exact fourth call");
    agxw_probe_note_query_call(NULL, 0u, 0u, 0u, 0);

    agxw_probe_note_pagetable_level(&r, 0);
    agxw_probe_note_pagetable_level(&r, 2);
    check(r.pagetable_levels_requested == 0x5u, "levels 0 and 2 recorded");
    agxw_probe_note_pagetable_level(&r, 32);
    agxw_probe_note_pagetable_level(&r, 0xFFFFFFFFu);
    check(r.pagetable_levels_requested == 0x5u,
          "an out-of-range level is ignored rather than shifting UB");
    agxw_probe_note_pagetable_level(NULL, 0);
}

static void test_full_start_record(void)
{
    struct agxw_full_start_result r;
    const int32_t backend_status = (int32_t)UINT32_C(0xC00000B5);
    const int32_t original_start_status = (int32_t)UINT32_C(0xC0000185);
    const int32_t returned_status = (int32_t)UINT32_C(0xC0000001);

    check(sizeof(r) == 48u, "FULL-start record ABI is exactly 48 bytes");
    check(AGXW_FULL_START_COMMIT_VALUE == UINT32_C(0x56584741),
          "FULL-start valid marker is the pinned AGXV commit value");

    agxw_full_start_result_capture(
        &r, -5, 5u, UINT32_C(0x1f), backend_status,
        original_start_status, returned_status);
    check(r.magic == AGXW_FULL_START_MAGIC, "FULL-start magic set");
    check(r.version == AGXW_FULL_START_VERSION,
          "FULL-start version set");
    check(r.struct_size == sizeof(r), "FULL-start struct_size set");
    check(r.start_mode == AGXW_START_MODE_FULL,
          "FULL-start mode is explicit");
    check(r.orchestrator_status == -5,
          "FULL-start orchestrator status is not collapsed");
    check(r.failed_stage == 5u, "FULL-start failing stage retained");
    check(r.acquired_mask == UINT32_C(0x1f),
          "FULL-start acquired prefix retained");
    check(r.backend_status == backend_status,
          "FULL-start exact current backend NTSTATUS retained");
    check(r.start_backend_status == original_start_status,
          "FULL-start original acquire NTSTATUS survives rollback failure");
    check(r.returned_status == returned_status,
          "FULL-start returned NTSTATUS recorded separately");
    check(r.stage_count == AGXW_FULL_START_STAGE_COUNT,
          "FULL-start record is self-describing");
    check(r.reserved == 0u, "FULL-start reserved field cleared");
    check(agxw_full_start_result_valid(&r) == 1,
          "captured FULL-start failure is structurally valid");

    agxw_full_start_result_capture(
        &r, 0, AGXW_FULL_START_NO_STAGE,
        (UINT32_C(1) << AGXW_FULL_START_STAGE_COUNT) - UINT32_C(1),
        0, 0, 0);
    check(agxw_full_start_result_valid(&r) == 1,
          "captured FULL-start success is structurally valid");
    check(r.acquired_mask == UINT32_C(0x1ff),
          "FULL-start success owns all nine stages");

    check(agxw_full_start_result_valid(NULL) == 0,
          "NULL FULL-start record is invalid");
    r.magic = 0;
    check(agxw_full_start_result_valid(&r) == 0,
          "foreign FULL-start magic is invalid");
    agxw_full_start_result_capture(&r, -4, 9u, 0, -1, -1, -1);
    check(agxw_full_start_result_valid(&r) == 0,
          "out-of-range FULL-start stage is invalid");
    agxw_full_start_result_capture(
        &r, -4, 0, UINT32_C(1) << AGXW_FULL_START_STAGE_COUNT,
        -1, -1, -1);
    check(agxw_full_start_result_valid(&r) == 0,
          "out-of-range FULL-start ownership bit is invalid");
    agxw_full_start_result_capture(&r, -4, 0, 0, -1, -1, -1);
    r.reserved = 1;
    check(agxw_full_start_result_valid(&r) == 0,
          "non-zero FULL-start reserved field is invalid");

    /* Must be total for callers assembling failure evidence. */
    agxw_full_start_result_capture(NULL, -4, 0, 0, -1, -1, -1);
}

static void test_gpummu_verdict(void)
{
    struct agxw_probe_result r;

    /* This is the single question the probe exists to answer, so its logic is
     * expressed once and tested directly. */
    agxw_probe_init(&r, AGXW_START_MODE_CAPS_PROBE);
    check(agxw_probe_gpummu_engaged(&r) == 0, "no queries: not engaged");

    agxw_probe_note_query(&r, AGXW_PROBE_QAI_DRIVERCAPS);
    check(agxw_probe_gpummu_engaged(&r) == 0,
          "DRIVERCAPS alone proves only that dxgkrnl started asking");

    agxw_probe_note_query(&r, AGXW_PROBE_QAI_GPUMMUCAPS);
    check(agxw_probe_gpummu_engaged(&r) == 0,
          "GPUMMUCAPS without PAGETABLELEVELDESC is not engagement -- it may "
          "have noted the claim and declined");

    agxw_probe_note_query(&r, AGXW_PROBE_QAI_PAGETABLELEVELDESC);
    check(agxw_probe_gpummu_engaged(&r) == 1,
          "DRIVERCAPS + GPUMMUCAPS + PAGETABLELEVELDESC establishes GpuMmu");

    /* A corrupt or foreign record must be unusable, not read as a verdict. */
    check(agxw_probe_gpummu_engaged(NULL) == -1, "NULL record is unusable");
    r.magic = 0;
    check(agxw_probe_gpummu_engaged(&r) == -1, "bad magic is unusable");
    agxw_probe_init(&r, AGXW_START_MODE_CAPS_PROBE);
    r.version = AGXW_PROBE_VERSION + 1;
    check(agxw_probe_gpummu_engaged(&r) == -1, "bad version is unusable");
    agxw_probe_init(&r, AGXW_START_MODE_CAPS_PROBE);
    r.struct_size = 4;
    check(agxw_probe_gpummu_engaged(&r) == -1, "bad struct_size is unusable");
}

int main(void)
{
    test_mode_resolution();
    test_policy_is_deny_by_default();
    test_probe_record();
    test_full_start_record();
    test_gpummu_verdict();
    printf("agxw-startmode: OK (%d checks)\n", g_checks);
    return 0;
}
