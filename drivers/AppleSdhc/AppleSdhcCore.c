/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/*
 * Raw-interrupt-descriptor rewrite policy.  See AppleSdhcCore.h for the
 * disassembly that motivates every branch here.
 *
 * All multi-byte accesses go through the little-endian byte helpers below
 * rather than through a cast to uint16_t/uint32_t.  Two reasons: the host
 * tests feed hand-built byte arrays that must decode identically on any
 * build, and a byte-wise reader cannot trip an alignment fault if a future
 * caller hands over an unaligned buffer.  The two-byte write is the only
 * store this file performs, and it happens while the PnP manager holds the
 * devnode locked with the START IRP in flight, so there is no concurrent
 * reader to tear.
 */

#include "AppleSdhcCore.h"

#include <string.h>

static bool ntasi_sdhc_read_u16(const uint8_t *base, size_t limit,
                                size_t offset, uint16_t *value)
{
    if (offset > limit || limit - offset < 2u)
        return false;
    *value = (uint16_t)((uint16_t)base[offset] |
                        (uint16_t)((uint16_t)base[offset + 1u] << 8));
    return true;
}

static bool ntasi_sdhc_read_u32(const uint8_t *base, size_t limit,
                                size_t offset, uint32_t *value)
{
    if (offset > limit || limit - offset < 4u)
        return false;
    *value = (uint32_t)base[offset] |
             ((uint32_t)base[offset + 1u] << 8) |
             ((uint32_t)base[offset + 2u] << 16) |
             ((uint32_t)base[offset + 3u] << 24);
    return true;
}

static bool ntasi_sdhc_read_u64(const uint8_t *base, size_t limit,
                                size_t offset, uint64_t *value)
{
    unsigned index;
    uint64_t accumulated = 0u;

    if (offset > limit || limit - offset < 8u)
        return false;
    for (index = 0u; index < 8u; ++index)
        accumulated |= (uint64_t)base[offset + index] << (index * 8u);
    *value = accumulated;
    return true;
}

static void ntasi_sdhc_write_u16(uint8_t *base, size_t offset, uint16_t value)
{
    base[offset] = (uint8_t)(value & 0xffu);
    base[offset + 1u] = (uint8_t)((value >> 8) & 0xffu);
}

static void ntasi_sdhc_write_u64(uint8_t *base, size_t offset, uint64_t value)
{
    unsigned index;

    for (index = 0u; index < 8u; ++index)
        base[offset + index] = (uint8_t)((value >> (index * 8u)) & 0xffu);
}

/* Two or more bits set?  `mask & (mask - 1)` is the classic test. */
static bool ntasi_sdhc_multiple_processors(uint64_t mask)
{
    return mask != 0u && (mask & (mask - 1u)) != 0u;
}

/* The lowest set bit -- always a processor the arbiter actually granted. */
static uint64_t ntasi_sdhc_lowest_processor(uint64_t mask)
{
    return mask & (~mask + 1u);
}

bool ntasi_sdhc_decision_rewrites(enum ntasi_sdhc_decision decision)
{
    return decision == NTASI_SDHC_DECISION_REWRITE;
}

bool ntasi_sdhc_affinity_decision_pins(enum ntasi_sdhc_affinity_decision d)
{
    return d == NTASI_SDHC_AFFINITY_PIN;
}

/* ==========================================================================
 * Shared CM_RESOURCE_LIST walk
 *
 * Both policies latch the SAME descriptor -- the first CmResourceTypeInterrupt
 * in document order, because that is the one sdbus.sys copies into its device
 * extension (raw to +0x2c8, translated to +0x2dc).  Walking the list twice
 * from two hand-written loops would be two chances to disagree about which
 * descriptor that is, so there is exactly one loop.
 * ========================================================================== */

enum ntasi_sdhc_walk {
    NTASI_SDHC_WALK_FOUND = 0,
    NTASI_SDHC_WALK_ABSENT = 1,
    NTASI_SDHC_WALK_EMPTY = 2,
    NTASI_SDHC_WALK_MALFORMED = 3,
    NTASI_SDHC_WALK_NO_INTERRUPT = 4,
};

static size_t ntasi_sdhc_clamp_limit(size_t limit)
{
    return limit > NTASI_SDHC_MAX_RESOURCE_LIST_BYTES
               ? (size_t)NTASI_SDHC_MAX_RESOURCE_LIST_BYTES
               : limit;
}

static enum ntasi_sdhc_walk ntasi_sdhc_find_first_of_type(
    const uint8_t *list, size_t limit, uint8_t type, size_t *descriptor_out)
{
    uint32_t full_count = 0u;
    uint32_t full_index;
    size_t cursor;
    bool saw_descriptor = false;

    *descriptor_out = 0u;
    if (list == NULL)
        return NTASI_SDHC_WALK_ABSENT;

    if (!ntasi_sdhc_read_u32(list, limit,
                             NTASI_SDHC_RESOURCE_LIST_COUNT_OFFSET,
                             &full_count))
        return NTASI_SDHC_WALK_MALFORMED;
    if (full_count == 0u)
        return NTASI_SDHC_WALK_EMPTY;
    if (full_count > NTASI_SDHC_MAX_FULL_DESCRIPTORS)
        return NTASI_SDHC_WALK_MALFORMED;

    cursor = NTASI_SDHC_RESOURCE_LIST_FIRST_FULL_OFFSET;
    for (full_index = 0u; full_index < full_count; ++full_index) {
        uint32_t partial_count = 0u;
        uint32_t partial_index;
        size_t descriptor;

        if (!ntasi_sdhc_read_u32(list, limit,
                                 cursor + NTASI_SDHC_FULL_PARTIAL_LIST_OFFSET +
                                     NTASI_SDHC_PARTIAL_LIST_COUNT_OFFSET,
                                 &partial_count))
            return NTASI_SDHC_WALK_MALFORMED;
        if (partial_count > NTASI_SDHC_MAX_PARTIAL_DESCRIPTORS)
            return NTASI_SDHC_WALK_MALFORMED;

        /*
         * A CM_FULL_RESOURCE_DESCRIPTOR is InterfaceType + BusNumber (8) then
         * the CM_PARTIAL_RESOURCE_LIST header (8), so the first partial
         * descriptor sits 16 bytes in and the next full descriptor starts
         * immediately after the last partial one.
         */
        descriptor = cursor + NTASI_SDHC_FULL_PARTIAL_LIST_OFFSET +
                     NTASI_SDHC_PARTIAL_LIST_FIRST_OFFSET;
        for (partial_index = 0u; partial_index < partial_count;
             ++partial_index) {
            if (descriptor > limit ||
                limit - descriptor < NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE)
                return NTASI_SDHC_WALK_MALFORMED;
            saw_descriptor = true;

            if (list[descriptor + NTASI_SDHC_DESCRIPTOR_TYPE_OFFSET] == type) {
                *descriptor_out = descriptor;
                return NTASI_SDHC_WALK_FOUND;
            }

            descriptor += NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE;
        }
        cursor = descriptor;
    }

    return saw_descriptor ? NTASI_SDHC_WALK_NO_INTERRUPT
                          : NTASI_SDHC_WALK_EMPTY;
}

static enum ntasi_sdhc_walk ntasi_sdhc_find_first_interrupt(
    const uint8_t *list, size_t limit, size_t *descriptor_out)
{
    return ntasi_sdhc_find_first_of_type(
        list, limit, (uint8_t)NTASI_SDHC_RESOURCE_TYPE_INTERRUPT,
        descriptor_out);
}

/*
 * Re-derive the planned descriptor from the buffer and confirm it is byte for
 * byte what the plan described.  Both the apply and the revert path run this
 * first, so neither can write into a list that has changed shape since the
 * plan was made.  `expected_group` is what the field must currently hold.
 */
static int ntasi_sdhc_validate_plan(const uint8_t *list, size_t limit,
                                    const struct ntasi_sdhc_rewrite_plan *plan,
                                    uint16_t expected_group)
{
    uint16_t flags = 0u;
    uint16_t group = 0u;

    if (list == NULL || plan == NULL)
        return NTASI_SDHC_ERR_ARGUMENT;
    if (!ntasi_sdhc_decision_rewrites(plan->decision))
        return NTASI_SDHC_ERR_REFUSED;
    if (plan->group_offset !=
        plan->descriptor_offset + NTASI_SDHC_DESCRIPTOR_UNION_OFFSET)
        return NTASI_SDHC_ERR_REFUSED;
    if (plan->descriptor_offset > limit ||
        limit - plan->descriptor_offset < NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE)
        return NTASI_SDHC_ERR_REFUSED;

    if (list[plan->descriptor_offset + NTASI_SDHC_DESCRIPTOR_TYPE_OFFSET] !=
        (uint8_t)NTASI_SDHC_RESOURCE_TYPE_INTERRUPT)
        return NTASI_SDHC_ERR_REFUSED;
    if (!ntasi_sdhc_read_u16(list, limit,
                             plan->descriptor_offset +
                                 NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET, &flags))
        return NTASI_SDHC_ERR_REFUSED;
    if (flags != plan->flags)
        return NTASI_SDHC_ERR_REFUSED;
    if ((flags & (uint16_t)NTASI_SDHC_INTERRUPT_MESSAGE) == 0u)
        return NTASI_SDHC_ERR_REFUSED;
    if (!ntasi_sdhc_read_u16(list, limit, plan->group_offset, &group))
        return NTASI_SDHC_ERR_REFUSED;
    if (group != expected_group)
        return NTASI_SDHC_ERR_REFUSED;

    return NTASI_SDHC_OK;
}

enum ntasi_sdhc_decision ntasi_sdhc_plan_group_rewrite(
    const uint8_t *list, size_t limit, struct ntasi_sdhc_rewrite_plan *plan)
{
    size_t descriptor = 0u;
    uint16_t flags = 0u;
    uint16_t group = 0u;

    if (plan == NULL)
        return NTASI_SDHC_DECISION_MALFORMED;

    memset(plan, 0, sizeof(*plan));
    limit = ntasi_sdhc_clamp_limit(limit);

    switch (ntasi_sdhc_find_first_interrupt(list, limit, &descriptor)) {
    case NTASI_SDHC_WALK_ABSENT:
        plan->decision = NTASI_SDHC_DECISION_ABSENT;
        return plan->decision;
    case NTASI_SDHC_WALK_EMPTY:
        plan->decision = NTASI_SDHC_DECISION_EMPTY;
        return plan->decision;
    case NTASI_SDHC_WALK_NO_INTERRUPT:
        plan->decision = NTASI_SDHC_DECISION_NO_INTERRUPT;
        return plan->decision;
    case NTASI_SDHC_WALK_FOUND:
        break;
    case NTASI_SDHC_WALK_MALFORMED:
    default:
        plan->decision = NTASI_SDHC_DECISION_MALFORMED;
        return plan->decision;
    }

    /*
     * Both reads are inside the descriptor whose 20 bytes the walk already
     * bounds-checked, so neither can fail; the checks stay because a silent
     * partial decode is exactly the class of bug this driver works around.
     */
    if (!ntasi_sdhc_read_u16(list, limit,
                             descriptor + NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET,
                             &flags) ||
        !ntasi_sdhc_read_u16(list, limit,
                             descriptor + NTASI_SDHC_DESCRIPTOR_UNION_OFFSET,
                             &group)) {
        plan->decision = NTASI_SDHC_DECISION_MALFORMED;
        return plan->decision;
    }

    plan->descriptor_offset = descriptor;
    plan->group_offset = descriptor + NTASI_SDHC_DESCRIPTOR_UNION_OFFSET;
    plan->flags = flags;
    plan->original_group = group;

    /*
     * sdbus.sys latches the FIRST interrupt descriptor and never looks at
     * another, so the verdict is taken here -- a later message descriptor is
     * not a second chance, it is a descriptor sdbus will never read.
     */
    if ((flags & (uint16_t)NTASI_SDHC_INTERRUPT_MESSAGE) == 0u)
        plan->decision = NTASI_SDHC_DECISION_LINE_BASED;
    else if (group != 0u)
        plan->decision = NTASI_SDHC_DECISION_GROUP_ALREADY_SET;
    else
        plan->decision = NTASI_SDHC_DECISION_REWRITE;
    return plan->decision;
}

int ntasi_sdhc_apply_group_rewrite(uint8_t *list, size_t limit,
                                   const struct ntasi_sdhc_rewrite_plan *plan,
                                   uint16_t sentinel)
{
    int check;

    if (sentinel == 0u)
        return NTASI_SDHC_ERR_ARGUMENT;
    /* A REWRITE plan is only ever made for a field that currently reads 0. */
    check = ntasi_sdhc_validate_plan(list, limit, plan, 0u);
    if (check != NTASI_SDHC_OK)
        return check;
    if (plan->original_group != 0u)
        return NTASI_SDHC_ERR_REFUSED;

    ntasi_sdhc_write_u16(list, plan->group_offset, sentinel);
    return NTASI_SDHC_OK;
}

int ntasi_sdhc_revert_group_rewrite(
    uint8_t *list, size_t limit, const struct ntasi_sdhc_rewrite_plan *plan,
    uint16_t sentinel)
{
    int check;

    if (sentinel == 0u)
        return NTASI_SDHC_ERR_ARGUMENT;
    check = ntasi_sdhc_validate_plan(list, limit, plan, sentinel);
    if (check != NTASI_SDHC_OK)
        return check;

    ntasi_sdhc_write_u16(list, plan->group_offset, plan->original_group);
    return NTASI_SDHC_OK;
}

/* ==========================================================================
 * TRANSLATED affinity narrowing.  See AppleSdhcCore.h for the ntoskrnl
 * disassembly that makes IntPartIsInterruptSteerable's "mask == all CPUs" test
 * the thing that has to stop being true.
 * ========================================================================== */

/*
 * Re-derive the planned descriptor from the buffer and confirm it is what the
 * plan described.  `expected_affinity` is what the KAFFINITY must currently
 * hold: the original on the apply path, the pinned value on the revert path.
 */
static int ntasi_sdhc_validate_affinity_plan(
    const uint8_t *list, size_t limit,
    const struct ntasi_sdhc_affinity_plan *plan, uint64_t expected_affinity)
{
    uint16_t flags = 0u;
    uint16_t group = 0u;
    uint64_t affinity = 0u;

    if (list == NULL || plan == NULL)
        return NTASI_SDHC_ERR_ARGUMENT;
    if (!ntasi_sdhc_affinity_decision_pins(plan->decision))
        return NTASI_SDHC_ERR_REFUSED;
    if (plan->affinity_offset !=
        plan->descriptor_offset + NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET)
        return NTASI_SDHC_ERR_REFUSED;
    if (plan->descriptor_offset > limit ||
        limit - plan->descriptor_offset < NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE)
        return NTASI_SDHC_ERR_REFUSED;

    /*
     * The pinned value must be a single processor drawn from the granted set.
     * Re-derived rather than trusted, so a corrupted plan cannot widen the
     * mask or move the interrupt to a processor PnP never granted.
     */
    if (plan->pinned_affinity == 0u ||
        ntasi_sdhc_multiple_processors(plan->pinned_affinity))
        return NTASI_SDHC_ERR_REFUSED;
    if ((plan->pinned_affinity & plan->original_affinity) !=
        plan->pinned_affinity)
        return NTASI_SDHC_ERR_REFUSED;
    if (!ntasi_sdhc_multiple_processors(plan->original_affinity))
        return NTASI_SDHC_ERR_REFUSED;

    if (list[plan->descriptor_offset + NTASI_SDHC_DESCRIPTOR_TYPE_OFFSET] !=
        (uint8_t)NTASI_SDHC_RESOURCE_TYPE_INTERRUPT)
        return NTASI_SDHC_ERR_REFUSED;
    if (!ntasi_sdhc_read_u16(list, limit,
                             plan->descriptor_offset +
                                 NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET, &flags))
        return NTASI_SDHC_ERR_REFUSED;
    if (flags != plan->flags)
        return NTASI_SDHC_ERR_REFUSED;
    if (!ntasi_sdhc_read_u16(list, limit,
                             plan->descriptor_offset +
                                 NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET, &group))
        return NTASI_SDHC_ERR_REFUSED;
    if (group != plan->group || group != 0u)
        return NTASI_SDHC_ERR_REFUSED;
    if (!ntasi_sdhc_read_u64(list, limit, plan->affinity_offset, &affinity))
        return NTASI_SDHC_ERR_REFUSED;
    if (affinity != expected_affinity)
        return NTASI_SDHC_ERR_REFUSED;

    return NTASI_SDHC_OK;
}

enum ntasi_sdhc_affinity_decision ntasi_sdhc_plan_affinity_pin(
    const uint8_t *list, size_t limit, struct ntasi_sdhc_affinity_plan *plan)
{
    size_t descriptor = 0u;
    uint16_t flags = 0u;
    uint16_t group = 0u;
    uint64_t affinity = 0u;

    if (plan == NULL)
        return NTASI_SDHC_AFFINITY_MALFORMED;

    memset(plan, 0, sizeof(*plan));
    limit = ntasi_sdhc_clamp_limit(limit);

    switch (ntasi_sdhc_find_first_interrupt(list, limit, &descriptor)) {
    case NTASI_SDHC_WALK_ABSENT:
        plan->decision = NTASI_SDHC_AFFINITY_ABSENT;
        return plan->decision;
    case NTASI_SDHC_WALK_EMPTY:
        plan->decision = NTASI_SDHC_AFFINITY_EMPTY;
        return plan->decision;
    case NTASI_SDHC_WALK_NO_INTERRUPT:
        plan->decision = NTASI_SDHC_AFFINITY_NO_INTERRUPT;
        return plan->decision;
    case NTASI_SDHC_WALK_FOUND:
        break;
    case NTASI_SDHC_WALK_MALFORMED:
    default:
        plan->decision = NTASI_SDHC_AFFINITY_MALFORMED;
        return plan->decision;
    }

    if (!ntasi_sdhc_read_u16(list, limit,
                             descriptor + NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET,
                             &flags) ||
        !ntasi_sdhc_read_u16(list, limit,
                             descriptor + NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET,
                             &group) ||
        !ntasi_sdhc_read_u64(list, limit,
                             descriptor + NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET,
                             &affinity)) {
        plan->decision = NTASI_SDHC_AFFINITY_MALFORMED;
        return plan->decision;
    }

    plan->descriptor_offset = descriptor;
    plan->affinity_offset =
        descriptor + NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET;
    plan->flags = flags;
    plan->group = group;
    plan->original_affinity = affinity;

    /*
     * A non-zero group is already answered FALSE by
     * IntPartIsInterruptSteerable's first test, so there is nothing to do --
     * and this filter has no evidence about what a second group would mean on
     * this machine, so it declines rather than guesses.
     */
    if (group != 0u)
        plan->decision = NTASI_SDHC_AFFINITY_FOREIGN_GROUP;
    else if (affinity == 0u)
        plan->decision = NTASI_SDHC_AFFINITY_NO_TARGET;
    else if (!ntasi_sdhc_multiple_processors(affinity))
        plan->decision = NTASI_SDHC_AFFINITY_ALREADY_PINNED;
    else {
        plan->pinned_affinity = ntasi_sdhc_lowest_processor(affinity);
        plan->decision = NTASI_SDHC_AFFINITY_PIN;
    }
    return plan->decision;
}

int ntasi_sdhc_apply_affinity_pin(uint8_t *list, size_t limit,
                                  const struct ntasi_sdhc_affinity_plan *plan)
{
    int check = ntasi_sdhc_validate_affinity_plan(
        list, limit, plan, plan != NULL ? plan->original_affinity : 0u);

    if (check != NTASI_SDHC_OK)
        return check;

    ntasi_sdhc_write_u64(list, plan->affinity_offset, plan->pinned_affinity);
    return NTASI_SDHC_OK;
}

int ntasi_sdhc_revert_affinity_pin(uint8_t *list, size_t limit,
                                   const struct ntasi_sdhc_affinity_plan *plan)
{
    int check = ntasi_sdhc_validate_affinity_plan(
        list, limit, plan, plan != NULL ? plan->pinned_affinity : 0u);

    if (check != NTASI_SDHC_OK)
        return check;

    ntasi_sdhc_write_u64(list, plan->affinity_offset, plan->original_affinity);
    return NTASI_SDHC_OK;
}

/* ==========================================================================
 * Read-only observation.  See AppleSdhcCore.h.
 * ========================================================================== */

bool ntasi_sdhc_read_interrupt_view(const uint8_t *list, size_t limit,
                                    size_t descriptor_offset,
                                    struct ntasi_sdhc_descriptor_view *view)
{
    if (view == NULL)
        return false;
    memset(view, 0, sizeof(*view));
    if (list == NULL)
        return false;

    limit = ntasi_sdhc_clamp_limit(limit);
    if (descriptor_offset > limit ||
        limit - descriptor_offset < NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE)
        return false;
    if (list[descriptor_offset + NTASI_SDHC_DESCRIPTOR_TYPE_OFFSET] !=
        (uint8_t)NTASI_SDHC_RESOURCE_TYPE_INTERRUPT)
        return false;

    /*
     * All four reads sit inside the twenty bytes just bounds-checked, so none
     * of them can fail; they are still checked, because a silently truncated
     * decode published as evidence is exactly the class of defect this
     * project has already paid for.
     */
    if (!ntasi_sdhc_read_u16(list, limit,
                             descriptor_offset +
                                 NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET,
                             &view->flags) ||
        !ntasi_sdhc_read_u16(list, limit,
                             descriptor_offset +
                                 NTASI_SDHC_DESCRIPTOR_UNION_OFFSET,
                             &view->union_first) ||
        !ntasi_sdhc_read_u16(list, limit,
                             descriptor_offset +
                                 NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET,
                             &view->union_second) ||
        !ntasi_sdhc_read_u32(list, limit,
                             descriptor_offset +
                                 NTASI_SDHC_DESCRIPTOR_UNION_OFFSET + 4u,
                             &view->vector) ||
        !ntasi_sdhc_read_u64(list, limit,
                             descriptor_offset +
                                 NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET,
                             &view->affinity)) {
        memset(view, 0, sizeof(*view));
        return false;
    }
    return true;
}

/* ==========================================================================
 * Liveness.  See AppleSdhcCore.h for the boot failure that motivates every
 * branch here, and drivers/AppleBcmWifi/AppleBcmWifiCore.c:1104 for the
 * hardware-proven original this mirrors.
 * ========================================================================== */

uint32_t ntasi_sdhc_classify_liveness(uint32_t vendor_device,
                                      uint32_t command_status, uint32_t bar0,
                                      uint32_t expected_bar0,
                                      uint32_t link_status,
                                      int link_status_valid)
{
    uint32_t command = command_status & 0xffffu;
    uint32_t status = (command_status >> 16) & 0xffffu;

    /*
     * An Unsupported Request completed by the root complex reads as all-ones
     * ON THE PLATFORMS THAT COMPLETE IT.  A vendor ID of 0xffff or 0 is not a
     * device either way, so this is the cheapest true statement available.
     */
    if (vendor_device == 0xffffffffu || (vendor_device & 0xffffu) == 0xffffu ||
        (vendor_device & 0xffffu) == 0u)
        return (uint32_t)NTASI_SDHC_LIVENESS_FUNCTION_GONE;
    if (command_status == 0xffffffffu)
        return (uint32_t)NTASI_SDHC_LIVENESS_FUNCTION_GONE;

    /*
     * Something answered.  It had better be the GL9755: PECONF at 0x44 is a
     * Genesys vendor register, and the only thing worse than refusing to help
     * a device is writing a vendor register into a different vendor's
     * function.  This is also the last line of defence if this driver is ever
     * put into a stack the INF did not put it in.
     */
    if (vendor_device != NTASI_SDHC_PCI_VENDOR_DEVICE)
        return (uint32_t)NTASI_SDHC_LIVENESS_WRONG_FUNCTION;

    /*
     * The link is only part of the verdict when it could actually be read AND
     * the function implements DL Link Active reporting.  A missing PCI Express
     * capability is not evidence either way, and neither is a bit the device
     * is permitted to hardwire to zero -- see
     * ntasi_sdhc_link_status_is_evidence() and the derivation above
     * NTASI_SDHC_PCIE_LINK_DLL_ACTIVE_REPORTING in AppleSdhcCore.h.  The
     * caller owns that gate, because it is the only one holding the Link
     * Capabilities dword.
     */
    if (link_status_valid &&
        (link_status & NTASI_SDHC_PCIE_LINK_ACTIVE) == 0u)
        return (uint32_t)NTASI_SDHC_LIVENESS_LINK_DOWN;

    /* Memory Space Enable clear means every BAR access is an Unsupported
     * Request.  On this platform that is an external abort or a transaction
     * that never completes, not a returned 0xffffffff. */
    if ((command & NTASI_SDHC_PCI_COMMAND_MEMORY_SPACE) == 0u)
        return (uint32_t)NTASI_SDHC_LIVENESS_MEMORY_DISABLED;

    /* A function-level reset also reverts the BARs to zero.  Comparing
     * against the base the OS assigned catches a reset that left memory
     * decode on.  Only checked when the caller knows what to expect. */
    if (expected_bar0 != 0u && (bar0 & ~0xfu) != (expected_bar0 & ~0xfu))
        return (uint32_t)NTASI_SDHC_LIVENESS_BAR_LOST;

    /*
     * Signaled Target Abort is checked BEFORE the generic error mask and is
     * fail-closed, unlike every other latched bit: it means this function has
     * already refused a transaction addressed to it, i.e. an address inside
     * its own BAR is not backed.  The second attempt is the one that does not
     * return.
     */
    if ((status & NTASI_SDHC_PCI_STATUS_SIGNALED_TARGET_ABORT) != 0u)
        return (uint32_t)NTASI_SDHC_LIVENESS_TARGET_ABORT;

    if ((status & NTASI_SDHC_PCI_STATUS_ERROR_MASK) != 0u)
        return (uint32_t)NTASI_SDHC_LIVENESS_ERROR_LATCHED;

    return (uint32_t)NTASI_SDHC_LIVENESS_OK;
}

bool ntasi_sdhc_link_status_is_evidence(uint32_t link_capabilities)
{
    /*
     * An all-ones dword is not a capability register, it is an Unsupported
     * Request that the root complex happened to complete.  Refuse it here so
     * "the read failed" can never be mistaken for "every optional feature is
     * implemented".
     */
    if (link_capabilities == 0xffffffffu)
        return false;
    return (link_capabilities & NTASI_SDHC_PCIE_LINK_DLL_ACTIVE_REPORTING) !=
           0u;
}

uint32_t ntasi_sdhc_classify_width(uint32_t clock_control_u32,
                                   uint32_t capabilities_u32,
                                   uint32_t clock_control_u16,
                                   uint32_t software_reset_u8,
                                   uint32_t capabilities_u16)
{
    bool ulong_dead;
    bool subword_all_ones;
    bool consistent;

    /*
     * Order matters.  When BOTH widths read all-ones every comparison below is
     * trivially "consistent", so the dead-aperture case has to be taken first
     * or a completely unresponsive BAR would be reported as healthy.
     */
    ulong_dead =
        (clock_control_u32 == 0xffffffffu) && (capabilities_u32 == 0xffffffffu);
    if (ulong_dead)
        return (uint32_t)NTASI_SDHC_WIDTH_ULONG_DEAD;

    consistent = (clock_control_u16 == (clock_control_u32 & 0xffffu)) &&
                 (software_reset_u8 == ((clock_control_u32 >> 24) & 0xffu)) &&
                 (capabilities_u16 == (capabilities_u32 & 0xffffu));
    if (consistent)
        return (uint32_t)NTASI_SDHC_WIDTH_CONSISTENT;

    subword_all_ones = (clock_control_u16 == 0xffffu) &&
                       (software_reset_u8 == 0xffu) &&
                       (capabilities_u16 == 0xffffu);
    if (subword_all_ones)
        return (uint32_t)NTASI_SDHC_WIDTH_ALL_ONES;

    return (uint32_t)NTASI_SDHC_WIDTH_MISMATCH;
}

bool ntasi_sdhc_liveness_permits_aperture(uint32_t liveness)
{
    return liveness == (uint32_t)NTASI_SDHC_LIVENESS_OK ||
           liveness == (uint32_t)NTASI_SDHC_LIVENESS_ERROR_LATCHED;
}

bool ntasi_sdhc_liveness_permits_config(uint32_t liveness)
{
    /*
     * Weaker than the aperture bar on purpose.  Config space answers while
     * memory decode is off and while the BARs have reverted -- those verdicts
     * describe the BAR, not the function -- so the vendor registers at
     * 0x40/0x44 stay readable, and PECONF stays REPAIRABLE, in exactly the
     * states where touching the aperture would be fatal.  A link that is down,
     * a function that is gone, a wrong function, and a latched target abort
     * are all refused outright.
     */
    return liveness == (uint32_t)NTASI_SDHC_LIVENESS_OK ||
           liveness == (uint32_t)NTASI_SDHC_LIVENESS_ERROR_LATCHED ||
           liveness == (uint32_t)NTASI_SDHC_LIVENESS_MEMORY_DISABLED ||
           liveness == (uint32_t)NTASI_SDHC_LIVENESS_BAR_LOST;
}

bool ntasi_sdhc_aperture_permits(uint64_t base, uint32_t length,
                                 uint32_t required)
{
    if (base == 0u || required == 0u)
        return false;
    return length >= required;
}

bool ntasi_sdhc_find_pcie_capability(bool (*read)(void *context,
                                                  uint32_t offset,
                                                  uint32_t *value),
                                     void *context, uint32_t *offset)
{
    uint32_t status = 0u;
    uint32_t pointer = 0u;
    unsigned hop;

    if (offset == NULL)
        return false;
    *offset = 0u;
    if (read == NULL)
        return false;

    /* PCI Status bit 4, CAP_LIST: without it there is no list to walk and
     * following the pointer at 0x34 would be following a reserved byte. */
    if (!read(context, 0x04u, &status) || status == 0xffffffffu)
        return false;
    if ((((status >> 16) & 0xffffu) & 0x0010u) == 0u)
        return false;

    if (!read(context, 0x34u, &pointer) || pointer == 0xffffffffu)
        return false;
    pointer &= 0xfcu;

    for (hop = 0u; hop < NTASI_SDHC_MAX_CAPABILITY_HOPS; ++hop) {
        uint32_t header = 0u;

        /*
         * Every pointer is validated BEFORE it is followed.  A capability
         * cannot live in the standard header, cannot reach past the 256-byte
         * legacy config space, and must leave room for its own two-byte
         * header -- so a corrupt list terminates here rather than turning
         * into a read at an arbitrary offset.
         */
        if (pointer < 0x40u || pointer > 0xfcu)
            return false;
        if (!read(context, pointer, &header) || header == 0xffffffffu)
            return false;
        if ((header & 0xffu) == NTASI_SDHC_PCI_CAPABILITY_ID_EXPRESS) {
            *offset = pointer;
            return true;
        }
        pointer = (header >> 8) & 0xfcu;
        if (pointer == 0u)
            return false;
    }
    /* Ran out of hops: a list that long is a loop, not a device. */
    return false;
}

bool ntasi_sdhc_find_memory_aperture(const uint8_t *list, size_t limit,
                                     uint64_t *base, uint32_t *length)
{
    size_t descriptor = 0u;
    uint64_t start = 0u;
    uint32_t bytes = 0u;

    if (base == NULL || length == NULL)
        return false;
    *base = 0u;
    *length = 0u;

    limit = ntasi_sdhc_clamp_limit(limit);
    if (ntasi_sdhc_find_first_of_type(
            list, limit, (uint8_t)NTASI_SDHC_RESOURCE_TYPE_MEMORY,
            &descriptor) != NTASI_SDHC_WALK_FOUND)
        return false;

    if (!ntasi_sdhc_read_u64(list, limit,
                             descriptor +
                                 NTASI_SDHC_DESCRIPTOR_MEMORY_START_OFFSET,
                             &start) ||
        !ntasi_sdhc_read_u32(list, limit,
                             descriptor +
                                 NTASI_SDHC_DESCRIPTOR_MEMORY_LENGTH_OFFSET,
                             &bytes))
        return false;

    *base = start;
    *length = bytes;
    return true;
}
