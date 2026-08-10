/* SPDX-License-Identifier: MIT */
/*
 * J414s SD card reader: upper filter for inbox sdbus.sys.
 *
 * The GL9755 at 02:00.0 binds inbox sdbus.sys correctly and then fails
 * IRP_MN_START_DEVICE with STATUS_UNSUCCESSFUL, because sdbus gates start on
 * the first USHORT of the RAW interrupt descriptor's union -- a GSIV for a
 * line-based resource, but u.MessageInterrupt.Raw.Group (zero) for the
 * message-signalled resource this platform is obliged to grant.  See
 * AppleSdhcCore.h for the full disassembly trail and README.md section 5
 * item 6 for why the two alternative remedies are worse.
 *
 * This driver attaches above sdbus and, for the duration of one START IRP,
 * writes a non-zero sentinel into exactly that USHORT of the RAW list, then
 * puts the original value back before the IRP leaves the stack.
 *
 * WHAT 0.7.0.0 CHANGED, AND WHY -- READ THIS FIRST
 * --------------------------------------------------
 * 0.6.0.0 made the filter attach for the first time in this project's
 * history.  It also stopped the machine booting.  Four consecutive failures,
 * each captured as
 *
 *     HV: Failed to rendezvous, missing CPUs: 0x1 (current: 2 / 4)
 *
 * -- m1n1's EL2 rendezvous with CPU 0 not answering.  No bugcheck, no stop
 * code: a CPU that stops answering is a CPU stalled on a bus access.  sdbus
 * was state=StartPending at every panic, which is what it looks like when a
 * filter above it stalls BEFORE forwarding the START IRP.  The operator
 * eliminated ANS, the wireless DART handoff, AppleAgxGpu, the xHCI
 * instrumentation and AppleBcmBluetooth one at a time by direct experiment;
 * disabling AppleSdhc is what let the machine reach a stable desktop.
 *
 * The only thing 0.6.0.0 newly did was touch the hardware.  So:
 *
 * 1. EVERY BUS ACCESS IS OFF BY DEFAULT.  Config space, the extended-config
 *    read at 0x800, the PECONF write and the BAR aperture sample each have
 *    their own driver-key REG_DWORD and all four default to zero.  With them
 *    clear this driver's start path is byte-for-byte what 0.5.0.0 shipped --
 *    plan, rewrite two bytes of a kernel buffer, forward, revert, write the
 *    registry -- and performs no bus transaction at all.  That is the only
 *    state in which it PROVABLY cannot stall a CPU, and `hardware_access_flags`
 *    reading 0 in the telemetry is the proof.
 *
 * 2. WHEN ENABLED, EVERY ACCESS IS GATED ON POSITIVE EVIDENCE FIRST.  A
 *    liveness ladder (ntasi_sdhc_classify_liveness, host-tested, modelled on
 *    AppleBcmWifi 0.24.0.0's proven one) reads the vendor/device dword, then
 *    PCI_COMMAND/STATUS, then walks a BOUNDED capability list for PCI Express
 *    Link Status, and refuses everything downstream unless the function is
 *    answering, IS the GL9755, and the link is up.  The verdict and the raw
 *    values it was derived from are published either way.
 *
 * 3. THE APERTURE IS NEVER READ ON A FAILED START.  0.6.0.0's worst line: it
 *    mapped and read BAR[0] AFTER sdbus had failed IRP_MN_START_DEVICE, and
 *    judged the memory-decode gate from a config sample taken BEFORE the IRP
 *    went down -- stale by exactly the window that matters.  A function driver
 *    that fails start can leave the device in D3hot with its BAR no longer
 *    routed, and an MMIO read to it never completes.  The sample now requires
 *    NT_SUCCESS from sdbus, a FRESH liveness re-probe at that instant, and a
 *    granted memory descriptor that fully covers the bytes being read.
 *
 * 4. THE CLASS-LEVEL UpperFilters IS GONE.  It was belt and braces for
 *    registration and it worked, but it also loaded this image for every
 *    SDHost-class device on the machine, which widens the blast radius of any
 *    start-path fault for no remaining benefit: the per-devnode AddReg in
 *    [AppleSdhc_Install.NT.HW] is now confirmed working on hardware.
 *
 * WHAT 0.6.0.0 GOT RIGHT, AND KEEPS
 * ---------------------------------
 * The registration fix.  The devnode's UpperFilters AddReg had never landed,
 * so no build before 0.6.0.0 had ever executed the code below.  Dropping
 * Include/Needs from the .HW section fixed it, which also means every line in
 * this start path is still only one boot old.
 *
 * The translated-affinity narrowing also stays OFF.
 * IoConnectInterruptEx(CONNECT_FULLY_SPECIFIED) does not just use the caller's
 * affinity: ntoskrnl 10.0.26100 IoConnectInterruptEx (rva 0x83a2a0) calls
 * IopGetInterruptConnectionData (rva 0x83add0) and, when that succeeds,
 * requires the caller's Vector, Irql, Mode, Group AND 8-byte
 * ProcessorEnableMask to match an INTERRUPT_VECTOR_DATA entry the ARBITER
 * recorded -- returning the literal at rva 0x83a54c, 0xC00000BB
 * STATUS_NOT_SUPPORTED, when nothing matches.  A filter that narrows that mask
 * guarantees a mismatch.
 *
 * WHAT 0.8.0.0 CHANGED, AND WHY
 * -----------------------------
 * The 0.7.0.0 capture is in.  MEASURED, from the live driver software key of
 * PCI\VEN_17A0&DEV_9755&SUBSYS_975517A0&REV_01\4&25E88142&0&0008:
 *
 *   flags 0x13ff        DRIVER_ENTRY|ADD_DEVICE|HW_ID_MATCHED|ATTACHED|
 *                       START_SEEN|START_COMPLETED|both lists|both descriptors|
 *                       BUS_INTERFACE.  LOWER_IS_PDO is CLEAR, so sdbus really
 *                       is the function driver underneath this filter.
 *   raw_decision 6      REWRITE; raw flags 3 = LATCHED|MESSAGE; group 0
 *   rewrite_applied 0   STATUS_SUCCESS.  rewrite_reverted 0.
 *   lower_start_status  0xC00000A3.
 *
 * So THE RAW-GROUP REWRITE WORKS.  sdbus is past the gate at 0x140040adc that
 * this driver was written for -- the status is no longer 0xC0000001 -- and the
 * remaining failure is a different one, further into sdbus's start path.
 *
 * WHAT 0xC00000A3 ACTUALLY IS.  Not a card-level retry loop; that claim was in
 * this comment and in AppleSdhcTelemetry.h and it is wrong.  The literal
 * occurs seven times in the shipped ARM64 sdbus.sys and six of them are the
 * exhaustion exit of a 100-iteration poll of an SD HOST CONTROLLER register:
 * .text+0x37dc/+0x3808 after writing 0x02 and then 0x04 to register 0x2F
 * (SOFTWARE RESET: bit 1 SRST_CMD, bit 2 SRST_DAT) and polling those bits
 * clear, and .text+0x1c83c after polling bit 1 of register 0x2C (CLOCK
 * CONTROL: INTERNAL CLOCK STABLE).  Both go through sdbus's MMIO accessors at
 * .text+0x3050/+0x3158/+0x17160, which take the mapped register base from its
 * device extension +0x228 -- filled by MmMapIoSpaceEx over the
 * CmResourceTypeMemory descriptor whose ordinal matches the slot number, at
 * .text+0x1e0cc and .text+0x30e5c.  No card can influence either register.
 *
 * That leaves exactly three candidates, and they are indistinguishable from
 * the status alone:
 *
 *   (a) the BAR was never mapped for the slot sdbus was starting.  The byte
 *       reader returns a hardcoded 0xFF when +0x228 is NULL (.text+0x30b4),
 *       0xFF has SRST_CMD set, and the poll cannot terminate.  The way this
 *       happens with one granted BAR is a SLOT INFORMATION register (PCI
 *       config 0x40) claiming more than one slot, so read that first.
 *   (b) the BAR was mapped and reads come back all-ones -- the same symptom,
 *       from the fabric rather than from a NULL pointer.
 *   (c) the BAR was mapped, reads are real, and the controller genuinely does
 *       not complete a software reset.
 *
 * ONE MEASUREMENT SEPARATES ALL THREE: read the SDHCI register block.  0.7.0.0
 * could not, because AppleSdhcSampleAperture refuses the sample unless sdbus's
 * START SUCCEEDED -- which on this devnode it never has.
 * NtasiSdhcSampleApertureOnFailedStart lifts that one gate and raises the
 * liveness bar behind it from "permits_aperture" to "exactly OK"; see
 * APPLE_SDHC_POLICY_SAMPLE_MMIO_ON_FAILED_START.  Read
 * sdhci_capabilities_low/high and sdhci_slot_int_version: all-ones is (b),
 * plausible values are (c), and mmio_read_status still refusing is (a) or a
 * device that changed state.
 *
 * THE PECONF REPAIR IS UNCHANGED AND STAYS OFF.  Linux's
 * gli_probe_slot_gl9755() sets PECONF (PCI config 0x44) bits 30/31
 * INVERT_CD/INVERT_WP from the device tree, Apple's ADT and Asahi's
 * t600x-j314-j316.dtsi both ask for them, and nothing in the Windows stack
 * writes them -- so an empty slot reports a card.  That will matter once the
 * controller starts.  It is not what a software-reset poll is failing on.
 *
 * WHY THIS IS SAFE
 * ----------------
 *  - The RAW CM_RESOURCE_LIST is reached through a pointer that every
 *    IO_STACK_LOCATION in the stack carries identically, so editing the
 *    buffer -- not a copy of it -- is what makes sdbus see the change.  A
 *    filter is entitled to adjust Parameters.StartDevice.AllocatedResources
 *    on the way down; that is the documented purpose of sitting above the
 *    function driver.
 *  - sdbus reads that field exactly once (0x140040adc) and never again, and
 *    every value it subsequently hands IoConnectInterruptEx comes from the
 *    TRANSLATED descriptor (devext+0x2dc: Irql +0x2e0, Vector +0x2e4,
 *    Affinity +0x2e8) plus the descriptor Flags.  The sentinel therefore
 *    cannot influence the interrupt that is actually connected.
 *  - The pointer PnP passes is the devnode's own live resource list, not a
 *    per-IRP copy, so leaving the sentinel behind would permanently
 *    misreport the granted resources.  The START IRP is forwarded
 *    synchronously and the original value is restored the instant it comes
 *    back, before the IRP is completed upward.  Nothing else can observe the
 *    buffer in that window: the PnP manager holds the devnode locked with
 *    this IRP outstanding, and sdbus is the only driver below us.
 *  - Only a CmResourceTypeInterrupt descriptor carrying
 *    CM_RESOURCE_INTERRUPT_MESSAGE whose Group is already zero is touched.
 *    A line-based descriptor keeps its GSIV, the TRANSLATED list is never
 *    written at all by default, and any other shape is forwarded untouched.
 *
 * WHY WDM AND NOT KMDF
 * --------------------
 * Every other Aurora Silicon driver is KMDF, and this one deliberately is not.  KMDF's
 * filter PnP state machine forwards IRP_MN_START_DEVICE down the stack before
 * it invokes any callback that can see the resource lists -- a filter's
 * EvtDevicePrepareHardware runs after the FDO has already started -- so by the
 * time KMDF would let us look, sdbus has already refused.  The one hook that
 * runs early enough, WdfDeviceInitAssignWdmIrpPreprocessCallback, hands the
 * IRP back to the framework via WdfDeviceWdmDispatchPreprocessedIrp, which
 * does its own IoSkipCurrentIrpStackLocation; a completion routine cannot be
 * layered underneath that without corrupting the stack location count, and
 * without a completion routine the sentinel could never be restored.  A plain
 * WDM filter is roughly two hundred lines and gets both halves right.
 */

/* INITGUID must precede guiddef.h so wdmguid.h emits the interface GUID data
 * rather than an extern declaration this driver links nothing to satisfy. */
#include <initguid.h>

#include "AppleSdhc.h"

#ifndef APPLE_SDHC_ENABLE_DIAGNOSTICS
#define APPLE_SDHC_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SDHC_ENABLE_DIAGNOSTICS
#define SDHC_LOG(_level, ...) \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level), "AppleSdhc: " __VA_ARGS__))
#else
#define SDHC_LOG(_level, ...) do { } while (0)
#endif

/* A hardware ID list longer than this is not a PCI function's. */
#define APPLE_SDHC_MAX_HARDWARE_ID_BYTES 4096u

/* PCI header fields this filter reads.  wdm.h supplies PCI_WHICHSPACE_CONFIG. */
#define APPLE_SDHC_PCI_HEADER_BYTES 0x80u
#define APPLE_SDHC_PCI_COMMAND_MEMORY_SPACE 0x0002u

/*
 * Policy defaults.  EVERY BIT THAT TOUCHES THE BUS IS ZERO.
 *
 * The one behaviour left on is the raw-Group rewrite, which is a two-byte
 * store into a kernel buffer and the entire reason this driver exists.  With
 * this default the start path performs no PCI transaction of any kind, which
 * is the only configuration in which it provably cannot stall a CPU -- see the
 * boot failure in the file header.  Used when the driver key cannot be opened
 * at all, and as each value's individual default.
 */
#define APPLE_SDHC_DEFAULT_POLICY (APPLE_SDHC_POLICY_REWRITE_RAW_GROUP)

/* ==========================================================================
 * Registry
 * ========================================================================== */

static NTSTATUS AppleSdhcOpenDriverKey(_In_ PDEVICE_OBJECT Pdo,
                                       _In_ ACCESS_MASK Access,
                                       _Out_ PHANDLE Key)
{
    *Key = NULL;
    return IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DRIVER, Access, Key);
}

/*
 * One REG_DWORD, defaulted rather than failed.  A diagnostic knob whose
 * absence stopped the driver working would be worse than no knob.
 */
static ULONG AppleSdhcReadDword(_In_ HANDLE Key, _In_ PCWSTR Name,
                                _In_ ULONG Default)
{
    UNICODE_STRING name;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    PKEY_VALUE_PARTIAL_INFORMATION partial =
        (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
    ULONG returned = 0u;
    NTSTATUS status;

    RtlInitUnicodeString(&name, Name);
    status = ZwQueryValueKey(Key, &name, KeyValuePartialInformation, partial,
                             sizeof(buffer), &returned);
    if (!NT_SUCCESS(status) || partial->Type != REG_DWORD ||
        partial->DataLength != sizeof(ULONG))
        return Default;
    return *(ULONG UNALIGNED *)partial->Data;
}

/*
 * The four behavioural switches, read once at AddDevice.  Each is a single
 * REG_DWORD on the driver software key, so an operator with a live registry
 * channel can flip one and `pnputil /restart-device` without rebuilding,
 * re-signing, re-staging and rebooting.  The resulting policy word is
 * published in every telemetry record, so a capture is never ambiguous about
 * which behaviour produced it.
 */
static ULONG AppleSdhcReadPolicy(_In_ PDEVICE_OBJECT Pdo)
{
    HANDLE key = NULL;
    ULONG policy = APPLE_SDHC_DEFAULT_POLICY;
    NTSTATUS status;

    status = AppleSdhcOpenDriverKey(Pdo, KEY_READ, &key);
    if (!NT_SUCCESS(status))
        return policy;

    policy = 0u;
    if (AppleSdhcReadDword(key, APPLE_SDHC_VALUE_REWRITE_GROUP, 1u) != 0u)
        policy |= APPLE_SDHC_POLICY_REWRITE_RAW_GROUP;
    /* The four bus-touching switches.  Every default is 0. */
    if (AppleSdhcReadDword(key, APPLE_SDHC_VALUE_PROBE_CONFIG, 0u) != 0u)
        policy |= APPLE_SDHC_POLICY_PROBE_CONFIG;
    if (AppleSdhcReadDword(key, APPLE_SDHC_VALUE_PROBE_EXTENDED, 0u) != 0u)
        policy |= APPLE_SDHC_POLICY_PROBE_EXTENDED_CONFIG;
    if (AppleSdhcReadDword(key, APPLE_SDHC_VALUE_SAMPLE_MMIO, 0u) != 0u)
        policy |= APPLE_SDHC_POLICY_SAMPLE_MMIO;
    if (AppleSdhcReadDword(key, APPLE_SDHC_VALUE_SAMPLE_MMIO_FAILED_START,
                           0u) != 0u)
        policy |= APPLE_SDHC_POLICY_SAMPLE_MMIO_ON_FAILED_START;
    if (AppleSdhcReadDword(key, APPLE_SDHC_VALUE_INVERT_CD, 0u) != 0u)
        policy |= APPLE_SDHC_POLICY_INVERT_CARD_DETECT;
    if (AppleSdhcReadDword(key, APPLE_SDHC_VALUE_PIN_AFFINITY, 0u) != 0u)
        policy |= APPLE_SDHC_POLICY_PIN_AFFINITY;

    /*
     * DEPENDENT SWITCHES, RESOLVED HERE SO THE START PATH CANNOT GET IT WRONG.
     * Nothing downstream of config space may run without config space: the
     * liveness ladder IS a config read, and an aperture map or a vendor-
     * register write with no liveness evidence is precisely the access that
     * stalled CPU 0.  An operator who sets only NtasiSdhcSampleAperture gets a
     * refusal recorded, not an ungated read.
     */
    if ((policy & APPLE_SDHC_POLICY_PROBE_CONFIG) == 0u)
        policy &= ~(APPLE_SDHC_POLICY_PROBE_EXTENDED_CONFIG |
                    APPLE_SDHC_POLICY_SAMPLE_MMIO |
                    APPLE_SDHC_POLICY_INVERT_CARD_DETECT);
    /*
     * Likewise: "sample the aperture even though START failed" is a relaxation
     * of the aperture gate, not a second way to reach it.  With
     * NtasiSdhcSampleAperture clear there is no sample to relax, and resolving
     * that here means AppleSdhcSampleAperture's first gate stays the single
     * place the sample can be switched off.
     */
    if ((policy & APPLE_SDHC_POLICY_SAMPLE_MMIO) == 0u)
        policy &= ~APPLE_SDHC_POLICY_SAMPLE_MMIO_ON_FAILED_START;

    ZwClose(key);
    return policy;
}

/* ==========================================================================
 * Telemetry
 *
 * See AppleSdhcTelemetry.h for why the REG_BINARY record exists at all.  The
 * discrete REG_DWORDs below are kept, unchanged in name and meaning, because
 * ABG diagnostics and every capture script in this
 * repository already read them; the binary record is additive.
 * ========================================================================== */

static VOID AppleSdhcWriteDword(_In_ HANDLE Key, _In_ PCWSTR Name,
                                _In_ ULONG Value)
{
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, Name);
    (VOID)ZwSetValueKey(Key, &name, 0, REG_DWORD, &Value, sizeof(Value));
}

static NTSTATUS AppleSdhcWriteRecord(_In_ HANDLE Key,
                                     _In_ PAPPLE_SDHC_FILTER_EXTENSION Ext)
{
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, APPLE_SDHC_TELEMETRY_VALUE);
    return ZwSetValueKey(Key, &name, 0, REG_BINARY, &Ext->Telemetry,
                         (ULONG)sizeof(Ext->Telemetry));
}

/*
 * Publish everything that is currently known.  Callable from AddDevice (where
 * the record's whole value is that it exists at all), from the START path, and
 * from REMOVE.  Never fails the caller: a diagnostic facility must not be the
 * thing that breaks the device.
 */
static VOID AppleSdhcPublishTelemetry(_In_ PAPPLE_SDHC_FILTER_EXTENSION Ext)
{
    HANDLE key = NULL;
    NTSTATUS status;
    ULONG target = AppleSdhcTelemetryTargetDriverKey;
    struct apple_sdhc_start_telemetry_v1 *record = &Ext->Telemetry;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return;

    record->signature = APPLE_SDHC_TELEMETRY_SIGNATURE;
    record->version = APPLE_SDHC_TELEMETRY_VERSION;
    record->size = (ULONG)sizeof(*record);
    record->driver_revision = APPLE_SDHC_FILTER_REVISION;
    record->publish_count += 1u;

    status = AppleSdhcOpenDriverKey(Ext->PhysicalDeviceObject, KEY_SET_VALUE,
                                    &key);
    if (!NT_SUCCESS(status)) {
        /*
         * FALLBACK, and it is deliberately distinguishable.  The driver key
         * is recreated by a PnP reinstall; the service key is not, so a
         * record that landed here still tells the operator the filter ran.
         */
        OBJECT_ATTRIBUTES attributes;
        UNICODE_STRING path;

        RtlInitUnicodeString(
            &path,
            L"\\Registry\\Machine\\System\\CurrentControlSet\\Services"
            L"\\AppleSdhc");
        InitializeObjectAttributes(&attributes, &path,
                                   OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                                   NULL, NULL);
        status = ZwOpenKey(&key, KEY_SET_VALUE, &attributes);
        if (!NT_SUCCESS(status)) {
            record->publish_status = status;
            record->publish_target = AppleSdhcTelemetryTargetNone;
            return;
        }
        target = AppleSdhcTelemetryTargetServiceKey;
    }

    record->publish_target = target;
    record->publish_status = AppleSdhcWriteRecord(key, Ext);

    /* The legacy REG_DWORD view.  Same numbers, names frozen. */
    AppleSdhcWriteDword(key, L"NtasiSdhcFilterRevision",
                        APPLE_SDHC_FILTER_REVISION);
    AppleSdhcWriteDword(key, L"NtasiSdhcStartCount", record->start_count);
    AppleSdhcWriteDword(key, L"NtasiSdhcRawDecision", record->raw_decision);
    AppleSdhcWriteDword(key, L"NtasiSdhcRawFlags",
                        record->raw_descriptor_flags);
    AppleSdhcWriteDword(key, L"NtasiSdhcRawGroupOriginal",
                        record->raw_group_original);
    AppleSdhcWriteDword(key, L"NtasiSdhcRewriteApplied",
                        (ULONG)record->rewrite_applied);
    AppleSdhcWriteDword(key, L"NtasiSdhcRewriteReverted",
                        (ULONG)record->rewrite_reverted);
    AppleSdhcWriteDword(key, L"NtasiSdhcLowerStartStatus",
                        (ULONG)record->lower_start_status);
    AppleSdhcWriteDword(key, L"NtasiSdhcAffinityDecision",
                        record->affinity_decision);
    AppleSdhcWriteDword(key, L"NtasiSdhcAffinityGroup",
                        record->translated_group);
    AppleSdhcWriteDword(key, L"NtasiSdhcAffinityOriginalLow",
                        (ULONG)(record->translated_affinity & 0xffffffffull));
    AppleSdhcWriteDword(key, L"NtasiSdhcAffinityOriginalHigh",
                        (ULONG)(record->translated_affinity >> 32));
    AppleSdhcWriteDword(key, L"NtasiSdhcAffinityPinnedLow",
                        (ULONG)(record->pinned_affinity_candidate &
                                0xffffffffull));
    AppleSdhcWriteDword(key, L"NtasiSdhcAffinityPinnedHigh",
                        (ULONG)(record->pinned_affinity_candidate >> 32));
    AppleSdhcWriteDword(key, L"NtasiSdhcAffinityApplied",
                        (ULONG)record->affinity_applied);
    AppleSdhcWriteDword(key, L"NtasiSdhcAffinityReverted",
                        (ULONG)record->affinity_reverted);
    /* 0.6.0.0 additions, the three an operator reads first. */
    AppleSdhcWriteDword(key, L"NtasiSdhcFlags", record->flags);
    AppleSdhcWriteDword(key, L"NtasiSdhcPolicyFlags", record->policy_flags);
    AppleSdhcWriteDword(key, L"NtasiSdhcPnpMinorsSeen",
                        record->pnp_minor_seen_low);
    /*
     * 0.7.0.0.  These two are the first thing to read after a boot that had
     * to be recovered: hardware_access_flags reading 0 is positive proof the
     * start path issued no bus transaction, and the liveness verdict says
     * which rung of the ladder refused when it did.
     */
    AppleSdhcWriteDword(key, L"NtasiSdhcHardwareAccess",
                        record->hardware_access_flags);
    AppleSdhcWriteDword(key, L"NtasiSdhcLiveness", record->liveness);
    /*
     * 0.9.0.0.  The width verdict is the single value this whole package now
     * exists to produce, and until this change it was reachable only by
     * decoding the REG_BINARY record -- the INF's own changelog claimed the
     * filter "publishes NtasiSdhcWidthVerdict" while nothing wrote it.  The
     * three raw samples go with it: a verdict without the numbers it was
     * derived from cannot be re-checked, and NtasiSdhcHardwareAccess bit
     * APPLE_SDHC_HW_APERTURE_READ (0x100) is what says whether they were
     * sampled at all.  A zero here with that bit clear means "not probed",
     * NOT "probed and read zero".
     */
    AppleSdhcWriteDword(key, L"NtasiSdhcWidthVerdict",
                        record->sdhci_width_verdict);
    /*
     * 0.10.0.0.  WHY THE SAMPLE DID OR DID NOT HAPPEN, discretely.  The width
     * verdict alone cannot distinguish "probed, and the device answered
     * consistently" from "never probed", and the five gates in
     * AppleSdhcSampleAperture refuse for five different reasons that need
     * different fixes.  mmio_read_status names which gate refused
     * (enum apple_sdhc_mmio_read_status: 1 = read, 4 = decode disabled,
     * 5 = no config access, 8 = disabled by policy, 11 = failed-start liveness),
     * liveness_at_aperture is the fresh ladder verdict it refused on
     * (9 = OK is the only value the failed-start path accepts), and the command
     * word is the direct evidence -- bit 1 clear is Memory Space Enable off,
     * which is the single most likely reason this probe returns nothing.
     */
    AppleSdhcWriteDword(key, L"NtasiSdhcMmioReadStatus",
                        record->mmio_read_status);
    AppleSdhcWriteDword(key, L"NtasiSdhcLivenessAtAperture",
                        record->liveness_at_aperture);
    AppleSdhcWriteDword(key, L"NtasiSdhcCommandStatusAtAperture",
                        record->config_command_status_at_aperture);
    AppleSdhcWriteDword(key, L"NtasiSdhcVendorDeviceAtAperture",
                        record->config_vendor_device_at_aperture);
    AppleSdhcWriteDword(key, L"NtasiSdhcClockControlU32",
                        record->sdhci_clock_control);
    AppleSdhcWriteDword(key, L"NtasiSdhcClockControlU16",
                        record->sdhci_clock_control_u16);
    AppleSdhcWriteDword(key, L"NtasiSdhcSoftwareResetU8",
                        record->sdhci_software_reset_u8);
    AppleSdhcWriteDword(key, L"NtasiSdhcCapabilitiesU32",
                        record->sdhci_capabilities_low);
    AppleSdhcWriteDword(key, L"NtasiSdhcCapabilitiesU16",
                        record->sdhci_capabilities_u16);
    ZwClose(key);
}

/* ==========================================================================
 * Binding guard
 * ========================================================================== */

/*
 * The INF binds PCI\VEN_17A0&DEV_9755 and nothing else, so in a correct
 * install this always returns TRUE.  It matters more than it used to: 0.6.0.0
 * also registers this service in the SDHost CLASS UpperFilters list, so that
 * the filter reaches the devnode even when the per-device AddReg does not
 * land.  A class filter is offered every SDHost device on the machine, and
 * this check is what keeps it out of every stack but the one it was reasoned
 * about.  A device that does not match is declined outright: AddDevice returns
 * success without creating a device object, which leaves the stack exactly as
 * PnP built it.
 */
static BOOLEAN AppleSdhcPdoIsTheSdReader(_In_ PDEVICE_OBJECT Pdo)
{
    NTSTATUS status;
    ULONG length = 0u;
    PWCHAR ids;
    UNICODE_STRING prefix;
    SIZE_T characters;
    SIZE_T index;
    BOOLEAN matched = FALSE;

    RtlInitUnicodeString(&prefix, APPLE_SDHC_HARDWARE_ID_PREFIX);

    status = IoGetDeviceProperty(Pdo, DevicePropertyHardwareID, 0u, NULL,
                                 &length);
    if (status != STATUS_BUFFER_TOO_SMALL || length < sizeof(WCHAR) ||
        length > APPLE_SDHC_MAX_HARDWARE_ID_BYTES)
        return FALSE;

    ids = (PWCHAR)ExAllocatePool2(POOL_FLAG_PAGED, length,
                                  APPLE_SDHC_POOL_TAG);
    if (ids == NULL)
        return FALSE;

    status = IoGetDeviceProperty(Pdo, DevicePropertyHardwareID, length, ids,
                                 &length);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(ids, APPLE_SDHC_POOL_TAG);
        return FALSE;
    }

    /*
     * REG_MULTI_SZ, walked against the returned byte count rather than
     * trusting the double NUL: an unterminated buffer must end the walk, not
     * run off the allocation.
     */
    characters = length / sizeof(WCHAR);
    index = 0u;
    while (index < characters && ids[index] != L'\0') {
        SIZE_T start = index;
        UNICODE_STRING id;

        while (index < characters && ids[index] != L'\0')
            ++index;
        if (index >= characters)
            break;
        if ((index - start) > (SIZE_T)(MAXUSHORT / sizeof(WCHAR)))
            break;

        id.Buffer = &ids[start];
        id.Length = (USHORT)((index - start) * sizeof(WCHAR));
        id.MaximumLength = id.Length;
        if (RtlPrefixUnicodeString(&prefix, &id, TRUE)) {
            matched = TRUE;
            break;
        }
        ++index;
    }

    ExFreePoolWithTag(ids, APPLE_SDHC_POOL_TAG);
    return matched;
}

/*
 * Is this driver already attached to this PDO?
 *
 * 0.6.0.0 registers the filter in TWO places -- the devnode's own
 * UpperFilters and the SDHost class UpperFilters -- because the devnode AddReg
 * demonstrably failed to land and a filter that is not in the stack is worth
 * nothing.  PnP concatenates the class list and the device list without
 * de-duplicating them, so a correct install now offers this driver the same
 * PDO twice.  Two stacked copies would both plan, both rewrite and both revert
 * the same two bytes; the inner one would see the outer one's sentinel and
 * report GROUP_ALREADY_SET, which is harmless but makes every capture ambiguous
 * about which copy produced it.  Refusing the second is cheaper than reasoning
 * about it.
 *
 * The walk is over this driver's own device chain, which the I/O manager
 * mutates only under IoCreateDevice/IoDeleteDevice.  Both AddDevice calls for
 * one devnode are made by the PnP manager from the same thread while it builds
 * that devnode's stack, so there is no concurrent creator to race here.
 */
static BOOLEAN AppleSdhcAlreadyAttached(_In_ PDRIVER_OBJECT DriverObject,
                                        _In_ PDEVICE_OBJECT Pdo)
{
    PDEVICE_OBJECT device;

    for (device = DriverObject->DeviceObject; device != NULL;
         device = device->NextDevice) {
        PAPPLE_SDHC_FILTER_EXTENSION extension =
            (PAPPLE_SDHC_FILTER_EXTENSION)device->DeviceExtension;

        if (extension != NULL && extension->PhysicalDeviceObject == Pdo)
            return TRUE;
    }
    return FALSE;
}

/* ==========================================================================
 * PCI configuration space
 *
 * BUS_INTERFACE_STANDARD is the same mechanism sdbus itself uses to read the
 * Slot Information Register at offset 0x40, so nothing here is a new kind of
 * access for this devnode.  Config space always completes, which is what makes
 * it the safe half of the hardware sample: the MMIO half below is gated.
 * ========================================================================== */

static NTSTATUS AppleSdhcQueryBusInterface(
    _In_ PAPPLE_SDHC_FILTER_EXTENSION Extension)
{
    KEVENT event;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    PIO_STACK_LOCATION stack;
    NTSTATUS status;

    RtlZeroMemory(&Extension->BusInterface, sizeof(Extension->BusInterface));
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_PNP, Extension->LowerDeviceObject,
                                       NULL, 0, NULL, &event, &iosb);
    if (irp == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    /*
     * A PnP IRP's IoStatus.Status starts as STATUS_NOT_SUPPORTED by contract:
     * it is what a stack that handles nothing leaves behind, and it is the
     * value the PnP manager reports when nobody claims the request.  Setting
     * it explicitly is what makes "no bus driver answered" a real answer here.
     */
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    stack = IoGetNextIrpStackLocation(irp);
    stack->MajorFunction = IRP_MJ_PNP;
    stack->MinorFunction = IRP_MN_QUERY_INTERFACE;
    stack->Parameters.QueryInterface.InterfaceType = &GUID_BUS_INTERFACE_STANDARD;
    stack->Parameters.QueryInterface.Size = sizeof(BUS_INTERFACE_STANDARD);
    stack->Parameters.QueryInterface.Version = 1;
    stack->Parameters.QueryInterface.Interface =
        (PINTERFACE)&Extension->BusInterface;
    stack->Parameters.QueryInterface.InterfaceSpecificData = NULL;

    status = IoCallDriver(Extension->LowerDeviceObject, irp);
    if (status == STATUS_PENDING) {
        (VOID)KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    if (!NT_SUCCESS(status))
        return status;
    if (Extension->BusInterface.GetBusData == NULL)
        return STATUS_NOT_SUPPORTED;

    Extension->BusInterfaceValid = TRUE;
    return STATUS_SUCCESS;
}

/*
 * uint32_t rather than ULONG throughout: the telemetry record is a fixed-width
 * ABI declared in stdint types, and on this target ULONG is `unsigned long`
 * while uint32_t is `unsigned int` -- the same width and a different type.
 * Bouncing through an explicit ULONG local keeps the bus interface's own
 * signature honoured without a cast that would hide a width change.
 */
static ULONG AppleSdhcReadConfig(_In_ PAPPLE_SDHC_FILTER_EXTENSION Extension,
                                 _In_ ULONG Offset, _Out_ uint32_t *Value)
{
    ULONG local = 0u;
    ULONG bytes;

    *Value = 0u;
    if (!Extension->BusInterfaceValid)
        return 0u;
    bytes = Extension->BusInterface.GetBusData(
        Extension->BusInterface.Context, PCI_WHICHSPACE_CONFIG, &local, Offset,
        sizeof(local));
    *Value = (uint32_t)local;
    return bytes;
}

static ULONG AppleSdhcWriteConfig(_In_ PAPPLE_SDHC_FILTER_EXTENSION Extension,
                                  _In_ ULONG Offset, _In_ uint32_t Value)
{
    ULONG local = (ULONG)Value;

    if (!Extension->BusInterfaceValid ||
        Extension->BusInterface.SetBusData == NULL)
        return 0u;
    return Extension->BusInterface.SetBusData(
        Extension->BusInterface.Context, PCI_WHICHSPACE_CONFIG, &local, Offset,
        sizeof(local));
}

/*
 * The liveness ladder's dword reader, in the shape ntasi_sdhc_find_pcie_capability
 * wants.  Records that a bus transaction was ATTEMPTED before it is issued, so
 * the telemetry says what the machine was doing at the instant it stopped
 * answering rather than only what it finished.
 */
static bool AppleSdhcConfigReadCallback(void *Context, uint32_t Offset,
                                        uint32_t *Value)
{
    PAPPLE_SDHC_FILTER_EXTENSION extension =
        (PAPPLE_SDHC_FILTER_EXTENSION)Context;

    extension->Telemetry.hardware_access_flags |=
        APPLE_SDHC_HW_CONFIG_CAPABILITY_WALK;
    return AppleSdhcReadConfig(extension, Offset, Value) == sizeof(uint32_t);
}

/*
 * Establish whether this function may be touched at all, and publish the
 * evidence either way.
 *
 * ORDER IS THE WHOLE DESIGN.  Each read is only issued once the previous one
 * has said the function is answering:
 *
 *   1. the vendor/device dword at 0x00 -- the cheapest true statement
 *      available, and the same first read AppleBcmWifi 0.24.0.0 makes;
 *   2. PCI_COMMAND/STATUS at 0x04;
 *   3. BAR0 at 0x10, compared against the base PnP assigned;
 *   4. a BOUNDED capability-list walk for PCI Express Link Status.
 *
 * `Expected` is the BAR0 base from the granted resource list, or 0 when PnP
 * granted none -- in which case the caller has already refused.
 */
static uint32_t AppleSdhcProbeLiveness(
    _In_ PAPPLE_SDHC_FILTER_EXTENSION Extension, _In_ uint32_t ExpectedBar0,
    _In_ BOOLEAN PublishSample, _Out_ uint32_t *VendorDevice,
    _Out_ uint32_t *CommandStatus)
{
    struct apple_sdhc_start_telemetry_v1 *record = &Extension->Telemetry;
    uint32_t bar0 = 0u;
    uint32_t capability = 0u;
    uint32_t linkStatus = 0u;
    uint32_t linkCapabilities = 0u;
    int linkStatusValid = 0;

    *VendorDevice = 0xffffffffu;
    *CommandStatus = 0xffffffffu;

    record->hardware_access_flags |= APPLE_SDHC_HW_CONFIG_FIRST_READ;
    if (AppleSdhcReadConfig(Extension, 0u, VendorDevice) !=
        sizeof(uint32_t)) {
        record->config_probe_status = AppleSdhcConfigFirstReadFailed;
        return (uint32_t)NTASI_SDHC_LIVENESS_CONFIG_UNREADABLE;
    }
    /*
     * Bail on the FIRST read if nothing is there.  Every further read would be
     * to the same non-answering function, and on this fabric the second one is
     * as likely to hang as the first was to return.
     */
    if (*VendorDevice == 0xffffffffu || (*VendorDevice & 0xffffu) == 0xffffu ||
        (*VendorDevice & 0xffffu) == 0u)
        return ntasi_sdhc_classify_liveness(*VendorDevice, 0xffffffffu, 0u, 0u,
                                            0u, 0);
    if (*VendorDevice != NTASI_SDHC_PCI_VENDOR_DEVICE)
        return ntasi_sdhc_classify_liveness(*VendorDevice, 0xffffffffu, 0u, 0u,
                                            0u, 0);

    record->hardware_access_flags |= APPLE_SDHC_HW_CONFIG_HEADER;
    (VOID)AppleSdhcReadConfig(Extension, 0x04u, CommandStatus);
    (VOID)AppleSdhcReadConfig(Extension, 0x10u, &bar0);

    if (ntasi_sdhc_find_pcie_capability(AppleSdhcConfigReadCallback, Extension,
                                        &capability) &&
        capability != 0u) {
        uint32_t linkDword = 0u;

        /*
         * Link Capabilities FIRST, and the Link Status verdict is gated on it.
         * DL Link Active is an optional bit that an Endpoint is permitted to
         * hardwire to zero (PCIe Base r5.0 7.5.3.8), and the GL9755 does: the
         * 0.7.0.0 capture that reported LINK_DOWN had already read
         * 0x975517a0 out of this same config space, which is impossible over
         * a link that is not in DL_Active.  Reading the capability rather than
         * the status is what turns "the bit is clear" into "the bit means
         * nothing on this part".  See NTASI_SDHC_PCIE_LINK_DLL_ACTIVE_REPORTING.
         */
        if (AppleSdhcReadConfig(Extension,
                                capability +
                                    NTASI_SDHC_PCIE_CAP_LINK_CAPABILITIES,
                                &linkCapabilities) != sizeof(uint32_t))
            linkCapabilities = 0u;

        if (AppleSdhcReadConfig(Extension,
                                capability +
                                    NTASI_SDHC_PCIE_CAP_LINK_CONTROL_STATUS,
                                &linkDword) == sizeof(uint32_t) &&
            linkDword != 0xffffffffu) {
            linkStatus = (linkDword >> 16) & 0xffffu;
            linkStatusValid =
                ntasi_sdhc_link_status_is_evidence(linkCapabilities) ? 1 : 0;
        }
    }

    /*
     * Only the FIRST probe fills the v1 fields.  The second one runs at the
     * aperture gate and publishes into its own *_at_aperture fields, because
     * a record whose "before START" values were silently replaced by "after
     * START" values is the same class of defect as 0.6.0.0's stale
     * memory-decode check.
     */
    if (PublishSample) {
        record->config_pcie_cap_offset = capability;
        record->config_link_status = linkStatus;
        /*
         * Published so the gate above is auditable from the record alone:
         * bit 20 set means a clear DL_Active really was a down link, bit 20
         * clear means the bit was never evidence.  Without this a future
         * capture can only see the verdict, which is exactly how the first
         * one was misread.
         */
        record->config_link_capabilities = linkCapabilities;
        record->config_bar0 = bar0;
    }
    return ntasi_sdhc_classify_liveness(*VendorDevice, *CommandStatus, bar0,
                                        ExpectedBar0, linkStatus,
                                        linkStatusValid);
}

/*
 * Sample what config space can tell us about the GL9755, then -- only when
 * explicitly enabled AND only once the ladder has approved it -- perform
 * Linux's INVERT_CD/INVERT_WP repair.
 *
 * NOTHING HERE RUNS BY DEFAULT.  With NtasiSdhcProbeConfigSpace clear this
 * function issues no bus transaction, records why, and returns.  That is the
 * shipped default, and it is what makes the start path survivable on a machine
 * whose SD rail is `power-gate-with-media` -- macOS keeps the GL9755's power
 * and PCIe port 1 down until a card is inserted (README.md section 3), and
 * nothing in a cold Windows boot chain asserts it.
 *
 * When enabled, PECONF is still repairable in states where the APERTURE is
 * not: config space answers while memory decode is off and while the BARs have
 * reverted, so ntasi_sdhc_liveness_permits_config() is deliberately weaker than
 * ntasi_sdhc_liveness_permits_aperture().
 *
 * The write follows gli_probe_slot_gl9755() exactly: raise the vendor
 * write-enable at 0x800 bit 0, set the two PECONF bits, drop the write-enable
 * again.  It runs BEFORE the START IRP is forwarded, because sdbus probes the
 * slot inside its own start processing and a repair that lands afterwards
 * repairs nothing this boot.
 */
static VOID AppleSdhcSampleConfigSpace(
    _In_ PAPPLE_SDHC_FILTER_EXTENSION Extension, _In_ uint32_t ExpectedBar0,
    _In_ BOOLEAN ApertureGranted)
{
    struct apple_sdhc_start_telemetry_v1 *record = &Extension->Telemetry;
    uint32_t vendorDevice = 0xffffffffu;
    uint32_t commandStatus = 0xffffffffu;
    uint32_t value = 0u;

    record->config_probe_status = AppleSdhcConfigDisabledByPolicy;
    if ((record->policy_flags & APPLE_SDHC_POLICY_PROBE_CONFIG) == 0u)
        return;
    if (!Extension->BusInterfaceValid) {
        record->config_probe_status = AppleSdhcConfigNoBusInterface;
        return;
    }
    /*
     * PnP granting a memory descriptor is the only evidence available, without
     * touching the bus, that something once arbitrated a BAR for this function
     * -- i.e. that pci.sys read its config space and got an answer.  With no
     * granted aperture there is no such evidence, and the first read is a leap.
     */
    if (!ApertureGranted) {
        record->config_probe_status = AppleSdhcConfigNoGrantedAperture;
        return;
    }

    record->liveness = AppleSdhcProbeLiveness(Extension, ExpectedBar0, TRUE,
                                              &vendorDevice, &commandStatus);
    record->config_vendor_device = vendorDevice;
    record->config_command_status = commandStatus;
    record->config_read_bytes =
        (record->liveness == (uint32_t)NTASI_SDHC_LIVENESS_CONFIG_UNREADABLE)
            ? 0u
            : (ULONG)sizeof(uint32_t);

    if (!ntasi_sdhc_liveness_permits_config(record->liveness)) {
        if (record->config_probe_status == AppleSdhcConfigDisabledByPolicy)
            record->config_probe_status = AppleSdhcConfigRefusedLiveness;
        SDHC_LOG(DPFLTR_WARNING_LEVEL,
                 "liveness %u refuses config access; touching nothing\n",
                 record->liveness);
        return;
    }

    record->hardware_access_flags |= APPLE_SDHC_HW_CONFIG_VENDOR;
    (VOID)AppleSdhcReadConfig(Extension, APPLE_SDHC_PCI_SLOT_INFORMATION,
                              &record->config_slot_information);
    (VOID)AppleSdhcReadConfig(Extension, APPLE_SDHC_PCI_PECONF,
                              &record->config_peconf);
    (VOID)AppleSdhcReadConfig(Extension, APPLE_SDHC_PCI_CFG2,
                              &record->config_cfg2);
    (VOID)AppleSdhcReadConfig(Extension, APPLE_SDHC_PCI_SERDES,
                              &record->config_serdes);
    record->config_peconf_after = record->config_peconf;
    record->config_probe_status = AppleSdhcConfigRead;

    /*
     * EXTENDED CONFIG SPACE, behind its own switch.  0x800 is past the
     * 256-byte legacy window and is reachable only through ECAM; this project
     * has never confirmed that Apple's apcie routes ECAM that far for an
     * endpoint, and an unrouted config read is the single most suspect access
     * in 0.6.0.0's start path.
     */
    if ((record->policy_flags & APPLE_SDHC_POLICY_PROBE_EXTENDED_CONFIG) ==
        0u)
        return;
    record->hardware_access_flags |= APPLE_SDHC_HW_CONFIG_EXTENDED;
    (VOID)AppleSdhcReadConfig(Extension, APPLE_SDHC_PCI_VENDOR_UNLOCK,
                              &record->config_vendor_unlock);
    record->config_probe_status = AppleSdhcConfigReadWithExtended;

    if ((record->policy_flags & APPLE_SDHC_POLICY_INVERT_CARD_DETECT) == 0u)
        return;
    if ((record->config_peconf & (APPLE_SDHC_PECONF_INVERT_CD |
                                 APPLE_SDHC_PECONF_INVERT_WP)) ==
        (APPLE_SDHC_PECONF_INVERT_CD | APPLE_SDHC_PECONF_INVERT_WP)) {
        record->flags |= APPLE_SDHC_FLAG_PECONF_ALREADY_SET;
        return;
    }

    record->hardware_access_flags |= APPLE_SDHC_HW_CONFIG_WRITE;
    /* gl9755_wt_on(): the vendor registers are write-protected until this. */
    (VOID)AppleSdhcReadConfig(Extension, APPLE_SDHC_PCI_VENDOR_UNLOCK, &value);
    (VOID)AppleSdhcWriteConfig(Extension, APPLE_SDHC_PCI_VENDOR_UNLOCK,
                               value | APPLE_SDHC_VENDOR_UNLOCK_BIT);

    (VOID)AppleSdhcWriteConfig(Extension, APPLE_SDHC_PCI_PECONF,
                               record->config_peconf |
                                   APPLE_SDHC_PECONF_INVERT_CD |
                                   APPLE_SDHC_PECONF_INVERT_WP);

    /* gl9755_wt_off(). */
    (VOID)AppleSdhcWriteConfig(Extension, APPLE_SDHC_PCI_VENDOR_UNLOCK,
                               value & ~APPLE_SDHC_VENDOR_UNLOCK_BIT);

    /* Read back rather than assume: a vendor register that refuses a write is
     * exactly the shape of failure this project has hit on the CD3217. */
    (VOID)AppleSdhcReadConfig(Extension, APPLE_SDHC_PCI_PECONF,
                              &record->config_peconf_after);
    if (record->config_peconf_after != record->config_peconf)
        record->flags |= APPLE_SDHC_FLAG_PECONF_WRITTEN;
    SDHC_LOG(DPFLTR_WARNING_LEVEL,
             "PECONF 0x%08x -> 0x%08x (INVERT_CD|INVERT_WP requested)\n",
             record->config_peconf, record->config_peconf_after);
}

/* ==========================================================================
 * SDHCI register sample
 *
 * FIVE GATES, IN ORDER, AND EVERY ONE OF THEM EXISTS BECAUSE 0.6.0.0 DID NOT
 * HAVE IT:
 *
 *   1. NtasiSdhcSampleAperture must be set.  It defaults to 0.
 *   2. sdbus's START must have SUCCEEDED -- unless
 *      NtasiSdhcSampleApertureOnFailedStart is ALSO set, which is new in
 *      0.8.0.0 and is what makes the failing case measurable at all.
 *      0.6.0.0 read the aperture on the FAILING path, which is exactly when
 *      the device may have been dropped to D3hot with its BAR unrouted.  A
 *      successful start is also positive proof that sdbus itself just mapped
 *      and read this same register block.  When the opt-in relaxes this gate,
 *      gate 3 below is tightened from "permits_aperture" to "exactly OK", so
 *      the evidence required goes up rather than down: 0.6.0.0's defect was
 *      reading with a STALE sample, not reading after a failure.
 *   3. A FRESH liveness re-probe, taken now rather than before the IRP went
 *      down.  0.6.0.0 judged memory decode from a sample that was stale by
 *      precisely the window in which the device could have changed state.
 *   4. The granted memory descriptor must fully cover the bytes being read.
 *   5. The mapping is bounded to that granted length.
 * ========================================================================== */

static VOID AppleSdhcSampleAperture(_In_ PAPPLE_SDHC_FILTER_EXTENSION Extension,
                                    _In_ uint64_t Base, _In_ uint32_t Length,
                                    _In_ BOOLEAN StartSucceeded)
{
    struct apple_sdhc_start_telemetry_v1 *record = &Extension->Telemetry;
    PHYSICAL_ADDRESS physical;
    volatile UCHAR *aperture;
    uint32_t vendorDevice = 0xffffffffu;
    uint32_t commandStatus = 0xffffffffu;

    record->aperture_required_length = APPLE_SDHC_MMIO_MINIMUM_LENGTH;
    if ((record->policy_flags & APPLE_SDHC_POLICY_SAMPLE_MMIO) == 0u) {
        record->mmio_read_status = AppleSdhcMmioDisabledByPolicy;
        return;
    }
    if (!StartSucceeded &&
        (record->policy_flags &
         APPLE_SDHC_POLICY_SAMPLE_MMIO_ON_FAILED_START) == 0u) {
        record->mmio_read_status = AppleSdhcMmioRefusedStartFailed;
        return;
    }
    if (Base == 0u) {
        record->mmio_read_status = AppleSdhcMmioNoAperture;
        return;
    }
    if (!ntasi_sdhc_aperture_permits(Base, Length,
                                     APPLE_SDHC_MMIO_MINIMUM_LENGTH)) {
        record->mmio_read_status = AppleSdhcMmioApertureTooSmall;
        return;
    }
    if (!Extension->BusInterfaceValid ||
        (record->policy_flags & APPLE_SDHC_POLICY_PROBE_CONFIG) == 0u) {
        record->mmio_read_status = AppleSdhcMmioNoConfigAccess;
        return;
    }

    /* Gate 3: FRESH evidence, taken here, not reused from before the IRP. */
    record->hardware_access_flags |= APPLE_SDHC_HW_CONFIG_REPROBE;
    record->liveness_at_aperture = AppleSdhcProbeLiveness(
        Extension, (uint32_t)(Base & 0xffffffffu), FALSE, &vendorDevice,
        &commandStatus);
    record->config_vendor_device_at_aperture = vendorDevice;
    record->config_command_status_at_aperture = commandStatus;
    if (!ntasi_sdhc_liveness_permits_aperture(record->liveness_at_aperture)) {
        record->mmio_read_status =
            (record->liveness_at_aperture ==
             (uint32_t)NTASI_SDHC_LIVENESS_MEMORY_DISABLED)
                ? (ULONG)AppleSdhcMmioDecodeDisabled
                : (ULONG)AppleSdhcMmioRefusedLiveness;
        SDHC_LOG(DPFLTR_WARNING_LEVEL,
                 "liveness %u refuses the aperture; not mapping BAR0\n",
                 record->liveness_at_aperture);
        return;
    }
    /*
     * On the FAILED-start path the bar is raised: nothing short of a clean
     * NTASI_SDHC_LIVENESS_OK is accepted.  ERROR_LATCHED is good enough after
     * a successful start -- sdbus has just driven this same register block, so
     * the device is demonstrably decoding -- but after a failure there is no
     * such witness, and a latched error is the one clue available that the
     * function has already had trouble answering.
     */
    if (!StartSucceeded &&
        record->liveness_at_aperture != (uint32_t)NTASI_SDHC_LIVENESS_OK) {
        record->mmio_read_status = AppleSdhcMmioRefusedFailedStartLiveness;
        SDHC_LOG(DPFLTR_WARNING_LEVEL,
                 "start failed and liveness is %u, not OK; not mapping BAR0\n",
                 record->liveness_at_aperture);
        return;
    }

    physical.QuadPart = (LONGLONG)Base;
    aperture = (volatile UCHAR *)MmMapIoSpaceEx(
        physical, APPLE_SDHC_MMIO_MINIMUM_LENGTH, PAGE_READWRITE | PAGE_NOCACHE);
    if (aperture == NULL) {
        record->mmio_read_status = AppleSdhcMmioMapFailed;
        return;
    }
    record->hardware_access_flags |= APPLE_SDHC_HW_APERTURE_MAPPED;

    record->hardware_access_flags |= APPLE_SDHC_HW_APERTURE_READ;
    record->sdhci_present_state =
        READ_REGISTER_ULONG((volatile ULONG *)(aperture +
                                               APPLE_SDHC_MMIO_PRESENT_STATE));
    record->sdhci_host_control =
        READ_REGISTER_ULONG((volatile ULONG *)(aperture +
                                               APPLE_SDHC_MMIO_HOST_CONTROL));
    record->sdhci_clock_control =
        READ_REGISTER_ULONG((volatile ULONG *)(aperture +
                                               APPLE_SDHC_MMIO_CLOCK_CONTROL));
    record->sdhci_int_status =
        READ_REGISTER_ULONG((volatile ULONG *)(aperture +
                                               APPLE_SDHC_MMIO_INT_STATUS));
    record->sdhci_capabilities_low = READ_REGISTER_ULONG(
        (volatile ULONG *)(aperture + APPLE_SDHC_MMIO_CAPABILITIES_LOW));
    record->sdhci_capabilities_high = READ_REGISTER_ULONG(
        (volatile ULONG *)(aperture + APPLE_SDHC_MMIO_CAPABILITIES_HIGH));
    record->sdhci_slot_int_version = READ_REGISTER_ULONG(
        (volatile ULONG *)(aperture + APPLE_SDHC_MMIO_SLOT_INT_VERSION));

    /*
     * ACCESS-WIDTH PROBES.  Read immediately after their ULONG counterparts,
     * over the same mapping, so the comparison cannot be spoiled by the device
     * changing state in between.  These are the only sub-word reads this
     * driver performs, and they exist because sdbus polls at sub-word width
     * and nothing else in this project ever has -- including the m1n1 session
     * that cleared the controller of every other suspicion, whose proxy could
     * not read sub-word at all.  See the version 3 block in
     * AppleSdhcTelemetry.h.
     */
    record->sdhci_clock_control_u16 = (uint32_t)READ_REGISTER_USHORT(
        (volatile USHORT *)(aperture + APPLE_SDHC_MMIO_CLOCK_CONTROL));
    record->sdhci_software_reset_u8 = (uint32_t)READ_REGISTER_UCHAR(
        (volatile UCHAR *)(aperture + APPLE_SDHC_MMIO_SOFTWARE_RESET));
    record->sdhci_capabilities_u16 = (uint32_t)READ_REGISTER_USHORT(
        (volatile USHORT *)(aperture + APPLE_SDHC_MMIO_CAPABILITIES_LOW));
    record->sdhci_width_verdict = ntasi_sdhc_classify_width(
        record->sdhci_clock_control, record->sdhci_capabilities_low,
        record->sdhci_clock_control_u16, record->sdhci_software_reset_u8,
        record->sdhci_capabilities_u16);

    record->mmio_read_status = StartSucceeded
                                   ? (ULONG)AppleSdhcMmioRead
                                   : (ULONG)AppleSdhcMmioReadAfterFailedStart;

    MmUnmapIoSpace((PVOID)aperture, APPLE_SDHC_MMIO_MINIMUM_LENGTH);
    SDHC_LOG(DPFLTR_INFO_LEVEL,
             "SDHCI present=0x%08x caps=0x%08x/%08x version=0x%08x\n",
             record->sdhci_present_state, record->sdhci_capabilities_low,
             record->sdhci_capabilities_high, record->sdhci_slot_int_version);
}

/* ==========================================================================
 * START path
 * ========================================================================== */

NTSTATUS AppleSdhcSignalCompletion(_In_ PDEVICE_OBJECT DeviceObject,
                                   _In_ PIRP Irp, _In_reads_opt_(_Inexpressible_("varies")) PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    /* We keep the IRP; the START dispatch completes it after restoring. */
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/*
 * Send the IRP down and do not return until sdbus has finished with it.  The
 * event lives on this thread's stack, which is safe precisely because the
 * wait below cannot be skipped.  PnP dispatch is always PASSIVE_LEVEL, so the
 * wait -- and the restore and telemetry that follow it -- are legal.
 */
static NTSTATUS AppleSdhcForwardSynchronously(
    _In_ PAPPLE_SDHC_FILTER_EXTENSION Extension, _In_ PIRP Irp)
{
    KEVENT event;
    NTSTATUS status;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    /*
     * Copy rather than skip: the completion routine needs a stack location of
     * its own.  Both locations carry the same AllocatedResources pointer, so
     * the edit made below is visible to sdbus either way.
     */
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, AppleSdhcSignalCompletion, &event, TRUE, TRUE,
                           TRUE);

    /*
     * Wait unconditionally rather than only on STATUS_PENDING.  The completion
     * routine returns STATUS_MORE_PROCESSING_REQUIRED, so this IRP is ours
     * again either way, and the event is a NotificationEvent that the
     * completion routine has already signalled on the synchronous path -- so
     * the wait returns immediately there and costs nothing.  The conditional
     * form is correct only if every driver below obeys the "returned non-
     * PENDING implies already completed" rule; this form does not care.
     */
    (VOID)IoCallDriver(Extension->LowerDeviceObject, Irp);
    (VOID)KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    status = Irp->IoStatus.Status;
    return status;
}

/* Copy one planner's view of a descriptor into the published record. */
static VOID AppleSdhcRecordRawDescriptor(
    _In_ PAPPLE_SDHC_FILTER_EXTENSION Extension, _In_opt_ PCM_RESOURCE_LIST Raw)
{
    struct apple_sdhc_start_telemetry_v1 *record = &Extension->Telemetry;
    struct ntasi_sdhc_descriptor_view view;

    record->raw_decision = (ULONG)Extension->Plan.decision;
    record->raw_descriptor_flags = Extension->Plan.flags;
    record->raw_group_original = Extension->Plan.original_group;
    if (!ntasi_sdhc_read_interrupt_view((const UCHAR *)Raw,
                                        NTASI_SDHC_MAX_RESOURCE_LIST_BYTES,
                                        Extension->Plan.descriptor_offset,
                                        &view))
        return;
    record->raw_message_count = view.union_second;
    record->raw_vector = view.vector;
    record->raw_affinity = view.affinity;
    record->flags |= APPLE_SDHC_FLAG_RAW_DESCRIPTOR_READ;
}

static VOID AppleSdhcRecordTranslatedDescriptor(
    _In_ PAPPLE_SDHC_FILTER_EXTENSION Extension,
    _In_opt_ PCM_RESOURCE_LIST Translated)
{
    struct apple_sdhc_start_telemetry_v1 *record = &Extension->Telemetry;
    struct ntasi_sdhc_descriptor_view view;

    record->affinity_decision = (ULONG)Extension->AffinityPlan.decision;
    record->translated_descriptor_flags = Extension->AffinityPlan.flags;
    record->translated_group = Extension->AffinityPlan.group;
    record->translated_affinity = Extension->AffinityPlan.original_affinity;
    record->pinned_affinity_candidate =
        Extension->AffinityPlan.pinned_affinity;
    if (!ntasi_sdhc_read_interrupt_view(
            (const UCHAR *)Translated, NTASI_SDHC_MAX_RESOURCE_LIST_BYTES,
            Extension->AffinityPlan.descriptor_offset, &view))
        return;
    record->translated_level = view.union_first;
    record->translated_vector = view.vector;
    record->flags |= APPLE_SDHC_FLAG_TRANSLATED_DESCRIPTOR_READ;
}

static NTSTATUS AppleSdhcStartDevice(
    _In_ PAPPLE_SDHC_FILTER_EXTENSION Extension, _In_ PIRP Irp)
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PCM_RESOURCE_LIST raw = stack->Parameters.StartDevice.AllocatedResources;
    PCM_RESOURCE_LIST translated =
        stack->Parameters.StartDevice.AllocatedResourcesTranslated;
    struct apple_sdhc_start_telemetry_v1 *record = &Extension->Telemetry;
    int applied = NTASI_SDHC_ERR_REFUSED;
    int reverted = NTASI_SDHC_ERR_REFUSED;
    int affinity_applied = NTASI_SDHC_ERR_REFUSED;
    int affinity_reverted = NTASI_SDHC_ERR_REFUSED;
    struct ntasi_sdhc_descriptor_view view;
    uint64_t apertureBase = 0u;
    uint32_t apertureLength = 0u;
    BOOLEAN apertureGranted;
    NTSTATUS status;

    Extension->StartCount += 1u;
    Extension->RewrittenList = NULL;
    Extension->PinnedList = NULL;
    RtlZeroMemory(&Extension->Plan, sizeof(Extension->Plan));
    RtlZeroMemory(&Extension->AffinityPlan, sizeof(Extension->AffinityPlan));

    record->flags |= APPLE_SDHC_FLAG_START_SEEN;
    record->start_count = Extension->StartCount;
    record->raw_list_va = (uint64_t)(ULONG_PTR)raw;
    record->translated_list_va = (uint64_t)(ULONG_PTR)translated;
    if (raw != NULL)
        record->flags |= APPLE_SDHC_FLAG_RAW_LIST_PRESENT;
    if (translated != NULL)
        record->flags |= APPLE_SDHC_FLAG_TRANSLATED_LIST_PRESENT;

    (VOID)ntasi_sdhc_plan_group_rewrite((const UCHAR *)raw,
                                        NTASI_SDHC_MAX_RESOURCE_LIST_BYTES,
                                        &Extension->Plan);
    AppleSdhcRecordRawDescriptor(Extension, raw);
    SDHC_LOG(DPFLTR_INFO_LEVEL,
             "START #%u raw list %p decision %u flags 0x%04x group %u\n",
             Extension->StartCount, (PVOID)raw,
             (ULONG)Extension->Plan.decision, Extension->Plan.flags,
             Extension->Plan.original_group);

    if ((record->policy_flags & APPLE_SDHC_POLICY_REWRITE_RAW_GROUP) != 0u &&
        ntasi_sdhc_decision_rewrites(Extension->Plan.decision)) {
        applied = ntasi_sdhc_apply_group_rewrite(
            (PUCHAR)raw, NTASI_SDHC_MAX_RESOURCE_LIST_BYTES, &Extension->Plan,
            (USHORT)NTASI_SDHC_GROUP_SENTINEL);
        if (applied == NTASI_SDHC_OK) {
            Extension->RewrittenList = raw;
            SDHC_LOG(DPFLTR_WARNING_LEVEL,
                     "raw MessageInterrupt.Raw.Group 0 -> %u at +0x%Ix for "
                     "the duration of this START\n",
                     (ULONG)NTASI_SDHC_GROUP_SENTINEL,
                     Extension->Plan.group_offset);
        } else {
            SDHC_LOG(DPFLTR_ERROR_LEVEL,
                     "refused to rewrite the raw descriptor (%d); forwarding "
                     "untouched\n", applied);
        }
    }

    /*
     * The TRANSLATED affinity is OBSERVED unconditionally and NARROWED only
     * when NtasiSdhcPinTranslatedAffinity says so, which by default it does
     * not.  See the header comment: the mask sdbus passes to
     * IoConnectInterruptEx(CONNECT_FULLY_SPECIFIED) has to equal, byte for
     * byte, the one the arbiter recorded in the devnode's
     * INTERRUPT_CONNECTION_DATA, or the kernel refuses the connect with
     * STATUS_NOT_SUPPORTED.  Narrowing it is therefore the one edit that can
     * turn a working start into a failing one, and the 0xA0 it was written to
     * prevent has had its root cause fixed in the HAL extension.
     */
    (VOID)ntasi_sdhc_plan_affinity_pin((const UCHAR *)translated,
                                       NTASI_SDHC_MAX_RESOURCE_LIST_BYTES,
                                       &Extension->AffinityPlan);
    AppleSdhcRecordTranslatedDescriptor(Extension, translated);
    SDHC_LOG(DPFLTR_INFO_LEVEL,
             "START #%u translated list %p decision %u group %u affinity "
             "0x%I64x\n",
             Extension->StartCount, (PVOID)translated,
             (ULONG)Extension->AffinityPlan.decision,
             Extension->AffinityPlan.group,
             Extension->AffinityPlan.original_affinity);

    if ((record->policy_flags & APPLE_SDHC_POLICY_PIN_AFFINITY) != 0u &&
        ntasi_sdhc_affinity_decision_pins(Extension->AffinityPlan.decision)) {
        affinity_applied = ntasi_sdhc_apply_affinity_pin(
            (PUCHAR)translated, NTASI_SDHC_MAX_RESOURCE_LIST_BYTES,
            &Extension->AffinityPlan);
        if (affinity_applied == NTASI_SDHC_OK) {
            Extension->PinnedList = translated;
            SDHC_LOG(DPFLTR_WARNING_LEVEL,
                     "translated Affinity 0x%I64x -> 0x%I64x at +0x%Ix for the "
                     "duration of this START\n",
                     Extension->AffinityPlan.original_affinity,
                     Extension->AffinityPlan.pinned_affinity,
                     Extension->AffinityPlan.affinity_offset);
        } else {
            SDHC_LOG(DPFLTR_ERROR_LEVEL,
                     "refused to pin the translated affinity (%d); forwarding "
                     "untouched\n", affinity_applied);
        }
    }

    /*
     * The granted aperture, read out of the TRANSLATED list.  This is pure
     * arithmetic over a kernel buffer -- no bus access -- and it is what gates
     * every access that follows: PnP having arbitrated a BAR for this function
     * is the only evidence available, without touching the bus, that something
     * once read its config space and got an answer.
     */
    apertureGranted = (BOOLEAN)ntasi_sdhc_find_memory_aperture(
        (const UCHAR *)translated, NTASI_SDHC_MAX_RESOURCE_LIST_BYTES,
        &apertureBase, &apertureLength);
    record->memory_physical = apertureBase;
    record->memory_length = apertureLength;

    /*
     * Config space, and the optional INVERT_CD/INVERT_WP repair, BEFORE the
     * IRP goes down: sdbus probes the slot inside its own START processing, so
     * a card-detect polarity fixed afterwards fixes nothing this boot.
     *
     * Performs NO bus transaction unless NtasiSdhcProbeConfigSpace is set,
     * which it is not by default.  See the file header: 0.6.0.0 read config
     * space here unconditionally and CPU 0 stopped answering.
     */
    AppleSdhcSampleConfigSpace(Extension,
                               (uint32_t)(apertureBase & 0xffffffffu),
                               apertureGranted);

    /* What the buffer actually held at the instant it was forwarded.  This is
     * the field that proves the pin was or was not in effect. */
    if (ntasi_sdhc_read_interrupt_view(
            (const UCHAR *)translated, NTASI_SDHC_MAX_RESOURCE_LIST_BYTES,
            Extension->AffinityPlan.descriptor_offset, &view))
        record->translated_affinity_at_forward = view.affinity;

    status = AppleSdhcForwardSynchronously(Extension, Irp);
    Extension->LowerStartStatus = status;
    record->lower_start_status = status;

    if (Extension->RewrittenList != NULL) {
        reverted = ntasi_sdhc_revert_group_rewrite(
            (PUCHAR)Extension->RewrittenList,
            NTASI_SDHC_MAX_RESOURCE_LIST_BYTES, &Extension->Plan,
            (USHORT)NTASI_SDHC_GROUP_SENTINEL);
        Extension->RewrittenList = NULL;
        if (reverted != NTASI_SDHC_OK) {
            /*
             * Only reachable if something else edited the field while the
             * START IRP was in flight.  Leaving their value alone is the
             * conservative choice; the devnode is still started either way.
             */
            SDHC_LOG(DPFLTR_ERROR_LEVEL,
                     "raw descriptor changed under us (%d); sentinel left in "
                     "place\n", reverted);
        }
    }

    if (Extension->PinnedList != NULL) {
        affinity_reverted = ntasi_sdhc_revert_affinity_pin(
            (PUCHAR)Extension->PinnedList,
            NTASI_SDHC_MAX_RESOURCE_LIST_BYTES, &Extension->AffinityPlan);
        Extension->PinnedList = NULL;
        if (affinity_reverted != NTASI_SDHC_OK) {
            SDHC_LOG(DPFLTR_ERROR_LEVEL,
                     "translated descriptor changed under us (%d); pinned "
                     "affinity left in place\n", affinity_reverted);
        }
    }

    record->rewrite_applied = applied;
    record->rewrite_reverted = reverted;
    record->affinity_applied = affinity_applied;
    record->affinity_reverted = affinity_reverted;
    record->flags |= APPLE_SDHC_FLAG_START_COMPLETED;

    /*
     * Only now -- after the IRP has come back, so the sample can never be the
     * thing that delays it -- and by default only on the SUCCEEDING path.
     * 0.6.0.0 sampled the aperture after a FAILED start, when pci.sys may
     * already have dropped the device to D3hot and stopped routing its BAR,
     * and judged the memory-decode gate from a config sample taken BEFORE the
     * IRP went down.  The stale sample is fixed unconditionally; the failed
     * start is now an opt-in with a strictly higher evidence bar, because on
     * this devnode START has never once succeeded and a gate that only opens
     * on success is a gate the SD reader can never pass.  See
     * AppleSdhcSampleAperture's gates.
     */
    AppleSdhcSampleAperture(Extension, apertureBase, apertureLength,
                            (BOOLEAN)NT_SUCCESS(status));

    SDHC_LOG(DPFLTR_INFO_LEVEL, "sdbus START returned 0x%08x\n",
             (ULONG)status);
    AppleSdhcPublishTelemetry(Extension);

    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

/* ==========================================================================
 * Dispatch
 * ========================================================================== */

NTSTATUS AppleSdhcDispatchPnp(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp)
{
    PAPPLE_SDHC_FILTER_EXTENSION extension =
        (PAPPLE_SDHC_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PDEVICE_OBJECT lower;
    NTSTATUS status;

    /*
     * Record the minor BEFORE anything can fail.  "The filter was in the
     * stack and PnP never sent it a START" is a real and previously
     * unprovable state; this bitmap is what proves it.
     */
    if (stack->MinorFunction < 32u)
        extension->Telemetry.pnp_minor_seen_low |=
            (1u << stack->MinorFunction);

    status = IoAcquireRemoveLock(&extension->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    switch (stack->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = AppleSdhcStartDevice(extension, Irp);
        IoReleaseRemoveLock(&extension->RemoveLock, Irp);
        return status;

    case IRP_MN_REMOVE_DEVICE:
        lower = extension->LowerDeviceObject;
        if (extension->BusInterfaceValid &&
            extension->BusInterface.InterfaceDereference != NULL) {
            extension->BusInterface.InterfaceDereference(
                extension->BusInterface.Context);
            extension->BusInterfaceValid = FALSE;
        }
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(lower, Irp);
        IoReleaseRemoveLockAndWait(&extension->RemoveLock, Irp);
        IoDetachDevice(lower);
        IoDeleteDevice(DeviceObject);
        return status;

    default:
        IoSkipCurrentIrpStackLocation(Irp);
        status = IoCallDriver(extension->LowerDeviceObject, Irp);
        IoReleaseRemoveLock(&extension->RemoveLock, Irp);
        return status;
    }
}

NTSTATUS AppleSdhcDispatchPower(_In_ PDEVICE_OBJECT DeviceObject,
                                _Inout_ PIRP Irp)
{
    PAPPLE_SDHC_FILTER_EXTENSION extension =
        (PAPPLE_SDHC_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    NTSTATUS status;

    status = IoAcquireRemoveLock(&extension->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    status = PoCallDriver(extension->LowerDeviceObject, Irp);
    IoReleaseRemoveLock(&extension->RemoveLock, Irp);
    return status;
}

NTSTATUS AppleSdhcDispatchPassThrough(_In_ PDEVICE_OBJECT DeviceObject,
                                      _Inout_ PIRP Irp)
{
    PAPPLE_SDHC_FILTER_EXTENSION extension =
        (PAPPLE_SDHC_FILTER_EXTENSION)DeviceObject->DeviceExtension;
    NTSTATUS status;

    status = IoAcquireRemoveLock(&extension->RemoveLock, Irp);
    if (!NT_SUCCESS(status)) {
        Irp->IoStatus.Status = status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return status;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    status = IoCallDriver(extension->LowerDeviceObject, Irp);
    IoReleaseRemoveLock(&extension->RemoveLock, Irp);
    return status;
}

/* ==========================================================================
 * Load / attach / unload
 * ========================================================================== */

/*
 * Record that AddDevice ran and refused, so the decline is observable.
 * Without it, "AddDevice was never called" and "AddDevice ran and refused"
 * produce the same empty registry -- and telling those two apart is the entire
 * reason this telemetry exists.
 *
 * DELIBERATELY NOT THE BINARY RECORD.  0.6.0.0 registers this filter twice, so
 * the ordinary case is one AddDevice that attaches and a second that declines,
 * both against the SAME driver key.  Publishing a full record from the decline
 * would overwrite the attached instance's record with one that says
 * "not attached" -- turning the fix into the very ambiguity it was written to
 * remove.  One DWORD, written beside the record, cannot do that.
 */
static VOID AppleSdhcRecordDecline(_In_ PDEVICE_OBJECT Pdo, _In_ ULONG Flags)
{
    HANDLE key = NULL;

    if (KeGetCurrentIrql() > PASSIVE_LEVEL)
        return;
    if (!NT_SUCCESS(AppleSdhcOpenDriverKey(Pdo, KEY_SET_VALUE, &key)))
        return;
    AppleSdhcWriteDword(key, L"NtasiSdhcDeclinedAddDevice",
                        APPLE_SDHC_FLAG_DRIVER_ENTRY |
                            APPLE_SDHC_FLAG_ADD_DEVICE_CALLED | Flags);
    ZwClose(key);
}

NTSTATUS AppleSdhcAddDevice(_In_ PDRIVER_OBJECT DriverObject,
                            _In_ PDEVICE_OBJECT PhysicalDeviceObject)
{
    NTSTATUS status;
    PDEVICE_OBJECT filter = NULL;
    PAPPLE_SDHC_FILTER_EXTENSION extension;

    if (!AppleSdhcPdoIsTheSdReader(PhysicalDeviceObject)) {
        SDHC_LOG(DPFLTR_WARNING_LEVEL,
                 "PDO %p is not " "PCI\\VEN_17A0&DEV_9755; declining to "
                 "attach\n", (PVOID)PhysicalDeviceObject);
        return STATUS_SUCCESS;
    }

    if (AppleSdhcAlreadyAttached(DriverObject, PhysicalDeviceObject)) {
        SDHC_LOG(DPFLTR_WARNING_LEVEL,
                 "already attached to PDO %p; declining the second "
                 "registration\n", (PVOID)PhysicalDeviceObject);
        AppleSdhcRecordDecline(PhysicalDeviceObject,
                                APPLE_SDHC_FLAG_HARDWARE_ID_MATCHED |
                                    APPLE_SDHC_FLAG_DUPLICATE_DECLINED);
        return STATUS_SUCCESS;
    }

    status = IoCreateDevice(DriverObject,
                            sizeof(APPLE_SDHC_FILTER_EXTENSION), NULL,
                            FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN,
                            FALSE, &filter);
    if (!NT_SUCCESS(status)) {
        SDHC_LOG(DPFLTR_ERROR_LEVEL, "IoCreateDevice failed 0x%08x\n",
                 (ULONG)status);
        return status;
    }

    extension = (PAPPLE_SDHC_FILTER_EXTENSION)filter->DeviceExtension;
    RtlZeroMemory(extension, sizeof(*extension));
    extension->Self = filter;
    extension->PhysicalDeviceObject = PhysicalDeviceObject;
    extension->Telemetry.flags = APPLE_SDHC_FLAG_DRIVER_ENTRY |
                                 APPLE_SDHC_FLAG_ADD_DEVICE_CALLED |
                                 APPLE_SDHC_FLAG_HARDWARE_ID_MATCHED;
    extension->Telemetry.add_device_calls = 1u;
    extension->Telemetry.policy_flags =
        AppleSdhcReadPolicy(PhysicalDeviceObject);
    IoInitializeRemoveLock(&extension->RemoveLock, APPLE_SDHC_POOL_TAG, 0, 0);

    extension->LowerDeviceObject =
        IoAttachDeviceToDeviceStack(filter, PhysicalDeviceObject);
    if (extension->LowerDeviceObject == NULL) {
        SDHC_LOG(DPFLTR_ERROR_LEVEL, "IoAttachDeviceToDeviceStack failed\n");
        AppleSdhcRecordDecline(PhysicalDeviceObject,
                                APPLE_SDHC_FLAG_HARDWARE_ID_MATCHED);
        IoDeleteDevice(filter);
        return STATUS_NO_SUCH_DEVICE;
    }
    extension->Telemetry.flags |= APPLE_SDHC_FLAG_ATTACHED;
    /*
     * If the attach landed straight on the PDO there is no function driver
     * below this filter, which would mean sdbus.inf's [SDHost.Services] never
     * ran -- the exact risk the INX's header comment names.
     */
    if (extension->LowerDeviceObject == PhysicalDeviceObject)
        extension->Telemetry.flags |= APPLE_SDHC_FLAG_LOWER_IS_PDO;

    filter->DeviceType = extension->LowerDeviceObject->DeviceType;
    filter->Characteristics = extension->LowerDeviceObject->Characteristics;
    /*
     * DO_POWER_INRUSH is copied as well as DO_POWER_PAGABLE.  It was not the
     * cause of the 0xA0 -- that is pinned to KiIntSteerSetDestination, see
     * AppleSdhcCore.h -- but the WDM filter contract is that a filter presents
     * the same power characteristics as the device object it attaches to, and
     * the two flags are mutually exclusive, so copying one and dropping the
     * other is how a stack ends up describing itself two different ways.
     */
    filter->Flags |= extension->LowerDeviceObject->Flags &
                     (DO_BUFFERED_IO | DO_DIRECT_IO | DO_POWER_PAGABLE |
                      DO_POWER_INRUSH);

    if (NT_SUCCESS(AppleSdhcQueryBusInterface(extension)))
        extension->Telemetry.flags |= APPLE_SDHC_FLAG_BUS_INTERFACE;

    /* Last, and only once the stack above is fully described. */
    filter->Flags &= ~DO_DEVICE_INITIALIZING;

    /*
     * Publish NOW, before any START.  A record that exists with start_count 0
     * says "the filter loaded, attached, and PnP never started the device",
     * which is a completely different investigation from an absent record.
     */
    AppleSdhcPublishTelemetry(extension);

    SDHC_LOG(DPFLTR_INFO_LEVEL, "attached above %p (PDO %p) policy 0x%08x\n",
             (PVOID)extension->LowerDeviceObject,
             (PVOID)PhysicalDeviceObject,
             extension->Telemetry.policy_flags);
    return STATUS_SUCCESS;
}

VOID AppleSdhcUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    /*
     * Every filter device object is torn down on IRP_MN_REMOVE_DEVICE, so by
     * the time the I/O manager unloads the image the chain is already empty.
     */
    NT_ASSERT(DriverObject->DeviceObject == NULL);
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject,
                     _In_ PUNICODE_STRING RegistryPath)
{
    ULONG index;

    UNREFERENCED_PARAMETER(RegistryPath);

    for (index = 0u; index <= IRP_MJ_MAXIMUM_FUNCTION; ++index)
        DriverObject->MajorFunction[index] = AppleSdhcDispatchPassThrough;
    DriverObject->MajorFunction[IRP_MJ_PNP] = AppleSdhcDispatchPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = AppleSdhcDispatchPower;
    DriverObject->DriverExtension->AddDevice = AppleSdhcAddDevice;
    DriverObject->DriverUnload = AppleSdhcUnload;

    SDHC_LOG(DPFLTR_INFO_LEVEL, "loaded (revision 0x%08x)\n",
             APPLE_SDHC_FILTER_REVISION);
    return STATUS_SUCCESS;
}
