/* SPDX-License-Identifier: MIT */
/*
 * Native raw-FIQ service planner. See aic_native_fiq.h for the design.
 *
 * Pure logic: no register reads, no MMIO, host-testable. The HAL executes the
 * plan (masks the sources at EL1 and dispatches the admitted lines through the
 * normal native-AIC path) in HalExtAppleInterruptController.c.
 */
#include "aic_native_fiq.h"

static void ntasi_fiq_emit(struct ntasi_fiq_plan *plan, enum ntasi_fiq_source source,
                           enum ntasi_fiq_quench quench, uint32_t line, bool admitted)
{
    struct ntasi_fiq_action *a;

    if (plan->count >= NTASI_FIQ_MAX_ACTIONS)
        return;
    a = &plan->actions[plan->count++];
    a->source = source;
    a->quench = quench;      /* level source is always quenched, admitted or not */
    a->windows_line = admitted ? line : 0u;
    a->dispatch = admitted;
    a->deferred = !admitted;
    plan->handled = true;
}

uint32_t ntasi_fiq_plan_build(const struct ntasi_fiq_state *state,
                              const struct ntasi_fiq_admission *admit,
                              struct ntasi_fiq_plan *plan)
{
    unsigned i;

    for (i = 0; i < NTASI_FIQ_MAX_ACTIONS; i++) {
        plan->actions[i].source = NTASI_FIQ_SRC_NONE;
        plan->actions[i].quench = NTASI_FIQ_QUENCH_NONE;
        plan->actions[i].windows_line = 0u;
        plan->actions[i].dispatch = false;
        plan->actions[i].deferred = false;
    }
    plan->count = 0u;
    plan->handled = false;

    if (state == NULL || admit == NULL)
        return 0u;

    /*
     * Fast IPI first. IPI_SR.PENDING is the pending edge; the quench is the
     * IPI_SR ack write, which is the transport completion. The IPI class the
     * HAL dispatches is popped from its own PendingIpiMask, so the sentinel
     * line NTASI_AIC_LINE_FAST_IPI stands in for "an IPI class is ready".
     * The transport also wakes forwarded device and requested local lines.
     * Admit when any Accept queue has work AND the native carrier is live.
     */
    if (state->ipi_sr & NTASI_IPI_SR_PENDING) {
        bool admitted = admit->carrier_removed && admit->fast_ipi_class;
        ntasi_fiq_emit(plan, NTASI_FIQ_SRC_FAST_IPI, NTASI_FIQ_QUENCH_IPI_SR_ACK,
                       NTASI_AIC_LINE_FAST_IPI, admitted);
    }

    /* Virtual timer -> GTDT virtual line 27 (the line Windows drives). */
    if (ntasi_fiq_timer_firing(state->cntv_ctl)) {
        bool admitted = admit->carrier_removed && admit->virt_timer_line;
        ntasi_fiq_emit(plan, NTASI_FIQ_SRC_VIRT_TIMER, NTASI_FIQ_QUENCH_CNTV_IMASK,
                       NTASI_GIC_GTDT_VIRTUAL_LINE, admitted);
    }

    /* Physical timer -> GTDT non-secure PL1 line. */
    if (ntasi_fiq_timer_firing(state->cntp_ctl)) {
        bool admitted = admit->carrier_removed && admit->phys_timer_line;
        ntasi_fiq_emit(plan, NTASI_FIQ_SRC_PHYS_TIMER, NTASI_FIQ_QUENCH_CNTP_IMASK,
                       NTASI_GIC_GTDT_NONSECURE_LINE, admitted);
    }

    /* PMU last (profiling), only if the target wires it. */
    if (state->pmu_present &&
        (state->pmcr0 & (NTASI_PMCR0_IMODE_MASK | NTASI_PMCR0_IACT)) ==
            (NTASI_PMCR0_IMODE_FIQ | NTASI_PMCR0_IACT)) {
        bool admitted = admit->carrier_removed && admit->pmu_line;
        ntasi_fiq_emit(plan, NTASI_FIQ_SRC_PMU, NTASI_FIQ_QUENCH_PMCR0_MASK,
                       NTASI_AIC_LINE_CPU_PMU, admitted);
    }

    return plan->count;
}

bool ntasi_fiq_plan_needs_doorbell(const struct ntasi_fiq_plan *plan)
{
    uint32_t i;

    if (plan == NULL)
        return false;
    for (i = 0; i < plan->count && i < NTASI_FIQ_MAX_ACTIONS; i++) {
        if (plan->actions[i].dispatch)
            return true;
    }
    return false;
}

enum ntasi_fiq_doorbell_route ntasi_fiq_doorbell_route(uint32_t cpu,
                                                       bool need_doorbell)
{
    if (!need_doorbell)
        return NTASI_FIQ_DOORBELL_NONE;
    /*
     * Only the CPU whose AIC per-CPU self-targeting is proven may use the AIC
     * SW-IRQ doorbell; every other CPU falls back to the software path rather
     * than sw_set to a line that would misdeliver to CPU0 (design 1 / 7.1).
     */
    if (cpu == NTASI_FIQ_DOORBELL_PROVEN_CPU)
        return NTASI_FIQ_DOORBELL_AIC_SWSET;
    return NTASI_FIQ_DOORBELL_SW_FALLBACK;
}
