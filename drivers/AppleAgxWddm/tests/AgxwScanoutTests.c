/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the render side of the AppleDisplay scanout interface.
 *
 * The two properties under test both have SILENT failure modes -- a GUID
 * collision corrupts the stack at the first call, and misreading zeroed caps
 * means reusing a buffer that is still on the panel. Neither faults.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agxw_scanout.h"

static int g_checks;

static void check(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        printf("agxw-scanout: FAIL: %s\n", what);
        exit(1);
    }
}

/* struct apple_display_scanout_caps_v3, built by offset. */
#define CAPS_BYTES 72u
static unsigned char g_caps[CAPS_BYTES];

static void caps_reset(void)
{
    memset(g_caps, 0, sizeof(g_caps));
}

static void caps_set(uint32_t off, uint32_t v)
{
    memcpy(g_caps + off, &v, sizeof(v));
}

#define OFF_COMPLETION_SOURCE 28u
#define OFF_RETIREMENT_MODEL 32u
#define OFF_MAX_IRQL 40u
#define OFF_MAX_OUTSTANDING 44u

static void test_guid_distinctness(void)
{
    /* Property 1. A collision would hand a v2 negotiator a v3 vtable whose
     * PresentScanout takes an extra out-parameter -- stack corruption, not a
     * clean version mismatch. */
    check(agxw_scanout_guids_distinct() == 0,
          "all three interface GUIDs are pairwise distinct");

    check(memcmp(&agxw_scanout_guid_v1, &agxw_scanout_guid_v2,
                 sizeof(struct agxw_guid)) != 0, "v1 != v2");
    check(memcmp(&agxw_scanout_guid_v2, &agxw_scanout_guid_v3,
                 sizeof(struct agxw_guid)) != 0, "v2 != v3");
    check(memcmp(&agxw_scanout_guid_v1, &agxw_scanout_guid_v3,
                 sizeof(struct agxw_guid)) != 0, "v1 != v3");

    /* Pin the published values, so a transcription slip fails here rather than
     * by silently negotiating the wrong interface. */
    check(agxw_scanout_guid_v3.data1 == 0xc1d7a25bu, "v3 GUID data1 pinned");
    check(agxw_scanout_guid_v3.data4[7] == 0xf6u, "v3 GUID tail pinned");
    check(sizeof(struct agxw_guid) == 16, "a GUID is 16 bytes");
}

static void test_zeroed_caps_are_conservative(void)
{
    struct agxw_scanout_policy p;

    /* Property 2, the central one: zeroed caps must read as NO capability. */
    caps_reset();
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, 0, &p) == 0,
          "zeroed caps interpret");
    check(p.has_present_completion == 0, "zeroed caps: no completion source");
    check(p.requires_quiesce_for_retirement == 1,
          "zeroed caps: quiesce retirement");
    check(p.may_double_buffer == 0, "zeroed caps: MUST NOT double-buffer");
    check(p.completion_may_be_dispatch_level == 1,
          "zeroed caps: assume DISPATCH_LEVEL (assuming PASSIVE and being "
          "wrong bugchecks; the converse costs nothing)");
    check(p.max_outstanding_presents == 1, "zeroed caps: one present in flight");

    /* A failed query must be conservative even if the buffer happens to hold
     * capable-looking bytes. */
    caps_reset();
    caps_set(OFF_COMPLETION_SOURCE, 1);
    caps_set(OFF_RETIREMENT_MODEL, AGXW_SCANOUT_RETIREMENT_COMPLETION_GENERATION);
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, -1, &p) == 0,
          "failed query interprets");
    check(p.may_double_buffer == 0,
          "a FAILED query is conservative regardless of buffer contents");

    /* A short reply must be conservative: the missing tail reads as zero. */
    check(agxw_scanout_policy_from_caps(g_caps, 8, 0, &p) == 0,
          "short reply interprets");
    check(p.may_double_buffer == 0, "a SHORT reply is conservative");

    check(agxw_scanout_policy_from_caps(NULL, CAPS_BYTES, 0, &p) == 0,
          "NULL caps interpret");
    check(p.may_double_buffer == 0, "NULL caps are conservative");
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, 0, NULL) == -1,
          "NULL out-param is rejected");
}

static void test_capable_caps(void)
{
    struct agxw_scanout_policy p;

    caps_reset();
    caps_set(OFF_COMPLETION_SOURCE, 1); /* any non-NONE source */
    caps_set(OFF_RETIREMENT_MODEL, AGXW_SCANOUT_RETIREMENT_COMPLETION_GENERATION);
    caps_set(OFF_MAX_IRQL, 2);          /* DISPATCH_LEVEL */
    caps_set(OFF_MAX_OUTSTANDING, 3);
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, 0, &p) == 0,
          "capable caps interpret");
    check(p.has_present_completion == 1, "completion source detected");
    check(p.requires_quiesce_for_retirement == 0, "generation retirement");
    check(p.may_double_buffer == 1, "double buffering is permitted");
    check(p.max_outstanding_presents == 3, "outstanding presents carried");

    /* Both halves are required, and neither alone is sufficient. */
    caps_reset();
    caps_set(OFF_COMPLETION_SOURCE, 1);
    caps_set(OFF_RETIREMENT_MODEL, AGXW_SCANOUT_RETIREMENT_QUIESCE_BARRIER);
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, 0, &p) == 0, "interp");
    check(p.may_double_buffer == 0,
          "completions WITHOUT generation retirement cannot prove a buffer left "
          "the panel");

    caps_reset();
    caps_set(OFF_RETIREMENT_MODEL, AGXW_SCANOUT_RETIREMENT_COMPLETION_GENERATION);
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, 0, &p) == 0, "interp");
    check(p.may_double_buffer == 0,
          "generation retirement with NO completion source never advances");

    /* PASSIVE_LEVEL is the only thing that relaxes the IRQL assumption. */
    caps_reset();
    caps_set(OFF_COMPLETION_SOURCE, 1); /* an IRQL is only meaningful with one */
    caps_set(OFF_MAX_IRQL, 0);
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, 0, &p) == 0, "interp");
    check(p.completion_may_be_dispatch_level == 0,
          "an explicit PASSIVE_LEVEL, alongside a real completion source, is "
          "honoured");

    /* But PASSIVE with NO completion source is not a promise about anything --
     * a zero in a zeroed struct is not a positive statement. */
    caps_reset();
    caps_set(OFF_MAX_IRQL, 0);
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, 0, &p) == 0, "interp");
    check(p.completion_may_be_dispatch_level == 1,
          "PASSIVE_LEVEL without a completion source is not a promise");

    /* Zero outstanding presents is nonsensical; floor at one. */
    caps_reset();
    caps_set(OFF_MAX_OUTSTANDING, 0);
    check(agxw_scanout_policy_from_caps(g_caps, CAPS_BYTES, 0, &p) == 0, "interp");
    check(p.max_outstanding_presents == 1, "outstanding presents floors at 1");
}

static void test_negotiation_order(void)
{
    enum agxw_scanout_version order[3];
    uint32_t n = agxw_scanout_negotiation_order(order, 3);

    check(n == 3, "three versions to try");
    check(order[0] == AGXW_SCANOUT_V3, "most capable first");
    check(order[1] == AGXW_SCANOUT_V2, "then v2");
    check(order[2] == AGXW_SCANOUT_V1, "then v1");

    check(agxw_scanout_negotiation_order(order, 1) == 1, "capacity honoured");
    check(agxw_scanout_negotiation_order(NULL, 3) == 0, "NULL out rejected");
}

int main(void)
{
    test_guid_distinctness();
    test_zeroed_caps_are_conservative();
    test_capable_caps();
    test_negotiation_order();
    printf("agxw-scanout: OK (%d checks)\n", g_checks);
    return 0;
}
