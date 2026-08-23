/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef AGXW_SCANOUT_H
#define AGXW_SCANOUT_H

/*
 * Consumption side of the AppleDisplay <-> render private interface
 * (drivers/AppleDisplay/AppleDisplayGpuInterface.h). This is the render half of
 * that ABI: the display side publishes it, we negotiate and interpret it.
 *
 * WHAT IS HERE: the negotiation order and the caps interpretation -- the parts
 * that are pure logic and therefore host-testable. The IRP_MN_QUERY_INTERFACE
 * plumbing that actually fetches the vtable lives in km/ and needs hardware.
 *
 * TWO SAFETY PROPERTIES ARE ENFORCED HERE BECAUSE THE FAILURE MODES ARE SILENT:
 *
 *   1. GUID DISTINCTNESS. Each interface version has its own GUID precisely so
 *      a v2 negotiator can never be handed a v3 vtable -- v3's PresentScanout
 *      takes an extra out-parameter, so a collision would be stack corruption
 *      at the first call rather than a clean version mismatch. We hold all
 *      three GUIDs, so we check all three pairs.
 *
 *   2. A ZEROED CAPS STRUCT MUST READ AS "NO CAPABILITY". If a query fails, or
 *      replies short, or a future field is left unwritten, the bytes we read
 *      are zero. Every capability in this interface is therefore encoded so
 *      that zero is the conservative answer: no completion source, quiesce-
 *      barrier retirement, no vsync. Interpreting zeroed caps as "capable"
 *      would mean reusing a buffer that is still on the panel.
 */

#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* Mirrors of the display side's enums. Kept as our own names so this header
 * has no build dependency on another driver's tree, and asserted equal to the
 * published values in tests/AgxwScanoutTests.c. */
enum agxw_scanout_completion_source {
    AGXW_SCANOUT_COMPLETION_NONE = 0
};

enum agxw_scanout_retirement_model {
    AGXW_SCANOUT_RETIREMENT_QUIESCE_BARRIER = 0,
    AGXW_SCANOUT_RETIREMENT_COMPLETION_GENERATION = 1
};

/* Interface versions, most capable first -- the order we negotiate in. */
enum agxw_scanout_version {
    AGXW_SCANOUT_V1 = 1,
    AGXW_SCANOUT_V2 = 2,
    AGXW_SCANOUT_V3 = 3
};

/* A 16-byte GUID, host-representable so the distinctness check needs no
 * Windows headers. */
struct agxw_guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

/* The three published interface GUIDs, transcribed from
 * AppleDisplayGpuInterface.h. The transcription is checked against the
 * published initialisers in km/, which does include that header. */
extern const struct agxw_guid agxw_scanout_guid_v1;
extern const struct agxw_guid agxw_scanout_guid_v2;
extern const struct agxw_guid agxw_scanout_guid_v3;

/* Returns 0 if all three GUIDs are pairwise distinct, -1 otherwise.
 * Property 1 above. */
int agxw_scanout_guids_distinct(void);

/*
 * What the render side may actually do, derived from a caps reply. Every field
 * is false/conservative when the caps are zeroed.
 */
struct agxw_scanout_policy {
    /* Safe to double-buffer: retirement is observable without a panel power
     * cycle, so a displaced buffer can be reused. */
    uint8_t may_double_buffer;
    /* Retirement requires the D3 + RTKit quiesce barrier; a displaced surface
     * cannot be reused while the adapter is live. */
    uint8_t requires_quiesce_for_retirement;
    /* A present completion callback will be delivered. */
    uint8_t has_present_completion;
    /* Completion callbacks may run at DISPATCH_LEVEL, so our handler must be
     * written for it. Reported conservatively: TRUE unless the display side
     * positively says PASSIVE_LEVEL only. The display header warns this can
     * change from PASSIVE to DISPATCH without an interface version bump. */
    uint8_t completion_may_be_dispatch_level;
    /* Presents we may have outstanding at once. Always >= 1. */
    uint32_t max_outstanding_presents;
};

/*
 * Interpret a caps reply.
 *
 * `reply_bytes` is how many bytes the display side actually wrote; a short
 * reply is treated as though the missing tail were zero, which by property 2
 * yields the conservative policy. `query_status` is the NTSTATUS-like result of
 * the query: any non-zero (failure) value forces the fully conservative policy
 * regardless of buffer contents.
 *
 * Returns 0 on success (policy always written), -1 only for a NULL out-param.
 */
int agxw_scanout_policy_from_caps(const void *caps, uint32_t reply_bytes,
                                  int32_t query_status,
                                  struct agxw_scanout_policy *out_policy);

/*
 * The version negotiation order: most capable first. Writes up to `capacity`
 * entries and returns the count. Callers try each in turn and take the first
 * that succeeds.
 */
uint32_t agxw_scanout_negotiation_order(enum agxw_scanout_version *out,
                                        uint32_t capacity);

#if defined(__cplusplus)
}
#endif

#endif /* AGXW_SCANOUT_H */
