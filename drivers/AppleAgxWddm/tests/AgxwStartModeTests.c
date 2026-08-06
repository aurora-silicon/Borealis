/* SPDX-License-Identifier: MIT */
/*
 * Host tests for start-mode policy and caps-probe telemetry.
 *
 * The property that matters most here is a NEGATIVE one: no mode except an
 * explicitly-selected caps probe may publish an adapter, and caps probe must
 * never permit anything that touches hardware or lets the OS allocate. A
 * default-on or over-permissive mode would publish a render adapter with no GPU
 * behind it, which the OS will act on.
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

    /* FULL must not be honourable while the hardware lift does not exist: a
     * stale registry value from a future build must not half-start this one. */
    check(agxw_start_mode_from_registry(AGXW_START_MODE_FULL, 1) ==
              AGXW_START_MODE_DISABLED,
          "FULL is refused until the hardware lift exists");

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
    check(r.reported_wddm_version == 0x2000u, "record echoes WDDM 2.0");
    check(r.reported_segment_count == 1, "record echoes one segment");

    agxw_probe_note_query(&r, AGXW_PROBE_QAI_DRIVERCAPS);
    check(r.qai_types_requested == (1u << AGXW_PROBE_QAI_DRIVERCAPS),
          "a query is recorded");
    agxw_probe_note_query(&r, AGXW_PROBE_QAI_DRIVERCAPS);
    check(r.qai_types_requested == (1u << AGXW_PROBE_QAI_DRIVERCAPS),
          "recording a query twice is idempotent");

    agxw_probe_note_query(&r, (enum agxw_probe_qai_bit)99);
    check(r.qai_types_requested == (1u << AGXW_PROBE_QAI_DRIVERCAPS),
          "an out-of-range query bit is ignored, not shifted out of range");
    agxw_probe_note_query(NULL, AGXW_PROBE_QAI_DRIVERCAPS); /* must not fault */

    agxw_probe_note_pagetable_level(&r, 0);
    agxw_probe_note_pagetable_level(&r, 2);
    check(r.pagetable_levels_requested == 0x5u, "levels 0 and 2 recorded");
    agxw_probe_note_pagetable_level(&r, 32);
    agxw_probe_note_pagetable_level(&r, 0xFFFFFFFFu);
    check(r.pagetable_levels_requested == 0x5u,
          "an out-of-range level is ignored rather than shifting UB");
    agxw_probe_note_pagetable_level(NULL, 0);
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
    test_gpummu_verdict();
    printf("agxw-startmode: OK (%d checks)\n", g_checks);
    return 0;
}
