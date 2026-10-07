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
#include "../AppleAic/aic_msi_platform.h"

#ifdef NTASI_ENABLE_NATIVE_FIQ
/*
 * Native raw-FIQ profile (off by default). Pulls in the FIQ-HAL glue interface,
 * the pure planner/doorbell-route helpers, and the shared arming ABI so the
 * controller can publish the small integration surface at the end of this file
 * and arm native FIQ from AppleAicInitializeLocalUnit. Everything here is
 * gated, so the default extension is byte-for-byte unchanged.
 */
#include "HalExtNativeFiq.h"
#include "../AppleAic/aic_native_fiq.h"
#include "../AppleAic/win_native_fiq_abi.h"
#endif

#ifndef NTASI_NATIVE_IPI_PROBE
#define NTASI_NATIVE_IPI_PROBE 0
#endif
#if NTASI_NATIVE_IPI_PROBE
/* Diagnostic only: no additional counter access or change to IPI routing. */
volatile ULONGLONG NtasiNativeIpiTrace[32][8];
#endif

#pragma warning(disable : 4115 4200 4201 4214)

#define NTASI_NT_26100_TIMESTAMP UINT32_C(0x1149c62d)
#define NTASI_NT_26100_CHECKSUM UINT32_C(0x00ac7a5a)
#define NTASI_NT_26100_IMAGE_SIZE UINT32_C(0x01249000)
#define NTASI_NT_26100_VECTORS_RVA UINT32_C(0x00604800)
#define NTASI_NT_26100_REGISTER_CONTROLLER_RVA UINT32_C(0x00468ae0)
#define NTASI_NT_26100_REGISTER_LINE_RVA UINT32_C(0x00468ed0)

/* 26300.9457 ARM64 ISO: OS and WinPE kernel SHA256 db0c8b36...719aa13,
 * public PDB 7A9F162A-39E8-9C67-CD02-CF2126D51A65 age 1. Registration
 * prologues match; inspected controller/line input and object accesses retain
 * their offsets. Runtime registration still requires the dynamic resolvers
 * and live record checks below. New identity is not hardware-qualified yet. */
#define NTASI_NT_26300_TIMESTAMP UINT32_C(0x409ce488)
#define NTASI_NT_26300_CHECKSUM UINT32_C(0x00b11d3b)
#define NTASI_NT_26300_IMAGE_SIZE UINT32_C(0x0124a000)
#define NTASI_NT_26300_VECTORS_RVA UINT32_C(0x00636800)
#define NTASI_NT_26300_REGISTER_CONTROLLER_RVA UINT32_C(0x00497470)
#define NTASI_NT_26300_REGISTER_LINE_RVA UINT32_C(0x00497860)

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
#ifndef NTASI_ENABLE_SPTM_AIC
#define NTASI_ENABLE_SPTM_AIC 0
#endif
#if NTASI_ENABLE_SPTM_AIC
#define NTASI_SPTM_AIC_MAGIC UINT64_C(0x31434941)
extern ULONGLONG NtasiSptmAicEnable(ULONGLONG Magic);
extern ULONGLONG NtasiSptmAicEvent(VOID);
#endif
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
 * DIAGNOSTIC ONLY (default 0): skip the SocEntry carrier removal/rename in
 * NtasiRemoveSocEntryCarrier.  This isolates whether the post-InitializeIoUnit
 * 0x5C bugcheck is caused by the BCM-carrier list surgery.  When set, the AIC
 * controller stays registered at NTASI_AIC_REGISTRATION_UNIT_ID and the inbox
 * BC2836 carrier is left linked at unit 0 -- NOT a shippable configuration (the
 * BCM MMIO callback must never run on Apple hardware), purely an A/B probe.
 */
#ifndef NTASI_DIAG_SKIP_CARRIER_REMOVAL
#define NTASI_DIAG_SKIP_CARRIER_REMOVAL 0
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
static volatile ULONG gNtasiProgress;
/*
 * Ordered history. gNtasiProgress alone only survives the last write, which in
 * Attempt 144 hid whether the early line registration ran. This records the
 * full sequence so one boot shows every step taken.
 */
static volatile ULONG gNtasiTraceIndex;
static volatile ULONG gNtasiTrace[32];

/* Self-locating debug block: magic lets gdb find progress/trace under KASLR. */
static volatile struct NtasiDbgBlock {
    unsigned long long Magic;
    ULONG Progress;
    ULONG Index;
    ULONG Trace[32];
} gNtasiDbg = { 0xA1C30DEBB10CB10CULL, 0, 0, { 0 } };

static void NtasiRecord(ULONG Step)
{
    ULONG Index = gNtasiTraceIndex;

    if (Index < RTL_NUMBER_OF(gNtasiTrace)) {
        gNtasiTrace[Index] = Step;
        gNtasiTraceIndex = Index + 1;
    }
    gNtasiProgress = Step;

    if (gNtasiDbg.Index < RTL_NUMBER_OF(gNtasiDbg.Trace)) {
        gNtasiDbg.Trace[gNtasiDbg.Index] = Step;
        gNtasiDbg.Index = gNtasiDbg.Index + 1;
    }
    gNtasiDbg.Progress = Step;
}

static __inline int NtasiIsFailureStep(ULONG step)
{
    /* Progress/success marks that must NOT stop the boot. Everything else is
     * an error-return branch, i.e. the failure we want to catch. */
    switch (step) {
    case 1:  /* ENTER */
    case 5:  /* REGISTER_ENTER */
    case 12: /* CAPABILITIES */
    case 13: /* RETURN (success) - let Windows proceed into the function table */
    case 14: /* REGCTL_RETURNED */
    case 17: /* CARRIER_REMOVED (returns SUCCESS) */
    case 32: /* LINES_EARLY (progress) */
    case 34: /* LINES_EARLY_OK (progress) */
    case 20: /* LOCALUNIT_ENTER (progress) */
    case 22: /* LOCALUNIT_OK (progress) */
    case 23: /* IOUNIT_ENTER (progress) */
    case 35: /* LOCAL_UNIT_READY */
    case 36: /* LOCAL_LINE_ON */
    case 37: /* CARRIER_TIMER_ON */
    case 39: /* MSI_PROFILE_MISS (non-fatal) */
    case 30: /* SETLINE_ENTER (progress) */
    case 41: /* STARTPROC (progress) */
        return 0;
    default:
        return 1;
    }
}

#define NTASI_MARK(step)                                                       \
    do {                                                                       \
        NtasiRecord((ULONG)(step));                                            \
        if (NTASI_ENABLE_QEMU_MMIO_TRACING && gAic.Registers != NULL) {       \
            WRITE_REGISTER_ULONG(                                              \
                (volatile ULONG *)(gAic.Registers + UINT32_C(0x100)),         \
                (ULONG)(step));                                                \
        }                                                                      \
        if (NTASI_ENABLE_BREAKPOINT_TRACING && NtasiIsFailureStep((ULONG)(step))) {\
            for (;;) { /* hang at the failing error mark */                    \
            }                                                                  \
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
#define NTASI_QEMU_IPI_DOORBELL     UINT32_C(0x104)
#define NTASI_GIC_GTDT_VIRTUAL_LINE UINT32_C(27)
#define NTASI_MPIDR_AFFINITY_MASK   UINT64_C(0x000000ff00ffffff)
#define NTASI_AP_START_TIMEOUT_SECONDS UINT64_C(5)
#define NTASI_ARM64_DAIF ARM64_SYSREG(3, 3, 4, 2, 1)
#define NTASI_DAIF_IRQ_FIQ_MASK UINT64_C(0x00000000000000c0)

/*
 * Non-breaking progress markers. Recorded in the same global, read from the
 * debugger after the bugcheck, so a whole callback sequence costs one boot
 * instead of one `g` per probe.
 */
#define NTASI_LOG(step) NtasiRecord((ULONG)(step))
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
#define NTASI_STEP_STARTPROC        41
#define NTASI_STEP_CARRIER_SKIPPED  42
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
static NTSTATUS NtasiWaitForProcessorLocalReady(
    PNTASI_AIC_CONTEXT Context, ULONG ProcessorNumber);
static NTSTATUS NtasiWaitForBspHandoff(PNTASI_AIC_CONTEXT Context);
static VOID NtasiCommitFastIpiTransport(VOID);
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
    {
        NTASI_NT_26300_TIMESTAMP,
        NTASI_NT_26300_CHECKSUM,
        NTASI_NT_26300_IMAGE_SIZE,
        NTASI_NT_26300_VECTORS_RVA,
        NTASI_NT_26300_REGISTER_CONTROLLER_RVA,
        NTASI_NT_26300_REGISTER_LINE_RVA,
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
    if (!NtasiBytesEqual((volatile UCHAR *)(ULONG_PTR)Vbar, gVectorSignature,
                         sizeof(gVectorSignature))) {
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

#define NTASI_AIC_FORWARD_SLOT_FREE  0
#define NTASI_AIC_FORWARD_SLOT_CLAIM 1
#define NTASI_AIC_FORWARD_SLOT_READY 2

typedef struct _NTASI_AIC_FORWARD_SLOT {
    volatile LONG State;
    volatile ULONG RawEvent;
    volatile ULONG FlatIrq;
} NTASI_AIC_FORWARD_SLOT;

/*
 * Multi-producer (any accepting CPU) / single-consumer (the target CPU) set of
 * bounded slots.  Entries are independent hardware lines, so slot order is not
 * a correctness property and a simple claim/publish protocol suffices.
 */
static NTASI_AIC_FORWARD_SLOT
    gNtasiForward[NTASI_AIC_MAX_CPUS][NTASI_AIC_FORWARD_DEPTH];
static volatile LONG gNtasiForwardSent;
static volatile LONG gNtasiForwardDispatched;
static volatile LONG gNtasiForwardDropped;

static BOOLEAN
NtasiPushForwardedLine(ULONG TargetCpu, ULONG RawEvent, ULONG FlatIrq,
                       PULONG SlotIndex)
{
    ULONG Slot;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS || SlotIndex == NULL) {
        return FALSE;
    }
    for (Slot = 0; Slot < NTASI_AIC_FORWARD_DEPTH; ++Slot) {
        NTASI_AIC_FORWARD_SLOT *Entry = &gNtasiForward[TargetCpu][Slot];

        if (InterlockedCompareExchange(&Entry->State,
                                       NTASI_AIC_FORWARD_SLOT_CLAIM,
                                       NTASI_AIC_FORWARD_SLOT_FREE) !=
            NTASI_AIC_FORWARD_SLOT_FREE) {
            continue;
        }
        Entry->RawEvent = RawEvent;
        Entry->FlatIrq = FlatIrq;
        KeMemoryBarrier();
        InterlockedExchange(&Entry->State, NTASI_AIC_FORWARD_SLOT_READY);
        *SlotIndex = Slot;
        return TRUE;
    }
    return FALSE;
}

/*
 * Take a published entry back after a failed wake.  Returns FALSE when the
 * target has already claimed it, in which case that processor owns the token
 * and the producer must not dispatch the same event again.
 */
static BOOLEAN NtasiReclaimForwardedLine(ULONG TargetCpu, ULONG SlotIndex)
{
    NTASI_AIC_FORWARD_SLOT *Entry;

    if (TargetCpu >= NTASI_AIC_MAX_CPUS ||
        SlotIndex >= NTASI_AIC_FORWARD_DEPTH) {
        return FALSE;
    }
    Entry = &gNtasiForward[TargetCpu][SlotIndex];
    return InterlockedCompareExchange(&Entry->State,
                                      NTASI_AIC_FORWARD_SLOT_FREE,
                                      NTASI_AIC_FORWARD_SLOT_READY) ==
           NTASI_AIC_FORWARD_SLOT_READY;
}

static BOOLEAN
NtasiPopForwardedLine(ULONG Cpu, PULONG RawEvent, PULONG FlatIrq)
{
    ULONG Slot;

    if (Cpu >= NTASI_AIC_MAX_CPUS || RawEvent == NULL || FlatIrq == NULL) {
        return FALSE;
    }
    for (Slot = 0; Slot < NTASI_AIC_FORWARD_DEPTH; ++Slot) {
        NTASI_AIC_FORWARD_SLOT *Entry = &gNtasiForward[Cpu][Slot];

        if (InterlockedCompareExchange(&Entry->State,
                                       NTASI_AIC_FORWARD_SLOT_CLAIM,
                                       NTASI_AIC_FORWARD_SLOT_READY) !=
            NTASI_AIC_FORWARD_SLOT_READY) {
            continue;
        }
        *RawEvent = Entry->RawEvent;
        *FlatIrq = Entry->FlatIrq;
        KeMemoryBarrier();
        InterlockedExchange(&Entry->State, NTASI_AIC_FORWARD_SLOT_FREE);
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN NtasiForwardQueueHasWork(ULONG Cpu)
{
    ULONG Slot;

    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        return FALSE;
    }
    for (Slot = 0; Slot < NTASI_AIC_FORWARD_DEPTH; ++Slot) {
        if (gNtasiForward[Cpu][Slot].State ==
            NTASI_AIC_FORWARD_SLOT_READY) {
            return TRUE;
        }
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
 * has bit i set for AIC line gNtasiMsiProfile.first + i, so a single word
 * shows which of the 32 vectors Windows has connected.
 */
static volatile ULONG gNtasiMsiBankActive;
static struct ntasi_msi_profile gNtasiMsiProfile;
static volatile ULONG gNtasiMsiSetLineStateCount;
static volatile ULONG gNtasiMsiSetLineStateLastLine;
static volatile ULONG gNtasiMsiSetLineStateLastEnabled;
static volatile ULONG gNtasiMsiSetLineStateLastTargetMask;
static volatile LONG gNtasiMsiEnabledMask;
static volatile LONG gNtasiMsiEventCount;
static volatile ULONG gNtasiMsiEventLastLine;
static volatile LONG gNtasiMsiEventCpuMask;

/*
 * True only on the profile that actually owns a V2m bank.  Recording the range
 * unconditionally would misreport ordinary high lines on J316s/QEMU, where
 * [1672,1704) is nothing special.
 */
static BOOLEAN NtasiMsiBankLine(ULONG FlatIrq)
{
    return gNtasiMsiBankActive != 0 &&
           FlatIrq >= gNtasiMsiProfile.first && FlatIrq < gNtasiMsiProfile.last;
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
    if (NtasiMsiBankLine(FlatIrq)) {
        LONG Bit = (LONG)(UINT32_C(1)
                          << (FlatIrq - gNtasiMsiProfile.first));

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
 * Is a line's mask allowed to depend on a CPU's current priority?
 *
 * Only on AIC1, and this is the single most important distinction in the
 * whole masking path.  AIC1 has an OS-programmable per-IRQ target register,
 * so "this line belongs to CPU N" is a real delivery contract and gating its
 * mask on CPU N's priority is meaningful.  AIC2 and AIC3 have no such
 * register: from_aic2()/from_aic3() in drivers/AppleAic/aic_native.c never
 * set has_explicit_target, so it is false, an IRQ may be accepted on ANY
 * online processor, and Context->TargetCpu[] is forced to 0 for every line by
 * AppleAicSetLineState's `else if (Enabled && !has_explicit_target)` branch.
 *
 * The EOI path already knows this -- AppleAicEndOfInterrupt re-enables on
 * `has_explicit_target ? NtasiLineMaySignal(...) : NtasiLineIsEnabled(...)`,
 * added precisely because the strict rule "made the auto-mask permanent
 * whenever hardware delivered an IRQ on a CPU other than TargetCpu", the state
 * captured for T6020 xHCI line 1274.
 *
 * The other two mask writers were never updated to match, and that asymmetry
 * is a live bug rather than a cosmetic one.  With TargetCpu pinned to 0,
 * AppleAicSetPriority only ever re-evaluates masks when it happens to run on
 * CPU 0, and AppleAicSetLineState admits a line only if its priority beats
 * CurrentPriority[0] no matter which CPU is enabling it.  So EOI unmasks a
 * line that the other two believe must stay masked, and whichever writes last
 * wins.  A line masked by a CPU-0 priority excursion is then only reopened by
 * a CPU-0 transition that crosses that same line's priority -- if that exact
 * transition never happens, the line stays masked for the life of the boot
 * while HW_STATE shows it asserted.  That is precisely the measured
 * "1274 asserted=True masked=True" stall, and it is why the failure tracks
 * interrupt VOLUME (which decides how often CPU 0 is busy when a SetLineState
 * lands) rather than anything about the CSRT alias table.
 *
 * Making all three writers agree removes the disagreement by construction.
 */
static BOOLEAN
NtasiLineAdmissionIsPriorityGated(PNTASI_AIC_CONTEXT Context)
{
    return Context != NULL && Context->Layout.has_explicit_target;
}

static BOOLEAN
NtasiLineMaySignal(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq, ULONG Cpu)
{
    ULONG Priority;

    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS ||
        !NtasiLineIsEnabled(Context, FlatIrq) ||
        !NtasiLineIsValid(Context, FlatIrq)) {
        return FALSE;
    }
    if (!NtasiLineAdmissionIsPriorityGated(Context)) {
        /*
         * No per-IRQ target and no CPU-wide priority register: an enabled
         * line may signal, full stop.  Windows' own IRQL admission still
         * holds, because the processor defers the interrupt it accepts --
         * the AIC mask is not what enforces it, and using the mask for that
         * is what strands lines.  This matches Linux's AIC2 driver and the
         * rule AppleAicEndOfInterrupt already applies.
         */
        return TRUE;
    }
    if (Context->TargetCpu[FlatIrq] != Cpu) {
        return FALSE;
    }
    Priority = Context->LinePriority[FlatIrq];
    return Priority > (ULONG)Context->CurrentPriority[Cpu];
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
 * Self-healing mask reconciliation.
 *
 * This is the third recorded instance of a line stranded masked in this file
 * (see the USBHUB3 note above AppleAicSetLineState and the "EVENT had
 * completed but MASK_SET still read" note in AppleAicEndOfInterrupt).  Each
 * previous fix closed one specific interleaving.  This one does not try to:
 * it periodically compares what the hardware mask actually says against
 * NtasiLineMaySignal -- the HAL's own admission rule -- and repairs any
 * divergence, whatever produced it.  An invariant that is checked beats a race
 * that is argued.
 *
 * Bounded on purpose.  A full sweep is 1961 lines and this runs from the IRQL
 * path; instead each call walks a window and the cursor advances, so the whole
 * line space is reconciled every few dozen IRQL transitions and the per-call
 * cost is a small constant.  Words of Enabled[] that are entirely zero are
 * skipped without touching MMIO, so on a machine with a handful of connected
 * device lines almost every call costs nothing.
 *
 * Reads are of MASK_SET, which on AIC2 reads back the current mask state (the
 * same register the host-side probe reads to report masked=True/False), so a
 * repair is only issued when hardware and bookkeeping genuinely disagree.
 */
#define NTASI_RECONCILE_WINDOW 128u

static volatile LONG gNtasiReconcileCursor;
static volatile LONG gNtasiReconcileRepairs;
static volatile ULONG gNtasiReconcileLastRepairLine;
static volatile LONG gNtasiReconcileSweeps;

static VOID NtasiReconcileMaskWindow(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    ULONG Start;
    ULONG Index;
    ULONG Limit;

    if (Context == NULL || !Context->Initialized || Context->Registers == NULL) {
        return;
    }
    Limit = Context->Layout.nr_irq;
    if (Limit == 0) {
        return;
    }
    Start = (ULONG)InterlockedExchangeAdd(&gNtasiReconcileCursor,
                                          (LONG)NTASI_RECONCILE_WINDOW);
    Start %= Limit;
    if (Start == 0) {
        InterlockedIncrement(&gNtasiReconcileSweeps);
    }
    for (Index = 0; Index < NTASI_RECONCILE_WINDOW; ++Index) {
        ULONG FlatIrq = Start + Index;
        uint64_t Address;
        uint32_t Bit;
        volatile ULONG *Register;
        BOOLEAN ShouldSignal;
        BOOLEAN IsMasked;

        if (FlatIrq >= Limit) {
            break;
        }
        /* Never touch the processor-local/IPI namespace. */
        if (NtasiLineIsProcessorLocal(FlatIrq) ||
            !NtasiLineIsValid(Context, FlatIrq)) {
            continue;
        }
        if (!NtasiLineIsEnabled(Context, FlatIrq)) {
            /*
             * A disabled line must be masked.  Repairing that direction too
             * keeps the invariant total rather than one-sided.
             */
            continue;
        }
        if (ntasi_aic_native_bank_address(&Context->Layout,
                                          NTASI_AIC_NATIVE_MASK_SET, FlatIrq,
                                          &Address, &Bit) !=
            NTASI_AIC_NATIVE_OK) {
            continue;
        }
        Register = NtasiMmio32(Context, Address);
        if (Register == NULL) {
            continue;
        }
        IsMasked = (READ_REGISTER_ULONG(Register) & Bit) != 0;
        ShouldSignal = NtasiLineMaySignal(Context, FlatIrq, Cpu);
        if (ShouldSignal && IsMasked) {
            if (NT_SUCCESS(NtasiWriteBank(
                    Context, NTASI_AIC_NATIVE_MASK_CLEAR, FlatIrq))) {
                InterlockedIncrement(&gNtasiReconcileRepairs);
                gNtasiReconcileLastRepairLine = FlatIrq;
            }
        }
    }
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
#if NTASI_ENABLE_SPTM_AIC
    /* Negotiate delivery before Windows connects and tests its timer. */
    if (NtasiSptmAicEnable(NTASI_SPTM_AIC_MAGIC) != NTASI_SPTM_AIC_MAGIC)
        return STATUS_NOT_SUPPORTED;
#endif
#ifdef NTASI_ENABLE_NATIVE_FIQ
    /*
     * One-time: arm native raw-FIQ delivery on this CPU while interrupts are
     * still masked (design section 3). NtasiArmNativeFiq marks this CPU armed
     * ONLY on WIN_FIQ_ARM_OK -- if the EBS KiFIQException patch is not applied,
     * the callback slot is NULL, or the native-AIC phase is not yet reached, it
     * returns a non-OK status and this CPU stays on the software-doorbell path
     * (fail-closed). It re-attempts on later local-unit passes once the native
     * carrier is live. The OK-gating lives inside NtasiArmNativeFiq, so a plain
     * call here is sufficient and keeps the software doorbell on any non-OK CPU.
     */
    (VOID)NtasiArmNativeFiq(NtasiNativeFiqContext());
#endif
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
    ULONG Expected;
    ULONG Initialized;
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
    Initialized = (ULONG)InterlockedOr(
                      &Context->InitializedProcessorMask,
                      (LONG)(UINT32_C(1) << ProcessorNumber)) |
                  (UINT32_C(1) << ProcessorNumber);
    Expected = Context->ProcessorCount == 32
        ? MAXULONG
        : (UINT32_C(1) << Context->ProcessorCount) - 1;
    if (Initialized == Expected) {
        /*
         * Hold the final AP at the same proven line-state boundary used by
         * the original QEMU handoff, but never mutate Unit 0 from this AP's
         * startup stack.  The BSP-side PSCI wrapper is already waiting for
         * this bit; it performs the complete conversion and releases us only
         * after InitializeIo succeeds.  This prevents the AP from racing
         * three additional GIC line-state updates ahead of the BSP, which
         * leaves Windows'
         * cached clock vector acknowledging without reaching its ISR.
         */
        Status = NtasiWaitForBspHandoff(Context);
    }
    return Status;
}

static NTSTATUS
NtasiWaitForProcessorLocalReady(PNTASI_AIC_CONTEXT Context,
                                ULONG ProcessorNumber)
{
    ULONGLONG Frequency;
    ULONGLONG Start;
    ULONG ProcessorBit;

    if (ProcessorNumber >= Context->ProcessorCount || ProcessorNumber >= 32) {
        return STATUS_INVALID_PARAMETER;
    }
    ProcessorBit = UINT32_C(1) << ProcessorNumber;
    if (((ULONG)Context->InitializedProcessorMask & ProcessorBit) != 0) {
        return STATUS_SUCCESS;
    }

    Frequency = _ReadStatusReg(ARM64_CNTFRQ_EL0);
    if (Frequency == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Start = _ReadStatusReg(ARM64_CNTVCT_EL0);
    NTASI_QEMU_TRACE(UINT32_C(0xdc000000) | ProcessorNumber);
    do {
        YieldProcessor();
        KeMemoryBarrier();
        if (((ULONG)Context->InitializedProcessorMask & ProcessorBit) != 0) {
            NTASI_QEMU_TRACE(UINT32_C(0xdb000000) | ProcessorNumber);
            return STATUS_SUCCESS;
        }
    } while (_ReadStatusReg(ARM64_CNTVCT_EL0) - Start <
             Frequency * NTASI_AP_START_TIMEOUT_SECONDS);

    NTASI_QEMU_TRACE(UINT32_C(0xda000000) | ProcessorNumber);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS
NtasiWaitForBspHandoff(PNTASI_AIC_CONTEXT Context)
{
    ULONGLONG Frequency;
    ULONGLONG Start;

    if (Context == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Context->BspHandoffComplete) {
        return STATUS_SUCCESS;
    }
    Frequency = _ReadStatusReg(ARM64_CNTFRQ_EL0);
    if (Frequency == 0) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    Start = _ReadStatusReg(ARM64_CNTVCT_EL0);
    NTASI_QEMU_TRACE(UINT32_C(0xd8000000));
    do {
        YieldProcessor();
        KeMemoryBarrier();
        if (Context->BspHandoffComplete) {
            NTASI_QEMU_TRACE(UINT32_C(0xd8000001));
            return STATUS_SUCCESS;
        }
    } while (_ReadStatusReg(ARM64_CNTVCT_EL0) - Start <
             Frequency * NTASI_AP_START_TIMEOUT_SECONDS);

    NTASI_QEMU_TRACE(UINT32_C(0xd80000ff));
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS
AppleAicDelayedPsciStartProcessor(ULONG ProcessorNumber, PVOID StartContext)
{
    PNTASI_AIC_CONTEXT Context = &gAic;
    NTASI_START_PROCESSOR_PSCI StartProcessor;
    volatile UCHAR *RegistrationAllowed;
    ULONG Expected;
    ULONGLONG SavedDaif;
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
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    /*
     * HalpInterruptStartProcessorPsci can return before the new processor has
     * run its GIC local-unit callback.  Merely sampling the aggregate mask
     * here therefore loses a race on the final AP: every wrapper can return
     * before the last bit appears, leaving the carrier installed forever.
     * Wait only for this invocation's AP callback.  The callback runs before
     * KiInitializeKernel's release barrier, so it does not depend on the BSP
     * completing the controller handoff.  Once this bit is visible, the last
     * BSP wrapper can execute the deferred handoff without doing so on an AP
     * whose KPCR/startup state is still changing.
     */
    Status = NtasiWaitForProcessorLocalReady(Context, ProcessorNumber);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    Expected = Context->ProcessorCount == 32
        ? MAXULONG
        : (UINT32_C(1) << Context->ProcessorCount) - 1;
    if ((ULONG)Context->InitializedProcessorMask != Expected) {
        return STATUS_SUCCESS;
    }
    /*
     * The final AP is held in its local-unit callback, so Windows cannot
     * mutate the cached timer mapping between observing the complete mask and
     * converting Unit 0.  Perform the conversion on the BSP with IRQ/FIQ
     * masked, then publish BspHandoffComplete to release that AP.  This
     * preserves the validated early handoff boundary without running
     * registration or InitializeIo on an AP whose KPCR/startup state is still
     * in transition.
     */
    SavedDaif = _ReadStatusReg(NTASI_ARM64_DAIF);
    _WriteStatusReg(NTASI_ARM64_DAIF,
                    SavedDaif | NTASI_DAIF_IRQ_FIQ_MASK);
    _InstructionSynchronizationBarrier();
    Status = NtasiSetPsciStartHook(Context, FALSE);
    if (NT_SUCCESS(Status)) {
        Status = NtasiTryFinishDeferredGicHandoff(Context);
    }
    if (NT_SUCCESS(Status)) {
        if (!Context->CarrierRemoved || !Context->Initialized) {
            Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        } else {
            InterlockedExchange(&Context->BspHandoffComplete, 1);
            KeMemoryBarrier();
#ifdef NTASI_ENABLE_NATIVE_FIQ
            (VOID)NtasiArmNativeFiq(Context);
            if (NtasiNativeFiqArmed(Context)) SavedDaif &= ~UINT64_C(0x40);
#endif
        }
    }
    _WriteStatusReg(NTASI_ARM64_DAIF, SavedDaif);
    _InstructionSynchronizationBarrier();
    return Status;
}

/* Selected native PCI MSI profile, readable with the exact image map.
 * Unknown profiles retain their existing StandardPin-only description. */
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

static BOOLEAN NtasiHasMsiBank(PNTASI_AIC_CONTEXT Context)
{
    struct ntasi_msi_profile Profile;
    BOOLEAN HasBank;
    if (Context == NULL) return FALSE;
    gNtasiMsiProfileGeneration = (ULONG)Context->Firmware.generation;
    gNtasiMsiProfileChipId = Context->Firmware.chip_id;
    gNtasiMsiProfileNrIrq = Context->Layout.nr_irq;
    gNtasiMsiProfileExpectedNrIrq = Context->Firmware.chip_id == 0x6050
        ? 3104 : NTASI_AIC2_T6020_NR_IRQ;
    HasBank = ntasi_msi_profile((uint32_t)Context->Firmware.generation,
        Context->Firmware.chip_id, Context->Layout.nr_irq, &Profile) != 0;
    if (HasBank) {
        gNtasiMsiProfile = Profile;
        gNtasiMsiBankActive = 1;
    } else if (((ULONG)Context->Firmware.generation == 2 &&
                Context->Firmware.chip_id == 0x6020) ||
               ((ULONG)Context->Firmware.generation == 3 &&
                Context->Firmware.chip_id == 0x6050)) {
        gNtasiMsiProfileMismatchCount += 1;
        NTASI_MARK(NTASI_STEP_MSI_PROFILE_MISS);
    }
    return HasBank;
}

static int NtasiMsiInitial(PNTASI_AIC_CONTEXT Context, uint32_t Controller,
    struct ntasi_aic2_hal_line_range *Ranges, size_t Count)
{
    struct ntasi_msi_profile Profile;
    if (!ntasi_msi_profile((uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id, Context->Layout.nr_irq, &Profile))
        return -1;
    return ntasi_msi_initial(&Profile, Controller, Ranges, Count);
}

static int NtasiMsiGraft(PNTASI_AIC_CONTEXT Context,
    struct ntasi_aic2_hal_line_range *Ranges, size_t Count,
    uint32_t CarrierMax, uint32_t MatureController)
{
    struct ntasi_msi_profile Profile;
    if (!ntasi_msi_profile((uint32_t)Context->Firmware.generation,
            Context->Firmware.chip_id, Context->Layout.nr_irq, &Profile))
        return -1;
    return ntasi_msi_graft(&Profile, Ranges, Count, CarrierMax, MatureController);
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
          !NtasiHasMsiBank(Context) ||
          Range->min_line != gNtasiMsiProfile.first ||
          Range->max_line != gNtasiMsiProfile.last ||
          Range->gsi_base != gNtasiMsiProfile.first ||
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
    if (NtasiHasMsiBank(Context)) {
        if (NtasiMsiInitial(Context,
                NTASI_AIC_REGISTRATION_UNIT_ID, Hardware,
                NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0) {
            NTASI_LOG(NTASI_STEP_LINES_FAIL);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        HardwareCount = NTASI_AIC2_T6020_LINE_RANGE_COUNT;
    } else {
        /*
         * Preserve the historical single StandardPin record byte-for-byte on
         * J316s/QEMU and on profiles without an established MSI bank.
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
    ULONG TargetCpu = 0;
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
    if (Enabled) {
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
            /* Device lines seen during boot are CPU0-routed if unspecified. */
            TargetCpu = 0;
            break;
        }
        if (TargetCpu >= Context->Firmware.main_cpu_count || TargetCpu >= 32) {
            TargetCpu = 0;
        }
    }
    Priority = State->Priority > 15 ? 15 : State->Priority;
    Context->LinePriority[FlatIrq] = (UCHAR)Priority;
    Context->TargetCpu[FlatIrq] = (UCHAR)TargetCpu;
    /*
     * TargetCpu above collapses the target to one CPU for AIC1's TARGET_CPU
     * register and for the priority admission rule.  AIC2/AIC3 cannot pin a
     * line, so also retain the full admissible set: it is the only thing that
     * tells the accept path whether the CPU hardware chose can actually run
     * this vector's ISR.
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
        BOOLEAN SignalEnabled =
            Enabled &&
            (!NtasiLineAdmissionIsPriorityGated(Context) ||
             Priority > (ULONG)Context->CurrentPriority[TargetCpu]);

        (VOID)NtasiWriteBank(Context,
                             SignalEnabled ? NTASI_AIC_NATIVE_MASK_CLEAR
                                           : NTASI_AIC_NATIVE_MASK_SET,
                             FlatIrq);
        KeMemoryBarrier();
        /* Close the same publish/priority race SetLineState guards against:
         * if TargetCpu's priority moved while we were writing, redo it once
         * now that the bookkeeping above is already visible. AIC2/AIC3 do
         * not use software priority gating, so their enabled state is stable
         * across this comparison and they remain unmasked. */
        if (SignalEnabled !=
            (Enabled &&
             (!NtasiLineAdmissionIsPriorityGated(Context) ||
              Priority >
                  (ULONG)Context->CurrentPriority[TargetCpu]))) {
            SignalEnabled = !SignalEnabled;
            (VOID)NtasiWriteBank(Context,
                                 SignalEnabled ? NTASI_AIC_NATIVE_MASK_CLEAR
                                               : NTASI_AIC_NATIVE_MASK_SET,
                                 FlatIrq);
        }
    }
    NTASI_QEMU_TRACE(UINT32_C(0xec000000) |
                     (Enabled ? UINT32_C(0x00800000) : 0) |
                     (((ULONG)State->TriggerMode & 1) << 22) |
                     ((Priority & 0xf) << 16) | (FlatIrq & 0xffff));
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
    HasMsi = NtasiHasMsiBank(Context);
    if (HasMsi) {
        if (NtasiMsiInitial(Context,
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
        if (NtasiMsiGraft(Context,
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
    HasMsi = NtasiHasMsiBank(Context);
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
    if (HasMsi) {
        if (NtasiMsiInitial(Context,
                NTASI_AIC_REGISTRATION_UNIT_ID, ExpectedHardware,
                NTASI_AIC2_T6020_LINE_RANGE_COUNT) != 0 ||
            NtasiMsiGraft(Context,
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
        (NtasiRegisteredU32(CachedIpiLines,
                            NTASI_REGISTERED_LINE_TYPE_OFFSET) !=
             InterruptLineSoftwareOnly &&
         NtasiRegisteredU32(CachedIpiLines,
                            NTASI_REGISTERED_LINE_TYPE_OFFSET) !=
             InterruptLineSoftwareOnlyProcessorLocal) ||
        NtasiRegisteredU32(CachedIpiLines, NTASI_REGISTERED_LINE_MAX_OFFSET) -
                NtasiRegisteredU32(CachedIpiLines,
                                   NTASI_REGISTERED_LINE_MIN_OFFSET) <
            4 ||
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
     * Move only the processor-local and IPI descriptors here.
     */
    for (Line = LineHead->Flink; Line != LineHead; Line = NextLine) {
        ULONG Type = NtasiRegisteredU32(
            Line, NTASI_REGISTERED_LINE_TYPE_OFFSET);

        NextLine = Line->Flink;
        if (Type != InterruptLineProcessorLocal &&
            Type != InterruptLineSoftwareOnlyProcessorLocal) {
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
    if (MovedLineCount != 2) {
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
    *SelectedIpiLines = AicIpiLines;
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
        *SelectedIpiLines != AicIpiLines ||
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
    Status = NtasiSetGicLocalHook(Context, FALSE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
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
    PLIST_ENTRY LineHead;
    PLIST_ENTRY Line;
    ULONG LineCount = 0;
    LONG NewCount;

    if (Context->CarrierRemoved) {
        return STATUS_SUCCESS;
    }
#if NTASI_DIAG_SKIP_CARRIER_REMOVAL
    /*
     * DIAGNOSTIC A/B: leave the BCM SocEntry carrier in place at unit 0 and our
     * AIC controller at NTASI_AIC_REGISTRATION_UNIT_ID.  Records step 42 and
     * returns success without touching Windows' controller list, so we can see
     * whether the post-InitializeIoUnit 0x5C bugcheck depends on the removal.
     */
    Context->CarrierRemoved = TRUE;
    NTASI_LOG(NTASI_STEP_CARRIER_SKIPPED);
    return STATUS_SUCCESS;
#endif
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

    /*
     * The line descriptors retain the registration unit independently of the
     * controller object.  Windows 26100.1 selects the software-local range at
     * RVA 0x452050 and passes its ControllerId to the interrupt-connect path.
     * Renaming only Ours leaves that lookup targeting the now-absent unit 1:
     * captured KiBugCheck2(0x5c, 0x200, 0x5250631, 0x11, STATUS_NOT_FOUND).
     * Validate the complete list before changing either the topology or IDs.
     */
    LineHead = (PLIST_ENTRY)((UCHAR *)Ours +
                             NTASI_REGISTERED_LINE_LIST_OFFSET);
    for (Line = LineHead->Flink; Line != LineHead; Line = Line->Flink) {
        if (Line == NULL || Line->Flink == NULL || Line->Blink == NULL ||
            Line->Flink->Blink != Line || Line->Blink->Flink != Line ||
            NtasiRegisteredU32(
                Line, NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) !=
                NTASI_AIC_REGISTRATION_UNIT_ID || ++LineCount > 8) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    if (LineCount == 0) {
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
    for (Line = LineHead->Flink; Line != LineHead; Line = Line->Flink) {
        *(volatile ULONG *)((UCHAR *)Line +
                            NTASI_REGISTERED_LINE_CONTROLLER_ID_OFFSET) =
            NTASI_AIC_UNIT_ID;
    }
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
        if (TargetCpu >= Context->Firmware.main_cpu_count || TargetCpu >= 32) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (Context->Layout.has_explicit_target) {
            uint64_t Address;
            volatile ULONG *TargetRegister;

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
        if (!NtasiLineMaySignal(Context, FlatIrq, TargetCpu)) {
            continue;
        }
        Status = NtasiWriteBank(Context, NTASI_AIC_NATIVE_MASK_CLEAR,
                                FlatIrq);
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
        Status = NtasiReplayCarrierLineStates(Context);
#ifdef NTASI_ENABLE_NATIVE_FIQ
        if (NT_SUCCESS(Status) && !NtasiNativeFiqArmed(Context))
            (VOID)NtasiArmNativeFiq(Context);
#endif
        return Status;
    }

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
    NTASI_LOG(NTASI_STEP_IOUNIT_OK);
#ifdef NTASI_ENABLE_NATIVE_FIQ
    /* The BSP local-unit callback can precede native controller publication.
     * Retry at the common initialized boundary, including BCM discovery. */
    if (!NtasiNativeFiqArmed(Context)) (VOID)NtasiArmNativeFiq(Context);
#endif
    return STATUS_SUCCESS;
}

#ifndef NTASI_IRQ_OWNER_TRACE
#define NTASI_IRQ_OWNER_TRACE 0
#endif
#if NTASI_IRQ_OWNER_TRACE
struct NTASI_IRQ_OWNER_RECORD {
    ULONG Sequence, Kind, Token, Hardware, Line, Depth;
};
__declspec(dllexport) volatile LONG NtasiIrqOwnerTraceCount[NTASI_AIC_MAX_CPUS];
__declspec(dllexport) volatile struct NTASI_IRQ_OWNER_RECORD
    NtasiIrqOwnerTrace[NTASI_AIC_MAX_CPUS][128];
static VOID NtasiTraceOwner(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                            ULONG Kind, ULONG Token, LONG Index)
{
    ULONG Sequence = (ULONG)InterlockedIncrement(&NtasiIrqOwnerTraceCount[Cpu]);
    volatile struct NTASI_IRQ_OWNER_RECORD *R =
        &NtasiIrqOwnerTrace[Cpu][(Sequence - 1u) & 127u];
    R->Sequence = 0;
    R->Kind = Kind; R->Token = Token;
    R->Hardware = Index >= 0 ? Context->Active[Cpu][Index].raw_event : 0;
    R->Line = Index >= 0 ? Context->Active[Cpu][Index].flat_irq : 0;
    R->Depth = (ULONG)Context->ActiveDepth[Cpu];
    _ReadWriteBarrier();
    __dmb(0xB);
    R->Sequence = Sequence;
}
#else
#define NtasiTraceOwner(Context, Cpu, Kind, Token, Index) ((void)0)
#endif

static ULONG NtasiAssignAckToken(PNTASI_AIC_CONTEXT Context, ULONG Cpu, LONG Depth)
{
    ULONG Token;
    do {
        Token = (++Context->NextAckToken[Cpu] & 0x7fffffffu) | 0x80000000u;
    } while (Token == 0x80000000u);
    Context->ActiveAckToken[Cpu][Depth] = Token;
    NtasiTraceOwner(Context, Cpu, 1, Token, Depth);
    return Token;
}

static VOID NtasiRetireAckToken(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                                LONG Index, LONG Depth)
{
    for (LONG Slot = Index; Slot + 1 < Depth; ++Slot) {
        Context->Active[Cpu][Slot] = Context->Active[Cpu][Slot + 1];
        Context->ActiveAckToken[Cpu][Slot] = Context->ActiveAckToken[Cpu][Slot + 1];
    }
    Context->Active[Cpu][Depth - 1] = (struct ntasi_aic_native_active_event){0};
    Context->ActiveAckToken[Cpu][Depth - 1] = 0;
    Context->ActiveDepth[Cpu] = Depth - 1;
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
        if (Context != NULL) {
            Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_ARGUMENTS;
        }
        return InterruptBeginFatalError;
    }
    Cpu = NtasiCurrentProcessor(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_CPU;
        Context->LastAcceptFatalCpu = Cpu;
        return InterruptBeginFatalError;
    }
    Context->LastAcceptFatalCpu = Cpu;
    Event = NtasiMmio32(Context, Context->Layout.event_address);
    if (Event == NULL) {
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_EVENT_MAP;
        return InterruptBeginFatalError;
    }

    /* Reading EVENT acknowledges and masks a hardware IRQ. Read exactly once. */
#if NTASI_ENABLE_SPTM_AIC
    Raw = (ULONG)NtasiSptmAicEvent();
#else
    Raw = READ_REGISTER_ULONG(Event);
#endif
    Context->LastAcceptFatalRaw = Raw;
    if ((Raw >> 16) == NTASI_AIC_EVENT_TYPE_HW) {
        NTASI_TRACE_HW_ACCEPT(Raw);
    }
    Depth = Context->ActiveDepth[Cpu];
    if (Depth < 0 || Depth >= (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_DEPTH;
        Context->LastAcceptFatalActiveRaw =
            Depth > 0 && Depth <= (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH
                ? Context->Active[Cpu][Depth - 1].raw_event : 0;
        return InterruptBeginFatalError;
    }
    Active = &Context->Active[Cpu][Depth];
    if (ntasi_aic_native_begin_event(&Context->Layout, Raw, Active,
                               &Result) != NTASI_AIC_NATIVE_OK) {
        Context->LastAcceptFatalReason = NTASI_ACCEPT_FATAL_DECODE;
        Context->LastAcceptFatalActiveRaw =
            Depth > 0 ? Context->Active[Cpu][Depth - 1].raw_event : 0;
        return InterruptBeginFatalError;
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
        return InterruptBeginSpurious;
    }
    if (Result.kind == NTASI_AIC_NATIVE_BEGIN_IPI) {
        if (Result.ipi_reason != NTASI_AIC_IPI_REASON_OTHER) {
            return InterruptBeginSpurious;
        }
        /*
         * Windows owns each accepted event until EOI, even when it defers
         * the interrupt at the current IRQL.  Re-reporting that active event
         * would append duplicate entries to its bounded deferred queue.
         * A new transport wake therefore consumes only newly pending work;
         * the classless path below retires redundant wake generations while
         * leaving already accepted events owned by Windows.
         */
        PoppedClass = FALSE;
        /*
         * A hardware line forwarded here by a processor that has no ISR for
         * its vector.  The source was already acknowledged and auto-masked by
         * that processor's EVENT read; this CPU owns it from now on, so adopt
         * the original hardware token.  EOI therefore matches the hardware
         * branch and performs the real AIC unmask.
         */
        if (NtasiPopForwardedLine(Cpu, &ForwardedRaw, &ForwardedIrq)) {
            *Active = (struct ntasi_aic_native_active_event){
                .raw_event = ForwardedRaw,
                .flat_irq = ForwardedIrq,
                .valid = true,
            };
            Context->ActiveDepth[Cpu] = Depth + 1;
            *Flags = NtasiAssignAckToken(Context, Cpu, Depth);
            if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
                Context->MaxActiveDepth = (ULONG)(Depth + 1);
            }
            /*
             * No IPI-token EOI will follow, so retire the transport wake here
             * exactly as the classless-generation path does, then re-ring if
             * this CPU still has queued work of any kind.
             */
            NtasiCommitFastIpiTransport();
            if (Context->PendingIpiMask[Cpu] != 0 ||
                Context->PendingLocalRequestMask[Cpu] != 0 ||
                NtasiForwardQueueHasWork(Cpu)) {
                (VOID)NtasiRingFastIpi(Context, Cpu);
            }

            InterlockedIncrement(&gNtasiForwardDispatched);
            *Line = (LONG)ntasi_aic_native_translate_physical_to_published(
                &Context->Layout, ForwardedIrq);
            return InterruptBeginLine;
        }
        if (NtasiPopPendingLocalRequest(Context, Cpu, &RequestedLine)) {
            /*
             * The Apple Fast-IPI is transport only.  Dispatch the exact
             * processor-local timer/PMU line Windows requested and remember
             * it in the active token until Windows commits it at EOI.
             */
            *Active = (struct ntasi_aic_native_active_event){
                .raw_event = Raw,
                .flat_irq = RequestedLine,
                .valid = true,
            };
            Context->ActiveDepth[Cpu] = Depth + 1;
            *Flags = NtasiAssignAckToken(Context, Cpu, Depth);
            if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
                Context->MaxActiveDepth = (ULONG)(Depth + 1);
            }
            *Line = (LONG)RequestedLine;
            return InterruptBeginLine;
        } else if (Result.ipi_carrier) {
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
        } else if (!NtasiPopPendingIpiClass(Context, Cpu, &IpiClass)) {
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
            NtasiCommitFastIpiTransport();
            if (Context->PendingIpiMask[Cpu] != 0 ||
                Context->PendingLocalRequestMask[Cpu] != 0 ||
                NtasiForwardQueueHasWork(Cpu)) {
                (VOID)NtasiRingFastIpi(Context, Cpu);
            }
            return InterruptBeginSpurious;
        } else {
            PoppedClass = TRUE;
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
            Context->LastAcceptFatalActiveRaw =
                Depth > 0 ? Context->Active[Cpu][Depth - 1].raw_event : 0;
            return InterruptBeginFatalError;
        }
        Context->ActiveDepth[Cpu] = Depth + 1;
            *Flags = NtasiAssignAckToken(Context, Cpu, Depth);
        if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
            Context->MaxActiveDepth = (ULONG)(Depth + 1);
        }
        *Line = (LONG)(NTASI_AIC_LINE_FAST_IPI + IpiClass);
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
        *Line = (LONG)NTASI_GIC_GTDT_VIRTUAL_LINE;
        NTASI_QEMU_TRACE(UINT32_C(0xd3000000) |
                         NTASI_GIC_GTDT_VIRTUAL_LINE);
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
        return InterruptBeginSpurious;
    }
    /*
     * AIC2/AIC3 have no OS-programmable per-IRQ target register, so hardware
     * may hand a peripheral IRQ to any online core.  Windows installs the
     * vector's ISR only on the processors in the interrupt's connection
     * affinity and reports that set to us as SetLineState's ProcessorTarget.
     * Dispatching here when this CPU is outside that set makes KiPlayInterrupt
     * find a NULL per-CPU ISR slot and bugcheck TRAP_CAUSE_UNKNOWN 0x12
     * (observed on J414s as 0x12 (1, 0xb00, 0, 0) for xHCI line 1274).
     *
     * The source is already acknowledged and auto-masked, so it is safe to
     * hand the token to a processor that can service it and return spurious
     * here: the AIC unmask happens at that processor's EOI.  AIC1 keeps its
     * historical path because its TARGET_CPU register already pins delivery.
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
    if (!Context->Layout.has_explicit_target && Active->valid &&
        !NtasiLineIsProcessorLocal(Result.flat_irq) &&
        Result.flat_irq < NTASI_AIC_MAX_FLAT_IRQS) {
        ULONG ForwardCpu = 0;
        ULONG ForwardSlot = 0;

        if (ntasi_aic_forward_select(
                (uint32_t)gNtasiLineTargetMask[Result.flat_irq],
                (uint32_t)Context->ProcessorPresent, Cpu, &ForwardCpu) ==
            NTASI_AIC_FORWARD_REMOTE) {
            if (NtasiPushForwardedLine(ForwardCpu, Raw, Result.flat_irq,
                                       &ForwardSlot)) {
                if (NT_SUCCESS(NtasiRingFastIpi(Context, ForwardCpu))) {
                    *Active = (struct ntasi_aic_native_active_event){0};
                    InterlockedIncrement(&gNtasiForwardSent);
                    return InterruptBeginSpurious;
                }
                /*
                 * The wake failed.  Reclaim the entry so the line is not
                 * stranded waiting for an unrelated future IPI; if the target
                 * already consumed it, it owns the token and we must not
                 * dispatch it a second time.
                 */
                if (!NtasiReclaimForwardedLine(ForwardCpu, ForwardSlot)) {
                    *Active = (struct ntasi_aic_native_active_event){0};
                    InterlockedIncrement(&gNtasiForwardSent);
                    return InterruptBeginSpurious;
                }
            }
            /*
             * Fail open: dispatch locally rather than lose a real device
             * interrupt.  This is the pre-forwarding behaviour and is only
             * reached when the queue is full or the wake could not be sent.
             */
            InterlockedIncrement(&gNtasiForwardDropped);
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
    if (Active->valid) {
        Context->ActiveDepth[Cpu] = Depth + 1;
            *Flags = NtasiAssignAckToken(Context, Cpu, Depth);
        if ((ULONG)(Depth + 1) > Context->MaxActiveDepth) {
            Context->MaxActiveDepth = (ULONG)(Depth + 1);
        }
    }
    return InterruptBeginLine;
}

static VOID AppleAicEndOfInterrupt(PVOID InternalData, ULONG RawEvent)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    struct ntasi_aic_native_active_event *Active;
    struct ntasi_aic_native_eoi_operation Operation;
    volatile ULONG *Register;
    BOOLEAN Reenable;
    ULONG Cpu;
    LONG Depth;
    LONG Index;
    ULONG HardwareRaw;

    if (Context == NULL) {
        return;
    }
    NTASI_TRACE_EOI(RawEvent);
    Cpu = NtasiCurrentProcessor(Context);
    if (Cpu >= NTASI_AIC_MAX_CPUS) {
        return;
    }
    Depth = Context->ActiveDepth[Cpu];
    if (Depth <= 0 || Depth > (LONG)NTASI_AIC_MAX_ACTIVE_DEPTH) {
        NtasiTraceOwner(Context, Cpu, 3, RawEvent, -1);
        return;
    }
    for (Index = 0; Index < Depth; ++Index) {
        if (Context->ActiveAckToken[Cpu][Index] == RawEvent &&
            Context->Active[Cpu][Index].valid)
            break;
    }
    if (Index == Depth) {
        NtasiTraceOwner(Context, Cpu, 3, RawEvent, -1);
        return;
    }
    NtasiTraceOwner(Context, Cpu, 2, RawEvent, Index);
    Active = &Context->Active[Cpu][Index];
    HardwareRaw = Active->raw_event;
    /*
     * Fast IPI delivery is a transaction with m1n1.  Accept moved one class
     * out of PendingIpiMask into this per-CPU Active slot; EOI is the only
     * point at which it is safe to acknowledge IPI_SR_EL1 and let m1n1 retire
     * the transport wake.  This leaves a new same-class bit published after
     * accept intact for the next transaction.
     */
    if (((HardwareRaw >> 16) & UINT32_C(0xff)) ==
            NTASI_AIC_EVENT_TYPE_IPI) {
#ifdef NTASI_ENABLE_NATIVE_FIQ
        NtasiNativeFiqComplete(Context, Active->flat_irq);
#endif
        NtasiRetireAckToken(Context, Cpu, Index, Depth);
        NtasiCommitFastIpiTransport();
        if (Context->PendingIpiMask[Cpu] != 0 ||
            Context->PendingLocalRequestMask[Cpu] != 0 ||
            NtasiForwardQueueHasWork(Cpu)) {
            (VOID)NtasiRingFastIpi(Context, Cpu);
        }
        return;
    }
    /*
     * The callback's second argument is the opaque acknowledge token emitted
     * through AcceptAndGetSource's third argument, not the translated line.
     * GIC writes this value back to ICC_EOIR; AIC uses it to match the active
     * EVENT before re-enabling the auto-masked hardware source.
     */
    /*
     * Reading AIC EVENT acknowledges and auto-masks a hardware source.  AIC2
     * and AIC3 do not expose AIC1's OS-programmable per-IRQ CPU target, so an
     * ordinary peripheral IRQ may be accepted on any online processor.  The
     * bookkeeping TargetCpu is therefore not a delivery contract on those
     * generations and must not veto EOI re-enable.
     *
     * The old NtasiLineMaySignal() check made the auto-mask permanent whenever
     * hardware delivered an IRQ on a CPU other than TargetCpu.  This is the
     * exact state captured for T6020 xHCI: physical line 1274 was Enabled=1,
     * its EVENT had completed (Active[] all clear), but MASK_SET still read
     * bit 26 set and IMAN.IP/USBSTS.EINT remained asserted.  Linux's AIC2
     * driver follows the hardware contract directly: EOI unmasks whenever the
     * IRQ is administratively enabled.  Preserve the stricter target/priority
     * admission rule only for AIC1, where an explicit target register exists.
     */
    Reenable = Context->Layout.has_explicit_target
        ? NtasiLineMaySignal(Context, Active->flat_irq, Cpu)
        : NtasiLineIsEnabled(Context, Active->flat_irq);
    if (ntasi_aic_native_complete_event(
            &Context->Layout, Active, HardwareRaw, Reenable,
            &Operation) != NTASI_AIC_NATIVE_OK) {
        return;
    }
    NtasiRetireAckToken(Context, Cpu, Index, Depth);
    if (Operation.write_mask_clear) {
        Register = NtasiMmio32(Context, Operation.address);
        if (Register != NULL) {
            WRITE_REGISTER_ULONG(Register, Operation.value);
        }
    }
}

static NTSTATUS
AppleAicSetLineState(PVOID InternalData, INTERRUPT_LINE *Line,
                      INTERRUPT_LINE_STATE *State)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONG FlatIrq;
    ULONG Priority;
    ULONG TargetCpu;
    BOOLEAN Enabled;
    BOOLEAN SignalEnabled;

    if (Context == NULL || Line == NULL || State == NULL ||
        Line->UnitId != NTASI_AIC_UNIT_ID) {
        return STATUS_INVALID_PARAMETER;
    }
    NTASI_LOG(NTASI_STEP_SETLINE_ENTER); /* progress: Windows drives line setup */
    FlatIrq = (ULONG)Line->Line;
    if (Context->CarrierRemoved && FlatIrq < NTASI_AIC_FIRST_STANDARD_LINE) {
        /*
         * The preserved Unit-0 compatibility record replays its GIC-private
         * output/SGI lines after the callbacks become AIC-owned.  They have no
         * AIC hardware equivalent; native Fast-IPIs use the Apple sentinel
         * range, so acknowledging these stale states is safe and required.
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
        NtasiRememberLineState(Context, FlatIrq, Enabled);
        if (Enabled) {
            NTASI_MARK(NTASI_STEP_CARRIER_TIMER_ON);
#ifdef NTASI_ENABLE_NATIVE_FIQ
            (VOID)NtasiArmNativeFiq(Context);
#endif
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
#ifdef NTASI_ENABLE_NATIVE_FIQ
            /* This callback publishes the local clock after the early unit
             * initialization attempts. Arm only clock lines; the helper
             * also checks that controller handoff has completed. */
            if (FlatIrq == NTASI_AIC_LINE_TIMER_PHYS ||
                FlatIrq == NTASI_AIC_LINE_TIMER_VIRT)
                (VOID)NtasiArmNativeFiq(Context);
#endif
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

    TargetCpu = 0;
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
    } else if (Enabled && !Context->Layout.has_explicit_target) {
        TargetCpu = 0;
    }
    Priority = State->Priority > 15 ? 15 : State->Priority;
    {
        NTSTATUS Status;
        UCHAR PreviousPriority = Context->LinePriority[FlatIrq];
        UCHAR PreviousTarget = Context->TargetCpu[FlatIrq];
        BOOLEAN PreviousEnabled = NtasiLineIsEnabled(Context, FlatIrq);
        LONG PreviousTargetMask =
            FlatIrq < NTASI_AIC_MAX_FLAT_IRQS
                ? gNtasiLineTargetMask[FlatIrq]
                : 0;
        ULONG Attempt;

        /*
         * Publish the line's bookkeeping BEFORE choosing its mask, not after.
         *
         * AppleAicSetPriority re-evaluates masks once they are set (on AIC1,
         * where admission is priority-gated), and it skips any line it cannot
         * yet see as enabled,
         * acting only on a priority *transition* across the line's priority.
         * With the publish last, a concurrent IRQL drop on TargetCpu lands in
         * the window between our mask write and the publish: that pass skips
         * the line because it is not enabled yet, we leave MASK_SET behind
         * because TargetCpu looked busy when we sampled it, and no later
         * transition crosses the same boundary.  The line then stays masked
         * for the life of the boot even though NtasiLineMaySignal says it may
         * signal.  NtasiReconcileMaskWindow now repairs that divergence
         * whatever causes it, but publishing first is still what keeps the
         * common case correct instead of merely recoverable.
         * That is exactly how xHCI IRQ 1274 ended up asserted in
         * HW_STATE, enabled at priority 11 with TargetCpu 0 sitting at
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
        KeMemoryBarrier();

        /*
         * Re-sample after writing and correct ourselves if TargetCpu's
         * priority moved underneath us.  Bounded: once the state above is
         * visible, any further transition is handled by SetPriority itself,
         * so this only has to close the publish window.
         */
        for (Attempt = 0; Attempt < 4; ++Attempt) {
            SignalEnabled =
                Enabled &&
                (!NtasiLineAdmissionIsPriorityGated(Context) ||
                 Priority > (ULONG)Context->CurrentPriority[TargetCpu]);
            Status = NtasiWriteBank(
                Context,
                SignalEnabled ? NTASI_AIC_NATIVE_MASK_CLEAR
                              : NTASI_AIC_NATIVE_MASK_SET,
                FlatIrq);
            if (!NT_SUCCESS(Status)) {
                break;
            }
            KeMemoryBarrier();
            if (SignalEnabled ==
                (Enabled &&
                 (!NtasiLineAdmissionIsPriorityGated(Context) ||
                  Priority >
                      (ULONG)Context->CurrentPriority[TargetCpu]))) {
                break;
            }
        }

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
            KeMemoryBarrier();
            return Status;
        }

        if (Enabled && Context->CarrierRemoved &&
            FlatIrq == NTASI_GIC_GTDT_VIRTUAL_LINE) {
            NTASI_MARK(NTASI_STEP_CARRIER_TIMER_ON);
        }
        return Status;
    }
}

static VOID AppleAicSetPriority(PVOID InternalData, ULONG Priority)
{
    PNTASI_AIC_CONTEXT Context = (PNTASI_AIC_CONTEXT)InternalData;
    ULONG Cpu;
    ULONG FlatIrq;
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
#ifdef NTASI_ENABLE_NATIVE_FIQ
    /* Common BSP/AP boundary after the processor-local timer is connected.
     * Early local-unit/IO-unit callbacks intentionally leave the bridge live. */
    if (NewPriority < 13 && !NtasiNativeFiqArmed(Context))
        (VOID)NtasiArmNativeFiq(Context);
#endif
    OldPriority = (ULONG)InterlockedExchange(
        &Context->CurrentPriority[Cpu], (LONG)NewPriority);
    NTASI_QEMU_TRACE(UINT32_C(0xeb000000) | ((Cpu & 0xff) << 8) |
                     (NewPriority & 0xff));
    if (OldPriority == NewPriority) {
        return;
    }
    if (!NtasiLineAdmissionIsPriorityGated(Context)) {
        /*
         * Still reconcile a bounded window: this is the only routine that runs
         * regularly on every processor, so it is where the self-healing sweep
         * belongs.  It costs far less than the 1961-line walk it replaces.
         */
        NtasiReconcileMaskWindow(Context, Cpu);
        /*
         * AIC2/AIC3: masks do not encode IRQL, so there is nothing to
         * re-evaluate.  Returning here is not merely an optimisation -- it
         * removes the only writer that could mask an enabled line behind the
         * EOI path's back and then fail to reopen it, because the loop below
         * acts only on a TRANSITION across a line's priority and only for
         * lines whose TargetCpu equals the CPU it happens to run on.  With
         * TargetCpu pinned to 0 on these generations, a line masked during a
         * CPU-0 excursion is reopened only by the exact reciprocal CPU-0
         * transition; miss it once and the line is stranded for the boot.
         *
         * CurrentPriority[] is still maintained above, so re-enabling the
         * gate (AIC1, or a future generation that gains a real per-IRQ target
         * register) needs no other change.
         */
        return;
    }
    for (FlatIrq = 0; FlatIrq < Context->Layout.nr_irq; ++FlatIrq) {
        ULONG LinePriority;
        BOOLEAN WasAllowed;
        BOOLEAN IsAllowed;

        if (!NtasiLineIsEnabled(Context, FlatIrq) ||
            Context->TargetCpu[FlatIrq] != Cpu) {
            continue;
        }
        LinePriority = Context->LinePriority[FlatIrq];
        WasAllowed = LinePriority > OldPriority;
        IsAllowed = LinePriority > NewPriority;
        if (WasAllowed == IsAllowed) {
            continue;
        }
        (VOID)NtasiWriteBank(
            Context,
            IsAllowed ? NTASI_AIC_NATIVE_MASK_CLEAR
                      : NTASI_AIC_NATIVE_MASK_SET,
            FlatIrq);
    }
}

static NTSTATUS
NtasiRingFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu)
{
    struct ntasi_aic2_ipi_request Request;
    ULONG Self;

    if (TargetCpu >= Context->ProcessorCount ||
        !NtasiProcessorIsPresent(Context, TargetCpu)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        WRITE_REGISTER_ULONG(
            (volatile ULONG *)(Context->Registers +
                               NTASI_QEMU_IPI_DOORBELL),
            TargetCpu);
        return STATUS_SUCCESS;
    }
    Self = NtasiCurrentProcessor(Context);
    if (Self >= Context->ProcessorCount) {
        return STATUS_DEVICE_NOT_READY;
    }

#if NTASI_NATIVE_IPI_PROBE
    volatile ULONGLONG *Probe=NtasiNativeIpiTrace[Self];
    Probe[0]++;Probe[2]=TargetCpu;Probe[5]=Context->Mpidrs[Self];
    Probe[6]=Context->Mpidrs[TargetCpu];Probe[1]=1;
    __dmb(0xB); /* ish: publish marker before touching native IPI hardware */
#endif
    if (ntasi_aic2_build_fast_ipi(Context->Mpidrs[Self],
                                  Context->Mpidrs[TargetCpu], TRUE,
                                  &Request) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
#if NTASI_NATIVE_IPI_PROBE
    Probe[3]=Request.reg;Probe[4]=Request.value;
    Probe[7]=_ReadStatusReg(ARM64_SYSREG(3,3,4,2,1)); /* DAIF */
    Probe[1]=2;__dmb(0xB);
#endif
    if (Request.reg == NTASI_AIC2_IPI_LOCAL) {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 0, 0), Request.value);
    } else {
        _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 0, 1), Request.value);
    }
#if NTASI_NATIVE_IPI_PROBE
    Probe[1]=3;__dmb(0xB);
#endif
    _InstructionSynchronizationBarrier();
#if NTASI_NATIVE_IPI_PROBE
    Probe[1]=4;__dmb(0xB);
#endif
    return STATUS_SUCCESS;
}

static VOID
NtasiCommitFastIpiTransport(VOID)
{
    if (NTASI_ENABLE_QEMU_IPI_DOORBELL) {
        return;
    }
    _WriteStatusReg(ARM64_SYSREG(3, 5, 15, 1, 1),
                    NTASI_AIC_IPI_PENDING);
    _InstructionSynchronizationBarrier();
}

static NTSTATUS
NtasiQueueFastIpi(PNTASI_AIC_CONTEXT Context, ULONG TargetCpu,
                  ULONG IpiClass)
{
    LONG Bit;
    LONG Previous;
    NTSTATUS Status;

    if (IpiClass >= NTASI_AIC_IPI_LINE_COUNT) {
        return STATUS_INVALID_PARAMETER;
    }
    Bit = (LONG)(UINT32_C(1) << IpiClass);
    Previous = InterlockedOr(&Context->PendingIpiMask[TargetCpu], Bit);
    /*
     * Fast IPIs are wake edges, not level-triggered interrupt lines.  Always
     * ring after publishing the class even when another class (or an earlier
     * request of this class) is already pending.  Suppressing the edge made a
     * single m1n1/HCR delivery race permanent: Windows left CPUs in a shared
     * KeIpiGenericCall packet, while this bitmap and m1n1's pending flags had
     * both already returned to zero.  A redundant edge is harmless because
     * the Windows IPI dispatcher coalesces its own per-CPU work summary.
     */
    Status = NtasiRingFastIpi(Context, TargetCpu);
    if (!NT_SUCCESS(Status) && (Previous & Bit) == 0) {
        /* Roll back only the bit this call introduced. */
        InterlockedAnd(&Context->PendingIpiMask[TargetCpu], ~Bit);
    }
    return Status;
}

static BOOLEAN
NtasiPopPendingIpiClass(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                        PULONG IpiClass)
{
    LONG Pending;
    LONG Updated;
    ULONG Index;

    for (;;) {
        Pending = Context->PendingIpiMask[Cpu];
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
    ULONG Index;
    LONG Bit;
    LONG Previous;
    NTSTATUS Status;

    if (!NtasiLineIsProcessorLocal(FlatIrq)) {
        return STATUS_INVALID_PARAMETER;
    }
    Index = FlatIrq - NTASI_AIC_LINE_TIMER_PHYS;
    if (Index >= 31) {
        return STATUS_INVALID_PARAMETER;
    }
    Bit = (LONG)(UINT32_C(1) << Index);
    Previous = InterlockedOr(&Context->PendingLocalRequestMask[TargetCpu],
                             Bit);
    Status = NtasiRingFastIpi(Context, TargetCpu);
    if (!NT_SUCCESS(Status) && (Previous & Bit) == 0) {
        InterlockedAnd(&Context->PendingLocalRequestMask[TargetCpu], ~Bit);
    }
    return Status;
}

static BOOLEAN
NtasiPopPendingLocalRequest(PNTASI_AIC_CONTEXT Context, ULONG Cpu,
                            PULONG FlatIrq)
{
    LONG Pending;
    LONG Updated;
    ULONG Index;

    for (;;) {
        Pending = Context->PendingLocalRequestMask[Cpu];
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
    NTASI_LOG(NTASI_STEP_STARTPROC); /* progress: Windows started a processor */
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
    RtlZeroMemory((PVOID)Context->PendingIpiMask,
                  sizeof(Context->PendingIpiMask));
    RtlZeroMemory((PVOID)Context->PendingLocalRequestMask,
                  sizeof(Context->PendingLocalRequestMask));
    RtlZeroMemory(Context->Active, sizeof(Context->Active));
    RtlZeroMemory((PVOID)Context->ActiveDepth,
                  sizeof(Context->ActiveDepth));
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
    /* Keep GENERATE_MESSAGE clear: the T6020 V2m descriptor is sufficient.
     * HAS_LOCAL_UNIT (0x1) is REQUIRED for the standalone/BC2836-SocEntry path:
     * without it Windows initializes the I/O unit (InitializeIoUnit succeeds)
     * but never calls InitializeLocalUnit, then bugchecks 0x5C for lack of a
     * per-CPU interrupt controller. In the GICv3-carrier design the carrier
     * carried this bit; here the AIC is the sole controller and must advertise
     * it so HalpInterruptInitializeLocalUnit drives AppleAicInitializeLocalUnit. */
    Initialization.Capabilities =
        NTASI_INTERRUPT_CAP_HAS_LOCAL_UNIT | NTASI_INTERRUPT_CAP_IPI_MASK;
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
     * NOT YET VALIDATED ON HARDWARE.  It is off by default: AICv2 has no
     * per-IRQ affinity at all, so the HAL's Fast-IPI forwarding -- not any
     * Windows-side targeting model -- remains the mechanism that actually
     * guarantees a line reaches a processor with an ISR for its vector.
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
    if (NtasiHasMsiBank(&gAic)) {
        for (AliasIndex = 0; AliasIndex < gAic.Layout.aliases.count;
             ++AliasIndex) {
            const struct ntasi_aic_native_alias *Alias =
                &gAic.Layout.aliases.entries[AliasIndex];

            if ((NtasiMsiBankLine(Alias->published_gsiv) ||
                 NtasiMsiBankLine(Alias->physical_irq))) {
                /*
                 * The MSI allocator owns the platform bank as a separate line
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
    gAic.PendingResourceGroup = (PVOID)ResourceGroup;
    gAic.PendingResourceDescriptor = (PVOID)Descriptor;
    Status = NtasiRegisterAic(Handle, Descriptor);
    NTASI_MARK(NTASI_STEP_RETURN);
    return Status;
}

#ifdef NTASI_ENABLE_NATIVE_FIQ
/*
 * ============================================================================
 * Native raw-FIQ integration surface (design section 3, "HAL integration
 * surface"). Gated by NTASI_ENABLE_NATIVE_FIQ; contributes nothing to the
 * default build. A tiny, explicit set of shims over the file-static helpers so
 * the FIQ-HAL glue (HalExtNativeFiq.c, a separate translation unit) is a
 * bolt-on rather than a rewrite of this controller, plus the correct-IRQL
 * repost doorbell -- one of the two items the design leaves for integration
 * (the other, the hvc wrappers, is HalExtNativeFiqStub.asm).
 * ============================================================================
 */

/* The extension's singleton controller context (it publishes exactly one). */
PNTASI_AIC_CONTEXT NtasiNativeFiqContext(void)
{
    return &gAic;
}

/* Public shim over the static NtasiCurrentProcessor(). */
ULONG NtasiCurrentProcessorPublic(PNTASI_AIC_CONTEXT Context)
{
    return NtasiCurrentProcessor(Context);
}

/* Match the work sources in AcceptAndGetSource, without taking ownership.
 * Queue publishers store their work before ringing Fast IPI. */
BOOLEAN NtasiNativeFiqWorkPending(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS) {
        return FALSE;
    }
    return Context->PendingIpiMask[Cpu] != 0 ||
           Context->PendingLocalRequestMask[Cpu] != 0 ||
           NtasiForwardQueueHasWork(Cpu);
}

/* Public shim over the static NtasiLineIsEnabled(). */
BOOLEAN NtasiLineIsEnabledPublic(PNTASI_AIC_CONTEXT Context, ULONG FlatIrq)
{
    return NtasiLineIsEnabled(Context, FlatIrq);
}

/*
 * Correct-IRQL repost self-doorbell (design section 3; open item sections 1 /
 * 7.1). Raise a reserved per-CPU AIC SOFTWARE IRQ to the current CPU so Windows
 * re-enters through the ordinary IRQ vector -> AppleAicAcceptAndGetSource,
 * which pops the reposted PendingLocalRequestMask / PendingIpiMask at the
 * correct IRQL. An AIC hardware line is delivered as an IRQ (IMO==0), unlike a
 * Fast-IPI (an Apple FIQ that, under FMO==0, would re-enter the FIQ callback).
 *
 * Per-CPU AIC-targeting guard: delivering an AIC sw_set to a specific CPU other
 * than 0 is UNPROVEN on AIC2/AIC3 (value 0 lands on CPU0; 1..15 produce no
 * EVENT; aic_set_affinity is a no-op). The host-tested ntasi_fiq_doorbell_route()
 * encodes that guard: only CPU0 uses the AIC SW-IRQ; any other CPU returns
 * STATUS_NOT_SUPPORTED so the caller keeps the software doorbell rather than
 * misdelivering to CPU0.
 */
NTSTATUS NtasiNativeFiqRaiseDoorbell(PNTASI_AIC_CONTEXT Context, ULONG Cpu)
{
    if (Context == NULL || Cpu >= NTASI_AIC_MAX_CPUS) {
        return STATUS_INVALID_PARAMETER;
    }
#if NTASI_ENABLE_SPTM_AIC
    /* Raw FIQ is handled and quenched by EL1. Until a per-CPU hardware IRQ
     * doorbell is verified, use the existing correct-IRQL OTHER transport on
     * every CPU. This profile still has one HVC per admitted interrupt; it is
     * not an all-source zero-trap interrupt implementation. */
    return NtasiHvcNativeFiqDoorbell(1) == WIN_FIQ_ARM_MAGIC ?
           STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
#endif
    if (ntasi_fiq_doorbell_route(Cpu, TRUE) != NTASI_FIQ_DOORBELL_AIC_SWSET) {
        /* Non-CPU0: unproven self-targeting -> software fallback. */
        return STATUS_NOT_SUPPORTED;
    }
#if NTASI_AIC_NATIVE_FIQ_DOORBELL_LINE == 0u
    /*
     * Firmware has not reserved a doorbell line yet (the Mu native-AIC ACPI
     * prerequisite). Never raise an invented AIC line; keep the software path.
     */
    return STATUS_NOT_SUPPORTED;
#else
    /*
     * CPU0 path: raise the reserved per-CPU AIC software IRQ via the SW_SET
     * bank. The reserved number is the physical AIC line (no published->physical
     * translation), and its target defaults to CPU0.
     */
    return NtasiWriteBank(Context, NTASI_AIC_NATIVE_SW_SET,
                          NTASI_AIC_NATIVE_FIQ_DOORBELL_LINE);
#endif
}
#endif /* NTASI_ENABLE_NATIVE_FIQ */
