/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the native raw-FIQ service planner (aic_native_fiq.c).
 * Pure host C: no WDK, no MMIO, no register reads.
 */
#include "../aic_native_fiq.h"

#include <assert.h>
#include <stdio.h>

#define TIMER_FIRING (NTASI_CNTx_CTL_ENABLE | NTASI_CNTx_CTL_ISTATUS)
#define TIMER_MASKED (NTASI_CNTx_CTL_ENABLE | NTASI_CNTx_CTL_ISTATUS | NTASI_CNTx_CTL_IMASK)
#define TIMER_IDLE   (NTASI_CNTx_CTL_ENABLE)

static struct ntasi_fiq_admission all_admitted(void)
{
    struct ntasi_fiq_admission a = {
        .carrier_removed = true,
        .virt_timer_line = true,
        .phys_timer_line = true,
        .fast_ipi_class = true,
        .pmu_line = true,
    };
    return a;
}

/* A no-op FIQ (nothing firing) must be handled==false: resume, never bugcheck. */
static void test_spurious(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_IDLE,
                                .ipi_sr = 0, .pmcr0 = 0, .pmu_present = true};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 0u);
    assert(!plan.handled);
    assert(plan.count == 0u);
}

/* A masked-but-ISTATUS timer is NOT firing (IMASK set): no action. */
static void test_masked_timer_not_firing(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_MASKED, .cntv_ctl = TIMER_MASKED,
                                .ipi_sr = 0, .pmcr0 = 0, .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 0u);
    assert(!plan.handled);
}

static void test_virt_timer_admitted(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_FIRING,
                                .ipi_sr = 0, .pmcr0 = 0, .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 1u);
    assert(plan.handled);
    assert(plan.actions[0].source == NTASI_FIQ_SRC_VIRT_TIMER);
    assert(plan.actions[0].quench == NTASI_FIQ_QUENCH_CNTV_IMASK);
    assert(plan.actions[0].dispatch);
    assert(!plan.actions[0].deferred);
    assert(plan.actions[0].windows_line == NTASI_GIC_GTDT_VIRTUAL_LINE);
}

/* Timer firing but Windows does not admit line 27: quench + defer, no dispatch.
 * This is the "timer must not bypass Windows priority" invariant (failure #4). */
static void test_virt_timer_deferred(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_FIRING,
                                .ipi_sr = 0, .pmcr0 = 0, .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    a.virt_timer_line = false;
    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 1u);
    assert(plan.actions[0].source == NTASI_FIQ_SRC_VIRT_TIMER);
    assert(plan.actions[0].quench == NTASI_FIQ_QUENCH_CNTV_IMASK); /* still quenched */
    assert(!plan.actions[0].dispatch);
    assert(plan.actions[0].deferred);
    assert(plan.actions[0].windows_line == 0u);
}

/* Before the native carrier is removed, NOTHING is dispatched (startup phase). */
static void test_pre_carrier_all_deferred(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_FIRING, .cntv_ctl = TIMER_FIRING,
                                .ipi_sr = NTASI_IPI_SR_PENDING, .pmcr0 = 0,
                                .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;
    unsigned i;

    a.carrier_removed = false;
    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 3u);
    for (i = 0; i < plan.count; i++) {
        assert(!plan.actions[i].dispatch);
        assert(plan.actions[i].deferred);
        assert(plan.actions[i].quench != NTASI_FIQ_QUENCH_NONE);
    }
}

/* Fast IPI wins precedence, then virt, then phys; all drained in one plan. */
static void test_precedence_all_firing(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_FIRING, .cntv_ctl = TIMER_FIRING,
                                .ipi_sr = NTASI_IPI_SR_PENDING,
                                .pmcr0 = NTASI_PMCR0_IMODE_FIQ | NTASI_PMCR0_IACT,
                                .pmu_present = true};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 4u);
    assert(plan.actions[0].source == NTASI_FIQ_SRC_FAST_IPI);
    assert(plan.actions[0].quench == NTASI_FIQ_QUENCH_IPI_SR_ACK);
    assert(plan.actions[0].windows_line == NTASI_AIC_LINE_FAST_IPI);
    assert(plan.actions[1].source == NTASI_FIQ_SRC_VIRT_TIMER);
    assert(plan.actions[2].source == NTASI_FIQ_SRC_PHYS_TIMER);
    assert(plan.actions[2].quench == NTASI_FIQ_QUENCH_CNTP_IMASK);
    assert(plan.actions[3].source == NTASI_FIQ_SRC_PMU);
    assert(plan.actions[3].quench == NTASI_FIQ_QUENCH_PMCR0_MASK);
}

/* PMU decode is skipped entirely when the target does not wire it. */
static void test_pmu_absent(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_IDLE,
                                .ipi_sr = 0,
                                .pmcr0 = NTASI_PMCR0_IMODE_FIQ | NTASI_PMCR0_IACT,
                                .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 0u);
    assert(!plan.handled);
}

/* PMU in AIC/IRQ mode (not FIQ) must not be taken as a firing FIQ source. */
static void test_pmu_non_fiq_mode(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_IDLE,
                                .ipi_sr = 0,
                                .pmcr0 = (UINT32_C(3) << NTASI_PMCR0_IMODE_SHIFT) | NTASI_PMCR0_IACT,
                                .pmu_present = true};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 0u);
    assert(!plan.handled);
}

/* Null args fail closed to an empty, unhandled plan. */
static void test_null_args(void)
{
    struct ntasi_fiq_plan plan;
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_state s = {.cntv_ctl = TIMER_FIRING, .pmu_present = false};

    assert(ntasi_fiq_plan_build(NULL, &a, &plan) == 0u);
    assert(!plan.handled);
    assert(ntasi_fiq_plan_build(&s, NULL, &plan) == 0u);
    assert(!plan.handled);
}

/* IPI pending but no class connected: quench (ack) the transport, do not
 * dispatch a phantom class. */
static void test_ipi_pending_no_class(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_IDLE,
                                .ipi_sr = NTASI_IPI_SR_PENDING, .pmcr0 = 0,
                                .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    a.fast_ipi_class = false;
    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 1u);
    assert(plan.actions[0].source == NTASI_FIQ_SRC_FAST_IPI);
    assert(plan.actions[0].quench == NTASI_FIQ_QUENCH_IPI_SR_ACK);
    assert(!plan.actions[0].dispatch);
    assert(plan.actions[0].deferred);
}

/* A plan that dispatched an admitted line needs exactly one repost doorbell. */
static void test_needs_doorbell_dispatch(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_FIRING,
                                .ipi_sr = 0, .pmcr0 = 0, .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 1u);
    assert(ntasi_fiq_plan_needs_doorbell(&plan));
}

/* A plan that only quenched a deferred (non-admitted) source reposts nothing,
 * so it needs NO doorbell -- the source re-asserts when IRQL drops instead. */
static void test_needs_doorbell_deferred_only(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_FIRING,
                                .ipi_sr = 0, .pmcr0 = 0, .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    a.virt_timer_line = false; /* fires but not admitted -> quench + defer */
    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 1u);
    assert(plan.actions[0].deferred);
    assert(!ntasi_fiq_plan_needs_doorbell(&plan));
}

/* An empty/handled==false plan needs no doorbell, and null fails closed. */
static void test_needs_doorbell_empty_and_null(void)
{
    struct ntasi_fiq_state s = {.cntp_ctl = TIMER_IDLE, .cntv_ctl = TIMER_IDLE,
                                .ipi_sr = 0, .pmcr0 = 0, .pmu_present = false};
    struct ntasi_fiq_admission a = all_admitted();
    struct ntasi_fiq_plan plan;

    assert(ntasi_fiq_plan_build(&s, &a, &plan) == 0u);
    assert(!ntasi_fiq_plan_needs_doorbell(&plan));
    assert(!ntasi_fiq_plan_needs_doorbell(NULL));
}

/*
 * The CPU-targeting guard (design 1 / 7.1): with no line to dispatch there is
 * no doorbell; CPU0 uses the AIC SW-IRQ; every other CPU falls back to the
 * software path rather than misdeliver an sw_set to CPU0.
 */
static void test_doorbell_route_guard(void)
{
    unsigned cpu;

    assert(ntasi_fiq_doorbell_route(0u, false) == NTASI_FIQ_DOORBELL_NONE);
    assert(ntasi_fiq_doorbell_route(5u, false) == NTASI_FIQ_DOORBELL_NONE);

    /* CPU0 is the only proven self-target. */
    assert(ntasi_fiq_doorbell_route(0u, true) == NTASI_FIQ_DOORBELL_AIC_SWSET);
    assert(NTASI_FIQ_DOORBELL_PROVEN_CPU == 0u);

    /* Any other CPU must take the software fallback, never AIC sw_set. */
    for (cpu = 1u; cpu < 16u; cpu++) {
        assert(ntasi_fiq_doorbell_route(cpu, true) ==
               NTASI_FIQ_DOORBELL_SW_FALLBACK);
    }
}

int main(void)
{
    test_spurious();
    test_masked_timer_not_firing();
    test_virt_timer_admitted();
    test_virt_timer_deferred();
    test_pre_carrier_all_deferred();
    test_precedence_all_firing();
    test_pmu_absent();
    test_pmu_non_fiq_mode();
    test_null_args();
    test_ipi_pending_no_class();
    test_needs_doorbell_dispatch();
    test_needs_doorbell_deferred_only();
    test_needs_doorbell_empty_and_null();
    test_doorbell_route_guard();
    printf("test_aic_native_fiq: all native-FIQ planner tests passed\n");
    return 0;
}
