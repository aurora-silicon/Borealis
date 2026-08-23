/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
/* Apple ACIO bring-up state machine. See AppleUsb4AcioCore.h for the sequence
 * and its provenance. */

#include "AppleUsb4AcioCore.h"

#include <string.h>

/* Apple's power-state values, not ordinals: 5 is the PWRGATE/reset transition
 * and 7 is ACTIVE. */
#define ACIO_POWER_STATE_INITIAL 5u
#define ACIO_POWER_STATE_RUNNING 7u
/* State 5 votes logical 0,1,2. State 7 additionally votes logical 4 -- the
 * parent CIO domain, dropped by an earlier implementation on the theory that
 * "index 4 is out of bounds", which it is only if the index is read as an
 * array subscript rather than as Apple's logical name for a domain. */
#define ACIO_DOMAINS_INITIAL 0x07u
#define ACIO_DOMAINS_RUNNING 0x17u

const char *ntasi_acio_error_name(uint32_t error)
{
    switch (error) {
    case NTASI_ACIO_OK:
        return "none";
    case NTASI_ACIO_ERR_ARGUMENT:
        return "argument";
    case NTASI_ACIO_ERR_PHASE:
        return "bad-phase";
    case NTASI_ACIO_ERR_POWER_INITIAL:
        return "power-state5";
    case NTASI_ACIO_ERR_POWER_RUNNING:
        return "power-state7";
    case NTASI_ACIO_ERR_BLOCK_INIT:
        return "cio-block-init";
    case NTASI_ACIO_ERR_PHY:
        return "phy-routed";
    case NTASI_ACIO_ERR_M3_START:
        return "m3-start";
    case NTASI_ACIO_ERR_M3_RTKIT:
        return "m3-rtkit-boot";
    case NTASI_ACIO_ERR_FW_READY:
        return "fw-ready-timeout";
    case NTASI_ACIO_ERR_TUNABLES:
        return "tunables";
    case NTASI_ACIO_ERR_DMA_PROTECTION:
        return "dma-protection";
    case NTASI_ACIO_ERR_NHI:
        return "nhi-start";
    case NTASI_ACIO_ERR_CABLE:
        return "cable-info";
    default:
        return "unknown";
    }
}

const char *ntasi_acio_phase_name(enum ntasi_acio_phase phase)
{
    switch (phase) {
    case NTASI_ACIO_PHASE_OFF:
        return "off";
    case NTASI_ACIO_PHASE_POWERED_INITIAL:
        return "powered-initial";
    case NTASI_ACIO_PHASE_PHY_ROUTED:
        return "phy-routed";
    case NTASI_ACIO_PHASE_POWERED_RUNNING:
        return "powered-running";
    case NTASI_ACIO_PHASE_BLOCK_READY:
        return "block-ready";
    case NTASI_ACIO_PHASE_M3_RUNNING:
        return "m3-running";
    case NTASI_ACIO_PHASE_FIRMWARE_READY:
        return "firmware-ready";
    case NTASI_ACIO_PHASE_NHI_READY:
        return "nhi-ready";
    case NTASI_ACIO_PHASE_FAILED:
        return "failed";
    default:
        return "unknown";
    }
}

int ntasi_acio_power_domain_index(uint32_t gate_count, uint32_t logical, uint32_t *adt_index)
{
    if (!adt_index || gate_count == 0)
        return NTASI_ACIO_ERR_ARGUMENT;
    /* Logical 3 is not a name Apple uses. Accepting it would silently map to
     * ADT entry 4, which on a 4-gate part does not exist. */
    if (logical > 4 || logical == 3)
        return NTASI_ACIO_ERR_ARGUMENT;

    uint32_t index;
    if (gate_count > 3) {
        /* csinc/csel: (logical == 4) ? 0 : logical + 1 */
        index = logical == 4 ? 0u : logical + 1u;
    } else {
        /* The 3-gate layout does not remap. Covering only the >3 branch would
         * leave this one free to invert unnoticed. */
        if (logical == 4)
            return NTASI_ACIO_ERR_ARGUMENT;
        index = logical;
    }

    if (index >= gate_count)
        return NTASI_ACIO_ERR_ARGUMENT;
    *adt_index = index;
    return NTASI_ACIO_OK;
}

int ntasi_acio_cable_info(bool thunderbolt, bool active_cable, bool link_training,
                          bool twenty_gbps, bool legacy_adapter, bool flipped,
                          uint32_t *cable_info)
{
    if (!cable_info)
        return NTASI_ACIO_ERR_ARGUMENT;

    uint32_t value = NTASI_ACIO_CABLE_PRESENT;
    if (thunderbolt) {
        value |= NTASI_ACIO_CABLE_TBT2_3;
        if (link_training)
            value |= NTASI_ACIO_CABLE_LINK_TRAINING;
        if (active_cable)
            value |= NTASI_ACIO_CABLE_ACTIVE;
        if (legacy_adapter)
            value |= NTASI_ACIO_CABLE_LEGACY_ADAPTER;
        if (twenty_gbps)
            value |= NTASI_ACIO_CABLE_20_GBPS;
    } else {
        /* A native USB4 link is always reported as an active cable, and none
         * of the Thunderbolt-legacy descriptors apply. Linux does the same
         * (apple.c:646-651); mixing the two sets is what the firmware treats
         * as an invalid cable transition. */
        value |= NTASI_ACIO_CABLE_ACTIVE;
    }
    if (flipped)
        value |= NTASI_ACIO_CABLE_ORIENTATION_REVERSE;

    *cable_info = value;
    return NTASI_ACIO_OK;
}

int ntasi_acio_m3_release_value(uint32_t current, uint32_t *next)
{
    if (!next)
        return NTASI_ACIO_ERR_ARGUMENT;
    /* OR, never assign. The remaining fields of rc+0x0c are undocumented and
     * clearing them is a change nobody can reason about. */
    *next = current | NTASI_ACIO_M3_CTRL_START;
    return NTASI_ACIO_OK;
}

bool ntasi_acio_firmware_ready(uint32_t state)
{
    return (state & NTASI_ACIO_M3_STAT_MASK) == NTASI_ACIO_M3_STAT_READY;
}

static int fail(struct ntasi_acio_controller *controller, uint32_t error, uint32_t detail)
{
    controller->last_error = error;
    controller->last_error_detail = detail;
    controller->phase = NTASI_ACIO_PHASE_FAILED;
    return (int)error;
}

int ntasi_acio_init(struct ntasi_acio_controller *controller,
                    const struct ntasi_acio_resources *resources,
                    const struct ntasi_acio_ops *ops, void *context)
{
    if (!controller || !resources || !ops)
        return NTASI_ACIO_ERR_ARGUMENT;
    /* Check the whole vtable now. A missing callback discovered mid-sequence
     * would crash on a half-powered complex, and a crash does not run the
     * teardown that a half-powered complex requires. */
    if (!ops->read32 || !ops->write32 || !ops->delay_us || !ops->now_us ||
        !ops->set_power_state || !ops->set_phy_routed || !ops->clear_phy_routed ||
        !ops->block_init_request || !ops->block_init_done || !ops->rtkit_boot ||
        !ops->rtkit_shutdown || !ops->apply_tunables || !ops->dma_protection_start ||
        !ops->dma_protection_stop || !ops->nhi_start || !ops->nhi_stop)
        return NTASI_ACIO_ERR_ARGUMENT;
    if (!resources->rc_base || !resources->nhi_base || !resources->pdf_base ||
        !resources->power_gate_count || !resources->ring_count)
        return NTASI_ACIO_ERR_ARGUMENT;

    memset(controller, 0, sizeof(*controller));
    controller->resources = *resources;
    controller->ops = ops;
    controller->context = context;
    controller->phase = NTASI_ACIO_PHASE_OFF;
    return NTASI_ACIO_OK;
}

int ntasi_acio_start(struct ntasi_acio_controller *controller, uint32_t cable_info,
                     bool thunderbolt, bool flipped)
{
    if (!controller || !controller->ops)
        return NTASI_ACIO_ERR_ARGUMENT;
    const struct ntasi_acio_ops *ops = controller->ops;
    void *ctx = controller->context;

    /* An ACIO complex with no cable described has nothing to route, and Apple's
     * firmware faults rather than idling if it is later handed a different
     * cable without a shutdown in between. */
    if (cable_info == 0)
        return fail(controller, NTASI_ACIO_ERR_CABLE, 0);
    if (controller->phase != NTASI_ACIO_PHASE_OFF &&
        controller->phase != NTASI_ACIO_PHASE_FAILED)
        return fail(controller, NTASI_ACIO_ERR_PHASE, (uint32_t)controller->phase);

    controller->last_error = NTASI_ACIO_OK;
    controller->last_error_detail = 0;

    controller->power_initial_done = true;
    if (!ops->set_power_state(ctx, ACIO_POWER_STATE_INITIAL, ACIO_DOMAINS_INITIAL))
        return fail(controller, NTASI_ACIO_ERR_POWER_INITIAL, ACIO_DOMAINS_INITIAL);
    controller->phase = NTASI_ACIO_PHASE_POWERED_INITIAL;

    controller->phy_routed_done = true;
    if (!ops->set_phy_routed(ctx, thunderbolt, flipped))
        return fail(controller, NTASI_ACIO_ERR_PHY, thunderbolt ? 1u : 0u);
    controller->phase = NTASI_ACIO_PHASE_PHY_ROUTED;

    controller->power_running_done = true;
    if (!ops->set_power_state(ctx, ACIO_POWER_STATE_RUNNING, ACIO_DOMAINS_RUNNING))
        return fail(controller, NTASI_ACIO_ERR_POWER_RUNNING, ACIO_DOMAINS_RUNNING);
    controller->phase = NTASI_ACIO_PHASE_POWERED_RUNNING;

    /* Block init: request, then wait for done. Until this completes the RC
     * window does not decode, so everything after it would abort. */
    if (!ops->block_init_request(ctx))
        return fail(controller, NTASI_ACIO_ERR_BLOCK_INIT, NTASI_ACIO_CTRL_INIT_REQ);
    {
        const uint64_t deadline = ops->now_us(ctx) + NTASI_ACIO_INIT_TIMEOUT_US;
        bool done = false;
        for (;;) {
            if (!ops->block_init_done(ctx, &done))
                return fail(controller, NTASI_ACIO_ERR_BLOCK_INIT, 0);
            if (done)
                break;
            if (ops->now_us(ctx) >= deadline)
                return fail(controller, NTASI_ACIO_ERR_BLOCK_INIT, NTASI_ACIO_CTRL_INIT_DONE);
            ops->delay_us(ctx, NTASI_ACIO_INIT_POLL_US);
        }
    }
    controller->phase = NTASI_ACIO_PHASE_BLOCK_READY;

    /* Release the M3. This is the first RC-window access of the whole
     * sequence, and the one whose absence rebooted the target. */
    {
        bool ok = false;
        const uint32_t current =
            ops->read32(ctx, controller->resources.rc_base + NTASI_ACIO_M3_CTRL, &ok);
        if (!ok)
            return fail(controller, NTASI_ACIO_ERR_M3_START, 0);
        controller->m3_control_before = current;

        uint32_t next = 0;
        const int status = ntasi_acio_m3_release_value(current, &next);
        if (status != NTASI_ACIO_OK)
            return fail(controller, NTASI_ACIO_ERR_M3_START, current);
        if (!ops->write32(ctx, controller->resources.rc_base + NTASI_ACIO_M3_CTRL, next))
            return fail(controller, NTASI_ACIO_ERR_M3_START, next);
        controller->m3_control_after = next;
    }

    controller->rtkit_attempted = true;
    if (!ops->rtkit_boot(ctx, NTASI_ACIO_RTKIT_TIMEOUT_US))
        return fail(controller, NTASI_ACIO_ERR_M3_RTKIT, 0);
    controller->phase = NTASI_ACIO_PHASE_M3_RUNNING;

    /* Firmware readiness. The first sample is kept so a state that NEVER
     * changed can be distinguished from one that changed but never arrived:
     * the first means nothing is executing, the second means it is executing
     * and stuck, and those have different fixes. */
    {
        bool ok = false;
        uint32_t state =
            ops->read32(ctx, controller->resources.rc_base + NTASI_ACIO_M3_STAT, &ok);
        if (!ok)
            return fail(controller, NTASI_ACIO_ERR_FW_READY, 0);
        const uint32_t first = state;
        const uint64_t deadline = ops->now_us(ctx) + NTASI_ACIO_READY_TIMEOUT_US;
        while (!ntasi_acio_firmware_ready(state)) {
            if (ops->now_us(ctx) >= deadline)
                return fail(controller, NTASI_ACIO_ERR_FW_READY,
                            state == first ? first : state);
            ops->delay_us(ctx, NTASI_ACIO_READY_POLL_US);
            state = ops->read32(ctx, controller->resources.rc_base + NTASI_ACIO_M3_STAT, &ok);
            if (!ok)
                return fail(controller, NTASI_ACIO_ERR_FW_READY, first);
        }
    }
    controller->phase = NTASI_ACIO_PHASE_FIRMWARE_READY;

    /* Tunables go on AFTER the firmware is ready, not before: Linux applies
     * the RC tunables at apple.c:576, immediately following the readiness
     * poll. Applying them to a window whose owner is not yet running writes
     * into registers that may be re-initialised out from under them. */
    if (!ops->apply_tunables(ctx, &controller->resources))
        return fail(controller, NTASI_ACIO_ERR_TUNABLES, 0);

    controller->dma_protection_attempted = true;
    if (!ops->dma_protection_start(ctx))
        return fail(controller, NTASI_ACIO_ERR_DMA_PROTECTION, 0);

    controller->nhi_attempted = true;
    if (!ops->nhi_start(ctx, &controller->resources, cable_info))
        return fail(controller, NTASI_ACIO_ERR_NHI, cable_info);

    controller->cable_info = cable_info;
    controller->phase = NTASI_ACIO_PHASE_NHI_READY;
    return NTASI_ACIO_OK;
}

void ntasi_acio_stop(struct ntasi_acio_controller *controller)
{
    if (!controller || !controller->ops)
        return;
    const struct ntasi_acio_ops *ops = controller->ops;
    void *ctx = controller->context;

    /* Strict reverse order. The NHI and the IOMMU live inside the ACIO
     * complex, so their MMIO stops decoding the moment the M3 goes down --
     * they must be shut down while it is still up. */
    if (controller->nhi_attempted) {
        ops->nhi_stop(ctx);
        controller->nhi_attempted = false;
    }
    if (controller->dma_protection_attempted) {
        ops->dma_protection_stop(ctx);
        controller->dma_protection_attempted = false;
    }
    if (controller->rtkit_attempted) {
        ops->rtkit_shutdown(ctx);
        controller->rtkit_attempted = false;
    }
    if (controller->phy_routed_done) {
        ops->clear_phy_routed(ctx);
        controller->phy_routed_done = false;
    }
    /* Power last, and as one transition to state 0: the domains are what the
     * everything above was reaching through. */
    if (controller->power_initial_done || controller->power_running_done) {
        (void)ops->set_power_state(ctx, 0, ACIO_DOMAINS_RUNNING);
        controller->power_initial_done = false;
        controller->power_running_done = false;
    }

    controller->cable_info = 0;
    controller->phase = NTASI_ACIO_PHASE_OFF;
}
