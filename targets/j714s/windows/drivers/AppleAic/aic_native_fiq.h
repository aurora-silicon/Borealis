/* SPDX-License-Identifier: MIT */
/*
 * Native raw-FIQ service planner for Apple AIC under x1n1 (m1n1-under-SPTM).
 *
 * In the native-FIQ profile the guest runs with HCR_EL2.FMO == 0, so Apple's
 * CPU-local FIQ sources -- the architected timers, Fast IPI, and the PMU --
 * are delivered directly to EL1 instead of being trapped and reflected by the
 * hypervisor. Windows' single FIQ vector (KiFIQException) is patched to call a
 * registered callback (see native-fiq/hv_windows_patch*.{c,h}); that callback
 * hands the CPU-local FIQ machine state to THIS planner, which decides, purely
 * as logic:
 *
 *   - which Apple FIQ source(s) are actually asserting right now,
 *   - which Windows line each maps to,
 *   - whether Windows currently admits that line (else it is deferred), and
 *   - exactly how to quench the LEVEL source at EL1 (timer IMASK / IPI_SR ack /
 *     PMU mask) so the FIQ does not immediately re-fire.
 *
 * All quench operations are on EL1-accessible registers, so the steady-state
 * service path needs no EL2 round trip: no per-tick FIQ trap, no HCR.VI/IMO
 * toggling, and no software GICv3 CPU interface. Peripheral IRQs are unaffected
 * -- they still arrive as ordinary IRQs and are serviced through the existing
 * native-AIC EVENT path (aic_native.c). This module ONLY concerns the FIQ
 * sources the hypervisor used to reflect.
 *
 * This header is pure, freestanding C (no MMIO, no WDK, no register reads) so
 * the decision logic is host-testable. The HAL glue that actually reads the
 * system registers, executes the plan, and dispatches into Windows lives in
 * HalExtAppleInterruptController.c behind NTASI_ENABLE_NATIVE_FIQ.
 */
#ifndef NTASI_AIC_NATIVE_FIQ_H
#define NTASI_AIC_NATIVE_FIQ_H

#include <stdbool.h>
#include <stdint.h>

#include "aic_native.h" /* NTASI_AIC_LINE_* sentinels */

/* ARMv8 generic timer CTL bits (CNTP_CTL_EL0 / CNTV_CTL_EL0). */
#define NTASI_CNTx_CTL_ENABLE  UINT32_C(1) /* bit 0 */
#define NTASI_CNTx_CTL_IMASK   UINT32_C(2) /* bit 1 */
#define NTASI_CNTx_CTL_ISTATUS UINT32_C(4) /* bit 2 */

/* Apple IPI_SR_EL1 pending bit. */
#define NTASI_IPI_SR_PENDING UINT32_C(1) /* bit 0 */

/*
 * Apple PMCR0_EL1 interrupt mode/active. IMODE is a 3-bit field at bit 8; the
 * FIQ mode value is 4 (matching upstream cpu_regs.h PMCR0_IMODE_FIQ). IACT is
 * bit 11. The PMU FIQ asserts when IMODE == FIQ and IACT is set.
 */
#define NTASI_PMCR0_IMODE_SHIFT 8
#define NTASI_PMCR0_IMODE_MASK  (UINT32_C(7) << NTASI_PMCR0_IMODE_SHIFT)
#define NTASI_PMCR0_IMODE_FIQ   (UINT32_C(4) << NTASI_PMCR0_IMODE_SHIFT)
#define NTASI_PMCR0_IACT        (UINT32_C(1) << 11)

/* Windows GTDT PPI GSIVs the native profile publishes (mirrors the HAL). */
#define NTASI_GIC_GTDT_SECURE_LINE     UINT32_C(29)
#define NTASI_GIC_GTDT_NONSECURE_LINE  UINT32_C(30)
#define NTASI_GIC_GTDT_VIRTUAL_LINE    UINT32_C(27)

enum ntasi_fiq_source {
    NTASI_FIQ_SRC_NONE = 0,
    NTASI_FIQ_SRC_FAST_IPI,
    NTASI_FIQ_SRC_VIRT_TIMER,
    NTASI_FIQ_SRC_PHYS_TIMER,
    NTASI_FIQ_SRC_PMU,
};

/* Which EL1 register op quenches the LEVEL source so the FIQ stops asserting. */
enum ntasi_fiq_quench {
    NTASI_FIQ_QUENCH_NONE = 0,
    NTASI_FIQ_QUENCH_CNTP_IMASK, /* set CNTP_CTL_EL0.IMASK              */
    NTASI_FIQ_QUENCH_CNTV_IMASK, /* set CNTV_CTL_EL0.IMASK              */
    NTASI_FIQ_QUENCH_IPI_SR_ACK, /* write IPI_SR_EL1 = PENDING (ack)    */
    NTASI_FIQ_QUENCH_PMCR0_MASK, /* clear PMCR0_EL1.IACT / mask         */
};

/*
 * Snapshot of the CPU-local FIQ machine state, as read by the callback. Raw
 * register values so the planner alone owns the bit decode.
 */
struct ntasi_fiq_state {
    uint32_t cntp_ctl; /* CNTP_CTL_EL0 */
    uint32_t cntv_ctl; /* CNTV_CTL_EL0 */
    uint32_t ipi_sr;   /* IPI_SR_EL1   */
    uint32_t pmcr0;    /* SYS_IMP_APL_PMCR0 */
    bool pmu_present;   /* false: skip PMU decode entirely on this target */
};

/*
 * Which Windows lines are currently admissible on THIS CPU. Set by the HAL from
 * its connected-line / priority state. A source that fires while its line is
 * not admitted is quenched and marked deferred (never dispatched), which is the
 * fix for "timer EVENT bypassed Windows priority" (docs failure #4): the source
 * is re-posted after IRQL drops / the line is enabled, not invented as a tick.
 */
struct ntasi_fiq_admission {
    bool carrier_removed;   /* native AIC is live (GICv3 startup carrier gone) */
    bool virt_timer_line;   /* Windows has line 27 enabled                     */
    bool phys_timer_line;   /* Windows has the phys timer PPI enabled          */
    bool fast_ipi_class;    /* Fast-IPI transport has queued work    */
    bool pmu_line;          /* Windows has the PMU line connected              */
};

struct ntasi_fiq_action {
    enum ntasi_fiq_source source;
    enum ntasi_fiq_quench quench; /* always set for a firing source            */
    uint32_t windows_line;        /* line to dispatch, or 0                     */
    bool dispatch;                /* hand windows_line to the normal IRQ path   */
    bool deferred;                /* firing but not admitted: quenched only     */
};

#define NTASI_FIQ_MAX_ACTIONS 4u

struct ntasi_fiq_plan {
    struct ntasi_fiq_action actions[NTASI_FIQ_MAX_ACTIONS];
    uint32_t count;
    bool handled; /* at least one FIQ source was recognized as firing */
};

/* True iff a generic-timer CTL is actively asserting its interrupt. */
static inline bool ntasi_fiq_timer_firing(uint32_t ctl)
{
    return (ctl & (NTASI_CNTx_CTL_ENABLE | NTASI_CNTx_CTL_IMASK | NTASI_CNTx_CTL_ISTATUS)) ==
           (NTASI_CNTx_CTL_ENABLE | NTASI_CNTx_CTL_ISTATUS);
}

/*
 * Build the service plan for one raw FIQ entry. Deterministic and side-effect
 * free. Sources are emitted in fixed precedence order -- Fast IPI, virtual
 * timer, physical timer, PMU -- matching the hypervisor's synthetic-event
 * priority (hv_exc.c hv_native_aic_event_read). All firing sources present in
 * the snapshot are drained in a single plan.
 *
 * plan->handled == false means no known source was asserting (a spurious or
 * raced FIQ): the callback should simply return and resume the guest, never
 * bugcheck. Returns the number of actions.
 */
uint32_t ntasi_fiq_plan_build(const struct ntasi_fiq_state *state,
                              const struct ntasi_fiq_admission *admit,
                              struct ntasi_fiq_plan *plan);

/*
 * True iff the plan dispatched at least one admitted line -- i.e. the HAL must
 * raise exactly one correct-IRQL repost doorbell after executing it. A plan that
 * only quenched deferred sources needs no doorbell (nothing was reposted). Pure
 * and host-testable so the "raise one doorbell per serviced FIQ" contract is
 * checked without a live controller.
 */
bool ntasi_fiq_plan_needs_doorbell(const struct ntasi_fiq_plan *plan);

/*
 * Correct-IRQL repost doorbell routing -- the open per-CPU hardware item
 * (design sections 1 and 7.1), factored out as PURE logic so the CPU-targeting
 * guard is host-testable even though the actual AIC sw_set MMIO is not.
 *
 * After the FIQ callback quenches the level sources and reposts the admitted
 * lines, Windows must be RE-ENTERED through an ordinary IRQ so its
 * AcceptAndGetSource runs at the correct IRQL. On Apple that means raising a
 * reserved per-CPU AIC SOFTWARE IRQ -- an IRQ (IMO==0), not a FIQ -- to the
 * CURRENT CPU. A Fast-IPI could not be used: it is itself an Apple FIQ and,
 * with FMO==0, would re-enter the FIQ callback instead of the IRQ path.
 *
 * The one unproven dependency: delivering an AIC sw_set to a SPECIFIC CPU other
 * than 0 is not established on AIC2/AIC3 -- writing 0 lands on CPU0, values
 * 1..15 produce no EVENT, and aic_set_affinity is a no-op. So only CPU0 may use
 * the AIC SW-IRQ doorbell today; every other CPU MUST stay on the pre-existing
 * software (EL2 synthetic-IRQ) fallback rather than sw_set to a line that would
 * misdeliver to CPU0. This guard is the reason NtasiArmNativeFiq only arms CPU0
 * until the limitation is proven on hardware/QEMU.
 */
#define NTASI_FIQ_DOORBELL_PROVEN_CPU 0u

enum ntasi_fiq_doorbell_route {
    NTASI_FIQ_DOORBELL_NONE = 0,      /* nothing admitted: no doorbell needed  */
    NTASI_FIQ_DOORBELL_AIC_SWSET,     /* raise reserved AIC SW IRQ to this CPU */
    NTASI_FIQ_DOORBELL_SW_FALLBACK,   /* CPU-targeting unproven: software path */
};

enum ntasi_fiq_doorbell_route ntasi_fiq_doorbell_route(uint32_t cpu,
                                                       bool need_doorbell);

#endif /* NTASI_AIC_NATIVE_FIQ_H */
