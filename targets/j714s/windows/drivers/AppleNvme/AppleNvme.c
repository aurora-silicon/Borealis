/* SPDX-License-Identifier: MIT */
/*
 * Boot-start StorPort miniport for Apple ANS internal NVMe storage.
 *
 * Mu publishes a generated ACPI device with three ordered memory resources
 * for legacy profiles: ASC CPU/mailbox, ANS NVMe, and SART.  J414s/SARTv3
 * adds exact four-byte PMGR resources for the ANS2 domain and the complete
 * APCIE_ST dependency chain (ADT spellings; see
 * ntasi_ans_pmgr_power_sequence[] for the ordering and the _CRS mapping).
 * The hardware ID selects the T8015/SARTv0, modern/SARTv2, or modern/SARTv3
 * contract in the INF: Mu emits ACPI\NTAS2003 for J414s/T6020, which the INF
 * maps to "profile=modern;sart=3" -> AppleNvmeProfileModernSart3, the only
 * profile that carries the PMGR resources.  All controller traffic is native
 * ANS; no PCIe NVMe or GIC compatibility path is involved.
 */

#include "AppleNvme.h"
#include "AppleNvmeTelemetry.h"

#include <limits.h>
#include <string.h>

#define APPLE_NVME_LOG_ERROR 1u
#define APPLE_NVME_LOG_INFO  2u

/*
 * Bring-up diagnostics must be readable on this platform without a kernel
 * debugger, which constrains both the API and the level:
 *
 *  - StorPortDebugPrint routes to storport's own component filter, whose
 *    mask reads 0 on every boot here, so nothing it emits survives.  These
 *    calls therefore use DbgPrintEx directly.
 *  - nt!NtQueryDebugFilterState falls back to Kd_WIN2000_Mask when a
 *    component mask is 0, and Kd_WIN2000_Mask defaults to 1 == bit 0, so
 *    ONLY DPFLTR_ERROR_LEVEL (0) reaches nt!KdPrintCircularBuffer.  Anything
 *    at WARNING/TRACE/INFO is invisible on this hardware.  Note that the
 *    pre-existing APPLE_NVME_LOG_ERROR is 1, i.e. WARNING, not ERROR.
 *  - KdPrintEx expands to nothing unless DBG is defined, and this driver's
 *    macOS cross-build (tools/driver build nvme) does not define it,
 *    so the DBG-gated wrapper is not used.  Same reasoning as
 *    drivers/AppleBcmWifi/AppleBcmWifi.c's WIFI_LOG.
 *
 * Every ANS_LOG call is therefore unconditionally compiled and emitted at
 * DPFLTR_ERROR_LEVEL.  Keep it to bring-up stages and failures; it is not a
 * per-I/O trace facility.
 */
#ifndef NTASI_ANS_DEBUG_RECORD
#define NTASI_ANS_DEBUG_RECORD 0
#endif
#ifndef NTASI_ANS_POOL_ALLOCATION_PROBE
#define NTASI_ANS_POOL_ALLOCATION_PROBE 0
#endif
#if NTASI_ANS_DEBUG_RECORD
/* Opt-in boot-lifetime observation for an owned guest debugger. No hardware
 * operation, private buffer address, or interrupt path logging is added. */
__declspec(dllexport) volatile ULONGLONG AppleNvmeDebugRecord[32] = {
    0x47424435454d564eULL /* "NVME5DBG" */
};
#define ANS_RECORD(_index, _value) (AppleNvmeDebugRecord[_index] = (ULONGLONG)(_value))
#define ANS_COUNT(_index) (AppleNvmeDebugRecord[_index]++)
#else
#define ANS_RECORD(_index, _value) ((void)0)
#define ANS_COUNT(_index) ((void)0)
#endif

#define ANS_LOG(_format, ...)                                               \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,                     \
               "AppleNvme: " _format, __VA_ARGS__)

/*
 * Progress channel to the hypervisor, for boots where ANS_LOG cannot be read.
 *
 * MEASURED on J813 2026-08-14: ANS_LOG produced nothing at all even with
 * "Debug Print Filter\IHVDRIVER=1" seeded and Kd_IHVDRIVER_Mask confirmed 1 on
 * the live guest, because that WinPE boots with KdDebuggerEnabled=0 and
 * KdPitchDebugger=1 -- DbgPrintEx short-circuits before the filter is ever
 * consulted, so nt!KdPrintCircularBuffer stays empty.  The filter mask is
 * necessary but NOT sufficient; the BCD must also enable the debugger, and
 * doing that here would point KDCOM at a UART m1n1 owns.
 *
 * The other readouts fail for structural reasons, not fixable ones: the
 * StartTelemetry record is published to the registry and nothing on the host
 * can read a guest hive, and a physical-page drop like AppleMtpHid's would
 * need its own firmware carveout (that page is the tail of MTP's).
 *
 * So reuse the channel that already works and needs neither: m1n1's leaf-SMC
 * handler (hv_exc.c, HV_TIMER_REFLECT_CALL_PROGRESS) prints x2 straight into
 * the boot log.  It needs no symbols, no debugger, no module list and no
 * registry, and it is the SAME handler and magic the AIC HAL extension uses,
 * so no m1n1 change is required -- which keeps the WinPE image the only
 * variable that changes between boots.
 *
 * Unrecognised leaf SMCs are ignored by the hypervisor, and every boot of this
 * driver runs under m1n1.  Compile it out with -DNTASI_ANS_HV_PROGRESS=0.
 */
#ifndef NTASI_ANS_HV_PROGRESS
#define NTASI_ANS_HV_PROGRESS 1
#endif

#define ANS_HV_CALL_MAGIC    UINT64_C(0x4e54414943) /* "NTAIC" */
#define ANS_HV_CALL_PROGRESS UINT64_C(0x103)
/* Tags our records so AIC HAL steps (small integers) can never be confused
 * with them, and keeps the packed value positive in m1n1's signed %ld. */
#define ANS_HV_TAG           UINT64_C(0x5A5A)
#define ANS_HV_KIND_ENTRY    1u /* DriverEntry ran */
#define ANS_HV_KIND_FIND     2u /* HwFindAdapter entry; status = range count */
#define ANS_HV_KIND_STAGE    3u /* CaptureStartTelemetry: stage + status */
#define ANS_HV_KIND_RESULT   4u /* HwFindAdapter return code */
#define ANS_HV_KIND_SOC      5u /* stage=matched?, status=ASC base low 32 */
#define ANS_HV_KIND_POLICY   6u /* status = policy byte per domain */
#define ANS_HV_KIND_PREFLGHT 7u /* status = active mask | parent-off mask<<16 */
/*
 * WHO CALLED, AND WHICH REFUSAL.
 *
 * These were added chasing an apparent contradiction -- a boot that seemed to
 * report both an SP_RETURN failure and `stage 15 IdentifyNamespace OK`.  There
 * was no contradiction: the offline decoder had the SP_RETURN_* table off by
 * one.  Per storport.h, NOT_FOUND=0 FOUND=1 ERROR=2 BAD_CONFIG=3, so the
 * status=1 it printed as "SP_RETURN_ERROR" was FOUND all along.  Keep the
 * records anyway -- they are what proved it, and they name the two distinct
 * refusal sites (a NULL uncached extension vs a non-contiguous DMA pool) that
 * the single ANS_HV_KIND_RESULT value cannot tell apart.
 */
#define ANS_HV_KIND_ENTRYPOINT 8u /* stage = enum apple_nvme_entrypoint */
#define ANS_HV_KIND_MEDIA      9u /* stage = block-size log2, status = blocks */
/*
 * DOES A DATA READ ACTUALLY WORK, AND DOES STORPORT EVER ASK?
 *
 * Identify Namespace returning the right geometry proves the admin queue and
 * DMA path work; it does not prove an I/O-queue data read works, and it says
 * nothing about why Setup still shows no disk.  READ_PROBE answers the first
 * by reading LBA 0/1 and publishing what came back.  SCSI traces the first
 * APPLE_NVME_SCSI_TRACE_LIMIT requests through the single completion choke
 * point, which is the only way to see requests refused before the switch --
 * notably SRB_STATUS_NO_HBA while HardwareReady is still FALSE.
 */
#define ANS_HV_KIND_READ_PROBE 10u /* stage = enum apple_nvme_read_probe */
#define ANS_HV_KIND_SCSI       11u /* stage = CDB opcode, status = see below */
#define ANS_HV_KIND_WRITE_PROBE 12u /* stage = enum apple_nvme_write_probe */
#define ANS_HV_KIND_RTKIT       13u /* J873 boot snapshot fields below */

enum apple_nvme_entrypoint {
    AppleNvmeEntryHwFindAdapter = 1,
    AppleNvmeEntryHwInitialize = 2,
    AppleNvmeEntryHwPassiveInitialize = 3,
    AppleNvmeEntryFindAdapterNoUncachedExtension = 4,
    AppleNvmeEntryFindAdapterPoolNotContiguous = 5,
    AppleNvmeEntryFindAdapterFound = 6,
};

enum apple_nvme_read_probe {
    AppleNvmeReadProbeLba0Status = 1,    /* status = ntasi_ans_block_read() */
    AppleNvmeReadProbeLba0Signature = 2, /* status = bytes 510..511 LE */
    AppleNvmeReadProbeLba0Nonzero = 3,   /* status = nonzero bytes in the block */
    AppleNvmeReadProbeLba1Status = 4,
    AppleNvmeReadProbeLba1MagicLo = 5,   /* status = bytes 0..3 LE ("EFI ") */
    AppleNvmeReadProbeLba1MagicHi = 6,   /* status = bytes 4..7 LE ("PART") */
    /*
     * The GPT walk.  Read-only, and the reason it exists is to answer "where
     * could a write test go" with measured numbers instead of an assumption:
     * the only NVMe device on this machine holds the user's macOS install, so
     * any future write needs a range proven to be outside every partition.
     */
    AppleNvmeReadProbeGptFirstUsable = 7,
    AppleNvmeReadProbeGptLastUsable = 8,
    AppleNvmeReadProbeGptEntryLba = 9,
    AppleNvmeReadProbeGptEntryCount = 10,  /* declared entries x size<<16 */
    AppleNvmeReadProbeGptUsedEntries = 11, /* entries with a nonzero type GUID */
    AppleNvmeReadProbeGptMaxEndLba = 12,
    AppleNvmeReadProbeGptTailFree = 13,    /* LastUsable - highest EndingLBA */
};

/*
 * THE BOUNDED WRITE TEST.  Read this before changing anything below it.
 *
 * The target machine has exactly one NVMe device and it holds the user's macOS
 * install, so "prove writes work" has no risk-free form.  What makes this
 * acceptable is that the write target is DERIVED, never chosen:
 *
 *   1. The GPT is read and validated ("EFI PART" at LBA 1).
 *   2. Every partition entry is walked; the highest EndingLBA is recorded.
 *   3. The target sits inside (highest EndingLBA, LastUsableLBA) with a wide
 *      guard band at both ends, so it cannot be in, adjacent to, or one
 *      off-by-one away from any partition.
 *   4. Every one of those conditions is re-checked immediately before the
 *      write; any failure abandons the test rather than falling back.
 *
 * The test then read-saves the block, writes a pattern, reads it back, and
 * RESTORES the original bytes -- even though the region is unallocated, so
 * that a mistaken region calculation still leaves the disk as it was found.
 *
 * Gated behind an explicit build flag that defaults off.  It is intended to be
 * built WITH the SCSI read-only lock still on, so this remains the only code
 * on the machine capable of writing to the disk.
 */
#ifndef NTASI_APPLE_NVME_WRITE_PROBE
#define NTASI_APPLE_NVME_WRITE_PROBE 0
#endif

/* Blocks of clearance kept between any partition edge and the test target. */
#define APPLE_NVME_WRITE_PROBE_GUARD_BLOCKS 65536u /* 256 MiB at 4096 */
/* The test needs a region far larger than the guard bands to run at all. */
#define APPLE_NVME_WRITE_PROBE_MIN_TAIL_BLOCKS (4u * \
    APPLE_NVME_WRITE_PROBE_GUARD_BLOCKS)

enum apple_nvme_write_probe {
    AppleNvmeWriteProbeRefused = 1,    /* status = enum apple_nvme_write_refusal */
    AppleNvmeWriteProbeTargetLba = 2,
    AppleNvmeWriteProbeSaveStatus = 3, /* read of the original contents */
    AppleNvmeWriteProbeWriteStatus = 4,
    AppleNvmeWriteProbeVerifyStatus = 5,
    AppleNvmeWriteProbeVerifyMatch = 6, /* bytes matching the pattern */
    AppleNvmeWriteProbeRestoreStatus = 7,
    AppleNvmeWriteProbeRestoreMatch = 8, /* bytes matching the saved original */
    AppleNvmeWriteProbeFreeRunStart = 9,
    AppleNvmeWriteProbeFreeRunBlocks = 10,
};

enum apple_nvme_write_refusal {
    AppleNvmeWriteRefusalNoGpt = 1,
    AppleNvmeWriteRefusalTailTooSmall = 2,
    AppleNvmeWriteRefusalTargetOutOfRange = 3,
    AppleNvmeWriteRefusalBlockSize = 4,
};

/* GPT header field offsets, UEFI 2.10 table 5.5.  Little-endian on disk. */
#define APPLE_NVME_GPT_FIRST_USABLE_LBA 0x28u
#define APPLE_NVME_GPT_LAST_USABLE_LBA  0x30u
#define APPLE_NVME_GPT_ENTRY_LBA        0x48u
#define APPLE_NVME_GPT_ENTRY_COUNT      0x50u
#define APPLE_NVME_GPT_ENTRY_SIZE       0x54u
/* Entry: type GUID at +0x00 (all-zero means unused), Start +0x20, End +0x28. */
#define APPLE_NVME_GPT_ENTRY_START_LBA  0x20u
#define APPLE_NVME_GPT_ENTRY_END_LBA    0x28u
/* 128 entries x 128 bytes = 16 KiB = 4 blocks at 4096. Bounded, never trusted. */
#define APPLE_NVME_GPT_MAX_ENTRY_BLOCKS 4u

/*
 * Bounded so a device that answers every request cannot flood the UART.  Raised
 * from 24 once 24 proved too few: the scan (REPORT_LUNS/INQUIRY/READ_CAPACITY)
 * filled the whole budget, so whether the storage stack went on to READ the
 * partition table -- the thing that proves a disk object exists -- fell off the
 * end.
 */
#define APPLE_NVME_SCSI_TRACE_LIMIT 96u

#if NTASI_ANS_HV_PROGRESS
/*
 * Leaf SMC: x18/KPCR is neither an operand nor a clobber, so this is callable
 * from any point in start, including before StorPort has a device extension.
 */
static void
AppleNvmeHvProgress(
    _In_ ULONG Kind,
    _In_ ULONG Stage,
    _In_ int Status
    )
{
    ULONGLONG packed = (ANS_HV_TAG << 48) |
                       ((ULONGLONG)(Kind & 0xffu) << 40) |
                       ((ULONGLONG)(Stage & 0xffu) << 32) |
                       (ULONGLONG)(ULONG)Status;
    register ULONGLONG x0 __asm("x0") = ANS_HV_CALL_MAGIC;
    register ULONGLONG x1 __asm("x1") = ANS_HV_CALL_PROGRESS;
    register ULONGLONG x2 __asm("x2") = packed;

    __asm__ __volatile__("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2)
                         :
                         : "memory");
}
#else
#define AppleNvmeHvProgress(_kind, _stage, _status) ((void)0)
#endif

C_ASSERT(sizeof(struct apple_nvme_telemetry_tcb) <= 150);
C_ASSERT(sizeof(struct apple_nvme_telemetry_common) <= 150);
C_ASSERT(sizeof(struct apple_nvme_telemetry_registers) <= 150);
C_ASSERT(sizeof(struct apple_nvme_telemetry_sqe) <= 150);
C_ASSERT(sizeof(struct apple_nvme_telemetry_cqe) <= 150);

enum apple_nvme_start_stage {
    AppleNvmeStartControllerMemory = 1,
    AppleNvmeStartPmgrApcieSt,
    AppleNvmeStartPmgrAns2,
    AppleNvmeStartPmgrApcieStSys,
    AppleNvmeStartPmgrApcieSt1Sys,
    AppleNvmeStartSartInit,
    AppleNvmeStartAscInit,
    AppleNvmeStartAscColdStop,
    AppleNvmeStartPmgrAssert,
    AppleNvmeStartPmgrDeassert,
    AppleNvmeStartRtkitInit,
    AppleNvmeStartRtkitBoot,
    AppleNvmeStartAnsStart,
    AppleNvmeStartBlockInit,
    AppleNvmeStartIdentifyNamespace,
    /*
     * Appended, never inserted: the numeric values above are decoded from
     * telemetry records by ABG diagnostics, so
     * renumbering them would silently misread every previously captured log.
     */
    AppleNvmeStartPmgrValidate,
    AppleNvmeStartPmgrSequence,
    /*
     * The domain read that now precedes every aperture touch.  A failure
     * reported at THIS stage is the good outcome: it means the driver refused
     * to load from an unpowered block instead of taking the synchronous
     * external abort that costs a boot and produces no record at all.
     */
    AppleNvmeStartPmgrPreflight,
};

#define SCSI_ASC_INVALID_COMMAND   0x20u
#define SCSI_ASC_LBA_OUT_OF_RANGE  0x21u
#define SCSI_ASC_INVALID_FIELD     0x24u
#define APPLE_NVME_SENSE_DATA_PROTECT       0x07u
#define APPLE_NVME_ASC_WRITE_PROTECTED      0x27u
#define SCSI_READ_CAPACITY_16_SA   0x10u
#define SCSI_VPD_SUPPORTED_PAGES   0x00u
#define SCSI_VPD_SERIAL_NUMBER     0x80u
#define SCSI_VPD_DEVICE_ID         0x83u
#define SCSI_VPD_BLOCK_CHARACTERISTICS 0xB1u
#define NVME_CDW12_FUA             (1u << 30)

#ifndef NTASI_APPLE_NVME_REQUIRE_READ_ONLY
#define NTASI_APPLE_NVME_REQUIRE_READ_ONLY 0
#endif

#if NTASI_APPLE_NVME_REQUIRE_READ_ONLY == 1
#define APPLE_NVME_BUILD_POLICY "NTASI_APPLE_NVME_READONLY_REQUIRED=1"
#elif NTASI_APPLE_NVME_REQUIRE_READ_ONLY == 0
#define APPLE_NVME_BUILD_POLICY "NTASI_APPLE_NVME_READONLY_REQUIRED=0"
#else
#error NTASI_APPLE_NVME_REQUIRE_READ_ONLY must be 0 or 1
#endif

static BOOLEAN
ArgumentContains(
    _In_opt_z_ PCSTR Arguments,
    _In_z_ PCSTR Token
    )
{
    SIZE_T tokenLength = strlen(Token);
    PCSTR cursor;

    if (Arguments == NULL || tokenLength == 0)
        return FALSE;
    for (cursor = Arguments; *cursor != '\0'; ++cursor) {
        if (strncmp(cursor, Token, tokenLength) == 0)
            return TRUE;
    }
    return FALSE;
}

static enum apple_nvme_profile
ParseProfile(
    _In_opt_z_ PCSTR Arguments
    )
{
    if (ArgumentContains(Arguments, "profile=m5;sptm=1;readonly=1") ||
        ArgumentContains(Arguments, "profile=m5;sptm=1;readonly=0"))
        return AppleNvmeProfileM5Sptm;
    if (ArgumentContains(Arguments, "profile=t8015;sart=0"))
        return AppleNvmeProfileT8015Sart0;
    if (ArgumentContains(Arguments, "profile=modern;sart=2"))
        return AppleNvmeProfileModernSart2;
    if (ArgumentContains(Arguments, "profile=modern;sart=3"))
        return AppleNvmeProfileModernSart3;
    if (ArgumentContains(Arguments, "profile=j873;sart=4;readonly=1"))
        return AppleNvmeProfileJ873Sart4;
    return AppleNvmeProfileInvalid;
}

static BOOLEAN
SelectProfile(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ enum apple_nvme_profile Profile
    )
{
    Adapter->Profile = Profile;
    switch (Profile) {
    case AppleNvmeProfileT8015Sart0:
        Adapter->NvmeHw = &ntasi_ans_hw_t8015;
        Adapter->AscHw = &ntasi_asc_hw_t8015;
        Adapter->SartParams = &ntasi_sart_params_v0;
        return TRUE;
    case AppleNvmeProfileModernSart2:
        Adapter->NvmeHw = &ntasi_ans_hw_t8103;
        Adapter->AscHw = &ntasi_asc_hw_v4;
        Adapter->SartParams = &ntasi_sart_params_v2;
        return TRUE;
    case AppleNvmeProfileModernSart3:
        Adapter->NvmeHw = &ntasi_ans_hw_t8103;
        Adapter->AscHw = &ntasi_asc_hw_v4;
        Adapter->SartParams = &ntasi_sart_params_v3;
        return TRUE;
    case AppleNvmeProfileM5Sptm:
        Adapter->NvmeHw = &ntasi_ans_hw_t8142;
        Adapter->AscHw = &ntasi_asc_hw_v4;
        Adapter->SartParams = &ntasi_sart_params_v4;
        return TRUE;
    case AppleNvmeProfileJ873Sart4:
        /* Same qualified linear queue engine, with J873 aperture routing. */
        Adapter->NvmeHw = &ntasi_ans_hw_t8152;
        Adapter->AscHw = &ntasi_asc_hw_v8;
        Adapter->SartParams = &ntasi_sart_params_v4;
        return TRUE;
    default:
        return FALSE;
    }
}

static PVOID M5PoolAllocate(PAPPLE_NVME_ADAPTER, SIZE_T, ULONG, PULONGLONG);

static PVOID
PoolAllocate(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ SIZE_T Size,
    _In_ ULONG Alignment,
    _Out_ PULONGLONG PhysicalAddress
    )
{
    ULONGLONG currentPhysical;
    ULONGLONG alignedPhysical;
    ULONGLONG adjustment;
    ULONGLONG end;
    PUCHAR address;

    if (Adapter->Profile == AppleNvmeProfileM5Sptm)
        return M5PoolAllocate(Adapter, Size, Alignment, PhysicalAddress);
    if (Size == 0 || Alignment == 0 ||
        (Alignment & (Alignment - 1u)) != 0 || Adapter->Pool.Base == NULL)
        return NULL;
    currentPhysical = Adapter->Pool.PhysicalBase + Adapter->Pool.Offset;
    alignedPhysical = (currentPhysical + Alignment - 1u) &
                      ~((ULONGLONG)Alignment - 1u);
    adjustment = alignedPhysical - currentPhysical;
    end = (ULONGLONG)Adapter->Pool.Offset + adjustment + Size;
    if (end > Adapter->Pool.Size || end > ULONG_MAX)
        return NULL;
    Adapter->Pool.Offset = (ULONG)end;
    address = Adapter->Pool.Base + (ULONG)(alignedPhysical -
                                           Adapter->Pool.PhysicalBase);
    RtlZeroMemory(address, Size);
    *PhysicalAddress = alignedPhysical;
    return address;
}

/*
 * ======================================================================
 * THE ANS-DOMAIN MMIO GATE, ENFORCED AT THE LEAF.
 * ======================================================================
 *
 * On this platform an MMIO access to an unpowered domain is not an error
 * return and not a 0xffffffff read: it is a SYNCHRONOUS EXTERNAL ABORT that
 * ends the boot with no record.  MEASURED 2026-08-01 on `ans-live`: ESR
 * 0x92000010 (EC 0x24 DABORT_LOWER, DFSC 0x10), FAR 0x34bc50010 = the SART
 * aperture base + 0x10, taken on the first SART entry read.  "Probe and see"
 * does not exist here.
 *
 * StartHardware sequences the bring-up before the first aperture access, and
 * that ordering is correct -- but ordering is a property of one function that
 * any future edit can silently reorder, and the defect that cost that boot
 * was exactly an ordering assumption ("the platform contract says ANS is
 * powered") that had stopped being true.  So the rule is moved into the
 * accessors themselves: EVERY read and write of the ASC, mailbox, NVMe and
 * SART apertures asks whether the domains have been PROVEN active by a PMGR
 * readback, and returns without dereferencing anything if they have not.
 *
 * PmgrDomainsActive is set from a measurement, never from a return value:
 *
 *   T8015 / SARTv2  -- TRUE at StartHardware entry.  Those parts carry no ANS
 *                      PMGR domains and have always assumed powered hardware;
 *                      this must not change their behaviour by one load.
 *   SARTv3          -- FALSE at StartHardware entry, and set TRUE only after
 *                      ntasi_ans_pmgr_power_on_sequence() has run AND a second
 *                      PmgrPreflight() has read PS_ACTUAL == ACTIVE from all
 *                      four domain words.
 *
 * Returning 0 rather than aborting is safe AND self-reporting: a SART entry
 * of 0, a CPU_STATUS of 0 or a CAP of 0 all fail their own callers' checks, so
 * the start fails closed at a named stage with pmgr_gate_blocked_mmio saying
 * what really happened.  A zero here can never be confused with a genuine
 * zero read, because a genuine read only happens when the gate is open.
 */
static BOOLEAN
AnsMmioPermitted(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ ULONG Block,
    _In_ ULONG Offset
    )
{
    if (Adapter != NULL && Adapter->PmgrDomainsActive)
        return TRUE;
    if (Adapter == NULL)
        return FALSE;
    if (Adapter->PmgrGateBlockedMmio == 0)
        Adapter->PmgrGateFirstBlocked =
            (Block << 24) | (Offset & 0x00ffffffu);
    Adapter->PmgrGateBlockedMmio++;
    return FALSE;
}

static uint32_t
CpuRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    /* ASCWrap v8 CPU_STATUS has not been qualified; it is diagnostic only. */
    if (adapter->Profile == AppleNvmeProfileJ873Sart4 && Offset == NTASI_ASC_CPU_STATUS)
        return 0;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_ASC, Offset))
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(adapter->CpuBase + Offset));
}

static void
CpuWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_ASC, Offset))
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(adapter->CpuBase + Offset), Value);
}

static uint32_t
MailboxRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_MAILBOX, Offset))
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(adapter->MailboxBase + Offset));
}

static uint64_t
MailboxRead64(void *Opaque, uint32_t Offset)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_MAILBOX, Offset))
        return 0;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(adapter->MailboxBase + Offset));
}

static void
MailboxWrite64(void *Opaque, uint32_t Offset, uint64_t Value)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_MAILBOX, Offset))
        return;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(adapter->MailboxBase + Offset),
                           Value);
}

/*
 * WHICH APERTURE DOES AN "NVMe" OFFSET BELONG TO?
 *
 * Up to T8132 there is one answer, because the standard NVMe register file
 * and Apple's ANS registers share the ANS aperture.  T8142 splits them: the
 * standard file (CAP/CC/CSTS/AQA/ASQ/ACQ and the four doorbells, everything
 * at or below +0x100c) plus the secure I/O queue window +0x1200..+0x1214
 * moved to a separate BAR marked by the zero-length ADT property
 * `nvme-secure-bar` (/arm-io/ans reg[9]).  BOOT_STATUS +0x1300 and the NVMMU
 * block at +0x28xxx stayed behind in the ANS aperture.
 *
 * Keeping the split here rather than in the shared core is deliberate and
 * follows Mu's AppleNANDStorageDxe, which routes in exactly this shape: the
 * core stays a single flat offset space and the accessor knows the machine.
 * NvmeCtrlBase aliases NvmeBase on every pre-T8142 part, so this is a no-op
 * there.
 */
static void
MailboxReadPair(void *Opaque, uint32_t Offset, uint64_t *Lo, uint64_t *Hi)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    uint64_t lo, hi;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_MAILBOX, Offset)) {
        *Lo = *Hi = 0;
        return;
    }
    __asm__ volatile("ldp %0, %1, [%2]" : "=&r"(lo), "=&r"(hi)
                     : "r"(adapter->MailboxBase + Offset) : "memory");
    *Lo = lo;
    *Hi = hi;
}

static void
MailboxWritePair(void *Opaque, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_MAILBOX, Offset))
        return;
    __asm__ volatile("stp %0, %1, [%2]" :: "r"(Lo), "r"(Hi),
                     "r"(adapter->MailboxBase + Offset) : "memory");
}

static PUCHAR
NvmeApertureFor(PAPPLE_NVME_ADAPTER Adapter, uint32_t Offset)
{
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4) {
        BOOLEAN queue = (Offset >= NTASI_ANS_REG_AQA && Offset < 0x38) ||
                        (Offset >= 0x1200 && Offset < 0x1214);
        return Adapter->NvmeBase + (queue ? 0x4000 : 0);
    }
    BOOLEAN standard = Offset <= NTASI_ANS_REG_DB_IOCQ;

    if (!standard && Adapter->NvmeHw != NULL &&
        Adapter->NvmeHw->secure_io_queue_registers)
        standard = Offset >= NTASI_ANS_REG_T8142_IOSQ_ADDR &&
                   Offset <= NTASI_ANS_REG_T8142_IOQA + sizeof(uint32_t);
    if (standard && Adapter->NvmeCtrlBase != NULL)
        return Adapter->NvmeCtrlBase;
    return Adapter->NvmeBase;
}

static uint32_t
NvmeRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_NVME, Offset))
        return 0;
    return READ_REGISTER_ULONG(
        (volatile ULONG *)(NvmeApertureFor(adapter, Offset) + Offset));
}

static void
NvmeWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_NVME, Offset))
        return;
    WRITE_REGISTER_ULONG(
        (volatile ULONG *)(NvmeApertureFor(adapter, Offset) + Offset), Value);
}

static uint32_t
SartRead32(void *Opaque, uint32_t Offset)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_SART, Offset))
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(adapter->SartBase + Offset));
}

static void
SartWrite32(void *Opaque, uint32_t Offset, uint32_t Value)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (!AnsMmioPermitted(adapter, APPLE_NVME_MMIO_BLOCK_SART, Offset))
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(adapter->SartBase + Offset), Value);
}

/*
 * THE PMGR PRE-FLIGHT -- "is this domain powered?", answered without faulting.
 *
 * MEASURED 2026-08-01 on the `ans-live` Mu profile (NTASI_ENABLE_ANS = FALSE,
 * NTASI_ANS_PUBLISH_ACPI = TRUE): with AppleNANDStorageDxe never running,
 * nothing brought the ANS power domains up, and this driver's first SART read
 * took a synchronous external abort -- ESR 0x92000010 (EC 0x24 DABORT_LOWER,
 * DFSC 0x10 external abort), FAR 0x34bc50010, i.e. the SART aperture base plus
 * 0x10.  That cost a boot and produced no record at all.
 *
 * It was invisible until then because every previous profile coupled ANS ACPI
 * publication to Mu's ANS DXE, and that DXE was POWERING the domains as well as
 * quiescing the coprocessor.  The comment this driver carried -- "iBoot leaves
 * all four domains ACTIVE and m1n1 preserves that" -- described Mu's effect,
 * not iBoot's, and the gate opened on it.
 *
 * A PMGR word read cannot fault: pmgr_east is always on, which is why the
 * domain words are readable at a point where SART/ASC/NVMe are not.  So the
 * question is answerable safely, and there is no excuse for asking it the
 * expensive way.  Reads only; nothing here writes.
 */
static ULONG
PmgrPreflight(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _Out_writes_(APPLE_NVME_PMGR_DOMAIN_COUNT) ULONG *Words,
    _Out_opt_ ULONG *ParentOffMask
    )
{
    ULONG activeMask = 0;
    ULONG parentOff = 0;
    ULONG index;

    for (index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index) {
        ULONG word = 0;

        if (Adapter->PmgrPowerBase[index] != NULL)
            word = READ_REGISTER_ULONG(
                (volatile ULONG *)Adapter->PmgrPowerBase[index]);
        Words[index] = word;
        /* Linux's apple_pmgr_ps_is_active(), not a bare PS_ACTUAL compare --
         * see ntasi_ans_pmgr_domain_is_active() for why an auto-PM domain
         * reads PS_ACTUAL=0 and is still alive. */
        if (ntasi_ans_pmgr_domain_is_active((uint32_t)word))
            activeMask |= 1u << index;
        if ((word & NTASI_ANS_PMGR_PARENT_OFF) != 0)
            parentOff |= 1u << index;
    }
    if (ParentOffMask != NULL)
        *ParentOffMask = parentOff;
    return activeMask;
}

/*
 * THE TEN-REGISTER ANS-BLOCK PROBE.
 *
 * Read-only, and every read is on an aperture the caller has already proven
 * readable: it is only ever invoked from StartHardware after
 * ntasi_asc_init_variant() succeeded, which is downstream of both PMGR gates.
 * The NVMe half additionally repeats the length gate the entry sample uses, so
 * a short _CRS range yields zeros rather than a read past the mapping.
 *
 * See struct apple_nvme_ans_probe in AppleNvme.h for why ten registers rather
 * than one: BOOT_STATUS alone cannot say whether the ps_ans2 reset reached the
 * hardware, and that is the entire open question.
 */
static void
SampleAnsProbe(
    _In_ PAPPLE_NVME_ADAPTER Adapter,
    _Out_ struct apple_nvme_ans_probe *Probe
    )
{
    RtlZeroMemory(Probe, sizeof(*Probe));
    if (Adapter->CpuBase == NULL || Adapter->AscHw == NULL)
        return;
    Probe->AscCpuControl = CpuRead32(Adapter, NTASI_ASC_CPU_CONTROL);
    Probe->AscCpuStatus = CpuRead32(Adapter, NTASI_ASC_CPU_STATUS);
    if (Adapter->MailboxBase != NULL) {
        Probe->AscA2iControl =
            MailboxRead32(Adapter, Adapter->AscHw->a2i_control);
        Probe->AscI2aControl =
            MailboxRead32(Adapter, Adapter->AscHw->i2a_control);
    }
    if (Adapter->NvmeBase == NULL ||
        Adapter->NvmeLength < APPLE_NVME_NVME_REQUIRED)
        return;
    Probe->NvmeBootStatus = NvmeRead32(Adapter, NTASI_ANS_REG_BOOT_STATUS);
    Probe->NvmeCc = NvmeRead32(Adapter, NTASI_ANS_REG_CC);
    Probe->NvmeCsts = NvmeRead32(Adapter, NTASI_ANS_REG_CSTS);
    /*
     * THE NEXT THREE ARE NOT UNCONDITIONAL, AND A "HARMLESS DIAGNOSTIC READ"
     * IS EXACTLY HOW THAT WAS MISSED.
     *
     * T8142 deleted all three.  Reading them on J813 produced
     * "ESR 0x92000410 EC=0x24 DABORT_LOWER, FAR 0x485cc1210" and an SError,
     * and killed the boot -- from this function, on a read (ESR WnR=0), with
     * BOOT_STATUS above having answered normally a few instructions earlier.
     * A probe must never be able to do that: sample what the generation has.
     */
    if (Adapter->NvmeHw == NULL)
        return;
    if (Adapter->NvmeHw->linear_sq_ctrl_present)
        Probe->NvmeLinearSqCtrl =
            NvmeRead32(Adapter, NTASI_ANS_REG_LINEAR_SQ_CTRL);
    if (Adapter->NvmeHw->prp_null_check_ctrl_present)
        Probe->NvmeUnknownCtrl =
            NvmeRead32(Adapter, NTASI_ANS_REG_UNKNOWN_CTRL);
    if (Adapter->NvmeHw->max_pend_cmds_ctrl_present)
        Probe->NvmeMaxPendCmds =
            NvmeRead32(Adapter, NTASI_ANS_REG_MAX_PEND_CMDS);
}

/*
 * One bit per register that CHANGED between the two samples.
 *
 * The bit order is the declaration order of struct apple_nvme_ans_probe and is
 * frozen by the APPLE_NVME_ANS_PROBE_* constants, because an offline decoder
 * names the bits.
 */
static ULONG
AnsProbeEffectMask(
    _In_ const struct apple_nvme_ans_probe *Before,
    _In_ const struct apple_nvme_ans_probe *After
    )
{
    ULONG mask = 0;

    if (Before->AscCpuControl != After->AscCpuControl)
        mask |= APPLE_NVME_ANS_PROBE_ASC_CPU_CONTROL;
    if (Before->AscCpuStatus != After->AscCpuStatus)
        mask |= APPLE_NVME_ANS_PROBE_ASC_CPU_STATUS;
    if (Before->AscA2iControl != After->AscA2iControl)
        mask |= APPLE_NVME_ANS_PROBE_ASC_A2I_CONTROL;
    if (Before->AscI2aControl != After->AscI2aControl)
        mask |= APPLE_NVME_ANS_PROBE_ASC_I2A_CONTROL;
    if (Before->NvmeBootStatus != After->NvmeBootStatus)
        mask |= APPLE_NVME_ANS_PROBE_NVME_BOOT_STATUS;
    if (Before->NvmeCc != After->NvmeCc)
        mask |= APPLE_NVME_ANS_PROBE_NVME_CC;
    if (Before->NvmeCsts != After->NvmeCsts)
        mask |= APPLE_NVME_ANS_PROBE_NVME_CSTS;
    if (Before->NvmeLinearSqCtrl != After->NvmeLinearSqCtrl)
        mask |= APPLE_NVME_ANS_PROBE_NVME_LINEAR_SQ;
    if (Before->NvmeUnknownCtrl != After->NvmeUnknownCtrl)
        mask |= APPLE_NVME_ANS_PROBE_NVME_UNKNOWN_CTRL;
    if (Before->NvmeMaxPendCmds != After->NvmeMaxPendCmds)
        mask |= APPLE_NVME_ANS_PROBE_NVME_MAX_PEND;
    return mask;
}

struct apple_nvme_pmgr_context {
    PAPPLE_NVME_ADAPTER Adapter;
    enum ntasi_ans_pmgr_domain_id Domain;
};

/*
 * The single predicate that says whether a PMGR power-state WORD may be
 * touched.  It is deliberately not the same question as PmgrDomainsActive:
 *
 *   PmgrDomainsActive     -> the ANS DEVICE apertures (ASC/mailbox/SART/NVMe)
 *                            may be read, because the domains are powered.
 *   PmgrLayoutValidated   -> the four PMGR words were mapped from _CRS AND
 *                            proven to be the T602x pmgr_east ANS domain
 *                            words, so those words may be read/written.
 *
 * The telemetry path in LogStartFailureTelemetry() has always used this exact
 * shape (`PmgrLayoutValidated && PmgrPowerBase[i] != NULL`); the reset path
 * did not, and that is what bugchecked the machine -- see PmgrResetRead32.
 */
static BOOLEAN
PmgrResetWordUsable(
    _In_opt_ const APPLE_NVME_ADAPTER *Adapter,
    _In_ ULONG Domain
    )
{
    return (BOOLEAN)(Adapter != NULL &&
                     Domain < APPLE_NVME_PMGR_DOMAIN_COUNT &&
                     Adapter->PmgrLayoutValidated &&
                     Adapter->PmgrPowerBase[Domain] != NULL);
}

static BOOLEAN
PmgrContextUsable(
    _In_opt_ const struct apple_nvme_pmgr_context *Context
    )
{
    return (BOOLEAN)(Context != NULL &&
                     PmgrResetWordUsable(Context->Adapter,
                                         (ULONG)Context->Domain));
}

static uint32_t
PmgrResetRead32(void *Opaque)
{
    struct apple_nvme_pmgr_context *context = Opaque;
    ULONG value;

    /*
     * FAIL CLOSED AT THE LEAF, not only at the call site.
     *
     * MEASURED 2026-07-31: this load bugchecked the machine.  0x7E
     * SYSTEM_THREAD_EXCEPTION_NOT_HANDLED, arg1 0xC0000005
     * STATUS_ACCESS_VIOLATION, faulting PC AppleNvme+0x4244 -- which
     * disassembles to exactly the `dsb sy` + `ldr w8, [x8]` pair that
     * READ_REGISTER_ULONG expands to here, with x8 == NULL.  StartHardware ran
     * the ANS2 reset gated only on the profile, and on firmware that publishes
     * the four ANS PMGR words as _DSD instead of _CRS this driver never mapped
     * PmgrPowerBase[ANS2], so the base was still the zero left by
     * RtlZeroMemory(adapter) in HwFindAdapter.
     *
     * READ_REGISTER_ULONG(NULL) is not a survivable no-op: it is a kernel-mode
     * page fault in Storport's passive-init worker, i.e. an instant bugcheck
     * on a machine whose boot disk is elsewhere and which had nothing to gain.
     * Returning 0 instead is safe AND self-reporting: the core's first test in
     * the reset path is ACTUAL == ACTIVE, and 0 fails it, so an unguarded
     * caller gets NTASI_ANS_PMGR_RESET_ERR_NOT_ACTIVE and a named stage in
     * telemetry rather than a crash.
     */
    if (!PmgrContextUsable(context))
        return 0;
    value = READ_REGISTER_ULONG((volatile ULONG *)
        context->Adapter->PmgrPowerBase[context->Domain]);

    context->Adapter->PmgrTelemetryLastRead = value;
    context->Adapter->PmgrTelemetryReads++;
    return value;
}

static void
PmgrResetWrite32(void *Opaque, uint32_t Value)
{
    struct apple_nvme_pmgr_context *context = Opaque;

    /* Same gate as the read, and for the same reason. */
    if (!PmgrContextUsable(context))
        return;
    /*
     * ONLY ANS2 IS EVER WRITTEN, and this is where that becomes structural.
     *
     * The derived path resolves all four pmgr_east ANS domain words from one
     * mapped page so the other three can be READ as evidence -- a domain that
     * will not leave its current state often has an un-powered parent, and
     * that is only answerable with data.  Reading them is free; writing one
     * would be power-managing a domain this driver has no business touching,
     * and the neighbouring block is where a wrong PMGR address once pointed at
     * DCS_09/DCS_10, the always-on DRAM controllers.
     *
     * The four-domain power-on sequence is already unreachable on this path
     * (it is gated on PmgrResourcesPresent, which is FALSE whenever anything
     * was derived).  This makes it unrepresentable rather than merely unused.
     */
    if (!context->Adapter->PmgrAllDomainsValidated &&
        context->Domain != NTASI_ANS_PMGR_DOMAIN_ANS2) {
        ANS_LOG("REFUSED a PMGR write to domain %lu: the four ANS domain words "
                "have not been through ntasi_ans_pmgr_validate_layout(), so "
                "only ANS2 -- whose address this driver computed itself -- may "
                "be written\n",
                (ULONG)context->Domain);
        return;
    }
    context->Adapter->PmgrTelemetryLastWrite = Value;
    context->Adapter->PmgrTelemetryWrites++;
    WRITE_REGISTER_ULONG((volatile ULONG *)
        context->Adapter->PmgrPowerBase[context->Domain], Value);
}

/*
 * THE RELEASE GATE -- ntasi_rtkit_runtime_ops::ready_to_release.
 *
 * Called at the instruction boundary immediately before the run bit is
 * written, and nowhere else.  ROOT CAUSE, from the 2026-08-01 v6 record: the
 * ps_ans2 word read PS_ACTUAL ACTIVE at the end of the reset deassert, 0x3 at
 * the instant of release, and ACTIVE again in the later four-domain sweep --
 * the same register at three different times.  The domain reaches ACTIVE on
 * its own schedule, and the core was being released mid-transition, which is
 * why it accepted the run bit and never executed.
 *
 * m1n1 and Linux need no such wait because on their paths the domain settled
 * long before the release; ours is coming out of a reset this driver just
 * performed.  The poll matches what both use to observe a power-state change
 * at all: m1n1's pmgr_set_mode polls FIELD_PREP(PMGR_PS_ACTUAL, target)
 * (src/pmgr.c) and Linux's apple_pmgr_ps_set does
 * regmap_read_poll_timeout_atomic on APPLE_PMGR_PS_ACTUAL
 * (pmdomain/apple/pmgr-pwrstate.c).
 *
 * FAILS OPEN, DELIBERATELY.  Profiles with no usable ps_ans2 word (T8015,
 * SARTv2, and any firmware where the derivation was refused) must behave
 * exactly as before rather than lose the controller to a check they cannot
 * perform.  Only a domain we can actually read is allowed to block a release.
 */
static int
AnsReadyToRelease(void *Opaque)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    ULONG poll;

    adapter->AscReleaseFlags |= APPLE_NVME_RELEASE_FLAG_GATE_RAN;
    if (!PmgrResetWordUsable(adapter, NTASI_ANS_PMGR_DOMAIN_ANS2)) {
        adapter->Ans2ReleaseGateStatus = NTASI_ANS_PMGR_POWER_OK;
        return 0;
    }
    /*
     * THE POINTER, PUBLISHED.  Two readers of "the same" register disagreed by
     * 0x0F00003F vs 0x0F0000FF inside one start, and no amount of source
     * reading can say whether that was the address, the timing or the
     * extraction.  Each reader now records the VA it dereferenced.
     */
    adapter->Ans2GateVa =
        (ULONGLONG)(ULONG_PTR)adapter->PmgrPowerBase[NTASI_ANS_PMGR_DOMAIN_ANS2];
    for (poll = 0; poll <= APPLE_NVME_PMGR_SETTLE_POLLS; ++poll) {
        ULONG word = READ_REGISTER_ULONG(
            (volatile ULONG *)
            adapter->PmgrPowerBase[NTASI_ANS_PMGR_DOMAIN_ANS2]);
        ULONG actual = (word & NTASI_ANS_PMGR_ACTUAL_MASK) >> 4;
        ULONG target = word & NTASI_ANS_PMGR_TARGET_MASK;

        adapter->Ans2WordAtBoot = word;
        if (poll == 0) {
            /*
             * ONE READ, BOTH FIELDS, SAME ITERATION.
             *
             * These used to be written at different times -- the word only at
             * poll 0, the extraction on every poll (last write wins) -- so a
             * gate that polled published a word and a decode from different
             * reads.  Worse, on the 2026-08-01 hardware runs the stored word
             * came back 0x0F00003F (PS_ACTUAL 3) while the extraction from the
             * same read was 0xF/0xF, and four rounds of investigation went
             * into a domain state no gate had ever observed.
             *
             * The pair is now written together from one read, and the flag
             * below asserts they agree.  A record whose word and decode
             * disagree is a record whose word must not be believed, and the
             * decoder is told so rather than left to infer it.
             */
            adapter->Ans2WordAtGateEntry = word;
            adapter->Ans2GateExtracted = (actual << 8) | target;
            if (((word & NTASI_ANS_PMGR_ACTUAL_MASK) >> 4) == actual &&
                (word & NTASI_ANS_PMGR_TARGET_MASK) == target)
                adapter->AscReleaseFlags |=
                    APPLE_NVME_RELEASE_FLAG_WORD_SELF_CONSISTENT;
        }
        if (actual == target) {
            adapter->Ans2ReleaseGatePolls = poll;
            adapter->Ans2ReleaseGateStatus = NTASI_ANS_PMGR_POWER_OK;
            if (poll != 0)
                adapter->AscReleaseFlags |=
                    APPLE_NVME_RELEASE_FLAG_GATE_WAITED;
            return 0;
        }
        adapter->Ans2ReleaseGatePolls = poll + 1u;
        StorPortStallExecution(1);
    }
    /*
     * Refuse rather than release blind.  A core started into an unsettled
     * domain is the failure this gate exists to prevent, and reporting it as
     * NOT_READY at a named step beats another silent wait-HELLO timeout.
     */
    adapter->AscReleaseFlags |= APPLE_NVME_RELEASE_FLAG_GATE_WAITED |
                                APPLE_NVME_RELEASE_FLAG_GATE_TIMED_OUT;
    adapter->Ans2ReleaseGateStatus = NTASI_ANS_PMGR_POWER_ERR_TIMEOUT;
    ANS_LOG("RELEASE REFUSED: ps_ans2 never reached PS_ACTUAL == PS_TARGET in "
            "%lu polls (entry=%08lx last=%08lx); the core is NOT being started "
            "into an unsettled power domain\n",
            adapter->Ans2ReleaseGatePolls, adapter->Ans2WordAtGateEntry,
            adapter->Ans2WordAtBoot);
    return -1;
}

/*
 * THE SAMPLE AFTER THE RELEASE -- ntasi_rtkit_runtime_ops::after_release.
 *
 * ready_to_release() proves ps_ans2 was settled BEFORE the CPU_CONTROL write.
 * Only a sample taken AFTER it can say whether the write itself perturbed the
 * domain, and those are different questions that one sample cannot answer.
 *
 * It also supersedes pmgr_ans2_word_at_boot, which has now reported
 * PS_ACTUAL 3 on three consecutive hardware runs while the gate's own
 * extraction from the same read at the same VA said 0xF/0xF.  This field is
 * built so that cannot recur: one read, its VA, its raw word and its extracted
 * fields all published together, with a flag asserting they came from that one
 * read.  Diagnostic only -- it returns void and cannot fail the boot.
 */
static void
AnsAfterRelease(void *Opaque)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    ULONG word;
    ULONG actual;
    ULONG target;

    if (!PmgrResetWordUsable(adapter, NTASI_ANS_PMGR_DOMAIN_ANS2))
        return;
    adapter->Ans2AfterReleaseVa =
        (ULONGLONG)(ULONG_PTR)adapter->PmgrPowerBase[NTASI_ANS_PMGR_DOMAIN_ANS2];
    /* ONE read. The word and the extraction below must both come from it. */
    word = READ_REGISTER_ULONG(
        (volatile ULONG *)adapter->PmgrPowerBase[NTASI_ANS_PMGR_DOMAIN_ANS2]);
    actual = (word & NTASI_ANS_PMGR_ACTUAL_MASK) >> 4;
    target = word & NTASI_ANS_PMGR_TARGET_MASK;
    adapter->Ans2AfterReleaseWord = word;
    adapter->Ans2AfterReleaseExtracted = (actual << 8) | target;
    adapter->AscReleaseFlags |= APPLE_NVME_RELEASE_FLAG_AFTER_RELEASE_SAMPLED;
}

static void
BeginPmgrTelemetry(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ ULONG Domain
    )
{
    Adapter->PmgrTelemetryDomain = (ULONG)Domain;
    Adapter->PmgrTelemetryLastRead = 0;
    Adapter->PmgrTelemetryLastWrite = 0;
    Adapter->PmgrTelemetryReads = 0;
    Adapter->PmgrTelemetryWrites = 0;
}

static void
PmgrResetStallUs(void *Opaque, uint32_t Usec)
{
    UNREFERENCED_PARAMETER(Opaque);
    StorPortStallExecution(Usec);
}

/*
 * The ps_ans2 reset, with its outcome recorded rather than only returned.
 *
 * Both halves exist as named wrappers for one reason: the reset is the step
 * Linux performs on EVERY cold ANS start (apple.c:1103-1113) and that this
 * driver could not perform at all on firmware that publishes the PMGR words as
 * _DSD.  "Was it attempted, and did it converge" therefore has to be readable
 * from the record without a debugger -- pmgr_ans2_reset_status plus the word
 * before and after are what say so.
 */
static int
Ans2ResetAssert(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ const struct ntasi_ans_pmgr_reset_ops *Ops,
    _Inout_ struct apple_nvme_pmgr_context *Context
    )
{
    int status;

    BeginPmgrTelemetry(Adapter, NTASI_ANS_PMGR_DOMAIN_ANS2);
    Adapter->Ans2WordBefore = PmgrResetRead32(Context);
    Adapter->Ans2ResetPerformed = TRUE;
    status = ntasi_ans_pmgr_reset_assert(Ops, Context, APPLE_NVME_POLL_LIMIT);
    Adapter->Ans2ResetStatus = status;
    ANS_LOG("ANS2 reset assert: word-before=%08lx status=%d (%s)\n",
            Adapter->Ans2WordBefore, status,
            status == NTASI_ANS_PMGR_RESET_OK ? "asserted" :
                (status == NTASI_ANS_PMGR_RESET_ERR_NOT_ACTIVE ?
                     "domain not ACTIVE -- m1n1 src/pmgr.c:283 refuses the "
                     "same way" : "did not converge"));
    return status;
}

static int
Ans2ResetDeassert(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ const struct ntasi_ans_pmgr_reset_ops *Ops,
    _Inout_ struct apple_nvme_pmgr_context *Context
    )
{
    ULONG poll;
    int status;

    BeginPmgrTelemetry(Adapter, NTASI_ANS_PMGR_DOMAIN_ANS2);
    status = ntasi_ans_pmgr_reset_deassert(Ops, Context, APPLE_NVME_POLL_LIMIT);
    Adapter->Ans2ResetStatus = status;
    Adapter->Ans2WordAfter = PmgrResetRead32(Context);

    /*
     * SETTLE: poll PS_ACTUAL until it reaches PS_TARGET.
     *
     * ntasi_ans_pmgr_reset_deassert() already waits for PS_ACTUAL == ACTIVE
     * (its final ntasi_ans_pmgr_wait has NTASI_ANS_PMGR_ACTUAL_MASK in the
     * mask and ACTUAL_ACTIVE in the expected value), so on a healthy domain
     * this loop exits on its first read with zero polls consumed.  It exists
     * because "already settled" and "settled after N microseconds" and "never
     * settled" have to be three different readings rather than one silent
     * success -- and because the hardware run reported a CONVERGED reset next
     * to a word whose PS_ACTUAL was 0x3, which the deassert could not have
     * accepted.  Publishing the poll count and the final word is how the next
     * boot says which of those two facts was the misreading.
     *
     * Both references bound this the same way and neither treats a non-ACTIVE
     * PS_ACTUAL as terminal-but-fine: m1n1's pmgr_set_mode polls
     * FIELD_PREP(PMGR_PS_ACTUAL, target) with a 100 us budget (src/pmgr.c) and
     * Linux's apple_pmgr_ps_set does regmap_read_poll_timeout_atomic on
     * APPLE_PMGR_PS_ACTUAL (pmdomain/apple/pmgr-pwrstate.c).  0x3 is not a
     * defined state in either -- they define PWRGATE 0x0, CLKGATE 0x4,
     * ACTIVE 0xf and nothing between.
     */
    Adapter->Ans2SettlePolls = 0;
    Adapter->Ans2SettleStatus = NTASI_ANS_PMGR_RESET_OK;
    for (poll = 0; poll <= APPLE_NVME_PMGR_SETTLE_POLLS; ++poll) {
        uint32_t word = PmgrResetRead32(Context);

        /*
         * A settle that reports 0 polls is CORRECT when PS_ACTUAL already
         * equals PS_TARGET on the first read -- and identical to one that was
         * never reached.  This bit is the difference.
         */
        Adapter->AscReleaseFlags |= APPLE_NVME_RELEASE_FLAG_SETTLE_RAN;
        Adapter->Ans2WordSettled = word;
        if (((word & NTASI_ANS_PMGR_ACTUAL_MASK) >> 4) ==
            (word & NTASI_ANS_PMGR_TARGET_MASK))
            break;
        Adapter->Ans2SettlePolls = poll + 1u;
        if (poll == APPLE_NVME_PMGR_SETTLE_POLLS) {
            Adapter->Ans2SettleStatus = NTASI_ANS_PMGR_POWER_ERR_TIMEOUT;
            break;
        }
        StorPortStallExecution(1);
    }
    ANS_LOG("ANS2 reset deassert: status=%d word-after=%08lx settled=%08lx "
            "(ACTUAL=%lx TARGET=%lx) polls=%lu settle-status=%d (%s)\n",
            status, Adapter->Ans2WordAfter, Adapter->Ans2WordSettled,
            (Adapter->Ans2WordSettled & NTASI_ANS_PMGR_ACTUAL_MASK) >> 4,
            Adapter->Ans2WordSettled & NTASI_ANS_PMGR_TARGET_MASK,
            Adapter->Ans2SettlePolls, Adapter->Ans2SettleStatus,
            status == NTASI_ANS_PMGR_RESET_OK ?
                (Adapter->Ans2SettleStatus == NTASI_ANS_PMGR_RESET_OK ?
                     "block released from reset, re-enabled, and settled" :
                     "released but PS_ACTUAL NEVER REACHED PS_TARGET") :
                "did not converge");
    return status;
}

/*
 * Sequence plumbing.  `Context` is the caller's
 * struct apple_nvme_pmgr_context[APPLE_NVME_PMGR_DOMAIN_COUNT], indexed by
 * domain id, so the core walks ntasi_ans_pmgr_power_sequence[] and resolves
 * each step back to the right mapped aperture without duplicating the order.
 */
static void *
PmgrSequenceDomain(void *Context, enum ntasi_ans_pmgr_domain_id Domain)
{
    struct apple_nvme_pmgr_context *contexts = Context;

    if (Domain >= NTASI_ANS_PMGR_DOMAIN_COUNT)
        return NULL;
    if (!PmgrContextUsable(&contexts[Domain]))
        return NULL;
    return &contexts[Domain];
}

static void
PmgrSequenceBegin(void *Context,
                  const struct ntasi_ans_pmgr_domain_step *Step)
{
    struct apple_nvme_pmgr_context *contexts = Context;

    BeginPmgrTelemetry(contexts[Step->domain].Adapter, Step->domain);
}

static void
PmgrSequenceDone(void *Context,
                 const struct ntasi_ans_pmgr_domain_step *Step,
                 int Status)
{
    UNREFERENCED_PARAMETER(Context);
    /*
     * ALREADY_ACTIVE is the expected result on J414s and is reported
     * distinctly from a state change, so a silent no-op can never be
     * mistaken for "we brought the domain up".
     */
    ANS_LOG("PMGR domain=%s resource=%u status=%d (%s)\n",
            Step->adt_name, Step->resource_index, Status,
            Status == NTASI_ANS_PMGR_POWER_OK_ALREADY_ACTIVE ?
                "already-active, no write issued" :
                (Status == NTASI_ANS_PMGR_POWER_OK ? "powered on" :
                 (Status == NTASI_ANS_PMGR_POWER_OK_SKIPPED ?
                    "skipped -- absent or advisory on this SoC, not touched" :
                    "FAILED")));
}

/*
 * Name the RTKit/ASC status codes inline.  These are the ones that decide
 * whether an ANS bring-up failure is a firmware handoff problem or a driver
 * problem, and on this platform the log line is the only artifact we get.
 * NTASI_RTKIT_RUNTIME_ERR_BUFFER (-25) in particular is the exact code Mu
 * reported as "RTKit handoff failed: -25" from the same shared core.
 */
static PCSTR
RtkitStatusName(int Status)
{
    switch (Status) {
    case NTASI_RTKIT_RUNTIME_OK:            return "OK";
    case NTASI_RTKIT_RUNTIME_NO_MESSAGE:    return "NO_MESSAGE";
    case NTASI_RTKIT_RUNTIME_APP_MESSAGE:   return "APP_MESSAGE";
    case NTASI_RTKIT_RUNTIME_ERR_ARGUMENT:  return "ERR_ARGUMENT";
    case NTASI_RTKIT_RUNTIME_ERR_TRANSPORT: return "ERR_TRANSPORT";
    case NTASI_RTKIT_RUNTIME_ERR_TIMEOUT:   return "ERR_TIMEOUT";
    case NTASI_RTKIT_RUNTIME_ERR_PROTOCOL:  return "ERR_PROTOCOL";
    case NTASI_RTKIT_RUNTIME_ERR_VERSION:   return "ERR_VERSION";
    case NTASI_RTKIT_RUNTIME_ERR_BUFFER:
        return "ERR_BUFFER (same code as Mu's 'RTKit handoff failed: -25')";
    case NTASI_RTKIT_RUNTIME_ERR_CRASHED:   return "ERR_CRASHED";
    case NTASI_RTKIT_RUNTIME_ERR_NOT_READY:
        return "ERR_NOT_READY (the release gate refused: ps_ans2 never "
               "settled, so the core was never started)";
    default:                                return "n/a";
    }
}

/*
 * The three -22 sites, by name.
 *
 * ntasi_rtkit_runtime_boot() returns NTASI_RTKIT_RUNTIME_ERR_TIMEOUT from the
 * HELLO wait, the endpoint-map wait and the IOP power-state wait, and all
 * three leave iop_power/ap_power at the POWER_OFF it assigned on entry -- so
 * the status alone cannot tell a coprocessor that never spoke from one that
 * completed the whole handshake and then refused to power on.
 */
static PCSTR
RtkitBootStepName(uint32_t Step)
{
    switch (Step) {
    case NTASI_RTKIT_BOOT_STEP_IDLE:            return "idle";
    case NTASI_RTKIT_BOOT_STEP_CPU_START:       return "cpu-start";
    case NTASI_RTKIT_BOOT_STEP_SEND_INIT:       return "send-iop-power-init";
    case NTASI_RTKIT_BOOT_STEP_WAIT_HELLO:      return "wait-HELLO";
    case NTASI_RTKIT_BOOT_STEP_SEND_HELLO_ACK:  return "send-HELLO-ack";
    case NTASI_RTKIT_BOOT_STEP_WAIT_EPMAP:      return "wait-EPMAP";
    case NTASI_RTKIT_BOOT_STEP_REPLY_EPMAP:     return "reply-EPMAP";
    case NTASI_RTKIT_BOOT_STEP_START_ENDPOINTS: return "start-endpoints";
    case NTASI_RTKIT_BOOT_STEP_WAIT_IOP_POWER:  return "wait-iop-power-ON";
    case NTASI_RTKIT_BOOT_STEP_SEND_AP_POWER:   return "send-ap-power-ON";
    case NTASI_RTKIT_BOOT_STEP_DONE:            return "done";
    case NTASI_RTKIT_BOOT_STEP_SLEEP:           return "sleep";
    case NTASI_RTKIT_BOOT_STEP_WAIT_AP_POWER:   return "wait-ap-power-ON";
    case NTASI_RTKIT_BOOT_STEP_DRAIN:           return "drain-stale-mailbox";
    default:                                    return "unknown";
    }
}

/*
 * The four gates that can refuse the ps_ans2 derivation, by name.
 *
 * The v3 build shipped the derivation and the machine reported
 * pmgr_ans2_reset_status = -1000 ("never attempted") with no way to tell a
 * profile mismatch from a SoC-fingerprint mismatch from a mapping refusal --
 * three conditions whose fixes have nothing in common.
 */
static PCSTR
Ans2DeriveStatusName(ULONG Status)
{
    switch (Status) {
    case AppleNvmeAns2DeriveNotEvaluated:
        return "not-evaluated (an earlier _CRS rejection returned first)";
    case AppleNvmeAns2DeriveUsedCrs:
        return "used-_CRS (firmware published the PMGR words as resources)";
    case AppleNvmeAns2DeriveWrongProfile:
        return "wrong-profile (not SARTv3; no ANS2 domain word exists)";
    case AppleNvmeAns2DeriveWrongSoc:
        return "wrong-soc (ASC aperture is not the T602x ANS base)";
    case AppleNvmeAns2DeriveMapRefused:
        return "map-refused (StorPortGetDeviceBase AND MmMapIoSpace failed)";
    case AppleNvmeAns2DeriveOkStorPort:
        return "ok-storport";
    case AppleNvmeAns2DeriveOkFallback:
        return "ok-MmMapIoSpace (StorPort refused an unclaimed address)";
    default:
        return "unknown";
    }
}

static enum apple_nvme_start_stage
PmgrStageCodeForStep(unsigned int Step)
{
    switch (Step) {
    case NTASI_ANS_PMGR_DOMAIN_APCIE_ST:
        return AppleNvmeStartPmgrApcieSt;
    case NTASI_ANS_PMGR_DOMAIN_ANS2:
        return AppleNvmeStartPmgrAns2;
    case NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS:
        return AppleNvmeStartPmgrApcieStSys;
    case NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS:
        return AppleNvmeStartPmgrApcieSt1Sys;
    default:
        return AppleNvmeStartPmgrSequence;
    }
}

/* ==========================================================================
 * Desktop-readable start telemetry (see AppleNvmeTelemetry.h)
 *
 * The StorPort records below are richer but need the event log parsed offline;
 * this is the one an operator can read from regedit on the running machine.
 * Nothing in this section may change control flow: every function here is
 * void, every failure is logged and swallowed, and every registry write is
 * skipped above PASSIVE_LEVEL rather than attempted.
 * ========================================================================== */

/*
 * The record's PMGR arrays are a fixed part of the ABI. If the driver's domain
 * table ever grows, this must be a build break -- not a silent truncation of
 * whichever domain happened to land last.
 */
C_ASSERT(APPLE_NVME_PMGR_DOMAIN_COUNT ==
         APPLE_NVME_START_TELEMETRY_PMGR_DOMAINS);

/*
 * The record's CPU_STATUS trace arrays are a fixed part of the ABI. If the
 * core's slot count ever grows, that must be a build break rather than a
 * silent truncation of the tail of the trajectory.
 */
C_ASSERT(NTASI_RTKIT_CPU_STATUS_TRACE_SLOTS ==
         RTL_NUMBER_OF(((struct apple_nvme_start_telemetry_v1 *)0)
                           ->asc_cpu_status_trace));

/*
 * The service key this driver was installed under, captured in DriverEntry.
 *
 * It is NOT a constant: AppleNvme.inx installs three different services from
 * one binary (AppleNvmeT8015 / AppleNvmeSart2 / AppleNvmeSart3), so a
 * hardcoded name would write the wrong key on two of the three profiles.
 * StorPort hands DriverEntry the real path; this keeps a copy of it for the
 * fallback publish target. Buffer is a static array rather than a pointer
 * because the UNICODE_STRING StorPort passes is not guaranteed to outlive
 * DriverEntry.
 */
static WCHAR AppleNvmeServiceKeyPath[256];
static USHORT AppleNvmeServiceKeyLength;

static void
InitStartTelemetry(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter
    )
{
    RtlZeroMemory(&Adapter->StartTelemetry, sizeof(Adapter->StartTelemetry));
    Adapter->StartTelemetry.signature = APPLE_NVME_START_TELEMETRY_SIGNATURE;
    Adapter->StartTelemetry.version = APPLE_NVME_START_TELEMETRY_VERSION;
    Adapter->StartTelemetry.size = (uint32_t)sizeof(Adapter->StartTelemetry);
    /*
     * -1, not 0: 0 is SP_RETURN_NOT_FOUND (storport.h: NOT_FOUND=0 FOUND=1
     * ERROR=2 BAD_CONFIG=3), so a zeroed field would be indistinguishable from
     * a real verdict.  -1 is outside the enum and means "HwFindAdapter has not
     * returned yet".
     */
    Adapter->StartTelemetry.find_adapter_result = -1;
    Adapter->StartTelemetry.publish_target =
        (uint32_t)AppleNvmeTelemetryTargetNone;
    Adapter->StartTelemetry.access_ranges_required = 3;
}

/*
 * Open this adapter's own driver software key,
 * HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e97b-...}\NNNN.
 *
 * A StorPort miniport has no WDFDEVICE, so it cannot call
 * WdfDeviceOpenRegistryKey(PLUGPLAY_REGKEY_DRIVER) the way AppleBcmWifi and
 * AppleDart do -- but it does have a PDO, and IoOpenDeviceRegistryKey takes a
 * PDO. That is the whole trick. StorPortGetDeviceObjects is the supported way
 * to obtain it.
 */
static NTSTATUS
OpenStartTelemetryDriverKey(
    _In_ PAPPLE_NVME_ADAPTER Adapter,
    _Out_ PHANDLE Key
    )
{
    PVOID adapterObject = NULL;
    PVOID physicalObject = NULL;
    PVOID lowerObject = NULL;
    ULONG storStatus;

    *Key = NULL;
    storStatus = StorPortGetDeviceObjects(Adapter, &adapterObject,
                                          &physicalObject, &lowerObject);
    if (storStatus != STOR_STATUS_SUCCESS)
        return STATUS_NOT_SUPPORTED;
    if (physicalObject == NULL)
        return STATUS_NO_SUCH_DEVICE;
    return IoOpenDeviceRegistryKey((PDEVICE_OBJECT)physicalObject,
                                   PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE, Key);
}

/*
 * Publish the record. Non-fatal in every direction; the caller ignores it and
 * has nothing to ignore, because this returns void.
 */
static void
PublishStartTelemetry(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ BOOLEAN Flush
    )
{
    UNICODE_STRING valueName;
    UNICODE_STRING servicePath;
    HANDLE key = NULL;
    NTSTATUS status;

    /*
     * StartHardware() is reached from HwPassiveInitialize (PASSIVE_LEVEL) but
     * ALSO from HwResetBus and HwAdapterControl, which are not. A registry
     * write above PASSIVE_LEVEL bugchecks, and a diagnostic must never be the
     * thing that kills the machine it was added to diagnose. Skipping costs
     * one stale record; not skipping costs the boot.
     */
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;

    Adapter->StartTelemetry.publish_count++;
    RtlInitUnicodeString(&valueName, APPLE_NVME_START_TELEMETRY_VALUE);

    status = OpenStartTelemetryDriverKey(Adapter, &key);
    if (NT_SUCCESS(status) && key != NULL) {
        Adapter->StartTelemetry.publish_target =
            (uint32_t)AppleNvmeTelemetryTargetDriverKey;
        Adapter->StartTelemetry.publish_status = (int32_t)STATUS_SUCCESS;
        status = ZwSetValueKey(key, &valueName, 0, REG_BINARY,
                               &Adapter->StartTelemetry,
                               (ULONG)sizeof(Adapter->StartTelemetry));
#if NTASI_ANS_DEBUG_RECORD
        /* A refused adapter may be unloaded before the host can read its
         * export. Keep this opt-in callback observation beside telemetry. */
        if (NT_SUCCESS(status)) {
            UNICODE_STRING traceName;
            RtlInitUnicodeString(&traceName, L"AppleNvmeCallbackTrace");
            (void)ZwSetValueKey(key, &traceName, 0, REG_BINARY,
                (PVOID)AppleNvmeDebugRecord, sizeof(AppleNvmeDebugRecord));
            if (Adapter->Profile == AppleNvmeProfileM5Sptm &&
                Adapter->Rtkit.syslog_capture_bytes != 0) {
                RtlInitUnicodeString(&traceName, L"AppleNvmeFirmwareSyslog");
                (void)ZwSetValueKey(key, &traceName, 0, REG_BINARY,
                    Adapter->Rtkit.syslog_capture, Adapter->Rtkit.syslog_capture_bytes);
            }
            if (Adapter->Profile == AppleNvmeProfileM5Sptm) {
                RtlInitUnicodeString(&traceName, L"AppleNvmeM5DmaBuffers");
                (void)ZwSetValueKey(key, &traceName, 0, REG_BINARY,
                    Adapter->M5Allocations,
                    Adapter->M5AllocationCount * sizeof(Adapter->M5Allocations[0]));
            }
        }
#endif
        if (!NT_SUCCESS(status)) {
            /*
             * Never swallowed. AppleBcmWifiTelemetry.h records a real defect
             * in AppleDisplay's equivalent where exactly this failure hit a
             * bare `return;` and the telemetry silently never landed.
             */
            ANS_LOG("telemetry not published: ZwSetValueKey on the driver key "
                    "failed 0x%08lx\n", (ULONG)status);
            Adapter->StartTelemetry.publish_status = (int32_t)status;
        } else if (Flush) {
            (void)ZwFlushKey(key);
        }
        ZwClose(key);
        if (NT_SUCCESS(status))
            return;
    } else {
        ANS_LOG("driver software key unavailable (0x%08lx); falling back to "
                "the service key\n", (ULONG)status);
    }

    /*
     * FALLBACK, and it says so in the record. The driver key is the intended
     * home (it is the one the two KMDF drivers use, and the one that survives
     * a devnode that never started); the service key is only taken when the
     * PDO or the class key could not be reached, and publish_target is what
     * tells a decoder which happened.
     *
     * Deliberately NOT the device key (PLUGPLAY_REGKEY_DEVICE /
     * StorPortRegistryWriteAdapterKey): this repository has a documented
     * defect where device-key telemetry was silently lost, and the device key
     * is not guaranteed to exist for a devnode that never started -- the only
     * case this record is for.
     */
    Adapter->StartTelemetry.publish_status = (int32_t)status;
    if (AppleNvmeServiceKeyLength == 0) {
        ANS_LOG("telemetry not published: no service key path was captured in "
                "DriverEntry%s\n", "");
        Adapter->StartTelemetry.publish_target =
            (uint32_t)AppleNvmeTelemetryTargetNone;
        return;
    }
    servicePath.Buffer = AppleNvmeServiceKeyPath;
    servicePath.Length = AppleNvmeServiceKeyLength;
    servicePath.MaximumLength = sizeof(AppleNvmeServiceKeyPath);
    status = RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, servicePath.Buffer,
                                   APPLE_NVME_START_TELEMETRY_VALUE,
                                   REG_BINARY, &Adapter->StartTelemetry,
                                   (ULONG)sizeof(Adapter->StartTelemetry));
    if (!NT_SUCCESS(status)) {
        ANS_LOG("telemetry not published: RtlWriteRegistryValue on the service "
                "key failed 0x%08lx\n", (ULONG)status);
        Adapter->StartTelemetry.publish_target =
            (uint32_t)AppleNvmeTelemetryTargetNone;
        return;
    }
    Adapter->StartTelemetry.publish_target =
        (uint32_t)AppleNvmeTelemetryTargetServiceKey;
}

/*
 * Fold everything the record can know from adapter state alone. Reads NO MMIO:
 * the MMIO-bearing fields are filled by LogStartFailureTelemetry(), which has
 * already performed the PMGR gating those loads require.
 */
static void
CaptureStartTelemetry(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ enum apple_nvme_start_stage Stage,
    _In_ int Status
    )
{
    ULONG index;

    /*
     * Every stage AND every HwFindAdapter result funnels through here, so this
     * one call reports the whole start sequence to the hypervisor log without
     * touching a single call site.
     */
    AppleNvmeHvProgress(ANS_HV_KIND_STAGE, (ULONG)Stage, Status);
    if ((Adapter->Profile == AppleNvmeProfileJ873Sart4 ||
         Adapter->Profile == AppleNvmeProfileM5Sptm) &&
        (Stage == AppleNvmeStartRtkitBoot ||
         Stage == AppleNvmeStartIdentifyNamespace)) {
        /* Snapshot recorded state only; no diagnostic MMIO reads. */
        const ULONG values[] = {
            Adapter->Rtkit.boot_mode, Adapter->Rtkit.boot_step,
            Adapter->Rtkit.poll_attempts, Adapter->Rtkit.messages_received,
            Adapter->Rtkit.messages_sent, Adapter->Rtkit.hello_version,
            Adapter->Rtkit.system_endpoints,
            (ULONG)Adapter->Rtkit.last_rx_payload,
            (ULONG)(Adapter->Rtkit.last_rx_payload >> 32),
            Adapter->Rtkit.last_rx_endpoint,
            (ULONG)Adapter->Rtkit.last_tx_payload,
            (ULONG)(Adapter->Rtkit.last_tx_payload >> 32),
            Adapter->Rtkit.last_tx_endpoint,
            Adapter->Rtkit.iop_power, Adapter->Rtkit.ap_power,
            Adapter->Rtkit.cpu_control_before_start,
            Adapter->Rtkit.cpu_control_written,
            Adapter->Rtkit.cpu_control_readback,
            Adapter->EntryNvmeBootStatus,
        };
        for (index = 0; index < RTL_NUMBER_OF(values); ++index)
            AppleNvmeHvProgress(ANS_HV_KIND_RTKIT, index, (int)values[index]);
    }
    Adapter->StartTelemetry.stage = (uint32_t)Stage;
    Adapter->StartTelemetry.start_status = (int32_t)Status;
    Adapter->StartTelemetry.profile = (uint32_t)Adapter->Profile;
    Adapter->StartTelemetry.last_substage = Adapter->Controller.last_substage;
    Adapter->StartTelemetry.sart_used_entries = Adapter->Sart.used_entries;
    Adapter->StartTelemetry.sart_protected_entries =
        Adapter->Sart.protected_entries;
    Adapter->StartTelemetry.rtkit_flags = (Adapter->Rtkit.booted ? 1u : 0u) |
                                          (Adapter->Rtkit.crashed ? 2u : 0u);
    Adapter->StartTelemetry.rtkit_iop_power = Adapter->Rtkit.iop_power;
    Adapter->StartTelemetry.rtkit_ap_power = Adapter->Rtkit.ap_power;
    /*
     * Version 2. The RTKit boot trace is what separates the three unrelated
     * faults that all return -22; see AppleNvmeTelemetry.h. None of this is
     * MMIO -- it is all core state the runtime already recorded -- so it stays
     * on this side of the PMGR gate with everything else here.
     */
    Adapter->StartTelemetry.rtkit_last_rx_payload =
        Adapter->Rtkit.last_rx_payload;
    Adapter->StartTelemetry.rtkit_last_tx_payload =
        Adapter->Rtkit.last_tx_payload;
    Adapter->StartTelemetry.rtkit_last_rx_endpoint =
        Adapter->Rtkit.last_rx_endpoint;
    Adapter->StartTelemetry.rtkit_last_tx_endpoint =
        Adapter->Rtkit.last_tx_endpoint;
    Adapter->StartTelemetry.rtkit_system_endpoints =
        Adapter->Rtkit.system_endpoints;
    Adapter->StartTelemetry.rtkit_boot_step = Adapter->Rtkit.boot_step;
    Adapter->StartTelemetry.rtkit_poll_attempts = Adapter->Rtkit.poll_attempts;
    Adapter->StartTelemetry.rtkit_epmap_rounds = Adapter->Rtkit.epmap_rounds;
    Adapter->StartTelemetry.rtkit_messages_received =
        Adapter->Rtkit.messages_received;
    Adapter->StartTelemetry.rtkit_messages_sent = Adapter->Rtkit.messages_sent;
    Adapter->StartTelemetry.rtkit_hello_version = Adapter->Rtkit.hello_version;
    Adapter->StartTelemetry.rtkit_optional_endpoints_failed =
        Adapter->Rtkit.optional_endpoints_failed;
    Adapter->StartTelemetry.asc_cpu_control_entry = Adapter->EntryAscCpuControl;
    Adapter->StartTelemetry.asc_i2a_control_entry = Adapter->EntryAscI2aControl;
    Adapter->StartTelemetry.nvme_boot_status_entry =
        Adapter->EntryNvmeBootStatus;
    Adapter->StartTelemetry.sart_entry_counts_entry =
        Adapter->EntrySartEntryCounts;
    /*
     * Version 3. Still no MMIO on this side of the gate: asc_cpu_status is
     * copied in by LogStartFailureTelemetry() with the rest of the MMIO
     * values, and everything here is adapter state already recorded.
     */
    Adapter->StartTelemetry.asc_cpu_status_entry = Adapter->EntryAscCpuStatus;
    Adapter->StartTelemetry.asc_a2i_control_entry = Adapter->EntryAscA2iControl;
    Adapter->StartTelemetry.pmgr_ans2_reset_status =
        (int32_t)Adapter->Ans2ResetStatus;
    Adapter->StartTelemetry.pmgr_ans2_word_before = Adapter->Ans2WordBefore;
    Adapter->StartTelemetry.pmgr_ans2_word_after = Adapter->Ans2WordAfter;
    Adapter->StartTelemetry.rtkit_boot_attempts = Adapter->RtkitBootAttempts;
    Adapter->StartTelemetry.rtkit_boot_path = Adapter->RtkitBootPath;
    Adapter->StartTelemetry.rtkit_first_status =
        (int32_t)Adapter->RtkitFirstStatus;
    Adapter->StartTelemetry.rtkit_first_boot_step = Adapter->RtkitFirstBootStep;
    Adapter->StartTelemetry.rtkit_ap_power_acked =
        Adapter->Rtkit.ap_power_acked ? 1u : 0u;
    Adapter->StartTelemetry.rtkit_unexpected_mgmt =
        (Adapter->Rtkit.unexpected_mgmt_messages << 8) |
        (Adapter->Rtkit.last_unexpected_mgmt_type & 0xffu);
    /*
     * Version 4: WHICH gate decided the ps_ans2 word's fate, and the inputs it
     * judged.  The v3 build could only say "never attempted" (-1000), which
     * was true and useless.
     */
    Adapter->StartTelemetry.asc_aperture_physical = Adapter->AscAperturePhysical;
    Adapter->StartTelemetry.nvme_aperture_physical =
        Adapter->NvmeAperturePhysical;
    Adapter->StartTelemetry.sart_aperture_physical =
        Adapter->SartAperturePhysical;
    Adapter->StartTelemetry.ans2_derived_physical = Adapter->Ans2DerivedPhysical;
    Adapter->StartTelemetry.asc_aperture_expected = NTASI_ANS_T602X_ASC_BASE;
    Adapter->StartTelemetry.asc_aperture_length = Adapter->CpuLength;
    Adapter->StartTelemetry.nvme_aperture_length = Adapter->NvmeLength;
    Adapter->StartTelemetry.sart_aperture_length = Adapter->SartLength;
    Adapter->StartTelemetry.ans2_derive_status = Adapter->Ans2DeriveStatus;
    Adapter->StartTelemetry.ans2_map_storport_null =
        Adapter->Ans2MapStorPortNull ? 1u : 0u;
    Adapter->StartTelemetry.ans2_map_fallback_null =
        Adapter->Ans2MapFallbackNull ? 1u : 0u;
    Adapter->StartTelemetry.pmgr_word_usable = Adapter->PmgrWordUsable;
    Adapter->StartTelemetry.access_range_memory_mask =
        Adapter->AccessRangeMemoryMask;
    /* Version 5: which word was actually touched, and how the domain settled. */
    Adapter->StartTelemetry.pmgr_page_physical = Adapter->PmgrPagePhysical;
    Adapter->StartTelemetry.pmgr_ans2_word_settled = Adapter->Ans2WordSettled;
    Adapter->StartTelemetry.pmgr_ans2_word_at_boot = Adapter->Ans2WordAtBoot;
    Adapter->StartTelemetry.pmgr_ans2_settle_polls = Adapter->Ans2SettlePolls;
    Adapter->StartTelemetry.pmgr_ans2_settle_status =
        (int32_t)Adapter->Ans2SettleStatus;
    Adapter->StartTelemetry.pmgr_ans2_va_offset = Adapter->PmgrAns2VaOffset;
    Adapter->StartTelemetry.pmgr_derive_flags = Adapter->PmgrDeriveFlags;
    /* Version 6: the release itself, measured rather than inferred. */
    Adapter->StartTelemetry.asc_cpu_control_before_release =
        Adapter->Rtkit.cpu_control_before_start;
    Adapter->StartTelemetry.asc_cpu_control_written =
        Adapter->Rtkit.cpu_control_written;
    Adapter->StartTelemetry.asc_cpu_control_readback =
        Adapter->Rtkit.cpu_control_readback;
    Adapter->StartTelemetry.asc_cpu_status_before_release =
        Adapter->Rtkit.cpu_status_before_start;
    Adapter->StartTelemetry.asc_cpu_status_after_release =
        Adapter->Rtkit.cpu_status_after_start;
    Adapter->StartTelemetry.asc_cpu_status_first_change =
        Adapter->Rtkit.cpu_status_first_change;
    Adapter->StartTelemetry.asc_cpu_status_change_polls =
        Adapter->Rtkit.cpu_status_change_polls;
    Adapter->StartTelemetry.asc_release_flags = Adapter->AscReleaseFlags;
    /* Version 7: the domain's own timeline, measured at the release. */
    Adapter->StartTelemetry.pmgr_ans2_word_at_gate_entry =
        Adapter->Ans2WordAtGateEntry;
    Adapter->StartTelemetry.pmgr_ans2_word_after_boot =
        Adapter->Ans2WordAfterBoot;
    Adapter->StartTelemetry.pmgr_ans2_release_gate_polls =
        Adapter->Ans2ReleaseGatePolls;
    Adapter->StartTelemetry.pmgr_ans2_release_gate_status =
        (int32_t)Adapter->Ans2ReleaseGateStatus;
    Adapter->StartTelemetry.pmgr_ans2_power_on_status =
        (int32_t)Adapter->Ans2PowerOnStatus;
    /* Version 9: which pointer each reader used, and what the gate extracted. */
    Adapter->StartTelemetry.pmgr_ans2_gate_va = Adapter->Ans2GateVa;
    Adapter->StartTelemetry.pmgr_ans2_sweep_va = Adapter->Ans2SweepVa;
    Adapter->StartTelemetry.pmgr_ans2_gate_extracted = Adapter->Ans2GateExtracted;
    Adapter->StartTelemetry.pmgr_ans2_sweep_word = Adapter->Ans2SweepWord;
    /*
     * Version 10: the sample taken AFTER the run-bit write, and the full
     * CPU_STATUS trajectory rather than just its first step.
     */
    Adapter->StartTelemetry.pmgr_ans2_after_release_va =
        Adapter->Ans2AfterReleaseVa;
    Adapter->StartTelemetry.pmgr_ans2_after_release_word =
        Adapter->Ans2AfterReleaseWord;
    Adapter->StartTelemetry.pmgr_ans2_after_release_extracted =
        Adapter->Ans2AfterReleaseExtracted;
    for (index = 0; index < NTASI_RTKIT_CPU_STATUS_TRACE_SLOTS; ++index) {
        Adapter->StartTelemetry.asc_cpu_status_trace[index] =
            Adapter->Rtkit.cpu_status_trace[index];
        Adapter->StartTelemetry.asc_cpu_status_trace_polls[index] =
            Adapter->Rtkit.cpu_status_trace_polls[index];
    }
    Adapter->StartTelemetry.asc_cpu_status_transitions =
        Adapter->Rtkit.cpu_status_transitions;
    /*
     * Version 11: the ten-register reset probe, the shape actually performed,
     * and the cold-path mailbox drain.  All adapter/runtime state already
     * sampled -- no MMIO happens here, so it stays on this side of the gate
     * with everything else in this function.
     */
    Adapter->StartTelemetry.rtkit_stale_first_payload =
        Adapter->Rtkit.stale_first_payload;
    Adapter->StartTelemetry.rtkit_stale_messages_drained =
        Adapter->Rtkit.stale_messages_drained;
    Adapter->StartTelemetry.rtkit_stale_first_endpoint =
        Adapter->Rtkit.stale_first_endpoint;
    Adapter->StartTelemetry.rtkit_boot_mode = Adapter->RtkitBootMode;
    Adapter->StartTelemetry.ans_reset_effect_mask = Adapter->AnsResetEffectMask;
    Adapter->StartTelemetry.ans_reset_probe_flags = Adapter->AnsResetProbeFlags;
    Adapter->StartTelemetry.nvme_cc_entry = Adapter->EntryProbe.NvmeCc;
    Adapter->StartTelemetry.nvme_csts_entry = Adapter->EntryProbe.NvmeCsts;
    Adapter->StartTelemetry.nvme_linear_sq_ctrl_entry =
        Adapter->EntryProbe.NvmeLinearSqCtrl;
    Adapter->StartTelemetry.nvme_unknown_ctrl_entry =
        Adapter->EntryProbe.NvmeUnknownCtrl;
    Adapter->StartTelemetry.nvme_max_pend_cmds_entry =
        Adapter->EntryProbe.NvmeMaxPendCmds;
    Adapter->StartTelemetry.asc_cpu_control_after_reset =
        Adapter->AfterResetProbe.AscCpuControl;
    Adapter->StartTelemetry.asc_cpu_status_after_reset =
        Adapter->AfterResetProbe.AscCpuStatus;
    Adapter->StartTelemetry.asc_a2i_control_after_reset =
        Adapter->AfterResetProbe.AscA2iControl;
    Adapter->StartTelemetry.asc_i2a_control_after_reset =
        Adapter->AfterResetProbe.AscI2aControl;
    Adapter->StartTelemetry.nvme_boot_status_after_reset =
        Adapter->AfterResetProbe.NvmeBootStatus;
    Adapter->StartTelemetry.nvme_cc_after_reset =
        Adapter->AfterResetProbe.NvmeCc;
    Adapter->StartTelemetry.nvme_csts_after_reset =
        Adapter->AfterResetProbe.NvmeCsts;
    Adapter->StartTelemetry.nvme_linear_sq_ctrl_after_reset =
        Adapter->AfterResetProbe.NvmeLinearSqCtrl;
    Adapter->StartTelemetry.nvme_unknown_ctrl_after_reset =
        Adapter->AfterResetProbe.NvmeUnknownCtrl;
    Adapter->StartTelemetry.nvme_max_pend_cmds_after_reset =
        Adapter->AfterResetProbe.NvmeMaxPendCmds;
    /*
     * Version 12: the PMGR pre-flight.  All PMGR-word reads, which are always
     * safe -- this is the one class of MMIO the driver may issue before the
     * domains are proven, and it is exactly what proves them.
     */
    for (index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index) {
        Adapter->StartTelemetry.pmgr_preflight_before[index] =
            Adapter->PmgrPreflightBefore[index];
        Adapter->StartTelemetry.pmgr_preflight_after[index] =
            Adapter->PmgrPreflightAfter[index];
    }
    Adapter->StartTelemetry.pmgr_preflight_before_mask =
        Adapter->PmgrPreflightBeforeMask;
    Adapter->StartTelemetry.pmgr_preflight_after_mask =
        Adapter->PmgrPreflightAfterMask;
    Adapter->StartTelemetry.pmgr_preflight_parent_off_mask =
        Adapter->PmgrPreflightParentOffMask;
    Adapter->StartTelemetry.pmgr_preflight_status =
        (int32_t)Adapter->PmgrPreflightStatus;
    Adapter->StartTelemetry.pmgr_preflight_failed_domain =
        Adapter->PmgrPreflightFailedDomain;
    Adapter->StartTelemetry.pmgr_all_domains_validated =
        Adapter->PmgrAllDomainsValidated ? 1u : 0u;
    Adapter->StartTelemetry.pmgr_gate_blocked_mmio =
        Adapter->PmgrGateBlockedMmio;
    Adapter->StartTelemetry.pmgr_gate_first_blocked =
        Adapter->PmgrGateFirstBlocked;
    /*
     * THE POINTERS THEMSELVES.  Compared against the matching
     * *_aperture_physical they say, from the record alone, whether a later
     * abort was the bus refusing an unpowered domain (VA != PA, bit 63 set)
     * or a physical address dereferenced as a pointer (VA == PA).
     */
    Adapter->StartTelemetry.asc_base_va = (ULONGLONG)(ULONG_PTR)Adapter->CpuBase;
    Adapter->StartTelemetry.nvme_base_va =
        (ULONGLONG)(ULONG_PTR)Adapter->NvmeBase;
    Adapter->StartTelemetry.sart_base_va =
        (ULONGLONG)(ULONG_PTR)Adapter->SartBase;
    Adapter->StartTelemetry.aperture_map_flags = Adapter->ApertureMapFlags;
    if (Adapter->Rtkit.cpu_start_exclusive)
        Adapter->StartTelemetry.asc_release_flags |=
            APPLE_NVME_RELEASE_FLAG_START_EXCLUSIVE;
    if (Adapter->Rtkit.cpu_control_readback ==
        Adapter->Rtkit.cpu_control_written)
        Adapter->StartTelemetry.asc_release_flags |=
            APPLE_NVME_RELEASE_FLAG_CONTROL_READBACK_OK;
    if (Adapter->Rtkit.cpu_status_change_polls != 0)
        Adapter->StartTelemetry.asc_release_flags |=
            APPLE_NVME_RELEASE_FLAG_STATUS_CHANGED;
    Adapter->StartTelemetry.controller_flags =
        (Adapter->Controller.enabled ? 1u : 0u) |
        (Adapter->Controller.io_queues_created ? 2u : 0u);
    Adapter->StartTelemetry.failure_operation =
        Adapter->Controller.failure_operation;
    Adapter->StartTelemetry.failure_register =
        Adapter->Controller.failure_register;
    Adapter->StartTelemetry.failure_observed =
        Adapter->Controller.failure_observed;
    Adapter->StartTelemetry.failure_expected =
        Adapter->Controller.failure_expected;
    Adapter->StartTelemetry.namespace_block_count =
        Adapter->BlockDevice.media.block_count;
    Adapter->StartTelemetry.dma_pool_physical = Adapter->Pool.PhysicalBase;
    for (index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index)
        Adapter->StartTelemetry.pmgr_power_physical[index] =
            Adapter->PmgrPowerPhysical[index];

    Adapter->StartTelemetry.flags = 0;
    if (Adapter->PmgrResourcesPresent)
        Adapter->StartTelemetry.flags |=
            APPLE_NVME_START_FLAG_PMGR_RESOURCES_PRESENT;
    if (Adapter->PmgrLayoutValidated)
        Adapter->StartTelemetry.flags |=
            APPLE_NVME_START_FLAG_PMGR_LAYOUT_VALIDATED;
    if (Adapter->PmgrDomainsActive)
        Adapter->StartTelemetry.flags |=
            APPLE_NVME_START_FLAG_PMGR_DOMAINS_ACTIVE;
    if (NTASI_APPLE_NVME_REQUIRE_READ_ONLY != 0)
        Adapter->StartTelemetry.flags |=
            APPLE_NVME_START_FLAG_READ_ONLY_REQUIRED;
    if (Adapter->ScsiPolicy.read_only)
        Adapter->StartTelemetry.flags |= APPLE_NVME_START_FLAG_READ_ONLY_ACTIVE;
    if (Adapter->ResourcesMapped)
        Adapter->StartTelemetry.flags |= APPLE_NVME_START_FLAG_RESOURCES_MAPPED;
    /*
     * Re-derived here rather than OR'ed in by the caller: this function assigns
     * `flags = 0` above and rebuilds the word, so a bit set anywhere else does
     * not survive the next capture.  That is not hypothetical -- it is why the
     * measured J414s record read PASSIVE_INIT_ENTERED clear on a failure that
     * can only occur inside HwPassiveInitialize.
     */
    if (Adapter->PassiveInitEntered)
        Adapter->StartTelemetry.flags |=
            APPLE_NVME_START_FLAG_PASSIVE_INIT_ENTERED;
    if (Adapter->HardwareReady)
        Adapter->StartTelemetry.flags |= APPLE_NVME_START_FLAG_HARDWARE_READY;
    if (Adapter->Fatal)
        Adapter->StartTelemetry.flags |= APPLE_NVME_START_FLAG_FATAL;
    if (Adapter->EntrySampled) {
        Adapter->StartTelemetry.flags |= APPLE_NVME_START_FLAG_ENTRY_SAMPLED;
        if ((Adapter->EntryAscCpuControl & NTASI_ASC_CPU_CONTROL_START) != 0)
            Adapter->StartTelemetry.flags |=
                APPLE_NVME_START_FLAG_ASC_WAS_RUNNING;
        if (Adapter->EntryNvmeBootStatus == NTASI_ANS_BOOT_STATUS_OK)
            Adapter->StartTelemetry.flags |=
                APPLE_NVME_START_FLAG_ANS_BOOT_STATUS_PRESET;
        if (Adapter->EntrySartEntryCounts == 0)
            Adapter->StartTelemetry.flags |=
                APPLE_NVME_START_FLAG_SART_EMPTY_AT_INIT;
    }
    if (Adapter->PmgrAns2Derived)
        Adapter->StartTelemetry.flags |=
            APPLE_NVME_START_FLAG_PMGR_ANS2_DERIVED;
    if (Adapter->Ans2ResetPerformed)
        Adapter->StartTelemetry.flags |=
            APPLE_NVME_START_FLAG_ANS2_RESET_PERFORMED;
    if (Adapter->AscWarmPath)
        Adapter->StartTelemetry.flags |= APPLE_NVME_START_FLAG_ASC_WARM_PATH;
}

/*
 * Stamp HwFindAdapter's verdict and publish, then hand the caller its own
 * return value back so each `return` stays a single expression.
 *
 * Publishing here matters: when HwFindAdapter refuses, HwPassiveInitialize is
 * never called and no later code would ever write the record. That was the
 * 0xC0000182 case, and it produced nothing readable from the desktop at all.
 */
static ULONG
RecordFindAdapterResult(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ ULONG Result
    )
{
    AppleNvmeHvProgress(ANS_HV_KIND_RESULT, Adapter->StartTelemetry.stage,
                        (int)Result);
    ANS_RECORD(5, Result);
    Adapter->StartTelemetry.find_adapter_result = (int32_t)Result;
    CaptureStartTelemetry(Adapter, (enum apple_nvme_start_stage)
                                       Adapter->StartTelemetry.stage,
                          Adapter->StartTelemetry.start_status);
    /*
     * No flush. This runs during boot-start initialization; the lazy writer
     * lands it, and HwPassiveInitialize issues the flushed write once the
     * storage stack is actually up.
     */
    PublishStartTelemetry(Adapter, FALSE);
    return Result;
}

static void
LogTelemetryRecord(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ ULONG RecordType,
    _In_reads_bytes_(Size) PVOID Record,
    _In_ ULONG Size
    )
{
    STOR_LOG_EVENT_DETAILS details;
    ULONG maximumSize = 0;

    RtlZeroMemory(&details, sizeof(details));
    details.InterfaceRevision = STOR_CURRENT_LOG_INTERFACE_REVISION;
    details.Size = sizeof(details);
    details.EventAssociation = StorEventAdapterAssociation;
    details.StorportSpecificErrorCode = TRUE;
    details.ErrorCode = SP_INTERNAL_ADAPTER_ERROR;
    details.UniqueId = 0x414e0000u | (RecordType & 0xffffu);
    details.DumpDataSize = Size;
    details.DumpData = Record;
    (void)StorPortLogSystemEvent(Adapter, &details, &maximumSize);
}

static void
LogStartFailureTelemetry(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ enum apple_nvme_start_stage Stage,
    _In_ int Status
    )
{
    struct apple_nvme_telemetry_common common;
    struct apple_nvme_telemetry_registers registers;
    struct apple_nvme_telemetry_sqe sqe;
    struct apple_nvme_telemetry_tcb tcb;
    struct apple_nvme_telemetry_cqe cqe;
    LARGE_INTEGER timestamp;
    ULONG telemetryBatch;
    ULONG index;
    /* Not in the StorPort common record (its wire layout is frozen at 128
     * bytes); it goes only to the REG_BINARY record and the log line. */
    ULONG ascCpuStatus = 0;

#define INIT_TELEMETRY(_record, _type, _sequence) do {                  \
    RtlZeroMemory(&(_record), sizeof(_record));                          \
    (_record).header.magic = APPLE_NVME_TELEMETRY_MAGIC;                \
    (_record).header.version = APPLE_NVME_TELEMETRY_VERSION;            \
    (_record).header.record_type = (_type);                             \
    (_record).header.payload_size =                                    \
        (uint32_t)(sizeof(_record) - sizeof((_record).header));         \
    (_record).header.sequence = telemetryBatch | (_sequence);           \
} while (0)

    KeQuerySystemTime(&timestamp);
    telemetryBatch =
        ((ULONG)((ULONGLONG)timestamp.QuadPart / 10000000u) & 0x00ffffffu)
        << 8;

    INIT_TELEMETRY(common, AppleNvmeTelemetryCommon, 0);
    common.stage = (uint32_t)Stage;
    common.status = Status;
    common.substage = Adapter->Controller.last_substage;
    common.opcode = Adapter->Controller.last_opcode;
    common.queue_admin = Adapter->Controller.last_queue_admin;
    common.cq_head = Adapter->Controller.last_cq_head;
    common.cq_phase = Adapter->Controller.last_cq_phase;
    common.last_tcb_status = Adapter->Controller.last_tcb_status;
    common.last_result = Adapter->Controller.last_result;
    common.completion_status_tag =
        (uint32_t)Adapter->Controller.last_completion_status << 16 |
        Adapter->Controller.last_completion_tag;
    common.controller_flags =
        (Adapter->Controller.enabled ? 1u : 0u) |
        (Adapter->Controller.io_queues_created ? 2u : 0u);
    common.rtkit_flags = (Adapter->Rtkit.booted ? 1u : 0u) |
                         (Adapter->Rtkit.crashed ? 2u : 0u);
    common.rtkit_iop_power = Adapter->Rtkit.iop_power;
    common.rtkit_ap_power = Adapter->Rtkit.ap_power;
    common.rtkit_system_endpoints = Adapter->Rtkit.system_endpoints;
    /*
     * Diagnostics must never be the thing that kills the boot.  Every read
     * below is a device MMIO load, and the two stages that can reach here
     * first -- PMGR-resource-validate and PMGR-power-on-sequence -- are
     * exactly the cases where the aperture is either not the register we
     * think it is or belongs to a gated domain.  Reading it then stalls the
     * fabric forever, which on a boot-start miniport costs the whole boot and
     * produces no evidence at all.  Skip the unsafe groups and say so.
     */
    if (Adapter->PmgrDomainsActive && Adapter->CpuBase != NULL) {
        common.asc_cpu_control = CpuRead32(Adapter, NTASI_ASC_CPU_CONTROL);
        /*
         * CPU_STATUS, read here rather than anywhere convenient, because this
         * is the one place that has already passed the PmgrDomainsActive gate.
         * It answers the question CPU_CONTROL cannot: control is what this
         * driver asked for, status is what the core did.
         */
        ascCpuStatus = CpuRead32(Adapter, NTASI_ASC_CPU_STATUS);
        if (Adapter->AscHw != NULL && Adapter->MailboxBase != NULL) {
            common.asc_a2i_control =
                MailboxRead32(Adapter, Adapter->AscHw->a2i_control);
            common.asc_i2a_control =
                MailboxRead32(Adapter, Adapter->AscHw->i2a_control);
        }
    }
    for (index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index) {
        uint32_t value = 0;

        if (Adapter->PmgrLayoutValidated &&
            Adapter->PmgrPowerBase[index] != NULL) {
            value = READ_REGISTER_ULONG((volatile ULONG *)
                                        Adapter->PmgrPowerBase[index]);
            /* The sweep's own pointer and reading for ANS2, recorded next to
             * the gate's so the two are comparable rather than assumed equal. */
            if (index == NTASI_ANS_PMGR_DOMAIN_ANS2) {
                Adapter->Ans2SweepVa =
                    (ULONGLONG)(ULONG_PTR)Adapter->PmgrPowerBase[index];
                Adapter->Ans2SweepWord = value;
            }
        }
        switch (index) {
        case NTASI_ANS_PMGR_DOMAIN_APCIE_ST:
            common.pmgr_apcie_st = value; break;
        case NTASI_ANS_PMGR_DOMAIN_ANS2:
            common.pmgr_ans2 = value; break;
        case NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS:
            common.pmgr_apcie_st_sys = value; break;
        case NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS:
            common.pmgr_apcie_st1_sys = value; break;
        default: break;
        }
    }
    common.sart_entry_counts =
        (uint32_t)Adapter->Sart.protected_entries << 16 |
        Adapter->Sart.used_entries;
    common.interrupt_claims = (uint32_t)Adapter->InterruptClaims;
    common.interrupt_pending_observations =
        (uint32_t)Adapter->InterruptPendingObservations;
    common.profile = (uint32_t)Adapter->Profile;
    common.pmgr_active_domain = Adapter->PmgrTelemetryDomain;
    common.pmgr_last_read = Adapter->PmgrTelemetryLastRead;
    common.pmgr_last_write = Adapter->PmgrTelemetryLastWrite;
    common.pmgr_reads = Adapter->PmgrTelemetryReads;
    common.pmgr_writes = Adapter->PmgrTelemetryWrites;

    INIT_TELEMETRY(registers, AppleNvmeTelemetryRegisters, 1);
    if (Adapter->PmgrDomainsActive && Adapter->NvmeBase != NULL &&
        Adapter->NvmeLength >= APPLE_NVME_NVME_REQUIRED) {
        registers.cap = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)(Adapter->NvmeBase + NTASI_ANS_REG_CAP));
        registers.cc = NvmeRead32(Adapter, NTASI_ANS_REG_CC);
        registers.csts = NvmeRead32(Adapter, NTASI_ANS_REG_CSTS);
        registers.boot_status =
            NvmeRead32(Adapter, NTASI_ANS_REG_BOOT_STATUS);
        registers.aqa = NvmeRead32(Adapter, NTASI_ANS_REG_AQA);
        registers.asq = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)(NvmeApertureFor(Adapter, NTASI_ANS_REG_ASQ) + NTASI_ANS_REG_ASQ));
        registers.acq = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)(NvmeApertureFor(Adapter, NTASI_ANS_REG_ACQ) + NTASI_ANS_REG_ACQ));
        registers.db_asq = NvmeRead32(Adapter, NTASI_ANS_REG_DB_ASQ);
        registers.db_acq = NvmeRead32(Adapter, NTASI_ANS_REG_DB_ACQ);
        registers.db_iosq = NvmeRead32(Adapter, NTASI_ANS_REG_DB_IOSQ);
        registers.db_iocq = NvmeRead32(Adapter, NTASI_ANS_REG_DB_IOCQ);
        if (Adapter->NvmeHw->linear_sq_ctrl_present)
            registers.linear_sq_ctrl =
                NvmeRead32(Adapter, NTASI_ANS_REG_LINEAR_SQ_CTRL);
        registers.db_linear_asq =
            NvmeRead32(Adapter, NTASI_ANS_REG_DB_LINEAR_ASQ);
        registers.db_linear_iosq =
            NvmeRead32(Adapter, NTASI_ANS_REG_DB_LINEAR_IOSQ);
        if (Adapter->Profile != AppleNvmeProfileJ873Sart4) {
        registers.nvmmu_num = NvmeRead32(Adapter, NTASI_ANS_REG_NVMMU_NUM);
        registers.nvmmu_asq_base = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)(Adapter->NvmeBase +
                                 NTASI_ANS_REG_NVMMU_ASQ_BASE));
        registers.nvmmu_iosq_base = READ_REGISTER_ULONG64(
            (volatile ULONG64 *)(Adapter->NvmeBase +
                                 NTASI_ANS_REG_NVMMU_IOSQ_BASE));
        registers.nvmmu_tcb_inval =
            NvmeRead32(Adapter, NTASI_ANS_REG_NVMMU_TCB_INVAL);
        registers.nvmmu_tcb_stat =
            NvmeRead32(Adapter, NTASI_ANS_REG_NVMMU_TCB_STAT);
        }
    }
    registers.failure_operation = Adapter->Controller.failure_operation;
    registers.failure_register = Adapter->Controller.failure_register;
    registers.failure_observed = Adapter->Controller.failure_observed;
    registers.failure_expected = Adapter->Controller.failure_expected;
    registers.failure_mask = Adapter->Controller.failure_mask;
    registers.failure_attempts = Adapter->Controller.failure_attempts;
    registers.failure_fault_id = Adapter->Controller.failure_fault_id;
    registers.failure_completion_code =
        Adapter->Controller.failure_completion_code;

    INIT_TELEMETRY(sqe, AppleNvmeTelemetrySqe, 2);
    RtlCopyMemory(sqe.bytes, &Adapter->Controller.last_sqe,
                  sizeof(sqe.bytes));
    INIT_TELEMETRY(tcb, AppleNvmeTelemetryTcb, 3);
    RtlCopyMemory(tcb.bytes, &Adapter->Controller.last_tcb,
                  sizeof(tcb.bytes));
    INIT_TELEMETRY(cqe, AppleNvmeTelemetryCqe, 4);
    RtlCopyMemory(cqe.bytes, &Adapter->Controller.last_cqe,
                  sizeof(cqe.bytes));

    /*
     * Mirror the just-gathered values into the registry record. Deliberately
     * done HERE rather than with a second set of reads: every MMIO load above
     * has already passed the PmgrDomainsActive gate, and issuing a load
     * against a power-gated block on this SoC stalls the fabric forever with
     * no bugcheck and no further output. The registry record therefore reuses
     * the safe values instead of re-deriving them, and MMIO_READ says whether
     * they were actually read or are just zeroes.
     */
    CaptureStartTelemetry(Adapter, Stage, Status);
    Adapter->StartTelemetry.asc_cpu_control = common.asc_cpu_control;
    Adapter->StartTelemetry.asc_cpu_status = ascCpuStatus;
    Adapter->StartTelemetry.asc_a2i_control = common.asc_a2i_control;
    Adapter->StartTelemetry.asc_i2a_control = common.asc_i2a_control;
    Adapter->StartTelemetry.nvme_cc = registers.cc;
    Adapter->StartTelemetry.nvme_csts = registers.csts;
    Adapter->StartTelemetry.nvme_boot_status = registers.boot_status;
    Adapter->StartTelemetry.pmgr_power_values[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
        common.pmgr_apcie_st;
    Adapter->StartTelemetry.pmgr_power_values[NTASI_ANS_PMGR_DOMAIN_ANS2] =
        common.pmgr_ans2;
    Adapter->StartTelemetry
        .pmgr_power_values[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
        common.pmgr_apcie_st_sys;
    Adapter->StartTelemetry
        .pmgr_power_values[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
        common.pmgr_apcie_st1_sys;
    if (Adapter->PmgrDomainsActive)
        Adapter->StartTelemetry.flags |= APPLE_NVME_START_FLAG_MMIO_READ;

    LogTelemetryRecord(Adapter, AppleNvmeTelemetryCommon,
                       &common, sizeof(common));
    LogTelemetryRecord(Adapter, AppleNvmeTelemetryRegisters,
                       &registers, sizeof(registers));
    LogTelemetryRecord(Adapter, AppleNvmeTelemetrySqe, &sqe, sizeof(sqe));
    LogTelemetryRecord(Adapter, AppleNvmeTelemetryTcb, &tcb, sizeof(tcb));
    LogTelemetryRecord(Adapter, AppleNvmeTelemetryCqe, &cqe, sizeof(cqe));
#undef INIT_TELEMETRY
    /*
     * ANS_LOG, not StorPortDebugPrint: this is the richest single line the
     * driver emits and it was previously invisible on hardware, because
     * storport's own component mask reads 0 on every boot here and
     * APPLE_NVME_LOG_ERROR is 1 == WARNING, not ERROR.
     */
    ANS_LOG(
        "telemetry-v4 stage=%lu status=%d substage=%lu "
        "mmio-safe=%u/%u "
        "pmgr=%lu read=%08lx write=%08lx reads=%lu writes=%lu "
        "op=%lu reg=%08lx observed=%08lx expected=%08lx attempts=%lu "
        "opcode=%02lx CC=%08lx CSTS=%08lx BOOT=%08lx CQ=%lu/%lu\n",
        (ULONG)Stage, Status, common.substage,
        Adapter->PmgrLayoutValidated ? 1u : 0u,
        Adapter->PmgrDomainsActive ? 1u : 0u,
        common.pmgr_active_domain, common.pmgr_last_read,
        common.pmgr_last_write, common.pmgr_reads, common.pmgr_writes,
        registers.failure_operation, registers.failure_register,
        registers.failure_observed, registers.failure_expected,
        registers.failure_attempts, common.opcode, registers.cc,
        registers.csts, registers.boot_status,
        common.cq_head, common.cq_phase);
}

static void
DmaBarrier(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    KeMemoryBarrier();
}

static void
PollPause(void *Opaque)
{
    UNREFERENCED_PARAMETER(Opaque);
    StorPortStallExecution(1);
}

static int M5AllocateShared(void *, uint8_t, size_t, struct ntasi_rtkit_shared_buffer *);
static void M5ReleaseShared(void *, uint8_t, struct ntasi_rtkit_shared_buffer *);

static int
AllocateRtkitShared(
    void *Opaque,
    uint8_t Endpoint,
    size_t Size,
    struct ntasi_rtkit_shared_buffer *Buffer
    )
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    ULONGLONG physical;
    ULONGLONG rounded;
    PVOID address;
    int status;
    if (adapter->Profile == AppleNvmeProfileM5Sptm)
        return M5AllocateShared(Opaque, Endpoint, Size, Buffer);
    const ULONG alignment = adapter->Profile == AppleNvmeProfileJ873Sart4 ?
                            0x4000u : NTASI_SART_PAGE_SIZE;

    UNREFERENCED_PARAMETER(Endpoint);
    if (Size == 0 || Size > APPLE_NVME_DMA_POOL_SIZE)
        return -1;
    /* Match the 16-KiB RTKit allocations used by the native J873 boot. */
    rounded = ((ULONGLONG)Size + alignment - 1u) &
              ~((ULONGLONG)alignment - 1u);
    address = PoolAllocate(adapter, (SIZE_T)rounded, alignment,
                           &physical);
    if (address == NULL)
        return -1;
    status = ntasi_sart_runtime_add(&adapter->Sart, physical, rounded, NULL);
    if (status != NTASI_SART_RUNTIME_OK)
        return status;
    Buffer->cpu_address = address;
    Buffer->device_address = physical;
    Buffer->size = (size_t)rounded;
    return 0;
}

static void
ReleaseRtkitShared(
    void *Opaque,
    uint8_t Endpoint,
    struct ntasi_rtkit_shared_buffer *Buffer
    )
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    ULONGLONG rounded;

    if (adapter->Profile == AppleNvmeProfileM5Sptm) {
        M5ReleaseShared(Opaque, Endpoint, Buffer);
        return;
    }
    UNREFERENCED_PARAMETER(Endpoint);
    rounded = ((ULONGLONG)Buffer->size + NTASI_SART_PAGE_SIZE - 1u) &
              ~((ULONGLONG)NTASI_SART_PAGE_SIZE - 1u);
    (void)ntasi_sart_runtime_remove(&adapter->Sart,
                                    Buffer->device_address, rounded);
}

static void
RtkitCrashed(
    void *Opaque,
    const struct ntasi_rtkit_shared_buffer *Crashlog
    )
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    UNREFERENCED_PARAMETER(Crashlog);
    adapter->Fatal = TRUE;
    StorPortDebugPrint(APPLE_NVME_LOG_ERROR,
                       "AppleNvme: RTKit firmware crashed\n");
}

static void
NvmeService(void *Opaque)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    int status = ntasi_rtkit_runtime_service(&adapter->Rtkit, NULL);

    if (status < 0 && status != NTASI_RTKIT_RUNTIME_ERR_CRASHED)
        adapter->Fatal = TRUE;
    StorPortStallExecution(1);
}

static void
RtkitPollIdle(void *Opaque)
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;
    if (adapter->Profile == AppleNvmeProfileJ873Sart4)
        StorPortStallExecution(1);
}

struct apple_nvme_synchronize_context {
    ntasi_ans_synchronized_routine Routine;
    void *Context;
};

static BOOLEAN
NvmeSynchronizedAccess(
    _In_ PVOID DeviceExtension,
    _In_ PVOID Context
    )
{
    struct apple_nvme_synchronize_context *synchronize = Context;

    UNREFERENCED_PARAMETER(DeviceExtension);
    return synchronize->Routine(synchronize->Context) ? TRUE : FALSE;
}

static bool
NvmeSynchronize(
    void *Opaque,
    ntasi_ans_synchronized_routine Routine,
    void *Context
    )
{
    struct apple_nvme_synchronize_context synchronize = {
        Routine,
        Context,
    };

    return StorPortSynchronizeAccess(
               Opaque, NvmeSynchronizedAccess, &synchronize) != FALSE;
}

static int
BlockExecute(
    void *Opaque,
    bool Admin,
    const struct ntasi_ans_sqe *Command,
    enum ntasi_ans_dma_direction Direction,
    uint64_t *Result
    )
{
    PAPPLE_NVME_ADAPTER adapter = Opaque;

    if (adapter->Fatal || adapter->Stopping)
        return NTASI_ANS_CONTROLLER_ERR_NOT_STARTED;
    return ntasi_ans_controller_execute(
               &adapter->Controller,
               Admin ? &adapter->Controller.admin : &adapter->Controller.io,
               Command, Direction, Result);
}

#if NTASI_ANS_ASYNC_IO
static BOOLEAN AsyncAllocate(PAPPLE_NVME_ADAPTER Adapter);
static VOID AsyncEnable(PAPPLE_NVME_ADAPTER Adapter);
#endif

static BOOLEAN
AllocateControllerMemory(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter
    )
{
    ULONGLONG physical;
    ULONG slots = Adapter->NvmeHw->max_queue_depth;
    BOOLEAN linear = Adapter->NvmeHw->submission_mode ==
                     NTASI_ANS_SUBMISSION_LINEAR_NVMMU;
    SIZE_T size;

    size = ntasi_ans_command_bytes(Adapter->NvmeHw, true,
                                   Adapter->NvmeHw->admin_queue_depth);
    Adapter->AdminMemory.commands = PoolAllocate(Adapter, size,
                                                  NTASI_ANS_QUEUE_ALIGN,
                                                  &Adapter->AdminMemory.commands_dma);
    size = ntasi_ans_cq_bytes(Adapter->NvmeHw->admin_queue_depth);
    Adapter->AdminMemory.completions = PoolAllocate(
        Adapter, size, NTASI_ANS_QUEUE_ALIGN,
        &Adapter->AdminMemory.completions_dma);
    size = ntasi_ans_command_bytes(Adapter->NvmeHw, false, slots);
    Adapter->IoMemory.commands = PoolAllocate(Adapter, size,
                                               NTASI_ANS_QUEUE_ALIGN,
                                               &Adapter->IoMemory.commands_dma);
    size = ntasi_ans_cq_bytes(slots);
    Adapter->IoMemory.completions = PoolAllocate(
        Adapter, size, NTASI_ANS_QUEUE_ALIGN,
        &Adapter->IoMemory.completions_dma);
    if (linear) {
        size = ntasi_ans_tcb_bytes(slots);
        Adapter->AdminMemory.tcbs = PoolAllocate(
            Adapter, size, NTASI_ANS_QUEUE_ALIGN,
            &Adapter->AdminMemory.tcbs_dma);
        Adapter->IoMemory.tcbs = PoolAllocate(
            Adapter, size, NTASI_ANS_QUEUE_ALIGN,
            &Adapter->IoMemory.tcbs_dma);
    }
    for (ULONG index = 0; index < APPLE_NVME_PRP_LIST_PAGES; ++index) {
        physical = 0;
        Adapter->PrpLists[index].entries = PoolAllocate(
            Adapter, NTASI_ANS_PRP_PAGE_SIZE, NTASI_ANS_PRP_PAGE_SIZE,
            &physical);
        Adapter->PrpLists[index].dma_address = physical;
    }
    Adapter->BlockDevice.dma_buffer = PoolAllocate(
        Adapter, NTASI_ANS_IDENTIFY_DATA_SIZE, NTASI_ANS_DATA_ALIGN,
        &physical);
    Adapter->BlockDevice.dma_address = physical;

    if (Adapter->AdminMemory.commands == NULL ||
        Adapter->AdminMemory.completions == NULL ||
        Adapter->IoMemory.commands == NULL ||
        Adapter->IoMemory.completions == NULL ||
        Adapter->BlockDevice.dma_buffer == NULL)
        return FALSE;
    if (linear && (Adapter->AdminMemory.tcbs == NULL ||
                   Adapter->IoMemory.tcbs == NULL))
        return FALSE;
    for (ULONG index = 0; index < APPLE_NVME_PRP_LIST_PAGES; ++index) {
        if (Adapter->PrpLists[index].entries == NULL)
            return FALSE;
    }
#if NTASI_ANS_ASYNC_IO
    if (Adapter->Profile == AppleNvmeProfileM5Sptm && !AsyncAllocate(Adapter))
        return FALSE;
#endif
    return TRUE;
}

/*
 * PROVE A DATA READ, NOT JUST AN ADMIN COMMAND.
 *
 * Identify Namespace rides the ADMIN queue.  A data read rides the I/O queue,
 * which on T8142 is the one programmed through the secure BAR (IOQA/IOCQ/IOSQ)
 * and is exactly the path a wrong admission order breaks -- and it breaks at
 * the first host SQ fetch, i.e. right here, not at Identify.  So this is the
 * cheapest honest answer to "can we read from it".
 *
 * Read-only by construction: LBA 0 and LBA 1 only, no write of any kind, and
 * a failure is reported, never repaired.  Both blocks are public partitioning
 * metadata (protective MBR, GPT header) -- no user data is sampled or logged.
 *
 * The values are published raw rather than as a verdict.  A boolean "looks
 * like a GPT" would hide the difference between a read that failed, a read
 * that returned zeroes, and a read that returned something real but
 * unexpected, and those need different fixes.
 */
static ULONG
ProbeLe32(_In_reads_bytes_(Offset + 4) const UCHAR *Buffer, _In_ ULONG Offset)
{
    return (ULONG)Buffer[Offset] | ((ULONG)Buffer[Offset + 1u] << 8) |
           ((ULONG)Buffer[Offset + 2u] << 16) |
           ((ULONG)Buffer[Offset + 3u] << 24);
}

static ULONGLONG
ProbeLe64(_In_reads_bytes_(Offset + 8) const UCHAR *Buffer, _In_ ULONG Offset)
{
    return (ULONGLONG)ProbeLe32(Buffer, Offset) |
           ((ULONGLONG)ProbeLe32(Buffer, Offset + 4u) << 32);
}

#if NTASI_APPLE_NVME_WRITE_PROBE
/*
 * Deterministic, target-dependent fill.  Not a constant: the read-back buffer
 * is compared against this, and a comparison against a constant would still
 * pass if the controller never transferred anything and the buffer happened to
 * hold the right bytes.  Mixing the LBA in means only a real round trip from
 * THIS block can produce it.
 */
static UCHAR
ProbeWritePattern(_In_ ULONGLONG Lba, _In_ ULONG Index)
{
    return (UCHAR)(0xA5u ^ (Index & 0xffu) ^ ((ULONG)Lba & 0xffu) ^
                   (UCHAR)((Index >> 8) & 0xffu));
}

#endif /* NTASI_APPLE_NVME_WRITE_PROBE */


/*
 * Choose the block the write test may use -- and publish the reasoning.
 *
 * Compiled unconditionally, INCLUDING in read-only builds, on purpose.  The
 * host tests can prove this arithmetic against a transcribed layout, but they
 * cannot prove that the GPT was parsed correctly off real bytes; if the parse
 * were wrong, the intersection check would only be validating garbage against
 * itself.  Running the whole selection in a read-only build lets its output be
 * checked against a known-good partition listing BEFORE any build is allowed
 * to write, so the write build differs by exactly one thing: the writing.
 */
static BOOLEAN
ProbeSelectWriteTarget(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ ULONG BlockSize,
    _In_ ULONGLONG FirstUsableLba,
    _In_ ULONGLONG LastUsableLba,
    _Out_ PULONGLONG Target
    )
{
    ULONGLONG runStart;
    ULONGLONG runEnd;
    ULONGLONG target;

    *Target = 0;
    if (BlockSize == 0u || BlockSize > sizeof(Adapter->ReadProbeBuffer) ||
        BlockSize > sizeof(Adapter->WriteProbeBuffer)) {
        AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE, AppleNvmeWriteProbeRefused,
                            AppleNvmeWriteRefusalBlockSize);
        return FALSE;
    }
    /*
     * No extents means the walk found no partition at all.  That is not "the
     * whole disk is free", it is "the walk did not work", and writing on the
     * strength of it is exactly the mistake this test must not make.
     */
    if (Adapter->GptExtentCount == 0u ||
        !ntasi_ans_largest_free_run(Adapter->GptExtents,
                                    Adapter->GptExtentCount, FirstUsableLba,
                                    LastUsableLba, &runStart, &runEnd)) {
        AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE, AppleNvmeWriteProbeRefused,
                            AppleNvmeWriteRefusalNoGpt);
        return FALSE;
    }
    AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE,
                        AppleNvmeWriteProbeFreeRunStart, (int)(ULONG)runStart);
    AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE,
                        AppleNvmeWriteProbeFreeRunBlocks,
                        (int)(ULONG)(runEnd - runStart + 1u));
    if (runEnd - runStart < APPLE_NVME_WRITE_PROBE_MIN_TAIL_BLOCKS) {
        AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE, AppleNvmeWriteProbeRefused,
                            AppleNvmeWriteRefusalTailTooSmall);
        return FALSE;
    }
    target = runStart + APPLE_NVME_WRITE_PROBE_GUARD_BLOCKS;
    if (target <= runStart ||
        target + APPLE_NVME_WRITE_PROBE_GUARD_BLOCKS > runEnd ||
        target >= Adapter->BlockDevice.media.block_count ||
        /*
         * The gate that does not depend on any of the arithmetic above being
         * right.  Everything else computes where to write; this one asks the
         * partition table directly whether that block belongs to anybody.
         */
        ntasi_ans_extent_intersects(Adapter->GptExtents,
                                    Adapter->GptExtentCount, target, 1)) {
        AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE, AppleNvmeWriteProbeRefused,
                            AppleNvmeWriteRefusalTargetOutOfRange);
        return FALSE;
    }
    AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE, AppleNvmeWriteProbeTargetLba,
                        (int)(ULONG)target);
    *Target = target;
    return TRUE;
}

#if NTASI_APPLE_NVME_WRITE_PROBE
static void
ProbeMediaWrite(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ ULONG BlockSize,
    _In_ ULONGLONG FirstUsableLba,
    _In_ ULONGLONG LastUsableLba
    )
{
    ULONGLONG target;
    ULONG match;
    ULONG index;
    int status;

    if (!ProbeSelectWriteTarget(Adapter, BlockSize, FirstUsableLba,
                                LastUsableLba, &target))
        return;

    /* 1. Save the block as found.  No write happens unless this succeeds. */
    status = ntasi_ans_block_read(&Adapter->BlockDevice, target, 1,
                                  Adapter->WriteProbeBuffer, BlockSize);
    AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE, AppleNvmeWriteProbeSaveStatus,
                        status);
    if (status != NTASI_ANS_BLOCK_OK)
        return;

    /* 2. Write the pattern. */
    for (index = 0; index < BlockSize; ++index)
        Adapter->ReadProbeBuffer[index] = ProbeWritePattern(target, index);
    status = ntasi_ans_block_write(&Adapter->BlockDevice, target, 1,
                                   Adapter->ReadProbeBuffer, BlockSize);
    AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE, AppleNvmeWriteProbeWriteStatus,
                        status);
    if (status != NTASI_ANS_BLOCK_OK)
        return;

    /*
     * 3. Verify.  The buffer is zeroed first: the pattern was just written FROM
     * this buffer, so a read that transfers nothing would leave the pattern
     * sitting there and verify perfectly against itself.
     */
    RtlZeroMemory(Adapter->ReadProbeBuffer, BlockSize);
    status = ntasi_ans_block_read(&Adapter->BlockDevice, target, 1,
                                  Adapter->ReadProbeBuffer, BlockSize);
    AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE, AppleNvmeWriteProbeVerifyStatus,
                        status);
    if (status == NTASI_ANS_BLOCK_OK) {
        match = 0;
        for (index = 0; index < BlockSize; ++index) {
            if (Adapter->ReadProbeBuffer[index] ==
                ProbeWritePattern(target, index))
                ++match;
        }
        AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE,
                            AppleNvmeWriteProbeVerifyMatch, (int)match);
    }

    /*
     * 4. Put the block back exactly as it was found.  The region is
     * unallocated, so this should be restoring zeroes over zeroes -- it exists
     * so that a mistaken region calculation still leaves the disk unchanged.
     */
    status = ntasi_ans_block_write(&Adapter->BlockDevice, target, 1,
                                   Adapter->WriteProbeBuffer, BlockSize);
    AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE,
                        AppleNvmeWriteProbeRestoreStatus, status);
    if (status != NTASI_ANS_BLOCK_OK)
        return;
    RtlZeroMemory(Adapter->ReadProbeBuffer, BlockSize);
    status = ntasi_ans_block_read(&Adapter->BlockDevice, target, 1,
                                  Adapter->ReadProbeBuffer, BlockSize);
    if (status != NTASI_ANS_BLOCK_OK)
        return;
    match = 0;
    for (index = 0; index < BlockSize; ++index) {
        if (Adapter->ReadProbeBuffer[index] == Adapter->WriteProbeBuffer[index])
            ++match;
    }
    AppleNvmeHvProgress(ANS_HV_KIND_WRITE_PROBE,
                        AppleNvmeWriteProbeRestoreMatch, (int)match);
}
#endif /* NTASI_APPLE_NVME_WRITE_PROBE */

/*
 * Walk the GPT partition entry array and report the tail free space.
 *
 * Every field is bounds-checked against the block size before it is used as an
 * index or a count: this parses attacker-irrelevant but corruption-relevant
 * on-disk data during driver start, where a bad length is a bugcheck.
 */
static void
ProbeGptLayout(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _In_ ULONG BlockSize,
    _In_ ULONGLONG EntryLba,
    _In_ ULONG EntryCount,
    _In_ ULONG EntrySize,
    _In_ ULONGLONG FirstUsable,
    _In_ ULONGLONG LastUsable
    )
{
    ULONGLONG maxEnd = 0;
    ULONG used = 0;
    ULONG perBlock;
    ULONG seen = 0;
    ULONG block;

    if (EntrySize < 128u || EntrySize > BlockSize || EntryCount == 0u ||
        EntryCount > 512u)
        return;
    perBlock = BlockSize / EntrySize;
    if (perBlock == 0u)
        return;

    for (block = 0; block < APPLE_NVME_GPT_MAX_ENTRY_BLOCKS &&
                    seen < EntryCount; ++block) {
        ULONG index;

        if (ntasi_ans_block_read(&Adapter->BlockDevice, EntryLba + block, 1,
                                 Adapter->ReadProbeBuffer, BlockSize) !=
            NTASI_ANS_BLOCK_OK)
            break;
        for (index = 0; index < perBlock && seen < EntryCount; ++index, ++seen) {
            const UCHAR *entry = Adapter->ReadProbeBuffer + index * EntrySize;
            ULONGLONG end;
            ULONG guidWord;

            /* An all-zero type GUID means the slot is unused. */
            guidWord = ProbeLe32(entry, 0) | ProbeLe32(entry, 4) |
                       ProbeLe32(entry, 8) | ProbeLe32(entry, 12);
            if (guidWord == 0u)
                continue;
            ++used;
            end = ProbeLe64(entry, APPLE_NVME_GPT_ENTRY_END_LBA);
            if (end > maxEnd)
                maxEnd = end;
            if (Adapter->GptExtentCount <
                APPLE_NVME_GPT_MAX_TRACKED_PARTITIONS) {
                ULONG slot = Adapter->GptExtentCount++;

                Adapter->GptExtents[slot].start =
                    ProbeLe64(entry, APPLE_NVME_GPT_ENTRY_START_LBA);
                Adapter->GptExtents[slot].end = end;
            }
        }
    }

    AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE,
                        AppleNvmeReadProbeGptUsedEntries, (int)used);
    AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE,
                        AppleNvmeReadProbeGptMaxEndLba,
                        (int)(ULONG)maxEnd);
    AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE,
                        AppleNvmeReadProbeGptTailFree,
                        (int)(ULONG)(LastUsable > maxEnd ?
                                     LastUsable - maxEnd : 0));

    /*
     * Requires a fully completed walk with at least one partition found.  A
     * walk that broke early on a read error would have a short extent list,
     * and a short list makes free space look LARGER than it is -- the one
     * direction that could put the target inside a partition.
     */
    if (used != 0u && seen == EntryCount) {
#if NTASI_APPLE_NVME_WRITE_PROBE
        ProbeMediaWrite(Adapter, BlockSize, FirstUsable, LastUsable);
#else
        /*
         * Read-only build: run the selection anyway and publish where it WOULD
         * write, so the choice can be checked against a known partition
         * listing before any build is permitted to write.
         */
        ULONGLONG target;

        (void)ProbeSelectWriteTarget(Adapter, BlockSize, FirstUsable,
                                     LastUsable, &target);
#endif
    }
}

static void
ProbeMediaRead(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter
    )
{
    ULONG blockSize = Adapter->BlockDevice.media.block_size;
    ULONG nonzero = 0;
    ULONG magicLo;
    ULONG magicHi;
    ULONG index;
    int status;

    if (blockSize == 0 || blockSize > sizeof(Adapter->ReadProbeBuffer))
        return;

    status = ntasi_ans_block_read(&Adapter->BlockDevice, 0, 1,
                                  Adapter->ReadProbeBuffer, blockSize);
    AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE, AppleNvmeReadProbeLba0Status,
                        status);
    if (status == NTASI_ANS_BLOCK_OK) {
        for (index = 0; index < blockSize; ++index) {
            if (Adapter->ReadProbeBuffer[index] != 0)
                ++nonzero;
        }
        /* 0xAA55 at 510 on any GPT-partitioned disk (protective MBR). */
        AppleNvmeHvProgress(
            ANS_HV_KIND_READ_PROBE, AppleNvmeReadProbeLba0Signature,
            (int)((ULONG)Adapter->ReadProbeBuffer[510] |
                  ((ULONG)Adapter->ReadProbeBuffer[511] << 8)));
        AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE,
                            AppleNvmeReadProbeLba0Nonzero, (int)nonzero);
    }

    /*
     * LBA 1, not byte 512: the GPT header lives one LOGICAL block in, and this
     * namespace reports 4096-byte blocks.
     */
    status = ntasi_ans_block_read(&Adapter->BlockDevice, 1, 1,
                                  Adapter->ReadProbeBuffer, blockSize);
    AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE, AppleNvmeReadProbeLba1Status,
                        status);
    if (status != NTASI_ANS_BLOCK_OK)
        return;
    magicLo = ProbeLe32(Adapter->ReadProbeBuffer, 0);
    magicHi = ProbeLe32(Adapter->ReadProbeBuffer, 4);
    AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE, AppleNvmeReadProbeLba1MagicLo,
                        (int)magicLo);
    AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE, AppleNvmeReadProbeLba1MagicHi,
                        (int)magicHi);
    /* "EFI PART" little-endian.  Anything else is not a GPT; do not parse it. */
    if (magicLo != 0x20494645u || magicHi != 0x54524150u)
        return;

    {
        ULONGLONG firstUsable =
            ProbeLe64(Adapter->ReadProbeBuffer, APPLE_NVME_GPT_FIRST_USABLE_LBA);
        ULONGLONG lastUsable =
            ProbeLe64(Adapter->ReadProbeBuffer, APPLE_NVME_GPT_LAST_USABLE_LBA);
        ULONGLONG entryLba =
            ProbeLe64(Adapter->ReadProbeBuffer, APPLE_NVME_GPT_ENTRY_LBA);
        ULONG entryCount =
            ProbeLe32(Adapter->ReadProbeBuffer, APPLE_NVME_GPT_ENTRY_COUNT);
        ULONG entrySize =
            ProbeLe32(Adapter->ReadProbeBuffer, APPLE_NVME_GPT_ENTRY_SIZE);

        AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE,
                            AppleNvmeReadProbeGptFirstUsable,
                            (int)(ULONG)firstUsable);
        AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE,
                            AppleNvmeReadProbeGptLastUsable,
                            (int)(ULONG)lastUsable);
        AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE,
                            AppleNvmeReadProbeGptEntryLba,
                            (int)(ULONG)entryLba);
        AppleNvmeHvProgress(ANS_HV_KIND_READ_PROBE,
                            AppleNvmeReadProbeGptEntryCount,
                            (int)((entryCount & 0xffffu) |
                                  ((entrySize & 0xffffu) << 16)));
        /* Overwrites ReadProbeBuffer -- every header field is already copied. */
        ProbeGptLayout(Adapter, blockSize, entryLba, entryCount, entrySize,
                       firstUsable, lastUsable);
    }
}

#include "AppleNvmeM5Sptm.inc"

static BOOLEAN
StartHardware(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter
    )
{
    static const struct ntasi_asc_ops ascOps = {
        CpuRead32, CpuWrite32, MailboxRead32, MailboxRead64, MailboxWrite64,
        DmaBarrier, DmaBarrier, PollPause,
        MailboxReadPair, MailboxWritePair,
    };
    static const struct ntasi_sart_runtime_ops sartOps = {
        SartRead32, SartWrite32, DmaBarrier,
    };
    static const struct ntasi_rtkit_runtime_ops rtkitOps = {
        AllocateRtkitShared, ReleaseRtkitShared, RtkitCrashed,
        AnsReadyToRelease, AnsAfterRelease, RtkitPollIdle,
    };
    static const struct ntasi_ans_pmgr_reset_ops pmgrResetOps = {
        PmgrResetRead32, PmgrResetWrite32, PmgrResetStallUs,
    };
    static const struct ntasi_ans_controller_ops controllerOps = {
        .read32 = NvmeRead32,
        .write32 = NvmeWrite32,
        .dma_read_barrier = DmaBarrier,
        .dma_write_barrier = DmaBarrier,
        .service = NvmeService,
        /*
         * HwPassiveInitialize runs with interrupts enabled, but the adapter
         * is not ready for its ISR to own completion state yet. Poll startup
         * CQEs directly, then install Storport synchronization only after
         * Identify has completed and HardwareReady is about to be published.
         */
        .synchronize = NULL,
    };
    struct apple_nvme_pmgr_context pmgr[APPLE_NVME_PMGR_DOMAIN_COUNT];
    if (Adapter->Profile == AppleNvmeProfileM5Sptm)
        return M5StartHardware(Adapter);
    PCSTR stage = "controller-memory";
    enum apple_nvme_start_stage stageCode = AppleNvmeStartControllerMemory;
    /* Read on the Fail path, which is reachable from stages that run before
     * this is decided; a defined value there is not optional. */
    BOOLEAN ans2ResetAvailable = FALSE;
    int status;

    for (ULONG index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index) {
        pmgr[index].Adapter = Adapter;
        pmgr[index].Domain = (enum ntasi_ans_pmgr_domain_id)index;
    }

    Adapter->Pool.Offset = 0;
    Adapter->Fatal = FALSE;
    Adapter->Stopping = FALSE;
    Adapter->HardwareReady = FALSE;
    /*
     * The inherited-state snapshot describes THIS attempt only. A
     * ScsiRestartAdapter re-entry inherits whatever the previous attempt left
     * behind, and reporting the first attempt's reading against the third
     * attempt's failure would be worse than reporting nothing.
     */
    Adapter->EntrySampled = FALSE;
    Adapter->EntryAscCpuControl = 0;
    Adapter->EntryAscCpuStatus = 0;
    Adapter->EntryAscI2aControl = 0;
    Adapter->EntryAscA2iControl = 0;
    Adapter->EntryNvmeBootStatus = 0;
    Adapter->EntrySartEntryCounts = 0;
    RtlZeroMemory(&Adapter->EntryProbe, sizeof(Adapter->EntryProbe));
    RtlZeroMemory(&Adapter->AfterResetProbe, sizeof(Adapter->AfterResetProbe));
    Adapter->AnsResetEffectMask = 0;
    Adapter->AnsResetProbeFlags = 0;
    Adapter->RtkitBootMode = (ULONG)NTASI_RTKIT_BOOT_MODE_M1N1;
    RtlZeroMemory(Adapter->PmgrPreflightBefore,
                  sizeof(Adapter->PmgrPreflightBefore));
    RtlZeroMemory(Adapter->PmgrPreflightAfter,
                  sizeof(Adapter->PmgrPreflightAfter));
    Adapter->PmgrPreflightBeforeMask = 0;
    Adapter->PmgrPreflightAfterMask = 0;
    Adapter->PmgrPreflightParentOffMask = 0;
    Adapter->PmgrPreflightStatus = AppleNvmePmgrPreflightNotRun;
    Adapter->PmgrPreflightFailedDomain = APPLE_NVME_PMGR_DOMAIN_COUNT;
    /* Per-attempt, like every other inherited-state field: a gate refusal from
     * the first attempt reported against the third attempt's failure would be
     * worse than reporting nothing. */
    Adapter->PmgrGateBlockedMmio = 0;
    Adapter->PmgrGateFirstBlocked = 0;
    /* Re-proved every attempt: the write gate must never survive a start. */
    Adapter->PmgrAllDomainsValidated = FALSE;
    /*
     * Counted, not flagged: StartHardware is re-entered by ScsiRestartAdapter
     * and by HwResetBus, and "failed on the first attempt" and "has been
     * failing on every attempt for an hour" are different problems.
     */
    Adapter->StartTelemetry.start_attempts++;
    Adapter->StartTelemetry.success_marker = 0;
    /*
     * Only the SARTv3 profile can carry PMGR resources and therefore has to
     * prove its domains before touching device MMIO.  T8015/SARTv2 parts have
     * no PMGR _CRS entries and have always assumed powered hardware, so they
     * open both gates here and behave exactly as before.  SARTv3 on firmware
     * that publishes the words as _DSD lands in the first branch below.
     *
     * PmgrAns2Derived is a THIRD case and it opens only the word gate: this
     * driver computed the ps_ans2 address itself (see MapResources), so that
     * one word is provably an ANS domain word and may be read and written even
     * though nothing was validated out of _CRS.  The other three stay NULL and
     * every consumer tests PmgrPowerBase[i] per index, so opening the gate
     * cannot cause a read of a word that was never mapped.
     */
    Adapter->PmgrLayoutValidated =
        (BOOLEAN)(Adapter->Profile != AppleNvmeProfileModernSart3 ||
                  Adapter->PmgrAns2Derived);
    Adapter->PmgrDomainsActive =
        Adapter->Profile != AppleNvmeProfileModernSart3;
    Adapter->AscWarmPath = FALSE;
    Adapter->RtkitBootPath = AppleNvmeRtkitPathNone;
    Adapter->RtkitBootAttempts = 0;
    Adapter->RtkitFirstStatus = 0;
    Adapter->RtkitFirstBootStep = NTASI_RTKIT_BOOT_STEP_IDLE;
    Adapter->Ans2ResetPerformed = FALSE;
    Adapter->Ans2ResetStatus = APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED;
    Adapter->Ans2WordBefore = 0;
    Adapter->Ans2WordAfter = 0;
    Adapter->Ans2WordSettled = 0;
    Adapter->Ans2WordAtBoot = 0;
    Adapter->Ans2SettlePolls = 0;
    Adapter->Ans2SettleStatus = 0;
    Adapter->AscReleaseFlags = 0;
    Adapter->Ans2WordAtGateEntry = 0;
    Adapter->Ans2WordAfterBoot = 0;
    Adapter->Ans2ReleaseGatePolls = 0;
    Adapter->Ans2ReleaseGateStatus = 0;
    Adapter->Ans2PowerOnStatus = APPLE_NVME_ANS2_RESET_NOT_ATTEMPTED;
    Adapter->Ans2GateVa = 0;
    Adapter->Ans2SweepVa = 0;
    Adapter->Ans2GateExtracted = 0;
    Adapter->Ans2SweepWord = 0;
    Adapter->Ans2AfterReleaseVa = 0;
    Adapter->Ans2AfterReleaseWord = 0;
    Adapter->Ans2AfterReleaseExtracted = 0;
    BeginPmgrTelemetry(Adapter, APPLE_NVME_PMGR_DOMAIN_COUNT);
    RtlZeroMemory(&Adapter->AdminMemory, sizeof(Adapter->AdminMemory));
    RtlZeroMemory(&Adapter->IoMemory, sizeof(Adapter->IoMemory));
    RtlZeroMemory(&Adapter->PrpLists, sizeof(Adapter->PrpLists));
    RtlZeroMemory(&Adapter->BlockDevice, sizeof(Adapter->BlockDevice));
    RtlZeroMemory(&Adapter->Controller, sizeof(Adapter->Controller));
    /*
     * AND THE RTKIT RUNTIME.  Its absence here was a reporting defect with
     * real consequences: ntasi_rtkit_runtime_init() zeroes this struct, but it
     * only runs at stage 11.  Any failure BEFORE it -- controller memory, the
     * PMGR validate/sequence, SART init, ASC init, ANS2 power-on, ANS2
     * reset-assert -- left every RTKit-sourced field in the record holding the
     * PREVIOUS attempt's values: rtkit_boot_step, rtkit_messages_*,
     * asc_cpu_control_*, asc_cpu_status_*, rtkit_ap_power_acked.
     *
     * A record that mixes two attempts is worse than one that reports zero,
     * because every field looks equally authoritative.  A stage-9 failure
     * reporting "rtkit_boot_step 3 (wait-HELLO)" from an earlier attempt is
     * indistinguishable from a genuine stage-12 timeout unless `stage` is read
     * first -- and it invites exactly the cross-field reasoning that has now
     * produced two phantom contradictions.
     */
    RtlZeroMemory(&Adapter->Rtkit, sizeof(Adapter->Rtkit));
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4)
        AppleNvmeHvProgress(ANS_HV_KIND_STAGE, AppleNvmeStartControllerMemory, 0);
    if (!AllocateControllerMemory(Adapter)) {
        status = NTASI_ANS_CONTROLLER_ERR_ARGUMENT;
        goto Fail;
    }
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4) {
        static const USHORT offsets[] = {0x4a0, 0x4c0, 0x4e0, 0x540, 0x600,
            0x6c0, 0x8a0, 0xea0, 0x1280, 0x6e0, 0x8c0, 0xec0, 0x15a0, 0x1620, 0x1660};
        Adapter->PmgrDomainsActive = FALSE;
        stage = "J873-PMGR2-preflight";
        stageCode = AppleNvmeStartPmgrPreflight;
        status = NTASI_ANS_PMGR_POWER_ERR_TIMEOUT;
        if (Adapter->J873PmgrBase == NULL)
            goto Fail;
        for (ULONG i = 0; i < RTL_NUMBER_OF(offsets); i++) {
            AppleNvmeHvProgress(ANS_HV_KIND_STAGE, 0xe0, offsets[i]);
            ULONG word = READ_REGISTER_ULONG((volatile ULONG *)(Adapter->J873PmgrBase + offsets[i]));
            AppleNvmeHvProgress(ANS_HV_KIND_STAGE, 0xe1, (int)word);
            if ((word & 0xc00) || !ntasi_ans_pmgr_domain_is_active(word))
                goto Fail;
        }
        Adapter->PmgrDomainsActive = TRUE;
        Adapter->PmgrLayoutValidated = TRUE;
    }

    /*
     * ======================================================================
     * POWER THE ANS DOMAINS BEFORE THE FIRST DEVICE MMIO.  NOT AFTER IT.
     * ======================================================================
     *
     * This is what genpd gives Linux for free.  apple-nvme's three
     * power-domains (ps_ans2, ps_apcie_st_sys, ps_apcie_st1_sys --
     * t602x-nvme.dtsi:37-39) are attached with dev_pm_domain_attach_by_id and
     * DL_FLAG_RPM_ACTIVE (apple.c:1461-1470), so every one of them reads
     * PS_ACTUAL == ACTIVE before the probe body executes a single load.  The
     * SART is a consumer of ps_ans2 too (t602x-nvme.dtsi:25), and so is the
     * ASC mailbox (:18).
     *
     * THIS DRIVER USED TO DO IT IN THE WRONG ORDER, and one profile hid it.
     * The bring-up sequence ran only when firmware published the PMGR words as
     * _CRS; on the _DSD firmware this machine actually runs, the code simply
     * asserted `PmgrDomainsActive = TRUE` on a "platform contract" and went
     * straight to SART-init.  The ps_ans2 power-on that DID exist ran at stage
     * "ANS2-power-on", 150 lines later, after SART, ASC and the entry probe had
     * all already issued MMIO -- and only on the cold path.
     *
     * MEASURED 2026-08-01, `ans-live` profile (Mu's AppleNANDStorageDxe
     * disabled): synchronous external abort, ESR 0x92000010, FAR 0x34bc50010 =
     * SART base + 0x10, on the first SART entry read.  The "contract" was never
     * iBoot's -- it was Mu's ANS DXE, which powered the domains as a side
     * effect of quiescing the coprocessor.  Remove the DXE and the assumption
     * evaporates, exactly as it would on any machine that had not run it.
     *
     * So both paths now converge on the same three steps, in genpd's order and
     * before anything touches an aperture: validate the four addresses, read
     * the domains (a PMGR read cannot fault), bring them up parent-first, and
     * read them again.  If any refuses, this fails closed at a named stage
     * with the domain word in the record instead of aborting the machine.
     */
    if (Adapter->Profile == AppleNvmeProfileModernSart3 &&
        !Adapter->PmgrResourcesPresent && !Adapter->PmgrAns2Derived) {
        /*
         * NOTHING IS MAPPED AT ALL -- not from _CRS, and the derivation was
         * refused (wrong SoC fingerprint, or both mappers returned NULL).
         * There is no word to read and none to write, so the domains can be
         * neither checked nor powered.
         *
         * THIS NOW FAILS CLOSED, and the reversal is deliberate.
         *
         * The previous build proceeded here on the argument that refusing
         * would turn an unmappable-page firmware into a dead controller on
         * machines where something else genuinely did power ANS.  That
         * argument weighs a RECOVERABLE loss (this device fails to start; the
         * record says exactly why; Windows boots) against an UNRECOVERABLE one
         * (synchronous external abort inside a boot-start miniport: the boot
         * dies, no telemetry is ever written, and the next diagnosis costs
         * another boot).  It got the weighing backwards.  It is also the
         * precise shape of the assumption that cost 2026-08-01: "something
         * else powered ANS" was true only because Mu's ANS DXE was running,
         * and `ans-live` exists to remove that DXE.
         *
         * The condition is not reachable on the measured J414s: the ps_ans2
         * page is derived from compiled-in constants gated on the ASC
         * aperture SoC fingerprint, and MmMapIoSpace backs it when
         * StorPortGetDeviceBase refuses.  ans2_derive_status names which of
         * the two escapes fired if it ever is.
         */
        Adapter->PmgrPreflightStatus = AppleNvmePmgrPreflightNoWords;
        Adapter->PmgrPreflightFailedDomain = APPLE_NVME_PMGR_DOMAIN_COUNT;
        stage = "PMGR-preflight";
        stageCode = AppleNvmeStartPmgrPreflight;
        status = APPLE_NVME_PMGR_STATUS_NO_WORDS;
        ANS_LOG("FATAL PMGR bring-up IMPOSSIBLE: no _CRS resources and no "
                "derived page (derive-status=%lu, soc=%s, asc=%08llx%08llx).  "
                "There is no PMGR word to read, so no ANS domain can be "
                "PROVEN powered -- refusing to issue ASC/SART/NVMe MMIO.  "
                "That load is a synchronous external abort on an unpowered "
                "domain, which kills the boot and writes no record; failing "
                "the adapter here at least leaves one\n",
                Adapter->Ans2DeriveStatus,
                Adapter->PmgrSoc != NULL ? Adapter->PmgrSoc->name :
                    "UNKNOWN -- add a row to ntasi_ans_pmgr_soc_layouts[]",
                (ULONGLONG)(Adapter->AscAperturePhysical >> 32),
                (ULONGLONG)(Adapter->AscAperturePhysical & 0xffffffffu));
        goto Fail;
    } else if (Adapter->Profile == AppleNvmeProfileModernSart3) {
        static const struct ntasi_ans_pmgr_sequence_ops pmgrSequenceOps = {
            PmgrSequenceDomain, PmgrSequenceBegin, PmgrSequenceDone,
        };
        unsigned int failedStep = 0;
        ULONG index;

        /*
         * Validate the addresses before the first write.  A wrong PMGR block
         * base does not fail safely: base+0x1a0/0x1a8 in the neighbouring
         * `pmgr` block are ps_dcs_09/ps_dcs_10, always-on DRAM controller
         * power-state words.  Refuse rather than power-manage memory.
         *
         * On the DERIVED path this is close to a tautology -- MapResources
         * computed all four addresses from ntasi_ans_pmgr_power_sequence[]
         * itself -- and that is the point: it is the same gate, so passing it
         * is what licenses PmgrAllDomainsValidated and therefore what lets the
         * bring-up sequence write the other three words at all.
         */
        stage = "PMGR-resource-validate";
        stageCode = AppleNvmeStartPmgrValidate;
        /*
         * REACHABLE ONLY VIA _CRS, AND IT MUST NOT DEREFERENCE NULL.
         *
         * The derived path cannot get here without a layout -- the derivation
         * is gated on one.  The _CRS path can: firmware may hand over four
         * well-formed PMGR addresses on an ASC aperture this driver has never
         * measured.  There is then nothing to judge them against, so refuse
         * before the diagnostics (which quote soc->block_base and soc->name)
         * run at all.
         */
        if (Adapter->PmgrSoc == NULL) {
            Adapter->PmgrPreflightStatus = AppleNvmePmgrPreflightNoWords;
            Adapter->PmgrPreflightFailedDomain = APPLE_NVME_PMGR_DOMAIN_COUNT;
            status = APPLE_NVME_PMGR_STATUS_NO_WORDS;
            ANS_LOG("FATAL PMGR layout unjudgeable: firmware published PMGR "
                    "words but ASC aperture %08llx%08llx matches no SoC layout "
                    "this driver has measured, so no address can be proven to "
                    "be an ANS domain word.  Add a row to "
                    "ntasi_ans_pmgr_soc_layouts[]\n",
                    (ULONGLONG)(Adapter->AscAperturePhysical >> 32),
                    (ULONGLONG)(Adapter->AscAperturePhysical & 0xffffffffu));
            goto Fail;
        }
        status = ntasi_ans_pmgr_validate_layout(
            Adapter->PmgrPowerPhysical, APPLE_NVME_PMGR_DOMAIN_COUNT,
            Adapter->PmgrSoc, &failedStep);
        if (status != NTASI_ANS_PMGR_LAYOUT_OK) {
            ULONGLONG expected = Adapter->PmgrSoc->block_base +
                (failedStep < APPLE_NVME_PMGR_DOMAIN_COUNT ?
                 Adapter->PmgrSoc->offset[
                     ntasi_ans_pmgr_power_sequence[failedStep].domain] : 0);

            ANS_LOG("FATAL PMGR resource layout rejected: status=%d step=%u "
                    "domain=%s expected=%08llx%08llx actual=%08llx%08llx -- "
                    "the addresses do not describe the %s pmgr ANS domains; "
                    "refusing to write any PMGR word\n",
                    status, failedStep,
                    failedStep < APPLE_NVME_PMGR_DOMAIN_COUNT ?
                        ntasi_ans_pmgr_power_sequence[failedStep].adt_name :
                        "n/a",
                    (ULONGLONG)(expected >> 32),
                    (ULONGLONG)(expected & 0xffffffffu),
                    (ULONGLONG)(failedStep < APPLE_NVME_PMGR_DOMAIN_COUNT ?
                        Adapter->PmgrPowerPhysical[
                            ntasi_ans_pmgr_power_sequence[failedStep].domain]
                            >> 32 : 0),
                    (ULONGLONG)(failedStep < APPLE_NVME_PMGR_DOMAIN_COUNT ?
                        Adapter->PmgrPowerPhysical[
                            ntasi_ans_pmgr_power_sequence[failedStep].domain]
                            & 0xffffffffu : 0),
                    Adapter->PmgrSoc->name);
            goto Fail;
        }
        /* The words are provably this SoC's ANS domain words. */
        Adapter->PmgrLayoutValidated = TRUE;
        /* ... and THAT is what licenses writing the required ones, not just
         * ANS2.  Domains the SoC marks ABSENT or ADVISORY are never written
         * regardless -- see ntasi_ans_pmgr_power_on_sequence(). */
        Adapter->PmgrAllDomainsValidated = TRUE;

        /*
         * READ BEFORE WRITE, AND BEFORE ANY APERTURE.  This is the sample that
         * would have turned the `ans-live` abort into a one-line record.
         */
        stage = "PMGR-preflight";
        stageCode = AppleNvmeStartPmgrPreflight;
        Adapter->PmgrPreflightBeforeMask =
            PmgrPreflight(Adapter, Adapter->PmgrPreflightBefore,
                          &Adapter->PmgrPreflightParentOffMask);
        /* Which domains firmware left ACTIVE, and which have a parent off.
         * The per-domain ANS_LOG below says the same thing but is unreadable
         * on this platform (KdDebuggerEnabled=0). */
        AppleNvmeHvProgress(ANS_HV_KIND_PREFLGHT, 0,
                            (int)(ULONG)(Adapter->PmgrPreflightBeforeMask |
                                         (Adapter->PmgrPreflightParentOffMask
                                          << 16)));
        for (index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index)
            ANS_LOG("PMGR pre-flight %s: word=%08lx PS_ACTUAL=%lx "
                    "PS_TARGET=%lx bit11=%u (%s)\n",
                    ntasi_ans_pmgr_power_sequence[index].adt_name,
                    Adapter->PmgrPreflightBefore[
                        ntasi_ans_pmgr_power_sequence[index].domain],
                    (Adapter->PmgrPreflightBefore[
                        ntasi_ans_pmgr_power_sequence[index].domain] &
                     NTASI_ANS_PMGR_ACTUAL_MASK) >> 4,
                    Adapter->PmgrPreflightBefore[
                        ntasi_ans_pmgr_power_sequence[index].domain] &
                        NTASI_ANS_PMGR_TARGET_MASK,
                    (Adapter->PmgrPreflightBefore[
                        ntasi_ans_pmgr_power_sequence[index].domain] &
                     NTASI_ANS_PMGR_PARENT_OFF) ? 1u : 0u,
                    (Adapter->PmgrPreflightBeforeMask &
                     (1u << ntasi_ans_pmgr_power_sequence[index].domain)) ?
                        "ACTIVE on arrival" :
                        "NOT ACTIVE -- this driver must bring it up");

        stage = "PMGR-power-on-sequence";
        stageCode = AppleNvmeStartPmgrSequence;
        status = ntasi_ans_pmgr_power_on_sequence(
            &pmgrResetOps, &pmgrSequenceOps, Adapter->PmgrSoc, pmgr,
            APPLE_NVME_POLL_LIMIT, &failedStep);
        if (status != NTASI_ANS_PMGR_POWER_OK) {
            stageCode = PmgrStageCodeForStep(failedStep);
            Adapter->PmgrPreflightStatus = AppleNvmePmgrPreflightPowerOnFailed;
            Adapter->PmgrPreflightFailedDomain =
                failedStep < APPLE_NVME_PMGR_DOMAIN_COUNT ?
                    (ULONG)ntasi_ans_pmgr_power_sequence[failedStep].domain :
                    APPLE_NVME_PMGR_DOMAIN_COUNT;
            Adapter->PmgrPreflightAfterMask =
                PmgrPreflight(Adapter, Adapter->PmgrPreflightAfter,
                              &Adapter->PmgrPreflightParentOffMask);
            ANS_LOG("FATAL PMGR power-on stopped at step=%u domain=%s "
                    "status=%d word=%08lx bit11=%u -- not touching "
                    "SART/ASC/RTKit/NVMe MMIO on an unpowered domain (that "
                    "load is a synchronous external abort, not an error "
                    "return)\n",
                    failedStep,
                    failedStep < APPLE_NVME_PMGR_DOMAIN_COUNT ?
                        ntasi_ans_pmgr_power_sequence[failedStep].adt_name :
                        "n/a",
                    status,
                    Adapter->PmgrPreflightFailedDomain <
                        APPLE_NVME_PMGR_DOMAIN_COUNT ?
                        Adapter->PmgrPreflightAfter[
                            Adapter->PmgrPreflightFailedDomain] : 0,
                    (Adapter->PmgrPreflightParentOffMask != 0) ? 1u : 0u);
            goto Fail;
        }

        /*
         * READ AGAIN, AND GATE ON THE READING.  The sequence returning OK is
         * its own report; this is the independent confirmation, and it is what
         * PmgrDomainsActive is finally set from.  A domain that reports OK and
         * does not read ACTIVE must never open the MMIO gate.
         */
        stage = "PMGR-preflight";
        stageCode = AppleNvmeStartPmgrPreflight;
        Adapter->PmgrPreflightAfterMask =
            PmgrPreflight(Adapter, Adapter->PmgrPreflightAfter,
                          &Adapter->PmgrPreflightParentOffMask);
        for (index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index) {
            if ((Adapter->PmgrPreflightAfterMask & (1u << index)) != 0)
                continue;
            /*
             * A domain the SoC does not HAVE cannot read ACTIVE.
             *
             * ABSENT means there is no such power domain on this silicon:
             * ntasi_ans_pmgr_validate_layout() requires its address to be 0,
             * PmgrPowerBase[] is therefore NULL, and PmgrPreflight() samples
             * it as the literal word 0.  Demanding that a register which does
             * not exist reads ACTIVE is not a safety property, it is an
             * unsatisfiable one -- MEASURED on J813 2026-08-14, where fixing
             * the auto-PM predicate simply moved the refusal from
             * APCIE_ST_SYS (domain 2) to APCIE_ST1_SYS (domain 3, which T8142
             * does not have) with status -21.
             *
             * This is NOT the "skip everything that is not REQUIRED" change
             * that was measured wrong on the same day.  ADVISORY domains
             * still exist, are still read, and must still satisfy the
             * predicate below -- only nonexistent ones are skipped, and only
             * because the layout validator has already proven they are
             * nonexistent.
             */
            if (Adapter->PmgrSoc != NULL &&
                Adapter->PmgrSoc->policy[index] ==
                    NTASI_ANS_PMGR_POLICY_ABSENT) {
                ANS_LOG("PMGR pre-flight: domain %lu is ABSENT on %s -- no "
                        "such register, not required to read ACTIVE\n",
                        index, Adapter->PmgrSoc->name);
                continue;
            }
            /*
             * DO NOT relax this gate to skip non-REQUIRED domains.  That was
             * tried and MEASURED on J813 2026-08-14: the start proceeded
             * straight into "Exception taken from EL1t / ESR 0x92000410
             * EC=0x24 DABORT_LOWER, FAR 0x485cc1210" plus an SError, and it
             * killed the boot.
             *
             * What that abort actually was, established offline afterwards:
             * NOT an unpowered domain.  T8142 DELETED the ANS2-era registers
             * at +0x1210 (MAX_PEND_CMDS, now IOQA in a separate secure BAR),
             * +0x24908 (LINEAR_SQ_CTRL) and +0x24008, and SampleAnsProbe()
             * reads all three.  m1n1 src/nvme.c:714-722 documents the same
             * fabric abort.  The ESR says WnR=0 -- a probe READ, not a
             * bring-up write -- and BOOT_STATUS at +0x1300 answered first,
             * which a power-gated aperture would not have done.
             *
             * So the gate was stopping the driver short of a probe that reads
             * registers this SoC does not have.  The domain that tripped it
             * (APCIE_SYS_ST, 0x1000030F) is auto-PM and IS active by Linux's
             * own definition -- see ntasi_ans_pmgr_domain_is_active(), which
             * is what the mask above is now built from.  Keep this loop
             * fail-closed on the corrected predicate; port the register
             * contract instead.
             */
            Adapter->PmgrPreflightStatus = AppleNvmePmgrPreflightNotActive;
            Adapter->PmgrPreflightFailedDomain = index;
            status = NTASI_ANS_PMGR_POWER_ERR_TIMEOUT;
            stageCode = PmgrStageCodeForStep(index);
            ANS_LOG("FATAL PMGR pre-flight REFUSES the MMIO gate: domain %lu "
                    "reads %08lx (PS_ACTUAL=%lx, PS_TARGET=%lx, bit11=%u) "
                    "after a power-on that reported success.  Refusing to "
                    "issue SART/ASC/NVMe MMIO -- that read would be a "
                    "synchronous external abort with no record, which is what "
                    "the `ans-live` profile cost on 2026-08-01\n",
                    index, Adapter->PmgrPreflightAfter[index],
                    (Adapter->PmgrPreflightAfter[index] &
                     NTASI_ANS_PMGR_ACTUAL_MASK) >> 4,
                    Adapter->PmgrPreflightAfter[index] &
                        NTASI_ANS_PMGR_TARGET_MASK,
                    (Adapter->PmgrPreflightAfter[index] &
                     NTASI_ANS_PMGR_PARENT_OFF) ? 1u : 0u);
            goto Fail;
        }
        Adapter->PmgrPreflightStatus = AppleNvmePmgrPreflightOk;
        Adapter->PmgrPreflightFailedDomain = APPLE_NVME_PMGR_DOMAIN_COUNT;
        /* Every domain is ACTIVE, by measurement: device MMIO is now safe. */
        Adapter->PmgrDomainsActive = TRUE;
        ANS_LOG("PMGR sequence complete: every REQUIRED ANS domain of %u reads "
                "PS_ACTUAL ACTIVE (mask %08lx, was %08lx on arrival); "
                "ASC/SART/NVMe MMIO is now permitted\n",
                (ULONG)APPLE_NVME_PMGR_DOMAIN_COUNT,
                Adapter->PmgrPreflightAfterMask,
                Adapter->PmgrPreflightBeforeMask);
    }

    stage = "SART-init";
    stageCode = AppleNvmeStartSartInit;
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4)
        AppleNvmeHvProgress(ANS_HV_KIND_STAGE, stageCode, 0);
    ANS_LOG("stage %s (SARTv%d)\n", stage,
            (int)Adapter->SartParams->gen);
    status = ntasi_sart_runtime_init(&Adapter->Sart, Adapter->SartParams,
                                     &sartOps, Adapter);
    if (status != NTASI_SART_RUNTIME_OK)
        goto Fail;
    stage = "ASC-init";
    stageCode = AppleNvmeStartAscInit;
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4)
        AppleNvmeHvProgress(ANS_HV_KIND_STAGE, stageCode, 0);
    ANS_LOG("stage %s\n", stage);
    status = ntasi_asc_init_variant(&Adapter->Asc, &ascOps, Adapter->AscHw,
                                    Adapter, APPLE_NVME_POLL_LIMIT);
    if (status != NTASI_ASC_OK)
        goto Fail;
    /*
     * SAMPLE THE INHERITED STATE, once, before anything below perturbs it.
     *
     * This is the earliest point at which all four registers are reachable:
     * the PMGR gate is open, the SART runtime has read its 16 entries, and the
     * ASC transport knows its mailbox layout -- and it is still BEFORE
     * ASC-cold-stop touches the run bit and before ntasi_rtkit_runtime_boot()
     * sets it again.
     *
     * Without this snapshot the failure-time values cannot be read at all.
     * `asc_cpu_control` is 0x10 at every RTKit-boot failure because this
     * driver set that bit; `nvme_boot_status` reading NTASI_ANS_BOOT_STATUS_OK
     * may be this boot's achievement or residue from iBoot's own ANS bring-up,
     * and those imply opposite diagnoses. Reads only -- nothing here writes.
     */
    /*
     * ONE SAMPLING FUNCTION, TWO MOMENTS.  The v2/v3 entry fields are now
     * assigned FROM the probe rather than read separately, so the record can
     * never publish an entry value that the reset-effect mask was not computed
     * against -- the exact class of defect that put pmgr_ans2_word_at_boot
     * beyond trust.
     */
    SampleAnsProbe(Adapter, &Adapter->EntryProbe);
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4)
        AppleNvmeHvProgress(ANS_HV_KIND_STAGE, 0xe2, 0);
    Adapter->AnsResetProbeFlags |= APPLE_NVME_ANS_PROBE_FLAG_ENTRY_SAMPLED;
    Adapter->EntryAscCpuControl = Adapter->EntryProbe.AscCpuControl;
    Adapter->EntryAscCpuStatus = Adapter->EntryProbe.AscCpuStatus;
    Adapter->EntryAscI2aControl = Adapter->EntryProbe.AscI2aControl;
    Adapter->EntryAscA2iControl = Adapter->EntryProbe.AscA2iControl;
    Adapter->EntryNvmeBootStatus = Adapter->EntryProbe.NvmeBootStatus;
    Adapter->EntrySartEntryCounts =
        ((ULONG)Adapter->Sart.protected_entries << 16) |
        (ULONG)Adapter->Sart.used_entries;
    Adapter->EntrySampled = TRUE;
    ANS_LOG("ANS state as inherited: ASC CPU_CONTROL=%08lx (run bit %s) "
            "CPU_STATUS=%08lx (%s) A2I=%08lx I2A=%08lx (%s) BOOT_STATUS=%08lx "
            "(%s) SART=%lu armed/%lu protected\n",
            Adapter->EntryAscCpuControl,
            (Adapter->EntryAscCpuControl & NTASI_ASC_CPU_CONTROL_START) ?
                "SET -- handed over RUNNING" : "clear -- handed over halted",
            Adapter->EntryAscCpuStatus,
            (Adapter->EntryAscCpuStatus & NTASI_ASC_CPU_STATUS_RUNNING) ?
                "RUNNING" : "not running",
            Adapter->EntryAscA2iControl,
            Adapter->EntryAscI2aControl,
            (Adapter->EntryAscI2aControl & NTASI_ASC_MBOX_CONTROL_EMPTY) ?
                "empty" : "HAS UNREAD MESSAGES",
            Adapter->EntryNvmeBootStatus,
            Adapter->EntryNvmeBootStatus == NTASI_ANS_BOOT_STATUS_OK ?
                "already OK -- inherited, not earned" : "not booted",
            (ULONG)Adapter->Sart.used_entries,
            (ULONG)Adapter->Sart.protected_entries);

    /*
     * ======================================================================
     * THE TWO BRING-UP SHAPES, and why there are exactly two.
     * ======================================================================
     *
     * Linux apple_nvme_reset_work() branches on ONE question -- is the
     * coprocessor's CPU running? (drivers/nvme/host/apple.c:1100):
     *
     *   RUNNING  -> apple_rtkit_wake()  (apple.c:1120).  The run bit is never
     *               touched: rtkit.c:920-941 only sends
     *               SET_IOP_PWR_STATE(INIT) and waits for the HELLO the live
     *               firmware answers with.
     *   HALTED   -> reset_control_assert -> apple_rtkit_reinit ->
     *               reset_control_deassert -> writel(RUN) -> apple_rtkit_boot
     *               (apple.c:1103-1118).  THE RESET IS NOT OPTIONAL; there is
     *               no path in that driver that sets RUN without it.  m1n1
     *               agrees from the other side: every teardown is rtkit_sleep()
     *               immediately followed by pmgr_reset(die,"ANS"/"ANS2")
     *               (src/nvme.c:414-416, 499-501), so the block its next
     *               nvme_init() releases has always been reset since it stopped.
     *
     * WHAT THIS DRIVER USED TO DO, and why it produced the stage-12 -22:
     * it unconditionally hard-stopped the coprocessor and then set RUN with no
     * reset -- a third shape that appears in neither reference.  Against an
     * inherited-RUNNING ANS that destroys a working warm path and cannot undo
     * it; against an inherited-HALTED ANS it is the cold path minus the only
     * step that makes a halted core restart.  The J414s measurement is exactly
     * the latter: A2I control 0x00100101 = FIFOCNT 1, WPTR 1, RPTR 0 (our one
     * INIT message queued and never read) with I2A EMPTY and WPTR = RPTR = 0.
     * The IOP never executed an instruction.
     *
     * ASC-cold-stop therefore now runs ONLY as part of the reset bracket, and
     * only when a reset is actually available to undo it.
     */
    ans2ResetAvailable =
        (BOOLEAN)(Adapter->Profile == AppleNvmeProfileModernSart3 &&
                  PmgrResetWordUsable(Adapter, NTASI_ANS_PMGR_DOMAIN_ANS2));
    /*
     * PmgrResetWordUsable() is an AND of two independent facts, and when it
     * says no the record has to say which one.  bit0 = the word is mapped,
     * bit1 = the layout gate is open.
     */
    Adapter->PmgrWordUsable =
        (Adapter->PmgrPowerBase[NTASI_ANS_PMGR_DOMAIN_ANS2] != NULL ? 1u : 0u) |
        (Adapter->PmgrLayoutValidated ? 2u : 0u);
    Adapter->AscWarmPath = (BOOLEAN)ntasi_asc_cpu_running(&Adapter->Asc);
    /*
     * ======================================================================
     * THE THIRD SHAPE: ADOPT AN INHERITED, ALREADY-BOOTED SESSION.
     * ======================================================================
     *
     * Both reference shapes end in a wait for HELLO. Measured on J414s
     * 2026-08-03, neither can ever get one on this handoff:
     *
     *   WAKE  -> -22 ERR_TIMEOUT. The firmware never slept, so
     *            SET_IOP_PWR_STATE(INIT) has nothing to wake.
     *   COLD  -> -22 ERR_TIMEOUT after the full 2,000,000-poll budget, and
     *            ans_reset_effect_mask == 0xf says why: the ps_ans2 reset moved
     *            all four ASC registers and NOT ONE of the six NVMe registers.
     *            The ANS CPU was never reset, so its firmware never re-ran its
     *            boot, so it never introduces itself.
     *
     * The coprocessor is not dead -- it answered a crashlog buffer request
     * naming an IOVA it still held from Mu's session. It simply has a live
     * RTKit session with the previous owner and nothing to say to a new one.
     *
     * BOOT_STATUS == 0xDE71CE55 is deliberately NOT the trigger on its own.
     * The same measurement that motivates this path also proved that register
     * survives the reset untouched, so it is stale by construction and cannot
     * by itself testify that anything booted. It is used only in conjunction
     * with a run bit that is set RIGHT NOW, which is a live fact: together they
     * say "a coprocessor is executing, and the NVMe front end it presents is
     * the one a previous owner brought up".
     */
    if (Adapter->Profile != AppleNvmeProfileJ873Sart4 && Adapter->AscWarmPath &&
        Adapter->EntryNvmeBootStatus == NTASI_ANS_BOOT_STATUS_OK) {
        Adapter->RtkitBootPath = AppleNvmeRtkitPathAdoptLive;
        ANS_LOG("bring-up path ADOPT-LIVE: ASC CPU_CONTROL run bit is SET and "
                "BOOT_STATUS reads %08lx, so a previous owner's firmware is "
                "executing and its NVMe front end is already up.  RTKit boot is "
                "SKIPPED ENTIRELY -- no wake, no reset, no HELLO wait -- because "
                "a coprocessor that never restarts never sends HELLO, and both "
                "reference shapes end in waiting for one.  On Apple ANS, RTKit "
                "is only the boot/power channel: I/O is doorbells plus NVMMU, "
                "and the queues below are this driver's own DMA, never the "
                "inherited ones\n",
                Adapter->EntryNvmeBootStatus);
        stage = "RTKit-init";
        stageCode = AppleNvmeStartRtkitInit;
        ntasi_rtkit_runtime_release_buffers(&Adapter->Rtkit);
        status = ntasi_rtkit_runtime_init(&Adapter->Rtkit, &Adapter->Asc,
                                          &rtkitOps, Adapter,
                                          APPLE_NVME_POLL_LIMIT);
        if (status != NTASI_RTKIT_RUNTIME_OK)
            goto Fail;
        /*
         * The mailbox view is initialised so the service path has somewhere to
         * put later traffic, but no boot is performed and the run bit is never
         * touched. The record must not claim a boot that did not happen, so
         * boot_mode stays at its entry value and RtkitBootAttempts stays 0.
         */
        Adapter->RtkitBootAttempts = 0;
        goto AdoptedLiveSession;
    }
    if (Adapter->AscWarmPath) {
        Adapter->RtkitBootPath = AppleNvmeRtkitPathWarm;
        ANS_LOG("bring-up path WARM: the coprocessor is already executing, so "
                "it is woken with SET_IOP_PWR_STATE(INIT) and its run bit is "
                "NEVER cleared (apple.c:1119-1121, m1n1 rtkit.c:677-683).  "
                "Hard-stopping a live IOP is not something either reference "
                "does and cannot be undone without the ps_ans2 reset\n");
    } else {
        Adapter->RtkitBootPath = ans2ResetAvailable ?
            AppleNvmeRtkitPathColdReset : AppleNvmeRtkitPathColdNoReset;
        ANS_LOG("bring-up path COLD: the coprocessor was handed over halted; "
                "ps_ans2 reset %s (derived=%u base=%p)\n",
                ans2ResetAvailable ? "WILL run, as apple.c:1103-1113 requires" :
                    "IS NOT AVAILABLE -- setting the run bit on a core that "
                    "was never reset is not a documented way to restart ANS "
                    "in either reference, and is expected to time out at "
                    "wait-HELLO",
                Adapter->PmgrAns2Derived ? 1u : 0u,
                (PVOID)Adapter->PmgrPowerBase[NTASI_ANS_PMGR_DOMAIN_ANS2]);
    }

    /*
     * Attempt 1.  On the cold path the reset brackets ntasi_rtkit_runtime_init,
     * exactly as apple_rtkit_reinit() sits between assert and deassert.
     */
    if (!Adapter->AscWarmPath && ans2ResetAvailable) {
        /*
         * THE genpd BARRIER LINUX GETS FOR FREE, AND WE WERE SKIPPING.
         *
         * In Linux the ANS2 domain is a generic_pm_domain whose ->power_on is
         * apple_pmgr_ps_power_on (pmdomain/apple/pmgr-pwrstate.c:143-146) ->
         * apple_pmgr_ps_set(genpd, APPLE_PMGR_PS_ACTIVE, auto_enable=true),
         * and that function does three things we did not (pmgr-pwrstate.c:
         * 92-124):
         *   1. writes PS_TARGET = ACTIVE with DEV_DISABLE, PS_RESET,
         *      AUTO_ENABLE and the sticky FLAGS all cleared;
         *   2. BLOCKS on regmap_read_poll_timeout_atomic() until
         *      PS_ACTUAL == ACTIVE, budget APPLE_PMGR_PS_SET_TIMEOUT = 100 us;
         *   3. sets APPLE_PMGR_AUTO_ENABLE.
         * genpd runs all of it before the consumer's probe is ever entered
         * (dev_pm_domain_attach_by_id + DL_FLAG_RPM_ACTIVE, apple.c:1461-1470),
         * so apple-nvme touches no ANS register until PS_ACTUAL reads ACTIVE.
         *
         * Our derived path skipped it entirely: ntasi_ans_pmgr_power_on_sequence
         * is gated on PmgrResourcesPresent, which is FALSE whenever the words
         * were derived.  So we reset and released a domain nothing had ever
         * driven to ACTIVE and waited on -- which is exactly the measured
         * PS_ACTUAL 0x3 at the release with ACTIVE before and after.
         *
         * ntasi_ans_pmgr_power_on() already implements precisely
         * apple_pmgr_ps_set(ACTIVE, auto_enable=true), poll and AUTO_ENABLE
         * included.  It reports ALREADY_ACTIVE without writing when the domain
         * is steady, so on a healthy boot this is a read and nothing else.
         */
        stage = "ANS2-power-on";
        stageCode = AppleNvmeStartPmgrAns2;
        BeginPmgrTelemetry(Adapter, NTASI_ANS_PMGR_DOMAIN_ANS2);
        status = ntasi_ans_pmgr_power_on(&pmgrResetOps,
                                         &pmgr[NTASI_ANS_PMGR_DOMAIN_ANS2],
                                         APPLE_NVME_PMGR_SETTLE_POLLS);
        Adapter->Ans2PowerOnStatus = status;
        Adapter->AscReleaseFlags |= APPLE_NVME_RELEASE_FLAG_POWER_ON_RAN;
        ANS_LOG("ANS2 power-on (genpd apple_pmgr_ps_set(ACTIVE, auto) "
                "equivalent): status=%d (%s)\n", status,
                status == NTASI_ANS_PMGR_POWER_OK_ALREADY_ACTIVE ?
                    "already steady-ACTIVE, no write issued" :
                    (status == NTASI_ANS_PMGR_POWER_OK ?
                         "driven to ACTIVE and AUTO_ENABLE set" :
                         "FAILED to reach ACTIVE"));
        if (status != NTASI_ANS_PMGR_POWER_OK &&
            status != NTASI_ANS_PMGR_POWER_OK_ALREADY_ACTIVE)
            goto Fail;

        stage = "ANS2-reset-assert";
        stageCode = AppleNvmeStartPmgrAssert;
        status = Ans2ResetAssert(Adapter, &pmgrResetOps,
                                 &pmgr[NTASI_ANS_PMGR_DOMAIN_ANS2]);
        if (status != NTASI_ANS_PMGR_RESET_OK)
            goto Fail;
    }
    stage = "RTKit-init";
    stageCode = AppleNvmeStartRtkitInit;
    /*
     * apple_rtkit_reinit() FREES THE FOUR SHARED BUFFERS (rtkit.c:745-748)
     * before it restarts the mailbox.  ntasi_rtkit_runtime_init() overwrites
     * the whole runtime struct, which DROPS those descriptors rather than
     * releasing them -- harmless on the first attempt, a leak and a stale
     * device address on any later one.  Releasing first makes the two match.
     * It is a no-op when nothing was ever allocated.
     */
    ntasi_rtkit_runtime_release_buffers(&Adapter->Rtkit);
    status = ntasi_rtkit_runtime_init(&Adapter->Rtkit, &Adapter->Asc,
                                      &rtkitOps, Adapter,
                                      APPLE_NVME_POLL_LIMIT);
    if (status != NTASI_RTKIT_RUNTIME_OK)
        goto Fail;
    if (!Adapter->AscWarmPath && ans2ResetAvailable) {
        stage = "ANS2-reset-deassert";
        stageCode = AppleNvmeStartPmgrDeassert;
        status = Ans2ResetDeassert(Adapter, &pmgrResetOps,
                                   &pmgr[NTASI_ANS_PMGR_DOMAIN_ANS2]);
        if (status != NTASI_ANS_PMGR_RESET_OK)
            goto Fail;
    }
    /*
     * THE SECOND HALF OF THE RESET PROBE.
     *
     * Taken HERE and nowhere else: after the deassert has completed and before
     * a single bit of the run bit has been written, so nothing in the delta
     * can be attributed to this driver starting the core.  It runs on every
     * path, including the ones where no reset was available -- a probe that
     * only ran when the reset ran could never produce the control case.
     */
    SampleAnsProbe(Adapter, &Adapter->AfterResetProbe);
    Adapter->AnsResetProbeFlags |= APPLE_NVME_ANS_PROBE_FLAG_AFTER_SAMPLED;
    if (Adapter->Ans2ResetPerformed)
        Adapter->AnsResetProbeFlags |= APPLE_NVME_ANS_PROBE_FLAG_RESET_RAN;
    Adapter->AnsResetEffectMask =
        AnsProbeEffectMask(&Adapter->EntryProbe, &Adapter->AfterResetProbe);
    ANS_LOG("ans2-reset effect: mask=%08lx (asc=%08lx nvme=%08lx) reset-ran=%u "
            "-- CPU_CONTROL %08lx->%08lx CPU_STATUS %08lx->%08lx "
            "A2I %08lx->%08lx I2A %08lx->%08lx BOOT_STATUS %08lx->%08lx "
            "CC %08lx->%08lx CSTS %08lx->%08lx LINEAR_SQ %08lx->%08lx "
            "UNKNOWN_CTRL %08lx->%08lx MAX_PEND %08lx->%08lx (%s)\n",
            Adapter->AnsResetEffectMask,
            Adapter->AnsResetEffectMask & APPLE_NVME_ANS_PROBE_ASC_MASK,
            Adapter->AnsResetEffectMask & APPLE_NVME_ANS_PROBE_NVME_MASK,
            Adapter->Ans2ResetPerformed ? 1u : 0u,
            Adapter->EntryProbe.AscCpuControl,
            Adapter->AfterResetProbe.AscCpuControl,
            Adapter->EntryProbe.AscCpuStatus,
            Adapter->AfterResetProbe.AscCpuStatus,
            Adapter->EntryProbe.AscA2iControl,
            Adapter->AfterResetProbe.AscA2iControl,
            Adapter->EntryProbe.AscI2aControl,
            Adapter->AfterResetProbe.AscI2aControl,
            Adapter->EntryProbe.NvmeBootStatus,
            Adapter->AfterResetProbe.NvmeBootStatus,
            Adapter->EntryProbe.NvmeCc, Adapter->AfterResetProbe.NvmeCc,
            Adapter->EntryProbe.NvmeCsts, Adapter->AfterResetProbe.NvmeCsts,
            Adapter->EntryProbe.NvmeLinearSqCtrl,
            Adapter->AfterResetProbe.NvmeLinearSqCtrl,
            Adapter->EntryProbe.NvmeUnknownCtrl,
            Adapter->AfterResetProbe.NvmeUnknownCtrl,
            Adapter->EntryProbe.NvmeMaxPendCmds,
            Adapter->AfterResetProbe.NvmeMaxPendCmds,
            Adapter->AnsResetEffectMask == 0 ?
                (Adapter->Ans2ResetPerformed ?
                     "NOTHING MOVED -- the ps_ans2 reset is INERT against this "
                     "block" :
                     "no reset ran, so an empty mask says nothing") :
                ((Adapter->AnsResetEffectMask &
                  APPLE_NVME_ANS_PROBE_NVME_MASK) == 0 ?
                     "the reset reaches the ASC and NOT the NVMe front end -- "
                     "BOOT_STATUS is stale by construction" :
                     "the reset reaches both blocks"));
    stage = "RTKit-boot";
    stageCode = AppleNvmeStartRtkitBoot;
    /*
     * On the COLD path, release the core exactly as Linux does: a plain
     * writel(RUN) (apple.c:1115-1116), not m1n1's set32 (src/asc.c:70).  The
     * two differ only on a core whose CPU_CONTROL carries an inherited bit
     * that holds it back -- an RMW preserves such a bit forever.  The warm
     * path keeps the RMW because it must not disturb a running coprocessor.
     */
    Adapter->Rtkit.cpu_start_exclusive = (bool)!Adapter->AscWarmPath;
    /*
     * AND THE SHAPE ITSELF, which until 0.19.0.0 was not selectable at all.
     *
     * Linux apple_nvme_reset_work() picks one of exactly two, on the run bit
     * (apple.c:1100-1121):
     *   halted  -> reset, writel(RUN), apple_rtkit_boot().  apple_rtkit_boot()
     *              TRANSMITS NOTHING (rtkit.c:817-838): the coprocessor opens
     *              with HELLO and the AP only replies.
     *   running -> apple_rtkit_wake(), which sends SET_IOP_PWR_STATE(INIT) and
     *              NEVER TOUCHES CPU_CONTROL (rtkit.c:920-942).
     * The runtime used to do BOTH halves on BOTH paths -- release the core and
     * transmit INIT -- which is m1n1's single blended shape (src/rtkit.c:
     * 496-509).  m1n1 boots this silicon that way, so the blend is not by
     * itself the fault; but it made the two Linux shapes unrepresentable and
     * left the record unable to say which one had been attempted.
     */
    Adapter->RtkitBootMode = Adapter->AscWarmPath ?
        (ULONG)NTASI_RTKIT_BOOT_MODE_WAKE : (ULONG)NTASI_RTKIT_BOOT_MODE_COLD;
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4) {
        /* Match the native J873 Identify/read-qualified handshake: RMW RUN,
         * then send INIT. Never apply the older PMGR reset on this profile. */
        Adapter->RtkitBootMode = (ULONG)NTASI_RTKIT_BOOT_MODE_M1N1;
        Adapter->Rtkit.cpu_start_exclusive = false;
    }
    Adapter->Rtkit.boot_mode = Adapter->RtkitBootMode;
    /*
     * The ps_ans2 sample that used to live here has moved INTO the release
     * itself (AnsReadyToRelease): a reading taken before the log line below
     * describes a different moment than the write, and that gap is precisely
     * what hid the root cause.  Nothing is sampled between here and the
     * release now.
     */
    ANS_LOG("stage %s (attempt 1, path=%lu)\n", stage,
            Adapter->RtkitBootPath);
    Adapter->RtkitBootAttempts = 1;
    status = ntasi_rtkit_runtime_boot(&Adapter->Rtkit);
    /* The domain AFTER the release, so its behaviour either side is visible. */
    if (PmgrResetWordUsable(Adapter, NTASI_ANS_PMGR_DOMAIN_ANS2))
        Adapter->Ans2WordAfterBoot = READ_REGISTER_ULONG(
            (volatile ULONG *)
            Adapter->PmgrPowerBase[NTASI_ANS_PMGR_DOMAIN_ANS2]);
    ANS_LOG("release gate: entry=%08lx (ACTUAL=%lx) waited %lu poll(s) -> "
            "at-release=%08lx (ACTUAL=%lx) -> after-boot=%08lx (ACTUAL=%lx) "
            "status=%d (%s)\n",
            Adapter->Ans2WordAtGateEntry,
            (Adapter->Ans2WordAtGateEntry & NTASI_ANS_PMGR_ACTUAL_MASK) >> 4,
            Adapter->Ans2ReleaseGatePolls,
            Adapter->Ans2WordAtBoot,
            (Adapter->Ans2WordAtBoot & NTASI_ANS_PMGR_ACTUAL_MASK) >> 4,
            Adapter->Ans2WordAfterBoot,
            (Adapter->Ans2WordAfterBoot & NTASI_ANS_PMGR_ACTUAL_MASK) >> 4,
            Adapter->Ans2ReleaseGateStatus,
            (Adapter->AscReleaseFlags &
             APPLE_NVME_RELEASE_FLAG_GATE_WAITED) ?
                "THE DOMAIN WAS STILL TRANSITIONING -- earlier builds released "
                "the core here" : "already settled on arrival");
    /*
     * Attempt 2, and there is never a third.
     *
     * Only reachable from the warm path: the coprocessor was executing, we
     * woke it as apple_rtkit_wake() does, and it did not answer.  That is the
     * one case where Linux's OTHER shape is still available -- shut the
     * coprocessor down, reset it, and cold-boot (apple.c:1084-1118).  Trying
     * it after a cold-with-reset attempt would just repeat the identical
     * sequence, and after a cold-WITHOUT-reset attempt there is nothing new to
     * try at all.
     */
    if (status != NTASI_RTKIT_RUNTIME_OK && Adapter->AscWarmPath &&
        ans2ResetAvailable) {
        Adapter->RtkitFirstStatus = status;
        Adapter->RtkitFirstBootStep = Adapter->Rtkit.boot_step;
        Adapter->RtkitBootPath = AppleNvmeRtkitPathWarmThenReset;
        ANS_LOG("warm RTKit boot failed: status=%s step=%s(%lu); falling back "
                "to the cold shape -- stop, ps_ans2 reset, re-init, release "
                "(apple.c:1084-1118)\n",
                RtkitStatusName(status),
                RtkitBootStepName(Adapter->Rtkit.boot_step),
                (ULONG)Adapter->Rtkit.boot_step);

        stage = "ASC-cold-stop";
        stageCode = AppleNvmeStartAscColdStop;
        status = ntasi_asc_cpu_stop_bounded(
                     &Adapter->Asc, APPLE_NVME_ASC_STOP_SETTLE_POLLS);
        if (status != NTASI_ASC_OK)
            goto Fail;
        stage = "ANS2-reset-assert";
        stageCode = AppleNvmeStartPmgrAssert;
        status = Ans2ResetAssert(Adapter, &pmgrResetOps,
                                 &pmgr[NTASI_ANS_PMGR_DOMAIN_ANS2]);
        if (status != NTASI_ANS_PMGR_RESET_OK)
            goto Fail;
        stage = "RTKit-init";
        stageCode = AppleNvmeStartRtkitInit;
        ntasi_rtkit_runtime_release_buffers(&Adapter->Rtkit);
        status = ntasi_rtkit_runtime_init(&Adapter->Rtkit, &Adapter->Asc,
                                          &rtkitOps, Adapter,
                                          APPLE_NVME_POLL_LIMIT);
        if (status != NTASI_RTKIT_RUNTIME_OK)
            goto Fail;
        stage = "ANS2-reset-deassert";
        stageCode = AppleNvmeStartPmgrDeassert;
        status = Ans2ResetDeassert(Adapter, &pmgrResetOps,
                                   &pmgr[NTASI_ANS_PMGR_DOMAIN_ANS2]);
        if (status != NTASI_ANS_PMGR_RESET_OK)
            goto Fail;
        /*
         * The probe's after-reset half is re-taken here, so on the
         * warm-then-reset path it describes the reset that actually preceded
         * the release rather than the untouched sample from attempt 1.  The
         * entry half is unchanged: it is still what the driver inherited.
         */
        SampleAnsProbe(Adapter, &Adapter->AfterResetProbe);
        Adapter->AnsResetProbeFlags |= APPLE_NVME_ANS_PROBE_FLAG_AFTER_SAMPLED |
                                       APPLE_NVME_ANS_PROBE_FLAG_RESET_RAN;
        Adapter->AnsResetEffectMask =
            AnsProbeEffectMask(&Adapter->EntryProbe, &Adapter->AfterResetProbe);
        stage = "RTKit-boot";
        stageCode = AppleNvmeStartRtkitBoot;
        ANS_LOG("stage %s (attempt 2, cold after reset) reset-effect=%08lx\n",
                stage, Adapter->AnsResetEffectMask);
        Adapter->RtkitBootAttempts = 2;
        /* Attempt 2 IS Linux's cold shape, by construction. */
        Adapter->Rtkit.cpu_start_exclusive = true;
        Adapter->RtkitBootMode = (ULONG)NTASI_RTKIT_BOOT_MODE_COLD;
        Adapter->Rtkit.boot_mode = Adapter->RtkitBootMode;
        status = ntasi_rtkit_runtime_boot(&Adapter->Rtkit);
    }
    if (status != NTASI_RTKIT_RUNTIME_OK)
        goto Fail;
AdoptedLiveSession:
    stage = "ANS-start";
    stageCode = AppleNvmeStartAnsStart;
    ANS_LOG("stage %s\n", stage);
    status = ntasi_ans_controller_start_variant(
                 &Adapter->Controller, &controllerOps, Adapter->NvmeHw,
                 Adapter, Adapter->NvmeHw->max_queue_depth,
                 APPLE_NVME_POLL_LIMIT, &Adapter->AdminMemory,
                 &Adapter->IoMemory);
    if (status != NTASI_ANS_CONTROLLER_OK)
        goto Fail;
    stage = "block-init";
    stageCode = AppleNvmeStartBlockInit;
    status = ntasi_ans_block_device_init(
                 &Adapter->BlockDevice, BlockExecute, Adapter,
                 Adapter->BlockDevice.dma_buffer,
                 Adapter->BlockDevice.dma_address,
                 NTASI_ANS_IDENTIFY_DATA_SIZE);
    if (status != NTASI_ANS_BLOCK_OK)
        goto Fail;
    stage = "identify-namespace";
    stageCode = AppleNvmeStartIdentifyNamespace;
    ANS_LOG("stage %s\n", stage);
    status = ntasi_ans_block_identify(&Adapter->BlockDevice,
                                      APPLE_NVME_NAMESPACE_ID);
    if (status != NTASI_ANS_BLOCK_OK)
        goto Fail;
    Adapter->Controller.ops.synchronize = NvmeSynchronize;
    Adapter->HardwareReady = TRUE;
    /*
     * The one and only place the success marker is written. Its ABSENCE from a
     * published record is therefore positive evidence that bring-up never got
     * here, no matter what the devnode's problem code says -- which is the
     * property the whole record exists to provide.
     */
    CaptureStartTelemetry(Adapter, AppleNvmeStartIdentifyNamespace,
                          NTASI_ANS_BLOCK_OK);
    Adapter->StartTelemetry.success_marker = APPLE_NVME_START_TELEMETRY_LIVE;
    ANS_LOG("hardware start complete: namespace ready blocks=%llu "
            "block-size=%lu profile=%d\n",
            Adapter->BlockDevice.media.block_count,
            Adapter->BlockDevice.media.block_size,
            (int)Adapter->Profile);
    /*
     * THE GEOMETRY, NOT JUST "OK".
     *
     * Identify Namespace is a real admin command answered by the controller
     * over DMA, so a plausible block count is positive evidence that the
     * queues, NVMMU, SART mapping and completion path all work end to end --
     * which "stage 15 status=0" alone is not.  Block size is published as its
     * log2 so both halves fit one record.
     */
    {
        ULONG log2 = 0;
        ULONG size = Adapter->BlockDevice.media.block_size;

        while (size > 1u) {
            size >>= 1;
            ++log2;
        }
        AppleNvmeHvProgress(ANS_HV_KIND_MEDIA, log2,
                            (int)(ULONG)Adapter->BlockDevice.media.block_count);
    }
    ProbeMediaRead(Adapter);
    return TRUE;

Fail:
    /*
     * ERROR level and DbgPrintEx, not StorPortDebugPrint: this is the one
     * line that must survive on hardware where every component mask reads 0.
     */
    ANS_LOG("FATAL hardware start failed at stage=%s stage-code=%d status=%d"
            " rtkit-status=%s rtkit-step=%s(%lu) polls=%lu/%lu rx=%lu tx=%lu "
            "endpoints=%08lx hello=%08lx last-rx=%08lx%08lx/ep%lu\n",
            stage, (int)stageCode, status,
            (stageCode == AppleNvmeStartRtkitInit ||
             stageCode == AppleNvmeStartRtkitBoot) ?
                RtkitStatusName(status) : "n/a",
            RtkitBootStepName(Adapter->Rtkit.boot_step),
            (ULONG)Adapter->Rtkit.boot_step,
            (ULONG)Adapter->Rtkit.poll_attempts,
            (ULONG)APPLE_NVME_POLL_LIMIT,
            (ULONG)Adapter->Rtkit.messages_received,
            (ULONG)Adapter->Rtkit.messages_sent,
            (ULONG)Adapter->Rtkit.system_endpoints,
            (ULONG)Adapter->Rtkit.hello_version,
            (ULONG)(Adapter->Rtkit.last_rx_payload >> 32),
            (ULONG)(Adapter->Rtkit.last_rx_payload & 0xffffffffu),
            (ULONG)Adapter->Rtkit.last_rx_endpoint);
    /*
     * The bring-up-shape line, separate so it survives a truncated UART.
     * A2I FIFOCNT is bits [23:20] and RPTR/WPTR are [15:12]/[11:8] (m1n1
     * proxyclient/m1n1/hw/asc.py:5-12): FIFOCNT non-zero with RPTR still at
     * its entry value means the coprocessor never drained what we queued.
     */
    ANS_LOG("bring-up shape: path=%lu mode=%lu (%s) attempts=%lu warm=%u "
            "ans2-reset=%u reset-status=%d word %08lx->%08lx entry "
            "CPU_CONTROL=%08lx CPU_STATUS=%08lx A2I=%08lx I2A=%08lx "
            "stale-drained=%lu (first ep%lu payload=%08lx%08lx) "
            "reset-effect=%08lx probe-flags=%lu\n",
            Adapter->RtkitBootPath, Adapter->RtkitBootMode,
            Adapter->RtkitBootMode == (ULONG)NTASI_RTKIT_BOOT_MODE_COLD ?
                "Linux cold: release, transmit nothing" :
                (Adapter->RtkitBootMode == (ULONG)NTASI_RTKIT_BOOT_MODE_WAKE ?
                     "Linux wake: transmit INIT, never touch CPU_CONTROL" :
                     "m1n1 blended: release AND transmit INIT"),
            Adapter->RtkitBootAttempts,
            Adapter->AscWarmPath ? 1u : 0u,
            Adapter->Ans2ResetPerformed ? 1u : 0u,
            Adapter->Ans2ResetStatus,
            Adapter->Ans2WordBefore, Adapter->Ans2WordAfter,
            Adapter->EntryAscCpuControl, Adapter->EntryAscCpuStatus,
            Adapter->EntryAscA2iControl, Adapter->EntryAscI2aControl,
            (ULONG)Adapter->Rtkit.stale_messages_drained,
            (ULONG)Adapter->Rtkit.stale_first_endpoint,
            (ULONG)(Adapter->Rtkit.stale_first_payload >> 32),
            (ULONG)(Adapter->Rtkit.stale_first_payload & 0xffffffffu),
            Adapter->AnsResetEffectMask, Adapter->AnsResetProbeFlags);
    /*
     * The derivation gate, on its own line.  "The reset never ran" is only
     * actionable with the reason, and the reason is one of four unrelated
     * conditions with four unrelated fixes.
     */
    ANS_LOG("ans2-derive: status=%lu(%s) asc-aperture=%08llx%08llx expected="
            "%08llx%08llx derived=%08llx%08llx storport-null=%u fallback-null=%u "
            "mapped-by-mm=%u word-usable=%lu range-mask=%08lx\n",
            Adapter->Ans2DeriveStatus,
            Ans2DeriveStatusName(Adapter->Ans2DeriveStatus),
            (ULONGLONG)(Adapter->AscAperturePhysical >> 32),
            (ULONGLONG)(Adapter->AscAperturePhysical & 0xffffffffu),
            (ULONGLONG)(NTASI_ANS_T602X_ASC_BASE >> 32),
            (ULONGLONG)(NTASI_ANS_T602X_ASC_BASE & 0xffffffffu),
            (ULONGLONG)(Adapter->Ans2DerivedPhysical >> 32),
            (ULONGLONG)(Adapter->Ans2DerivedPhysical & 0xffffffffu),
            Adapter->Ans2MapStorPortNull ? 1u : 0u,
            Adapter->Ans2MapFallbackNull ? 1u : 0u,
            Adapter->PmgrAns2MappedByMm ? 1u : 0u,
            Adapter->PmgrWordUsable, Adapter->AccessRangeMemoryMask);
    /*
     * THE RELEASE, on its own line.  With the domain, the mapping and the
     * reset all verified on hardware, whether the core ever fetched an
     * instruction is the entire remaining question.
     */
    ANS_LOG("asc-release: CPU_CONTROL %08lx -> wrote %08lx -> readback %08lx "
            "(%s, %s) CPU_STATUS %08lx -> %08lx -> first-change %08lx after "
            "%lu poll(s) (%s)\n",
            Adapter->Rtkit.cpu_control_before_start,
            Adapter->Rtkit.cpu_control_written,
            Adapter->Rtkit.cpu_control_readback,
            Adapter->Rtkit.cpu_control_readback ==
                Adapter->Rtkit.cpu_control_written ?
                "readback MATCHES" : "READBACK MISMATCH -- the write did not "
                                     "take, and nothing downstream matters",
            Adapter->Rtkit.cpu_start_exclusive ?
                "plain writel, as apple.c:1115" :
                "read-modify-write, as m1n1 asc.c:70",
            Adapter->Rtkit.cpu_status_before_start,
            Adapter->Rtkit.cpu_status_after_start,
            Adapter->Rtkit.cpu_status_first_change,
            Adapter->Rtkit.cpu_status_change_polls,
            Adapter->Rtkit.cpu_status_change_polls != 0 ?
                "the core DID change state after release" :
                "CPU_STATUS NEVER CHANGED -- the core is inert, not merely "
                "mute");
    LogStartFailureTelemetry(Adapter, stageCode, status);
    /*
     * Unwind touches ANS/ASC/SART MMIO, so it is subject to the same gate as
     * the telemetry above: if the failure WAS the power domains, there is
     * nothing safe to quiesce and the attempt would hang the boot.  Nothing
     * was started in that case either, so there is nothing to undo.  The
     * Asc.ops test additionally guards a ScsiRestartAdapter that failed
     * before ntasi_asc_init_variant re-armed the transport, where the ops
     * table is still populated from the previous attempt.
     */
    if (Adapter->PmgrDomainsActive) {
        if (Adapter->Controller.enabled)
            (void)ntasi_ans_controller_stop(&Adapter->Controller);
        if (Adapter->Rtkit.booted) {
            (void)ntasi_rtkit_runtime_sleep(&Adapter->Rtkit);
        } else if (Adapter->Asc.ops.cpu_read32 != NULL &&
                   ntasi_asc_cpu_running(&Adapter->Asc) &&
                   (!Adapter->AscWarmPath || ans2ResetAvailable)) {
            /*
             * Clearing the run bit is a ONE-WAY DOOR without the ps_ans2
             * reset: nothing in Linux or m1n1 restarts a halted ANS any other
             * way (apple.c:1100-1118, m1n1 nvme.c:414-416).  So the
             * coprocessor is only stopped here when either this attempt is the
             * one that started it (cold path -- undoing our own action) or a
             * reset is available to undo it.  A live coprocessor we inherited
             * and cannot reset is left exactly as it was found: a
             * ScsiRestartAdapter can still wake it, and a hard stop would
             * guarantee that no later attempt ever succeeds.
             */
            ntasi_asc_cpu_stop(&Adapter->Asc);
            /*
             * AND SAY SO, IN THE RECORD.
             *
             * An EL2 probe read CPU_CONTROL == 0 minutes after a start whose
             * own telemetry said "wrote 0x10, read 0x10 back", and nothing in
             * the record could say whether THIS line was the reason.  It is
             * written straight into the published record rather than through
             * CaptureStartTelemetry(), because the capture has already run by
             * the time the unwind executes and PublishStartTelemetry() does
             * not re-capture.  AscReleaseFlags is updated too so a later
             * capture (a second start attempt) still carries the bit.
             */
            Adapter->AscReleaseFlags |=
                APPLE_NVME_RELEASE_FLAG_UNWIND_STOPPED_CPU;
            Adapter->StartTelemetry.asc_release_flags |=
                APPLE_NVME_RELEASE_FLAG_UNWIND_STOPPED_CPU;
            Adapter->StartTelemetry.asc_cpu_control_after_unwind =
                CpuRead32(Adapter, NTASI_ASC_CPU_CONTROL);
            Adapter->StartTelemetry.asc_cpu_status_after_unwind =
                CpuRead32(Adapter, NTASI_ASC_CPU_STATUS);
            ANS_LOG("unwind cleared CPU_CONTROL.RUN (as apple.c:1093 does): "
                    "CPU_CONTROL now %08lx CPU_STATUS %08lx -- an external "
                    "probe reading 0 after this point is reading THIS, not a "
                    "failed write\n",
                    Adapter->StartTelemetry.asc_cpu_control_after_unwind,
                    Adapter->StartTelemetry.asc_cpu_status_after_unwind);
        } else if (Adapter->AscWarmPath) {
            ANS_LOG("unwind leaves the inherited RUNNING coprocessor alone: no "
                    "ps_ans2 reset is available, and clearing the run bit "
                    "without one cannot be undone\n");
        }
        ntasi_rtkit_runtime_release_buffers(&Adapter->Rtkit);
        ntasi_sart_runtime_clear_owned(&Adapter->Sart);
    } else {
        ANS_LOG("unwind skipped: ANS power domains never proved good "
                "(layout-validated=%u domains-active=%u); no ASC/SART/NVMe "
                "MMIO was issued and none is safe to issue now\n",
                Adapter->PmgrLayoutValidated ? 1u : 0u,
                Adapter->PmgrDomainsActive ? 1u : 0u);
    }
    Adapter->HardwareReady = FALSE;
    Adapter->Fatal = TRUE;
    return FALSE;
}

static BOOLEAN
StopHardware(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter
    )
{
    BOOLEAN success = TRUE;
    int status;

    if (Adapter->Profile == AppleNvmeProfileM5Sptm)
        return M5StopHardware(Adapter);
    if (Adapter->Stopping)
        return TRUE;
    Adapter->Stopping = TRUE;
    Adapter->HardwareReady = FALSE;
    if (Adapter->Controller.enabled) {
        status = ntasi_ans_controller_stop(&Adapter->Controller);
        if (status != NTASI_ANS_CONTROLLER_OK) {
            StorPortDebugPrint(APPLE_NVME_LOG_ERROR,
                               "AppleNvme: ANS stop failed: %d\n", status);
            success = FALSE;
        }
    }
    if (Adapter->Rtkit.booted) {
        status = ntasi_rtkit_runtime_sleep(&Adapter->Rtkit);
        if (status != NTASI_RTKIT_RUNTIME_OK) {
            StorPortDebugPrint(APPLE_NVME_LOG_ERROR,
                               "AppleNvme: RTKit sleep failed: %d\n", status);
            success = FALSE;
        }
    } else if (Adapter->Asc.ops.cpu_read32 != NULL &&
             ntasi_asc_cpu_running(&Adapter->Asc))
        ntasi_asc_cpu_stop(&Adapter->Asc);
    ntasi_rtkit_runtime_release_buffers(&Adapter->Rtkit);
    /*
     * Close the WHOLE SART window, not just our own grants.
     *
     * SART is an ALLOW list.  Measured on live J414s/T6020 hardware
     * (2026-07-30), iBoot hands the OS five armed entries covering its own ANS
     * buffers and leaves the coprocessor running; Windows reclaims that memory
     * as ordinary RAM.  ntasi_sart_runtime_clear_owned() revokes only entries
     * this driver added, so those five iBoot windows would otherwise stay open
     * over live kernel memory for the rest of the boot.
     *
     * ORDERING: only safe once the coprocessor's run bit is confirmed clear --
     * revoking a grant under a live IOP would fault an in-flight transfer
     * instead of letting it finish.  Both branches above stop the CPU (RTKit
     * sleep, or the explicit ntasi_asc_cpu_stop), so re-read the bit rather
     * than assume they succeeded, and fall back to the owned-only revoke if it
     * is somehow still running.
     */
    if (Adapter->Profile != AppleNvmeProfileJ873Sart4 && Adapter->Asc.ops.cpu_read32 != NULL &&
        !ntasi_asc_cpu_running(&Adapter->Asc)) {
        unsigned int stillArmed = 0;

        status = ntasi_sart_runtime_close_all(&Adapter->Sart, &stillArmed);
        if (status != NTASI_SART_RUNTIME_OK) {
            ANS_LOG("SART close-all left %u of %u entries armed (status=%d) -- "
                    "ANS DMA is still permitted into memory Windows owns\n",
                    stillArmed, (ULONG)NTASI_SART_MAX_ENTRIES, status);
            success = FALSE;
        }
    } else {
        ANS_LOG("SART close-all skipped: coprocessor still running or ASC "
                "transport unavailable; revoking only this driver's grants\n");
        ntasi_sart_runtime_clear_owned(&Adapter->Sart);
    }
    KeMemoryBarrier();
    return success;
}

static BOOLEAN
MapResources(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo
    )
{
    PACCESS_RANGE ranges;
    ULONG requiredSart;

    /*
     * Every rejection below means "Mu's _CRS is not the shape this driver
     * was built for".  They used to be silent, which made a firmware
     * resource-shape change indistinguishable from the driver never binding
     * at all.  Log the reason and the observed geometry: on a boot where ANS
     * does not come up, this is the line that says whether to look at the
     * firmware or the driver.
     */
    if (ConfigInfo->NumberOfAccessRanges < 3 ||
        ConfigInfo->AccessRanges == NULL) {
        ANS_LOG("FATAL _CRS rejected: need >=3 access ranges, firmware gave "
                "%lu (AccessRanges=%p)\n",
                ConfigInfo->NumberOfAccessRanges,
                (PVOID)ConfigInfo->AccessRanges);
        return FALSE;
    }
    ranges = *ConfigInfo->AccessRanges;
    if (Adapter->Profile == AppleNvmeProfileM5Sptm)
        return M5MapResources(Adapter, ConfigInfo);
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4) {
        static const ULONGLONG bases[] = {0x321600000, 0x325cc0000, 0x325c50000,
                                         0x316010000, 0x300700000};
        static const ULONG sizes[] = {0x74000, 0x60000, 0xc000, 0x4000, 0x4000};
        if (ConfigInfo->NumberOfAccessRanges < RTL_NUMBER_OF(bases))
            return FALSE;
        for (ULONG i = 0; i < RTL_NUMBER_OF(bases); i++)
            if (!ranges[i].RangeInMemory || ranges[i].RangeLength != sizes[i] ||
                (ULONGLONG)ranges[i].RangeStart.QuadPart != bases[i])
                return FALSE;
    }
    /*
     * PUBLISH THE INPUTS, before any gate judges them.
     *
     * The ps_ans2 derivation compares range 0 against a compiled-in SoC
     * fingerprint, and a record that carries only the verdict cannot say
     * whether the comparison was reasonable.  These are captured here rather
     * than inside the branch so they are present even when an earlier
     * rejection returns FALSE.
     */
    Adapter->AscAperturePhysical = (ULONGLONG)ranges[0].RangeStart.QuadPart;
    Adapter->NvmeAperturePhysical = (ULONGLONG)ranges[1].RangeStart.QuadPart;
    Adapter->SartAperturePhysical = (ULONGLONG)ranges[2].RangeStart.QuadPart;
    Adapter->AccessRangeMemoryMask = 0;
    for (ULONG index = 0;
         index < ConfigInfo->NumberOfAccessRanges && index < 32u; ++index)
        if (ranges[index].RangeInMemory && ranges[index].RangeLength != 0)
            Adapter->AccessRangeMemoryMask |= 1u << index;
    ANS_LOG("_CRS: ranges=%lu r0=%08llx%08llx/+%lx r1=%08llx%08llx/+%lx "
            "r2=%08llx%08llx/+%lx mem=%u%u%u\n",
            ConfigInfo->NumberOfAccessRanges,
            (ULONGLONG)(ranges[0].RangeStart.QuadPart >> 32),
            (ULONGLONG)(ranges[0].RangeStart.QuadPart & 0xffffffffu),
            ranges[0].RangeLength,
            (ULONGLONG)(ranges[1].RangeStart.QuadPart >> 32),
            (ULONGLONG)(ranges[1].RangeStart.QuadPart & 0xffffffffu),
            ranges[1].RangeLength,
            (ULONGLONG)(ranges[2].RangeStart.QuadPart >> 32),
            (ULONGLONG)(ranges[2].RangeStart.QuadPart & 0xffffffffu),
            ranges[2].RangeLength,
            ranges[0].RangeInMemory ? 1u : 0u,
            ranges[1].RangeInMemory ? 1u : 0u,
            ranges[2].RangeInMemory ? 1u : 0u);
    if (!ranges[0].RangeInMemory || !ranges[1].RangeInMemory ||
        !ranges[2].RangeInMemory) {
        ANS_LOG("FATAL _CRS rejected: ASC/NVMe/SART must all be memory "
                "ranges (got %u/%u/%u)\n",
                ranges[0].RangeInMemory ? 1u : 0u,
                ranges[1].RangeInMemory ? 1u : 0u,
                ranges[2].RangeInMemory ? 1u : 0u);
        return FALSE;
    }
    /*
     * The four PMGR power-state words are OPTIONAL, and must stay optional.
     *
     * This used to be a hard "SARTv3 needs 7 ranges" rejection, and it is what
     * failed ANS on J414s with problem 10 / STATUS_DEVICE_CONFIGURATION_ERROR
     * (0xC0000182): Mu removed the four PMGR _CRS resources on 2026-07-30
     * ("NTAS2003 must not claim PMGR words inside KBL0's page"), so NTAS2003
     * now publishes exactly 3 memory ranges and this gate rejected every boot.
     *
     * Do NOT "fix" this by putting them back in _CRS.  ps_apcie_st
     * (0x2902801a0), ps_ans2 (0x2902801a8), ps_apcie_st_sys (0x290280408) and
     * ps_apcie_st1_sys (0x290280410) all live inside [0x290280000,
     * 0x290280fff] -- the page NTAS0051/KBL0 claims exclusively to reach
     * ps_sio at +0x1c0 and ps_fpwm0 at +0x1e8.  Two _STA=0x0F devices claiming
     * the same bytes is a genuine arbiter conflict; the OS resolves it by
     * failing one of them with code 12.  Trading this device's code 10 for
     * either device's code 12 is not a fix.
     *
     * Losing the bring-up costs nothing measurable on this silicon.  It was
     * always a safety net rather than a bring-up step: iBoot leaves ANS2,
     * APCIE_ST, APCIE_ST_SYS and APCIE_ST1_SYS at ACTUAL==TARGET==0xf and m1n1
     * preserves that, so every call reported ALREADY_ACTIVE and issued no
     * writes.  m1n1 -- the reference implementation for this silicon -- has no
     * ANS power-enable at all.  Mu keeps the net on its own side: its
     * ReportAnsPmgrDomains() resolves all four from the live ADT and prints
     * whether each is ACTIVE, on the UART, before Windows starts.  And the
     * _CRS never carried information the driver did not already have --
     * ntasi_ans_pmgr_validate_layout() rejects any address that is not exactly
     * NTASI_ANS_PMGR_T602X_EAST_BASE + the compiled-in per-domain offset.
     *
     * So: use the resources when firmware offers them (older SSDTs, and any
     * platform where the words are not shared with another device), and
     * otherwise start without them and say so.
     *
     * DETECT BY PROBING THE DESCRIPTORS, NOT BY THE COUNT.  StorPort is
     * documented ambiguously here: PORT_CONFIGURATION_INFORMATION's
     * NumberOfAccessRanges may come back as the number of ranges actually
     * translated, or as the count this miniport declared in
     * HW_INITIALIZATION_DATA (7).  In the second case indices 3..6 exist but
     * are zeroed, which a count test would read as "present" and then reject.
     * A zeroed descriptor is indistinguishable from an absent one and neither
     * can be mapped, so ask the only question that has one answer on both
     * paths: is every PMGR index a 4-byte memory range?
     */
    Adapter->PmgrResourcesPresent =
        Adapter->Profile == AppleNvmeProfileModernSart3;
    for (ULONG index = 0;
         Adapter->PmgrResourcesPresent &&
             index < APPLE_NVME_PMGR_DOMAIN_COUNT;
         ++index) {
        ULONG resource = ntasi_ans_pmgr_power_sequence[index].resource_index;

        if (resource >= ConfigInfo->NumberOfAccessRanges ||
            !ranges[resource].RangeInMemory ||
            ranges[resource].RangeLength != APPLE_NVME_PMGR_RESET_REQUIRED)
            Adapter->PmgrResourcesPresent = FALSE;
    }
    if (Adapter->Profile == AppleNvmeProfileModernSart3 &&
        !Adapter->PmgrResourcesPresent) {
        ANS_LOG("_CRS carries no usable PMGR words (ranges=%lu r3=%lu/%u "
                "r4=%lu/%u r5=%lu/%u r6=%lu/%u): firmware publishes the four "
                "ANS PMGR addresses as _DSD data, not as resource claims "
                "(they sit inside KBL0's page).  NOT fatal -- continuing "
                "WITHOUT the PMGR bring-up safety net; iBoot leaves all four "
                "domains ACTIVE and Mu verifies that on the UART before boot\n",
                ConfigInfo->NumberOfAccessRanges,
                ConfigInfo->NumberOfAccessRanges > 3 ?
                    ranges[3].RangeLength : 0u,
                ConfigInfo->NumberOfAccessRanges > 3 &&
                    ranges[3].RangeInMemory ? 1u : 0u,
                ConfigInfo->NumberOfAccessRanges > 4 ?
                    ranges[4].RangeLength : 0u,
                ConfigInfo->NumberOfAccessRanges > 4 &&
                    ranges[4].RangeInMemory ? 1u : 0u,
                ConfigInfo->NumberOfAccessRanges > 5 ?
                    ranges[5].RangeLength : 0u,
                ConfigInfo->NumberOfAccessRanges > 5 &&
                    ranges[5].RangeInMemory ? 1u : 0u,
                ConfigInfo->NumberOfAccessRanges > 6 ?
                    ranges[6].RangeLength : 0u,
                ConfigInfo->NumberOfAccessRanges > 6 &&
                    ranges[6].RangeInMemory ? 1u : 0u);
    }
    requiredSart = Adapter->Profile == AppleNvmeProfileJ873Sart4 ? 0x120 :
                   Adapter->Profile == AppleNvmeProfileModernSart3 ?
                   APPLE_NVME_SART_V3_REQUIRED :
                   APPLE_NVME_SART_V02_REQUIRED;
    if (ranges[0].RangeLength < APPLE_NVME_MAILBOX_REQUIRED ||
        ranges[1].RangeLength < APPLE_NVME_NVME_REQUIRED ||
        ranges[2].RangeLength < requiredSart) {
        ANS_LOG("FATAL _CRS rejected: aperture too small: ASC %lu<%lu or "
                "NVMe %lu<%lu or SART %lu<%lu\n",
                ranges[0].RangeLength, (ULONG)APPLE_NVME_MAILBOX_REQUIRED,
                ranges[1].RangeLength, (ULONG)APPLE_NVME_NVME_REQUIRED,
                ranges[2].RangeLength, requiredSart);
        return FALSE;
    }

    Adapter->CpuBase = StorPortGetDeviceBase(
        Adapter, ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber, ranges[0].RangeStart,
        ranges[0].RangeLength, FALSE);
    Adapter->NvmeBase = StorPortGetDeviceBase(
        Adapter, ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber, ranges[1].RangeStart,
        ranges[1].RangeLength, FALSE);
    Adapter->SartBase = StorPortGetDeviceBase(
        Adapter, ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber, ranges[2].RangeStart,
        ranges[2].RangeLength, FALSE);
    /*
     * THE OPTIONAL FOURTH RANGE: T8142's secure NVMe BAR.
     *
     * Absent on every earlier SoC, and absent on firmware that predates its
     * publication -- in which case NvmeCtrlBase stays NULL and every standard
     * register access falls back to the ANS aperture, exactly as before.
     *
     * Index 3 is safe to reuse even though the retired _CRS layout put a PMGR
     * word there: a PMGR word is a 4-byte range and this is 0x10000, so the
     * length test below and PmgrResourcesPresent's `RangeLength != 4` test
     * cannot both accept the same descriptor.  The two layouts are mutually
     * exclusive anyway -- PMGR-in-_CRS was removed from Mu on 2026-07-30
     * because those addresses sit inside KBL0's claimed page.
     */
    if (ConfigInfo->NumberOfAccessRanges > 3 && ranges[3].RangeInMemory &&
        ranges[3].RangeLength >= APPLE_NVME_NVME_CTRL_REQUIRED) {
        Adapter->NvmeCtrlAperturePhysical =
            (ULONGLONG)ranges[3].RangeStart.QuadPart;
        Adapter->NvmeCtrlLength = ranges[3].RangeLength;
        Adapter->NvmeCtrlBase = StorPortGetDeviceBase(
            Adapter, ConfigInfo->AdapterInterfaceType,
            ConfigInfo->SystemIoBusNumber, ranges[3].RangeStart,
            ranges[3].RangeLength, FALSE);
        ANS_LOG("_CRS: secure NVMe BAR r3=%08llx%08llx/+%lx mapped=%u -- "
                "standard controller registers and the +%x..+%x I/O queue "
                "window route here, not to the ANS aperture\n",
                (ULONGLONG)(Adapter->NvmeCtrlAperturePhysical >> 32),
                (ULONGLONG)(Adapter->NvmeCtrlAperturePhysical & 0xffffffffu),
                Adapter->NvmeCtrlLength,
                Adapter->NvmeCtrlBase != NULL ? 1u : 0u,
                NTASI_ANS_REG_T8142_IOSQ_ADDR, NTASI_ANS_REG_T8142_IOQA);
    }
    if (Adapter->PmgrResourcesPresent) {
        for (ULONG index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index) {
            const struct ntasi_ans_pmgr_domain_step *step =
                &ntasi_ans_pmgr_power_sequence[index];
            ULONG resource = step->resource_index;

            /*
             * Index by domain id, not by sequence position: the _CRS emission
             * order (ANS2 first) is not the bring-up order (APCIE_ST first).
             */
            Adapter->PmgrPowerBase[step->domain] = StorPortGetDeviceBase(
                Adapter, ConfigInfo->AdapterInterfaceType,
                ConfigInfo->SystemIoBusNumber, ranges[resource].RangeStart,
                APPLE_NVME_PMGR_RESET_REQUIRED, FALSE);
            Adapter->PmgrPowerLength[step->domain] =
                APPLE_NVME_PMGR_RESET_REQUIRED;
            Adapter->PmgrPowerPhysical[step->domain] =
                (ULONGLONG)ranges[resource].RangeStart.QuadPart;
        }
    }
    /*
     * DERIVE THE ps_ans2 RESET WORD when firmware described none.
     *
     * THIS IS THE FIX FOR THE STAGE-12 -22.  Both reference implementations
     * treat the ANS2 reset as MANDATORY, not optional:
     *
     *   Linux drivers/nvme/host/apple.c:1100-1118 -- when CPU_CONTROL.RUN is
     *   clear it does reset_control_assert() -> apple_rtkit_reinit() ->
     *   reset_control_deassert() -> writel(RUN) -> apple_rtkit_boot().  There
     *   is no path in that driver that sets RUN without the reset.
     *
     *   m1n1 src/nvme.c:414-416 and 499-501 -- every teardown is
     *   rtkit_sleep() immediately followed by pmgr_reset(die,"ANS") and
     *   pmgr_reset(die,"ANS2"), so the block m1n1's next nvme_init() releases
     *   is always one that has been reset since it last stopped.
     *
     * Windows inherits ANS HALTED (Mu's AppleNANDStorageDxe ExitBootServices
     * handler clears the run bit and closes all 16 SART entries), so this
     * driver is always on the cold path -- and it was setting RUN with no
     * reset because Mu publishes the four PMGR words as _DSD data rather than
     * _CRS resources and a miniport cannot map _DSD.  The measured result was
     * exactly what a core that never left reset looks like: A2I control
     * 0x00100101 = FIFOCNT 1 / WPTR 1 / RPTR 0 (our INIT queued and never
     * read) with I2A EMPTY and never written.
     *
     * SAFETY, in four independent layers.
     *
     *  1. Only the ANS2 word, only on the SARTv3 profile, only when _CRS
     *     carried nothing, and only from the compiled-in constants -- so the
     *     "firmware handed us a base that lands on the DRAM controllers"
     *     failure ntasi_ans_pmgr_validate_layout() guards against is
     *     structurally impossible here.
     *  2. The pmgr_east base is T602x-SPECIFIC, and a derived address has no
     *     firmware value to validate against, so the ANS coprocessor aperture
     *     firmware DID publish is used as the SoC fingerprint.  On anything
     *     that is not this SoC the derivation is refused; see
     *     NTASI_ANS_T602X_ASC_BASE.
     *  3. ntasi_ans_pmgr_reset_assert() refuses unless the word reads
     *     ACTUAL == ACTIVE with no stale RESET/DEV_DISABLE -- m1n1's own
     *     precondition (src/pmgr.c:279-284, "will not reset disabled device").
     *  4. PmgrResetRead32/PmgrResetWrite32 still fail closed at the leaf on a
     *     NULL base, which is what stopped the 0x7E on 2026-07-31.
     *
     * EVERY GATE NAMES ITSELF.  The v3 build shipped this and the machine
     * reported pmgr_ans2_reset_status = -1000, "never attempted": present and
     * inert, with no way to tell which of the four conditions refused.  Each
     * one now writes a distinct enum apple_nvme_ans2_derive_status, and the
     * inputs it judged are published alongside it, because a verdict without
     * its inputs is one more boot.
     */
    /*
     * WHICH SoC IS THIS?  Resolved from the ASC aperture firmware published,
     * which is the only SoC identity available before anything is mapped.  A
     * NULL layout is not a soft failure: it means every PMGR address this
     * driver could compute would come from another machine's constants.
     */
    Adapter->PmgrSoc =
        ntasi_ans_pmgr_soc_for_asc_base(Adapter->AscAperturePhysical);
    /*
     * WHICH row matched, and what was matched against.  Measured 2026-08-14:
     * the power sequence timed out on APCIE_ST_SYS, which the T8142 row marks
     * ADVISORY and therefore skips -- so either this match picked the T602x
     * row or the ASC base is not what Mu logged.  Report both rather than
     * infer, since the two cases need opposite fixes.
     */
    AppleNvmeHvProgress(ANS_HV_KIND_SOC, Adapter->PmgrSoc != NULL ? 1u : 0u,
                        (int)(ULONG)(Adapter->AscAperturePhysical &
                                     0xffffffffu));
    if (Adapter->PmgrSoc != NULL)
        AppleNvmeHvProgress(
            ANS_HV_KIND_POLICY, 0,
            (int)(ULONG)((ULONG)Adapter->PmgrSoc->policy[0] |
                         ((ULONG)Adapter->PmgrSoc->policy[1] << 8) |
                         ((ULONG)Adapter->PmgrSoc->policy[2] << 16) |
                         ((ULONG)Adapter->PmgrSoc->policy[3] << 24)));
    /*
     * THE REGISTER CONTRACT IS PER-SoC, AND THE PROFILE CANNOT SELECT IT.
     *
     * SelectProfile() runs off the driver argument string, which knows the
     * SART version and nothing else -- and SART v3 does not imply T602x.
     * Both T602x and T8142 are "modern;sart=3", so the profile bound
     * ntasi_ans_hw_t8103 (the ANS2 register contract) on M5 and the driver
     * went on to read three registers this SoC deleted.  The ASC aperture is
     * the SoC identity, it is already what selects the PMGR layout, and it is
     * known here -- so bind the register contract from the same fact.
     *
     * Mu's AppleNANDStorageDxe does the same thing one line at a time:
     *   Device->NvmeHw = T8142 ? &ntasi_ans_hw_t8142 : &ntasi_ans_hw_t8103;
     */
    if (Adapter->AscAperturePhysical == NTASI_ANS_T8142_ASC_BASE) {
        Adapter->NvmeHw = &ntasi_ans_hw_t8142;
        ANS_LOG("SoC: T8142 (ASC %08llx%08llx) -- ANS2 register contract "
                "disabled: no LINEAR_SQ_CTRL +%x, no PRP-null-check +%x, "
                "+%x is IOQA not MAX_PEND_CMDS\n",
                (ULONGLONG)(Adapter->AscAperturePhysical >> 32),
                (ULONGLONG)(Adapter->AscAperturePhysical & 0xffffffffu),
                NTASI_ANS_REG_LINEAR_SQ_CTRL, NTASI_ANS_REG_UNKNOWN_CTRL,
                NTASI_ANS_REG_T8142_IOQA);
        /*
         * FAIL LOUDLY RATHER THAN READ THE WRONG APERTURE.  Without the
         * secure BAR the standard register file is simply not where this
         * driver would look: CC/CSTS/AQA/ASQ/ACQ reads land on whatever the
         * ANS aperture has at those offsets and return plausible-looking
         * rubbish instead of faulting, which is far worse than refusing.
         * Firmware that does not publish range 3 cannot drive T8142.
         */
        if (Adapter->NvmeCtrlBase == NULL) {
            ANS_LOG("FATAL T8142 without the secure NVMe BAR: _CRS published "
                    "%lu ranges and none of them is a >= 0x%x memory range at "
                    "index 3.  Rebuild Mu with the fourth NTAS2003 resource; "
                    "refusing to read CC/CSTS from the ANS aperture, where "
                    "they do not live on this SoC\n",
                    ConfigInfo->NumberOfAccessRanges,
                    (ULONG)APPLE_NVME_NVME_CTRL_REQUIRED);
            return FALSE;
        }
    }
    if (Adapter->PmgrSoc != NULL)
        Adapter->Ans2DerivedPhysical =
            Adapter->PmgrSoc->block_base +
            Adapter->PmgrSoc->offset[NTASI_ANS_PMGR_DOMAIN_ANS2];
    /*
     * The derivation and the domain table must not be able to drift apart:
     * ANS2's table entry is the single source of the T602x offset, and the
     * layout row for T602x must describe the same word.
     */
    NT_ASSERT(ntasi_ans_pmgr_power_sequence[NTASI_ANS_PMGR_DOMAIN_ANS2]
                  .block_offset == NTASI_ANS_PMGR_OFFSET_ANS2);
    if (Adapter->Profile != AppleNvmeProfileModernSart3) {
        Adapter->Ans2DeriveStatus = AppleNvmeAns2DeriveWrongProfile;
    } else if (Adapter->PmgrResourcesPresent) {
        Adapter->Ans2DeriveStatus = AppleNvmeAns2DeriveUsedCrs;
    } else if (Adapter->PmgrSoc == NULL) {
        Adapter->Ans2DeriveStatus = AppleNvmeAns2DeriveWrongSoc;
        ANS_LOG("PMGR ps_ans2 NOT derived (status=%lu wrong-soc): ASC aperture "
                "%08llx%08llx matches no SoC layout this driver has measured "
                "(known: T602x %08llx%08llx, T8142 %08llx%08llx), so no "
                "pmgr block address can be assumed to describe this SoC.  A "
                "halted coprocessor cannot be restarted here\n",
                Adapter->Ans2DeriveStatus,
                (ULONGLONG)(Adapter->AscAperturePhysical >> 32),
                (ULONGLONG)(Adapter->AscAperturePhysical & 0xffffffffu),
                (ULONGLONG)(NTASI_ANS_T602X_ASC_BASE >> 32),
                (ULONGLONG)(NTASI_ANS_T602X_ASC_BASE & 0xffffffffu),
                (ULONGLONG)(NTASI_ANS_T8142_ASC_BASE >> 32),
                (ULONGLONG)(NTASI_ANS_T8142_ASC_BASE & 0xffffffffu));
    } else {
        STOR_PHYSICAL_ADDRESS pagePhysical;

        /*
         * MAP THE PAGE, NOT THE WORD.
         *
         * ps_ans2 is 0x1a8 into its page.  The v4 build asked for 4 bytes at
         * that unaligned physical address and trusted the mapper to return a
         * VA carrying the offset.  On the hardware run that followed, the
         * reset reported CONVERGED while the coprocessor stayed silent, and
         * the power-state word read back with PS_ACTUAL 0x3 -- a value that
         * our own reset gates would have refused, so the word being read
         * cannot have been the word being judged.  An intra-page offset that
         * silently went missing explains that exactly, and it would mean this
         * driver was DEV_DISABLE/RESET-ing whatever lives at 0x290280000
         * instead of ANS2.
         *
         * So the assumption is deleted rather than tested: one page-aligned
         * mapping, offsets applied here, and the resulting VA offset published
         * so the record proves where the pointer landed.  It also resolves all
         * four ANS domain words for free -- read-only evidence for whether a
         * parent domain is the thing holding ANS2 down.
         */
        Adapter->PmgrPagePhysical = Adapter->PmgrSoc->block_base;
        NT_ASSERT((Adapter->PmgrPagePhysical &
                   (APPLE_NVME_PMGR_PAGE_SIZE - 1u)) == 0);
        pagePhysical.QuadPart = (LONGLONG)Adapter->PmgrPagePhysical;
        Adapter->PmgrPageBase =
            StorPortGetDeviceBase(Adapter, ConfigInfo->AdapterInterfaceType,
                                  ConfigInfo->SystemIoBusNumber, pagePhysical,
                                  APPLE_NVME_PMGR_PAGE_SIZE, FALSE);
        Adapter->Ans2MapStorPortNull =
            (BOOLEAN)(Adapter->PmgrPageBase == NULL);
        if (Adapter->Ans2MapStorPortNull) {
            /*
             * FALLBACK, and the reason it exists.
             *
             * StorPortGetDeviceBase resolves an address through the adapter's
             * TRANSLATED RESOURCE LIST; an address firmware never put in _CRS
             * is not in that list, so a refusal here is the expected outcome
             * rather than a surprise -- and it was the single untested
             * assumption in the v3 change.  MmMapIoSpace has no such
             * relationship: it maps physical memory directly, which is exactly
             * what is needed for a word this driver derived rather than
             * claimed.
             *
             * This is NOT a wider claim on the hardware.  The mapping covers
             * exactly the one 4 KiB pmgr_east page, no arbiter state changes,
             * and that page is already mapped by NTAS0051/KBL0 for ps_sio at
             * +0x1c0 and ps_fpwm0 at +0x1e8 -- overlapping MmMapIoSpace calls
             * on one physical page are ordinary, and the only word this driver
             * ever WRITES is ps_ans2 at +0x1a8, which is disjoint from both.
             * MapResources runs from HwFindAdapter, which StorPort calls at
             * PASSIVE_LEVEL, so the IRQL requirement is met.
             *
             * Which mapper won is recorded, and PmgrAns2MappedByMm makes the
             * unmap match the map -- passing an MmMapIoSpace pointer to
             * StorPortFreeDeviceBase would leak it.
             */
            PHYSICAL_ADDRESS fallbackPhysical;

            fallbackPhysical.QuadPart = (LONGLONG)Adapter->PmgrPagePhysical;
            Adapter->PmgrPageBase =
                MmMapIoSpace(fallbackPhysical, APPLE_NVME_PMGR_PAGE_SIZE,
                             MmNonCached);
            Adapter->Ans2MapFallbackNull =
                (BOOLEAN)(Adapter->PmgrPageBase == NULL);
            Adapter->PmgrAns2MappedByMm =
                (BOOLEAN)!Adapter->Ans2MapFallbackNull;
        }
        if (Adapter->PmgrPageBase != NULL) {
            Adapter->PmgrDeriveFlags = APPLE_NVME_PMGR_DERIVE_PAGE_MAPPED |
                                       APPLE_NVME_PMGR_DERIVE_ALL_DOMAINS;
            if (Adapter->PmgrAns2MappedByMm)
                Adapter->PmgrDeriveFlags |=
                    APPLE_NVME_PMGR_DERIVE_MAPPED_BY_MM;
            /*
             * Index the page from the SELECTED SoC layout, which is the single
             * source of the offsets.  Every domain the SoC has is resolved;
             * only ANS2 is ever written (PmgrResetWrite32 refuses the rest
             * outright).  A domain the SoC does not have stays NULL/0 so that
             * validate_layout sees the absence it requires and nothing can
             * dereference a word that does not exist.
             */
            for (ULONG index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT;
                 ++index) {
                const struct ntasi_ans_pmgr_domain_step *step =
                    &ntasi_ans_pmgr_power_sequence[index];
                ULONGLONG offset = Adapter->PmgrSoc->offset[step->domain];

                if (Adapter->PmgrSoc->policy[step->domain] ==
                    NTASI_ANS_PMGR_POLICY_ABSENT)
                    continue;
                Adapter->PmgrPowerBase[step->domain] =
                    Adapter->PmgrPageBase + offset;
                Adapter->PmgrPowerLength[step->domain] =
                    APPLE_NVME_PMGR_RESET_REQUIRED;
                Adapter->PmgrPowerPhysical[step->domain] =
                    Adapter->PmgrPagePhysical + offset;
            }
            /*
             * THE OFFSET, PROVEN RATHER THAN ASSUMED.  If the low 12 bits of
             * the ps_ans2 pointer are not 0x1a8, this driver is addressing a
             * different domain word and must say so instead of resetting it.
             */
            Adapter->PmgrAns2VaOffset = (ULONG)
                ((ULONG_PTR)Adapter->PmgrPowerBase[NTASI_ANS_PMGR_DOMAIN_ANS2] &
                 (APPLE_NVME_PMGR_PAGE_SIZE - 1u));
            if (Adapter->PmgrAns2VaOffset ==
                Adapter->PmgrSoc->offset[NTASI_ANS_PMGR_DOMAIN_ANS2])
                Adapter->PmgrDeriveFlags |=
                    APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK;
            Adapter->PmgrAns2Derived = TRUE;
            Adapter->Ans2DeriveStatus = Adapter->PmgrAns2MappedByMm ?
                AppleNvmeAns2DeriveOkFallback : AppleNvmeAns2DeriveOkStorPort;
            /*
             * The words are provably ANS domain words -- this driver computed
             * every address from the compiled-in table -- so the PMGR-word
             * gate may open.
             */
            Adapter->PmgrLayoutValidated = TRUE;
            ANS_LOG("PMGR %s pmgr page DERIVED at %08llx%08llx via %s "
                    "(status=%lu): ps_ans2 at VA offset %03lx (expected %03lx, "
                    "%s); all %lu ANS domain words readable, ANS2 writable\n",
                    Adapter->PmgrSoc->name,
                    (ULONGLONG)(Adapter->PmgrPagePhysical >> 32),
                    (ULONGLONG)(Adapter->PmgrPagePhysical & 0xffffffffu),
                    Adapter->PmgrAns2MappedByMm ?
                        "MmMapIoSpace (StorPortGetDeviceBase refused an "
                        "address outside the translated resource list)" :
                        "StorPortGetDeviceBase",
                    Adapter->Ans2DeriveStatus,
                    Adapter->PmgrAns2VaOffset,
                    (ULONG)NTASI_ANS_PMGR_OFFSET_ANS2,
                    (Adapter->PmgrDeriveFlags &
                     APPLE_NVME_PMGR_DERIVE_VA_OFFSET_OK) ?
                        "MATCHES" : "MISMATCH -- the wrong word would be hit",
                    (ULONG)APPLE_NVME_PMGR_DOMAIN_COUNT);
        } else {
            Adapter->Ans2DeriveStatus = AppleNvmeAns2DeriveMapRefused;
            ANS_LOG("PMGR ps_ans2 NOT derived (status=%lu map-refused): "
                    "StorPortGetDeviceBase AND MmMapIoSpace both returned NULL "
                    "for %08llx%08llx.  ANS can only be restarted if it was "
                    "handed over already running\n",
                    Adapter->Ans2DeriveStatus,
                    (ULONGLONG)(Adapter->Ans2DerivedPhysical >> 32),
                    (ULONGLONG)(Adapter->Ans2DerivedPhysical & 0xffffffffu));
        }
    }
    /*
     * ======================================================================
     * PROVE EACH APERTURE IS A POINTER BEFORE ANYTHING DEREFERENCES IT.
     * ======================================================================
     *
     * MEASURED 2026-08-02, `ans-live` reproduced from a cold vdmctl reset:
     * ESR 0x92000010, FAR 0x34bc50010 -- the SART's PHYSICAL base + 0x10 --
     * and m1n1 printed "HV: stage 1 translation failed at VA 0x34bc50010".
     * Read on its own that is equally consistent with a completely different
     * defect from the one this driver was fixing: a physical address flowing
     * into a pointer and being dereferenced, which no amount of powering the
     * domain would repair.
     *
     * IT IS NOT WHAT HAPPENED.  The faulting register held a kernel virtual
     * address -- 0xffffdd07f75ef010 on that boot and 0xfffff20668fef010 on
     * the previous one, two DIFFERENT VAs for the same physical address,
     * which a hardcoded constant cannot produce -- with the intra-page offset
     * 0x010 matching SART + 0x10 exactly.  DFSC 0x10 is a synchronous
     * EXTERNAL abort, not a translation fault: stage-1 translation SUCCEEDED
     * and the bus NAKed the access, which is the unpowered-domain signature.
     * m1n1's message is its own decoder feeding an IPA back into a guest
     * page-table walk; FAR carries the IPA for this class of abort and under
     * an identity stage-2 map that reads as the physical address.
     *
     * But "someone read the register dump" is not a property of this driver,
     * and the record could not distinguish the two.  So the assumption is
     * deleted rather than argued: every aperture must be non-NULL, must be a
     * KERNEL-MODE virtual address (bit 63 set -- no physical address on this
     * SoC has it), and the SART must carry its physical intra-page offset.
     * Anything else refuses the adapter with its own status instead of
     * handing a non-pointer to READ_REGISTER_ULONG.
     */
    Adapter->ApertureMapFlags = 0;
    if (Adapter->CpuBase != NULL)
        Adapter->ApertureMapFlags |= APPLE_NVME_APERTURE_ASC_MAPPED;
    if (Adapter->NvmeBase != NULL)
        Adapter->ApertureMapFlags |= APPLE_NVME_APERTURE_NVME_MAPPED;
    if (Adapter->SartBase != NULL)
        Adapter->ApertureMapFlags |= APPLE_NVME_APERTURE_SART_MAPPED;
    if (((ULONG_PTR)Adapter->CpuBase >> 63) != 0)
        Adapter->ApertureMapFlags |= APPLE_NVME_APERTURE_ASC_KERNEL_VA;
    if (((ULONG_PTR)Adapter->NvmeBase >> 63) != 0)
        Adapter->ApertureMapFlags |= APPLE_NVME_APERTURE_NVME_KERNEL_VA;
    if (((ULONG_PTR)Adapter->SartBase >> 63) != 0)
        Adapter->ApertureMapFlags |= APPLE_NVME_APERTURE_SART_KERNEL_VA;
    if (Adapter->SartBase != NULL &&
        ((ULONG_PTR)Adapter->SartBase & 0xfffu) ==
            (ULONG_PTR)(Adapter->SartAperturePhysical & 0xfffu))
        Adapter->ApertureMapFlags |= APPLE_NVME_APERTURE_SART_PAGE_OFFSET_OK;
    if (Adapter->CpuBase == NULL || Adapter->NvmeBase == NULL ||
        Adapter->SartBase == NULL) {
        ANS_LOG("FATAL StorPortGetDeviceBase failed: cpu=%p nvme=%p sart=%p "
                "(aperture-flags=%08lx)\n",
                (PVOID)Adapter->CpuBase, (PVOID)Adapter->NvmeBase,
                (PVOID)Adapter->SartBase, Adapter->ApertureMapFlags);
        return FALSE;
    }
    if ((Adapter->ApertureMapFlags &
         (APPLE_NVME_APERTURE_ASC_KERNEL_VA |
          APPLE_NVME_APERTURE_NVME_KERNEL_VA |
          APPLE_NVME_APERTURE_SART_KERNEL_VA |
          APPLE_NVME_APERTURE_SART_PAGE_OFFSET_OK)) !=
        (APPLE_NVME_APERTURE_ASC_KERNEL_VA |
         APPLE_NVME_APERTURE_NVME_KERNEL_VA |
         APPLE_NVME_APERTURE_SART_KERNEL_VA |
         APPLE_NVME_APERTURE_SART_PAGE_OFFSET_OK)) {
        Adapter->StartTelemetry.find_adapter_result =
            APPLE_NVME_APERTURE_STATUS_NOT_A_VA;
        ANS_LOG("FATAL an aperture is not a usable kernel VA "
                "(flags=%08lx): cpu=%p/%08llx%08llx nvme=%p/%08llx%08llx "
                "sart=%p/%08llx%08llx.  A physical address dereferenced as a "
                "pointer is a DIFFERENT defect from an unpowered domain and "
                "needs a different fix; refusing rather than loading through "
                "it\n",
                Adapter->ApertureMapFlags,
                (PVOID)Adapter->CpuBase,
                (ULONGLONG)(Adapter->AscAperturePhysical >> 32),
                (ULONGLONG)(Adapter->AscAperturePhysical & 0xffffffffu),
                (PVOID)Adapter->NvmeBase,
                (ULONGLONG)(Adapter->NvmeAperturePhysical >> 32),
                (ULONGLONG)(Adapter->NvmeAperturePhysical & 0xffffffffu),
                (PVOID)Adapter->SartBase,
                (ULONGLONG)(Adapter->SartAperturePhysical >> 32),
                (ULONGLONG)(Adapter->SartAperturePhysical & 0xffffffffu));
        return FALSE;
    }
    Adapter->ApertureMapFlags |= APPLE_NVME_APERTURE_ACCEPTED;
    ANS_LOG("apertures accepted (flags=%08lx): ASC %08llx%08llx -> %p, "
            "NVMe %08llx%08llx -> %p, SART %08llx%08llx -> %p.  Every base is "
            "a kernel VA, so any later abort on these is the BUS refusing a "
            "powered-down domain, never a bad pointer\n",
            Adapter->ApertureMapFlags,
            (ULONGLONG)(Adapter->AscAperturePhysical >> 32),
            (ULONGLONG)(Adapter->AscAperturePhysical & 0xffffffffu),
            (PVOID)Adapter->CpuBase,
            (ULONGLONG)(Adapter->NvmeAperturePhysical >> 32),
            (ULONGLONG)(Adapter->NvmeAperturePhysical & 0xffffffffu),
            (PVOID)Adapter->NvmeBase,
            (ULONGLONG)(Adapter->SartAperturePhysical >> 32),
            (ULONGLONG)(Adapter->SartAperturePhysical & 0xffffffffu),
            (PVOID)Adapter->SartBase);
    if (Adapter->PmgrResourcesPresent) {
        for (ULONG index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index)
            if (Adapter->PmgrPowerBase[index] == NULL) {
                ANS_LOG("FATAL StorPortGetDeviceBase failed for PMGR domain "
                        "index %lu\n", index);
                return FALSE;
            }
    }
    Adapter->MailboxBase = Adapter->CpuBase + APPLE_NVME_MAILBOX_OFFSET;
    if (Adapter->Profile == AppleNvmeProfileJ873Sart4) {
        Adapter->J873MailboxMapping = StorPortGetDeviceBase(Adapter,
            ConfigInfo->AdapterInterfaceType, ConfigInfo->SystemIoBusNumber,
            ranges[3].RangeStart, ranges[3].RangeLength, FALSE);
        Adapter->J873PmgrBase = StorPortGetDeviceBase(Adapter,
            ConfigInfo->AdapterInterfaceType, ConfigInfo->SystemIoBusNumber,
            ranges[4].RangeStart, ranges[4].RangeLength, FALSE);
        if (!Adapter->J873MailboxMapping || !Adapter->J873PmgrBase)
            return FALSE;
        Adapter->MailboxBase = Adapter->J873MailboxMapping + 0x300;
    }
    Adapter->CpuLength = ranges[0].RangeLength;
    Adapter->NvmeLength = ranges[1].RangeLength;
    Adapter->SartLength = ranges[2].RangeLength;
    Adapter->ResourcesMapped = TRUE;
    return TRUE;
}

static void
UnmapResources(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter
    )
{
    if (Adapter->M5SptmBase) {
        StorPortFreeDeviceBase(Adapter, Adapter->M5SptmBase);
        Adapter->M5SptmBase = NULL;
    }
    if (Adapter->NvmeCtrlBase) {
        StorPortFreeDeviceBase(Adapter, Adapter->NvmeCtrlBase);
        Adapter->NvmeCtrlBase = NULL;
    }
    if (Adapter->J873MailboxMapping)
        StorPortFreeDeviceBase(Adapter, Adapter->J873MailboxMapping);
    if (Adapter->J873PmgrBase)
        StorPortFreeDeviceBase(Adapter, Adapter->J873PmgrBase);
    Adapter->J873MailboxMapping = Adapter->J873PmgrBase = NULL;
    if (Adapter->CpuBase != NULL)
        StorPortFreeDeviceBase(Adapter, Adapter->CpuBase);
    if (Adapter->NvmeBase != NULL)
        StorPortFreeDeviceBase(Adapter, Adapter->NvmeBase);
    if (Adapter->SartBase != NULL)
        StorPortFreeDeviceBase(Adapter, Adapter->SartBase);
    /*
     * THE UNMAP MUST MATCH THE MAP, and on the derived path there is exactly
     * ONE mapping backing all four domain pointers -- the pmgr_east page.
     * Releasing each pointer individually would free the same mapping four
     * times; releasing it with the wrong API would leak it.
     */
    if (Adapter->PmgrPageBase != NULL) {
        if (Adapter->PmgrAns2MappedByMm)
            MmUnmapIoSpace(Adapter->PmgrPageBase, APPLE_NVME_PMGR_PAGE_SIZE);
        else
            StorPortFreeDeviceBase(Adapter, Adapter->PmgrPageBase);
        Adapter->PmgrPageBase = NULL;
        for (ULONG index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index)
            Adapter->PmgrPowerBase[index] = NULL;
    }
    for (ULONG index = 0; index < APPLE_NVME_PMGR_DOMAIN_COUNT; ++index) {
        /* Only reached on the _CRS path, where each word is its own mapping. */
        if (Adapter->PmgrPowerBase[index] != NULL)
            StorPortFreeDeviceBase(Adapter, Adapter->PmgrPowerBase[index]);
        Adapter->PmgrPowerBase[index] = NULL;
        Adapter->PmgrPowerLength[index] = 0;
        Adapter->PmgrPowerPhysical[index] = 0;
    }
    Adapter->PmgrAns2MappedByMm = FALSE;
    Adapter->PmgrAns2Derived = FALSE;
    Adapter->PmgrSoc = NULL;
    Adapter->PmgrDeriveFlags = 0;
    Adapter->PmgrPagePhysical = 0;
    Adapter->CpuBase = NULL;
    Adapter->MailboxBase = NULL;
    Adapter->NvmeBase = NULL;
    Adapter->SartBase = NULL;
    Adapter->ResourcesMapped = FALSE;
}

_Use_decl_annotations_
ULONG
AppleNvmeHwFindAdapter(
    PVOID DeviceExtension,
    PVOID HwContext,
    PVOID BusInformation,
    PCHAR ArgumentString,
    PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    PBOOLEAN Reserved3
    )
{
    PAPPLE_NVME_ADAPTER adapter = DeviceExtension;
    STOR_PHYSICAL_ADDRESS physical;
    ULONG contiguousLength;
    ULONG commonBytes;
    int policyStatus;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(Reserved3);
    RtlZeroMemory(adapter, sizeof(*adapter));
    InitStartTelemetry(adapter);
    ANS_COUNT(3);
    ANS_RECORD(5, 0xffffffff);
    ANS_RECORD(4, ConfigInfo != NULL ? ConfigInfo->NumberOfAccessRanges : 0);
    ANS_RECORD(9, ConfigInfo != NULL ? ConfigInfo->AdapterInterfaceType : 0);
    ANS_RECORD(10, ConfigInfo != NULL ? ConfigInfo->BusInterruptLevel : 0);
    /*
     * Recorded before the first gate, so a HwFindAdapter refusal still says
     * what firmware offered. This is the value that moved when Mu stopped
     * publishing the four PMGR words as _CRS resources (seven ranges -> three),
     * and it is the first thing to check whenever the devnode regresses to
     * SP_RETURN_BAD_CONFIG.
     */
    adapter->StartTelemetry.access_range_count =
        ConfigInfo != NULL ? ConfigInfo->NumberOfAccessRanges : 0;
    ANS_LOG("HwFindAdapter: entry DriverParameter=\"%s\" ranges=%lu\n",
            ArgumentString != NULL ? ArgumentString : "(null)",
            ConfigInfo != NULL ? ConfigInfo->NumberOfAccessRanges : 0);
    /*
     * Range count is the first thing to check on an SP_RETURN_BAD_CONFIG, and
     * it is the one input here that firmware controls (see the comment above
     * access_range_count), so report it before any gate can refuse.
     */
    AppleNvmeHvProgress(ANS_HV_KIND_FIND, 0,
                        ConfigInfo != NULL ?
                            (int)ConfigInfo->NumberOfAccessRanges : -1);
    policyStatus = ntasi_apple_nvme_scsi_policy_init(
        &adapter->ScsiPolicy, ArgumentString,
        NTASI_APPLE_NVME_REQUIRE_READ_ONLY != 0);
    if (policyStatus != NTASI_APPLE_NVME_POLICY_OK) {
        ANS_LOG("FATAL read-only policy rejected DriverParameter: %d\n",
                policyStatus);
        return RecordFindAdapterResult(adapter, SP_RETURN_BAD_CONFIG);
    }
    adapter->Profile = ParseProfile(ArgumentString);
    ANS_RECORD(8, adapter->Profile);
    if (!SelectProfile(adapter, adapter->Profile)) {
        ANS_LOG("FATAL missing/invalid hardware profile: \"%s\"\n",
                ArgumentString != NULL ? ArgumentString : "(null)");
        return RecordFindAdapterResult(adapter, SP_RETURN_BAD_CONFIG);
    }
    ANS_LOG("HwFindAdapter: profile=%d selected\n", (int)adapter->Profile);
    if (!MapResources(adapter, ConfigInfo)) {
        UnmapResources(adapter);
        ANS_LOG("FATAL HwFindAdapter -> SP_RETURN_BAD_CONFIG (resource "
                "mapping); ACPI\\NTAS%s will not start\n",
                adapter->Profile == AppleNvmeProfileModernSart3 ?
                    "2003" : "2002");
        return RecordFindAdapterResult(adapter, SP_RETURN_BAD_CONFIG);
    }

    ConfigInfo->MaximumTransferLength = APPLE_NVME_MAX_TRANSFER;
    ConfigInfo->NumberOfPhysicalBreaks = APPLE_NVME_MAX_BREAKS;
    ConfigInfo->AlignmentMask = 0;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->InitiatorBusId[0] = 7;
    ConfigInfo->MaximumNumberOfTargets = 8;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->Master = TRUE;
    ConfigInfo->CachesData = adapter->ScsiPolicy.read_only ? FALSE : TRUE;
    ConfigInfo->Dma32BitAddresses = FALSE;
    ConfigInfo->Dma64BitAddresses =
        SCSI_DMA64_MINIPORT_FULL64BIT_NO_BOUNDARY_REQ_SUPPORTED;
    ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    ConfigInfo->NeedPhysicalAddresses = TRUE;
    ConfigInfo->TaggedQueuing = TRUE;
    ConfigInfo->AutoRequestSense = TRUE;
    ConfigInfo->MultipleRequestPerLu = FALSE;
#if NTASI_ANS_ASYNC_IO
    if (adapter->Profile == AppleNvmeProfileM5Sptm)
        ConfigInfo->MultipleRequestPerLu = TRUE;
#endif
    ConfigInfo->SynchronizationModel = StorSynchronizeHalfDuplex;
    ConfigInfo->InterruptSynchronizationMode = InterruptSynchronizeAll;
    ConfigInfo->MaxIOsPerLun = 1;
    ConfigInfo->InitialLunQueueDepth = 1;
#if NTASI_ANS_ASYNC_IO
    if (adapter->Profile == AppleNvmeProfileM5Sptm) {
        ConfigInfo->MaxIOsPerLun = APPLE_NVME_ASYNC_TAGS - APPLE_NVME_ASYNC_FIRST_TAG;
        ConfigInfo->InitialLunQueueDepth = ConfigInfo->MaxIOsPerLun;
    }
#endif
    ConfigInfo->SrbType = SRB_TYPE_SCSI_REQUEST_BLOCK;
    commonBytes = adapter->Profile == AppleNvmeProfileM5Sptm ?
                  0x4000u : APPLE_NVME_DMA_POOL_SIZE;
    ANS_RECORD(26, 4);
    ANS_RECORD(30, (ULONG_PTR)ConfigInfo);
    adapter->Pool.Base = StorPortGetUncachedExtension(
        adapter, ConfigInfo, commonBytes);
    ANS_RECORD(26, 5);
    ANS_RECORD(27, (ULONG_PTR)adapter->Pool.Base);
    if (adapter->Pool.Base == NULL) {
#if NTASI_ANS_POOL_ALLOCATION_PROBE
        /* Diagnostic only: distinguish failure to create a DMA adapter from
         * failure of the large common-buffer request. Never start hardware
         * with the small probe. Storport owns and frees this extension when
         * the failed adapter is removed. The normal 16 MiB path is unchanged.
         */
        ANS_RECORD(31, (ULONG_PTR)StorPortGetUncachedExtension(
            adapter, ConfigInfo, PAGE_SIZE));
        {
            PHYSICAL_ADDRESS low = {0}, high, boundary = {0};
            PVOID probe = NULL;
            ULONG allocated, released = 0xffffffffu;
            high.QuadPart = -1;
            allocated = StorPortAllocateContiguousMemorySpecifyCacheNode(
                adapter, APPLE_NVME_DMA_POOL_SIZE, low, high, boundary,
                MmNonCached, MM_ANY_NODE_OK, &probe);
            ANS_RECORD(29, (ULONG_PTR)probe);
            if (probe != NULL)
                released = StorPortFreeContiguousMemorySpecifyCache(
                    adapter, probe, APPLE_NVME_DMA_POOL_SIZE, MmNonCached);
            ANS_RECORD(28, allocated | ((ULONGLONG)released << 32));
        }
#endif
        UnmapResources(adapter);
        ANS_LOG("FATAL StorPortGetUncachedExtension(%lu) returned NULL\n",
                (ULONG)APPLE_NVME_DMA_POOL_SIZE);
        AppleNvmeHvProgress(ANS_HV_KIND_ENTRYPOINT,
                            AppleNvmeEntryFindAdapterNoUncachedExtension,
                            (int)APPLE_NVME_DMA_POOL_SIZE);
        return RecordFindAdapterResult(adapter, SP_RETURN_ERROR);
    }
    contiguousLength = 0;
    physical = StorPortGetPhysicalAddress(adapter, NULL, adapter->Pool.Base,
                                          &contiguousLength);
    ANS_RECORD(26, 6);
    ANS_RECORD(28, physical.QuadPart);
    ANS_RECORD(29, contiguousLength);
    if (contiguousLength < commonBytes ||
        (adapter->Profile != AppleNvmeProfileM5Sptm && physical.QuadPart == 0)) {
        UnmapResources(adapter);
        ANS_LOG("FATAL DMA pool not physically contiguous: phys=%08llx%08llx "
                "contiguous=%lu need=%lu\n",
                (ULONGLONG)(physical.QuadPart >> 32),
                (ULONGLONG)(physical.QuadPart & 0xffffffffu),
                contiguousLength, (ULONG)APPLE_NVME_DMA_POOL_SIZE);
        AppleNvmeHvProgress(ANS_HV_KIND_ENTRYPOINT,
                            AppleNvmeEntryFindAdapterPoolNotContiguous,
                            (int)contiguousLength);
        return RecordFindAdapterResult(adapter, SP_RETURN_ERROR);
    }
    adapter->Pool.PhysicalBase = (ULONGLONG)physical.QuadPart;
    adapter->Pool.Size = APPLE_NVME_DMA_POOL_SIZE;
    if (adapter->Profile == AppleNvmeProfileM5Sptm && !M5PreparePool(adapter)) {
        UnmapResources(adapter);
        return RecordFindAdapterResult(adapter, SP_RETURN_ERROR);
    }
    ANS_RECORD(26, 7);
    ANS_LOG("HwFindAdapter -> SP_RETURN_FOUND build-policy=%s "
            "runtime-readonly=%u pool=%08llx%08llx/+%lu\n",
            APPLE_NVME_BUILD_POLICY,
            adapter->ScsiPolicy.read_only ? 1u : 0u,
            (ULONGLONG)(adapter->Pool.PhysicalBase >> 32),
            (ULONGLONG)(adapter->Pool.PhysicalBase & 0xffffffffu),
            adapter->Pool.Size);
    AppleNvmeHvProgress(ANS_HV_KIND_ENTRYPOINT, AppleNvmeEntryFindAdapterFound,
                        (int)adapter->Pool.Size);
    return RecordFindAdapterResult(adapter, SP_RETURN_FOUND);
}

_Use_decl_annotations_
BOOLEAN
AppleNvmeHwInitialize(PVOID DeviceExtension)
{
    BOOLEAN enabled = StorPortEnablePassiveInitialization(
                          DeviceExtension, AppleNvmeHwPassiveInitialize);

    /*
     * Reaching here proves StorPort accepted the adapter and connected the
     * ANS interrupt: a resource-conflicted or unroutable GSIV fails earlier,
     * before HwInitialize is ever called.
     */
    ANS_LOG("HwInitialize: interrupt connected; "
            "StorPortEnablePassiveInitialization=%u\n",
            enabled ? 1u : 0u);
    AppleNvmeHvProgress(ANS_HV_KIND_ENTRYPOINT, AppleNvmeEntryHwInitialize,
                        enabled ? 1 : 0);
    return enabled;
}

_Use_decl_annotations_
BOOLEAN
AppleNvmeHwPassiveInitialize(PVOID DeviceExtension)
{
    ANS_COUNT(7);
    PAPPLE_NVME_ADAPTER adapter = DeviceExtension;

    ANS_LOG("HwPassiveInitialize: starting ANS bring-up (profile=%d)\n",
            (int)adapter->Profile);
    AppleNvmeHvProgress(ANS_HV_KIND_ENTRYPOINT,
                        AppleNvmeEntryHwPassiveInitialize,
                        (int)adapter->Profile);
    /*
     * Distinguishes "StorPort never got this far" from "bring-up ran and
     * failed". Those look identical from the devnode, and 0xC0000001 is
     * reported for both.
     */
    adapter->PassiveInitEntered = TRUE;
    if (!StartHardware(adapter)) {
        /*
         * Flushed. This is the record that has to survive whatever the machine
         * does next, and unlike HwFindAdapter's write, by now the storage
         * stack is up and a hive flush is a normal operation.
         */
        PublishStartTelemetry(adapter, TRUE);
        /*
         * Fail soft.  Returning FALSE fails only this adapter's start; the
         * ACPI\NTAS2003 devnode gets a PnP problem code and Windows carries
         * on booting from whatever hosts the system volume.  ErrorControl=1
         * on the boot-start service is what makes that non-fatal, and the
         * boot disk is not on ANS.
         */
        ANS_LOG("HwPassiveInitialize -> FALSE: adapter will not start; "
                "boot continues (ErrorControl=1, boot volume is elsewhere)\n");
        return FALSE;
    }

    /*
     * Passive initialization makes the namespace visible after Storport's
     * initial scan checkpoint.  Request a new scan only after Identify has
     * completed and HardwareReady is true; notifying on a failed start would
     * manufacture a child for a controller that cannot service requests.
     */
    PublishStartTelemetry(adapter, TRUE);
    StorPortNotification(BusChangeDetected, adapter, (UCHAR)0);
    return TRUE;
}

static ULONG
MinimumUlong(ULONG Left, ULONG Right)
{
    return Left < Right ? Left : Right;
}

static void
CompleteData(
    _Inout_ PSCSI_REQUEST_BLOCK Srb,
    _In_reads_bytes_(Length) const void *Data,
    _In_ ULONG Length
    )
{
    ULONG copyLength = MinimumUlong(Srb->DataTransferLength, Length);

    if (copyLength != 0 && Srb->DataBuffer != NULL)
        RtlCopyMemory(Srb->DataBuffer, Data, copyLength);
    Srb->DataTransferLength = copyLength;
    Srb->SrbStatus = SRB_STATUS_SUCCESS;
    Srb->ScsiStatus = SCSISTAT_GOOD;
}

static void
SetSense(
    _Inout_ PSCSI_REQUEST_BLOCK Srb,
    _In_ UCHAR SenseKey,
    _In_ UCHAR Asc
    )
{
    PUCHAR sense = Srb->SenseInfoBuffer;

    Srb->DataTransferLength = 0;
    Srb->SrbStatus = SRB_STATUS_ERROR;
    Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
    if (sense == NULL || Srb->SenseInfoBufferLength < 14)
        return;
    RtlZeroMemory(sense, Srb->SenseInfoBufferLength);
    sense[0] = 0x70;
    sense[2] = SenseKey;
    sense[7] = 10;
    sense[12] = Asc;
    Srb->SrbStatus |= SRB_STATUS_AUTOSENSE_VALID;
}

static void
PutBe32(_Out_writes_(4) PUCHAR Buffer, ULONG Value)
{
    Buffer[0] = (UCHAR)(Value >> 24);
    Buffer[1] = (UCHAR)(Value >> 16);
    Buffer[2] = (UCHAR)(Value >> 8);
    Buffer[3] = (UCHAR)Value;
}

static void
PutBe64(_Out_writes_(8) PUCHAR Buffer, ULONGLONG Value)
{
    for (ULONG index = 0; index < 8; ++index)
        Buffer[index] = (UCHAR)(Value >> (56u - index * 8u));
}

static ULONG
GetBe16(_In_reads_(2) const UCHAR *Buffer)
{
    return ((ULONG)Buffer[0] << 8) | Buffer[1];
}

static ULONG
GetBe32(_In_reads_(4) const UCHAR *Buffer)
{
    return ((ULONG)Buffer[0] << 24) | ((ULONG)Buffer[1] << 16) |
           ((ULONG)Buffer[2] << 8) | Buffer[3];
}

static ULONGLONG
GetBe64(_In_reads_(8) const UCHAR *Buffer)
{
    ULONGLONG value = 0;
    for (ULONG index = 0; index < 8; ++index)
        value = (value << 8) | Buffer[index];
    return value;
}

static void
ProcessInquiry(_Inout_ PSCSI_REQUEST_BLOCK Srb)
{
    UCHAR response[64] = {0};
    UCHAR page = Srb->Cdb[2];

    if ((Srb->Cdb[1] & 1u) == 0) {
        response[0] = 0;
        response[2] = 6;
        response[3] = 2;
        response[4] = 31;
        RtlCopyMemory(response + 8, "APPLE   ", 8);
        RtlCopyMemory(response + 16, "ANS NVME SSD    ", 16);
        RtlCopyMemory(response + 32, "1.0 ", 4);
        CompleteData(Srb, response, 36);
        return;
    }
    response[0] = 0;
    response[1] = page;
    switch (page) {
    case SCSI_VPD_SUPPORTED_PAGES:
        response[3] = 4;
        response[4] = SCSI_VPD_SUPPORTED_PAGES;
        response[5] = SCSI_VPD_SERIAL_NUMBER;
        response[6] = SCSI_VPD_DEVICE_ID;
        response[7] = SCSI_VPD_BLOCK_CHARACTERISTICS;
        CompleteData(Srb, response, 8);
        break;
    case SCSI_VPD_SERIAL_NUMBER:
        response[3] = 16;
        RtlCopyMemory(response + 4, "APPLE-ANS-NS0001", 16);
        CompleteData(Srb, response, 20);
        break;
    case SCSI_VPD_DEVICE_ID:
        response[3] = 20;
        response[4] = 2;       /* ASCII */
        response[5] = 1;       /* T10 vendor identifier */
        response[7] = 16;
        RtlCopyMemory(response + 8, "APPLE   ANS0001", 16);
        CompleteData(Srb, response, 24);
        break;
    case SCSI_VPD_BLOCK_CHARACTERISTICS:
        /* SPC VPD 0xB1: 0x0001 means non-rotating medium (SSD). */
        response[3] = 0x3C;
        response[4] = 0x00;
        response[5] = 0x01;
        CompleteData(Srb, response, 64);
        break;
    default:
        SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ASC_INVALID_FIELD);
        break;
    }
}

static void
ProcessModeSense(
    _In_ PAPPLE_NVME_ADAPTER Adapter,
    _Inout_ PSCSI_REQUEST_BLOCK Srb,
    _In_ BOOLEAN TenByte
    )
{
    UCHAR response[40] = {0};
    UCHAR pageCode = Srb->Cdb[2] & 0x3fu;
    ULONG offset = TenByte ? 8u : 4u;

    response[TenByte ? 3u : 2u] =
        ntasi_apple_nvme_scsi_device_specific(&Adapter->ScsiPolicy);

    if (pageCode == 0x08u || pageCode == 0x3fu) {
        response[offset] = 0x08;       /* Caching mode page. */
        response[offset + 1u] = 0x12;
        response[offset + 2u] =
            ntasi_apple_nvme_scsi_caching_flags(&Adapter->ScsiPolicy);
        offset += 20u;
    } else if (pageCode == 0x0au) {
        response[offset] = 0x0a;       /* Control mode page. */
        response[offset + 1u] = 0x0a;
        offset += 12u;
    } else if (pageCode != 0x00u) {
        SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST, SCSI_ASC_INVALID_FIELD);
        return;
    }

    if (TenByte) {
        ULONG payloadLength = offset - 2u;
        response[0] = (UCHAR)(payloadLength >> 8);
        response[1] = (UCHAR)payloadLength;
    } else {
        response[0] = (UCHAR)(offset - 1u);
    }
    CompleteData(Srb, response, offset);
}

static BOOLEAN
ParseReadWrite(
    _In_reads_(16) const UCHAR *Cdb,
    _Out_ PULONGLONG Lba,
    _Out_ PULONG Blocks,
    _Out_ PBOOLEAN Write,
    _Out_ PBOOLEAN Fua
    )
{
    *Write = FALSE;
    *Fua = FALSE;
    switch (Cdb[0]) {
    case SCSIOP_READ6:
    case SCSIOP_WRITE6:
        *Write = Cdb[0] == SCSIOP_WRITE6;
        *Lba = ((ULONGLONG)(Cdb[1] & 0x1fu) << 16) |
               ((ULONGLONG)Cdb[2] << 8) | Cdb[3];
        *Blocks = Cdb[4] == 0 ? 256u : Cdb[4];
        return TRUE;
    case SCSIOP_READ:
    case SCSIOP_WRITE:
        *Write = Cdb[0] == SCSIOP_WRITE;
        *Fua = (Cdb[1] & 8u) != 0;
        *Lba = GetBe32(Cdb + 2);
        *Blocks = GetBe16(Cdb + 7);
        return TRUE;
    case SCSIOP_READ12:
    case SCSIOP_WRITE12:
        *Write = Cdb[0] == SCSIOP_WRITE12;
        *Fua = (Cdb[1] & 8u) != 0;
        *Lba = GetBe32(Cdb + 2);
        *Blocks = GetBe32(Cdb + 6);
        return TRUE;
    case SCSIOP_READ16:
    case SCSIOP_WRITE16:
        *Write = Cdb[0] == SCSIOP_WRITE16;
        *Fua = (Cdb[1] & 8u) != 0;
        *Lba = GetBe64(Cdb + 2);
        *Blocks = GetBe32(Cdb + 10);
        return TRUE;
    default:
        return FALSE;
    }
}

static int
ExecuteDirectIo(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _Inout_ PSCSI_REQUEST_BLOCK Srb,
    _In_ ULONGLONG Lba,
    _In_ ULONG Blocks,
    _In_ BOOLEAN Write,
    _In_ BOOLEAN Fua
    )
{
    PSTOR_SCATTER_GATHER_LIST sg;
    struct ntasi_ans_prp_mapping mapping;
    struct ntasi_ans_sqe command;
    SIZE_T transfer;
    ULONG index;
    int status;

    if (Blocks == 0)
        return Srb->DataTransferLength == 0 ? NTASI_ANS_BLOCK_OK :
                                             NTASI_ANS_BLOCK_ERR_BUFFER;
    if (Blocks > SIZE_MAX / Adapter->BlockDevice.media.block_size)
        return NTASI_ANS_BLOCK_ERR_BUFFER;
    transfer = (SIZE_T)Blocks * Adapter->BlockDevice.media.block_size;
    if (transfer != Srb->DataTransferLength ||
        transfer > APPLE_NVME_MAX_TRANSFER || Srb->DataBuffer == NULL)
        return NTASI_ANS_BLOCK_ERR_BUFFER;
    if (Lba >= Adapter->BlockDevice.media.block_count ||
        Blocks > Adapter->BlockDevice.media.block_count - Lba)
        return NTASI_ANS_BLOCK_ERR_RANGE;
    sg = StorPortGetScatterGatherList(Adapter, Srb);
    if (sg == NULL || sg->NumberOfElements == 0 ||
        sg->NumberOfElements > APPLE_NVME_MAX_BREAKS)
        goto Bounce;
    for (index = 0; index < sg->NumberOfElements; ++index) {
        Adapter->DmaSegments[index].address =
            (uint64_t)sg->List[index].PhysicalAddress.QuadPart;
        Adapter->DmaSegments[index].length = sg->List[index].Length;
    }
    if (Adapter->Profile == AppleNvmeProfileM5Sptm &&
        !M5ResolveSegments(Adapter, sg->NumberOfElements))
        return NTASI_ANS_BLOCK_ERR_BUFFER;
    status = ntasi_ans_prp_build(Adapter->DmaSegments,
                                 sg->NumberOfElements, transfer,
                                 Adapter->PrpLists,
                                 APPLE_NVME_PRP_LIST_PAGES, &mapping);
    if (status != NTASI_ANS_PRP_OK)
        goto Bounce;
    ntasi_ans_cmd_rw(&command,
                     Write ? NTASI_ANS_CMD_WRITE : NTASI_ANS_CMD_READ,
                     Adapter->BlockDevice.media.nsid, Lba,
                     (Blocks - 1u) | (Fua ? NVME_CDW12_FUA : 0u),
                     mapping.prp1, mapping.prp2);
    return ntasi_ans_controller_execute(
        &Adapter->Controller, &Adapter->Controller.io, &command,
        Write ? NTASI_ANS_DMA_TO_DEVICE : NTASI_ANS_DMA_FROM_DEVICE, NULL);

Bounce:
    if (Write) {
        status = ntasi_ans_block_write(&Adapter->BlockDevice, Lba, Blocks,
                                       Srb->DataBuffer,
                                       Srb->DataTransferLength);
        if (status == NTASI_ANS_BLOCK_OK && Fua)
            status = ntasi_ans_block_flush(&Adapter->BlockDevice);
        return status;
    }
    return ntasi_ans_block_read(&Adapter->BlockDevice, Lba, Blocks,
                                Srb->DataBuffer, Srb->DataTransferLength);
}

static void
ProcessScsi(
    _Inout_ PAPPLE_NVME_ADAPTER Adapter,
    _Inout_ PSCSI_REQUEST_BLOCK Srb
    )
{
    UCHAR response[64] = {0};
    enum ntasi_apple_nvme_scsi_action policyAction;
    ULONGLONG lastLba = Adapter->BlockDevice.media.block_count - 1u;
    ULONGLONG lba;
    ULONG blocks;
    BOOLEAN write;
    BOOLEAN fua;
    int status;

    policyAction = ntasi_apple_nvme_scsi_policy_action(
        &Adapter->ScsiPolicy, Srb->Cdb[0]);
    if (policyAction == NTASI_APPLE_NVME_SCSI_REJECT_WRITE) {
        SetSense(Srb, APPLE_NVME_SENSE_DATA_PROTECT,
                 APPLE_NVME_ASC_WRITE_PROTECTED);
        return;
    }
    if (policyAction == NTASI_APPLE_NVME_SCSI_COMPLETE_NOOP) {
        Srb->DataTransferLength = 0;
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
        return;
    }

    if (ParseReadWrite(Srb->Cdb, &lba, &blocks, &write, &fua)) {
        status = ExecuteDirectIo(Adapter, Srb, lba, blocks, write, fua);
        if (status == NTASI_ANS_BLOCK_OK) {
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
            Srb->ScsiStatus = SCSISTAT_GOOD;
        } else if (status == NTASI_ANS_BLOCK_ERR_RANGE) {
            SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST,
                     SCSI_ASC_LBA_OUT_OF_RANGE);
        } else if (status == NTASI_ANS_CONTROLLER_ERR_COMMAND_TIMEOUT) {
            Srb->SrbStatus = SRB_STATUS_TIMEOUT;
        } else {
            SetSense(Srb, SCSI_SENSE_HARDWARE_ERROR, 0x44);
        }
        return;
    }

    switch (Srb->Cdb[0]) {
    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_MEDIUM_REMOVAL:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
        break;
    case SCSIOP_INQUIRY:
        ProcessInquiry(Srb);
        break;
    case SCSIOP_READ_CAPACITY:
        PutBe32(response, lastLba > MAXULONG ? MAXULONG : (ULONG)lastLba);
        PutBe32(response + 4, Adapter->BlockDevice.media.block_size);
        CompleteData(Srb, response, 8);
        break;
    case SCSIOP_SERVICE_ACTION_IN16:
        if ((Srb->Cdb[1] & 0x1fu) != SCSI_READ_CAPACITY_16_SA) {
            SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST,
                     SCSI_ASC_INVALID_FIELD);
            break;
        }
        PutBe64(response, lastLba);
        PutBe32(response + 8, Adapter->BlockDevice.media.block_size);
        CompleteData(Srb, response, 32);
        break;
    case SCSIOP_MODE_SENSE:
        ProcessModeSense(Adapter, Srb, FALSE);
        break;
    case SCSIOP_MODE_SENSE10:
        ProcessModeSense(Adapter, Srb, TRUE);
        break;
    case SCSIOP_MODE_SELECT:
    case SCSIOP_MODE_SELECT10:
    case SCSIOP_RESERVE_UNIT:
    case SCSIOP_RELEASE_UNIT:
    case SCSIOP_RESERVE_UNIT10:
    case SCSIOP_RELEASE_UNIT10:
        Srb->DataTransferLength = 0;
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
        break;
    case SCSIOP_REPORT_LUNS:
        response[3] = 8;
        CompleteData(Srb, response, 16);
        break;
    case SCSIOP_REQUEST_SENSE:
        response[0] = 0x70;
        response[7] = 10;
        CompleteData(Srb, response, 18);
        break;
    case SCSIOP_SYNCHRONIZE_CACHE:
    case SCSIOP_SYNCHRONIZE_CACHE16:
        status = ntasi_ans_block_flush(&Adapter->BlockDevice);
        if (status == NTASI_ANS_BLOCK_OK) {
            Srb->DataTransferLength = 0;
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
            Srb->ScsiStatus = SCSISTAT_GOOD;
        } else {
            SetSense(Srb, SCSI_SENSE_HARDWARE_ERROR, 0x44);
        }
        break;
    case SCSIOP_VERIFY:
        lba = GetBe32(Srb->Cdb + 2);
        blocks = GetBe16(Srb->Cdb + 7);
        goto VerifyRange;
    case SCSIOP_VERIFY12:
        lba = GetBe32(Srb->Cdb + 2);
        blocks = GetBe32(Srb->Cdb + 6);
        goto VerifyRange;
    case SCSIOP_VERIFY16:
        lba = GetBe64(Srb->Cdb + 2);
        blocks = GetBe32(Srb->Cdb + 10);
VerifyRange:
        if ((Srb->Cdb[1] & 2u) != 0) {
            SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST,
                     SCSI_ASC_INVALID_FIELD);
            break;
        }
        if (lba >= Adapter->BlockDevice.media.block_count ||
            blocks > Adapter->BlockDevice.media.block_count - lba) {
            SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST,
                     SCSI_ASC_LBA_OUT_OF_RANGE);
            break;
        }
        Srb->DataTransferLength = 0;
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
        break;
    default:
        SetSense(Srb, SCSI_SENSE_ILLEGAL_REQUEST,
                 SCSI_ASC_INVALID_COMMAND);
        break;
    }
}

static void
CompleteRequest(
    _In_ PAPPLE_NVME_ADAPTER Adapter,
    _Inout_ PSCSI_REQUEST_BLOCK Srb
    )
{
    /*
     * Every completion passes here, including the ones refused before the
     * function switch, so this sees the requests that decide whether a LUN
     * appears at all.  Emitted BEFORE RequestComplete: once StorPort owns the
     * SRB again it may be freed or reused, and reading SrbStatus back off it
     * afterwards would be a use-after-free.
     */
#if NTASI_ANS_HV_PROGRESS
    if (Adapter != NULL &&
        Adapter->ScsiTraceCount < APPLE_NVME_SCSI_TRACE_LIMIT) {
        ULONG opcode = Srb->Function == SRB_FUNCTION_EXECUTE_SCSI ?
                       Srb->Cdb[0] : 0x100u | Srb->Function;

        ++Adapter->ScsiTraceCount;
        AppleNvmeHvProgress(
            ANS_HV_KIND_SCSI, opcode & 0xffu,
            (int)(((ULONG)Adapter->ScsiTraceCount << 16) |
                  ((ULONG)Srb->SrbStatus << 8) |
                  (opcode > 0xffu ? 0x2u : 0u) |
                  (Adapter->HardwareReady ? 0x1u : 0u)));
    }
#endif
    StorPortNotification(RequestComplete, Adapter, Srb);
#if NTASI_ANS_ASYNC_IO
    if (Adapter->AsyncEnabled) return; /* Storport's asynchronous push model. */
#endif
    StorPortNotification(NextRequest, Adapter);
}

#if NTASI_ANS_ASYNC_IO
#include "AppleNvmeAsync.inc"
#endif

_Use_decl_annotations_
BOOLEAN
AppleNvmeHwStartIo(PVOID DeviceExtension, PSCSI_REQUEST_BLOCK Srb)
{
    PAPPLE_NVME_ADAPTER adapter = DeviceExtension;
    int status;

    if (Srb->PathId != 0) {
        Srb->SrbStatus = SRB_STATUS_INVALID_PATH_ID;
        CompleteRequest(adapter, Srb);
        return TRUE;
    }
    if (Srb->TargetId != 0) {
        Srb->SrbStatus = SRB_STATUS_INVALID_TARGET_ID;
        CompleteRequest(adapter, Srb);
        return TRUE;
    }
    if (Srb->Lun != 0) {
        Srb->SrbStatus = SRB_STATUS_INVALID_LUN;
        CompleteRequest(adapter, Srb);
        return TRUE;
    }
    if (Srb->Function == SRB_FUNCTION_POWER) {
        PSCSI_POWER_REQUEST_BLOCK power = (PSCSI_POWER_REQUEST_BLOCK)Srb;

#if NTASI_ANS_ASYNC_IO
        if (adapter->AsyncEnabled && power->DevicePowerState != StorPowerDeviceD0) {
            if (adapter->AsyncCount || adapter->AsyncFence) {
                power->SrbStatus = SRB_STATUS_BUSY;
                CompleteRequest(adapter, Srb);
                return TRUE;
            }
            adapter->AsyncEnabled = FALSE;
        }
#endif
        if (power->DevicePowerState == StorPowerDeviceD0) {
            if (!adapter->HardwareReady)
                adapter->HardwareReady = StartHardware(adapter);
            power->SrbStatus = adapter->HardwareReady ? SRB_STATUS_SUCCESS :
                                                        SRB_STATUS_ERROR;
        } else if (power->DevicePowerState == StorPowerDeviceD1 ||
                   power->DevicePowerState == StorPowerDeviceD2 ||
                   power->DevicePowerState == StorPowerDeviceD3) {
            power->SrbStatus = !adapter->HardwareReady ||
                               StopHardware(adapter) ? SRB_STATUS_SUCCESS :
                                                       SRB_STATUS_ERROR;
        } else {
            power->SrbStatus = SRB_STATUS_SUCCESS;
        }
        CompleteRequest(adapter, Srb);
        return TRUE;
    }
    Srb->ScsiStatus = SCSISTAT_GOOD;
    if (!adapter->HardwareReady || adapter->Fatal || adapter->Stopping) {
        Srb->SrbStatus = SRB_STATUS_NO_HBA;
        CompleteRequest(adapter, Srb);
        return TRUE;
    }

#if NTASI_ANS_ASYNC_IO
    if (adapter->AsyncEnabled && AsyncStartIo(adapter, Srb, FALSE)) return TRUE;
#endif

    switch (Srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
        ProcessScsi(adapter, Srb);
        break;
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
        if (adapter->ScsiPolicy.read_only) {
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else {
            status = ntasi_ans_block_flush(&adapter->BlockDevice);
            Srb->SrbStatus = status == NTASI_ANS_BLOCK_OK ?
                             SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
        }
        break;
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    case SRB_FUNCTION_PNP:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    default:
        Srb->SrbStatus = SRB_STATUS_BAD_FUNCTION;
        break;
    }
    CompleteRequest(adapter, Srb);
    return TRUE;
}

_Use_decl_annotations_
BOOLEAN
AppleNvmeHwInterrupt(PVOID DeviceExtension)
{
    PAPPLE_NVME_ADAPTER adapter = DeviceExtension;

#if NTASI_ANS_ASYNC_IO
    if (adapter != NULL && adapter->AsyncEnabled) {
        AsyncDrain(adapter, TRUE);
        InterlockedIncrement(&adapter->InterruptClaims);
        return TRUE;
    }
#endif

    /*
     * Physical line 1832 is the dedicated, level-high ANS completion source.
     * Consume and defer every phase-valid CQE before EOI; advancing the CQ and
     * ringing its head doorbell is the hardware acknowledgement that deasserts
     * the level source. The polling waiter takes the same CQE exactly once via
     * StorPortSynchronizeAccess. No ASC/RTKit work or long polling occurs here.
     */
    if (adapter != NULL && adapter->HardwareReady &&
        ntasi_ans_controller_handle_interrupt(&adapter->Controller)) {
        InterlockedIncrement(&adapter->InterruptClaims);
        return TRUE;
    }

    if (adapter != NULL)
        InterlockedIncrement(&adapter->InterruptPendingObservations);
    return FALSE;
}

_Use_decl_annotations_
BOOLEAN
AppleNvmeHwResetBus(PVOID DeviceExtension, ULONG PathId)
{
    PAPPLE_NVME_ADAPTER adapter = DeviceExtension;
    UNREFERENCED_PARAMETER(PathId);

#if NTASI_ANS_ASYNC_IO
    if (adapter->AsyncEnabled) {
        return StorPortSynchronizeAccess(adapter, AsyncResetBusLocked, NULL);
    }
#endif
    if (!adapter->HardwareReady)
        return FALSE;
    (void)StopHardware(adapter);
    adapter->HardwareReady = StartHardware(adapter);
    return adapter->HardwareReady;
}

_Use_decl_annotations_
SCSI_ADAPTER_CONTROL_STATUS
AppleNvmeHwAdapterControl(
    PVOID DeviceExtension,
    SCSI_ADAPTER_CONTROL_TYPE ControlType,
    PVOID Parameters
    )
{
    PAPPLE_NVME_ADAPTER adapter = DeviceExtension;

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = Parameters;
        if (list == NULL)
            return ScsiAdapterControlUnsuccessful;
        if (list->MaxControlType > ScsiQuerySupportedControlTypes)
            list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        if (list->MaxControlType > ScsiStopAdapter)
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        if (list->MaxControlType > ScsiRestartAdapter)
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        return ScsiAdapterControlSuccess;
    }
    case ScsiStopAdapter:
#if NTASI_ANS_ASYNC_IO
        if (adapter->AsyncEnabled &&
            !StorPortSynchronizeAccess(adapter, AsyncStopGate, NULL))
            return ScsiAdapterControlUnsuccessful;
#endif
        return StopHardware(adapter) ? ScsiAdapterControlSuccess :
                                       ScsiAdapterControlUnsuccessful;
    case ScsiRestartAdapter:
        return StartHardware(adapter) ? ScsiAdapterControlSuccess :
                                        ScsiAdapterControlUnsuccessful;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

_Use_decl_annotations_
NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    HW_INITIALIZATION_DATA initialization;
    NTSTATUS status;
    ANS_COUNT(1);
    ANS_RECORD(2, 0xffffffff);

    /*
     * First line of evidence on any boot: the image loaded and DriverEntry
     * ran.  Absence of this line means winload never loaded the boot-start
     * image (service/registry/signature problem), which is a completely
     * different investigation from the driver failing to bind.
     */
    ANS_LOG("DriverEntry: build-policy=%s DriverVer=0.25.0.0\n",
            APPLE_NVME_BUILD_POLICY);
    AppleNvmeHvProgress(ANS_HV_KIND_ENTRY, 0, NTASI_APPLE_NVME_REQUIRE_READ_ONLY);
    /*
     * Keep the service key path for the telemetry publisher's fallback. One
     * binary backs three services (AppleNvmeT8015/Sart2/Sart3), so this cannot
     * be a constant. Copied rather than aliased: the UNICODE_STRING StorPort
     * passes is not guaranteed to outlive DriverEntry. Truncation is refused
     * outright rather than writing to a half-formed path.
     */
    AppleNvmeServiceKeyLength = 0;
    if (RegistryPath != NULL && RegistryPath->Buffer != NULL &&
        RegistryPath->Length > 0 &&
        RegistryPath->Length < sizeof(AppleNvmeServiceKeyPath)) {
        RtlCopyMemory(AppleNvmeServiceKeyPath, RegistryPath->Buffer,
                      RegistryPath->Length);
        AppleNvmeServiceKeyPath[RegistryPath->Length / sizeof(WCHAR)] = L'\0';
        AppleNvmeServiceKeyLength = RegistryPath->Length;
    }
    RtlZeroMemory(&initialization, sizeof(initialization));
    initialization.HwInitializationDataSize = sizeof(initialization);
    initialization.AdapterInterfaceType = InterfaceTypeUndefined;
    initialization.HwInitialize = AppleNvmeHwInitialize;
    initialization.HwStartIo = AppleNvmeHwStartIo;
    initialization.HwInterrupt = AppleNvmeHwInterrupt;
    initialization.HwFindAdapter = AppleNvmeHwFindAdapter;
    initialization.HwResetBus = AppleNvmeHwResetBus;
    initialization.HwAdapterControl = AppleNvmeHwAdapterControl;
    initialization.DeviceExtensionSize = sizeof(APPLE_NVME_ADAPTER);
    initialization.NumberOfAccessRanges = 7;
    initialization.MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    initialization.NeedPhysicalAddresses = TRUE;
    initialization.AutoRequestSense = TRUE;
    initialization.SrbTypeFlags = SRB_TYPE_FLAG_SCSI_REQUEST_BLOCK;
    initialization.AddressTypeFlags = ADDRESS_TYPE_FLAG_BTL8;
    initialization.FeatureSupport =
        STOR_FEATURE_SET_ADAPTER_INTERFACE_TYPE |
        STOR_FEATURE_ADAPTER_NOT_REQUIRE_IO_PORT;
    status = (NTSTATUS)StorPortInitialize(DriverObject, RegistryPath,
                                          &initialization, NULL);
    ANS_RECORD(2, (ULONG)status);
    ANS_LOG("DriverEntry: StorPortInitialize=%08lx\n", (ULONG)status);
    return status;
}
