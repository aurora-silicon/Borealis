/* SPDX-License-Identifier: BSD-2-Clause-Patent OR MIT */
/*
 * Native Apple AIC1/AIC2/AIC3 interrupt-controller HAL extension.
 *
 * Hardware behavior is derived from Asahi Linux irq-apple-aic.c and m1n1.
 * The Windows-private registration ABI and entry points are pinned to the
 * Microsoft-public-symbol identity of ntoskrnl.exe 10.0.26100.1 ARM64.  The
 * extension refuses to touch MMIO when that exact image is not present.
 */

#include "HalExtAppleInterruptController.h"
#include "../AppleAic/aic_target.h"

#pragma warning(disable : 4115 4200 4201 4214)

#define NTASI_NT_26100_TIMESTAMP UINT32_C(0x1149c62d)
#define NTASI_NT_26100_CHECKSUM UINT32_C(0x00ac7a5a)
#define NTASI_NT_26100_IMAGE_SIZE UINT32_C(0x01249000)
#define NTASI_NT_26100_VECTORS_RVA UINT32_C(0x00604800)
#define NTASI_NT_26100_REGISTER_CONTROLLER_RVA UINT32_C(0x00468ae0)
#define NTASI_NT_26100_REGISTER_LINE_RVA UINT32_C(0x00468ed0)

/* Exact ISO-derived Windows 11 ARM64 26200.8037 identity. */
#define NTASI_NT_26200_TIMESTAMP UINT32_C(0x84268839)
#define NTASI_NT_26200_CHECKSUM UINT32_C(0x00afdee6)
#define NTASI_NT_26200_IMAGE_SIZE UINT32_C(0x0124a000)
#define NTASI_NT_26200_VECTORS_RVA UINT32_C(0x0062f800)
#define NTASI_NT_26200_REGISTER_CONTROLLER_RVA UINT32_C(0x00498fb0)
#define NTASI_NT_26200_REGISTER_LINE_RVA UINT32_C(0x004993a0)
#define NTASI_NT_26200_GIC3_LOCAL_HOOK_RVA UINT32_C(0x004acb84)
#define NTASI_NT_26200_GIC3_INITIALIZE_LOCAL_RVA UINT32_C(0x004ac190)
#define NTASI_NT_26200_GIC3_LINE_HOOK_RVA UINT32_C(0x004acbd8)
#define NTASI_NT_26200_GIC3_SET_LINE_STATE_RVA UINT32_C(0x004ad0d0)
#define NTASI_NT_26200_PSCI_START_HOOK_RVA UINT32_C(0x00a8c2bc)
#define NTASI_NT_26200_PSCI_START_PROCESSOR_RVA UINT32_C(0x0047f8c8)
#define NTASI_NT_26200_PSCI_WAIT_HOOK_RVA UINT32_C(0x00a8c31c)
#define NTASI_NT_26200_PSCI_WAIT_PROCESSOR_RVA UINT32_C(0x0047f930)
#define NTASI_NT_26200_INTERRUPT_REGISTRATION_ALLOWED_RVA                    \
    UINT32_C(0x00c03c30)
#define NTASI_NT_26200_INTERRUPT_CONTROLLER_RVA UINT32_C(0x00c10368)
#define NTASI_NT_26200_INTERRUPT_IPI_LINES_RVA UINT32_C(0x00c103f8)
#define NTASI_NT_26200_MM_GET_PHYSICAL_ADDRESS_RVA UINT32_C(0x0039cdc0)
#define NTASI_NT_26200_SWEEP_ICACHE_RANGE_RVA UINT32_C(0x0025bb40)
#define NTASI_NT_26200_GIC3_LOCAL_ADRP UINT32_C(0x90000009)
#define NTASI_NT_26200_GIC3_LOCAL_ADD UINT32_C(0x9106412a)
#define NTASI_NT_26200_GIC3_LINE_ADRP UINT32_C(0xb0000009)
#define NTASI_NT_26200_GIC3_LINE_ADD UINT32_C(0x91034129)
#define NTASI_NT_26200_PSCI_START_BL UINT32_C(0x97e7cd83)
#define NTASI_NT_26200_PSCI_WAIT_BL UINT32_C(0x97e7cd85)

#define NTASI_REGISTER_CONTROLLER_SCAN_SIZE UINT32_C(0x3f0)
#define NTASI_REGISTER_CONTROLLER_COUNT_SCAN_START UINT32_C(0x300)

#define NTASI_REGISTERED_INTERNAL_DATA_OFFSET UINT32_C(0x10)
#define NTASI_REGISTERED_FUNCTION_TABLE_OFFSET UINT32_C(0x20)
#define NTASI_REGISTERED_INITIALIZE_LOCAL_OFFSET UINT32_C(0x20)
#define NTASI_REGISTERED_INITIALIZE_IO_OFFSET UINT32_C(0x28)
#define NTASI_REGISTERED_SET_LINE_STATE_OFFSET UINT32_C(0x70)
#define NTASI_REGISTERED_KNOWN_TYPE_OFFSET UINT32_C(0xf0)
#define NTASI_REGISTERED_CAPABILITIES_OFFSET UINT32_C(0xf4)
#define NTASI_REGISTERED_FLAGS_OFFSET UINT32_C(0xf8)
#define NTASI_REGISTERED_UNIT_ID_OFFSET UINT32_C(0x100)
#define NTASI_REGISTERED_LINE_LIST_OFFSET UINT32_C(0x108)
#define NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET UINT32_C(0x10)
#define NTASI_REGISTERED_LINE_MIN_OFFSET UINT32_C(0x14)
#define NTASI_REGISTERED_LINE_MAX_OFFSET UINT32_C(0x18)
#define NTASI_REGISTERED_LINE_GSI_BASE_OFFSET UINT32_C(0x1c)
#define NTASI_REGISTERED_LINE_TYPE_OFFSET UINT32_C(0x20)
#define NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET UINT32_C(0x28)
#define NTASI_REGISTERED_LINE_STATE_END_OFFSET UINT32_C(0x30)
#define NTASI_REGISTERED_LINE_STATE_SIZE UINT32_C(56)
#define NTASI_NT_26200_CARRIER_IPI_MIN UINT32_C(0)
#define NTASI_NT_26200_CARRIER_STANDARD_MIN UINT32_C(32)
#define NTASI_NT_26200_QEMU_STANDARD_MAX UINT32_C(288)
#define NTASI_NT_26200_HARDWARE_STANDARD_MAX UINT32_C(1024)

#ifndef NTASI_ENABLE_BREAKPOINT_TRACING
#define NTASI_ENABLE_BREAKPOINT_TRACING 1
#endif
#ifndef NTASI_ENABLE_QEMU_MMIO_TRACING
#define NTASI_ENABLE_QEMU_MMIO_TRACING 0
#endif
/*
 * Replacing the Apple Fast-IPI system registers with the emulator's MMIO
 * doorbell is a property of the *machine*, not of tracing.  It has its own
 * switch, defaulting off, so that enabling trace output can never again
 * silently disable cross-processor interrupts on real hardware.
 */
#ifndef NTASI_ENABLE_QEMU_IPI_DOORBELL
#define NTASI_ENABLE_QEMU_IPI_DOORBELL 0
#endif

/*
 * Bring-up instrumentation.
 *
 * `lm m HalExt*` was the campaign's load test until Attempts 138/139 showed it
 * returns an identical empty list whether or not the extension loaded, so it
 * discriminates nothing. The HAL only announces failures, leaving the silence
 * since Attempt 125 ambiguous between "loaded fine" and "never reached".
 *
 * HAL extensions link only against halextlib, which does not export DbgPrintEx,
 * so tracing uses breakpoints instead. Each probe records a step code in
 * gNtasiProgress and traps. Counting the breaks before the 0x5C bugcheck -- and
 * reading gNtasiProgress at the first one, whose PC gives the module base --
 * identifies exactly how far registration got, with no symbols required.
 */
/*
 * The private call channel to the hypervisor.  Declared this early because
 * NtasiRecord() below reports every step over it -- see NtasiProgressCall().
 */
#define NTASI_CALL_MAGIC UINT64_C(0x4e54414943) /* "NTAIC" */
#define NTASI_CALL_PROGRESS UINT64_C(0x103)

/*
 * Leaf SMC: x18/KPCR is neither an operand nor a clobber, so this is safe from
 * any point in HAL init, including before Windows has installed a KPCR.
 */
static ULONGLONG NtasiHypervisorCall(ULONGLONG Command, ULONGLONG Argument)
{
    register ULONGLONG X0 __asm("x0") = NTASI_CALL_MAGIC;
    register ULONGLONG X1 __asm("x1") = Command;
    register ULONGLONG X2 __asm("x2") = Argument;

    __asm__ __volatile__("smc #0"
                         : "+r"(X0), "+r"(X1), "+r"(X2)
                         :
                         : "memory");
    return X0;
}

/*
 * Publish each step to the hypervisor log as it happens.
 *
 * gNtasiTrace is only readable by walking the loaded-module list to find this
 * image, and that list does not exist yet during HAL init phase 0 -- which is
 * exactly where a failure to register lands.  Measured on J813: a boot that
 * bugchecked 0x5C there reported "HalExtAppleInterruptController is not
 * loaded", which was the reader failing to find the list, not evidence about
 * the extension.  An SMC needs no symbols, no module list and no debugger, and
 * works identically at every stage of boot.
 *
 * Unrecognised leaf SMCs are ignored, so this is inert on bare metal.
 */
static volatile ULONG gNtasiProgress;
/*
 * Ordered history. gNtasiProgress alone only survives the last write, which in
 * Attempt 144 hid whether the early line registration ran. This records the
 * full sequence so one boot shows every step taken.
 */
static volatile ULONG gNtasiTraceIndex;
static volatile ULONG gNtasiTrace[32];

static void NtasiRecord(ULONG Step)
{
    ULONG Index = gNtasiTraceIndex;

    if (Index < RTL_NUMBER_OF(gNtasiTrace)) {
        gNtasiTrace[Index] = Step;
        gNtasiTraceIndex = Index + 1;
    }
    gNtasiProgress = Step;
    (VOID)NtasiHypervisorCall(NTASI_CALL_PROGRESS, (ULONGLONG)Step);
}

#define NTASI_MARK(step)                                                       \
    do {                                                                       \
        NtasiRecord((ULONG)(step));                                            \
        if (NTASI_ENABLE_QEMU_MMIO_TRACING && gAic.Registers != NULL) {       \
            WRITE_REGISTER_ULONG(                                              \
                (volatile ULONG *)(gAic.Registers + UINT32_C(0x100)),         \
                (ULONG)(step));                                                \
        }                                                                      \
        if (NTASI_ENABLE_BREAKPOINT_TRACING) {                                 \
            __debugbreak();                                                    \
        }                                                                      \
    } while (0)

#define NTASI_STEP_ENTER            1
#define NTASI_STEP_GROUP_REJECT     2
#define NTASI_STEP_NO_DESCRIPTOR    3
#define NTASI_STEP_EXTRA_DESCRIPTOR 4
#define NTASI_STEP_REGISTER_ENTER   5
#define NTASI_STEP_ALREADY          6
#define NTASI_STEP_DESC_LENGTH      7
#define NTASI_STEP_FIRMWARE         8
#define NTASI_STEP_PINNED_KERNEL    9
#define NTASI_STEP_PERMANENT_ADDR   10
#define NTASI_STEP_MAP_IO           11
#define NTASI_STEP_CAPABILITIES     12
#define NTASI_STEP_RETURN           13
#define NTASI_STEP_REGCTL_RETURNED  14
#define NTASI_STEP_CARRIER_MISSING  15
#define NTASI_STEP_CARRIER_TOPOLOGY 16
#define NTASI_STEP_CARRIER_REMOVED  17
#define NTASI_STEP_SOC_GATE_MISSING 18
#define NTASI_STEP_LOCAL_UNIT_READY 35
#define NTASI_STEP_LOCAL_LINE_ON    36
#define NTASI_STEP_CARRIER_TIMER_ON 37
#define NTASI_STEP_ALIAS            38
#define NTASI_STEP_MSI_PROFILE_MISS 39
/*
 * A SetLineState this controller cannot express.  Marked rather than silently
 * counted because a refusal is fatal inside KiIntSteerSetDestination: it is
 * the last thing the machine does, so it must be visible in gNtasiProgress.
 */
#define NTASI_STEP_LINE_STATE_REJECT 40
/*
 * The EOI early-returns, as steps rather than counters.
 *
 * AppleAicEndOfInterrupt can return six different ways without re-enabling the
 * auto-masked hardware source.  Measured on J813 2026-08-14: the MTP line goes
 * masked=1 asserted=1 and stays there forever -- keyboard and trackpad die a
 * few seconds after they start working -- so exactly one of these ran.  The
 * gNtasiAic* counters that would say which are behind NTASI_AIC_DIAGNOSTICS,
 * and reading them needs a live guest, the matching map and a working preload;
 * one path had no counter at all.
 *
 * Steps need none of that: they land in m1n1's log as `ntasi-step: N` in the
 * shipping build.  One-shot per class via NTASI_EOI_FAULT, so a repeating
 * fault cannot flood the SMC channel or perturb the timing of the path being
 * measured.
 */
#define NTASI_STEP_EOI_BAD_CPU       41
#define NTASI_STEP_EOI_NO_DEPTH      42
#define NTASI_STEP_EOI_MISMATCH      43
#define NTASI_STEP_EOI_COMPLETE_ERR  44
#define NTASI_STEP_EOI_RELEASE_FAIL  45
#define NTASI_STEP_EOI_ADMISSION_FAIL 46
/*
 * The exits that were still silent after the first pass.  Measured 2026-08-14:
 * the trackpad dies with line 1277 masked+asserted and NONE of 41..46 set, so
 * EndOfInterrupt is not bailing out any of those six ways.  The remaining ways
 * to strand a line are the two uninstrumented EOI exits, and -- far more
 * likely -- the ACCEPT side: AcceptAndGetSource reads the EVENT register,
 * which auto-masks the source in hardware, and if it then swallows the event
 * as spurious/fatal Windows is never told to dispatch, so no EOI is ever
 * called and the line stays masked forever.  That matches the trace exactly:
 * 67 clean unmasks, then nothing at all.
 */
#define NTASI_STEP_EOI_TYPE0_WITH_HW 47
#define NTASI_STEP_EOI_CONTEXT_NULL  48
#define NTASI_STEP_ACCEPT_SPURIOUS   49
#define NTASI_STEP_ACCEPT_FATAL      50
/*
 * Step 49 was shared by nine different `return InterruptBeginSpurious` sites,
 * which is one step too few to answer the only question that mattered.
 *
 * Measured on the v28 boot (`boot-internal-storage-windows-20260814-083028.log`)
 * the guest unmask of line 1277 and step 49 alternate in exact lockstep --
 * unmask #28, 49, #29, 49, #30, 49, #31 -- and then the line stays
 * masked=1 asserted=1 for the remaining 15,000 lines of the boot.  Every
 * accept for that line was being refused, so the site had to be the one below
 * that refuses on a failed hardware claim.  Splitting the sites turns that
 * inference into a reading.
 */
#define NTASI_STEP_ACCEPT_CLAIM_DUPLICATE 51
#define NTASI_STEP_ACCEPT_CLAIM_STALE     52
#define NTASI_STEP_ACCEPT_SPUR_BRIDGE     53
#define NTASI_STEP_ACCEPT_SPUR_LOCAL_OFF  54
#define NTASI_STEP_ACCEPT_SPUR_FORWARDED  55
#define NTASI_STEP_ACCEPT_SPUR_FWD_DROP   56
#define NTASI_STEP_ACCEPT_SPUR_IPI_CLASS  57
#define NTASI_STEP_ACCEPT_SPUR_IPI_EMPTY  58
#define NTASI_STEP_ACCEPT_SPUR_AFFINITY   59
#define NTASI_STEP_ACCEPT_SPUR_DECODE     60
/*
 * Line enable/disable transitions, with the physical AIC line encoded in the
 * step number itself so it lands in m1n1's log as a readable number
 * (line 1277 disabled -> `ntasi-step: 101277`).
 *
 * Measured on the v29 boot: line 1277 was unmasked four times by
 * NtasiProgramLineAdmission -- which requires Enabled == TRUE -- and then read
 * back as claim-clear, priority-mask-clear and still masked, which is only
 * possible with Enabled == FALSE.  So Windows disabled the line under us and
 * the interesting question is when, and next to what else.  A step is the only
 * instrument that survives the guest bugchecking afterwards.
 */
/*
 * A carrier-cache refresh that would have disabled a natively-enabled line,
 * and was refused.  Rate-limited through NTASI_EOI_FAULT like the others.
 */
#define NTASI_STEP_CARRIER_REFRESH_BLOCKED 61
#define NTASI_STEP_LINE_DISABLE_BASE UINT32_C(100000)
#define NTASI_STEP_LINE_ENABLE_BASE  UINT32_C(200000)
#define NTASI_QEMU_IPI_DOORBELL     UINT32_C(0x104)
/* T8142FamilyPkg.dsc.inc publishes the virtual timer as GSIV 18. */
#define NTASI_GIC_GTDT_VIRTUAL_LINE UINT32_C(18)
#define NTASI_TIMER_REFLECT_CALL_MAGIC NTASI_CALL_MAGIC
#define NTASI_TIMER_REFLECT_CALL_REPOST_V UINT64_C(0x101)
/*
 * "The native AIC controller is installed; release anything you parked for the
 * firmware-to-Windows handoff."  AIC1/AIC2 convey this implicitly by writing
 * the global CONFIG enable, which the hypervisor can watch; AIC3 has no such
 * register, so it is stated outright.  See AppleAicInitializeIoUnit.
 */
#define NTASI_TIMER_REFLECT_CALL_CONTROLLER_READY UINT64_C(0x102)
#define NTASI_TIMER_REFLECT_REPOST_STALE UINT64_C(0)
#define NTASI_TIMER_REFLECT_REPOSTED UINT64_C(1)
#define NTASI_TIMER_REFLECT_REPOST_ALREADY_UNREAD UINT64_C(2)
#define NTASI_TIMER_REFLECT_READY_IGNORED UINT64_C(0)
#define NTASI_TIMER_REFLECT_READY_ACCEPTED UINT64_C(1)
#define NTASI_TIMER_REFLECT_READY_ALREADY UINT64_C(2)
#define NTASI_MPIDR_AFFINITY_MASK   UINT64_C(0x000000ff00ffffff)
#define NTASI_AIC_NO_TARGET_CPU     UINT32_C(0xff)
#define NTASI_AP_START_TIMEOUT_SECONDS UINT64_C(5)
#define NTASI_ARM64_DAIF ARM64_SYSREG(3, 3, 4, 2, 1)
#define NTASI_DAIF_IRQ_FIQ_MASK UINT64_C(0x00000000000000c0)

/*
 * Non-breaking progress markers. Recorded in the same global, read from the
 * debugger after the bugcheck, so a whole callback sequence costs one boot
 * instead of one `g` per probe.
 */
#define NTASI_LOG(step) NtasiRecord((ULONG)(step))

/*
 * One-shot-per-class reporting for the EOI early-returns.
 *
 * A dropped EOI leaves the AIC source auto-masked forever, so the interesting
 * event is the FIRST one of each kind; every later occurrence is a consequence.
 * Reporting once also keeps this safe: the SMC cannot repeat inside an
 * interrupt path, so it cannot change the timing of the fault it is measuring.
 */
static volatile LONG gNtasiAicFaultCount[21];   /* steps 41..61 */

/*
 * Who last disabled a standard hardware line, for reading off a live guest.
 * The step marker says when; these say from where.  _ReturnAddress() lands in
 * whatever kernel routine called SetLineState, which is the caller we cannot
 * otherwise name.
 */
static volatile LONG gNtasiLineTransitionCount;
static volatile ULONG gNtasiLastDisabledLine;
static volatile ULONG gNtasiLastDisabledCpu;
static volatile ULONGLONG gNtasiLastDisabledCaller;
static volatile ULONG gNtasiLastEnabledLine;
static volatile ULONGLONG gNtasiLastEnabledCaller;

/*
 * Rate-limited, NOT one-shot.
 *
 * One-shot proved the paths exist but could not answer the question that
 * matters: which one runs at the instant the line strands.  Both 47 and 49
 * fired during the driver's startup burst and were then spent, so the death
 * 54 unmasks later reported nothing at all.
 *
 * First 16 of each class, then every 64th, so a hot path cannot flood the SMC
 * channel while a rare one still lands next to the final unmask in the log.
 */
#define NTASI_EOI_FAULT(step)                                                  \
    do {                                                                       \
        ULONG _ntasi_i = (ULONG)((step) - NTASI_STEP_EOI_BAD_CPU);             \
        if (_ntasi_i < RTL_NUMBER_OF(gNtasiAicFaultCount)) {                   \
            LONG _ntasi_n =                                                    \
                InterlockedIncrement(&gNtasiAicFaultCount[_ntasi_i]);          \
            if (_ntasi_n <= 16 || (_ntasi_n & 63) == 0) {                      \
                NTASI_LOG(step);                                               \
            }                                                                  \
        }                                                                      \
    } while (0)

#define NTASI_QEMU_TRACE(value)                                                \
    do {                                                                       \
        if (NTASI_ENABLE_QEMU_MMIO_TRACING && gAic.Registers != NULL) {       \
            WRITE_REGISTER_ULONG(                                              \
                (volatile ULONG *)(gAic.Registers + UINT32_C(0x100)),         \
                (ULONG)(value));                                               \
        }                                                                      \
    } while (0)
#define NTASI_TRACE_HW_ACCEPT(raw)                                             \
    NTASI_QEMU_TRACE(UINT32_C(0xa0000000) | ((raw) & UINT32_C(0x00ffffff)))
#define NTASI_TRACE_EOI(raw)                                                   \
    NTASI_QEMU_TRACE(UINT32_C(0xe0000000) | ((raw) & UINT32_C(0x00ffffff)))
#define NTASI_STEP_LOCALUNIT_ENTER  20
#define NTASI_STEP_LOCALUNIT_BADARG 21
#define NTASI_STEP_LOCALUNIT_OK     22
#define NTASI_STEP_IOUNIT_ENTER     23
#define NTASI_STEP_IOUNIT_NOTREADY  24
#define NTASI_STEP_IOUNIT_ALREADY   25
#define NTASI_STEP_IOUNIT_BANKFAIL  26
#define NTASI_STEP_LINES_FAIL       27
#define NTASI_STEP_IOUNIT_CFGFAIL   28
#define NTASI_STEP_IOUNIT_OK        29
#define NTASI_STEP_SETLINE_ENTER    30
#define NTASI_STEP_SETLINE_FAIL     31
#define NTASI_STEP_LINES_EARLY      32
#define NTASI_STEP_LINES_EARLY_FAIL 33
#define NTASI_STEP_LINES_EARLY_OK   34

#define NTASI_ACCEPT_FATAL_ARGUMENTS 1u
#define NTASI_ACCEPT_FATAL_CPU       2u
#define NTASI_ACCEPT_FATAL_EVENT_MAP 3u
#define NTASI_ACCEPT_FATAL_DECODE    4u
#define NTASI_ACCEPT_FATAL_DEPTH     5u
#define NTASI_ACCEPT_FATAL_IPI_BEGIN 6u

#define NTASI_CSRT_VENDOR_APPL UINT32_C(0x4c505041)
#define NTASI_CSRT_SUBVENDOR_NTAS UINT32_C(0x5341544e)
#define NTASI_CSRT_DEVICE_AIC UINT16_C(0x0008)
#define NTASI_CSRT_SUBDEVICE_APPLE_AIC UINT16_C(0x0001)
#define NTASI_CSRT_GROUP_REVISION UINT16_C(1)

#define NTASI_PE_MACHINE_ARM64 UINT16_C(0xaa64)
#define NTASI_PE_SIGNATURE UINT32_C(0x00004550)
#define NTASI_MZ_SIGNATURE UINT16_C(0x5a4d)

static NTASI_AIC_CONTEXT gAic;
typedef NTSTATUS (*NTASI_INITIALIZE_IO)(PVOID);
typedef NTSTATUS (*NTASI_INITIALIZE_LOCAL)(PVOID, ULONG, ULONG, ULONG, ULONG,
                                           PULONG);
typedef PHYSICAL_ADDRESS (*NTASI_MM_GET_PHYSICAL_ADDRESS)(PVOID);
typedef VOID (*NTASI_SWEEP_ICACHE_RANGE)(BOOLEAN, PVOID, SIZE_T);
typedef NTSTATUS (*NTASI_START_PROCESSOR_PSCI)(ULONG, PVOID);
typedef ULONG (*NTASI_WAIT_PROCESSOR_READY)(volatile UCHAR *, BOOLEAN);
typedef NTSTATUS (*NTASI_SET_LINE_STATE)(PVOID, INTERRUPT_LINE *,
                                         INTERRUPT_LINE_STATE *);

static NTSTATUS AppleAicInitializeIoUnit(PVOID InternalData);
static VOID AppleAicSetPriority(PVOID InternalData, ULONG Priority);
static NTSTATUS AppleAicSetLineState(PVOID InternalData, INTERRUPT_LINE *Line,
                                     INTERRUPT_LINE_STATE *State);
static NTSTATUS AppleAicCarrierSetLineState(PVOID InternalData,
                                            INTERRUPT_LINE *Line,
                                            INTERRUPT_LINE_STATE *State);
static ULONG NtasiCurrentProcessor(PNTASI_AIC_CONTEXT Context);
static NTSTATUS NtasiFinishDeferredGicHandoff(PNTASI_AIC_CONTEXT Context);
static NTSTATUS NtasiTryFinishDeferredGicHandoff(PNTASI_AIC_CONTEXT Context);
static NTSTATUS NtasiInstallAicController(PNTASI_AIC_CONTEXT Context);
static NTSTATUS NtasiGraftHighStandardLines(PNTASI_AIC_CONTEXT Context,
                                            PLIST_ENTRY Ours,
                                            PLIST_ENTRY Carrier);
static NTSTATUS NtasiParkAicController(PNTASI_AIC_CONTEXT Context,
                                      PVOID CarrierInternalData);
static NTSTATUS NtasiRingFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu);
static BOOLEAN NtasiBeginFastIpiTransport(ULONG Cpu, ULONG RawEvent);
static BOOLEAN NtasiCommitFastIpiTransport(ULONG Cpu, ULONG RawEvent);
static BOOLEAN NtasiFinishFastIpiTransport(ULONG Cpu, ULONG RawEvent);
static BOOLEAN NtasiPopPendingIpiClass(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                                        PULONG IpiClass);
static BOOLEAN NtasiPopPendingLocalRequest(PNTASI_AIC_CONTEXT Context,
                                            ULONG Cpu, PULONG FlatIrq);
static PVOID NtasiRegisteredPointer(PVOID Record, ULONG Offset);
static NTASI_INITIALIZE_LOCAL NtasiRegisteredInitializeLocal(PVOID Record);
static ULONG NtasiRegisteredU32(PVOID Record, ULONG Offset);
static NTSTATUS AppleAicDelayedGicInitializeLocalUnit(
    PVOID InternalData, ULONG ProcessorNumber, ULONG Unknown1, ULONG Unknown2,
    ULONG Unknown3, PULONG LocalUnitId);
static NTSTATUS AppleAicDelayedPsciStartProcessor(ULONG ProcessorNumber,
                                                  PVOID StartContext);
static ULONG AppleAicDelayedPsciWaitProcessorReady(volatile UCHAR *Ready,
                                                   BOOLEAN ExtendedTimeout);

typedef struct _NTASI_KERNEL_IDENTITY {
    ULONG TimeDateStamp;
    ULONG Checksum;
    ULONG ImageSize;
    ULONG VectorsRva;
    ULONG RegisterControllerRva;
    ULONG RegisterLineRva;
} NTASI_KERNEL_IDENTITY;

static const NTASI_KERNEL_IDENTITY gKernelIdentities[] = {
    {
        NTASI_NT_26100_TIMESTAMP,
        NTASI_NT_26100_CHECKSUM,
        NTASI_NT_26100_IMAGE_SIZE,
        NTASI_NT_26100_VECTORS_RVA,
        NTASI_NT_26100_REGISTER_CONTROLLER_RVA,
        NTASI_NT_26100_REGISTER_LINE_RVA,
    },
    {
        NTASI_NT_26200_TIMESTAMP,
        NTASI_NT_26200_CHECKSUM,
        NTASI_NT_26200_IMAGE_SIZE,
        NTASI_NT_26200_VECTORS_RVA,
        NTASI_NT_26200_REGISTER_CONTROLLER_RVA,
        NTASI_NT_26200_REGISTER_LINE_RVA,
    },
};

static const UCHAR gVectorSignature[] = {
    0x12, 0x41, 0x38, 0xd5, 0x5f, 0xee, 0x7c, 0x92,
    0xff, 0xc3, 0x0d, 0xd1, 0x92, 0xd0, 0x38, 0xd5,
};
static const UCHAR gRegisterControllerSignature[] = {
    0x7f, 0x23, 0x03, 0xd5, 0xfd, 0x7b, 0xbc, 0xa9,
    0xf3, 0x53, 0x01, 0xa9, 0xf5, 0x5b, 0x02, 0xa9,
};
static const UCHAR gRegisterLineSignature[] = {
    0x7f, 0x23, 0x03, 0xd5, 0xf3, 0x53, 0xbd, 0xa9,
    0xf5, 0x5b, 0x01, 0xa9, 0xf7, 0x63, 0x02, 0xa9,
};

static BOOLEAN
NtasiBytesEqual(const volatile UCHAR *Actual, const UCHAR *Expected, SIZE_T Size)
{
    SIZE_T Index;

    for (Index = 0; Index < Size; ++Index) {
        if (Actual[Index] != Expected[Index]) {
            return FALSE;
        }
    }
    return TRUE;
}

static USHORT NtasiReadU16(const volatile UCHAR *Address)
{
    return (USHORT)((USHORT)Address[0] | ((USHORT)Address[1] << 8));
}

static ULONG NtasiReadU32(const volatile UCHAR *Address)
{
    return (ULONG)Address[0] | ((ULONG)Address[1] << 8) |
           ((ULONG)Address[2] << 16) | ((ULONG)Address[3] << 24);
}

static ULONGLONG NtasiReadU64(const volatile UCHAR *Address)
{
    return (ULONGLONG)NtasiReadU32(Address) |
           ((ULONGLONG)NtasiReadU32(Address + 4) << 32);
}

static NTSTATUS NtasiLoadProcessorTopology(PNTASI_AIC_CONTEXT Context)
{
    volatile UCHAR *Madt;
    ULONG Length;
    ULONG Offset;
    ULONG Present = 0;
    ULONG Count = 0;

    Madt = (volatile UCHAR *)GetAcpiTable(
        Context->HalExtHandle, UINT32_C(0x43495041), NULL, NULL); /* APIC */
    if (Madt == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Length = NtasiReadU32(Madt + 4);
    if (Length < 44 || Length > UINT32_C(0x100000)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (Offset = 44; Offset + 2 <= Length;) {
        ULONG EntryLength = Madt[Offset + 1];

        if (EntryLength < 2 || EntryLength > Length - Offset) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (Madt[Offset] == UINT8_C(0x0b) && EntryLength >= 76 &&
            (NtasiReadU32(Madt + Offset + 12) & 1) != 0) {
            ULONG Uid = NtasiReadU32(Madt + Offset + 8);

            if (Uid >= NTASI_AIC_MAX_CPUS ||
                Uid >= Context->Firmware.main_cpu_count ||
                (Present & (UINT32_C(1) << Uid)) != 0) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            Context->Mpidrs[Uid] = NtasiReadU64(Madt + Offset + 68);
            Present |= UINT32_C(1) << Uid;
            if (Uid >= Count) {
                Count = Uid + 1;
            }
        }
        Offset += EntryLength;
    }
    if (Count == 0 || (Present & 1) == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->ProcessorCount = Count;
    InterlockedExchange(&Context->ProcessorPresent, (LONG)Present);
    InterlockedExchange(&Context->InitializedProcessorMask, 1);
    return STATUS_SUCCESS;
}

static volatile UCHAR *
NtasiDecodeBlTarget(volatile UCHAR *InstructionAddress, ULONG Instruction)
{
    LONG Displacement;

    Displacement = (LONG)(Instruction & UINT32_C(0x03ffffff));
    if ((Displacement & (LONG)UINT32_C(0x02000000)) != 0) {
        Displacement |= (LONG)UINT32_C(0xfc000000);
    }
    return InstructionAddress + ((LONGLONG)Displacement * 4);
}

static volatile UCHAR *
NtasiDecodeAdrpTarget(volatile UCHAR *InstructionAddress, ULONG Instruction)
{
    LONGLONG Immediate;
    ULONG_PTR Page;

    Immediate = (LONGLONG)(((Instruction >> 5) & UINT32_C(0x7ffff)) << 2) |
                (LONGLONG)((Instruction >> 29) & UINT32_C(3));
    if ((Immediate & (LONGLONG)UINT32_C(0x100000)) != 0) {
        Immediate -= (LONGLONG)UINT32_C(0x200000);
    }
    Page = ((ULONG_PTR)InstructionAddress) & ~(ULONG_PTR)UINT32_C(0xfff);
    return (volatile UCHAR *)(Page + (Immediate * UINT32_C(0x1000)));
}

static BOOLEAN
NtasiAddressIsInImage(volatile UCHAR *KernelBase, ULONG ImageSize,
                      volatile UCHAR *Address, SIZE_T Size)
{
    ULONG_PTR Base = (ULONG_PTR)KernelBase;
    ULONG_PTR Value = (ULONG_PTR)Address;

    return Value >= Base && Size <= ImageSize &&
           Value - Base <= (ULONG_PTR)ImageSize - Size;
}

static NTASI_HALP_LOOKUP_CONTROLLER
NtasiResolveLookupController(volatile UCHAR *KernelBase, ULONG ImageSize,
                             volatile UCHAR *RegisterController)
{
    ULONG Offset;

    for (Offset = 0; Offset + 12 <= UINT32_C(0x180); Offset += 4) {
        volatile UCHAR *InstructionAddress = RegisterController + Offset;
        ULONG Move = NtasiReadU32(InstructionAddress);
        ULONG Branch = NtasiReadU32(InstructionAddress + 4);
        ULONG CompareZero = NtasiReadU32(InstructionAddress + 8);
        volatile UCHAR *Target;
        ULONG ValidateOffset;
        BOOLEAN HasUnitLoad = FALSE;
        BOOLEAN HasReturn = FALSE;

        if (Move != UINT32_C(0x2a0603e0) ||
            (Branch & UINT32_C(0xfc000000)) != UINT32_C(0x94000000) ||
            (CompareZero & UINT32_C(0xff00001f)) !=
                UINT32_C(0xb4000000)) {
            continue;
        }
        Target = NtasiDecodeBlTarget(InstructionAddress + 4, Branch);
        if (!NtasiAddressIsInImage(KernelBase, ImageSize, Target, 0x60)) {
            continue;
        }
        for (ValidateOffset = 0; ValidateOffset < 0x60;
             ValidateOffset += 4) {
            ULONG Candidate = NtasiReadU32(Target + ValidateOffset);

            if ((Candidate & UINT32_C(0xffc003e0)) ==
                    UINT32_C(0xb9400000) &&
                ((Candidate >> 10) & UINT32_C(0xfff)) ==
                    UINT32_C(0x40)) {
                HasUnitLoad = TRUE;
            }
            if (Candidate == UINT32_C(0xd65f03c0)) {
                HasReturn = TRUE;
            }
        }
        if (HasUnitLoad && HasReturn) {
            return (NTASI_HALP_LOOKUP_CONTROLLER)(ULONG_PTR)Target;
        }
    }
    return NULL;
}

static volatile LONG *
NtasiResolveControllerCount(volatile UCHAR *KernelBase, ULONG ImageSize,
                            volatile UCHAR *RegisterController)
{
    volatile LONG *Found = NULL;
    ULONG Offset;

    for (Offset = NTASI_REGISTER_CONTROLLER_COUNT_SCAN_START;
         Offset + 16 <= NTASI_REGISTER_CONTROLLER_SCAN_SIZE; Offset += 4) {
        volatile UCHAR *AdrpAddress = RegisterController + Offset;
        ULONG Adrp = NtasiReadU32(AdrpAddress);
        ULONG BaseRegister;
        ULONG LoadIndex;

        if ((Adrp & UINT32_C(0x9f000000)) != UINT32_C(0x90000000)) {
            continue;
        }
        BaseRegister = Adrp & UINT32_C(0x1f);
        for (LoadIndex = 1; LoadIndex <= 5; ++LoadIndex) {
            ULONG Load = NtasiReadU32(AdrpAddress + LoadIndex * 4);
            ULONG ValueRegister;
            ULONG Immediate;
            ULONG AddIndex;

            if ((Load & UINT32_C(0xffc00000)) != UINT32_C(0xb9400000) ||
                ((Load >> 5) & UINT32_C(0x1f)) != BaseRegister) {
                continue;
            }
            ValueRegister = Load & UINT32_C(0x1f);
            Immediate = (Load >> 10) & UINT32_C(0xfff);
            for (AddIndex = LoadIndex + 1; AddIndex <= LoadIndex + 3;
                 ++AddIndex) {
                ULONG Add = NtasiReadU32(AdrpAddress + AddIndex * 4);
                ULONG StoreIndex;

                if ((Add & UINT32_C(0x7f000000)) !=
                        UINT32_C(0x11000000) ||
                    ((Add >> 22) & 1) != 0 ||
                    ((Add >> 10) & UINT32_C(0xfff)) != 1 ||
                    ((Add >> 5) & UINT32_C(0x1f)) != ValueRegister ||
                    (Add & UINT32_C(0x1f)) != ValueRegister) {
                    continue;
                }
                for (StoreIndex = AddIndex + 1;
                     StoreIndex <= AddIndex + 3; ++StoreIndex) {
                    ULONG Store =
                        NtasiReadU32(AdrpAddress + StoreIndex * 4);
                    volatile UCHAR *Page;
                    volatile LONG *Candidate;

                    if ((Store & UINT32_C(0xffc00000)) !=
                            UINT32_C(0xb9000000) ||
                        ((Store >> 5) & UINT32_C(0x1f)) != BaseRegister ||
                        (Store & UINT32_C(0x1f)) != ValueRegister ||
                        ((Store >> 10) & UINT32_C(0xfff)) != Immediate) {
                        continue;
                    }
                    Page = NtasiDecodeAdrpTarget(AdrpAddress, Adrp);
                    Candidate = (volatile LONG *)(Page + Immediate * 4);
                    if (!NtasiAddressIsInImage(
                            KernelBase, ImageSize,
                            (volatile UCHAR *)Candidate, sizeof(*Candidate)) ||
                        *Candidate != 0) {
                        continue;
                    }
                    if (Found != NULL && Found != Candidate) {
                        return NULL;
                    }
                    Found = Candidate;
                }
            }
        }
    }
    return Found;
}

/*
 * The first instruction of NT's vector table is not ours to depend on.
 *
 * A hypervisor may legitimately own vector slot 0 while we run under it.  m1n1
 * does exactly that on T8142: it rewrites the slot with an `hvc` so that EL1
 * accesses to sysregs this SoC does not implement can be forwarded to EL2 (this
 * part has no PMUv3).  Measured on J813, live, at kernel + 0x62f800:
 *
 *     live   22a609d4 5fee7c92 ffc30dd1 92d038d5   (hvc #0x4d31)
 *     pinned 124138d5 5fee7c92 ffc30dd1 92d038d5   (mrs x18, tpidr_el1)
 *
 * The twelve bytes after it are untouched.  Comparing all sixteen therefore
 * failed, the extension returned STATUS_NOT_SUPPORTED at NTASI_STEP_PINNED_
 * KERNEL, and the AIC handoff silently never happened -- with a CSRT that had
 * already parsed correctly, which is what made it look like a firmware bug.
 *
 * That patch says nothing about *which* kernel this is, and this anchor is not
 * what establishes identity: TimeDateStamp, SizeOfImage and CheckSum from the
 * PE header do that below, and gRegisterControllerSignature /
 * gRegisterLineSignature are checked after that.  So require the twelve bytes
 * that locate the vector table to match exactly, and accept slot 0 being either
 * the pinned instruction or any exception-generating one -- HVC, SVC, SMC, BRK
 * and HLT all encode as 0xd4xxxxxx, so this tolerates a BRK-based hypervisor
 * hook too without widening to "anything at all".
 */
static BOOLEAN NtasiVectorAnchorMatches(const volatile UCHAR *Vectors)
{
    ULONG First = NtasiReadU32(Vectors);

    if (First != NtasiReadU32(gVectorSignature) &&
        (First & UINT32_C(0xff000000)) != UINT32_C(0xd4000000)) {
        return FALSE;
    }
    return NtasiBytesEqual(Vectors + sizeof(ULONG),
                           gVectorSignature + sizeof(ULONG),
                           sizeof(gVectorSignature) - sizeof(ULONG));
}

static NTSTATUS
NtasiResolvePinnedKernel(PNTASI_AIC_CONTEXT Context)
{
    ULONGLONG Vbar;
    volatile UCHAR *KernelBase = NULL;
    ULONG PeOffset;
    volatile UCHAR *Pe = NULL;
    volatile UCHAR *RegisterController = NULL;
    volatile UCHAR *RegisterLine = NULL;
    const NTASI_KERNEL_IDENTITY *Identity = NULL;
    ULONG Index;

    Vbar = _ReadStatusReg(ARM64_SYSREG(3, 0, 12, 0, 0));
    if (!NtasiVectorAnchorMatches((volatile UCHAR *)(ULONG_PTR)Vbar)) {
        return STATUS_NOT_SUPPORTED;
    }

    for (Index = 0; Index < RTL_NUMBER_OF(gKernelIdentities); ++Index) {
        const NTASI_KERNEL_IDENTITY *Candidate = &gKernelIdentities[Index];

        if (Vbar < Candidate->VectorsRva) {
            continue;
        }
        KernelBase =
            (volatile UCHAR *)(ULONG_PTR)(Vbar - Candidate->VectorsRva);
        if (NtasiReadU16(KernelBase) != NTASI_MZ_SIGNATURE) {
            continue;
        }
        PeOffset = NtasiReadU32(KernelBase + 0x3c);
        if (PeOffset < 0x40 || PeOffset > 0x1000) {
            continue;
        }
        Pe = KernelBase + PeOffset;
        if (NtasiReadU32(Pe) == NTASI_PE_SIGNATURE &&
            NtasiReadU16(Pe + 4) == NTASI_PE_MACHINE_ARM64 &&
            NtasiReadU32(Pe + 8) == Candidate->TimeDateStamp &&
            NtasiReadU32(Pe + 24 + 56) == Candidate->ImageSize &&
            NtasiReadU32(Pe + 24 + 64) == Candidate->Checksum) {
            Identity = Candidate;
            break;
        }
    }
    if (Identity == NULL) {
        return STATUS_NOT_SUPPORTED;
    }

    RegisterController = KernelBase + Identity->RegisterControllerRva;
    RegisterLine = KernelBase + Identity->RegisterLineRva;
    if (!NtasiBytesEqual(RegisterController, gRegisterControllerSignature,
                         sizeof(gRegisterControllerSignature)) ||
        !NtasiBytesEqual(RegisterLine, gRegisterLineSignature,
                         sizeof(gRegisterLineSignature))) {
        return STATUS_NOT_SUPPORTED;
    }

    Context->RegisterController =
        (NTASI_HALP_REGISTER_CONTROLLER)(ULONG_PTR)RegisterController;
    Context->RegisterLine = (NTASI_HALP_REGISTER_LINE)(ULONG_PTR)RegisterLine;
    Context->LookupController = NtasiResolveLookupController(
        KernelBase, Identity->ImageSize, RegisterController);
    Context->ControllerCount = NtasiResolveControllerCount(
        KernelBase, Identity->ImageSize, RegisterController);
    if (Context->LookupController == NULL ||
        Context->ControllerCount == NULL) {
        Context->RegisterController = NULL;
        Context->RegisterLine = NULL;
        return STATUS_NOT_SUPPORTED;
    }
    Context->KernelBase = KernelBase;
    return STATUS_SUCCESS;
}

static ULONG
NtasiEncodeAdrp(volatile UCHAR *InstructionAddress, const VOID *Target,
                ULONG Register)
{
    LONGLONG Delta;
    ULONGLONG Immediate;

    Delta = (LONGLONG)(((ULONG_PTR)Target & ~(ULONG_PTR)UINT32_C(0xfff)) -
                       ((ULONG_PTR)InstructionAddress &
                        ~(ULONG_PTR)UINT32_C(0xfff))) >>
            12;
    if (Delta < -INT64_C(0x100000) || Delta >= INT64_C(0x100000)) {
        return 0;
    }
    Immediate = (ULONGLONG)Delta & UINT64_C(0x1fffff);
    return UINT32_C(0x90000000) |
           (ULONG)((Immediate & 3) << 29) |
           (ULONG)(((Immediate >> 2) & UINT64_C(0x7ffff)) << 5) |
           (Register & UINT32_C(0x1f));
}

static ULONG
NtasiEncodeBl(volatile UCHAR *InstructionAddress, const VOID *Target)
{
    LONGLONG Delta = (LONGLONG)((ULONG_PTR)Target -
                                (ULONG_PTR)InstructionAddress);

    if ((Delta & 3) != 0 || Delta < -INT64_C(0x08000000) ||
        Delta >= INT64_C(0x08000000)) {
        return 0;
    }
    return UINT32_C(0x94000000) |
           ((ULONG)(Delta >> 2) & UINT32_C(0x03ffffff));
}

static NTSTATUS
NtasiPrepareRegistrationAllowedAlias(PNTASI_AIC_CONTEXT Context)
{
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Address;

    if (Context == NULL || Context->KernelBase == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (Context->RegistrationAllowedAlias != NULL) {
        return STATUS_SUCCESS;
    }
    Address = Context->KernelBase +
              NTASI_NT_26200_INTERRUPT_REGISTRATION_ALLOWED_RVA;
    if (*Address != TRUE) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    GetPhysicalAddress =
        (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
            Context->KernelBase + NTASI_NT_26200_MM_GET_PHYSICAL_ADDRESS_RVA);
    Physical = GetPhysicalAddress((PVOID)Address);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->RegistrationAllowedAliasOffset =
        (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Context->RegistrationAllowedAlias =
        (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000), MmNonCached);
    if (Context->RegistrationAllowedAlias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiWriteProtectedKernelByte(PNTASI_AIC_CONTEXT Context,
                              volatile UCHAR *Address, UCHAR Expected,
                              UCHAR Value)
{
    volatile UCHAR *Alias;

    if (Context == NULL || Context->KernelBase == NULL || Address == NULL ||
        Address != Context->KernelBase +
                       NTASI_NT_26200_INTERRUPT_REGISTRATION_ALLOWED_RVA ||
        Context->RegistrationAllowedAlias == NULL || *Address != Expected) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Alias = Context->RegistrationAllowedAlias +
            Context->RegistrationAllowedAliasOffset;
    WRITE_REGISTER_UCHAR(Alias, Value);
    KeMemoryBarrier();
    if (*Address != Value) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiSetGicLocalHook(PNTASI_AIC_CONTEXT Context, BOOLEAN Install)
{
    volatile UCHAR *Site;
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    NTASI_SWEEP_ICACHE_RANGE SweepIcacheRange;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Alias;
    ULONG Offset;
    ULONG Expected0;
    ULONG Expected1;
    ULONG Value0;
    ULONG Value1;

    if (Context == NULL || Context->KernelBase == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Site = Context->KernelBase + NTASI_NT_26200_GIC3_LOCAL_HOOK_RVA;
    if (!Context->GicLocalHookInstalled) {
        if (!Install || NtasiReadU32(Site) != NTASI_NT_26200_GIC3_LOCAL_ADRP ||
            NtasiReadU32(Site + 4) != NTASI_NT_26200_GIC3_LOCAL_ADD) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->GicLocalOriginalInstructions[0] =
            NTASI_NT_26200_GIC3_LOCAL_ADRP;
        Context->GicLocalOriginalInstructions[1] =
            NTASI_NT_26200_GIC3_LOCAL_ADD;
        Context->GicLocalHookInstructions[0] = NtasiEncodeAdrp(
            Site, AppleAicDelayedGicInitializeLocalUnit, 9);
        Context->GicLocalHookInstructions[1] =
            UINT32_C(0x91000000) |
            (((ULONG)(ULONG_PTR)AppleAicDelayedGicInitializeLocalUnit &
              UINT32_C(0xfff)) << 10) |
            (UINT32_C(9) << 5) | UINT32_C(10);
        if (Context->GicLocalHookInstructions[0] == 0) {
            return STATUS_NOT_SUPPORTED;
        }
    } else if (Install) {
        return STATUS_SUCCESS;
    }

    Expected0 = Install ? Context->GicLocalOriginalInstructions[0]
                        : Context->GicLocalHookInstructions[0];
    Expected1 = Install ? Context->GicLocalOriginalInstructions[1]
                        : Context->GicLocalHookInstructions[1];
    Value0 = Install ? Context->GicLocalHookInstructions[0]
                     : Context->GicLocalOriginalInstructions[0];
    Value1 = Install ? Context->GicLocalHookInstructions[1]
                     : Context->GicLocalOriginalInstructions[1];
    if (NtasiReadU32(Site) != Expected0 ||
        NtasiReadU32(Site + 4) != Expected1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    GetPhysicalAddress =
        (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
            Context->KernelBase +
            NTASI_NT_26200_MM_GET_PHYSICAL_ADDRESS_RVA);
    SweepIcacheRange =
        (NTASI_SWEEP_ICACHE_RANGE)(ULONG_PTR)(
            Context->KernelBase + NTASI_NT_26200_SWEEP_ICACHE_RANGE_RVA);
    Physical = GetPhysicalAddress((PVOID)Site);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Offset = (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Alias = (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000),
                                            MmNonCached);
    if (Alias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset), Value0);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset + 4), Value1);
    KeMemoryBarrier();
    HalUnmapIoSpace((PVOID)Alias, UINT32_C(0x1000));
    SweepIcacheRange(FALSE, (PVOID)Site, 8);
    _InstructionSynchronizationBarrier();
    if (NtasiReadU32(Site) != Value0 || NtasiReadU32(Site + 4) != Value1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->GicLocalHookInstalled = Install;
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiSetGicLineHook(PNTASI_AIC_CONTEXT Context, BOOLEAN Install)
{
    volatile UCHAR *Site;
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    NTASI_SWEEP_ICACHE_RANGE SweepIcacheRange;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Alias;
    ULONG Offset;
    ULONG Expected0;
    ULONG Expected1;
    ULONG Value0;
    ULONG Value1;

    if (Context == NULL || Context->KernelBase == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Site = Context->KernelBase + NTASI_NT_26200_GIC3_LINE_HOOK_RVA;
    if (!Context->GicLineHookInstalled) {
        if (!Install || NtasiReadU32(Site) != NTASI_NT_26200_GIC3_LINE_ADRP ||
            NtasiReadU32(Site + 4) != NTASI_NT_26200_GIC3_LINE_ADD) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->GicLineOriginalInstructions[0] =
            NTASI_NT_26200_GIC3_LINE_ADRP;
        Context->GicLineOriginalInstructions[1] =
            NTASI_NT_26200_GIC3_LINE_ADD;
        Context->GicLineHookInstructions[0] = NtasiEncodeAdrp(
            Site, AppleAicCarrierSetLineState, 9);
        Context->GicLineHookInstructions[1] =
            UINT32_C(0x91000000) |
            (((ULONG)(ULONG_PTR)AppleAicCarrierSetLineState &
              UINT32_C(0xfff)) << 10) |
            (UINT32_C(9) << 5) | UINT32_C(9);
        if (Context->GicLineHookInstructions[0] == 0) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->CarrierSetLineState =
            (PVOID)(ULONG_PTR)(Context->KernelBase +
                              NTASI_NT_26200_GIC3_SET_LINE_STATE_RVA);
    } else if (Install) {
        return STATUS_SUCCESS;
    }

    Expected0 = Install ? Context->GicLineOriginalInstructions[0]
                        : Context->GicLineHookInstructions[0];
    Expected1 = Install ? Context->GicLineOriginalInstructions[1]
                        : Context->GicLineHookInstructions[1];
    Value0 = Install ? Context->GicLineHookInstructions[0]
                     : Context->GicLineOriginalInstructions[0];
    Value1 = Install ? Context->GicLineHookInstructions[1]
                     : Context->GicLineOriginalInstructions[1];
    if (NtasiReadU32(Site) != Expected0 ||
        NtasiReadU32(Site + 4) != Expected1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    GetPhysicalAddress =
        (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
            Context->KernelBase +
            NTASI_NT_26200_MM_GET_PHYSICAL_ADDRESS_RVA);
    SweepIcacheRange =
        (NTASI_SWEEP_ICACHE_RANGE)(ULONG_PTR)(
            Context->KernelBase + NTASI_NT_26200_SWEEP_ICACHE_RANGE_RVA);
    Physical = GetPhysicalAddress((PVOID)Site);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Offset = (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Alias = (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000),
                                            MmNonCached);
    if (Alias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset), Value0);
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset + 4), Value1);
    KeMemoryBarrier();
    HalUnmapIoSpace((PVOID)Alias, UINT32_C(0x1000));
    SweepIcacheRange(FALSE, (PVOID)Site, 8);
    _InstructionSynchronizationBarrier();
    if (NtasiReadU32(Site) != Value0 || NtasiReadU32(Site + 4) != Value1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->GicLineHookInstalled = Install;
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiSetPsciStartHook(PNTASI_AIC_CONTEXT Context, BOOLEAN Install)
{
    volatile UCHAR *Site;
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    NTASI_SWEEP_ICACHE_RANGE SweepIcacheRange;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Alias;
    ULONG Offset;
    ULONG Expected;
    ULONG Value;

    if (Context == NULL || Context->KernelBase == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Site = Context->KernelBase + NTASI_NT_26200_PSCI_START_HOOK_RVA;
    if (!Context->PsciStartHookInstalled) {
        if (!Install || NtasiReadU32(Site) != NTASI_NT_26200_PSCI_START_BL) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->PsciStartOriginalInstruction = NTASI_NT_26200_PSCI_START_BL;
        Context->PsciStartHookInstruction =
            NtasiEncodeBl(Site, AppleAicDelayedPsciStartProcessor);
        if (Context->PsciStartHookInstruction == 0) {
            return STATUS_NOT_SUPPORTED;
        }
    } else if (Install) {
        return STATUS_SUCCESS;
    }

    Expected = Install ? Context->PsciStartOriginalInstruction
                       : Context->PsciStartHookInstruction;
    Value = Install ? Context->PsciStartHookInstruction
                    : Context->PsciStartOriginalInstruction;
    if (NtasiReadU32(Site) != Expected) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    GetPhysicalAddress =
        (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
            Context->KernelBase + NTASI_NT_26200_MM_GET_PHYSICAL_ADDRESS_RVA);
    SweepIcacheRange =
        (NTASI_SWEEP_ICACHE_RANGE)(ULONG_PTR)(
            Context->KernelBase + NTASI_NT_26200_SWEEP_ICACHE_RANGE_RVA);
    Physical = GetPhysicalAddress((PVOID)Site);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Offset = (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Alias = (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000),
                                            MmNonCached);
    if (Alias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset), Value);
    KeMemoryBarrier();
    HalUnmapIoSpace((PVOID)Alias, UINT32_C(0x1000));
    SweepIcacheRange(FALSE, (PVOID)Site, sizeof(ULONG));
    _InstructionSynchronizationBarrier();
    if (NtasiReadU32(Site) != Value) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->PsciStartHookInstalled = Install;
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiSetPsciWaitHook(PNTASI_AIC_CONTEXT Context, BOOLEAN Install)
{
    volatile UCHAR *Site;
    NTASI_MM_GET_PHYSICAL_ADDRESS GetPhysicalAddress;
    NTASI_SWEEP_ICACHE_RANGE SweepIcacheRange;
    PHYSICAL_ADDRESS Physical;
    PHYSICAL_ADDRESS Page;
    volatile UCHAR *Alias;
    ULONG Offset;
    ULONG Expected;
    ULONG Value;

    if (Context == NULL || Context->KernelBase == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Site = Context->KernelBase + NTASI_NT_26200_PSCI_WAIT_HOOK_RVA;
    if (!Context->PsciWaitHookInstalled) {
        if (!Install || NtasiReadU32(Site) != NTASI_NT_26200_PSCI_WAIT_BL) {
            return STATUS_NOT_SUPPORTED;
        }
        Context->PsciWaitOriginalInstruction = NTASI_NT_26200_PSCI_WAIT_BL;
        Context->PsciWaitHookInstruction =
            NtasiEncodeBl(Site, AppleAicDelayedPsciWaitProcessorReady);
        if (Context->PsciWaitHookInstruction == 0) {
            return STATUS_NOT_SUPPORTED;
        }
    } else if (Install) {
        return STATUS_SUCCESS;
    }

    Expected = Install ? Context->PsciWaitOriginalInstruction
                       : Context->PsciWaitHookInstruction;
    Value = Install ? Context->PsciWaitHookInstruction
                    : Context->PsciWaitOriginalInstruction;
    if (NtasiReadU32(Site) != Expected) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    GetPhysicalAddress = (NTASI_MM_GET_PHYSICAL_ADDRESS)(ULONG_PTR)(
        Context->KernelBase + NTASI_NT_26200_MM_GET_PHYSICAL_ADDRESS_RVA);
    SweepIcacheRange = (NTASI_SWEEP_ICACHE_RANGE)(ULONG_PTR)(
        Context->KernelBase + NTASI_NT_26200_SWEEP_ICACHE_RANGE_RVA);
    Physical = GetPhysicalAddress((PVOID)Site);
    if (Physical.QuadPart == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Offset = (ULONG)(Physical.QuadPart & UINT64_C(0xfff));
    Page.QuadPart = Physical.QuadPart & ~UINT64_C(0xfff);
    Alias = (volatile UCHAR *)HalMapIoSpace(Page, UINT32_C(0x1000),
                                            MmNonCached);
    if (Alias == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WRITE_REGISTER_ULONG((volatile ULONG *)(Alias + Offset), Value);
    KeMemoryBarrier();
    HalUnmapIoSpace((PVOID)Alias, UINT32_C(0x1000));
    SweepIcacheRange(FALSE, (PVOID)Site, sizeof(ULONG));
    _InstructionSynchronizationBarrier();
    if (NtasiReadU32(Site) != Value) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->PsciWaitHookInstalled = Install;
    return STATUS_SUCCESS;
}

static volatile ULONG *
NtasiMmio32(PNTASI_AIC_CONTEXT Context, ULONGLONG PhysicalAddress)
{
    ULONGLONG Offset;

    if (Context->Registers != NULL &&
        PhysicalAddress >= Context->Layout.controller_base) {
        Offset = PhysicalAddress - Context->Layout.controller_base;
        if (Offset <= Context->Layout.controller_size - sizeof(ULONG)) {
            return (volatile ULONG *)(Context->Registers + (SIZE_T)Offset);
        }
    }
    if (Context->EventRegisters != NULL &&
        PhysicalAddress >= Context->Firmware.event_base) {
        Offset = PhysicalAddress - Context->Firmware.event_base;
        if (Offset <= Context->Firmware.event_size - sizeof(ULONG)) {
            return (volatile ULONG *)(Context->EventRegisters +
                                      (SIZE_T)Offset);
        }
    }
    return NULL;
}

static BOOLEAN NtasiLineIsValid(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    uint32_t Die;
    uint32_t Irq;

    return ntasi_aic_native_decode_irq(&Context->Layout, FlatIrq, &Die, &Irq) ==
           NTASI_AIC_NATIVE_OK;
}

static BOOLEAN
NtasiProcessorIsPresent(PNTASI_AIC_CONTEXT Context, ULONG ProcessorNumber)
{
    ULONG Present;

    if (ProcessorNumber >= NTASI_AIC_MAX_CPUS) {
        return FALSE;
    }
    Present = (ULONG)Context->ProcessorPresent;
    return (Present & (UINT32_C(1) << ProcessorNumber)) != 0;
}

static BOOLEAN NtasiLineIsEnabled(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    LONG LocalMask;
    ULONG Cpu;
    ULONG Word;
    ULONG Bit;

    switch (FlatIrq) {
    case NTASI_AIC_LINE_TIMER_PHYS: LocalMask = 1 << 0; break;
    case NTASI_AIC_LINE_TIMER_VIRT: LocalMask = 1 << 1; break;
    case NTASI_AIC_LINE_TIMER_SEC: LocalMask = 1 << 2; break;
    case NTASI_AIC_LINE_TIMER_HYP: LocalMask = 1 << 3; break;
    case NTASI_AIC_LINE_CPU_PMU_E: LocalMask = 1 << 4; break;
    case NTASI_AIC_LINE_CPU_PMU: LocalMask = 1 << 5; break;
    case NTASI_AIC_LINE_FAST_IPI: LocalMask = 1 << 6; break;
    default: LocalMask = 0; break;
    }
    if (LocalMask != 0) {
        Cpu = NtasiCurrentProcessor(Context);
        return Cpu < NTASI_AIC_MAX_CPUS &&
               (Context->LocalEnabled[Cpu] & LocalMask) != 0;
    }
    if (!NtasiLineIsValid(Context, FlatIrq)) {
        return FALSE;
    }
    Word = FlatIrq >> 5;
    Bit = UINT32_C(1) << (FlatIrq & 31);
    return (((ULONG)Context->Enabled[Word]) & Bit) != 0;
}

/* Fast path for registry entries, which are already validated hardware pins. */
static BOOLEAN
NtasiHardwareLineIsEnabled(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    ULONG Word;
    ULONG Bit;

    if (Context == NULL || FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return FALSE;
    }
    Word = FlatIrq >> 5;
    Bit = UINT32_C(1) << (FlatIrq & 31);
    return (((ULONG)Context->Enabled[Word]) & Bit) != 0;
}

static VOID
NtasiRememberLineState(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq,
                       BOOLEAN Enabled)
{
    LONG Bit;
    ULONG Cpu;
    ULONG Word;

    switch (FlatIrq) {
    case NTASI_AIC_LINE_TIMER_PHYS: Bit = 1 << 0; break;
    case NTASI_AIC_LINE_TIMER_VIRT: Bit = 1 << 1; break;
    case NTASI_AIC_LINE_TIMER_SEC: Bit = 1 << 2; break;
    case NTASI_AIC_LINE_TIMER_HYP: Bit = 1 << 3; break;
    case NTASI_AIC_LINE_CPU_PMU_E: Bit = 1 << 4; break;
    case NTASI_AIC_LINE_CPU_PMU: Bit = 1 << 5; break;
    case NTASI_AIC_LINE_FAST_IPI: Bit = 1 << 6; break;
    default: Bit = 0; break;
    }
    if (Bit != 0) {
        Cpu = NtasiCurrentProcessor(Context);
        if (Cpu >= NTASI_AIC_MAX_CPUS) {
            return;
        }
        if (Enabled) {
            InterlockedOr(&Context->LocalEnabled[Cpu], Bit);
        } else {
            InterlockedAnd(&Context->LocalEnabled[Cpu], ~Bit);
        }
        return;
    }
    if (!NtasiLineIsValid(Context, FlatIrq)) {
        return;
    }
    Word = FlatIrq >> 5;
    Bit = (LONG)(UINT32_C(1) << (FlatIrq & 31));

    if (Enabled) {
        InterlockedOr(&Context->Enabled[Word], Bit);
    } else {
        InterlockedAnd(&Context->Enabled[Word], ~Bit);
    }
}

static BOOLEAN NtasiLineIsProcessorLocal(ULONG FlatIrq)
{
    return (FlatIrq >= NTASI_AIC_LINE_TIMER_PHYS &&
            FlatIrq <= NTASI_AIC_LINE_CPU_PMU);
}

/*
 * Admissible-delivery bookkeeping and the cross-processor forwarding queue.
 *
 * These deliberately live outside NTASI_AIC_CONTEXT.  The context is the
 * registered controller's InternalData, its size is published to Windows as
 * InternalDataSize, and a long list of live-debug offsets (LocalEnabled
 * +0x584, CurrentPriority +0x684, Enabled +0x704, LinePriority +0x1704,
 * TargetCpu +0x9704) is validated against real hardware captures.  Keeping the
 * new state in file-scope statics leaves that ABI and every one of those
 * offsets byte-identical.
 *
 * gNtasiLineTargetMask[irq] is the set of processors Windows may dispatch the
 * line on, as reported through SetLineState's ProcessorTarget.  Zero means "no
 * rule recorded", which forwarding treats as unrestricted.
 */
static volatile LONG gNtasiLineTargetMask[NTASI_AIC_MAX_FLAT_IRQS];

/*
 * SetPriority is one of the hottest controller callbacks.  Walking all 1961
 * T6020 inputs (or even a rotating 128-input window) on every IRQL transition
 * is both unnecessary and observably expensive.  Keep a monotonic list of
 * lines Windows has actually connected instead.  A line is inserted once;
 * later disable/enable cycles reuse the same slot and disabled entries are
 * skipped by the caller.
 *
 * The encoded line is FlatIrq + 1 so zero remains the unpublished value.  The
 * count may become visible before the slot, which is harmless: SetLineState
 * has not published Enabled[] yet and a concurrent SetPriority simply skips
 * the zero slot.  SetLineState then samples the already-published CPU
 * priorities before programming the source.
 */
static volatile LONG gNtasiConnectedLineSeen[NTASI_AIC_BITMAP_WORDS];
static volatile LONG gNtasiConnectedLines[NTASI_AIC_MAX_FLAT_IRQS];
static volatile LONG gNtasiConnectedLineCount;
/*
 * Windows owns the carrier standard-line state array even after the native
 * handoff. A late PnP connection can publish a state in that cache without
 * replaying SetLineState through the replaced controller callback. Keep the
 * validated array bounds so the native callbacks can reconcile the small
 * CSRT alias set before an asserted high AIC line remains masked forever.
 */
static volatile INTERRUPT_LINE_STATE *gNtasiCarrierStandardStates;

/*
 * Physical AIC lines that Windows enabled through OUR controller.
 *
 * An aliased line can be programmed either way: through the carrier's
 * SetLineState (the usual route for a CSRT alias, which is what
 * NtasiRefreshCachedCarrierAliasStates exists to reconcile) or, once we own
 * the controller, through AppleAicSetLineState.  The carrier cache is only
 * authoritative for the first kind.  For the second it holds whatever it held
 * before the handoff -- which for MTP's GSIV 995 is "disabled" -- and the
 * refresh then "reconciles" a live line back to disabled on the very next
 * accept, masking it for the rest of the boot with no SetLineState call to
 * show for it.  Measured on J813: 16 unmasks, then Enabled=FALSE with claim
 * and priority-mask bits both clear.
 */
static volatile LONG gNtasiNativeEnabledLine[NTASI_AIC_BITMAP_WORDS];

/*
 * Admission call trace for one line.
 *
 * The J813 MTP line ends every boot enabled, unclaimed, not priority-parked
 * and still masked -- a state NtasiProgramLineAdmission cannot produce, since
 * those inputs give ShouldSignal = TRUE and an unmask.  Three fixes were built
 * on the inference that admission ran and decided to mask; each was wrong.
 * Count the calls instead, and record the decision inputs of the last one, so
 * "admission never ran again" stops being an inference.
 */
#define NTASI_ADMISSION_WATCH_LINE 1277u
static volatile LONG gNtasiEoiEntries;            /* every EOI, any token */
static volatile LONG gNtasiEoiWatchedCompletions; /* watched line completed */
static volatile LONG gNtasiAcceptWatched;         /* watched line accepted */
static volatile LONG gNtasiAdmissionCalls;        /* for the watched line */
static volatile LONG gNtasiAdmissionWrites;       /* of those, that wrote */
static volatile ULONG gNtasiAdmissionLastTerms;   /* see the packing below */
static volatile ULONG gNtasiAdmissionLastCpu;
static ULONG gNtasiCarrierStandardStateCount;

/*
 * EVENT reads auto-mask hardware sources.  These bitmaps distinguish that
 * hardware-owned active mask from a mask deliberately applied because no CPU
 * in the Windows affinity set can currently accept the line.  SetPriority may
 * remove only the latter; it must never reopen a source whose Windows ISR has
 * not reached EOI yet.
 */
static volatile LONG gNtasiHardwareLineActive[NTASI_AIC_BITMAP_WORDS];
static volatile LONG gNtasiPriorityMasked[NTASI_AIC_BITMAP_WORDS];
/*
 * HCR.VI is masked only by PSTATE.I, not by Windows' controller-priority
 * threshold.  This per-CPU bit owns the rare interval after EVENT(3) was read
 * at a blocked IRQL and before m1n1 reposts that same timer generation.
 */
static volatile LONG gNtasiTimerBridgeDeferred[NTASI_AIC_MAX_CPUS];

static VOID NtasiResetLineAdmissionState(VOID)
{
    RtlZeroMemory((PVOID)gNtasiLineTargetMask,
                  sizeof(gNtasiLineTargetMask));
    RtlZeroMemory((PVOID)gNtasiConnectedLineSeen,
                  sizeof(gNtasiConnectedLineSeen));
    RtlZeroMemory((PVOID)gNtasiConnectedLines,
                  sizeof(gNtasiConnectedLines));
    InterlockedExchange(&gNtasiConnectedLineCount, 0);
    gNtasiCarrierStandardStates = NULL;
    gNtasiCarrierStandardStateCount = 0;
    RtlZeroMemory((PVOID)gNtasiHardwareLineActive,
                  sizeof(gNtasiHardwareLineActive));
    RtlZeroMemory((PVOID)gNtasiPriorityMasked,
                  sizeof(gNtasiPriorityMasked));
    RtlZeroMemory((PVOID)gNtasiTimerBridgeDeferred,
                  sizeof(gNtasiTimerBridgeDeferred));
}

static VOID NtasiTrackConnectedLine(ULONG FlatIrq)
{
    ULONG Word;
    LONG Bit;
    LONG Slot;

    if (FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return;
    }
    Word = FlatIrq >> 5;
    Bit = (LONG)(UINT32_C(1) << (FlatIrq & 31));
    if ((InterlockedOr(&gNtasiConnectedLineSeen[Word], Bit) & Bit) != 0) {
        return;
    }
    Slot = InterlockedIncrement(&gNtasiConnectedLineCount) - 1;
    if (Slot < 0 || Slot >= (LONG)NTASI_AIC_MAX_FLAT_IRQS) {
        return;
    }
    KeMemoryBarrier();
    InterlockedExchange(&gNtasiConnectedLines[Slot], (LONG)FlatIrq + 1);
}

static BOOLEAN
NtasiAtomicLineBitIsSet(volatile LONG *Bitmap, ULONG FlatIrq)
{
    ULONG Word;
    LONG Bit;

    if (Bitmap == NULL || FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return FALSE;
    }
    Word = FlatIrq >> 5;
    Bit = (LONG)(UINT32_C(1) << (FlatIrq & 31));
    return (Bitmap[Word] & Bit) != 0;
}

static BOOLEAN
NtasiAtomicLineBitSet(volatile LONG *Bitmap, ULONG FlatIrq, BOOLEAN Set)
{
    ULONG Word;
    LONG Bit;
    LONG Previous;

    if (Bitmap == NULL || FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return FALSE;
    }
    Word = FlatIrq >> 5;
    Bit = (LONG)(UINT32_C(1) << (FlatIrq & 31));
    Previous = Set ? InterlockedOr(&Bitmap[Word], Bit)
                   : InterlockedAnd(&Bitmap[Word], ~Bit);
    return (Previous & Bit) != 0;
}

static BOOLEAN NtasiClaimHardwareLine(ULONG FlatIrq)
{
    return !NtasiAtomicLineBitSet(gNtasiHardwareLineActive, FlatIrq, TRUE);
}

static BOOLEAN NtasiReleaseHardwareLine(ULONG FlatIrq)
{
    return NtasiAtomicLineBitSet(gNtasiHardwareLineActive, FlatIrq, FALSE);
}

#define NTASI_AIC_FORWARD_SLOT_FREE  0
#define NTASI_AIC_FORWARD_SLOT_CLAIM 1
#define NTASI_AIC_FORWARD_SLOT_READY 2
#define NTASI_AIC_FORWARD_CONTROL_STATE_MASK UINT64_C(0x3)
#define NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK UINT64_C(0x3fffffff)

typedef struct _NTASI_AIC_FORWARD_SLOT {
    /* State and generation share one atomic word to close slot ABA races. */
    volatile LONGLONG Control;
    volatile ULONG RawEvent;
    volatile ULONG FlatIrq;
} NTASI_AIC_FORWARD_SLOT;

/*
 * Multi-producer (any accepting CPU) / single-consumer (the target CPU) set of
 * bounded slots. Entries are independent hardware lines, so slot order is not
 * a correctness property. Producers claim each slot directly with a
 * generation-qualified CAS. This avoids a target-wide producer lock and makes
 * contention local to one slot; a losing producer immediately tries the next
 * slot. The global hardware-line-active bitmap is the single-owner authority:
 * every initial push follows NtasiClaimHardwareLine, and a re-forward keeps
 * that claim until the one final EOI or explicit drop. Consequently a second
 * live queue entry for the same acknowledged token cannot be produced here.
 *
 * Exhausting the bounded scan is deliberately fail-open: the caller retains
 * the acknowledged event and may try another target or reopen the source. An
 * interrupt path never waits for a producer or consumer.
 */
static NTASI_AIC_FORWARD_SLOT
    gNtasiForward[NTASI_AIC_MAX_CPUS][NTASI_AIC_FORWARD_DEPTH];
static volatile LONG gNtasiForwardReady[NTASI_AIC_MAX_CPUS];
static volatile LONG gNtasiForwardSent;
static volatile LONG gNtasiForwardDispatched;
static volatile LONG gNtasiForwardDropped;

static ULONGLONG
NtasiForwardControlValue(ULONG Generation, ULONG State)
{
    return (((ULONGLONG)Generation &
             NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK)
            << 2) |
           (ULONGLONG)State;
}

static ULONG NtasiForwardControlState(ULONGLONG Control)
{
    return (ULONG)(Control & NTASI_AIC_FORWARD_CONTROL_STATE_MASK);
}

static ULONG NtasiForwardControlGeneration(ULONGLONG Control)
{
    return (ULONG)((Control >> 2) &
                   NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK);
}

static ULONGLONG NtasiForwardControlLoad(
    NTASI_AIC_FORWARD_SLOT *Entry)
{
    return (ULONGLONG)InterlockedCompareExchange64(&Entry->Control, 0, 0);
}

static BOOLEAN
NtasiPushForwardedLine(ULONG TargetCpu, ULONG RawEvent, ULONG FlatIrq,
                       PULONG SlotIndex, PULONG Generation)
{
    NTASI_AIC_FORWARD_SLOT *Entry;
    ULONGLONG Control;
    ULONGLONG Expected;
    ULONG NextGeneration;
    ULONG Slot;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS || RawEvent == 0 ||
        SlotIndex == NULL || Generation == NULL) {
        return FALSE;
    }
    for (Slot = 0; Slot < NTASI_AIC_FORWARD_DEPTH; ++Slot) {
        Entry = &gNtasiForward[TargetCpu][Slot];
        Control = NtasiForwardControlLoad(Entry);
        if (NtasiForwardControlState(Control) !=
            NTASI_AIC_FORWARD_SLOT_FREE) {
            continue;
        }
        NextGeneration = (NtasiForwardControlGeneration(Control) + 1u) &
                         (ULONG)NTASI_AIC_FORWARD_CONTROL_GENERATION_MASK;
        if (NextGeneration == 0) {
            NextGeneration = 1;
        }
        Expected = NtasiForwardControlValue(
            NtasiForwardControlGeneration(Control),
            NTASI_AIC_FORWARD_SLOT_FREE);
        if ((ULONGLONG)InterlockedCompareExchange64(
                &Entry->Control,
                (LONGLONG)NtasiForwardControlValue(
                    NextGeneration, NTASI_AIC_FORWARD_SLOT_CLAIM),
                (LONGLONG)Expected) != Expected) {
            continue;
        }

        Entry->RawEvent = RawEvent;
        Entry->FlatIrq = FlatIrq;
        KeMemoryBarrier();
        /* Keep ready conservative while CLAIM is becoming READY.  A wake is
         * issued only after this function returns, and Accept rechecks the
         * count before retiring any racing transport generation. */
        InterlockedIncrement(&gNtasiForwardReady[TargetCpu]);
        KeMemoryBarrier();
        InterlockedExchange64(
            &Entry->Control,
            (LONGLONG)NtasiForwardControlValue(
                NextGeneration, NTASI_AIC_FORWARD_SLOT_READY));
        *SlotIndex = Slot;
        *Generation = NextGeneration;
        return TRUE;
    }
    return FALSE;
}

/*
 * Take a published entry back after a failed wake.  Returns FALSE when the
 * target has already claimed it, in which case that processor owns the token
 * and the producer must not dispatch the same event again.
 */
static BOOLEAN NtasiReclaimForwardedLine(ULONG TargetCpu, ULONG SlotIndex,
                                         ULONG RawEvent, ULONG Generation)
{
    NTASI_AIC_FORWARD_SLOT *Entry;
    ULONGLONG Expected;
    ULONGLONG Control;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
        SlotIndex >= NTASI_AIC_FORWARD_DEPTH || RawEvent == 0 ||
        Generation == 0) {
        return FALSE;
    }
    Entry = &gNtasiForward[TargetCpu][SlotIndex];
    Control = NtasiForwardControlLoad(Entry);
    Expected = NtasiForwardControlValue(
        Generation, NTASI_AIC_FORWARD_SLOT_READY);
    if (Control != Expected || Entry->RawEvent != RawEvent) {
        return FALSE;
    }
    /* The generation in Control prevents a stale reclaim from stealing a
     * newly reused slot even if the slot passed READY -> FREE -> READY. */
    if ((ULONGLONG)InterlockedCompareExchange64(
            &Entry->Control,
            (LONGLONG)NtasiForwardControlValue(
                Generation, NTASI_AIC_FORWARD_SLOT_FREE),
            (LONGLONG)Expected) != Expected) {
        return FALSE;
    }
    InterlockedDecrement(&gNtasiForwardReady[TargetCpu]);
    return TRUE;
}

static BOOLEAN
NtasiPopForwardedLine(ULONG Cpu, PULONG RawEvent, PULONG FlatIrq,
                      PULONG Generation)
{
    ULONGLONG Control;
    ULONGLONG Expected;
    ULONG EntryGeneration;
    ULONG Slot;

    if (Cpu >= NTASI_AIC_MAX_CPUS || RawEvent == NULL || FlatIrq == NULL) {
        return FALSE;
    }
    for (Slot = 0; Slot < NTASI_AIC_FORWARD_DEPTH; ++Slot) {
        NTASI_AIC_FORWARD_SLOT *Entry = &gNtasiForward[Cpu][Slot];

        Control = NtasiForwardControlLoad(Entry);
        if (NtasiForwardControlState(Control) !=
            NTASI_AIC_FORWARD_SLOT_READY) {
            continue;
        }
        EntryGeneration = NtasiForwardControlGeneration(Control);
        Expected = NtasiForwardControlValue(
            EntryGeneration, NTASI_AIC_FORWARD_SLOT_READY);
        if ((ULONGLONG)InterlockedCompareExchange64(
                &Entry->Control,
                (LONGLONG)NtasiForwardControlValue(
                    EntryGeneration, NTASI_AIC_FORWARD_SLOT_CLAIM),
                (LONGLONG)Expected) != Expected) {
            continue;
        }
        KeMemoryBarrier();
        *RawEvent = Entry->RawEvent;
        *FlatIrq = Entry->FlatIrq;
        if (Generation != NULL) {
            *Generation = EntryGeneration;
        }
        KeMemoryBarrier();
        InterlockedExchange64(
            &Entry->Control,
            (LONGLONG)NtasiForwardControlValue(
                EntryGeneration, NTASI_AIC_FORWARD_SLOT_FREE));
        InterlockedDecrement(&gNtasiForwardReady[Cpu]);
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN NtasiForwardQueueHasWork(ULONG Cpu)
{
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        return FALSE;
    }
    return InterlockedCompareExchange(&gNtasiForwardReady[Cpu], 0, 0) > 0;
}

/*
 * A synthetic Fast-IPI EVENT is one wake opportunity for every kind of
 * software-owned work below.  Accept may spend that opportunity dispatching
 * a forwarded hardware line instead of a Windows IPI class.  Once the
 * transport token is committed, no level remains in m1n1 to wake this CPU:
 * explicitly create a new edge for any work that is still published.
 *
 * Keep the test and the ring adjacent.  A producer racing after the test
 * publishes its work before issuing its own Fast-IPI edge; a producer racing
 * before the test is covered by this edge.  Redundant edges are intentional
 * and are coalesced by the class/forward bitmaps, never by skipping the wake.
 */
static VOID
NtasiRearmPendingWork(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    KeMemoryBarrier();
    if (InterlockedCompareExchange(&Context->PendingIpiMask[Cpu], 0, 0) != 0 ||
        InterlockedCompareExchange(
            &Context->PendingLocalRequestMask[Cpu], 0, 0) != 0 ||
        NtasiForwardQueueHasWork(Cpu)) {
        (VOID)NtasiRingFastIpi(Context, Cpu);
    }
}

static VOID NtasiResetForwardingState(VOID)
{
    RtlZeroMemory(gNtasiForward, sizeof(gNtasiForward));
    RtlZeroMemory((PVOID)gNtasiForwardReady, sizeof(gNtasiForwardReady));
}

static BOOLEAN
NtasiTimerBridgeIsDeliverable(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    ULONG Priority;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS ||
        !NtasiLineIsEnabled(Context, NTASI_GIC_GTDT_VIRTUAL_LINE)) {
        return FALSE;
    }
    Priority = Context->LinePriority[NTASI_GIC_GTDT_VIRTUAL_LINE];
    /* Preserve the existing fail-open rule until Windows publishes a usable
     * priority for the cached GTDT line. */
    return Priority == 0 ||
           Priority > (ULONG)Context->CurrentPriority[Cpu];
}

static ULONGLONG NtasiTimerReflectCall(ULONGLONG Command)
{
    register ULONGLONG X0 __asm("x0") = NTASI_TIMER_REFLECT_CALL_MAGIC;
    register ULONGLONG X1 __asm("x1") = Command;

    /* Leaf SMC: x18/KPCR is neither an operand nor a clobber. */
    __asm__ __volatile__("smc #0"
                         : "+r"(X0), "+r"(X1)
                         :
                         : "memory");
    return X0;
}

static VOID
NtasiTryRepostTimerBridge(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    ULONGLONG Result;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS ||
        InterlockedCompareExchange(
            &gNtasiTimerBridgeDeferred[Cpu], 0, 0) == 0 ||
        !NtasiTimerBridgeIsDeliverable(Context, Cpu)) {
        return;
    }

    KeMemoryBarrier();
    Result = NtasiTimerReflectCall(NTASI_TIMER_REFLECT_CALL_REPOST_V);
    if (Result == NTASI_TIMER_REFLECT_REPOST_STALE ||
        Result == NTASI_TIMER_REFLECT_REPOSTED ||
        Result == NTASI_TIMER_REFLECT_REPOST_ALREADY_UNREAD) {
        /* STALE means a timer write already completed the generation;
         * ALREADY_UNREAD means a racing owner performed this same repost. */
        InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 0);
    }
}

/*
 * Fast-IPI transport ownership is separate from the Windows IPI class mask.
 * m1n1 puts a seven-bit generation (and the carrier-origin bit) in the AIC2
 * EVENT die field. Keep that exact raw token until the matching EOI. This
 * prevents a processor-local timer/PMU EOI, or a stale/replayed IPI token,
 * from acknowledging a different transport generation.
 */
#define NTASI_AIC_IPI_TRANSPORT_NONE      0
#define NTASI_AIC_IPI_TRANSPORT_INFLIGHT  1
#define NTASI_AIC_IPI_TRANSPORT_COMMITTING 3
#define NTASI_AIC_IPI_TRANSPORT_STATE_MASK UINT64_C(0x3)

/* One atomic word publishes the exact raw token and its ownership state. */
static volatile LONGLONG gNtasiIpiTransportControl[NTASI_AIC_MAX_CPUS];

static ULONGLONG NtasiIpiTransportControlValue(ULONG RawEvent, ULONG State)
{
    return ((ULONGLONG)RawEvent << 32) | (ULONGLONG)State;
}

static ULONGLONG NtasiIpiTransportControlLoad(ULONG Cpu)
{
    return (ULONGLONG)InterlockedCompareExchange64(
        &gNtasiIpiTransportControl[Cpu], 0, 0);
}

static ULONG NtasiIpiTransportControlState(ULONGLONG Control)
{
    return (ULONG)(Control & NTASI_AIC_IPI_TRANSPORT_STATE_MASK);
}

static ULONG NtasiIpiTransportControlRaw(ULONGLONG Control)
{
    return (ULONG)(Control >> 32);
}

static VOID NtasiResetIpiTransportState(VOID)
{
    RtlZeroMemory((PVOID)gNtasiIpiTransportControl,
                  sizeof(gNtasiIpiTransportControl));
}

static BOOLEAN
NtasiHasActiveFastIpiToken(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                           LONG Depth, ULONG RawEvent)
{
    LONG Index;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS || Depth <= 0 ||
        Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH ||
        ((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_IPI) {
        return FALSE;
    }
    for (Index = 0; Index < Depth; ++Index) {
        struct ntasi_aic_native_active_event *Active =
            &Context->Active[Cpu][Index];

        if (Active->valid && Active->raw_event == RawEvent &&
            ((Active->raw_event >> 16) & UINT32_C(0xff)) ==
                NTASI_AIC_EVENT_TYPE_IPI) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN NtasiBeginFastIpiTransport(ULONG Cpu, ULONG RawEvent)
{
    ULONGLONG Control;
    ULONGLONG Expected;
    ULONG State;

    if (Cpu >= NTASI_AIC_MAX_CPUS ||
        ((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_IPI) {
        return FALSE;
    }
    Control = NtasiIpiTransportControlLoad(Cpu);
    State = NtasiIpiTransportControlState(Control);
    if (State == NTASI_AIC_IPI_TRANSPORT_NONE) {
        Expected = 0;
        if ((ULONGLONG)InterlockedCompareExchange64(
                &gNtasiIpiTransportControl[Cpu],
                (LONGLONG)NtasiIpiTransportControlValue(
                    RawEvent, NTASI_AIC_IPI_TRANSPORT_INFLIGHT),
                (LONGLONG)Expected) == Expected) {
            return TRUE;
        }
        Control = NtasiIpiTransportControlLoad(Cpu);
        State = NtasiIpiTransportControlState(Control);
    }
    if (State != NTASI_AIC_IPI_TRANSPORT_INFLIGHT &&
        State != NTASI_AIC_IPI_TRANSPORT_COMMITTING) {
        return FALSE;
    }
    return NtasiIpiTransportControlRaw(Control) == RawEvent;
}

static BOOLEAN NtasiOwnsFastIpiTransport(ULONG Cpu, ULONG RawEvent)
{
    ULONGLONG Control;
    ULONG State;

    if (Cpu >= NTASI_AIC_MAX_CPUS ||
        ((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_IPI) {
        return FALSE;
    }
    Control = NtasiIpiTransportControlLoad(Cpu);
    State = NtasiIpiTransportControlState(Control);
    return NtasiIpiTransportControlRaw(Control) == RawEvent &&
           (State == NTASI_AIC_IPI_TRANSPORT_INFLIGHT ||
            State == NTASI_AIC_IPI_TRANSPORT_COMMITTING);
}

static BOOLEAN NtasiCommitFastIpiTransport(ULONG Cpu, ULONG RawEvent)
{
    ULONGLONG Control;
    ULONGLONG Expected;
    ULONG State;

    if (Cpu >= NTASI_AIC_MAX_CPUS ||
        ((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_IPI) {
        return FALSE;
    }
    Control = NtasiIpiTransportControlLoad(Cpu);
    State = NtasiIpiTransportControlState(Control);
    if (NtasiIpiTransportControlRaw(Control) != RawEvent) {
        return FALSE;
    }
    if (State == NTASI_AIC_IPI_TRANSPORT_COMMITTING) {
        /* Another owner is already performing the one physical acknowledge. */
        return TRUE;
    }
    if (State != NTASI_AIC_IPI_TRANSPORT_INFLIGHT) {
        return FALSE;
    }
    Expected = Control;
    if ((ULONGLONG)InterlockedCompareExchange64(
            &gNtasiIpiTransportControl[Cpu],
            (LONGLONG)NtasiIpiTransportControlValue(
                RawEvent, NTASI_AIC_IPI_TRANSPORT_COMMITTING),
            (LONGLONG)Expected) != Expected) {
        return NtasiCommitFastIpiTransport(Cpu, RawEvent);
    }
    if (!NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 1, 1),
                        NTASI_AIC_IPI_PENDING);
        _InstructionSynchronizationBarrier();
    }
    Expected = NtasiIpiTransportControlValue(
        RawEvent, NTASI_AIC_IPI_TRANSPORT_COMMITTING);
    return (ULONGLONG)InterlockedCompareExchange64(
               &gNtasiIpiTransportControl[Cpu],
               0,
               (LONGLONG)Expected) == Expected;
}

static BOOLEAN NtasiFinishFastIpiTransport(ULONG Cpu, ULONG RawEvent)
{
    ULONGLONG Control;
    ULONG State;

    if (Cpu >= NTASI_AIC_MAX_CPUS ||
        ((RawEvent >> 16) & UINT32_C(0xff)) !=
            NTASI_AIC_EVENT_TYPE_IPI) {
        return FALSE;
    }
    Control = NtasiIpiTransportControlLoad(Cpu);
    State = NtasiIpiTransportControlState(Control);
    if (NtasiIpiTransportControlRaw(Control) != RawEvent) {
        return FALSE;
    }
    if (State == NTASI_AIC_IPI_TRANSPORT_INFLIGHT) {
        return NtasiCommitFastIpiTransport(Cpu, RawEvent);
    }
    if (State == NTASI_AIC_IPI_TRANSPORT_COMMITTING) {
        /* The committing owner will publish NONE after its write. */
        return TRUE;
    }
    return FALSE;
}

/*
 * MSI-path observability.
 *
 * Every other question about this platform's MSI story can be answered from
 * outside the guest -- the registered line record, the endpoint's capability
 * words, the APCIE decoder and the AIC mask bank are all readable over the
 * hypervisor.  Two things are not: whether Windows ever called SetLineState on
 * a line inside the V2m bank, and whether an EVENT ever decoded to one.  Those
 * are the difference between "Windows never allocated a message interrupt" and
 * "it allocated one that never arrives", so record them where they happen.
 *
 * These are plain counters in .data, readable without symbols through the
 * module's .map exactly like gNtasiProgress/gNtasiTrace.  gNtasiMsiEnabledMask
 * has bit i set for AIC line NTASI_AIC2_T6020_MSI_FIRST + i, so a single word
 * shows which of the 32 vectors Windows has connected.
 */
static volatile ULONG gNtasiMsiBankActive;
static volatile ULONG gNtasiMsiSetLineStateCount;
static volatile ULONG gNtasiMsiSetLineStateLastLine;
static volatile ULONG gNtasiMsiSetLineStateLastEnabled;
static volatile ULONG gNtasiMsiSetLineStateLastTargetMask;
static volatile LONG gNtasiMsiEnabledMask;
static volatile LONG gNtasiMsiEventCount;
static volatile ULONG gNtasiMsiEventLastLine;
static volatile LONG gNtasiMsiEventCpuMask;

/*
 * Silent transaction diagnostics for the native AIC callback pair.  The
 * accept/EOI path is an interrupt hot path, so these are scalar counters and
 * last-value slots only: no UART, debugger break, or other blocking action.
 * Keep them outside NTASI_AIC_CONTEXT so established live-debug offsets stay
 * unchanged.
 */
static volatile LONG gNtasiAicAcceptCount;
static volatile LONG gNtasiAicAcceptHardwareCount;
static volatile LONG gNtasiAicAcceptTimerCount;
static volatile LONG gNtasiAicAcceptIpiCount;
static volatile LONG gNtasiAicAcceptSpuriousCount;
static volatile LONG gNtasiAicAcceptFatalCount;
static volatile LONG gNtasiAicBridgeCount;
static volatile LONG gNtasiAicTimerEoiCount;
static volatile LONG gNtasiAicHardwareEoiCount;
static volatile LONG gNtasiAicIpiEoiCount;
static volatile LONG gNtasiAicIpiReplayCount;
static volatile LONG gNtasiAicEoiCount;
static volatile LONG gNtasiAicEoiSuccessCount;
static volatile LONG gNtasiAicEoiNoDepthCount;
static volatile LONG gNtasiAicEoiMismatchCount;
static volatile LONG gNtasiAicEoiOutOfOrderCount;
static volatile LONG gNtasiAicEoiCompleteErrorCount;
static volatile ULONG gNtasiAicAcceptLastCpu;
static volatile ULONG gNtasiAicAcceptLastDepth;
static volatile ULONG gNtasiAicAcceptLastRaw;
static volatile ULONG gNtasiAicAcceptLastLine;
static volatile ULONG gNtasiAicAcceptLastResult;
static volatile ULONG gNtasiAicEoiLastCpu;
static volatile ULONG gNtasiAicEoiLastDepth;
static volatile ULONG gNtasiAicEoiLastRaw;
static volatile ULONG gNtasiAicEoiLastExpectedRaw;
static volatile ULONG gNtasiAicEoiLastMatchIndex;

#ifndef NTASI_AIC_DIAGNOSTICS
#define NTASI_AIC_DIAGNOSTICS 0
#endif

#if NTASI_AIC_DIAGNOSTICS
#define NTASI_AIC_DIAG_INC(Value) InterlockedIncrement(&(Value))
#define NTASI_AIC_DIAG_SET(Target, Value) ((Target) = (Value))
#else
#define NTASI_AIC_DIAG_INC(Value) ((VOID)0)
#define NTASI_AIC_DIAG_SET(Target, Value) ((VOID)0)
#endif

/*
 * True only on the profile that actually owns a V2m bank.  Recording the range
 * unconditionally would misreport ordinary high lines on J316s/QEMU, where
 * [1672,1704) is nothing special.
 */
static BOOLEAN NtasiMsiBankLine(ULONG FlatIrq)
{
    return gNtasiMsiBankActive != 0 &&
           ntasi_aic2_t6020_msi_contains(FlatIrq) != 0;
}

/*
 * Line-state admission, and the 0xA0 INTERNAL_POWER_ERROR it used to cause.
 *
 * ==========================================================================
 * WHAT HAPPENED
 * ==========================================================================
 * AppleAicSetLineState used to open with an unconditional gate:
 *
 *     if (!((TriggerMode == LevelSensitive && Polarity == InterruptActiveHigh) ||
 *           (TriggerMode == Latched       && Polarity == InterruptActiveHigh)))
 *         return STATUS_NOT_SUPPORTED;
 *
 * STATUS_NOT_SUPPORTED is 0xC00000BB, and on 2026-08-01 a
 * `pnputil /restart-device` produced, read from the target's own
 * KiBugCheckData:
 *
 *     INTERNAL_POWER_ERROR (0xA0)  Arg2 0x102  Arg4 0xffffffffc00000bb
 *
 * That is the interrupt-steering family.  Decoded byte-for-byte out of the
 * pinned 26200.8037 ntoskrnl.exe in this repo
 * (build/m2-pro-readiness/crash-0x109-20260727/ntoskrnl.exe, sha256
 * e149ebcd...48a74e, ImageBase 0xfffff8002f200000):
 *
 *   KiIntSteerSetDestination, RVA 0x294808:
 *     0x294824  ldr  w8, [x19, #0x80]     ; the steering mode
 *     0x29482c  tst  w8, #0xfffffffd      ; after sub #1: passes iff mode 1 or 3
 *     0x294830  b.ne 0x294870             ; -> hardcoded 0xC00000BB, no HAL call
 *     0x294848  ldr  x8, [.., #0x968]     ; HalPrivateDispatchTable + 0x2d8
 *     0x294858  blr  x15                  ; = HalpInterruptSetDestination
 *     0x29485c  tbnz w0, #31, 0x294874    ; negative NTSTATUS -> fatal
 *     0x294870  ldr  w0, =0xC00000BB      ; literal at RVA 0x2948b0
 *     0x294884  mov  x2, #0x102           ; Arg2
 *     0x294888  mov  x1, #0x4001          ; Arg1  (exactly 4 such sites image-wide)
 *     0x29488c  bl   KeBugCheckEx
 *
 *   HalpInterruptSetDestination itself is statically bound: the .data
 *   initialiser of HalPrivateDispatchTable at RVA 0xc00968 holds
 *   0xfffff8002f4089b0, i.e. RVA 0x2089b0.  Its own two early-out failures
 *   return the literal at RVA 0x208b28, which is 0xC000000D
 *   (STATUS_INVALID_PARAMETER) -- NOT 0xC00000BB.  Its success path takes the
 *   HAL interrupt lock and calls the worker at RVA 0x47e208, which rebuilds a
 *   0x38-byte record (== sizeof(INTERRUPT_LINE_STATE), asserted in our header)
 *   from the controller's cached per-line state array and dispatches it back
 *   through the registered controller's FunctionTable.SetLineState.
 *
 * So a destination change lands in THIS function, carrying a state the HAL
 * reconstructed rather than the one ACPI originally described, and the gate
 * above answered STATUS_NOT_SUPPORTED for anything that was not literally
 * (Level|Latched, ActiveHigh).  KiIntSteerSetDestination treats any negative
 * NTSTATUS from that call as unrecoverable.  A driver cannot decline.
 *
 * ==========================================================================
 * WHY THE OLD GATE PROTECTED NOTHING
 * ==========================================================================
 * Grep this file: TriggerMode and Polarity are read in exactly two places --
 * a QEMU trace bit, and the gate itself.  Neither is ever programmed into an
 * AIC register, because AICv2 has none to program.  Every AIC line is
 * level-sensitive and active-high by construction; Linux's irq-apple-aic.c
 * gives aic2_chip no .irq_set_type at all, and drivers/AppleAic/aic_native.[ch]
 * has no trigger or polarity concept anywhere.  Refusing a state we would have
 * programmed identically bought no safety and cost the machine.
 *
 * ==========================================================================
 * WHAT THIS ADMITS, AND WHAT IT STILL REFUSES
 * ==========================================================================
 * Strictly a superset of the old rule -- every state accepted before is
 * accepted now and programmed byte-identically, so an ordinary boot is
 * unchanged:
 *
 *   * A DISABLE (Flags & ENABLED clear) is always expressible.  It programs
 *     MASK_SET and nothing else; there is no polarity in a mask write, and
 *     refusing to turn a line off can only strand it.
 *   * InterruptPolarityUnknown (0) is admitted as ActiveHigh.  It is not a
 *     request for a polarity -- it is the absence of one, which is what the
 *     HAL's reconstructed state carries -- and ActiveHigh is the only polarity
 *     this controller has.
 *
 * Still refused, because they are genuinely inexpressible on AIC and lying
 * would send an interrupt nowhere:
 *
 *   * InterruptActiveLow and InterruptActiveBoth on an ENABLE.
 *   * EmulateActiveBoth, which asks for software both-edge emulation we do
 *     not implement.
 *
 * A refusal is still fatal in the steering path -- that is the kernel's rule,
 * not ours -- so every refusal is counted and its exact shape published below
 * so the next boot names the cause without a debugger.
 */
static volatile ULONG gNtasiLineStateAdmitCount;
static volatile ULONG gNtasiLineStateAdmitDisabled;
static volatile ULONG gNtasiLineStateAdmitUnknownPolarity;
static volatile ULONG gNtasiLineStateRejectCount;
static volatile ULONG gNtasiLineStateRejectLastLine;
static volatile ULONG gNtasiLineStateRejectLastTrigger;
static volatile ULONG gNtasiLineStateRejectLastPolarity;
static volatile ULONG gNtasiLineStateRejectLastFlags;

static BOOLEAN
NtasiLineStateIsExpressible(INTERRUPT_LINE_STATE *State, BOOLEAN Enabled,
                            ULONG FlatIrq)
{
    BOOLEAN Expressible;

    if (State == NULL) {
        return FALSE;
    }
    if (!Enabled) {
        /* A mask write carries no trigger mode and no polarity. */
        gNtasiLineStateAdmitDisabled += 1;
        gNtasiLineStateAdmitCount += 1;
        return TRUE;
    }
    if (State->Polarity == InterruptPolarityUnknown &&
        State->EmulateActiveBoth == 0 &&
        (State->TriggerMode == LevelSensitive ||
         State->TriggerMode == Latched)) {
        gNtasiLineStateAdmitUnknownPolarity += 1;
    }
    Expressible = ntasi_aic_line_state_is_expressible(
                      (uint32_t)State->TriggerMode,
                      (uint32_t)State->Polarity,
                      State->EmulateActiveBoth != 0 ? 1 : 0,
                      1) != 0
                      ? TRUE
                      : FALSE;

    if (Expressible) {
        gNtasiLineStateAdmitCount += 1;
        return TRUE;
    }
    gNtasiLineStateRejectCount += 1;
    gNtasiLineStateRejectLastLine = FlatIrq;
    gNtasiLineStateRejectLastTrigger = (ULONG)State->TriggerMode;
    gNtasiLineStateRejectLastPolarity = (ULONG)State->Polarity;
    gNtasiLineStateRejectLastFlags =
        State->Flags | ((ULONG)State->EmulateActiveBoth << 16);
    NTASI_MARK(NTASI_STEP_LINE_STATE_REJECT);
    return FALSE;
}

/*
 * Record the processors Windows will accept this line on.  Called from both
 * SetLineState paths, because a CSRT-aliased device line whose published GSIV
 * lands inside the carrier GIC's range arrives through the carrier hook.
 */
static VOID
NtasiRecordLineTarget(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq,
                      INTERRUPT_LINE_STATE *State, BOOLEAN Enabled)
{
    uint32_t Allowed = 0;

    if (Context == NULL || State == NULL ||
        FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return;
    }
    NtasiTrackConnectedLine(FlatIrq);
    if (NtasiMsiBankLine(FlatIrq)) {
        LONG Bit = (LONG)(UINT32_C(1)
                          << (FlatIrq - NTASI_AIC2_T6020_MSI_FIRST));

        gNtasiMsiSetLineStateCount += 1;
        gNtasiMsiSetLineStateLastLine = FlatIrq;
        gNtasiMsiSetLineStateLastEnabled = Enabled ? 1u : 0u;
        if (Enabled) {
            InterlockedOr(&gNtasiMsiEnabledMask, Bit);
        } else {
            InterlockedAnd(&gNtasiMsiEnabledMask, ~Bit);
        }
    }
    if (!Enabled) {
        InterlockedExchange(&gNtasiLineTargetMask[FlatIrq], 0);
        return;
    }
    if (ntasi_aic_target_resolve_mask(
            (uint32_t)State->ProcessorTarget.Target,
            State->ProcessorTarget.u.LogicalCluster.ClusterId,
            State->ProcessorTarget.u.LogicalCluster.ClusterMask,
            Context->Mpidrs, (uint32_t)Context->ProcessorPresent,
            NtasiCurrentProcessor(Context), Context->ProcessorCount,
            &Allowed) != NTASI_AIC_TARGET_OK) {
        /*
         * An unresolvable target must not pin the line to a guess: record
         * "unrestricted" so the accept path keeps its historical behaviour.
         */
        Allowed = 0;
    }
    InterlockedExchange(&gNtasiLineTargetMask[FlatIrq], (LONG)Allowed);
    if (NtasiMsiBankLine(FlatIrq)) {
        gNtasiMsiSetLineStateLastTargetMask = Allowed;
    }
}

/*
 * AIC1 can route a source to one programmed CPU.  AIC2/AIC3 auto-route and
 * expose only one global mask bit per source, while Windows keeps a separate
 * IRQL threshold and ISR-affinity set for every processor.  The closest
 * expressible admission rule is therefore:
 *
 *   enabled && exists(cpu in allowed_set): line_priority > cpu_priority
 *
 * An unknown target mask remains fail-open as every present CPU, preserving
 * the pre-affinity behaviour without inventing CPU 0.  Accept uses this same
 * service mask: if hardware chooses a CPU that cannot currently run the ISR,
 * the acknowledged token is forwarded to one that can.
 */
static ULONG
NtasiLineAllowedMask(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    ULONG Allowed;
    ULONG Present;
    ULONG TargetCpu;

    if (Context == NULL || FlatIrq >= NTASI_AIC_MAX_FLAT_IRQS) {
        return 0;
    }
    Present = (ULONG)Context->ProcessorPresent;
    if (Context->Layout.has_explicit_target) {
        TargetCpu = Context->TargetCpu[FlatIrq];
        if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
            (Present & (UINT32_C(1) << TargetCpu)) == 0) {
            return 0;
        }
        return UINT32_C(1) << TargetCpu;
    }
    Allowed = (ULONG)gNtasiLineTargetMask[FlatIrq];
    if (Allowed == 0) {
        Allowed = Present;
    }
    Allowed &= Present;
    /* A stale affinity set naming only an offline CPU must not strand an
     * asserted AIC2 source.  Treat it like the documented unknown-mask case. */
    return Allowed != 0 ? Allowed : Present;
}

static ULONG
NtasiLineServiceMask(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    ULONG Allowed;
    ULONG Priority;
    ULONG Service = 0;
    ULONG Cpu;

    if (Context == NULL || !NtasiHardwareLineIsEnabled(Context, FlatIrq)) {
        return 0;
    }
    Allowed = NtasiLineAllowedMask(Context, FlatIrq);
    Priority = Context->LinePriority[FlatIrq];
    for (Cpu = 0;
         Cpu < Context->ProcessorCount && Cpu < NTASI_AIC_MAX_CPUS;
         ++Cpu) {
        ULONG CpuBit = UINT32_C(1) << Cpu;

        if ((Allowed & CpuBit) != 0 &&
            Priority > (ULONG)Context->CurrentPriority[Cpu]) {
            Service |= CpuBit;
        }
    }
    return Service;
}

static NTSTATUS
NtasiWriteBank(PNTASI_AIC_CONTEXT Context, enum ntasi_aic_native_bank Bank,
               ULONG FlatIrq)
{
    uint64_t Address;
    uint32_t Bit;
    volatile ULONG *Register;

    if (ntasi_aic_native_bank_address(&Context->Layout, Bank, FlatIrq, &Address,
                                &Bit) != NTASI_AIC_NATIVE_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    Register = NtasiMmio32(Context, Address);
    if (Register == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    WRITE_REGISTER_ULONG(Register, Bit);
    return STATUS_SUCCESS;
}

/*
 * Converge one source's global mask without confusing the AIC's automatic
 * in-service mask with software priority admission.
 *
 * ForceWrite is used at exact ownership boundaries (SetLineState, replay and
 * EOI).  SetPriority passes FALSE: it writes only when the line enters or
 * leaves the software priority-masked state.  Consequently an IRQL transition
 * cannot reopen an EVENT that hardware auto-masked while its ISR is active.
 * HardwareMasked suppresses a redundant MASK_SET after EVENT/EOI when the
 * current admission result is still blocked; the normal hardware path then
 * performs only the eventual MASK_CLEAR, matching AIC's native lifecycle.
 * The bounded re-sample closes races among per-CPU priority changes without a
 * spin lock or an MMIO read in the hot path.
 */
static NTSTATUS
NtasiProgramLineAdmission(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq,
                          BOOLEAN ForceWrite, BOOLEAN HardwareMasked)
{
    NTSTATUS Status = STATUS_SUCCESS;
    ULONG Attempt;

    if (Context == NULL || !NtasiLineIsValid(Context, FlatIrq)) {
        return STATUS_INVALID_PARAMETER;
    }
    for (Attempt = 0; Attempt < 4; ++Attempt) {
        BOOLEAN Enabled = NtasiHardwareLineIsEnabled(Context, FlatIrq);
        BOOLEAN Active = NtasiAtomicLineBitIsSet(
            gNtasiHardwareLineActive, FlatIrq);
        BOOLEAN PriorityBlocked =
            Enabled && NtasiLineServiceMask(Context, FlatIrq) == 0;
        BOOLEAN ShouldSignal = Enabled && !Active && !PriorityBlocked;
        BOOLEAN WasPriorityBlocked = NtasiAtomicLineBitIsSet(
            gNtasiPriorityMasked, FlatIrq);
        BOOLEAN PriorityStateChanged = FALSE;
        BOOLEAN Write;

        if (WasPriorityBlocked != PriorityBlocked) {
            WasPriorityBlocked = NtasiAtomicLineBitSet(
                gNtasiPriorityMasked, FlatIrq, PriorityBlocked);
            PriorityStateChanged =
                WasPriorityBlocked != PriorityBlocked;
        }
        Write = ForceWrite || PriorityStateChanged;

        /* Hardware already owns the mask while Active is set. */
        if (Active && !ForceWrite) {
            Write = FALSE;
        }
        /* EVENT acknowledgement already performed MASK_SET in hardware. */
        if (HardwareMasked && !ShouldSignal) {
            Write = FALSE;
        }
        if (FlatIrq == NTASI_ADMISSION_WATCH_LINE) {
            /*
             * bit0 Enabled, bit1 Active, bit2 PriorityBlocked,
             * bit3 ShouldSignal, bit4 Write, bit5 HardwareMasked,
             * bits 8..15 the live service mask.
             */
            gNtasiAdmissionLastTerms =
                (Enabled ? 1u : 0u) | (Active ? 2u : 0u) |
                (PriorityBlocked ? 4u : 0u) | (ShouldSignal ? 8u : 0u) |
                (Write ? 16u : 0u) | (HardwareMasked ? 32u : 0u) |
                ((NtasiLineServiceMask(Context, FlatIrq) & 0xffu) << 8);
            gNtasiAdmissionLastCpu = NtasiCurrentProcessor(Context);
            InterlockedIncrement(&gNtasiAdmissionCalls);
            if (Write) {
                InterlockedIncrement(&gNtasiAdmissionWrites);
            }
        }
        if (Write) {
            Status = NtasiWriteBank(
                Context,
                ShouldSignal ? NTASI_AIC_NATIVE_MASK_CLEAR
                             : NTASI_AIC_NATIVE_MASK_SET,
                FlatIrq);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            HardwareMasked = !ShouldSignal;
        }
        KeMemoryBarrier();
        if (Enabled == NtasiHardwareLineIsEnabled(Context, FlatIrq) &&
            Active == NtasiAtomicLineBitIsSet(
                          gNtasiHardwareLineActive, FlatIrq) &&
            PriorityBlocked ==
                (NtasiHardwareLineIsEnabled(Context, FlatIrq) &&
                 NtasiLineServiceMask(Context, FlatIrq) == 0) &&
            PriorityBlocked == NtasiAtomicLineBitIsSet(
                                   gNtasiPriorityMasked, FlatIrq)) {
            return Status;
        }
        /* A changed snapshot needs one exact repair, even for SetPriority. */
        ForceWrite = TRUE;
    }
    return Status;
}

/*
 * Move an already-acknowledged, globally active hardware token to one of the
 * CPUs that can service it at this instant.  The caller retains ownership on
 * FALSE.  Trying every candidate avoids turning one contended per-CPU queue
 * into an illegal local dispatch; a failed wake is either reclaimed exactly
 * or observed as already consumed by the target generation.
 */
static BOOLEAN
NtasiTryForwardOwnedHardwareLine(PNTASI_AIC_CONTEXT Context,
                                 ULONG CurrentCpu, ULONG RawEvent,
                                 ULONG FlatIrq, ULONG ServiceMask)
{
    ULONG Candidates;

    if (Context == NULL || CurrentCpu >= NTASI_AIC_MAX_CPUS ||
        RawEvent == 0 || Context->Layout.has_explicit_target) {
        return FALSE;
    }
    Candidates = ServiceMask & ~(UINT32_C(1) << CurrentCpu);
    while (Candidates != 0) {
        ULONG ForwardCpu;
        ULONG ForwardSlot = 0;
        ULONG ForwardGeneration = 0;

        if (!_BitScanForward(&ForwardCpu, Candidates)) {
            break;
        }
        Candidates &= ~(UINT32_C(1) << ForwardCpu);
        if (NtasiPushForwardedLine(
                ForwardCpu, RawEvent, FlatIrq, &ForwardSlot,
                &ForwardGeneration)) {
            if (NT_SUCCESS(NtasiRingFastIpi(Context, ForwardCpu)) ||
                !NtasiReclaimForwardedLine(
                    ForwardCpu, ForwardSlot, RawEvent,
                    ForwardGeneration)) {
                InterlockedIncrement(&gNtasiForwardSent);
                return TRUE;
            }
        }
    }
    return FALSE;
}

static ULONG NtasiCurrentProcessor(PNTASI_AIC_CONTEXT Context)
{
    ULONGLONG Mpidr;
    ULONG Index;

    /*
     * Interrupt delivery can precede HalpInterruptInitializeLocalUnit on the
     * boot processor.  The inbox BCM implementation tolerates that ordering;
     * requiring ProcessorPresent here instead returned InterruptBeginFatalError
     * from our first timer interrupt and produced HAL_INITIALIZATION_FAILED
     * (0x5c, 0x203, InterruptControllerBcm, ControllerRecord).
     *
     * KeGetCurrentProcessorIndex is a WDK ARM64 inline that reads the current
     * processor number from x18/KPCR+0x9a4, so it adds no kernel import and is
     * valid before the controller's local-unit callback has run.  Once that
     * callback has populated the MPIDR slot, retain the consistency check.
     */
    Index = KeGetCurrentProcessorIndex();
    if (Index >= NTASI_AIC_MAX_CPUS ||
        Index >= Context->Firmware.main_cpu_count) {
        return MAXULONG;
    }
    Mpidr = _ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 5));
    if (NtasiProcessorIsPresent(Context, Index) &&
        (Context->Mpidrs[Index] & NTASI_MPIDR_AFFINITY_MASK) !=
            (Mpidr & NTASI_MPIDR_AFFINITY_MASK)) {
        return MAXULONG;
    }
    return Index;
}

static NTSTATUS
AppleAicInitializeLocalUnit(PVOID InternalData, ULONG ProcessorNumber,
                             ULONG Unknown1, ULONG Unknown2, ULONG Unknown3,
                             PULONG LocalUnitId)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONGLONG Mpidr;

    UNREFERENCED_PARAMETER(Unknown1);
    UNREFERENCED_PARAMETER(Unknown2);
    UNREFERENCED_PARAMETER(Unknown3);
    NTASI_LOG(NTASI_STEP_LOCALUNIT_ENTER);
    if (Context == NULL || ProcessorNumber >= NTASI_AIC_MAX_CPUS ||
        ProcessorNumber >= Context->Firmware.main_cpu_count) {
        NTASI_LOG(NTASI_STEP_LOCALUNIT_BADARG);
        return STATUS_INVALID_PARAMETER;
    }
    Mpidr = _ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 5));
    /*
     * Asahi's per-CPU AIC startup clears a stale Fast-IPI before enabling
     * normal CPU-local interrupt handling.  m1n1 virtualizes this register
     * for the guest, so the same ordering applies under the bridge.
     */
    if (!NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 1, 1),
                        NTASI_AIC_IPI_PENDING);
        _InstructionSynchronizationBarrier();
    }
    Context->Mpidrs[ProcessorNumber] = Mpidr;
    InterlockedOr(&Context->ProcessorPresent,
                  (LONG)(UINT32_C(1) << ProcessorNumber));
    if (ProcessorNumber >= Context->ProcessorCount) {
        Context->ProcessorCount = ProcessorNumber + 1;
    }
    if (LocalUnitId != NULL) {
        /*
         * This is an interrupt-controller-local hardware identifier, not the
         * Windows logical processor index.  HalpInterruptMarkProcessorStarted
         * matches it against the MADT GICC MPIDR.  Returning ProcessorNumber
         * happened to work for J414s CPUs 0..3 (MPIDR 0..3), but CPU4's real
         * MPIDR is 0x10100: Windows could not match the value 4, treated the
         * already-running PSCI CPU as a failed startup, and freed that CPU's
         * StaticRescheduleContext.  KiSearchForNewThread later dereferenced
         * the resulting NULL KPRCB+0x9400 and bugchecked 0xA.
         *
         * Match the inbox ARM GIC implementation: preserve Aff0..Aff2 in
         * bits 0..23 and compact MPIDR Aff3 from bits 32..39 into bits 24..31.
         * Architectural U/MT/reserved bits are deliberately excluded.
         */
        *LocalUnitId = ntasi_aic_compact_mpidr(Mpidr);
    }
    NTASI_LOG(NTASI_STEP_LOCALUNIT_OK);
    NTASI_MARK(NTASI_STEP_LOCAL_UNIT_READY);

    /*
     * Earliest point at which this processor can service an interrupt, so it is
     * the earliest point at which the hypervisor may safely resume delivering
     * one.  Tell it now rather than waiting for AppleAicInitializeIoUnit.
     *
     * Measured on J813, hooks ON, from the step trace this build reports over
     * the same channel:
     *
     *   1 ENTER  5 REGISTER_ENTER  13 RETURN  20 LOCALUNIT_ENTER  22 LOCALUNIT_OK
     *   35 LOCAL_UNIT_READY  14 REGCTL_RETURNED  32 LINES_EARLY  34 LINES_EARLY_OK
     *
     * ...and then nothing.  Windows never calls InitializeIoUnit (23), because
     * immediately after LINES_EARLY_OK it enters a bounded busy-wait -- 4096
     * emulated `mrs PMCCNTR_EL0` reads from a single site, guest PC pinned --
     * waiting for an interrupt that cannot arrive, and gives up with
     * bugcheck 0x5C (0x110, _, 0x19, STATUS_UNSUCCESSFUL).
     *
     * It cannot arrive because the hypervisor parks the timer bridge across
     * ExitBootServices and its startup carrier, the intended stand-in for that
     * window, only delivers the GTDT PPIs once the guest has enabled the GIC
     * CPU interface (ICC_IGRPEN1_EL1).  A working native-AIC extension is
     * precisely a Windows that never enables it -- so the fallback's own
     * precondition is destroyed by the thing it exists to cover.  Announcing
     * readiness at IoUnit time is therefore too late by construction.
     *
     * The hypervisor side is a one-shot, so the later call in
     * AppleAicInitializeIoUnit stays as a backstop and simply reports ALREADY,
     * as do the secondary processors arriving here after the boot processor.
     */

    /*
     * Restore the AIC global enable before announcing readiness.  Firmware
     * masks every source and clears CONFIG.ENABLE in its ExitBootServices
     * handler, and the only Windows-side re-enable used to be
     * AppleAicInitializeIoUnit -- which is unreachable until the first clock
     * tick, leaving the physical controller disabled across exactly the
     * window in which Windows busy-waits for an interrupt.  On AIC1/AIC2 this
     * same write is what the hypervisor watches as the implicit handoff
     * trigger, so issuing it here gives AIC3 the trigger AIC2 always had and
     * makes the SMC below a confirmation rather than the sole signal.  The
     * reference Linux driver (irq-apple-aic.c) enables CONFIG for v2 and v3
     * alike at irqchip init, long before any line is unmasked; every source
     * here is still masked from the firmware teardown, so the early enable
     * cannot deliver anything Windows has not asked for.  Idempotent: the
     * IoUnit write later reads the same value back and rewrites it.
     */
    if (Context->Layout.has_global_config) {
        volatile ULONG *EarlyConfiguration;

        EarlyConfiguration = NtasiMmio32(
            Context, Context->Layout.global_config_address);
        if (EarlyConfiguration != NULL) {
            ULONG EarlyValue;

            EarlyValue = READ_REGISTER_ULONG(EarlyConfiguration);
            if (ntasi_aic_native_enable_value(&Context->Layout, EarlyValue) !=
                EarlyValue) {
                WRITE_REGISTER_ULONG(
                    EarlyConfiguration,
                    ntasi_aic_native_enable_value(&Context->Layout,
                                                  EarlyValue));
            }
        }
    }

    (VOID)NtasiHypervisorCall(NTASI_TIMER_REFLECT_CALL_CONTROLLER_READY, 0);

    return STATUS_SUCCESS;
}

static NTSTATUS
AppleAicDelayedGicInitializeLocalUnit(PVOID InternalData,
                                      ULONG ProcessorNumber,
                                      ULONG Unknown1, ULONG Unknown2,
                                      ULONG Unknown3, PULONG LocalUnitId)
{
    PNTASI_AIC_CONTEXT Context = &gAic;
    NTASI_INITIALIZE_LOCAL InitializeLocal;
    NTSTATUS Status;

    NTASI_QEMU_TRACE(UINT32_C(0xd5000000) |
                     (ProcessorNumber & UINT32_C(0x00ffffff)));
    NTASI_QEMU_TRACE(UINT32_C(0xd6000000) |
                     (InternalData != NULL ? UINT32_C(1) : 0) |
                     (Context->GicLocalHookInstalled ? UINT32_C(2) : 0));
    if (!Context->GicLocalHookInstalled || InternalData == NULL ||
        InternalData == Context ||
        ProcessorNumber >= Context->ProcessorCount) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    InitializeLocal = (NTASI_INITIALIZE_LOCAL)(ULONG_PTR)(
        Context->KernelBase + NTASI_NT_26200_GIC3_INITIALIZE_LOCAL_RVA);
    Status = InitializeLocal(InternalData, ProcessorNumber, Unknown1,
                             Unknown2, Unknown3, LocalUnitId);
    NTASI_QEMU_TRACE(UINT32_C(0xd7000000) |
                     ((ULONG)Status & UINT32_C(0x00ffffff)));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Status = AppleAicInitializeLocalUnit(
        Context, ProcessorNumber, Unknown1, Unknown2, Unknown3, LocalUnitId);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (ProcessorNumber == 0) {
        Context->CarrierInternalData = InternalData;
        KeMemoryBarrier();
        if (!Context->ControllerRegistered) {
            Status = NtasiInstallAicController(Context);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            Status = NtasiParkAicController(Context, InternalData);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }
    }
    /*
     * Publishing this bit is the AP's complete contribution to the deferred
     * handoff.  Windows 11 26200 waits for this callback to return before its
     * PSCI start routine returns to the BSP, so waiting here for the BSP-side
     * conversion creates a lock inversion.  The BSP wrapper waits for this
     * bit and remains the sole owner of the Unit-0 conversion.
     */
    (VOID)InterlockedOr(&Context->InitializedProcessorMask,
                        (LONG)(UINT32_C(1) << ProcessorNumber));
    return Status;
}

static NTSTATUS
AppleAicDelayedPsciStartProcessor(ULONG ProcessorNumber, PVOID StartContext)
{
    PNTASI_AIC_CONTEXT Context = &gAic;
    NTASI_START_PROCESSOR_PSCI StartProcessor;
    volatile UCHAR *RegistrationAllowed;
    NTSTATUS Status;

    NTASI_QEMU_TRACE(UINT32_C(0xdd000000) |
                     (ProcessorNumber & UINT32_C(0x00ffffff)));
    StartProcessor = (NTASI_START_PROCESSOR_PSCI)(ULONG_PTR)(
        Context->KernelBase + NTASI_NT_26200_PSCI_START_PROCESSOR_RVA);
    if (InterlockedCompareExchange(&Context->PsciRegistrationStarted, 1, 0) ==
        0) {
        NTASI_QEMU_TRACE(UINT32_C(0xc1000001));
        if (!Context->ControllerRegistered) {
            if (Context->CarrierInternalData == NULL) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            RegistrationAllowed =
                Context->KernelBase +
                NTASI_NT_26200_INTERRUPT_REGISTRATION_ALLOWED_RVA;
            if (*RegistrationAllowed != FALSE) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            NTASI_QEMU_TRACE(UINT32_C(0xc2000001));
            Status = NtasiWriteProtectedKernelByte(
                Context, RegistrationAllowed, FALSE, TRUE);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            NTASI_QEMU_TRACE(UINT32_C(0xc3000001));
            Status = NtasiInstallAicController(Context);
            {
                NTSTATUS RestoreStatus = NtasiWriteProtectedKernelByte(
                    Context, RegistrationAllowed, TRUE, FALSE);

                if (!NT_SUCCESS(RestoreStatus)) {
                    return RestoreStatus;
                }
            }
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            Status = NtasiParkAicController(
                Context, Context->CarrierInternalData);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
            NTASI_QEMU_TRACE(UINT32_C(0xdf000001));
        }
        /*
         * The carrier registers its standard-line descriptor after the BSP
         * local-unit callback parks our record, but before Windows starts its
         * first AP. Publish AIC's non-overlapping high GSIV tail at this first
         * CPU_ON boundary: late enough for the carrier range to exist, and
         * still before PnP constructs its interrupt-resource arbiters.
         */
        Status = NtasiGraftHighStandardLines(
            Context, (PLIST_ENTRY)Context->DeferredOurs,
            (PLIST_ENTRY)Context->DeferredCarrier);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    Status = StartProcessor(ProcessorNumber, StartContext);
    NTASI_QEMU_TRACE(UINT32_C(0xde000000) |
                     ((ULONG)Status & UINT32_C(0x00ffffff)));
    return Status;
}

static ULONG
AppleAicDelayedPsciWaitProcessorReady(volatile UCHAR *Ready,
                                      BOOLEAN ExtendedTimeout)
{
    PNTASI_AIC_CONTEXT Context = &gAic;
    NTASI_WAIT_PROCESSOR_READY WaitProcessorReady;
    ULONGLONG SavedDaif;
    NTSTATUS Status;
    ULONG WaitResult;

    WaitProcessorReady = (NTASI_WAIT_PROCESSOR_READY)(ULONG_PTR)(
        Context->KernelBase + NTASI_NT_26200_PSCI_WAIT_PROCESSOR_RVA);
    WaitResult = WaitProcessorReady(Ready, ExtendedTimeout);
    if (WaitResult != 4) {
        return WaitResult;
    }

    /*
     * Windows has observed the AP's post-local-unit ready byte. This is the
     * first BSP-side point where converting Unit 0 cannot strand the AP and
     * make the caller raise HAL_INITIALIZATION_FAILED subcode 0x203.
     */
    SavedDaif = _ReadStatusReg(NTASI_ARM64_DAIF);
    _WriteStatusReg(NTASI_ARM64_DAIF,
                    SavedDaif | NTASI_DAIF_IRQ_FIQ_MASK);
    _InstructionSynchronizationBarrier();
    Status = NtasiTryFinishDeferredGicHandoff(Context);
    if (NT_SUCCESS(Status) && Context->HandoffStarted &&
        (!Context->CarrierRemoved || !Context->Initialized)) {
        Status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    _WriteStatusReg(NTASI_ARM64_DAIF, SavedDaif);
    _InstructionSynchronizationBarrier();
    return NT_SUCCESS(Status) ? WaitResult : 2;
}

/*
 * T6020 MSI-bank profile, as actually observed. Readable from the debugger
 * without symbols, alongside gNtasiProgress/gNtasiTrace.
 *
 * NtasiHasT6020MsiBank() is a silent switch. When it returns FALSE the whole
 * InterruptLineMsi/V2m bank for AIC lines [1672,1704) is simply never
 * registered: NtasiDescribeLines() falls back to the single StandardPin record,
 * the carrier graft follows suit, and the ALI2 alias disjointness check is
 * skipped. Every one of those paths succeeds. The boot therefore looks
 * completely healthy while no PCIe device on the machine can ever be given a
 * message-signaled interrupt, which is the failure this whole MSI effort is
 * chasing -- so record the inputs unconditionally, and mark the one case that
 * is always a bug rather than a supported configuration: T6020 silicon
 * (generation 2, chip 0x6020) whose reported nr_irq is not the pinned 1961.
 *
 * J316s and QEMU legitimately report a different chip_id and must stay silent,
 * so the mark is deliberately not emitted for them.
 */
static volatile ULONG gNtasiMsiProfileGeneration;
static volatile ULONG gNtasiMsiProfileChipId;
static volatile ULONG gNtasiMsiProfileNrIrq;
static volatile ULONG gNtasiMsiProfileExpectedNrIrq = NTASI_AIC2_T6020_NR_IRQ;
static volatile ULONG gNtasiMsiProfileMismatchCount;

/*
 * The alias table AS PARSED, published for the host-side probe.
 *
 * Reading the CSRT that Mu emitted proves what firmware intended; it does not
 * prove what this extension believes.  Those are different questions and the
 * whole "is the alias table degrading?" theory could only ever be settled by
 * comparing them.  This snapshot is written immediately after
 * ntasi_aic_native_parse_alias_tail() succeeds, so it is the parser's own
 * output, and it is laid out so a reader needs no struct knowledge:
 *
 *     gNtasiAliasSnapshotMagic  = 'ALS2'  (statically initialised, so a wrong
 *                                          address cannot fake it)
 *     gNtasiAliasSnapshotCount  = entries actually parsed
 *     gNtasiAliasSnapshot[2*i]     = published GSIV of entry i
 *     gNtasiAliasSnapshot[2*i + 1] = physical AIC line of entry i
 */
#define NTASI_ALIAS_SNAPSHOT_MAGIC UINT32_C(0x32534C41) /* "ALS2" */
#define NTASI_ALIAS_SNAPSHOT_MAX   16u

static volatile ULONG gNtasiAliasSnapshotMagic = NTASI_ALIAS_SNAPSHOT_MAGIC;
static volatile ULONG gNtasiAliasSnapshotCount;
static volatile ULONG gNtasiAliasSnapshotTruncated;
static volatile ULONG gNtasiAliasSnapshot[NTASI_ALIAS_SNAPSHOT_MAX * 2];

static VOID NtasiPublishAliasSnapshot(PNTASI_AIC_CONTEXT Context)
{
    ULONG Index;
    ULONG Count;

    gNtasiAliasSnapshotMagic = NTASI_ALIAS_SNAPSHOT_MAGIC;
    if (Context == NULL) {
        return;
    }
    Count = (ULONG)Context->Layout.aliases.count;
    gNtasiAliasSnapshotTruncated = Count > NTASI_ALIAS_SNAPSHOT_MAX ? 1u : 0u;
    if (Count > NTASI_ALIAS_SNAPSHOT_MAX) {
        Count = NTASI_ALIAS_SNAPSHOT_MAX;
    }
    for (Index = 0; Index < Count; ++Index) {
        gNtasiAliasSnapshot[Index * 2] =
            (ULONG)Context->Layout.aliases.entries[Index].published_gsiv;
        gNtasiAliasSnapshot[Index * 2 + 1] =
            (ULONG)Context->Layout.aliases.entries[Index].physical_irq;
    }
    gNtasiAliasSnapshotCount = Count;
}

static BOOLEAN NtasiHasT6020MsiBank(PNTASI_AIC_CONTEXT Context)
{
    BOOLEAN HasBank;

    if (Context == NULL) {
        return FALSE;
    }

    /*
     * Republish the expected line count next to the observed one.  This looks
     * redundant -- the initialiser already holds it -- but the write is what
     * keeps the symbol alive: nothing else in the extension READS
     * gNtasiMsiProfileExpectedNrIrq, so /OPT:REF discarded it from the
     * msi-observability build entirely, and a live reader had no way to prove
     * a .map described the binary it was reading.
     *
     * That mattered: the 2026-07-30 capture reported every MSI counter as
     * zero, including gNtasiMsiBankActive, while the kernel's own line list
     * simultaneously showed the T6020 partition -- [1024,1672) StandardPin,
     * [1672,1704) Type 7/V2m with MsiAddress 0xfffff000, [1704,1961)
     * StandardPin -- which ONLY the branch below this call can produce.  Both
     * cannot be true of one image, and the counters were the ones lying,
     * because they were read through a .map from a different build.
     *
     * Keeping this global referenced gives any future reader a value it can
     * check without symbols or a debugger: it is NTASI_AIC2_T6020_NR_IRQ in
     * the image's .data before any code runs, so reading anything else proves
     * the address is wrong rather than the boot.
     */
    gNtasiMsiProfileExpectedNrIrq = NTASI_AIC2_T6020_NR_IRQ;
    gNtasiMsiProfileGeneration = (ULONG)Context->Firmware.generation;
    gNtasiMsiProfileChipId = (ULONG)Context->Firmware.chip_id;
    gNtasiMsiProfileNrIrq = (ULONG)Context->Layout.nr_irq;

    HasBank = ntasi_aic2_is_t6020_m2_pro_msi_profile(
                  (uint32_t)Context->Firmware.generation,
                  Context->Firmware.chip_id,
                  Context->Layout.nr_irq) != 0
                  ? TRUE
                  : FALSE;
    if (HasBank) {
        /* Arms the MSI-path counters; never cleared once the profile matches. */
        gNtasiMsiBankActive = 1;
    }
    if (!HasBank && (ULONG)Context->Firmware.generation == 2 &&
        Context->Firmware.chip_id == UINT32_C(0x6020)) {
        gNtasiMsiProfileMismatchCount += 1;
        NTASI_MARK(NTASI_STEP_MSI_PROFILE_MISS);
    }

    return HasBank;
}

static NTSTATUS NtasiRegisterHardwareLineRange(
    PNTASI_AIC_CONTEXT Context,
    const struct ntasi_aic2_hal_line_range *Range)
{
    INTERRUPT_LINE_INITIALIZATION_BLOCK Line;

    if (Context == NULL || Range == NULL ||
        Range->requires_generate_message != 0 ||
        (Range->type != NTASI_AIC2_HAL_LINE_STANDARD_PIN &&
         Range->type != NTASI_AIC2_HAL_LINE_MSI) ||
        (Range->type == NTASI_AIC2_HAL_LINE_STANDARD_PIN &&
         (Range->subtype != NTASI_AIC2_HAL_LINE_SUBTYPE_NONE ||
          Range->msi_address != 0 || Range->msi_data != 0)) ||
        (Range->type == NTASI_AIC2_HAL_LINE_MSI &&
         (Range->subtype != NTASI_AIC2_HAL_LINE_SUBTYPE_V2M ||
          Range->min_line != NTASI_AIC2_T6020_MSI_FIRST ||
          Range->max_line != NTASI_AIC2_T6020_MSI_LAST ||
          Range->gsi_base != NTASI_AIC2_T6020_MSI_FIRST ||
          Range->msi_address != NTASI_AIC2_T6020_MSI_ADDRESS ||
          Range->msi_data != NTASI_AIC2_T6020_MSI_DATA))) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    RtlZeroMemory(&Line, sizeof(Line));
    Line.ControllerId = Range->controller_id;
    Line.MinLine = (LONG)Range->min_line;
    Line.MaxLine = (LONG)Range->max_line;
    Line.Type = (INTERRUPT_LINE_TYPE)Range->type;
    Line.SubType = (INTERRUPT_LINE_SUBTYPE)Range->subtype;
    Line.ControllerIdForOutput = Range->controller_id_for_output;
    Line.GsiBase = Range->gsi_base;
    Line.MsiAddress = Range->msi_address;
    Line.MsiData = Range->msi_data;
    return Context->RegisterLine(&Line);
}

static NTSTATUS NtasiDescribeLines(PNTASI_AIC_CONTEXT Context)
{
    INTERRUPT_LINE_INITIALIZATION_BLOCK Line;
    struct ntasi_aic2_hal_line_range
        Hardware[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    ULONG HardwareCount;
    ULONG Index;
    NTSTATUS Status;

    RtlZeroMemory(&Line, sizeof(Line));
    Line.ControllerId = NTASI_AIC_REGISTRATION_UNIT_ID;
    Line.MinLine = 1;
    Line.MaxLine = 2;
    Line.Type = InterruptLineOutputPin;
    Line.SubType = InterruptLineSubTypeNone;
    Line.ControllerIdForOutput = MAXULONG;
    Line.GsiBase = MAXULONG;
    Status = Context->RegisterLine(&Line);
    if (!NT_SUCCESS(Status)) {
        NTASI_LOG(NTASI_STEP_LINES_FAIL);
        return Status;
    }

    /* AIC hardware pins and Apple processor-local FIQs are separate domains. */
    if (NtasiHasT6020MsiBank(Context)) {
        if (ntasi_aic2_t6020_build_initial_line_partition(
                NTASI_AIC_REGISTRATION_UNIT_ID, Hardware,
                NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0) {
            NTASI_LOG(NTASI_STEP_LINES_FAIL);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        HardwareCount = NTASI_AIC2_T6020_LINE_RANGE_COUNT;
    } else {
        /*
         * Preserve the historical single StandardPin record byte-for-byte on
         * J316s/QEMU and on every non-T6020 generation.
         */
        RtlZeroMemory(&Hardware[0], sizeof(Hardware[0]));
        Hardware[0].controller_id = NTASI_AIC_REGISTRATION_UNIT_ID;
        Hardware[0].min_line = NTASI_AIC_FIRST_STANDARD_LINE;
        Hardware[0].max_line = Context->Layout.nr_irq;
        Hardware[0].type = NTASI_AIC2_HAL_LINE_STANDARD_PIN;
        Hardware[0].subtype = NTASI_AIC2_HAL_LINE_SUBTYPE_NONE;
        Hardware[0].controller_id_for_output =
            NTASI_AIC_REGISTRATION_UNIT_ID;
        Hardware[0].gsi_base = NTASI_AIC_FIRST_STANDARD_LINE;
        HardwareCount = 1;
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        Status = NtasiRegisterHardwareLineRange(Context, &Hardware[Index]);
        if (!NT_SUCCESS(Status)) {
            NTASI_LOG(NTASI_STEP_LINES_FAIL);
            return Status;
        }
    }

    RtlZeroMemory(&Line, sizeof(Line));
    Line.ControllerId = NTASI_AIC_REGISTRATION_UNIT_ID;
    Line.MinLine = (LONG)NTASI_AIC_LINE_TIMER_PHYS;
    Line.MaxLine = (LONG)NTASI_AIC_LINE_FAST_IPI;
    Line.Type = InterruptLineProcessorLocal;
    Line.SubType = InterruptLineSubTypeNone;
    Line.ControllerIdForOutput = NTASI_AIC_REGISTRATION_UNIT_ID;
    /*
     * 26200 configures its clock by converting the GTDT line back to a GSIV.
     * MAXULONG (used by the older prototype) makes
     * HalpInterruptLineToGsi return STATUS_NOT_FOUND before SetLineState.
     * The Apple sentinel namespace is also what ACPI publishes, so preserve
     * that identity mapping here.
     */
    Line.GsiBase = NTASI_AIC_LINE_TIMER_PHYS;
    Status = Context->RegisterLine(&Line);
    if (!NT_SUCCESS(Status)) {
        NTASI_LOG(NTASI_STEP_LINES_FAIL);
        return Status;
    }

    RtlZeroMemory(&Line, sizeof(Line));
    Line.ControllerId = NTASI_AIC_REGISTRATION_UNIT_ID;
    Line.MinLine = (LONG)NTASI_AIC_LINE_FAST_IPI;
    Line.MaxLine =
        (LONG)NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT;
    Line.Type = InterruptLineSoftwareOnlyProcessorLocal;
    Line.SubType = InterruptLineSubTypeNone;
    Line.ControllerIdForOutput = NTASI_AIC_REGISTRATION_UNIT_ID;
    Line.GsiBase = MAXULONG;
    return Context->RegisterLine(&Line);
}

static PVOID NtasiRegisteredPointer(PVOID Record, ULONG Offset)
{
    return *(PVOID *)((UCHAR *)Record + Offset);
}

static NTASI_INITIALIZE_IO NtasiRegisteredInitializeIo(PVOID Record)
{
    return *(NTASI_INITIALIZE_IO *)((UCHAR *)Record +
                                    NTASI_REGISTERED_INITIALIZE_IO_OFFSET);
}

static NTASI_INITIALIZE_LOCAL NtasiRegisteredInitializeLocal(PVOID Record)
{
    return *(NTASI_INITIALIZE_LOCAL *)((UCHAR *)Record +
                                       NTASI_REGISTERED_INITIALIZE_LOCAL_OFFSET);
}

static NTASI_SET_LINE_STATE NtasiRegisteredSetLineState(PVOID Record)
{
    return *(NTASI_SET_LINE_STATE *)((UCHAR *)Record +
                                     NTASI_REGISTERED_SET_LINE_STATE_OFFSET);
}

static VOID
NtasiCaptureCarrierLineState(PNTASI_AIC_CONTEXT Context,
                             INTERRUPT_LINE *Line,
                             INTERRUPT_LINE_STATE *State)
{
    ULONG FlatIrq;
    ULONG BitIndex;
    ULONG TargetCpu = NTASI_AIC_NO_TARGET_CPU;
    ULONG Priority;
    BOOLEAN Enabled;

    if (Context == NULL || Line == NULL || State == NULL || Line->Line < 0) {
        return;
    }
    FlatIrq = (ULONG)Line->Line;
    if (FlatIrq < NTASI_AIC_FIRST_STANDARD_LINE) {
        return;
    }
    /*
     * FlatIrq here is still Windows' published GSIV (the carrier's own
     * SetLineState hooked below). Translate to the physical AIC line before
     * validating or indexing Enabled[]/LinePriority[]/TargetCpu[] so replay
     * (NtasiReplayCarrierLineStates, which walks physical AIC line numbers)
     * later finds this bookkeeping under the correct index. With an empty
     * alias table this is an identity no-op.
     */
    FlatIrq = ntasi_aic_native_translate_published_to_physical(
        &Context->Layout, FlatIrq);
    if (!NtasiLineIsValid(Context, FlatIrq)) {
        return;
    }

    Enabled = (State->Flags & NTASI_LINE_STATE_ENABLED) != 0;
    if (Enabled && Context->Layout.has_explicit_target) {
        switch (State->ProcessorTarget.Target) {
        case InterruptTargetPhysical:
            TargetCpu = State->ProcessorTarget.u.PhysicalTarget;
            break;
        case InterruptTargetSelfOnly:
        case InterruptTargetInvalid:
            TargetCpu = NtasiCurrentProcessor(Context);
            break;
        case InterruptTargetLogicalFlat:
            if (_BitScanForward(
                    &BitIndex,
                    State->ProcessorTarget.u.LogicalFlatTarget)) {
                TargetCpu = BitIndex;
            }
            break;
        default:
            /* AIC1 has a real target register, so an unspecified target is
             * invalid rather than an excuse to invent CPU 0. */
            TargetCpu = NTASI_AIC_NO_TARGET_CPU;
            break;
        }
        if (TargetCpu >= Context->Firmware.main_cpu_count || TargetCpu >= 32) {
            TargetCpu = NTASI_AIC_NO_TARGET_CPU;
        }
    }
    Priority = State->Priority > 15 ? 15 : State->Priority;
    Context->LinePriority[FlatIrq] = (UCHAR)Priority;
    Context->TargetCpu[FlatIrq] = (UCHAR)TargetCpu;
    /*
     * TargetCpu is meaningful only for AIC1's TARGET_CPU register and its
     * priority admission rule. AIC2/AIC3 retain the explicit no-target
     * sentinel and use the full admissible set below; that set is the only
     * thing that tells the accept path whether the CPU hardware chose can
     * actually run this vector's ISR.
     */
    NtasiRecordLineTarget(Context, FlatIrq, State, Enabled);
    NtasiRememberLineState(Context, FlatIrq, Enabled);
    Context->CarrierLineStateCaptured = TRUE;
    KeMemoryBarrier();
    /*
     * Capturing is not enough once the AIC is the live controller.
     *
     * A device whose GSIV lands inside the carrier GIC's registered range
     * [32, 1024) is dispatched by Windows to the *carrier* controller, so it
     * arrives here rather than in AppleAicSetLineState -- and that is the
     * normal case for anything published through a CSRT alias, whose whole
     * purpose is to hand out a GSIV the PnP arbiter accepts.  xHCI is exactly
     * that: published as GSIV 37, aliased to physical AIC line 1274.
     *
     * Before the handoff this bookkeeping is enough, because
     * NtasiReplayCarrierLineStates walks it and programs the masks when the
     * AIC takes over.  After the handoff there is no replay left to run, so a
     * line captured here was recorded as enabled while its AIC mask stayed at
     * the reset value.  Observed on hardware: xHCI held IRQ 1274 asserted
     * (HW_STATE set, IMAN.IP=1, USBSTS.EINT=1) for the entire boot while
     * MASK_SET bit 26 stayed 1, so USBHUB3 never saw a completion, the device
     * enumerated as VID_0000&PID_0001, and boot ended in 0x7b.
     *
     * So apply the mask here too once we own the hardware, using the same
     * admission rule the native path uses.
     */
    if (Context->Initialized && Context->CarrierRemoved) {
        (VOID)NtasiProgramLineAdmission(Context, FlatIrq, TRUE, FALSE);
    }
    NTASI_QEMU_TRACE(UINT32_C(0xec000000) |
                     (Enabled ? UINT32_C(0x00800000) : 0) |
                     (((ULONG)State->TriggerMode & 1) << 22) |
                     ((Priority & 0xf) << 16) | (FlatIrq & 0xffff));
}

static VOID
NtasiRefreshCachedCarrierAliasStates(PNTASI_AIC_CONTEXT Context)
{
    ULONG Index;

    if (Context == NULL || !Context->Initialized ||
        !Context->CarrierRemoved || gNtasiCarrierStandardStates == NULL ||
        gNtasiCarrierStandardStateCount == 0) {
        return;
    }
    for (Index = 0; Index < Context->Layout.aliases.count; ++Index) {
        const struct ntasi_aic_native_alias *Alias =
            &Context->Layout.aliases.entries[Index];
        INTERRUPT_LINE_STATE State;
        INTERRUPT_LINE Line;
        ULONG StateIndex;
        BOOLEAN CachedEnabled;

        if (Alias->published_gsiv <
            NTASI_NT_26200_CARRIER_STANDARD_MIN) {
            continue;
        }
        StateIndex = Alias->published_gsiv -
                     NTASI_NT_26200_CARRIER_STANDARD_MIN;
        if (StateIndex >= gNtasiCarrierStandardStateCount ||
            !NtasiLineIsValid(Context, Alias->physical_irq)) {
            continue;
        }
        RtlCopyMemory(
            &State,
            (const VOID *)&gNtasiCarrierStandardStates[StateIndex],
            sizeof(State));
        KeMemoryBarrier();
        CachedEnabled =
            (State.Flags & NTASI_LINE_STATE_ENABLED) != 0;
        if (CachedEnabled ==
            NtasiLineIsEnabled(Context, Alias->physical_irq)) {
            continue;
        }
        /*
         * Never let the carrier cache turn OFF a line the native controller
         * was told to enable.  Windows programs an aliased line through
         * whichever controller owns it; for MTP that is us (AppleAicSetLineState
         * logged the enable), and the carrier's entry for that GSIV still holds
         * its stale pre-handoff "disabled".  Reconciling on that stale value
         * masked line 1277 permanently, which is the whole reason keyboard and
         * trackpad died a few seconds into Setup.
         *
         * Enabling from the cache is still allowed -- that is this function's
         * actual job, and the xHCI 1274 case it was written for.
         */
        if (!CachedEnabled &&
            NtasiAtomicLineBitIsSet(gNtasiNativeEnabledLine,
                                    Alias->physical_irq)) {
            NTASI_EOI_FAULT(NTASI_STEP_CARRIER_REFRESH_BLOCKED);
            continue;
        }
        Line.UnitId = NTASI_AIC_UNIT_ID;
        Line.Line = (LONG)Alias->published_gsiv;
        NtasiCaptureCarrierLineState(Context, &Line, &State);
    }
}

static NTSTATUS
AppleAicCarrierSetLineState(PVOID InternalData, INTERRUPT_LINE *Line,
                             INTERRUPT_LINE_STATE *State)
{
    PNTASI_AIC_CONTEXT Context = &gAic;
    NTASI_SET_LINE_STATE SetLineState = (NTASI_SET_LINE_STATE)(ULONG_PTR)
        Context->CarrierSetLineState;
    NTSTATUS Status;

    if (SetLineState == NULL || SetLineState == AppleAicCarrierSetLineState) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Status = SetLineState(InternalData, Line, State);
    if (NT_SUCCESS(Status)) {
        NtasiCaptureCarrierLineState(Context, Line, State);
    }
    return Status;
}

static ULONG NtasiRegisteredU32(PVOID Record, ULONG Offset);

static NTSTATUS
NtasiGraftHighStandardLines(PNTASI_AIC_CONTEXT Context,
                            PLIST_ENTRY Ours,
                            PLIST_ENTRY Carrier)
{
    PLIST_ENTRY AicHead;
    PLIST_ENTRY CarrierHead;
    PLIST_ENTRY Line;
    PLIST_ENTRY AicHardware[NTASI_AIC2_T6020_LINE_RANGE_COUNT] = {0};
    PLIST_ENTRY CarrierStandard = NULL;
    PVOID StateFirst[NTASI_AIC2_T6020_LINE_RANGE_COUNT] = {0};
    PVOID StateEnd[NTASI_AIC2_T6020_LINE_RANGE_COUNT] = {0};
    struct ntasi_aic2_hal_line_range
        Initial[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    struct ntasi_aic2_hal_line_range
        Mature[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    ULONG HardwareCount;
    ULONG ProcessorLocalCount = 0;
    ULONG SoftwareLocalCount = 0;
    ULONG Index;
    ULONG HighMin;
    BOOLEAN HasMsi;

    if (Context == NULL || Ours == NULL || Carrier == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    HasMsi = NtasiHasT6020MsiBank(Context);
    if (HasMsi) {
        if (ntasi_aic2_t6020_build_initial_line_partition(
                NTASI_AIC_REGISTRATION_UNIT_ID, Initial,
                NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        HardwareCount = NTASI_AIC2_T6020_LINE_RANGE_COUNT;
    } else {
        RtlZeroMemory(&Initial[0], sizeof(Initial[0]));
        Initial[0].controller_id = NTASI_AIC_REGISTRATION_UNIT_ID;
        Initial[0].min_line = NTASI_AIC_FIRST_STANDARD_LINE;
        Initial[0].max_line = Context->Layout.nr_irq;
        Initial[0].type = NTASI_AIC2_HAL_LINE_STANDARD_PIN;
        Initial[0].subtype = NTASI_AIC2_HAL_LINE_SUBTYPE_NONE;
        Initial[0].controller_id_for_output =
            NTASI_AIC_REGISTRATION_UNIT_ID;
        Initial[0].gsi_base = NTASI_AIC_FIRST_STANDARD_LINE;
        HardwareCount = 1;
    }
    AicHead = (PLIST_ENTRY)((UCHAR *)Ours +
                            NTASI_REGISTERED_LINE_LIST_OFFSET);
    CarrierHead = (PLIST_ENTRY)((UCHAR *)Carrier +
                                NTASI_REGISTERED_LINE_LIST_OFFSET);
    for (Line = AicHead->Flink; Line != AicHead; Line = Line->Flink) {
        ULONG Type;

        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Type = NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);
        if (Type == InterruptLineStandardPin || Type == InterruptLineMsi) {
            BOOLEAN Matched = FALSE;

            for (Index = 0; Index < HardwareCount; ++Index) {
                if (Type == Initial[Index].type &&
                    NtasiRegisteredU32(
                        Line, NTASI_REGISTERED_LINE_MIN_OFFSET) ==
                        Initial[Index].min_line &&
                    NtasiRegisteredU32(
                        Line, NTASI_REGISTERED_LINE_MAX_OFFSET) ==
                        Initial[Index].max_line &&
                    NtasiRegisteredU32(
                        Line, NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) ==
                        Initial[Index].gsi_base) {
                    if (AicHardware[Index] != NULL) {
                        return STATUS_DEVICE_CONFIGURATION_ERROR;
                    }
                    AicHardware[Index] = Line;
                    Matched = TRUE;
                    break;
                }
            }
            if (!Matched ||
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
                    NTASI_AIC_REGISTRATION_UNIT_ID) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        } else if (Type == InterruptLineProcessorLocal) {
            ProcessorLocalCount += 1;
        } else if (Type == InterruptLineSoftwareOnlyProcessorLocal) {
            SoftwareLocalCount += 1;
        } else {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (ProcessorLocalCount != 1 || SoftwareLocalCount != 1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        if (AicHardware[Index] == NULL) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    for (Line = CarrierHead->Flink; Line != CarrierHead;
         Line = Line->Flink) {
        ULONG Type;

        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Type = NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);
        if (HasMsi && Type == InterruptLineMsi) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (Type == InterruptLineStandardPin) {
            if (CarrierStandard != NULL) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            CarrierStandard = Line;
        }
    }
    if (CarrierStandard == NULL ||
        NtasiRegisteredU32(
            CarrierStandard, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
            NTASI_AIC_UNIT_ID ||
        NtasiRegisteredU32(CarrierStandard,
                           NTASI_REGISTERED_LINE_MIN_OFFSET) !=
            NTASI_NT_26200_CARRIER_STANDARD_MIN ||
        NtasiRegisteredU32(CarrierStandard,
                           NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) !=
            NTASI_NT_26200_CARRIER_STANDARD_MIN) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    HighMin = NtasiRegisteredU32(
        CarrierStandard, NTASI_REGISTERED_LINE_MAX_OFFSET);
    if ((HighMin != NTASI_NT_26200_QEMU_STANDARD_MAX &&
         HighMin != NTASI_NT_26200_HARDWARE_STANDARD_MAX) ||
        HighMin >= Context->Layout.nr_irq ||
        (HasMsi && HighMin != NTASI_AIC2_T6020_CARRIER_MAX)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlCopyMemory(Mature, Initial,
                  (SIZE_T)HardwareCount * sizeof(Mature[0]));
    if (HasMsi) {
        if (ntasi_aic2_t6020_graft_line_partition(
                Mature, HardwareCount, HighMin, NTASI_AIC_UNIT_ID) != 0) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    } else {
        if (HighMin < Mature[0].min_line || HighMin >= Mature[0].max_line) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Mature[0].controller_id = NTASI_AIC_UNIT_ID;
        Mature[0].min_line = HighMin;
        Mature[0].gsi_base = HighMin;
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        SIZE_T ExpectedBytes =
            (SIZE_T)(Initial[Index].max_line - Initial[Index].min_line) *
            NTASI_REGISTERED_LINE_STATE_SIZE;

        StateFirst[Index] = NtasiRegisteredPointer(
            AicHardware[Index], NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET);
        StateEnd[Index] = NtasiRegisteredPointer(
            AicHardware[Index], NTASI_REGISTERED_LINE_STATE_END_OFFSET);
        if (StateFirst[Index] == NULL || StateEnd[Index] == NULL ||
            (ULONG_PTR)StateEnd[Index] < (ULONG_PTR)StateFirst[Index] ||
            (SIZE_T)((ULONG_PTR)StateEnd[Index] -
                     (ULONG_PTR)StateFirst[Index]) != ExpectedBytes) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (HighMin < Initial[0].min_line ||
        HighMin >= Initial[0].max_line) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * Unit 0 already owns its platform-specific mature standard range. Move
     * every non-overlapping AIC hardware record onto it before Windows freezes
     * its interrupt-resource arbiter.  T6020 moves [1024,1672), the separate
     * V2m MSI bank [1672,1704), and [1704,1961); J316s/QEMU keeps its original
     * single high-standard-tail behavior. Advancing only the first standard
     * record's state-array base retains HalpInterruptRegisterLine's allocation
     * without inventing or widening line state.
     */
    for (Index = 0; Index < HardwareCount; ++Index) {
        PLIST_ENTRY Hardware = AicHardware[Index];

        Hardware->Blink->Flink = Hardware->Flink;
        Hardware->Flink->Blink = Hardware->Blink;
        if (Index == 0) {
            SIZE_T SkippedStateBytes =
                (SIZE_T)(HighMin - Initial[0].min_line) *
                NTASI_REGISTERED_LINE_STATE_SIZE;

            *(PVOID *)((UCHAR *)Hardware +
                       NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET) =
                (PVOID)((UCHAR *)StateFirst[0] + SkippedStateBytes);
        }
        *(volatile ULONG *)((UCHAR *)Hardware +
                            NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) =
            NTASI_AIC_UNIT_ID;
        *(volatile ULONG *)((UCHAR *)Hardware +
                            NTASI_REGISTERED_LINE_MIN_OFFSET) =
            Mature[Index].min_line;
        *(volatile ULONG *)((UCHAR *)Hardware +
                            NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) =
            Mature[Index].gsi_base;
        Hardware->Flink = CarrierHead;
        Hardware->Blink = CarrierHead->Blink;
        CarrierHead->Blink->Flink = Hardware;
        CarrierHead->Blink = Hardware;
    }
    KeMemoryBarrier();
    for (Index = 0; Index < HardwareCount; ++Index) {
        PVOID MatureStateFirst = NtasiRegisteredPointer(
            AicHardware[Index], NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET);
        SIZE_T ExpectedBytes =
            (SIZE_T)(Mature[Index].max_line - Mature[Index].min_line) *
            NTASI_REGISTERED_LINE_STATE_SIZE;

        if (NtasiRegisteredU32(
                AicHardware[Index],
                NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
                NTASI_AIC_UNIT_ID ||
            NtasiRegisteredU32(
                AicHardware[Index], NTASI_REGISTERED_LINE_MIN_OFFSET) !=
                Mature[Index].min_line ||
            NtasiRegisteredU32(
                AicHardware[Index], NTASI_REGISTERED_LINE_MAX_OFFSET) !=
                Mature[Index].max_line ||
            NtasiRegisteredU32(
                AicHardware[Index], NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) !=
                Mature[Index].gsi_base ||
            NtasiRegisteredU32(
                AicHardware[Index], NTASI_REGISTERED_LINE_TYPE_OFFSET) !=
                Mature[Index].type ||
            MatureStateFirst == NULL ||
            (ULONG_PTR)StateEnd[Index] < (ULONG_PTR)MatureStateFirst ||
            (SIZE_T)((ULONG_PTR)StateEnd[Index] -
                     (ULONG_PTR)MatureStateFirst) != ExpectedBytes) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiParkAicController(PNTASI_AIC_CONTEXT Context, PVOID CarrierInternalData)
{
    PLIST_ENTRY Ours;
    PLIST_ENTRY Carrier;
    PLIST_ENTRY Head;
    PLIST_ENTRY Previous;
    PLIST_ENTRY Next;
    NTASI_SET_LINE_STATE *CarrierSetLineStateSlot;

    Ours = (PLIST_ENTRY)Context->LookupController(
        NTASI_AIC_REGISTRATION_UNIT_ID);
    Carrier = (PLIST_ENTRY)Context->LookupController(NTASI_AIC_UNIT_ID);
    Head = Ours != NULL
        ? (Ours->Flink != Carrier ? Ours->Flink : Ours->Blink)
        : NULL;
    NTASI_QEMU_TRACE(UINT32_C(0xdc000000) |
                     (Ours != NULL ? UINT32_C(1) : 0) |
                     (Carrier != NULL ? UINT32_C(2) : 0) |
                     (Head != NULL ? UINT32_C(4) : 0));
    NTASI_QEMU_TRACE(UINT32_C(0xdc100000) |
                     ((ULONG)*Context->ControllerCount & UINT32_C(0xffff)));
    if (Ours != NULL && Carrier != NULL && Head != NULL) {
        ULONG Relations = 0;

        Relations |= Head->Flink == Ours ? UINT32_C(1) : 0;
        Relations |= Head->Flink == Carrier ? UINT32_C(2) : 0;
        Relations |= Head->Blink == Ours ? UINT32_C(4) : 0;
        Relations |= Head->Blink == Carrier ? UINT32_C(8) : 0;
        Relations |= Ours->Flink == Head ? UINT32_C(0x10) : 0;
        Relations |= Ours->Flink == Carrier ? UINT32_C(0x20) : 0;
        Relations |= Ours->Blink == Head ? UINT32_C(0x40) : 0;
        Relations |= Ours->Blink == Carrier ? UINT32_C(0x80) : 0;
        Relations |= Carrier->Flink == Head ? UINT32_C(0x100) : 0;
        Relations |= Carrier->Flink == Ours ? UINT32_C(0x200) : 0;
        Relations |= Carrier->Blink == Head ? UINT32_C(0x400) : 0;
        Relations |= Carrier->Blink == Ours ? UINT32_C(0x800) : 0;
        NTASI_QEMU_TRACE(UINT32_C(0xdc200000) | Relations);
        NTASI_QEMU_TRACE(
            UINT32_C(0xdc300000) |
            (NtasiRegisteredPointer(
                 Ours, NTASI_REGISTERED_INTERNAL_DATA_OFFSET) == Context
                 ? UINT32_C(1)
                 : 0) |
            (NtasiRegisteredInitializeIo(Ours) == AppleAicInitializeIoUnit
                 ? UINT32_C(2)
                 : 0) |
            (NtasiRegisteredInitializeLocal(Carrier) ==
                     AppleAicDelayedGicInitializeLocalUnit
                 ? UINT32_C(4)
                 : 0) |
            (NtasiRegisteredPointer(
                 Carrier, NTASI_REGISTERED_INTERNAL_DATA_OFFSET) ==
                     CarrierInternalData
                 ? UINT32_C(8)
                 : 0));
        NTASI_QEMU_TRACE(
            UINT32_C(0xdc400000) |
            NtasiRegisteredU32(Carrier,
                               NTASI_REGISTERED_KNOWN_TYPE_OFFSET));
    }
    if (Ours == NULL || Carrier == NULL || Ours == Carrier || Head == NULL ||
        Head == Ours || Head == Carrier ||
        (Head->Flink != Ours && Head->Flink != Carrier) ||
        (Head->Blink != Ours && Head->Blink != Carrier) ||
        (Ours->Flink != Head && Ours->Flink != Carrier) ||
        (Ours->Blink != Head && Ours->Blink != Carrier) ||
        (Carrier->Flink != Head && Carrier->Flink != Ours) ||
        (Carrier->Blink != Head && Carrier->Blink != Ours) ||
        NtasiRegisteredPointer(Ours,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
            Context ||
        NtasiRegisteredInitializeIo(Ours) != AppleAicInitializeIoUnit ||
        NtasiRegisteredInitializeLocal(Carrier) !=
            AppleAicDelayedGicInitializeLocalUnit ||
        NtasiRegisteredSetLineState(Carrier) == NULL ||
        (Context->GicLineHookInstalled &&
         NtasiRegisteredSetLineState(Carrier) !=
             AppleAicCarrierSetLineState) ||
        Context->CarrierSetLineState == NULL ||
        NtasiRegisteredPointer(Carrier,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
            CarrierInternalData ||
        NtasiRegisteredU32(Carrier, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
            InterruptControllerGicV3 ||
        *Context->ControllerCount != 2) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /*
     * Keep the carrier fully operational while Windows materializes its fixed
     * interrupt routing, but observe each successful state change.  Windows
     * does not replay those states when the mature Unit-0 record is converted
     * to AIC later, so this is the only lossless handoff boundary.
     */
    CarrierSetLineStateSlot =
        (NTASI_SET_LINE_STATE *)((UCHAR *)Carrier +
                                 NTASI_REGISTERED_SET_LINE_STATE_OFFSET);
    if (*CarrierSetLineStateSlot != AppleAicCarrierSetLineState) {
        Context->CarrierSetLineState =
            (PVOID)(ULONG_PTR)*CarrierSetLineStateSlot;
        KeMemoryBarrier();
        *CarrierSetLineStateSlot = AppleAicCarrierSetLineState;
        KeMemoryBarrier();
        NTASI_QEMU_TRACE(UINT32_C(0xed000001));
    } else {
        NTSTATUS Status = NtasiSetGicLineHook(Context, FALSE);

        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        NTASI_QEMU_TRACE(UINT32_C(0xed000002));
    }
    if (NtasiRegisteredSetLineState(Carrier) !=
        AppleAicCarrierSetLineState) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Previous = Ours->Blink;
    Next = Ours->Flink;
    Previous->Flink = Next;
    Next->Blink = Previous;
    Ours->Flink = Ours;
    Ours->Blink = Ours;
    KeMemoryBarrier();
    if (InterlockedDecrement(Context->ControllerCount) != 1 ||
        Context->LookupController(NTASI_AIC_UNIT_ID) != Carrier ||
        Context->LookupController(NTASI_AIC_REGISTRATION_UNIT_ID) != NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->CarrierInternalData = CarrierInternalData;
    Context->CarrierInitializeLocalUnit =
        (PVOID)(ULONG_PTR)(Context->KernelBase +
                          NTASI_NT_26200_GIC3_INITIALIZE_LOCAL_RVA);
    Context->DeferredOurs = Ours;
    Context->DeferredCarrier = Carrier;
    Context->DeferredListHead = Head;
    Context->DeferredCarrierHandoff = TRUE;
    NTASI_QEMU_TRACE(UINT32_C(0xdb000001));
    return STATUS_SUCCESS;
}

static NTSTATUS NtasiFinishDeferredGicHandoff(PNTASI_AIC_CONTEXT Context)
{
    PLIST_ENTRY Ours = (PLIST_ENTRY)Context->DeferredOurs;
    PLIST_ENTRY Carrier = (PLIST_ENTRY)Context->DeferredCarrier;
    PLIST_ENTRY Head = (PLIST_ENTRY)Context->DeferredListHead;
    PLIST_ENTRY CarrierLineHead;
    PLIST_ENTRY LineHead;
    PLIST_ENTRY Line;
    PLIST_ENTRY NextLine;
    PVOID volatile *SelectedController =
        (PVOID volatile *)(Context->KernelBase +
                           NTASI_NT_26200_INTERRUPT_CONTROLLER_RVA);
    PVOID volatile *SelectedIpiLines =
        (PVOID volatile *)(Context->KernelBase +
                           NTASI_NT_26200_INTERRUPT_IPI_LINES_RVA);
    PVOID CachedIpiLines;
    PVOID CarrierStandardLines = NULL;
    PVOID AicHardwareLines[NTASI_AIC2_T6020_LINE_RANGE_COUNT] = {0};
    PVOID AicIpiLines = NULL;
    struct ntasi_aic2_hal_line_range
        ExpectedHardware[NTASI_AIC2_T6020_LINE_RANGE_COUNT];
    ULONG HardwareCount;
    ULONG HighMin;
    ULONG LineCount;
    ULONG MovedLineCount = 0;
    ULONG Index;
    PVOID CarrierStateFirst;
    PVOID CarrierStateEnd;
    BOOLEAN HasMsi;

    if (!Context->DeferredCarrierHandoff || Ours == NULL || Carrier == NULL ||
        Ours == Carrier || Head == NULL || Head == Ours || Head == Carrier ||
        Head->Flink != Carrier || Head->Blink != Carrier ||
        Carrier->Flink != Head || Carrier->Blink != Head ||
        Ours->Flink != Ours || Ours->Blink != Ours ||
        NtasiRegisteredPointer(Ours,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
            Context ||
        NtasiRegisteredInitializeIo(Ours) != AppleAicInitializeIoUnit ||
        (NtasiRegisteredU32(Ours, NTASI_REGISTERED_CAPABILITIES_OFFSET) &
         NTASI_INTERRUPT_CAP_GENERATE_MESSAGE) != 0 ||
        NtasiRegisteredU32(Carrier, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
            InterruptControllerGicV3 ||
        NtasiRegisteredSetLineState(Carrier) !=
            AppleAicCarrierSetLineState ||
        *SelectedController != Carrier ||
        *Context->ControllerCount != 1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    CarrierLineHead = (PLIST_ENTRY)((UCHAR *)Carrier +
                                    NTASI_REGISTERED_LINE_LIST_OFFSET);
    HasMsi = NtasiHasT6020MsiBank(Context);
    for (Line = CarrierLineHead->Flink; Line != CarrierLineHead;
         Line = Line->Flink) {
        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_TYPE_OFFSET) ==
            InterruptLineStandardPin &&
            NtasiRegisteredU32(Line, NTASI_REGISTERED_LINE_MIN_OFFSET) ==
                NTASI_NT_26200_CARRIER_STANDARD_MIN) {
            if (CarrierStandardLines != NULL) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            CarrierStandardLines = Line;
        }
    }
    if (CarrierStandardLines == NULL ||
        NtasiRegisteredU32(
            CarrierStandardLines,
            NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) != NTASI_AIC_UNIT_ID ||
        NtasiRegisteredU32(
            CarrierStandardLines, NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) !=
            NTASI_NT_26200_CARRIER_STANDARD_MIN) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    HighMin = NtasiRegisteredU32(
        CarrierStandardLines, NTASI_REGISTERED_LINE_MAX_OFFSET);
    if ((HighMin != NTASI_NT_26200_QEMU_STANDARD_MAX &&
         HighMin != NTASI_NT_26200_HARDWARE_STANDARD_MAX) ||
        HighMin >= Context->Layout.nr_irq ||
        (HasMsi && HighMin != NTASI_AIC2_T6020_CARRIER_MAX)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    CarrierStateFirst = NtasiRegisteredPointer(
        CarrierStandardLines, NTASI_REGISTERED_LINE_STATE_FIRST_OFFSET);
    CarrierStateEnd = NtasiRegisteredPointer(
        CarrierStandardLines, NTASI_REGISTERED_LINE_STATE_END_OFFSET);
    if (CarrierStateFirst == NULL || CarrierStateEnd == NULL ||
        (ULONG_PTR)CarrierStateEnd < (ULONG_PTR)CarrierStateFirst ||
        (ULONG_PTR)CarrierStateEnd - (ULONG_PTR)CarrierStateFirst !=
            (ULONG_PTR)(HighMin - NTASI_NT_26200_CARRIER_STANDARD_MIN) *
                sizeof(INTERRUPT_LINE_STATE)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (HasMsi) {
        if (ntasi_aic2_t6020_build_initial_line_partition(
                NTASI_AIC_REGISTRATION_UNIT_ID, ExpectedHardware,
                NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0 ||
            ntasi_aic2_t6020_graft_line_partition(
                ExpectedHardware, NTASI_AIC2_T6020_LINE_RANGE_COUNT,
                HighMin, NTASI_AIC_UNIT_ID) != 0) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        HardwareCount = NTASI_AIC2_T6020_LINE_RANGE_COUNT;
    } else {
        RtlZeroMemory(&ExpectedHardware[0], sizeof(ExpectedHardware[0]));
        ExpectedHardware[0].controller_id = NTASI_AIC_UNIT_ID;
        ExpectedHardware[0].min_line = HighMin;
        ExpectedHardware[0].max_line = Context->Layout.nr_irq;
        ExpectedHardware[0].type = NTASI_AIC2_HAL_LINE_STANDARD_PIN;
        ExpectedHardware[0].subtype = NTASI_AIC2_HAL_LINE_SUBTYPE_NONE;
        ExpectedHardware[0].controller_id_for_output =
            NTASI_AIC_REGISTRATION_UNIT_ID;
        ExpectedHardware[0].gsi_base = HighMin;
        HardwareCount = 1;
    }
    for (Line = CarrierLineHead->Flink; Line != CarrierLineHead;
         Line = Line->Flink) {
        ULONG Type = NtasiRegisteredU32(
            Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);
        BOOLEAN Matched = FALSE;

        if (Line == CarrierStandardLines ||
            (Type != InterruptLineStandardPin && Type != InterruptLineMsi)) {
            continue;
        }
        for (Index = 0; Index < HardwareCount; ++Index) {
            if (Type == ExpectedHardware[Index].type &&
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_MIN_OFFSET) ==
                    ExpectedHardware[Index].min_line &&
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_MAX_OFFSET) ==
                    ExpectedHardware[Index].max_line &&
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_GSI_BASE_OFFSET) ==
                    ExpectedHardware[Index].gsi_base &&
                NtasiRegisteredU32(
                    Line, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) ==
                    NTASI_AIC_UNIT_ID) {
                if (AicHardwareLines[Index] != NULL) {
                    return STATUS_DEVICE_CONFIGURATION_ERROR;
                }
                AicHardwareLines[Index] = Line;
                Matched = TRUE;
                break;
            }
        }
        if (!Matched) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        if (AicHardwareLines[Index] == NULL) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    LineHead = (PLIST_ENTRY)((UCHAR *)Ours +
                             NTASI_REGISTERED_LINE_LIST_OFFSET);
    CachedIpiLines = *SelectedIpiLines;
    LineCount = 0;
    for (Line = LineHead->Flink; Line != LineHead; Line = Line->Flink) {
        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line ||
            NtasiRegisteredU32(
                Line, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
                NTASI_AIC_REGISTRATION_UNIT_ID ||
            ++LineCount > 8) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (NtasiRegisteredU32(
                Line, NTASI_REGISTERED_LINE_TYPE_OFFSET) ==
                   InterruptLineSoftwareOnlyProcessorLocal) {
            if (AicIpiLines != NULL) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            AicIpiLines = Line;
        }
    }
    if (LineCount != 2 || AicIpiLines == NULL ||
        CachedIpiLines == NULL ||
        CachedIpiLines == AicIpiLines ||
        NtasiRegisteredU32(
            CachedIpiLines, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
            NTASI_AIC_UNIT_ID ||
        NtasiRegisteredU32(CachedIpiLines,
                           NTASI_REGISTERED_LINE_MIN_OFFSET) !=
            NTASI_NT_26200_CARRIER_IPI_MIN ||
        (NtasiRegisteredU32(CachedIpiLines,
                            NTASI_REGISTERED_LINE_TYPE_OFFSET) !=
             InterruptLineSoftwareOnly &&
         NtasiRegisteredU32(CachedIpiLines,
                            NTASI_REGISTERED_LINE_TYPE_OFFSET) !=
             InterruptLineSoftwareOnlyProcessorLocal) ||
        NtasiRegisteredU32(CachedIpiLines,
                           NTASI_REGISTERED_LINE_MAX_OFFSET) <
            NTASI_AIC_IPI_LINE_COUNT ||
        NtasiRegisteredU32(AicIpiLines, NTASI_REGISTERED_LINE_MIN_OFFSET) !=
            NTASI_AIC_LINE_FAST_IPI ||
        NtasiRegisteredU32(AicIpiLines, NTASI_REGISTERED_LINE_MAX_OFFSET) !=
            NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    /*
     * Windows has already materialized GIC-derived fixed-line/remap state by
     * the time the last AP completes.  Replacing the registered record loses
     * that mature state before boot-storage connects its interrupt.  Preserve
     * the Unit-0 record and standard-line descriptors as the Windows-facing
     * compatibility object, but replace every callback and its private data
     * atomically with AIC.  Thus no GIC callback can execute after handoff.
     *
     * The non-overlapping AIC hardware records were moved onto Unit 0 while
     * the controller was parked, before PnP froze its resource arbiters.  On
     * T6020 that includes both standard tails and the independent MSI bank.
     * Move only the Apple processor-local descriptor here.  The carrier's
     * software-only [0, 8) descriptor already owns Windows' initialized IPI
     * vectors and priorities.  Keep that mature descriptor and translate its
     * conventional line numbers at the AIC callback boundary; moving the new
     * Apple sentinel descriptor would replace HalpInterruptIpiLines with an
     * all-zero state array after HalpInterruptInitializeIpis has run.
     */
    for (Line = LineHead->Flink; Line != LineHead; Line = NextLine) {
        ULONG Type = NtasiRegisteredU32(
            Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);

        NextLine = Line->Flink;
        if (Type != InterruptLineProcessorLocal) {
            continue;
        }
        Line->Blink->Flink = Line->Flink;
        Line->Flink->Blink = Line->Blink;
        Line->Flink = CarrierLineHead;
        Line->Blink = CarrierLineHead->Blink;
        CarrierLineHead->Blink->Flink = Line;
        CarrierLineHead->Blink = Line;
        *(volatile ULONG *)((UCHAR *)Line +
                            NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) =
            NTASI_AIC_UNIT_ID;
        MovedLineCount += 1;
    }
    if (MovedLineCount != 1) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    for (Index = 0; Index < HardwareCount; ++Index) {
        if (NtasiRegisteredU32(
                AicHardwareLines[Index],
                NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
            NTASI_AIC_UNIT_ID) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    RtlCopyMemory((UCHAR *)Carrier + NTASI_REGISTERED_FUNCTION_TABLE_OFFSET,
                  (UCHAR *)Ours + NTASI_REGISTERED_FUNCTION_TABLE_OFFSET,
                  sizeof(INTERRUPT_FUNCTION_TABLE));
    *(PVOID volatile *)((UCHAR *)Carrier +
                        NTASI_REGISTERED_INTERNAL_DATA_OFFSET) = Context;
    *(volatile ULONG *)((UCHAR *)Carrier +
                        NTASI_REGISTERED_CAPABILITIES_OFFSET) =
        NtasiRegisteredU32(Ours, NTASI_REGISTERED_CAPABILITIES_OFFSET) |
        NTASI_INTERRUPT_CAP_LINE_DISPATCH;
    *SelectedIpiLines = CachedIpiLines;
    gNtasiCarrierStandardStates =
        (volatile INTERRUPT_LINE_STATE *)CarrierStateFirst;
    gNtasiCarrierStandardStateCount =
        HighMin - NTASI_NT_26200_CARRIER_STANDARD_MIN;
    Context->CarrierRemoved = TRUE;
    Context->DeferredCarrierHandoff = FALSE;
    KeMemoryBarrier();
    if (Context->LookupController(NTASI_AIC_UNIT_ID) != Carrier ||
        *SelectedController != Carrier ||
        NtasiRegisteredPointer(Carrier,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
            Context ||
        NtasiRegisteredInitializeIo(Carrier) != AppleAicInitializeIoUnit ||
        (NtasiRegisteredU32(
             Carrier, NTASI_REGISTERED_CAPABILITIES_OFFSET) &
         NTASI_INTERRUPT_CAP_GENERATE_MESSAGE) != 0 ||
        *SelectedIpiLines != CachedIpiLines ||
        Context->LookupController(NTASI_AIC_REGISTRATION_UNIT_ID) != NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    NTASI_MARK(NTASI_STEP_CARRIER_REMOVED);
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiTryFinishDeferredGicHandoff(PNTASI_AIC_CONTEXT Context)
{
    ULONG Expected;
    NTSTATUS Status;

    if (Context == NULL || Context->ProcessorCount == 0 ||
        Context->ProcessorCount > NTASI_AIC_MAX_CPUS) {
        return STATUS_INVALID_PARAMETER;
    }
    Expected = Context->ProcessorCount == 32
        ? MAXULONG
        : (UINT32_C(1) << Context->ProcessorCount) - 1;
    if ((ULONG)Context->InitializedProcessorMask != Expected ||
        !Context->DeferredCarrierHandoff) {
        return STATUS_SUCCESS;
    }
    if (InterlockedCompareExchange(&Context->HandoffStarted, 1, 0) != 0) {
        return STATUS_SUCCESS;
    }

    NTASI_QEMU_TRACE(UINT32_C(0xd4000000) |
                     (NtasiCurrentProcessor(Context) & UINT32_C(0xff)));
    NTASI_QEMU_TRACE(UINT32_C(0xd8000000) |
                     ((ULONG)*Context->ControllerCount & UINT32_C(0xffff)));
    /* Convert and initialize native AIC while IRQ/FIQ remain masked. */
    Status = NtasiFinishDeferredGicHandoff(Context);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    return AppleAicInitializeIoUnit(Context);
}

static ULONG NtasiRegisteredU32(PVOID Record, ULONG Offset)
{
    return *(volatile ULONG *)((UCHAR *)Record + Offset);
}

static NTSTATUS
NtasiRemoveSocEntryCarrier(PNTASI_AIC_CONTEXT Context)
{
    PLIST_ENTRY Ours;
    PLIST_ENTRY Carrier;
    PLIST_ENTRY Head;
    LONG NewCount;

    if (Context->CarrierRemoved) {
        return STATUS_SUCCESS;
    }
    if (Context->LookupController == NULL ||
        Context->ControllerCount == NULL) {
        NTASI_MARK(NTASI_STEP_CARRIER_MISSING);
        return STATUS_NOT_SUPPORTED;
    }

    Ours = (PLIST_ENTRY)Context->LookupController(
        NTASI_AIC_REGISTRATION_UNIT_ID);
    Carrier = (PLIST_ENTRY)Context->LookupController(0);
    if (Ours == NULL || Carrier == NULL || Ours == Carrier) {
        NTASI_MARK(NTASI_STEP_CARRIER_MISSING);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Head = Ours->Blink;

    /*
     * Windows 26100/26200 has no public non-GIC discovery hook. Firmware's
     * FADT OEMID therefore lets the inbox BCM registration satisfy SocEntry,
     * but its hard-coded MMIO callback must never run on Apple hardware.
     * Remove that record only after validating the exact two-entry topology
     * proven by the exact-kernel emulator.
     */
    if (Head == NULL || Head == Ours || Head == Carrier ||
        Head->Flink != Ours || Head->Blink != Carrier ||
        Ours->Flink != Carrier || Carrier->Blink != Ours ||
        Carrier->Flink != Head ||
        NtasiRegisteredPointer(
            Ours, NTASI_REGISTERED_INTERNAL_DATA_OFFSET) != Context ||
        NtasiRegisteredInitializeIo(Ours) != AppleAicInitializeIoUnit ||
        NtasiRegisteredU32(
            Ours, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
            InterruptControllerBcm ||
        NtasiRegisteredU32(Ours, NTASI_REGISTERED_UNIT_ID_OFFSET) !=
            NTASI_AIC_REGISTRATION_UNIT_ID ||
        NtasiRegisteredPointer(
            Carrier, NTASI_REGISTERED_INTERNAL_DATA_OFFSET) == Context ||
        NtasiRegisteredInitializeIo(Carrier) == AppleAicInitializeIoUnit ||
        (NtasiRegisteredU32(
             Carrier, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
             InterruptControllerBcm &&
         NtasiRegisteredU32(
             Carrier, NTASI_REGISTERED_KNOWN_TYPE_OFFSET) !=
             InterruptControllerGicV3) ||
        NtasiRegisteredU32(Carrier, NTASI_REGISTERED_UNIT_ID_OFFSET) != 0 ||
        (NtasiRegisteredU32(Carrier, NTASI_REGISTERED_FLAGS_OFFSET) & 1) != 0 ||
        *Context->ControllerCount != 2) {
        NTASI_MARK(NTASI_STEP_CARRIER_TOPOLOGY);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Ours->Flink = Head;
    Head->Blink = Ours;
    Carrier->Flink = Carrier;
    Carrier->Blink = Carrier;
    KeMemoryBarrier();
    NewCount = InterlockedDecrement(Context->ControllerCount);
    if (NewCount != 1) {
        NTASI_MARK(NTASI_STEP_CARRIER_TOPOLOGY);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    *(volatile ULONG *)((UCHAR *)Ours +
                        NTASI_REGISTERED_CAPABILITIES_OFFSET) =
        NtasiRegisteredU32(Ours, NTASI_REGISTERED_CAPABILITIES_OFFSET) |
        NTASI_INTERRUPT_CAP_LINE_DISPATCH;
    *(volatile ULONG *)((UCHAR *)Ours + NTASI_REGISTERED_UNIT_ID_OFFSET) =
        NTASI_AIC_UNIT_ID;
    KeMemoryBarrier();
    if (Context->LookupController(NTASI_AIC_UNIT_ID) != Ours ||
        Context->LookupController(NTASI_AIC_REGISTRATION_UNIT_ID) != NULL ||
        (NtasiRegisteredU32(Ours, NTASI_REGISTERED_CAPABILITIES_OFFSET) &
         NTASI_INTERRUPT_CAP_LINE_DISPATCH) == 0) {
        NTASI_MARK(NTASI_STEP_CARRIER_TOPOLOGY);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Context->CarrierRemoved = TRUE;
    NTASI_MARK(NTASI_STEP_CARRIER_REMOVED);
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiReplayCarrierLineStates(PNTASI_AIC_CONTEXT Context)
{
    ULONG FlatIrq;
    ULONG Replayed = 0;

    if (Context == NULL || !Context->CarrierLineStateCaptured) {
        return STATUS_SUCCESS;
    }
    for (FlatIrq = 32;
         FlatIrq < Context->Layout.nr_irq; ++FlatIrq) {
        ULONG TargetCpu;
        NTSTATUS Status;

        if (!NtasiLineIsEnabled(Context, FlatIrq)) {
            continue;
        }
        TargetCpu = Context->TargetCpu[FlatIrq];
        if (Context->Layout.has_explicit_target) {
            uint64_t Address;
            volatile ULONG *TargetRegister;

            if (TargetCpu >= Context->Firmware.main_cpu_count ||
                TargetCpu >= 32) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            if (ntasi_aic_native_target_address(&Context->Layout, FlatIrq,
                                                &Address) !=
                NTASI_AIC_NATIVE_OK) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            TargetRegister = NtasiMmio32(Context, Address);
            if (TargetRegister == NULL) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            WRITE_REGISTER_ULONG(TargetRegister, UINT32_C(1) << TargetCpu);
        }
        Status = NtasiProgramLineAdmission(Context, FlatIrq, TRUE, FALSE);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        Replayed += 1;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xee000000) | (Replayed & 0xffff));
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAicInitializeIoUnit(PVOID InternalData)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    volatile UCHAR *Fadt;
    ULONG FlatIrq;
    volatile ULONG *Configuration;
    ULONG Value;
    NTSTATUS Status;

    NTASI_LOG(NTASI_STEP_IOUNIT_ENTER);
    if (Context == NULL || Context->Registers == NULL) {
        NTASI_LOG(NTASI_STEP_IOUNIT_NOTREADY);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Context->Initialized) {
        NTASI_LOG(NTASI_STEP_IOUNIT_ALREADY);
        return NtasiReplayCarrierLineStates(Context);
    }

    /*
     * This is the one safe initialization boundary for state shared by all
     * CPUs. InitializeLocalUnit can run on the BSP after live EVENT delivery
     * has already started, so resetting queues or transport state there would
     * erase an owner underneath its matching EOI.
     */
    NtasiResetForwardingState();
    NtasiResetIpiTransportState();
    RtlZeroMemory(Context->Active, sizeof(Context->Active));
    RtlZeroMemory((PVOID)Context->ActiveDepth,
                  sizeof(Context->ActiveDepth));

    Status = NtasiRemoveSocEntryCarrier(Context);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    if (NTASI_ENABLE_QEMU_MMIO_TRACING) {
        Fadt = (volatile UCHAR *)GetAcpiTable(
            Context->HalExtHandle, UINT32_C(0x50434146), NULL, NULL);
        if (Fadt != NULL) {
            NTASI_QEMU_TRACE(UINT32_C(0xf3000000) |
                             (ULONG)Fadt[10] |
                             ((ULONG)Fadt[11] << 8) |
                             ((ULONG)Fadt[12] << 16));
            NTASI_QEMU_TRACE(UINT32_C(0xf4000000) |
                             (ULONG)Fadt[13] |
                             ((ULONG)Fadt[14] << 8) |
                             ((ULONG)Fadt[15] << 16));
        }
    }

    for (FlatIrq = 0; FlatIrq < Context->Layout.nr_irq; ++FlatIrq) {
        Status = NtasiWriteBank(Context, NTASI_AIC_NATIVE_MASK_SET, FlatIrq);
        if (!NT_SUCCESS(Status)) {
            NTASI_LOG(NTASI_STEP_IOUNIT_BANKFAIL);
            return Status;
        }
        Status = NtasiWriteBank(Context, NTASI_AIC_NATIVE_SW_CLEAR, FlatIrq);
        if (!NT_SUCCESS(Status)) {
            NTASI_LOG(NTASI_STEP_IOUNIT_BANKFAIL);
            return Status;
        }
    }
    if (!Context->CarrierLineStateCaptured) {
        RtlZeroMemory((PVOID)Context->Enabled, sizeof(Context->Enabled));
        RtlZeroMemory(Context->LinePriority, sizeof(Context->LinePriority));
        RtlZeroMemory(Context->TargetCpu, sizeof(Context->TargetCpu));
        if (!Context->Layout.has_explicit_target) {
            RtlFillMemory(Context->TargetCpu, sizeof(Context->TargetCpu),
                          (UCHAR)NTASI_AIC_NO_TARGET_CPU);
        }
    }
    RtlZeroMemory((PVOID)Context->LocalEnabled,
                  sizeof(Context->LocalEnabled));
    RtlZeroMemory((PVOID)Context->PendingIpiMask,
                  sizeof(Context->PendingIpiMask));
    RtlZeroMemory((PVOID)Context->PendingLocalRequestMask,
                  sizeof(Context->PendingLocalRequestMask));
    RtlZeroMemory((PVOID)Context->CurrentPriority,
                  sizeof(Context->CurrentPriority));

    if (!Context->LinesRegistered) {
        Status = NtasiDescribeLines(Context);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        Context->LinesRegistered = TRUE;
    }

    if (Context->Layout.has_global_config) {
        Configuration = NtasiMmio32(
            Context, Context->Layout.global_config_address);
        if (Configuration == NULL) {
            NTASI_LOG(NTASI_STEP_IOUNIT_CFGFAIL);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        Value = READ_REGISTER_ULONG(Configuration);
        WRITE_REGISTER_ULONG(
            Configuration,
            ntasi_aic_native_enable_value(&Context->Layout, Value));
    }
    Context->Initialized = TRUE;
    Status = NtasiReplayCarrierLineStates(Context);
    if (!NT_SUCCESS(Status)) {
        Context->Initialized = FALSE;
        return Status;
    }

    /*
     * Tell the hypervisor the controller is live.
     *
     * On AIC1/AIC2 the CONFIG write above is what m1n1 watches for: seeing
     * CONFIG |= ENABLE arrive from the guest after ExitBootServices is how it
     * knows Windows -- not Mu -- now owns interrupt delivery, and that is when
     * it releases the FIQ-to-AIC-EVENT timer bridge it parked at the handoff.
     *
     * AIC3 has no global CONFIG register.  has_global_config is never set for
     * it, so the block above is skipped and that signal simply does not exist.
     * Measured on J813: every callback installed, ten local units up, progress
     * NTASI_STEP_IOUNIT_OK -- and m1n1 still holding the timer bridge, so
     * Windows got no tick and HAL init died with 0x5C (0x110, _, 0x19,
     * 0xC0000001).  Nothing was racing; the event could never occur.
     *
     * Say it explicitly instead, on the SMC channel already used for timer
     * reposts.  Issued here rather than beside the CONFIG write so it is never
     * earlier than the AIC1/AIC2 trigger: the controller is fully initialized
     * and its carrier line states are replayed by this point.  Harmless on a
     * bare-metal or non-m1n1 host -- an unrecognised leaf SMC is a no-op -- and
     * harmless on AIC2, where m1n1 has already made this transition and reports
     * ALREADY.
     */
    (VOID)NtasiTimerReflectCall(NTASI_TIMER_REFLECT_CALL_CONTROLLER_READY);

    NTASI_LOG(NTASI_STEP_IOUNIT_OK);
    return STATUS_SUCCESS;
}

/*
 * Does any processor actually hold a live active event for this line?
 *
 * gNtasiHardwareLineActive is a derived cache of that fact, and it is only
 * ever cleared by NtasiReleaseHardwareLine -- which runs at EOI and on the two
 * forward-failure paths.  Every other way out of the accept path leaves the
 * bit set, so the cache can outlive its owner.  When it does, the consequence
 * is permanent: the EVENT read auto-masks the source, the claim below fails,
 * the event is dropped, and nothing ever unmasks the line again.
 *
 * Context->Active[][] is the authority, so consult it before treating a failed
 * claim as a real duplicate.  Bounded by the live ActiveDepth per processor,
 * on a path that only runs when a claim has already failed.
 */
static BOOLEAN
NtasiHardwareLineHasLiveOwner(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    ULONG Cpu;

    if (Context == NULL) {
        return TRUE;
    }
    for (Cpu = 0; Cpu < NTASI_AIC_MAX_CPUS; ++Cpu) {
        LONG Depth = Context->ActiveDepth[Cpu];
        LONG Index;

        if (Depth <= 0) {
            continue;
        }
        if (Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
            Depth = (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH;
        }
        for (Index = 0; Index < Depth; ++Index) {
            const struct ntasi_aic_native_active_event *Candidate =
                &Context->Active[Cpu][Index];

            if (Candidate->valid && Candidate->flat_irq == FlatIrq) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

static INTERRUPT_RESULT
AppleAicAcceptAndGetSource(PVOID InternalData, PLONG Line, PULONG Flags)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    struct ntasi_aic_native_active_event *Active;
    struct ntasi_aic_native_begin_result Result;
    LONG Depth;
    ULONG Cpu;
    ULONG IpiClass;
    ULONG RequestedLine;
    ULONG ForwardedRaw = 0;
    ULONG ForwardedIrq = 0;
    volatile ULONG *Event;
    BOOLEAN PoppedClass;
    ULONG Raw;

    if (Context == NULL || Line == NULL || Flags == NULL ||
        !Context->Initialized) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_FATAL);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        if (Context != NULL) {
            Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_ARGUMENTS;
        }
        return InterruptBeginFatalError;
    }
    Cpu = NtasiCurrentProcessor(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_FATAL);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_CPU;
        Context->LastAcceptFatalCpu = Cpu;
        return InterruptBeginFatalError;
    }
    Context->LastAcceptFatalCpu = Cpu;
    Event = NtasiMmio32(Context, Context->Layout.event_address);
    if (Event == NULL) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_FATAL);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_EVENT_MAP;
        return InterruptBeginFatalError;
    }

    /*
     * A late PnP connection may update the carrier's standard-line cache
     * without calling either controller's SetLineState entry point.  In that
     * case there is also no guarantee that Windows changes IRQL afterward,
     * so SetPriority alone cannot discover the new alias.  Accept is the one
     * native callback Windows continues to enter while boot is live.  The
     * alias table is deliberately tiny (two entries on J813), and the helper
     * is a read-only comparison unless a cached state actually changed.
     * Reconcile before EVENT so an already-asserted aliased source is opened
     * during this same interrupt pass.
     */
    NtasiRefreshCachedCarrierAliasStates(Context);

    /* Reading EVENT acknowledges and masks a hardware IRQ. Read exactly once. */
    Raw = READ_REGISTER_ULONG(Event);
    NTASI_AIC_DIAG_INC(gNtasiAicAcceptCount);
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastCpu, Cpu);
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastRaw, Raw);
    switch ((Raw >> 16) & UINT32_C(0xff)) {
    case NTASI_AIC_EVENT_TYPE_HW:
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptHardwareCount);
        break;
    case NTASI_AIC_EVENT_TYPE_IPI:
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptIpiCount);
        break;
    case 0:
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptTimerCount);
        break;
    default:
        break;
    }
    Context->LastAcceptFatalRaw = Raw;
    if ((Raw >> 16) == NTASI_AIC_EVENT_TYPE_HW) {
        NTASI_TRACE_HW_ACCEPT(Raw);
    }
    if ((Raw & UINT32_C(0xffff)) == NTASI_ADMISSION_WATCH_LINE &&
        ((Raw >> 16) & UINT32_C(0xff)) == NTASI_AIC_EVENT_TYPE_HW) {
        InterlockedIncrement(&gNtasiAcceptWatched);
    }
    Depth = Context->ActiveDepth[Cpu];
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastDepth,
                       Depth > 0 ? (ULONG)Depth : 0);
    if (Depth < 0 || Depth >= (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_FATAL);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_DEPTH;
        Context->LastAcceptFatalActiveRaw =
            Depth > 0 && Depth <= (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH
                ? Context->Active[Cpu][Depth - 1].raw_event : 0;
        return InterruptBeginFatalError;
    }
    Active = &Context->Active[Cpu][Depth];
    if (ntasi_aic_native_begin_event(&Context->Layout, Raw, Active,
                               &Result) != NTASI_AIC_NATIVE_OK) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_FATAL);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginFatalError);
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_DECODE;
        Context->LastAcceptFatalActiveRaw =
            Depth > 0 ? Context->Active[Cpu][Depth - 1].raw_event : 0;
        return InterruptBeginFatalError;
    }
    if (((Raw >> 16) & UINT32_C(0xff)) == NTASI_AIC_EVENT_TYPE_HW &&
        Active->valid && !NtasiClaimHardwareLine(Result.flat_irq)) {
        /*
         * A hardware source is auto-masked by its first EVENT read and cannot
         * legitimately acquire a second Windows owner before EOI.  If a stale
         * unmask raced that boundary, keep the original owner and consume this
         * duplicate without publishing another active token.
         *
         * But only when there really is an original owner.  Dropping the event
         * unconditionally is what killed J813 input: the claim bit is a cache
         * that several accept exits leave set without an owner, and once it is
         * stale for a line, EVERY later accept for that line takes this branch
         * -- each one having already auto-masked the source by reading EVENT.
         * The line can then never be delivered again.  That is visible in the
         * v28 trace as exact lockstep between the driver's retry unmasks of
         * line 1277 and this refusal (#28, 49, #29, 49, #30, 49, #31), ending
         * in masked=1 asserted=1 for the rest of the boot.
         *
         * So ask the active stacks, which are the authority.  With a live owner
         * this is a true duplicate and consuming it is correct -- that owner's
         * EOI re-enables the line.  With no owner the bit is stale: drop it and
         * re-admit the source so hardware can retry.  The retry re-enters here
         * and claims cleanly, which bounds the recovery at one extra event and
         * cannot spin.
         */
        *Active = (struct ntasi_aic_native_active_event){0};
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        if (NtasiHardwareLineHasLiveOwner(Context, Result.flat_irq)) {
            NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_CLAIM_DUPLICATE);
        } else {
            (VOID)NtasiReleaseHardwareLine(Result.flat_irq);
            (VOID)NtasiProgramLineAdmission(
                Context, Result.flat_irq, TRUE, TRUE);
            NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_CLAIM_STALE);
        }
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginSpurious);
        return InterruptBeginSpurious;
    }
    /*
     * This output is the controller's acknowledge token, despite the private
     * prototype commonly naming it "Flags".  The inbox GIC implementations
     * return their full IAR value here and the original 26100 AIC reverse-
     * engineering did the same with EVENT.  Windows carries it through the
     * line-dispatch/EOI path, so preserve the hardware value even though the
     * timer dispatch fix ultimately required the correct Apple line namespace
     * and BSP readiness rule as well.
     */
    *Flags = Raw;
    if (Result.kind == NTASI_AIC_NATIVE_BEGIN_SPURIOUS) {
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_SPUR_DECODE);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginSpurious);
        return InterruptBeginSpurious;
    }
    if (Result.kind == NTASI_AIC_NATIVE_BEGIN_IPI) {
        if (Result.ipi_reason != NTASI_AIC_IPI_REASON_OTHER) {
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_SPUR_IPI_CLASS);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
        /*
         * A retried m1n1 transport wake must replay the class that Windows
         * has already accepted.  Do not pop PendingIpiMask here: a same-class
         * send that arrived after the first accept is a distinct NT request
         * and must remain pending until the current transaction commits.
         */
        if (NtasiHasActiveFastIpiToken(Context, Cpu, Depth, Raw)) {
            NTASI_AIC_DIAG_INC(gNtasiAicIpiReplayCount);
            /*
             * m1n1 re-emits the same generation when its EOI deadline
             * expires. The matching IPI token can sit below a nested hardware
             * interrupt, so search the whole bounded live set rather than
             * only its newest token. This is not a second Windows IPI: returning a line here
             * would make Windows EOI the same raw token twice and leave one
             * active slot unretirable.  More importantly, acknowledging the
             * replay here would let m1n1 issue a newer generation while the
             * original Windows token is still active.  Keep the matching
             * transport INFLIGHT and let only that token's controller EOI
             * perform the one physical acknowledge.
             */
            if (!NtasiOwnsFastIpiTransport(Cpu, Raw)) {
                Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_IPI_BEGIN;
                NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_FATAL);
                NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                                   InterruptBeginFatalError);
                return InterruptBeginFatalError;
            }
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, 0);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
        if (!NtasiBeginFastIpiTransport(Cpu, Raw)) {
            /* A different generation cannot own the one transport already
             * represented by this CPU's active IPI token. */
            Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_IPI_BEGIN;
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_FATAL);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginFatalError);
            return InterruptBeginFatalError;
        }
        PoppedClass = FALSE;
        /*
         * A Windows IPI is rendezvous-critical and runs above ordinary device
         * DIRQL.  Never spend its one transport EVENT on a forwarded device
         * line first: the device's KINTERRUPT lock may be held by a processor
         * already waiting in KeIpiGenericCall, which leaves this CPU spinning
         * below the pending IPI and ends in IPI_WATCHDOG_TIMEOUT.  Consume the
         * class before any lower-priority software-owned work; EOI will ring
         * again for the retained local/forward queues.
         */
        if (Result.ipi_carrier) {
            /*
             * A carrier SGI crossed the global CONFIG handoff.  Its NT IPI
             * request queue is real, but it predates this HAL's class bitmap;
             * dispatch it through the generic class-0 software-only line.
             * Coalesce a concurrent native class-0 bit into this dispatch,
             * while leaving every other class for the post-EOI self-ring.
             */
            PoppedClass =
                (InterlockedAnd(&Context->PendingIpiMask[Cpu],
                                ~(LONG)UINT32_C(1)) &
                 (LONG)UINT32_C(1)) != 0;
            IpiClass = 0;
        } else if (NtasiPopPendingIpiClass(Context, Cpu, &IpiClass)) {
            PoppedClass = TRUE;
        } else if (NtasiPopPendingLocalRequest(Context, Cpu,
                                               &RequestedLine)) {
            /*
             * The Apple Fast-IPI is transport only.  Dispatch the exact
             * processor-local timer/PMU line Windows requested and remember
             * it in the active token so a retried transport generation is
             * idempotent until EOI commits it.
             */
            *Active = (struct ntasi_aic_native_active_event){
                .raw_event = Raw,
                .flat_irq = RequestedLine,
                .valid = true,
            };
            Context->ActiveDepth[Cpu] = Depth + 1;
            if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
                Context->MaxActiveDepth = (ULONG)(Depth + 1);
            }
            *Line = (LONG)RequestedLine;
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginLine);
            return InterruptBeginLine;
        } else if (NtasiPopForwardedLine(Cpu, &ForwardedRaw, &ForwardedIrq,
                                         NULL)) {
            ULONG ServiceMask = NtasiLineServiceMask(Context, ForwardedIrq);

            /*
             * A hardware line forwarded here by a processor that has no ISR
             * for its vector.  The source was already acknowledged and
             * auto-masked by that processor's EVENT read; this CPU owns it
             * from now on, so adopt the original hardware token.  EOI
             * therefore matches the hardware branch and performs the real
             * AIC unmask.
             */
            if ((ServiceMask & (UINT32_C(1) << Cpu)) == 0) {
                /*
                 * Affinity or IRQL changed after the producer's snapshot.
                 * Re-forward if another CPU is now eligible; otherwise drop
                 * software ownership and let exact admission keep the source
                 * masked or reopen it for a later hardware retry.
                 */
                if (!NtasiTryForwardOwnedHardwareLine(
                        Context, Cpu, ForwardedRaw, ForwardedIrq,
                        ServiceMask)) {
                    (VOID)NtasiReleaseHardwareLine(ForwardedIrq);
                    (VOID)NtasiProgramLineAdmission(
                        Context, ForwardedIrq, TRUE, TRUE);
                    InterlockedIncrement(&gNtasiForwardDropped);
                }
                (VOID)NtasiCommitFastIpiTransport(Cpu, Raw);
                NtasiRearmPendingWork(Context, Cpu);
                NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_SPUR_AFFINITY);
                NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                                   InterruptBeginSpurious);
                return InterruptBeginSpurious;
            }
            *Active = (struct ntasi_aic_native_active_event){
                .raw_event = ForwardedRaw,
                .flat_irq = ForwardedIrq,
                .valid = true,
            };
            Context->ActiveDepth[Cpu] = Depth + 1;
            if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
                Context->MaxActiveDepth = (ULONG)(Depth + 1);
            }
            /* No IPI-token EOI will follow, so retire this wake here. */
            (VOID)NtasiCommitFastIpiTransport(Cpu, Raw);
            NtasiRearmPendingWork(Context, Cpu);
            *Flags = ForwardedRaw;
            InterlockedIncrement(&gNtasiForwardDispatched);
            *Line = (LONG)ntasi_aic_native_translate_physical_to_published(
                &Context->Layout, ForwardedIrq);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginLine);
            return InterruptBeginLine;
        } else {
            /*
             * Fast-IPI writes are deliberately redundant wake edges.  Two
             * writes of one coalesced class can therefore leave a transport
             * generation after the class bit was consumed by the preceding
             * dispatch.  No controller EOI follows InterruptBeginSpurious,
             * so explicitly retire this classless generation or m1n1 would
             * retry it forever.
             *
             * Retiring the generation also cancels any wake another processor
             * rang while this one was between its own failed pops.  Re-check
             * every queue after the commit and re-ring if any of them became
             * non-empty: the forward queue in particular is filled by a
             * *different* CPU, so a token pushed in that window would
             * otherwise sit unowned until unrelated traffic happened to wake
             * this processor again.  That is the 0x144 signature - XHC1's
             * forwarded line starves while XHC2 keeps generating the churn
             * that eventually delivers it.
             */
            (VOID)NtasiCommitFastIpiTransport(Cpu, Raw);
            NtasiRearmPendingWork(Context, Cpu);
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_SPUR_IPI_EMPTY);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
        if (ntasi_aic_native_begin_ipi_event(Active, Raw,
                                              IpiClass) !=
                NTASI_AIC_NATIVE_OK) {
            /* The validated type/class/empty-Active tuple cannot fail. */
            if (PoppedClass) {
                InterlockedOr(&Context->PendingIpiMask[Cpu],
                              (LONG)(UINT32_C(1) << IpiClass));
            }
            Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_IPI_BEGIN;
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptFatalCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_FATAL);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginFatalError);
            Context->LastAcceptFatalActiveRaw =
                Depth > 0 ? Context->Active[Cpu][Depth - 1].raw_event : 0;
            return InterruptBeginFatalError;
        }
        Context->ActiveDepth[Cpu] = Depth + 1;
        if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
            Context->MaxActiveDepth = (ULONG)(Depth + 1);
        }
        *Line = (LONG)(Context->CarrierRemoved
                           ? NTASI_NT_26200_CARRIER_IPI_MIN + IpiClass
                           : NTASI_AIC_LINE_FAST_IPI + IpiClass);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginLine);
        return InterruptBeginLine;
    }
    /*
     * The 26200 SMP discovery workaround initially describes the architected
     * virtual timer through a one-controller GICv3 topology.  Windows caches
     * that GTDT route as standard line 27 before the last AP replaces the GIC
     * record with AIC.  The physical source is still Apple's virtual-timer
     * FIQ, so bridge only that decoded event to the already-enabled carrier
     * line after the validated handoff.  Hardware AIC IRQ 27 remains a normal
     * hardware event and does not take this path.
     *
     * This is deliberately gated on both the completed carrier handoff and
     * Windows' live line state.  Native firmware paths continue to use the
     * Apple processor-local sentinel directly.
     */
    if (Result.flat_irq == NTASI_AIC_LINE_TIMER_VIRT &&
        Context->CarrierRemoved &&
        NtasiLineIsEnabled(Context, NTASI_GIC_GTDT_VIRTUAL_LINE)) {
        /*
         * HCR.VI can enter while Windows' software priority threshold still
         * blocks the cached line 27.  A physical GIC PPI would remain pending
         * and could not be acknowledged in that state; consuming EVENT(3) and
         * returning the line anyway loses the tick when KiPlayInterrupt
         * declines to dispatch it.  Publish the rare collision before
         * returning spurious.  SetPriority reposts this same live m1n1 timer
         * generation when the threshold drops.  The immediate recheck closes
         * a drop that raced this publication.
         */
        if (!NtasiTimerBridgeIsDeliverable(Context, Cpu)) {
            *Active = (struct ntasi_aic_native_active_event){0};
            InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 1);
            KeMemoryBarrier();
            NtasiTryRepostTimerBridge(Context, Cpu);
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_SPUR_BRIDGE);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
        InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 0);
        NTASI_AIC_DIAG_INC(gNtasiAicBridgeCount);
        *Line = (LONG)NTASI_GIC_GTDT_VIRTUAL_LINE;
        NTASI_QEMU_TRACE(UINT32_C(0xd3000000) |
                         NTASI_GIC_GTDT_VIRTUAL_LINE);
        /*
         * This is a compatibility delivery, not a Windows-owned AIC line.
         * m1n1 has already consumed the native EVENT and owns the timer's
         * HCR/rearm lifetime; Windows dispatches the cached GIC PPI and does
         * not return this raw AIC token through AppleAicEndOfInterrupt.
         *
         * ntasi_aic_native_begin_event() reserved the slot before the bridge
         * was recognized.  Do not publish that reservation or increment the
         * AIC active depth: doing so leaks one token per reflected timer and
         * eventually turns normal initialization into 0x5c at depth 16.
         * Direct native timer/PMU events below retain their real AIC active
         * lifetime and are still completed by the EOI path.
        */
        *Active = (struct ntasi_aic_native_active_event){0};
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginLine);
        return InterruptBeginLine;
    }
    /*
     * A timer/PMU event can already be pending when InitializeIo enables the
     * AIC.  Windows has not necessarily enabled the corresponding
     * processor-local line yet.  Consume that stale hardware event, but do
     * not hand it to the kernel's interrupt dispatcher before SetLineState
     * has made the line live; doing so trips its 0x5c/0x203 readiness check.
     *
     * Do not require InitializeLocalUnit here.  26200 does not invoke that
     * callback for the already-running boot processor, while it does enable
     * the BSP timer through SetLineState before arming it.  Requiring a
     * ProcessorPresent bit therefore acknowledged the first timer EVENT and
     * incorrectly returned InterruptBeginSpurious.
     */
    if (NtasiLineIsProcessorLocal(Result.flat_irq) &&
        !NtasiLineIsEnabled(Context, Result.flat_irq)) {
        /*
         * ntasi_aic_native_begin_event has already reserved the current
         * active slot.  A stale processor-local EVENT is consumed as
         * spurious before incrementing ActiveDepth, so release that slot or
         * the next event at this depth will fail the active-state check.
        */
        *Active = (struct ntasi_aic_native_active_event){0};
        NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_SPUR_LOCAL_OFF);
        NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                           InterruptBeginSpurious);
        return InterruptBeginSpurious;
    }
    /*
     * AIC2/AIC3 have no proven OS-programmable per-IRQ target register, so
     * hardware may hand a peripheral IRQ to any online core.  Windows installs
     * the vector's ISR only on the processors in the interrupt's connection
     * affinity and reports that set to us as SetLineState's ProcessorTarget.
     * Exact 26200 PE disassembly (with the public PDB used only to name entry
     * points) shows KeConnectInterrupt installing the caller-selected per-CPU
     * KINTERRUPT objects before HalpInterruptSetLineState calls this
     * controller.  Neither this callback nor MaxClusterSize can broaden that
     * already-created ISR set.
     * Dispatching here when this CPU is outside that set makes KiPlayInterrupt
     * find a NULL per-CPU ISR slot and bugcheck TRAP_CAUSE_UNKNOWN 0x12
     * (observed on J414s as 0x12 (1, 0xb00, 0, 0) for xHCI line 1274).
     *
     * The source is already acknowledged and auto-masked, so it is safe to
     * hand the token to a processor that can service it and return spurious
     * here: the AIC unmask happens at that processor's EOI.  AIC1 cannot
     * forward away from its programmed TARGET_CPU, but the same check safely
     * defers a stale delivery until that CPU lowers IRQL.
     */
    /*
     * Count the hardware EVENT here, before forwarding: this is the one point
     * every real MSI passes through exactly once, whichever processor ends up
     * dispatching it.  A nonzero count with a zero interrupt count in the
     * driver proves delivery reaches the AIC and dies above it; a zero count
     * with an enabled bank proves the endpoint never wrote the doorbell.
     */
    if (NtasiMsiBankLine(Result.flat_irq)) {
        InterlockedIncrement(&gNtasiMsiEventCount);
        gNtasiMsiEventLastLine = Result.flat_irq;
        if (Cpu < NTASI_AIC_MAX_CPUS) {
            InterlockedOr(&gNtasiMsiEventCpuMask,
                          (LONG)(UINT32_C(1) << Cpu));
        }
    }
    if (Active->valid && !NtasiLineIsProcessorLocal(Result.flat_irq) &&
        Result.flat_irq < NTASI_AIC_MAX_FLAT_IRQS) {
        ULONG ServiceMask = NtasiLineServiceMask(Context, Result.flat_irq);
        ULONG CpuBit = UINT32_C(1) << Cpu;

        if ((ServiceMask & CpuBit) == 0) {
            /*
             * Try every currently serviceable CPU.  A full/contended queue
             * on one processor must not force dispatch on a CPU where Windows
             * installed no ISR or whose current IRQL blocks this line.
             */
            if (NtasiTryForwardOwnedHardwareLine(
                    Context, Cpu, Raw, Result.flat_irq, ServiceMask)) {
                *Active = (struct ntasi_aic_native_active_event){0};
                NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_SPUR_FORWARDED);
                NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                                   InterruptBeginSpurious);
                return InterruptBeginSpurious;
            }

            /*
             * Nobody can own the token now.  Retire this software ownership
             * and program the current admission state exactly.  With no
             * serviceable CPU the line stays priority-masked until a later
             * IRQL drop; if forwarding merely ran out of queue space, it is
             * immediately unmasked so hardware can retry without losing the
             * interrupt.
             */
            (VOID)NtasiReleaseHardwareLine(Result.flat_irq);
            *Active = (struct ntasi_aic_native_active_event){0};
            (VOID)NtasiProgramLineAdmission(
                Context, Result.flat_irq, TRUE, TRUE);
            InterlockedIncrement(&gNtasiForwardDropped);
            NTASI_AIC_DIAG_INC(gNtasiAicAcceptSpuriousCount);
        NTASI_EOI_FAULT(NTASI_STEP_ACCEPT_SPUR_FWD_DROP);
            NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult,
                               InterruptBeginSpurious);
            return InterruptBeginSpurious;
        }
    }
    /*
     * Result.flat_irq is the physical AIC line the hardware EVENT decoded
     * to. Translate it back to the GSIV Windows published (identity when no
     * alias covers it, which is always true for the 0xfffff00x processor-
     * local sentinels: ntasi_aic_native_parse_alias_tail() never admits an
     * alias entry in that namespace, so this is safe to call unconditionally
     * and leaves sentinels untouched by construction).
     */
    *Line = (LONG)ntasi_aic_native_translate_physical_to_published(
        &Context->Layout, Result.flat_irq);
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastLine, (ULONG)*Line);
AcceptLine:
    if (Active->valid) {
        Context->ActiveDepth[Cpu] = Depth + 1;
        if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
            Context->MaxActiveDepth = (ULONG)(Depth + 1);
        }
    }
    NTASI_AIC_DIAG_SET(gNtasiAicAcceptLastResult, InterruptBeginLine);
    return InterruptBeginLine;
}

/*
 * Match a live token against this CPU's active stack.
 *
 * `Token` is whatever Windows handed back to EndOfInterrupt, and there are two
 * candidate values because the two sides of the ABI disagreed:
 *
 *   - the raw AIC EVENT word, which is what this file historically assumed
 *     (see the comment at the completion site below), and
 *   - the *published GSIV*, which is what AcceptAndGetSource actually returned
 *     to Windows through its `Line` out-parameter.
 *
 * The second is what the HAL extension ABI really passes -- INTERRUPT_FUNCTION_
 * TABLE declares `VOID (*EndOfInterrupt)(PVOID, ULONG)` and the kernel fills it
 * with the Gsiv it was dispatched. Accepting both costs one extra comparison
 * and makes the completion path correct under either reading, which matters
 * because getting this wrong is silent: a hardware source is auto-masked by the
 * EVENT read, so an unmatched EOI strands the line forever with no error
 * anywhere. That is exactly how the J813 trackpad died a few seconds into
 * Setup.
 */
static struct ntasi_aic_native_active_event *
NtasiFindActiveEvent(PNTASI_AIC_CONTEXT Context, ULONG Cpu, LONG Depth,
                     ULONG Token, PLONG MatchIndex)
{
    LONG Index;

    if (Context == NULL || MatchIndex == NULL ||
        Cpu >= NTASI_AIC_MAX_CPUS || Depth <= 0 ||
        Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
        return NULL;
    }
    for (Index = Depth - 1; Index >= 0; --Index) {
        struct ntasi_aic_native_active_event *Active =
            &Context->Active[Cpu][Index];

        if (!Active->valid) {
            continue;
        }
        if (Active->raw_event == Token ||
            ntasi_aic_native_translate_physical_to_published(
                &Context->Layout, Active->flat_irq) == Token) {
            *MatchIndex = Index;
            return Active;
        }
    }
    return NULL;
}

static VOID
NtasiRemoveActiveEvent(PNTASI_AIC_CONTEXT Context, ULONG Cpu, LONG Depth,
                       LONG MatchIndex)
{
    LONG Index;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS || Depth <= 0 ||
        Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH || MatchIndex < 0 ||
        MatchIndex >= Depth) {
        return;
    }
    for (Index = MatchIndex; Index < Depth - 1; ++Index) {
        Context->Active[Cpu][Index] = Context->Active[Cpu][Index + 1];
    }
    Context->Active[Cpu][Depth - 1] =
        (struct ntasi_aic_native_active_event){0};
    KeMemoryBarrier();
    Context->ActiveDepth[Cpu] = Depth - 1;
}

static VOID AppleAicEndOfInterrupt(PVOID InternalData, ULONG Token)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    struct ntasi_aic_native_active_event *Active;
    struct ntasi_aic_native_eoi_operation Operation;
    ULONG Cpu;
    ULONG RawEvent;
    ULONG FlatIrq;
    LONG Depth;
    LONG MatchIndex;

    if (Context == NULL) {
        NTASI_EOI_FAULT(NTASI_STEP_EOI_CONTEXT_NULL);
        return;
    }
    NTASI_AIC_DIAG_INC(gNtasiAicEoiCount);
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastRaw, Token);
    NTASI_TRACE_EOI(Token);
    InterlockedIncrement(&gNtasiEoiEntries);
    /*
     * Ask the active stack first, and only then fall back to reading `Token`
     * as a processor-local identity.
     *
     * This order is load-bearing.  The old code tested `((Token >> 16) & 0xff)
     * == 0` up front and returned, on the assumption that Windows hands back
     * the raw AIC EVENT word.  It does not -- it hands back the published GSIV
     * from AcceptAndGetSource's `Line` out-parameter, and every GSIV on this
     * machine is a small integer, so that test was true for *every* hardware
     * completion.  The MTP line was therefore accepted (which auto-masks it in
     * hardware), never completed, and never re-enabled: the trackpad worked for
     * a few seconds at Setup and then died permanently, with ActiveDepth[6]
     * pinned above zero for the rest of the boot.
     *
     * Matching first also preserves the hazard the old comment was really
     * about -- "never let a local EOI pop the top hardware token of a nested
     * peripheral interrupt" -- because a local identity cannot match a live
     * hardware token, so it still cannot pop one.
     */
    Cpu = NtasiCurrentProcessor(Context);
    Depth = (Cpu < NTASI_AIC_MAX_CPUS) ? Context->ActiveDepth[Cpu] : 0;
    MatchIndex = -1;
    Active = NtasiFindActiveEvent(Context, Cpu, Depth, Token, &MatchIndex);
    if (Active == NULL) {
        /*
         * Nothing live on this CPU answers to this token.  A processor-local
         * timer/PMU FIQ identity is the legitimate case: it owns no AIC line
         * and there is nothing to re-enable.  The identities still mark
         * Windows' completion of a reflected generation; m1n1 accepts that
         * request only for (pending && !unread), so a timer write makes the
         * EOI stale and a newer unread generation is preserved.  That
         * generation guard is the distinction the v11 candidate lacked, whose
         * unconditional rearm eventually tripped KiCheckStall with 0x109/0x108.
         */
        /*
         * Identify a processor-local identity BY VALUE, never by the type
         * field of the token.
         *
         * `Token` is the published GSIV, and every GSIV on this machine is a
         * small integer, so `((Token >> 16) & 0xff) == 0` is true for all of
         * them -- MTP's GSIV 995 included.  This branch therefore swallowed
         * every unmatched *hardware* completion: it matched neither identity,
         * did nothing, and returned.  The source had already been auto-masked
         * by the EVENT read, so the line stayed masked for the rest of the
         * boot, and NTASI_STEP_EOI_MISMATCH below could never be reached --
         * which is why it read as zero on every boot and was mistaken for
         * evidence that this path was healthy.
         *
         * This is the same wrong test that v27 removed from the matched path;
         * it survived here.  See NtasiFindActiveEvent.
         */
        if (Token == NTASI_AIC_FIQ_GUEST_PHYS) {
            NTASI_AIC_DIAG_INC(gNtasiAicTimerEoiCount);
            (VOID)NtasiTimerReflectCall(UINT64_C(17));
            return;
        }
        if (Token == NTASI_AIC_FIQ_GUEST_VIRT) {
            NTASI_AIC_DIAG_INC(gNtasiAicTimerEoiCount);
            (VOID)NtasiTimerReflectCall(UINT64_C(18));
            return;
        }
        if (NtasiLineIsProcessorLocal(Token)) {
            NTASI_AIC_DIAG_INC(gNtasiAicTimerEoiCount);
            return;
        }
        if (Cpu >= NTASI_AIC_MAX_CPUS) {
            NTASI_EOI_FAULT(NTASI_STEP_EOI_BAD_CPU);
            return;
        }
        /*
         * An unmatched completion for a real hardware line.  Whatever lost the
         * active entry, the source is masked and nobody else will reopen it:
         * EOI and SetLineState are the only callers of admission, and
         * SetPriority only revisits a line on an IRQL transition that crosses
         * its priority.  Release and re-admit so a dropped completion costs one
         * interrupt instead of the line.
         */
        {
            ULONG MissedIrq =
                ntasi_aic_native_translate_published_to_physical(
                    &Context->Layout, Token);

            if (NtasiLineIsValid(Context, MissedIrq)) {
                (VOID)NtasiReleaseHardwareLine(MissedIrq);
                (VOID)NtasiProgramLineAdmission(Context, MissedIrq, TRUE, TRUE);
            }
        }
        if (Depth <= 0 || Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
            NTASI_AIC_DIAG_INC(gNtasiAicEoiNoDepthCount);
            NTASI_EOI_FAULT(NTASI_STEP_EOI_NO_DEPTH);
            return;
        }
        NTASI_AIC_DIAG_INC(gNtasiAicEoiMismatchCount);
        NTASI_EOI_FAULT(NTASI_STEP_EOI_MISMATCH);
        return;
    }
    /*
     * From here on the authority is the matched event, not the token: the
     * stack holds the real EVENT word whichever of the two values Windows
     * chose to return.
     */
    RawEvent = Active->raw_event;
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastCpu, Cpu);
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastDepth, (ULONG)Depth);
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastExpectedRaw,
                       Context->Active[Cpu][Depth - 1].raw_event);
    /*
     * A matched event that is neither hardware nor IPI owns no line to
     * re-enable, but it does own a slot.  Drain it: leaving it behind is what
     * pins ActiveDepth above zero and makes every later completion on this CPU
     * look nested.
     */
    if (((RawEvent >> 16) & UINT32_C(0xff)) != NTASI_AIC_EVENT_TYPE_HW &&
        ((RawEvent >> 16) & UINT32_C(0xff)) != NTASI_AIC_EVENT_TYPE_IPI) {
        NTASI_AIC_DIAG_INC(gNtasiAicTimerEoiCount);
        NtasiRemoveActiveEvent(Context, Cpu, Depth, MatchIndex);
        if (Token == NTASI_AIC_FIQ_GUEST_PHYS) {
            (VOID)NtasiTimerReflectCall(UINT64_C(17));
        } else if (Token == NTASI_AIC_FIQ_GUEST_VIRT) {
            (VOID)NtasiTimerReflectCall(UINT64_C(18));
        }
        return;
    }
    NTASI_AIC_DIAG_SET(gNtasiAicEoiLastMatchIndex, (ULONG)MatchIndex);
    if (MatchIndex != Depth - 1) {
        NTASI_AIC_DIAG_INC(gNtasiAicEoiOutOfOrderCount);
    }
    /*
     * Fast IPI delivery is a transaction with m1n1.  Accept moved one class
     * out of PendingIpiMask into this per-CPU Active slot; EOI is the only
     * point at which it is safe to acknowledge IPI_SR_EL1 and let m1n1 retire
     * the transport wake.  This leaves a new same-class bit published after
     * accept intact for the next transaction.
     */
    if (((RawEvent >> 16) & UINT32_C(0xff)) ==
            NTASI_AIC_EVENT_TYPE_IPI) {
        if (!NtasiFinishFastIpiTransport(Cpu, RawEvent)) {
            NTASI_AIC_DIAG_INC(gNtasiAicEoiCompleteErrorCount);
            return;
        }
        NtasiRemoveActiveEvent(Context, Cpu, Depth, MatchIndex);
        NTASI_AIC_DIAG_INC(gNtasiAicIpiEoiCount);
        NTASI_AIC_DIAG_INC(gNtasiAicEoiSuccessCount);
        NtasiRearmPendingWork(Context, Cpu);
        return;
    }
    /*
     * `RawEvent` here is the EVENT word off the active stack, not the callback
     * argument.  The argument is the published GSIV -- despite the shape of a
     * GIC's ICC_EOIR write, the HAL extension ABI passes back the Gsiv that
     * AcceptAndGetSource returned through `Line`, not the token it left in
     * `Flags`.  complete_event() requires the real EVENT word (it re-checks
     * both the active match and the type field), so it has to be sourced from
     * the stack.
     */
    FlatIrq = Active->flat_irq;
    if (FlatIrq == NTASI_ADMISSION_WATCH_LINE) {
        InterlockedIncrement(&gNtasiEoiWatchedCompletions);
    }
    if (ntasi_aic_native_complete_event(
            &Context->Layout, Active, RawEvent, FALSE,
            &Operation) != NTASI_AIC_NATIVE_OK) {
        NTASI_AIC_DIAG_INC(gNtasiAicEoiCompleteErrorCount);
        NTASI_EOI_FAULT(NTASI_STEP_EOI_COMPLETE_ERR);
        return;
    }
    NtasiRemoveActiveEvent(Context, Cpu, Depth, MatchIndex);
    if (!NtasiReleaseHardwareLine(FlatIrq)) {
        NTASI_AIC_DIAG_INC(gNtasiAicEoiCompleteErrorCount);
        NTASI_EOI_FAULT(NTASI_STEP_EOI_RELEASE_FAIL);
        return;
    }
    NTASI_AIC_DIAG_INC(gNtasiAicHardwareEoiCount);
    NTASI_AIC_DIAG_INC(gNtasiAicEoiSuccessCount);
    if (!NT_SUCCESS(NtasiProgramLineAdmission(
            Context, FlatIrq, TRUE, TRUE))) {
        NTASI_AIC_DIAG_INC(gNtasiAicEoiCompleteErrorCount);
        NTASI_EOI_FAULT(NTASI_STEP_EOI_ADMISSION_FAIL);
    }
    /* Forwarded hardware work can consume the transport EVENT that was also
     * carrying a Windows IPI class.  Hardware EOI is a second exact point at
     * which it is safe to replace that spent wake opportunity. */
    NtasiRearmPendingWork(Context, Cpu);
}

static NTSTATUS
AppleAicSetLineState(PVOID InternalData, INTERRUPT_LINE *Line,
                      INTERRUPT_LINE_STATE *State)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONG FlatIrq;
    ULONG Cpu;
    ULONG Priority;
    ULONG TargetCpu;
    BOOLEAN Enabled;

    if (Context == NULL || Line == NULL || State == NULL ||
        Line->UnitId != NTASI_AIC_UNIT_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    FlatIrq = (ULONG)Line->Line;
    if (Context->CarrierRemoved && FlatIrq < NTASI_AIC_FIRST_STANDARD_LINE) {
        /*
         * The preserved Unit-0 compatibility record replays its GIC-private
         * output/SGI lines after the callbacks become AIC-owned.  Lines 0-7
         * retain Windows' initialized software-IPI state, but still have no
         * GIC hardware lifetime: AppleAicRequestInterrupt and
         * AppleAicAcceptAndGetSource translate them to native Fast-IPIs.
         */
        return STATUS_SUCCESS;
    }
    if (Context->CarrierRemoved &&
        FlatIrq == NTASI_GIC_GTDT_VIRTUAL_LINE) {
        /*
         * The preserved Unit-0 timer cache still names the architectural
         * virtual timer as GIC PPI 27.  Keep that Windows-visible enable bit,
         * but never treat it as Apple external hardware IRQ 27; the AIC EVENT
         * callback translates the processor-local virtual-timer sentinel.
        */
        Enabled = (State->Flags & NTASI_LINE_STATE_ENABLED) != 0;
        Priority = State->Priority > 15 ? 15 : State->Priority;
        Context->LinePriority[FlatIrq] = (UCHAR)Priority;
        NtasiRememberLineState(Context, FlatIrq, Enabled);
        KeMemoryBarrier();
        Cpu = NtasiCurrentProcessor(Context);
        if (Cpu < NTASI_AIC_MAX_CPUS) {
            if (!Enabled) {
                InterlockedExchange(&gNtasiTimerBridgeDeferred[Cpu], 0);
            } else {
                NtasiTryRepostTimerBridge(Context, Cpu);
            }
        }
        if (Enabled) {
            NTASI_MARK(NTASI_STEP_CARRIER_TIMER_ON);
        }
        return STATUS_SUCCESS;
    }
    if (FlatIrq == NTASI_AIC_LINE_TIMER_PHYS ||
        FlatIrq == NTASI_AIC_LINE_TIMER_VIRT ||
        FlatIrq == NTASI_AIC_LINE_TIMER_SEC ||
        FlatIrq == NTASI_AIC_LINE_TIMER_HYP ||
        FlatIrq == NTASI_AIC_LINE_CPU_PMU_E ||
        FlatIrq == NTASI_AIC_LINE_CPU_PMU) {
        Enabled = (State->Flags & NTASI_LINE_STATE_ENABLED) != 0;
        NtasiRememberLineState(Context, FlatIrq, Enabled);
        if (Enabled) {
            NTASI_MARK(NTASI_STEP_LOCAL_LINE_ON);
        }
        return STATUS_SUCCESS;
    }
    if (FlatIrq >= NTASI_AIC_LINE_FAST_IPI &&
        FlatIrq < NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT) {
        return STATUS_SUCCESS;
    }
    /*
     * Every sentinel/IPI case above has already returned. FlatIrq is
     * definitely a standard AIC hardware line published as a GSIV -- translate
     * it to the physical AIC line the firmware's alias table says it really
     * is before touching any AIC register or the Enabled[]/LinePriority[]/
     * TargetCpu[] arrays below. Identity when the table is empty or has no
     * matching entry.
     */
    FlatIrq = ntasi_aic_native_translate_published_to_physical(
        &Context->Layout, FlatIrq);
    if (!NtasiLineIsValid(Context, FlatIrq)) {
        return STATUS_INVALID_PARAMETER;
    }
    Enabled = (State->Flags & NTASI_LINE_STATE_ENABLED) != 0;
    if (!NtasiLineStateIsExpressible(State, Enabled, FlatIrq)) {
        return STATUS_NOT_SUPPORTED;
    }

    TargetCpu = NTASI_AIC_NO_TARGET_CPU;
    if (Enabled && Context->Layout.has_explicit_target) {
        uint64_t Address;
        int TargetResult;
        volatile ULONG *TargetRegister;

        TargetResult = ntasi_aic_target_resolve_single(
            (uint32_t)State->ProcessorTarget.Target,
            State->ProcessorTarget.u.LogicalCluster.ClusterId,
            State->ProcessorTarget.u.LogicalCluster.ClusterMask,
            (uint32_t)Context->ProcessorPresent,
            NtasiCurrentProcessor(Context), Context->ProcessorCount,
            &TargetCpu);
        if (TargetResult == NTASI_AIC_TARGET_ERR_UNSUPPORTED) {
            return STATUS_NOT_SUPPORTED;
        }
        if (TargetResult != NTASI_AIC_TARGET_OK ||
            TargetCpu >= Context->Firmware.main_cpu_count || TargetCpu >= 32 ||
            ntasi_aic_native_target_address(&Context->Layout, FlatIrq,
                                            &Address) != NTASI_AIC_NATIVE_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        TargetRegister = NtasiMmio32(Context, Address);
        if (TargetRegister == NULL) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        WRITE_REGISTER_ULONG(TargetRegister, UINT32_C(1) << TargetCpu);
    }
    Priority = State->Priority > 15 ? 15 : State->Priority;
    {
        NTSTATUS Status;
        UCHAR PreviousPriority = Context->LinePriority[FlatIrq];
        UCHAR PreviousTarget = Context->TargetCpu[FlatIrq];
        BOOLEAN PreviousEnabled = NtasiLineIsEnabled(Context, FlatIrq);
        BOOLEAN PreviousPriorityMasked = NtasiAtomicLineBitIsSet(
            gNtasiPriorityMasked, FlatIrq);
        LONG PreviousTargetMask =
            FlatIrq < NTASI_AIC_MAX_FLAT_IRQS
                ? gNtasiLineTargetMask[FlatIrq]
                : 0;

        /*
         * Publish the line's bookkeeping BEFORE choosing its mask, not after.
         *
         * AppleAicSetPriority skips a line it cannot yet see as enabled and
         * acts only on a transition across the line's priority.
         * With the publish last, a concurrent IRQL drop on the selected target
         * CPU lands in
         * the window between our mask write and the publish: that pass skips
         * the line because it is not enabled yet, we leave MASK_SET behind
         * because TargetCpu looked busy when we sampled it, and no later
         * transition crosses the same boundary.  The line then stays masked
         * for the life of the boot even though the line is admissible.
         * Publishing first makes the exact admission write below
         * observe the newest per-CPU thresholds and closes that window.
         * That is exactly how xHCI IRQ 1274 ended up asserted in
         * HW_STATE, enabled at priority 11 while its selected target sat at
         * priority 0, and still masked -- so USBXHCI never got an interrupt,
         * enumeration timed out, and boot failed with 0x7b.
         *
         * Publishing first makes the race benign in both directions: a
         * concurrent SetPriority pass either sees the line (and its own write
         * is the current one) or misses it (and the write below is).
         */
        Context->LinePriority[FlatIrq] = (UCHAR)Priority;
        Context->TargetCpu[FlatIrq] = (UCHAR)TargetCpu;
        NtasiRecordLineTarget(Context, FlatIrq, State, Enabled);
        NtasiRememberLineState(Context, FlatIrq, Enabled);
        /*
         * Claim this line for the native controller.  From here on the stale
         * carrier cache must not be allowed to reconcile it away; see
         * gNtasiNativeEnabledLine.
         */
        (VOID)NtasiAtomicLineBitSet(gNtasiNativeEnabledLine, FlatIrq, Enabled);
        KeMemoryBarrier();

        Status = NtasiProgramLineAdmission(Context, FlatIrq, TRUE, FALSE);

        if (!NT_SUCCESS(Status)) {
            /* Roll the publish back so the bookkeeping never claims a state
             * the controller was not actually programmed into. */
            Context->LinePriority[FlatIrq] = PreviousPriority;
            Context->TargetCpu[FlatIrq] = PreviousTarget;
            if (FlatIrq < NTASI_AIC_MAX_FLAT_IRQS) {
                InterlockedExchange(&gNtasiLineTargetMask[FlatIrq],
                                    PreviousTargetMask);
            }
            NtasiRememberLineState(Context, FlatIrq, PreviousEnabled);
            (VOID)NtasiAtomicLineBitSet(gNtasiPriorityMasked, FlatIrq,
                                        PreviousPriorityMasked);
            KeMemoryBarrier();
            return Status;
        }

        if (Enabled && Context->CarrierRemoved &&
            FlatIrq == NTASI_GIC_GTDT_VIRTUAL_LINE) {
            NTASI_MARK(NTASI_STEP_CARRIER_TIMER_ON);
        }
        /*
         * Report the transition, not every call: Windows re-states a line's
         * priority and affinity constantly, and only a change of Enabled can
         * strand a source.  Bounded so a disconnect storm cannot flood the SMC
         * channel or perturb the timing of the path being measured.
         */
        if (PreviousEnabled != Enabled &&
            InterlockedIncrement(&gNtasiLineTransitionCount) <= 64) {
            if (Enabled) {
                gNtasiLastEnabledLine = FlatIrq;
                gNtasiLastEnabledCaller = (ULONGLONG)_ReturnAddress();
                NTASI_LOG(NTASI_STEP_LINE_ENABLE_BASE + FlatIrq);
            } else {
                gNtasiLastDisabledLine = FlatIrq;
                gNtasiLastDisabledCpu = NtasiCurrentProcessor(Context);
                gNtasiLastDisabledCaller = (ULONGLONG)_ReturnAddress();
                NTASI_LOG(NTASI_STEP_LINE_DISABLE_BASE + FlatIrq);
            }
        }
        return Status;
    }
}

static VOID AppleAicSetPriority(PVOID InternalData, ULONG Priority)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONG Cpu;
    ULONG Index;
    ULONG Count;
    ULONG NewPriority;
    ULONG OldPriority;

    /*
     * GIC's callback maps the current Windows IRQL to ICC_PMR.  AIC has no
     * equivalent CPU-wide priority register, so enforce the same admission
     * rule through its per-source mask banks: an enabled source may signal
     * only when its configured interrupt priority is above the current IRQL.
     *
     * This is not optional bookkeeping.  Without it a priority-9 device IRQ
     * can be acknowledged while a priority-13 timer is in service.  Windows
     * quite correctly defers that line, leaving the AIC EVENT token active
     * until replay; repeated lower-priority delivery then starves boot I/O.
     */
    if (Context == NULL || !Context->Initialized) {
        return;
    }
    Cpu = NtasiCurrentProcessor(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        return;
    }
    NewPriority = Priority > 15 ? 15 : Priority;
    OldPriority = (ULONG)InterlockedExchange(
        &Context->CurrentPriority[Cpu], (LONG)NewPriority);
    NTASI_QEMU_TRACE(UINT32_C(0xeb000000) | ((Cpu & 0xff) << 8) |
                     (NewPriority & 0xff));
    /* The carrier cache is Windows' authoritative late-PnP state. Reconcile
     * aliased GSIVs before the normal priority walk so a newly asserted line
     * is admitted on this same transition. */
    NtasiRefreshCachedCarrierAliasStates(Context);
    if (OldPriority == NewPriority) {
        return;
    }
    KeMemoryBarrier();
    if (NewPriority < OldPriority &&
        InterlockedCompareExchange(&gNtasiTimerBridgeDeferred[Cpu], 0, 0) !=
            0) {
        NtasiTryRepostTimerBridge(Context, Cpu);
    }
    Count = (ULONG)gNtasiConnectedLineCount;
    if (Count > NTASI_AIC_MAX_FLAT_IRQS) {
        Count = NTASI_AIC_MAX_FLAT_IRQS;
    }
    for (Index = 0; Index < Count; ++Index) {
        LONG Encoded = gNtasiConnectedLines[Index];
        ULONG FlatIrq;
        ULONG LinePriority;
        BOOLEAN WasAllowed;
        BOOLEAN IsAllowed;

        if (Encoded <= 0) {
            continue;
        }
        FlatIrq = (ULONG)Encoded - 1;
        if (!NtasiHardwareLineIsEnabled(Context, FlatIrq) ||
            (NtasiLineAllowedMask(Context, FlatIrq) &
             (UINT32_C(1) << Cpu)) == 0) {
            continue;
        }
        LinePriority = Context->LinePriority[FlatIrq];
        WasAllowed = LinePriority > OldPriority;
        IsAllowed = LinePriority > NewPriority;
        if (WasAllowed == IsAllowed) {
            continue;
        }
        (VOID)NtasiProgramLineAdmission(Context, FlatIrq, FALSE, FALSE);
    }
}

static NTSTATUS
NtasiPrepareFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                    struct ntasi_aic2_ipi_request *Request)
{
    ULONG Self;

    RtlZeroMemory(Request, sizeof(*Request));
    if (TargetCpu >= Context->ProcessorCount ||
        !NtasiProcessorIsPresent(Context, TargetCpu)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        return STATUS_SUCCESS;
    }
    Self = NtasiCurrentProcessor(Context);
    if (Self >= Context->ProcessorCount) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (ntasi_aic2_build_fast_ipi(Context->Mpidrs[Self],
                                  Context->Mpidrs[TargetCpu], TRUE,
                                  Request) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

static VOID
NtasiIssuePreparedFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                          const struct ntasi_aic2_ipi_request *Request)
{
    if (NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Context->Registers +
                               NTASI_QEMU_IPI_DOORBELL),
            TargetCpu);
        return;
    }
    if (Request->reg == NTASI_AIC2_IPI_LOCAL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 0, 0), Request->value);
    } else {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 0, 1), Request->value);
    }
    _InstructionSynchronizationBarrier();
}

static NTSTATUS
NtasiRingFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu)
{
    struct ntasi_aic2_ipi_request Request;
    NTSTATUS Status;

    /* Retry and forwarding callers already own published work. They still
     * validate and fully construct the request before issuing the wake. */
    Status = NtasiPrepareFastIpi(Context, TargetCpu, &Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    NtasiIssuePreparedFastIpi(Context, TargetCpu, &Request);
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiQueueFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                  ULONG IpiClass)
{
    struct ntasi_aic2_ipi_request Request;
    LONG Bit;
    NTSTATUS Status;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
        IpiClass >= NTASI_AIC_IPI_LINE_COUNT) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = NtasiPrepareFastIpi(Context, TargetCpu, &Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Bit = (LONG)(UINT32_C(1) << IpiClass);
    InterlockedOr(&Context->PendingIpiMask[TargetCpu], Bit);
    /*
     * Fast IPIs are wake edges, not level-triggered interrupt lines. Always
     * ring after publishing, even when this class was already pending. The
     * existing bit may belong to a wake that is already accepted or in flight;
     * suppressing the new edge can strand KeIpiGenericCall indefinitely. The
     * class bitmap may coalesce work, but it must never coalesce the wake.
     *
     * Prepare all fallible state before publication. Once the bit is visible,
     * issuing the precomputed system-register request cannot fail and there is
     * no rollback that can erase a concurrent sender's publication.
     */
    NtasiIssuePreparedFastIpi(Context, TargetCpu, &Request);
    return STATUS_SUCCESS;
}

static BOOLEAN
NtasiPopPendingIpiClass(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                        PULONG IpiClass)
{
    LONG Pending;
    LONG Updated;
    ULONG Index;

    for (;;) {
        Pending = InterlockedCompareExchange(&Context->PendingIpiMask[Cpu],
                                             0, 0);
        if (Pending == 0) {
            return FALSE;
        }
        for (Index = 0; Index < NTASI_AIC_IPI_LINE_COUNT; ++Index) {
            if (((ULONG)Pending & (UINT32_C(1) << Index)) != 0) {
                break;
            }
        }
        if (Index == NTASI_AIC_IPI_LINE_COUNT) {
            return FALSE;
        }
        Updated = Pending & ~(LONG)(UINT32_C(1) << Index);
        if (InterlockedCompareExchange(&Context->PendingIpiMask[Cpu],
                                       Updated, Pending) == Pending) {
            *IpiClass = Index;
            return TRUE;
        }
    }
}

static NTSTATUS
NtasiQueueLocalRequest(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                       ULONG FlatIrq)
{
    struct ntasi_aic2_ipi_request Request;
    ULONG Index;
    LONG Bit;
    NTSTATUS Status;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
        !NtasiLineIsProcessorLocal(FlatIrq)) {
        return STATUS_INVALID_PARAMETER;
    }
    Index = FlatIrq - NTASI_AIC_LINE_TIMER_PHYS;
    if (Index >= 31) {
        return STATUS_INVALID_PARAMETER;
    }
    Status = NtasiPrepareFastIpi(Context, TargetCpu, &Request);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Bit = (LONG)(UINT32_C(1) << Index);
    InterlockedOr(&Context->PendingLocalRequestMask[TargetCpu], Bit);
    /* Processor-local requests use the same level-state/edge-wake contract as
     * Fast IPIs: publish atomically and ring for every request. */
    NtasiIssuePreparedFastIpi(Context, TargetCpu, &Request);
    return STATUS_SUCCESS;
}

static BOOLEAN
NtasiPopPendingLocalRequest(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                            PULONG FlatIrq)
{
    LONG Pending;
    LONG Updated;
    ULONG Index;

    for (;;) {
        Pending = InterlockedCompareExchange(
            &Context->PendingLocalRequestMask[Cpu], 0, 0);
        if (Pending == 0) {
            return FALSE;
        }
        for (Index = 0; Index < 31; ++Index) {
            if (((ULONG)Pending & (UINT32_C(1) << Index)) != 0) {
                break;
            }
        }
        if (Index == 31) {
            return FALSE;
        }
        Updated = Pending & ~(LONG)(UINT32_C(1) << Index);
        if (InterlockedCompareExchange(
                &Context->PendingLocalRequestMask[Cpu], Updated,
                Pending) == Pending) {
            *FlatIrq = NTASI_AIC_LINE_TIMER_PHYS + Index;
            return TRUE;
        }
    }
}

static NTSTATUS
AppleAicRequestInterrupt(PVOID InternalData, INTERRUPT_LINE *Line,
                          INTERRUPT_TARGET *Target, ULONG Unknown,
                          INTERRUPT_LINE *OutputLine)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    BOOLEAN FastIpi;
    BOOLEAN LocalRequest;
    ULONG FlatIrq;
    ULONG IpiClass;
    ULONG Index;
    ULONG Mask;
    ULONG Self;

    if (Context == NULL || Line == NULL || Target == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xc0000000) |
                     ((ULONG)Line->Line & UINT32_C(0x000fffff)));
    NTASI_QEMU_TRACE(UINT32_C(0xc1000000) | (ULONG)Target->Target);
    NTASI_QEMU_TRACE(UINT32_C(0xc4000000) |
                     (Unknown & UINT32_C(0x00ffffff)));
    NTASI_QEMU_TRACE(UINT32_C(0xc5000000) |
                     (Line->UnitId & UINT32_C(0x00ffffff)));
    if (OutputLine != NULL) {
        NTASI_QEMU_TRACE(UINT32_C(0xc6000000) |
                         ((ULONG)OutputLine->Line & UINT32_C(0x000fffff)));
        NTASI_QEMU_TRACE(UINT32_C(0xc7000000) |
                         (OutputLine->UnitId & UINT32_C(0x00ffffff)));
    }
    if (Line->UnitId != NTASI_AIC_UNIT_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    FlatIrq = (ULONG)Line->Line;
    LocalRequest = NtasiLineIsProcessorLocal(FlatIrq);
    FastIpi = FlatIrq >= NTASI_AIC_LINE_FAST_IPI &&
              FlatIrq <
                  NTASI_AIC_LINE_FAST_IPI + NTASI_AIC_IPI_LINE_COUNT;
    IpiClass = FastIpi
        ? FlatIrq - NTASI_AIC_LINE_FAST_IPI
        : 0;
    if (!FastIpi && Context->CarrierRemoved &&
        FlatIrq >= NTASI_NT_26200_CARRIER_IPI_MIN &&
        FlatIrq < NTASI_NT_26200_CARRIER_IPI_MIN +
                      NTASI_AIC_IPI_LINE_COUNT) {
        /*
         * Windows initialized the carrier's conventional software-only
         * [0, 8) states before the native handoff.  Preserve those line
         * identities for kernel dispatch while the request itself travels
         * exclusively through the Apple Fast-IPI transport.
         */
        FastIpi = TRUE;
        IpiClass = FlatIrq - NTASI_NT_26200_CARRIER_IPI_MIN;
    }
    if (!FastIpi && (ULONG)Line->Line == 0 &&
        (Target->Target == InterruptTargetLogicalFlat ||
         Target->Target == InterruptTargetLogicalClustered)) {
        /* Compatibility with a carrier line cache from an interrupted boot. */
        FastIpi = TRUE;
    }
    if (!FastIpi && !LocalRequest) {
        /*
         * A software-triggered assertion of a standard AIC hardware line.
         * Line->Line is still Windows' published GSIV here (the sentinel/IPI
         * cases above have already returned) -- translate before writing the
         * SW_SET bank, matching every other Windows-to-AIC register write.
         */
        return NtasiWriteBank(
            Context, NTASI_AIC_NATIVE_SW_SET,
            ntasi_aic_native_translate_published_to_physical(
                &Context->Layout, (ULONG)Line->Line));
    }

    Self = NtasiCurrentProcessor(Context);
    if (Self >= Context->ProcessorCount) {
        return STATUS_DEVICE_NOT_READY;
    }
    switch (Target->Target) {
    case InterruptTargetSelfOnly:
        return LocalRequest
            ? NtasiQueueLocalRequest(Context, Self, FlatIrq)
            : NtasiQueueFastIpi(Context, Self, IpiClass);
    case InterruptTargetPhysical:
        if (ntasi_aic_target_resolve_physical_mpidr(
                Context->Mpidrs, (ULONG)Context->ProcessorPresent,
                Context->ProcessorCount, Target->u.PhysicalTarget,
                &Index) != NTASI_AIC_TARGET_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        return LocalRequest
            ? NtasiQueueLocalRequest(Context, Index, FlatIrq)
            : NtasiQueueFastIpi(Context, Index, IpiClass);
    case InterruptTargetAllIncludingSelf:
    case InterruptTargetAllExcludingSelf:
        for (Index = 0; Index < Context->ProcessorCount; ++Index) {
            NTSTATUS Status;

            if (!NtasiProcessorIsPresent(Context, Index)) {
                continue;
            }
            if (Target->Target == InterruptTargetAllExcludingSelf &&
                Index == Self) {
                continue;
            }
            Status = LocalRequest
                ? NtasiQueueLocalRequest(Context, Index, FlatIrq)
                : NtasiQueueFastIpi(Context, Index, IpiClass);
            if (!NT_SUCCESS(Status)) {
                return Status;
            }
        }
        return STATUS_SUCCESS;
    case InterruptTargetLogicalFlat:
        Mask = Target->u.LogicalFlatTarget;
        break;
    case InterruptTargetLogicalClustered:
        NTASI_QEMU_TRACE(UINT32_C(0xc2000000) |
                         (Target->u.LogicalCluster.ClusterId &
                          UINT32_C(0x00ffffff)));
        NTASI_QEMU_TRACE(UINT32_C(0xc3000000) |
                         (Target->u.LogicalCluster.ClusterMask &
                          UINT32_C(0x00ffffff)));
        if (ntasi_aic_target_resolve_cluster_mpidr(
                Context->Mpidrs, (ULONG)Context->ProcessorPresent,
                Context->ProcessorCount,
                Target->u.LogicalCluster.ClusterId,
                Target->u.LogicalCluster.ClusterMask,
                &Mask) != NTASI_AIC_TARGET_OK) {
            return STATUS_INVALID_PARAMETER;
        }
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }
    for (Index = 0; Index < Context->ProcessorCount; ++Index) {
        NTSTATUS Status;

        if ((Mask & (UINT32_C(1) << Index)) == 0 ||
            !NtasiProcessorIsPresent(Context, Index)) {
            continue;
        }
        Status = LocalRequest
            ? NtasiQueueLocalRequest(Context, Index, FlatIrq)
            : NtasiQueueFastIpi(Context, Index, IpiClass);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
AppleAicStartProcessor(PVOID InternalData, ULONG ProcessorNumber,
                       PVOID StartContext, ULONG StartContextSize)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;

    UNREFERENCED_PARAMETER(StartContext);
    UNREFERENCED_PARAMETER(StartContextSize);
    if (Context == NULL ||
        ProcessorNumber >= Context->Firmware.main_cpu_count) {
        return STATUS_INVALID_PARAMETER;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xb0000000) | ProcessorNumber);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAicDeinitializeLocalUnit(PVOID InternalData)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONG Cpu;

    if (Context == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    Cpu = NtasiCurrentProcessor(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (!NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 1, 1),
                        NTASI_AIC_IPI_PENDING);
        _InstructionSynchronizationBarrier();
    }
    RtlZeroMemory(&Context->Active[Cpu], sizeof(Context->Active[Cpu]));
    InterlockedExchange(&Context->ActiveDepth[Cpu], 0);
    InterlockedExchange(&Context->LocalEnabled[Cpu], 0);
    Context->Mpidrs[Cpu] = 0;
    InterlockedAnd(&Context->ProcessorPresent,
                   ~(LONG)(UINT32_C(1) << Cpu));
    return STATUS_SUCCESS;
}

static NTSTATUS AppleAicDeinitializeIoUnit(PVOID InternalData)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    volatile ULONG *Configuration;
    ULONG FlatIrq;
    ULONG Value;

    if (Context == NULL || Context->Registers == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    for (FlatIrq = 0; FlatIrq < Context->Layout.nr_irq; ++FlatIrq) {
        (VOID)NtasiWriteBank(Context, NTASI_AIC_NATIVE_MASK_SET, FlatIrq);
        (VOID)NtasiWriteBank(Context, NTASI_AIC_NATIVE_SW_CLEAR, FlatIrq);
    }
    RtlZeroMemory((PVOID)Context->Enabled, sizeof(Context->Enabled));
    RtlZeroMemory((PVOID)Context->LocalEnabled,
                  sizeof(Context->LocalEnabled));
    RtlZeroMemory((PVOID)Context->CurrentPriority,
                  sizeof(Context->CurrentPriority));
    RtlZeroMemory(Context->LinePriority, sizeof(Context->LinePriority));
    RtlZeroMemory(Context->TargetCpu, sizeof(Context->TargetCpu));
    if (!Context->Layout.has_explicit_target) {
        RtlFillMemory(Context->TargetCpu, sizeof(Context->TargetCpu),
                      (UCHAR)NTASI_AIC_NO_TARGET_CPU);
    }
    RtlZeroMemory((PVOID)Context->PendingIpiMask,
                  sizeof(Context->PendingIpiMask));
    RtlZeroMemory((PVOID)Context->PendingLocalRequestMask,
                  sizeof(Context->PendingLocalRequestMask));
    RtlZeroMemory(Context->Active, sizeof(Context->Active));
    RtlZeroMemory((PVOID)Context->ActiveDepth,
                  sizeof(Context->ActiveDepth));
    NtasiResetLineAdmissionState();
    Configuration = Context->Layout.has_global_config
        ? NtasiMmio32(Context, Context->Layout.global_config_address)
        : NULL;
    if (Context->Layout.has_global_config && Configuration != NULL) {
        Value = READ_REGISTER_ULONG(Configuration);
        WRITE_REGISTER_ULONG(
            Configuration,
            Value & ~Context->Layout.global_config_enable_mask);
    }
    Context->Initialized = FALSE;
    return STATUS_SUCCESS;
}

static INTERRUPT_FUNCTION_TABLE gAicFunctions = {
    AppleAicInitializeLocalUnit,
    AppleAicInitializeIoUnit,
    AppleAicSetPriority,
    NULL,
    NULL,
    NULL,
    NULL,
    AppleAicAcceptAndGetSource,
    AppleAicEndOfInterrupt,
    NULL,
    AppleAicSetLineState,
    AppleAicRequestInterrupt,
    AppleAicStartProcessor,
    /*
     * GenerateMessage: deliberately NULL, and it would be dead weight anyway.
     * HalpInterruptGenerateMessage (RVA 0x47da60 on the pinned 26200.8037
     * kernel) only reaches FunctionTable.GenerateMessage when the controller's
     * Capabilities has bit 8 set -- and per nthalext/ntsoc.h that bit is
     * INTERRUPT_CONTROLLER_REQUIRES_INTERRUPT_REMAPPING, not a "generate
     * message" opt-in.  With bit 8 clear it takes the default path:
     *
     *     *MessageAddress = line->MsiAddress                  (verbatim)
     *     *MessageData    = line->MsiData + (Gsiv - line->GsiBase)
     *
     * and HalpAllocateMsiLines (0x47d3a8) sets Gsiv = GsiBase + bitmapIndex,
     * so the data written to the endpoint is exactly MsiData + bitmapIndex.
     * MinLine never enters the formula.  With MsiData = 0 that is the 0..31
     * vector index the APCIE decoder expects.
     */
    NULL,
    NULL,
    NULL,
    NULL,
    AppleAicDeinitializeLocalUnit,
    AppleAicDeinitializeIoUnit,
    NULL, /* QueryAndGetSource */
    AppleAicEndOfInterrupt, /* DeactivateInterrupt */
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

static NTSTATUS NtasiInstallAicController(PNTASI_AIC_CONTEXT Context)
{
    INTERRUPT_INITIALIZATION_BLOCK Initialization;
    PVOID Record;
    NTSTATUS Status;

    if (Context == NULL || Context->ControllerRegistered) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    RtlZeroMemory(&Initialization, sizeof(Initialization));
    Initialization.Header.TableVersion = 1;
    Initialization.Header.TableSize = sizeof(Initialization);
    Initialization.FunctionTable = gAicFunctions;
    Initialization.InternalData = Context;
    Initialization.InternalDataSize = sizeof(*Context);
    Initialization.KnownType = InterruptControllerBcm;
    Initialization.UnitId = NTASI_AIC_REGISTRATION_UNIT_ID;
    /* Keep GENERATE_MESSAGE clear: the T6020 V2m descriptor is sufficient. */
    Initialization.Capabilities = NTASI_INTERRUPT_CAP_IPI_MASK;
    Initialization.MaxPriority = 0;
    /*
     * MaxClusterSize is the gate on Windows' clustered interrupt-targeting
     * model, and it is read straight out of this block.  On the captured
     * 26200.8037 kernel (ntoskrnl.exe sha256 e149ebcd...48a74e, PDB GUID
     * 00D46CC0-E2A1-3E48-6AC6-C224799CFC23),
     * HalpInterruptInitializeController (RVA 0x489f88) does
     *
     *     ldr w8, [x19, #0xf4]    ; block->MaxClusterSize
     *     str w8, [x20, #0x130]   ; ctrl->MaxClusterSize
     *     ldr w8, [x19, #0xf8]    ; block->MaxClusters
     *     str w8, [x20, #0x134]   ; ctrl->MaxClusters
     *
     * NOTE the two offset pairs: +0x130/+0x134 are the HAL's *internal*
     * controller object, NOT this registration block.  In
     * INTERRUPT_INITIALIZATION_BLOCK the fields are at +0xf4/+0xf8, which is
     * what the C layout above already produces -- an earlier revision of this
     * comment cited +0x130/+0x134 as the block offsets, which was wrong.
     *
     * The globals keep the minimum across controllers, and are only touched
     * when Capabilities has INTERRUPT_CONTROLLER_HAS_LOCAL_UNIT (0x1) set.
     * HalpInterruptInitializeLocalUnit (0x48a0b8 -- not 0x48a1c0, which is
     * +0x108 inside it) enables cluster mode only when
     * `MaxClusterSize != 0` (a cbz) and the processor count exceeds a
     * threshold.  Reporting a nonzero size therefore opts this machine into
     * clustered targeting, where a line's affinity is a single
     * (ClusterId, ClusterMask) pair and can never span the J414s 4+3+3
     * topology -- which is exactly the shape of the narrow masks measured at
     * IopConnectInterrupt (0xf = CPUs 0-3, 0x70 = CPUs 4-6, 0x380 = 7-9,
     * matching the HAL's per-cluster member-mask table at data 0x30006648).
     *
     * NTASI_AIC_FLAT_INTERRUPT_TARGETING=1 reports zero instead, which should
     * make that cbz skip cluster mode and leave Windows using flat/physical
     * targeting.  AppleAicRequestInterrupt already resolves
     * InterruptTargetPhysical through the live compact-MPIDR table, so the
     * flat path is the hardware-validated one; this is a single-variable
     * experiment and nothing else changes.
     *
     * The working J414s baseline was built with flat targeting enabled and
     * booted the 4+3+3 topology with functional input and networking. Keep
     * that mode for hardware builds; AIC2 still uses Fast-IPI forwarding when
     * the accepting CPU lies outside a line's software affinity set.
     */
#if NTASI_AIC_FLAT_INTERRUPT_TARGETING
    Initialization.MaxClusterSize = 0;
#else
    Initialization.MaxClusterSize = 1;
#endif
    Initialization.MaxClusters = Context->ProcessorCount;
    if (Initialization.FunctionTable.GenerateMessage != NULL ||
        (Initialization.Capabilities &
         NTASI_INTERRUPT_CAP_GENERATE_MESSAGE) != 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    Status = Context->RegisterController(&Initialization, 0, NULL);
    NTASI_MARK(NTASI_STEP_REGCTL_RETURNED);
    NTASI_QEMU_TRACE(UINT32_C(0xda000000) |
                     ((ULONG)Status & UINT32_C(0x00ffffff)));
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Record = Context->LookupController(NTASI_AIC_REGISTRATION_UNIT_ID);
    if (Record == NULL ||
        NtasiRegisteredInitializeIo(Record) != AppleAicInitializeIoUnit) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    *(PVOID *)((UCHAR *)Record + NTASI_REGISTERED_INTERNAL_DATA_OFFSET) =
        Context;
    KeMemoryBarrier();
    if (NtasiRegisteredPointer(Record,
                               NTASI_REGISTERED_INTERNAL_DATA_OFFSET) !=
        Context) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    NTASI_QEMU_TRACE(UINT32_C(0xd9000000) |
                     ((ULONG)*Context->ControllerCount & UINT32_C(0xffff)));
    Context->ControllerRegistered = TRUE;

    if (!Context->LinesRegistered) {
        NTASI_LOG(NTASI_STEP_LINES_EARLY);
        Status = NtasiDescribeLines(Context);
        if (!NT_SUCCESS(Status)) {
            NTASI_LOG(NTASI_STEP_LINES_EARLY_FAIL);
            return Status;
        }
        Context->LinesRegistered = TRUE;
        NTASI_LOG(NTASI_STEP_LINES_EARLY_OK);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
NtasiRegisterAic(ULONG Handle,
                  PCSRT_RESOURCE_DESCRIPTOR_HEADER ResourceDescriptor)
{
    const UCHAR *VendorData;
    ULONG VendorDataLength;
    ULONG AliasTailLength;
    ULONG AliasIndex;
    PHYSICAL_ADDRESS Base;
    volatile ULONG *Cap0;
    volatile ULONG *MaxNumIrq;
    volatile UCHAR *Fadt;
    NTSTATUS Status;

    NTASI_MARK(NTASI_STEP_REGISTER_ENTER);
    if (gAic.Registered) {
        NTASI_MARK(NTASI_STEP_ALREADY);
        return STATUS_DEVICE_BUSY;
    }
    /* No SetLineState hook can run before registration starts.  Reset the
     * file-scope admission ABI here, before carrier state can be captured. */
    NtasiResetLineAdmissionState();
    /*
     * The vendor-data blob is the fixed 144-byte AIC2 payload, optionally
     * followed by an alias tail (published GSIV <-> physical AIC line pairs;
     * see aic_native.h). Older/absent-tail firmware publishes exactly
     * sizeof(payload) bytes here, which is why the lower bound below is an
     * exact equality in that case and this whole check is byte-for-byte what
     * it was before the alias feature existed.
     */
    if (ResourceDescriptor == NULL ||
        ResourceDescriptor->Length <
            sizeof(*ResourceDescriptor) + NTASI_AIC_CSRT_PAYLOAD_SIZE ||
        ResourceDescriptor->Length >
            sizeof(*ResourceDescriptor) + NTASI_AIC_CSRT_PAYLOAD_SIZE +
                NTASI_AIC_NATIVE_ALIAS_TAIL_MAX_SIZE) {
        NTASI_MARK(NTASI_STEP_DESC_LENGTH);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    VendorData = (const UCHAR *)(ResourceDescriptor + 1);
    VendorDataLength = ResourceDescriptor->Length - sizeof(*ResourceDescriptor);
    if (ntasi_aic_native_from_payload(
            VendorData, NTASI_AIC_CSRT_PAYLOAD_SIZE,
            &gAic.Firmware, &gAic.Layout) != NTASI_AIC_NATIVE_OK) {
        NTASI_MARK(NTASI_STEP_FIRMWARE);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    AliasTailLength = VendorDataLength - NTASI_AIC_CSRT_PAYLOAD_SIZE;
    if (ntasi_aic_native_parse_alias_tail(
            AliasTailLength != 0 ? VendorData + NTASI_AIC_CSRT_PAYLOAD_SIZE
                                 : NULL,
            AliasTailLength, &gAic.Layout.aliases) != NTASI_AIC_NATIVE_OK) {
        /*
         * A malformed-but-present tail is a hard failure of the whole CSRT,
         * matching every other consistency check in this function: fail
         * closed before any MMIO rather than risk silently misrouting a
         * device's interrupt. An absent tail (AliasTailLength == 0) always
         * succeeds here with an empty alias table.
         */
        NTASI_MARK(NTASI_STEP_ALIAS);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    NtasiPublishAliasSnapshot(&gAic);
    if (NtasiHasT6020MsiBank(&gAic)) {
        for (AliasIndex = 0; AliasIndex < gAic.Layout.aliases.count;
             ++AliasIndex) {
            const struct ntasi_aic_native_alias *Alias =
                &gAic.Layout.aliases.entries[AliasIndex];

            if (!ntasi_aic2_t6020_alias_is_disjoint_from_msi(
                    Alias->published_gsiv, Alias->physical_irq)) {
                /*
                 * The MSI allocator owns [1672,1704) as a separate line
                 * domain.  Never let a fixed-pin ALI2 mapping make either
                 * side of an alias overlap it.
                 */
                NTASI_MARK(NTASI_STEP_ALIAS);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        }
    }

    Fadt = (volatile UCHAR *)GetAcpiTable(
        Handle, UINT32_C(0x50434146), NULL, NULL); /* "FACP" */
    /*
     * The resource group and native payload are already identified by the
     * APPL0008 OSExtensionDatabase binding and validated below.  Requiring
     * the Raspberry Pi "BC2836" FADT OEM ID rejects Apple Mu firmware before
     * native AIC registration and is not an additional safety boundary.
     */
    if (Fadt == NULL) {
        NTASI_MARK(NTASI_STEP_SOC_GATE_MISSING);
        return STATUS_NOT_SUPPORTED;
    }

    gAic.HalExtHandle = Handle;
    Status = NtasiLoadProcessorTopology(&gAic);
    if (!NT_SUCCESS(Status)) {
        NTASI_MARK(NTASI_STEP_FIRMWARE);
        return Status;
    }

    Status = NtasiResolvePinnedKernel(&gAic);
    if (!NT_SUCCESS(Status)) {
        NTASI_MARK(NTASI_STEP_PINNED_KERNEL);
        return Status;
    }

    Base.QuadPart = gAic.Layout.controller_base;
    gAic.PhysicalBase = Base;
    Status = HalRegisterPermanentAddressUsage(
        Base, (ULONG)gAic.Layout.controller_size);
    if (!NT_SUCCESS(Status)) {
        NTASI_MARK(NTASI_STEP_PERMANENT_ADDR);
        return Status;
    }
    gAic.Registers = (volatile UCHAR *)HalMapIoSpace(
        Base, (SIZE_T)gAic.Layout.controller_size, MmNonCached);
    if (gAic.Registers == NULL) {
        NTASI_MARK(NTASI_STEP_MAP_IO);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (gAic.Firmware.event_base != gAic.Firmware.controller_base ||
        gAic.Firmware.event_size != gAic.Firmware.controller_size) {
        Base.QuadPart = gAic.Firmware.event_base;
        gAic.EventPhysicalBase = Base;
        Status = HalRegisterPermanentAddressUsage(
            Base, (ULONG)gAic.Firmware.event_size);
        if (!NT_SUCCESS(Status)) {
            HalUnmapIoSpace((PVOID)gAic.Registers,
                            (SIZE_T)gAic.Layout.controller_size);
            gAic.Registers = NULL;
            NTASI_MARK(NTASI_STEP_PERMANENT_ADDR);
            return Status;
        }
        gAic.EventRegisters = (volatile UCHAR *)HalMapIoSpace(
            Base, (SIZE_T)gAic.Firmware.event_size, MmNonCached);
        if (gAic.EventRegisters == NULL) {
            HalUnmapIoSpace((PVOID)gAic.Registers,
                            (SIZE_T)gAic.Layout.controller_size);
            gAic.Registers = NULL;
            NTASI_MARK(NTASI_STEP_MAP_IO);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    } else {
        gAic.EventRegisters = gAic.Registers;
        gAic.EventPhysicalBase = gAic.PhysicalBase;
    }

    Cap0 = NtasiMmio32(
        &gAic, gAic.Layout.controller_base + gAic.Firmware.cap0_offset);
    MaxNumIrq = gAic.Firmware.generation == NTASI_AIC_GENERATION_1
        ? NULL
        : NtasiMmio32(
              &gAic, gAic.Layout.controller_base +
                         gAic.Firmware.maxnumirq_offset);
    if (Cap0 == NULL ||
        (gAic.Firmware.generation != NTASI_AIC_GENERATION_1 &&
         MaxNumIrq == NULL) ||
        ntasi_aic_native_validate_capabilities(
            &gAic.Firmware, READ_REGISTER_ULONG(Cap0),
            MaxNumIrq == NULL ? 0 : READ_REGISTER_ULONG(MaxNumIrq)) !=
            NTASI_AIC_NATIVE_OK) {
        NTASI_MARK(NTASI_STEP_CAPABILITIES);
        HalUnmapIoSpace((PVOID)gAic.Registers,
                        (SIZE_T)gAic.Layout.controller_size);
        if (gAic.EventRegisters != gAic.Registers) {
            HalUnmapIoSpace((PVOID)gAic.EventRegisters,
                            (SIZE_T)gAic.Firmware.event_size);
        }
        gAic.Registers = NULL;
        gAic.EventRegisters = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Record the firmware identity only after the QEMU trace page is mapped. */
    NTASI_QEMU_TRACE(UINT32_C(0xf3000000) |
                     (ULONG)Fadt[10] |
                     ((ULONG)Fadt[11] << 8) |
                     ((ULONG)Fadt[12] << 16));
    NTASI_QEMU_TRACE(UINT32_C(0xf4000000) |
                     (ULONG)Fadt[13] |
                     ((ULONG)Fadt[14] << 8) |
                     ((ULONG)Fadt[15] << 16));

    /*
     * Windows 26200 permanently reduces its eligible topology to the BSP when
     * a second interrupt-controller record exists during ACPI parse. Hook the
     * not-yet-executed GICv3 registration template and the first PSCI
     * processor-start call. The GIC callback records CPU-local state; after
     * Windows commits to starting CPU 1, the PSCI hook briefly registers and
     * parks AIC. The last completed side atomically replaces the transient GIC
     * record once every AP is online.
     *
     * This is the real hardware handoff, not QEMU instrumentation. Keep the
     * hook path independent of NTASI_ENABLE_QEMU_MMIO_TRACING. QEMU tracing
     * must also remain observational: changing the live FADT here would hide
     * a Windows dependency on firmware's real OEM identity.
     */
    Status = NtasiSetGicLocalHook(&gAic, TRUE);
    if (NT_SUCCESS(Status)) {
        Status = NtasiSetGicLineHook(&gAic, TRUE);
    }
    if (NT_SUCCESS(Status)) {
        Status = NtasiSetPsciStartHook(&gAic, TRUE);
    }
    if (NT_SUCCESS(Status)) {
        Status = NtasiSetPsciWaitHook(&gAic, TRUE);
    }
    if (NT_SUCCESS(Status)) {
        Status = NtasiPrepareRegistrationAllowedAlias(&gAic);
    }
    if (NT_SUCCESS(Status)) {
        NTASI_QEMU_TRACE(UINT32_C(0xe2000000) |
                         ((ULONG)*gAic.ControllerCount & UINT32_C(0xffff)));
        NTASI_QEMU_TRACE(UINT32_C(0xf2000001));
        NTASI_QEMU_TRACE(
            (ULONG)(ULONG_PTR)AppleAicDelayedGicInitializeLocalUnit);
        NTASI_QEMU_TRACE(
            (ULONG)((ULONG_PTR)AppleAicDelayedGicInitializeLocalUnit >> 32));
        NTASI_QEMU_TRACE(UINT32_C(0xf2000002));
        NTASI_QEMU_TRACE(UINT32_C(0xe1000001));
        gAic.Registered = TRUE;
        return STATUS_SUCCESS;
    }
    if (gAic.PsciWaitHookInstalled) {
        (void)NtasiSetPsciWaitHook(&gAic, FALSE);
    }
    if (gAic.PsciStartHookInstalled) {
        (void)NtasiSetPsciStartHook(&gAic, FALSE);
    }
    if (gAic.GicLineHookInstalled) {
        (void)NtasiSetGicLineHook(&gAic, FALSE);
    }
    if (gAic.GicLocalHookInstalled) {
        (void)NtasiSetGicLocalHook(&gAic, FALSE);
    }
    Status = NtasiInstallAicController(&gAic);
    if (NT_SUCCESS(Status)) {
        gAic.Registered = TRUE;
        return STATUS_SUCCESS;
    }
    HalUnmapIoSpace((PVOID)gAic.Registers,
                    (SIZE_T)gAic.Layout.controller_size);
    if (gAic.EventRegisters != gAic.Registers) {
        HalUnmapIoSpace((PVOID)gAic.EventRegisters,
                        (SIZE_T)gAic.Firmware.event_size);
    }
    gAic.Registers = NULL;
    gAic.EventRegisters = NULL;
    return Status;
}

NTSTATUS
AddResourceGroup(ULONG Handle, PCSRT_RESOURCE_GROUP_HEADER ResourceGroup)
{
    PCSRT_RESOURCE_DESCRIPTOR_HEADER Descriptor;
    PCSRT_RESOURCE_DESCRIPTOR_HEADER Extra;
    NTSTATUS Status;

    NTASI_MARK(NTASI_STEP_ENTER);

    /*
     * The upper bound admits an optional trailing alias tail appended after
     * the fixed 144-byte payload inside the resource descriptor (see
     * NtasiRegisterAic()); a group carrying none is still held to the exact
     * historical size via the lower bound, so this is byte-for-byte what it
     * validated before the alias feature existed.
     */
    if (ResourceGroup == NULL ||
        ResourceGroup->Length < sizeof(*ResourceGroup) +
                                     sizeof(CSRT_RESOURCE_DESCRIPTOR_HEADER) +
                                     NTASI_AIC_CSRT_PAYLOAD_SIZE ||
        ResourceGroup->Length > sizeof(*ResourceGroup) +
                                     sizeof(CSRT_RESOURCE_DESCRIPTOR_HEADER) +
                                     NTASI_AIC_CSRT_PAYLOAD_SIZE +
                                     NTASI_AIC_NATIVE_ALIAS_TAIL_MAX_SIZE ||
        ResourceGroup->VendorId != NTASI_CSRT_VENDOR_APPL ||
        ResourceGroup->SubvendorId != NTASI_CSRT_SUBVENDOR_NTAS ||
        ResourceGroup->DeviceId != NTASI_CSRT_DEVICE_AIC ||
        ResourceGroup->SubdeviceId != NTASI_CSRT_SUBDEVICE_APPLE_AIC ||
        ResourceGroup->Revision != NTASI_CSRT_GROUP_REVISION ||
        ResourceGroup->Instance != 0 ||
        ResourceGroup->SharedInfoLength != 0) {
        NTASI_MARK(NTASI_STEP_GROUP_REJECT);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Descriptor = GetNextResourceDescriptor(
        Handle, ResourceGroup, NULL, CSRT_RD_TYPE_INTERRUPT,
        CSRT_RD_SUBTYPE_INTERRUPT_CONTROLLER, CSRT_RD_UID_ANY);
    if (Descriptor == NULL) {
        NTASI_MARK(NTASI_STEP_NO_DESCRIPTOR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Extra = GetNextResourceDescriptor(
        Handle, ResourceGroup, Descriptor, CSRT_RD_TYPE_INTERRUPT,
        CSRT_RD_SUBTYPE_INTERRUPT_CONTROLLER, CSRT_RD_UID_ANY);
    if (Extra != NULL) {
        NTASI_MARK(NTASI_STEP_EXTRA_DESCRIPTOR);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Status = NtasiRegisterAic(Handle, Descriptor);
    NTASI_MARK(NTASI_STEP_RETURN);
    return Status;
}
