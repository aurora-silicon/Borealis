/* SPDX-License-Identifier: MIT */
/*
 * Windows FIQ-HAL: native raw-FIQ delivery for the AIC HAL extension.
 * See HalExtNativeFiq.h and native-fiq/WINDOWS_NATIVE_FIQ.md.
 *
 * Gated by NTASI_ENABLE_NATIVE_FIQ. This is the Windows half of the x1n1
 * native-FIQ profile. The decision logic (which sources fire, how each is
 * quenched at EL1, which Windows line each maps to) is the host-tested
 * ntasi_fiq_plan_build() in drivers/AppleAic/aic_native_fiq.c. This file is the
 * live glue: it reads the CPU-local FIQ system registers, runs the planner,
 * quenches the level sources at EL1, and reposts each admitted line so the
 * existing priority-correct AcceptAndGetSource path services it -- all without
 * an EL2 round trip.
 *
 * NOTE ON MATURITY: the plan/quench/arm logic is complete and (for the planner)
 * host-tested. The final hand-off of a serviced line into Windows at the
 * correct IRQL -- NtasiNativeFiqRaiseDoorbell() -- depends on delivering a
 * per-CPU AIC software IRQ to the CURRENT CPU, which is subject to the same
 * unproven AIC2/AIC3 runtime CPU-targeting limitation the software-forwarding
 * design already documents (README/native-aic doc). It is therefore declared
 * here and must be validated on hardware/QEMU before this path is trusted;
 * until WIN_FIQ_ARM_OK is returned and that doorbell is proven, every CPU stays
 * on the software (EL2 synthetic-IRQ) fallback and this code changes nothing.
 */
#ifdef NTASI_ENABLE_NATIVE_FIQ

#include "HalExtNativeFiq.h"

#include "../AppleAic/aic_native_fiq.h"
#include "../AppleAic/aic_native_timer_rearm.h"
#include "../AppleAic/win_native_fiq_abi.h"

/* Opt-in startup comparison until the transition is hardware-qualified. */
#ifndef NTASI_NATIVE_FIQ_ALL_CPUS_READY
#define NTASI_NATIVE_FIQ_ALL_CPUS_READY 0
#endif

/* Native WFI register preservation is a board-qualified build option. */
#ifndef NTASI_NATIVE_WFI_PRESERVE
#define NTASI_NATIVE_WFI_PRESERVE 0
#endif
#if NTASI_NATIVE_WFI_PRESERVE
#include "../AppleAic/windows-native-wfi.h"
extern ULONGLONG NtasiHvcNativeIdleSlot(void);
extern ULONGLONG NtasiHvcNativeIdlePrepare(void);
extern ULONGLONG NtasiHvcQuerySlot(void);
extern VOID NtasiNativeIdleWait(void);
static VOID (*NtasiNativeIdleResetProfile)(VOID);
VOID NtasiNativeIdlePrepare(VOID)
{
    NtasiNativeIdleResetProfile();
    /* A CVAL-only rearm can follow EOI. Restore only masks still owned by
     * our bridge, before entering WFI; do not program or invent deadlines. */
    PNTASI_AIC_CONTEXT Context=NtasiNativeFiqContext();
    NtasiNativeFiqComplete(Context,NTASI_AIC_LINE_TIMER_PHYS);
    NtasiNativeFiqComplete(Context,NTASI_AIC_LINE_TIMER_VIRT);
}
static BOOLEAN NtasiPublishNativeIdle(void)
{
    ULONGLONG Slot, Idle;
    if (NtasiNativeIdleResetProfile != NULL) return TRUE;
    Slot=NtasiHvcQuerySlot();Idle=NtasiHvcNativeIdleSlot();
    if (!(Slot>>63) || Idle!=Slot+8) return FALSE;
    ULONGLONG Prepare=NtasiHvcNativeIdlePrepare();
    /* Older HVs only support the exact 26100 profile and leave x1 zero.
     * The new HV supplies its fingerprinted helper for newer kernels. */
    if (!Prepare) Prepare=Slot-WIN_NATIVE_WFI_FIQ_SLOT_RVA+WIN_NATIVE_WFI_PREPARE_RVA;
    if (!(Prepare>>63) || (Prepare&3)) return FALSE;
    NtasiNativeIdleResetProfile=(VOID (*)(VOID))(ULONG_PTR)Prepare;
    _ReadWriteBarrier();
    *(volatile ULONGLONG *)(ULONG_PTR)Idle=(ULONGLONG)(ULONG_PTR)&NtasiNativeIdleWait;
    _InstructionSynchronizationBarrier();
    return TRUE;
}
#endif

/* First timer EOI capture only; no extra steady-state HVC in normal builds. */
#ifndef NTASI_NATIVE_FIQ_EOI_PROBE
#define NTASI_NATIVE_FIQ_EOI_PROBE 0
#endif
#if NTASI_NATIVE_FIQ_EOI_PROBE
static BOOLEAN NtasiNativeFiqEoiProbed[NTASI_AIC_MAX_CPUS][2];
extern ULONGLONG NtasiHvcNativeFiqEoiProbe(ULONGLONG Cpu, ULONGLONG Timer,
    ULONGLONG Ctl, ULONGLONG Deadline, ULONGLONG Now, ULONGLONG Previous);
#endif

/* AArch64 / Apple system registers used on the FIQ hot path (EL1-accessible). */
#define NTASI_CNTP_CTL_EL0  ARM64_SYSREG(3, 3, 14, 2, 1)
#define NTASI_CNTV_CTL_EL0  ARM64_SYSREG(3, 3, 14, 3, 1)
#define NTASI_CNTP_CVAL_EL0 ARM64_SYSREG(3, 3, 14, 2, 2)
#define NTASI_CNTV_CVAL_EL0 ARM64_SYSREG(3, 3, 14, 3, 2)
#define NTASI_CNTVCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 2)
#define NTASI_CNTPCT_EL0 ARM64_SYSREG(3, 3, 14, 0, 1)
#define NTASI_IPI_SR_EL1    ARM64_SYSREG(3, 5, 15, 1, 1)
#define NTASI_APL_PMCR0_EL1 ARM64_SYSREG(3, 1, 15, 0, 0)

/* Per-CPU armed state. A separate array (not a context bitmap) so the FIQ hot
 * path reads it without touching the larger context cachelines. */
static volatile LONG NtasiNativeFiqArmedMask;
static BOOLEAN NtasiNativeFiqDebugPoll[NTASI_AIC_MAX_CPUS];
volatile ULONG NtasiNativeFiqCallbacks[NTASI_AIC_MAX_CPUS];
volatile ULONG NtasiNativeFiqArmAttempts[NTASI_AIC_MAX_CPUS];
volatile ULONG NtasiNativeFiqArmStatus[NTASI_AIC_MAX_CPUS];
static ULONGLONG NtasiNativeFiqDeadline[NTASI_AIC_MAX_CPUS][2];
static BOOLEAN NtasiNativeFiqQuenched[NTASI_AIC_MAX_CPUS][2];

/* The mask belongs to the FIQ-to-IRQ transaction. Restore it at the timer's
 * EOI or the idle boundary after Windows supplies a new deadline. A newly
 * programmed overdue deadline must fire, while an unchanged serviced level
 * remains quenched. Retain ownership until it is restored or Windows cancels. */
VOID NtasiNativeFiqComplete(PNTASI_AIC_CONTEXT Context, ULONG Line)
{
    ULONG Cpu = NtasiCurrentProcessorPublic(Context), Timer;
    ULONGLONG Ctl, Deadline, Now;
    if (Cpu >= NTASI_AIC_MAX_CPUS || !NtasiNativeFiqArmed(Context)) return;
    if (Line == NTASI_AIC_LINE_TIMER_PHYS) Timer = 0;
    else if (Line == NTASI_AIC_LINE_TIMER_VIRT) Timer = 1;
    else return;
    if (!NtasiNativeFiqQuenched[Cpu][Timer]) return;
    Ctl = Timer ? _ReadStatusReg(NTASI_CNTV_CTL_EL0) : _ReadStatusReg(NTASI_CNTP_CTL_EL0);
    Deadline = Timer ? _ReadStatusReg(NTASI_CNTV_CVAL_EL0) : _ReadStatusReg(NTASI_CNTP_CVAL_EL0);
    Now = Timer ? _ReadStatusReg(NTASI_CNTVCT_EL0) : _ReadStatusReg(NTASI_CNTPCT_EL0);
    ULONG Published = Timer ? NTASI_AIC_LINE_TIMER_VIRT : NTASI_AIC_LINE_TIMER_PHYS;
    ULONG Compatibility = Timer ? NTASI_GIC_GTDT_VIRTUAL_LINE : NTASI_GIC_GTDT_NONSECURE_LINE;
    enum ntasi_timer_rearm_action Action=ntasi_timer_rearm_decide((uint32_t)Ctl,
        NtasiLineIsEnabledPublic(Context,Published) || NtasiLineIsEnabledPublic(Context,Compatibility),
        NtasiNativeFiqDeadline[Cpu][Timer],Deadline);
    if (Action==NTASI_TIMER_REARM_RELEASE) NtasiNativeFiqQuenched[Cpu][Timer]=FALSE;
    if (Action==NTASI_TIMER_REARM_UNMASK) {
        NtasiNativeFiqQuenched[Cpu][Timer]=FALSE;
        if (Timer) _WriteStatusReg(NTASI_CNTV_CTL_EL0, Ctl & ~NTASI_CNTx_CTL_IMASK);
        else _WriteStatusReg(NTASI_CNTP_CTL_EL0, Ctl & ~NTASI_CNTx_CTL_IMASK);
        _InstructionSynchronizationBarrier();
    }
#if NTASI_NATIVE_FIQ_EOI_PROBE
    if (!NtasiNativeFiqEoiProbed[Cpu][Timer]) {
        NtasiNativeFiqEoiProbed[Cpu][Timer] = TRUE;
        (VOID)NtasiHvcNativeFiqEoiProbe(Cpu, Timer,
            Timer ? _ReadStatusReg(NTASI_CNTV_CTL_EL0) : _ReadStatusReg(NTASI_CNTP_CTL_EL0),
            Deadline, Now, NtasiNativeFiqDeadline[Cpu][Timer]);
    }
#endif
}

BOOLEAN NtasiNativeFiqArmed(PNTASI_AIC_CONTEXT Context)
{
    ULONG Cpu = NtasiCurrentProcessorPublic(Context);

    if (Cpu >= NTASI_AIC_MAX_CPUS)
        return FALSE;
    return (NtasiNativeFiqArmedMask & (LONG)(UINT32_C(1) << Cpu)) != 0;
}

/* Repost one planned line so the normal Accept path returns it. Timer sentinels
 * go through PendingLocalRequestMask; a Fast-IPI class through PendingIpiMask
 * (the class was already selected by NtasiRingFastIpi's publisher). */
static VOID NtasiNativeFiqRepost(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                                 const struct ntasi_fiq_action *Action)
{
    ULONG Index;

    if (!Action->dispatch || Action->windows_line == 0)
        return;

    if (Action->source == NTASI_FIQ_SRC_FAST_IPI) {
        /* The pending IPI class(es) are already in PendingIpiMask; the raw FIQ
         * just means "a class is ready". Nothing to add here -- the doorbell
         * makes Accept pop it. */
        return;
    }

    /* Timer / PMU processor-local sentinel -> PendingLocalRequestMask bit. */
    if (Action->windows_line >= NTASI_AIC_LINE_TIMER_PHYS &&
        Action->windows_line < NTASI_AIC_LINE_TIMER_PHYS + 31u) {
        Index = Action->windows_line - NTASI_AIC_LINE_TIMER_PHYS;
    } else if (Action->windows_line == NTASI_GIC_GTDT_VIRTUAL_LINE) {
        Index = NTASI_AIC_LINE_TIMER_VIRT - NTASI_AIC_LINE_TIMER_PHYS;
    } else if (Action->windows_line == NTASI_GIC_GTDT_NONSECURE_LINE) {
        Index = NTASI_AIC_LINE_TIMER_PHYS - NTASI_AIC_LINE_TIMER_PHYS; /* 0 */
    } else {
        return;
    }
    (VOID)InterlockedOr(&Context->PendingLocalRequestMask[Cpu],
                        (LONG)(UINT32_C(1) << Index));
}

/* Execute the EL1 quench for one action (stop the level source re-firing). */
static VOID NtasiNativeFiqQuench(const struct ntasi_fiq_action *Action)
{
    ULONGLONG Ctl;

    switch (Action->quench) {
    case NTASI_FIQ_QUENCH_CNTP_IMASK:
        Ctl = _ReadStatusReg(NTASI_CNTP_CTL_EL0);
        _WriteStatusReg(NTASI_CNTP_CTL_EL0, Ctl | NTASI_CNTx_CTL_IMASK);
        break;
    case NTASI_FIQ_QUENCH_CNTV_IMASK:
        Ctl = _ReadStatusReg(NTASI_CNTV_CTL_EL0);
        _WriteStatusReg(NTASI_CNTV_CTL_EL0, Ctl | NTASI_CNTx_CTL_IMASK);
        break;
    case NTASI_FIQ_QUENCH_IPI_SR_ACK:
        _WriteStatusReg(NTASI_IPI_SR_EL1, NTASI_IPI_SR_PENDING);
        break;
    case NTASI_FIQ_QUENCH_PMCR0_MASK:
        Ctl = _ReadStatusReg(NTASI_APL_PMCR0_EL1);
        _WriteStatusReg(NTASI_APL_PMCR0_EL1, Ctl & ~(ULONGLONG)NTASI_PMCR0_IACT);
        break;
    case NTASI_FIQ_QUENCH_NONE:
    default:
        break;
    }
    _InstructionSynchronizationBarrier();
}

/*
 * FIQ callback body. Runs in KiFIQException context (interrupts masked, above
 * IRQL). Reads the CPU-local FIQ state, plans it, quenches every firing level
 * source at EL1, reposts every admitted line, and raises one self-doorbell so
 * the ordinary Accept path services the reposts at the right IRQL.
 *
 * The context is reached from the FIQ-HAL's singleton (the AIC HAL extension
 * publishes exactly one controller). Returns TRUE if any source was handled.
 */
#ifndef NTASI_NATIVE_IPI_PROBE
#define NTASI_NATIVE_IPI_PROBE 0
#endif
#if NTASI_NATIVE_IPI_PROBE
volatile ULONGLONG NtasiNativeFiqServiceTrace[32][8];
#define NTASI_SERVICE_PHASE(Value) do { Probe[1]=(Value); __dmb(0xB); } while(0)
#else
#define NTASI_SERVICE_PHASE(Value) do { } while(0)
#endif

BOOLEAN NtasiNativeFiqService(PVOID TrapFrame)
{
    PNTASI_AIC_CONTEXT Context = NtasiNativeFiqContext();
    struct ntasi_fiq_state State;
    struct ntasi_fiq_admission Admit;
    struct ntasi_fiq_plan Plan;
    ULONG Cpu;
    ULONG i;
    BOOLEAN NeedDoorbell = FALSE;

    UNREFERENCED_PARAMETER(TrapFrame);

    if (Context == NULL)
        return FALSE;
    Cpu = NtasiCurrentProcessorPublic(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS)
        return FALSE;
    NtasiNativeFiqCallbacks[Cpu]++;
#if NTASI_NATIVE_IPI_PROBE
    volatile ULONGLONG *Probe=NtasiNativeFiqServiceTrace[Cpu];
    Probe[0]++;
#endif
    NTASI_SERVICE_PHASE(1);

    State.cntp_ctl = (uint32_t)_ReadStatusReg(NTASI_CNTP_CTL_EL0);
    NTASI_SERVICE_PHASE(2);
    State.cntv_ctl = (uint32_t)_ReadStatusReg(NTASI_CNTV_CTL_EL0);
    NTASI_SERVICE_PHASE(3);
    State.ipi_sr = (uint32_t)_ReadStatusReg(NTASI_IPI_SR_EL1);
#if NTASI_NATIVE_IPI_PROBE
    Probe[2]=State.cntp_ctl;Probe[3]=State.cntv_ctl;Probe[4]=State.ipi_sr;
#endif
    NTASI_SERVICE_PHASE(4);
    State.pmcr0 = 0; /* No PMU FIQ line on this profile; do not access it. */
    State.pmu_present = FALSE; /* PMU FIQ profiling not wired on this profile yet */

    Admit.carrier_removed = Context->CarrierRemoved ? true : false;
    Admit.virt_timer_line = (NtasiLineIsEnabledPublic(Context, NTASI_AIC_LINE_TIMER_VIRT) ||
                            NtasiLineIsEnabledPublic(Context, NTASI_GIC_GTDT_VIRTUAL_LINE)) ? true : false;
    Admit.phys_timer_line = (NtasiLineIsEnabledPublic(Context, NTASI_AIC_LINE_TIMER_PHYS) ||
                            NtasiLineIsEnabledPublic(Context, NTASI_GIC_GTDT_NONSECURE_LINE)) ? true : false;
    /* Fast IPI is a wake for all three Accept queues. A forwarded device
     * token has no PendingIpiMask bit; acknowledging its FIQ without an
     * IRQ doorbell strands the auto-masked hardware source until another
     * unrelated wake. Include software-requested local lines as well. */
    Admit.fast_ipi_class = NtasiNativeFiqWorkPending(Context, Cpu) ? true : false;
    Admit.pmu_line = false;

    NTASI_SERVICE_PHASE(5);
    if (ntasi_fiq_plan_build(&State, &Admit, &Plan) == 0) {
        NTASI_SERVICE_PHASE(8);
        if (NtasiNativeFiqDebugPoll[Cpu]) (VOID)NtasiHvcNativeFiqDoorbell(0);
        return FALSE; /* spurious/raced FIQ: resume, never bugcheck */
    }

    for (i = 0; i < Plan.count; ++i) {
        if (Plan.actions[i].dispatch &&
            (Plan.actions[i].source == NTASI_FIQ_SRC_PHYS_TIMER ||
             Plan.actions[i].source == NTASI_FIQ_SRC_VIRT_TIMER)) {
            ULONG Timer = Plan.actions[i].source == NTASI_FIQ_SRC_VIRT_TIMER;
            NtasiNativeFiqDeadline[Cpu][Timer] = Timer ?
                _ReadStatusReg(NTASI_CNTV_CVAL_EL0) : _ReadStatusReg(NTASI_CNTP_CVAL_EL0);
            NtasiNativeFiqQuenched[Cpu][Timer] = TRUE;
        }
#if NTASI_NATIVE_IPI_PROBE
        Probe[5]=Plan.count;Probe[6]=Plan.actions[i].source;
#endif
        NTASI_SERVICE_PHASE(0x100 + Plan.actions[i].source);
        NtasiNativeFiqQuench(&Plan.actions[i]);
        NTASI_SERVICE_PHASE(0x200 + Plan.actions[i].source);
        if (Plan.actions[i].dispatch)
            NtasiNativeFiqRepost(Context, Cpu, &Plan.actions[i]);
        /* A deferred (non-admitted) source is quenched only; it re-asserts when
         * Windows re-arms the timer / lowers IRQL, so no tick is invented. */
    }

    /* Raise exactly one correct-IRQL repost doorbell iff a line was reposted.
     * The host-tested ntasi_fiq_plan_needs_doorbell() owns that decision; the
     * doorbell itself carries the per-CPU AIC-targeting guard (only CPU0 uses
     * the AIC SW-IRQ; other CPUs fall back to the software path). */
    NeedDoorbell = ntasi_fiq_plan_needs_doorbell(&Plan) ? TRUE : FALSE;
#if NTASI_NATIVE_IPI_PROBE
    Probe[7]=NeedDoorbell;
#endif
    NTASI_SERVICE_PHASE(6);
    if (NeedDoorbell)
        (VOID)NtasiNativeFiqRaiseDoorbell(Context, Cpu);
    else if (NtasiNativeFiqDebugPoll[Cpu])
        (VOID)NtasiHvcNativeFiqDoorbell(0);

    NTASI_SERVICE_PHASE(9);
    return Plan.handled ? TRUE : FALSE;
}

ULONG NtasiArmNativeFiq(PNTASI_AIC_CONTEXT Context)
{
    ULONGLONG Slot;
    ULONG Status;
    ULONG Cpu;

    if (Context == NULL) return WIN_FIQ_ARM_ERR_STATE;
    Cpu = NtasiCurrentProcessorPublic(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) return WIN_FIQ_ARM_ERR_STATE;
    if (NtasiNativeFiqArmed(Context)) return WIN_FIQ_ARM_OK;
    NtasiNativeFiqArmAttempts[Cpu]++;
#if NTASI_NATIVE_FIQ_ALL_CPUS_READY
    /* InitializedProcessorMask belongs to the retired GIC hook, so it is not
     * an AIC startup barrier. Require an admitted local clock on every CPU;
     * SetLineState/SetPriority retry after those real connections publish. */
    ULONG ReadyCpu;
    if (!Context->ProcessorCount || Context->ProcessorCount > NTASI_AIC_MAX_CPUS) {
        NtasiNativeFiqArmStatus[Cpu] = WIN_FIQ_ARM_ERR_STATE;
        return WIN_FIQ_ARM_ERR_STATE;
    }
    for (ReadyCpu = 0; ReadyCpu < Context->ProcessorCount; ReadyCpu++) {
        if (((ULONG)Context->LocalEnabled[ReadyCpu] & 3u) == 0) {
            NtasiNativeFiqArmStatus[Cpu] = WIN_FIQ_ARM_ERR_STATE;
            return WIN_FIQ_ARM_ERR_STATE;
        }
    }
#endif
#if NTASI_NATIVE_WFI_PRESERVE
    if (!NtasiPublishNativeIdle()) {
        NtasiNativeFiqArmStatus[Cpu]=WIN_FIQ_ARM_ERR_NO_SLOT;
        return WIN_FIQ_ARM_ERR_NO_SLOT;
    }
#endif
    /* Do not quench a live clock while its local line is still unpublished.
     * Retry when SetLineState publishes the clock, and through SetPriority. */
    if (!Context->CarrierRemoved || !Context->Initialized ||
        !(NtasiLineIsEnabledPublic(Context, NTASI_AIC_LINE_TIMER_VIRT) ||
          NtasiLineIsEnabledPublic(Context, NTASI_AIC_LINE_TIMER_PHYS) ||
          NtasiLineIsEnabledPublic(Context, NTASI_GIC_GTDT_VIRTUAL_LINE) ||
          NtasiLineIsEnabledPublic(Context, NTASI_GIC_GTDT_NONSECURE_LINE))) {
        NtasiNativeFiqArmStatus[Cpu] = WIN_FIQ_ARM_ERR_STATE;
        return WIN_FIQ_ARM_ERR_STATE;
    }

    /* 1. Ask x1n1 where the KiFIQException callback QWORD lives. */
    Slot = NtasiHvcQuerySlot();
    if (Slot == 0)
        return WIN_FIQ_ARM_ERR_NO_SLOT;
    NtasiNativeFiqDebugPoll[Cpu] = NtasiHvcNativeFiqDebugFlags() != 0;

    /* 2. Publish our callback. The slot is a writable data-section tail owned
     *    by nothing, mapped writable to the kernel; a plain store is enough. A
     *    NULL slot value reproduces the stock 0x3d bugcheck, so this write is
     *    the only thing that arms the callback. The FIQ vector `bl`s
     *    KiFIQException and restores all GPRs on ERET, so the slot can point at
     *    the C callback directly (no asm trampoline needed). */
    *(volatile ULONGLONG *)(ULONG_PTR)Slot = (ULONGLONG)(ULONG_PTR)&NtasiNativeFiqService;
    _InstructionSynchronizationBarrier();

    /* 3. Arm this CPU. x1n1 verifies the patch is APPLIED and the slot is
     *    non-NULL, sets VM_TMR_FIQ_ENA (EL2), and marks the CPU. */
    Status = NtasiHvcArm(WIN_FIQ_ARM_MAGIC);
    NtasiNativeFiqArmStatus[Cpu] = Status;
    if (Status == WIN_FIQ_ARM_OK)
        (VOID)InterlockedOr(&NtasiNativeFiqArmedMask, (LONG)(UINT32_C(1) << Cpu));
    return Status;
}

#endif /* NTASI_ENABLE_NATIVE_FIQ */
