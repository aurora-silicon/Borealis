/* SPDX-License-Identifier: MIT */
/*
 * Windows FIQ-HAL: native raw-FIQ delivery for the AIC HAL extension.
 *
 * Off by default. Compiled only when NTASI_ENABLE_NATIVE_FIQ is defined -- the
 * Windows half of the x1n1 native-FIQ profile (the m1n1-under-SPTM analogue of
 * m1n1-aurora's ENABLE_TIMER_FIQ_PASSTHROUGH). With the flag unset this file
 * contributes nothing and the extension is byte-for-byte the software-doorbell
 * native-AIC build.
 *
 * Contract (see native-fiq/WINDOWS_NATIVE_FIQ.md):
 *   - The KiFIQException .text patch is applied BEFORE the kernel runs, from a
 *     pre-kernel ExitBootServices hook (KernelErrataPatcher-style), so KPP's
 *     baseline captures the already-patched bytes. Applying it from inside the
 *     kernel at HAL init would race PatchGuard and bugcheck 0x109
 *     (CRITICAL_STRUCTURE_CORRUPTION), so the HAL NEVER triggers a .text write.
 *     Every raw FIQ vector then dispatches through a callback QWORD in a
 *     WRITABLE data section (NULL == stock 0x3d bugcheck). See
 *     native-fiq/hv_windows_patch*.{c,h}.
 *   - During AppleAicInitializeLocalUnit (interrupts still masked) this driver
 *     only touches that writable slot, never .text:
 *       1. queries the (already-installed) callback slot VA over HVC
 *          (WIN_FIQ_HVC_QUERY_SLOT -- returns the slot IPA, does NOT apply the
 *          patch);
 *       2. writes &NtasiNativeFiqService into it (a writable-data store);
 *       3. arms the CPU over HVC (WIN_FIQ_HVC_ARM, x0 = WIN_FIQ_ARM_MAGIC),
 *          which verifies the EBS patch is APPLIED and fails closed if not.
 *     Only on WIN_FIQ_ARM_OK does the CPU rely on native FIQ; otherwise it stays
 *     on the software-doorbell path. The grant is per CPU.
 *   - At steady state a raw FIQ enters NtasiNativeFiqService directly (the FIQ
 *     vector `bl`s KiFIQException and restores all GPRs on ERET, so the callback
 *     may clobber the volatile set and no asm trampoline is required). The
 *     callback reads the CPU-local FIQ state, plans it with the host-tested
 *     ntasi_fiq_plan_build(), quenches each level source at EL1, and reposts
 *     each admitted line as the native-AIC self-doorbell so the existing
 *     priority-correct AcceptAndGetSource path services it. No EL2 round trip.
 */
#ifndef NTASI_HAL_EXT_NATIVE_FIQ_H
#define NTASI_HAL_EXT_NATIVE_FIQ_H

#ifdef NTASI_ENABLE_NATIVE_FIQ

#include "HalExtAppleInterruptController.h"

/*
 * Firmware-reserved per-CPU AIC software-IRQ line used as the correct-IRQL
 * repost self-doorbell (the EL1 analogue of Mu's "reposted as a reserved per-CPU
 * AIC software IRQ", WINDOWS_HANDOFF.md:139). Raising it via the SW_SET bank
 * delivers an ordinary IRQ (IMO==0) into AppleAicAcceptAndGetSource, unlike a
 * Fast-IPI (an Apple FIQ, which under FMO==0 would re-enter the FIQ callback).
 *
 * The concrete line number MUST match the line Mu/x1n1 reserves for this CPU in
 * the native-AIC ACPI/CSRT (the "Mu native-AIC ACPI for T6050" prerequisite --
 * design section 7.1 item 4). It is left 0 ("unconfigured") until that firmware
 * reservation lands: NtasiNativeFiqRaiseDoorbell treats 0 as "no doorbell line"
 * and falls back to the software path, so a build without the firmware line
 * never raises an arbitrary/invented AIC line. Override at build time once the
 * reserved number is known.
 */
#ifndef NTASI_AIC_NATIVE_FIQ_DOORBELL_LINE
#define NTASI_AIC_NATIVE_FIQ_DOORBELL_LINE 0u
#endif

/*
 * C body of the FIQ callback. The KiFIQException callback QWORD is set to this
 * function's address. Its x0 argument (nominally a trap frame) is ignored: the
 * callback reads the FIQ cause from system registers directly. Returns TRUE if
 * at least one FIQ source was recognized and serviced; FALSE for a spurious or
 * raced FIQ (the patched epilogue then just returns and resumes -- once armed a
 * raw FIQ never bugchecks).
 */
BOOLEAN NtasiNativeFiqService(PVOID TrapFrame);

/* Arm native FIQ on the current CPU. Called from AppleAicInitializeLocalUnit
 * after the native-AIC state is up and while interrupts are masked. Returns a
 * WIN_FIQ_ARM_* status; the caller only clears the software-doorbell dependency
 * on WIN_FIQ_ARM_OK. */
ULONG NtasiArmNativeFiq(PNTASI_AIC_CONTEXT Context);

/* TRUE once this CPU is armed for native FIQ. */
BOOLEAN NtasiNativeFiqArmed(PNTASI_AIC_CONTEXT Context);
VOID NtasiNativeFiqComplete(PNTASI_AIC_CONTEXT Context, ULONG Line);

/*
 * Integration surface the main extension (HalExtAppleInterruptController.c)
 * must provide. Kept tiny and explicit so the FIQ-HAL is a bolt-on rather than
 * a rewrite of the 4850-line controller. A ready-to-paste implementation block
 * is in native-fiq/WINDOWS_NATIVE_FIQ.md (section "HAL integration surface").
 */

/* The extension's singleton controller context (it publishes exactly one). */
PNTASI_AIC_CONTEXT NtasiNativeFiqContext(void);

/* Public shim over the static NtasiCurrentProcessor(). */
ULONG NtasiCurrentProcessorPublic(PNTASI_AIC_CONTEXT Context);

/* Public shim over the static NtasiLineIsEnabled(). */
BOOLEAN NtasiLineIsEnabledPublic(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq);

/* Non-consuming snapshot of every queue served by the Fast-IPI transport. */
BOOLEAN NtasiNativeFiqWorkPending(PNTASI_AIC_CONTEXT Context, ULONG Cpu);

/*
 * Raise a per-CPU software IRQ to the CURRENT CPU so Windows re-enters through
 * the ordinary IRQ vector -> AcceptAndGetSource, which pops the reposted
 * PendingLocalRequestMask / PendingIpiMask entry at the correct IRQL. This is
 * the EL1 replacement for the EL2 HCR.VI synthetic doorbell. Its correctness
 * depends on AIC per-CPU SW-set delivery to the current CPU -- the one open
 * hardware integration item (see the doc's feasibility section).
 */
NTSTATUS NtasiNativeFiqRaiseDoorbell(PNTASI_AIC_CONTEXT Context, ULONG Cpu);

/* HVC wrappers (implemented in HalExtNativeFiqStub.asm; hvc has no MSVC
 * intrinsic). Query returns the callback slot VA (0 if unavailable); Arm passes
 * the magic and returns a WIN_FIQ_ARM_* status. */
ULONGLONG NtasiHvcQuerySlot(void);
ULONG NtasiHvcArm(ULONG Magic);
ULONGLONG NtasiHvcNativeFiqDoorbell(ULONGLONG Needed);
ULONGLONG NtasiHvcNativeFiqDebugFlags(VOID);

#endif /* NTASI_ENABLE_NATIVE_FIQ */
#endif /* NTASI_HAL_EXT_NATIVE_FIQ_H */
