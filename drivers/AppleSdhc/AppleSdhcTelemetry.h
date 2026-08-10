/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SDHC_TELEMETRY_H
#define NTASI_APPLE_SDHC_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/* ==========================================================================
 * Desktop-readable start telemetry (REG_BINARY, driver software key)
 *
 * WHY THIS EXISTS, given AppleSdhc already wrote a dozen REG_DWORDs.
 *
 * On 2026-08-01 this project spent a whole hardware cycle unable to answer one
 * binary question: did AppleSdhc.sys attach to the devnode at all?  The
 * devnode's description read "SDA Standard Compliant SD Host Controller
 * (Aurora Silicon filtered)" -- which comes from %AppleSdhc.DeviceDesc% in our INF and
 * therefore proves only that our package is the SELECTED driver package.  It
 * says nothing about the filter.  The REG_DWORD record could have answered it,
 * but only if somebody knew to look for it, and its absence was
 * indistinguishable from "the driver key moved when PnP reinstalled".
 *
 * It turned out the filter was NOT attached: the INF's UpperFilters AddReg had
 * not landed on the devnode.  The operator proved it live by writing
 *
 *   HKLM\SYSTEM\CurrentControlSet\Enum\PCI\VEN_17A0&DEV_9755&SUBSYS_975517A0&
 *       REV_01\4&25e88142&0&0008\Device Parameters
 *       UpperFilters = REG_MULTI_SZ "AppleSdhc"
 *
 * by hand and running `pnputil /restart-device`, after which the devnode's
 * problem status moved from 0xC00000BB to 0xC00000A3 -- i.e. the filter loaded
 * and sdbus got measurably further.  Two boots were spent on a question one
 * registry value could have answered.
 *
 * So this record is built around that failure, not around the interrupt fix:
 *
 *   - it is written from AddDevice, BEFORE any START IRP, so "the filter
 *     loaded and PnP never started the device" is a distinct record rather
 *     than an absent one;
 *   - it names, in `flags`, every gate the driver passed: DriverEntry ran,
 *     AddDevice was called, the hardware ID matched, the attach succeeded, a
 *     START was seen, START completed;
 *   - `pnp_minor_seen_low` is a bitmap of every IRP_MN_* the filter observed,
 *     so "attached but never asked to start" is provable rather than inferred;
 *   - and the INF now writes its own install-time breadcrumbs, so "the driver
 *     never loaded" and "the INF section never ran" are also separable.  Those
 *     are REG_DWORDs, not part of this record, because they have to exist
 *     without any driver running at all.
 *
 * WHERE IT IS WRITTEN.  IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DRIVER)
 * -- the driver software key, HKLM\SYSTEM\CurrentControlSet\Control\Class\
 * {a0a588a4-c46f-4b37-b7ea-c82fe89870c6}\<NNNN>.  Never the device key: this
 * repository has a documented defect where device-key telemetry was silently
 * lost (drivers/AppleBcmWifi/AppleBcmWifi.c around line 293), and the device
 * key is the subtree a PnP reinstall rewrites -- which is exactly what wiped
 * MSISupported here (README.md section 9.9).  The service key
 * HKLM\SYSTEM\CurrentControlSet\Services\AppleSdhc is a FALLBACK ONLY, taken
 * when the driver-key open fails, and `publish_target` says which one it
 * landed in.  A fallback that could not be distinguished from the primary
 * would be worse than no fallback.
 * ========================================================================== */

#define APPLE_SDHC_TELEMETRY_SIGNATURE UINT32_C(0x48445341) /* "ASDH" */
#define APPLE_SDHC_TELEMETRY_VERSION 3u
#define APPLE_SDHC_TELEMETRY_VALUE L"AppleSdhcStartTelemetryV1"

/*
 * Packed BCD-ish revision, matching the INF's DriverVer: 0x00080000 is
 * 0.8.0.0.  Also written as the REG_DWORD NtasiSdhcFilterRevision and as the
 * INF's install-time breadcrumbs, so a mismatch between the three says the
 * package and the running binary disagree.
 *
 * 0x00060000 is the build that stalled CPU 0 and stopped the machine booting.
 * A capture reporting it is a machine that must not be left running.
 *
 * 0x00070000 IS THE BUILD CURRENTLY ON THE MACHINE, and the tree had already
 * diverged from it before this bump: ntasi_sdhc_link_status_is_evidence() and
 * the config_link_capabilities field were added to the 0.7.0.0 sources without
 * a version change, which is exactly the "unchanged stamp with a changed
 * package" trap AppleSdhc.inx's [Version] block already records twice.  The
 * live 0.7.0.0 capture proves the divergence: it reports
 * config_link_capabilities = 0 (the field was reserved_v2 in that binary) and
 * liveness = 4 LINK_DOWN, the verdict the tree's gate no longer produces.
 *
 * 0x00090000 IS THE SAME TRAP CAUGHT AGAIN.  AppleSdhc.inx was stamped
 * 08/06/2026,0.9.0.0 for the sub-word width probe, telemetry version 3 and the
 * sdhci_*_u16/u8 fields, and this constant was left at 0x00080000 -- so a
 * 0.9.0.0 package would have run a binary reporting NtasiSdhcFilterRevision =
 * 0x00080000, and the one capture that matters would have been attributed to
 * the wrong build.  Bumped, with the INF breadcrumbs, in the same change.
 *
 * 0x000A0000 adds the discrete NtasiSdhcMmioReadStatus,
 * NtasiSdhcLivenessAtAperture, NtasiSdhcCommandStatusAtAperture and
 * NtasiSdhcVendorDeviceAtAperture values -- the four that say WHY a width
 * probe produced nothing.  A stamp bump for a published-value change is not
 * pedantry here: dism keys off DriverVer alone, and 0x00090000 was already
 * quoted in a report with a .sys hash that no longer exists.
 */
#define APPLE_SDHC_FILTER_REVISION UINT32_C(0x000A0000)

/* Where the record landed. */
enum apple_sdhc_telemetry_target {
    /* Never written.  Only ever seen in the in-memory copy. */
    AppleSdhcTelemetryTargetNone = 0,
    /* PLUGPLAY_REGKEY_DRIVER via the PDO.  The intended home. */
    AppleSdhcTelemetryTargetDriverKey = 1,
    /* HKLM\SYSTEM\CurrentControlSet\Services\AppleSdhc. */
    AppleSdhcTelemetryTargetServiceKey = 2,
};

/* mmio_read_status: why the SDHCI register block was or was not sampled. */
enum apple_sdhc_mmio_status {
    /* The sample was not attempted: an earlier gate declined. */
    AppleSdhcMmioNotAttempted = 0,
    /* Read.  The sdhci_* fields below are live values. */
    AppleSdhcMmioRead = 1,
    /* MmMapIoSpaceEx returned NULL. */
    AppleSdhcMmioMapFailed = 2,
    /* No CmResourceTypeMemory descriptor of usable length in the list. */
    AppleSdhcMmioNoAperture = 3,
    /* PCI_COMMAND.MEMORY_SPACE was clear, so the BAR does not decode and
     * touching it would be a read into nothing.  Refused. */
    AppleSdhcMmioDecodeDisabled = 4,
    /* Config space could not be read, so the gate above could not be judged. */
    AppleSdhcMmioNoConfigAccess = 5,
    /* The liveness ladder refused: the function is gone, the link is down, or
     * a target abort is already latched.  See liveness_at_aperture. */
    AppleSdhcMmioRefusedLiveness = 6,
    /* sdbus's START FAILED.  A function driver that fails start can leave the
     * device in D3hot with its BAR no longer routed, and an MMIO read to a
     * D3 device on this fabric is an abort or a transaction that never
     * completes -- which is a stalled CPU, not an error code.  0.6.0.0 read
     * the aperture on exactly this path. */
    AppleSdhcMmioRefusedStartFailed = 7,
    /* NtasiSdhcSampleAperture is 0.  THE 0.7.0.0 DEFAULT. */
    AppleSdhcMmioDisabledByPolicy = 8,
    /* The granted memory descriptor does not cover the bytes the sample
     * needs.  See memory_length against aperture_required_length. */
    AppleSdhcMmioApertureTooSmall = 9,
    /*
     * THE 0.8.0.0 MEASUREMENT.  sdbus's START FAILED and the sample was taken
     * anyway, because NtasiSdhcSampleApertureOnFailedStart was set AND the
     * fresh re-probe returned exactly NTASI_SDHC_LIVENESS_OK -- the function
     * is the GL9755, PCI_COMMAND.MEMORY_SPACE is still set, BAR0 still reads
     * back the base the arbiter granted, and no target abort or other error is
     * latched.  Under those four conditions the read is a decode the device
     * itself is advertising, not a leap.  See AppleSdhcSampleAperture.
     */
    AppleSdhcMmioReadAfterFailedStart = 10,
    /*
     * sdbus's START failed, the operator asked for the sample anyway, and the
     * fresh re-probe did NOT return OK.  Distinct from
     * AppleSdhcMmioRefusedLiveness so the two refusals are never confused:
     * this one means the opt-in was honoured and the evidence still said no.
     */
    AppleSdhcMmioRefusedFailedStartLiveness = 11,
};

/* config_probe_status: why config space was or was not read. */
enum apple_sdhc_config_status {
    /* NtasiSdhcProbeConfigSpace is 0.  THE 0.7.0.0 DEFAULT: the start path
     * touches no hardware at all, which is the only state in which it
     * provably cannot stall a CPU. */
    AppleSdhcConfigDisabledByPolicy = 0,
    /* BUS_INTERFACE_STANDARD was never obtained from the PDO. */
    AppleSdhcConfigNoBusInterface = 1,
    /* The very first read -- the vendor/device dword at 0x00 -- did not
     * complete through GetBusData. */
    AppleSdhcConfigFirstReadFailed = 2,
    /* The liveness ladder refused everything further.  See `liveness`. */
    AppleSdhcConfigRefusedLiveness = 3,
    /* The standard header and the GL9755 vendor registers were read. */
    AppleSdhcConfigRead = 4,
    /* ...and the extended-config read at 0x800 was also performed. */
    AppleSdhcConfigReadWithExtended = 5,
    /* PnP granted this devnode no memory descriptor, so nothing has ever
     * arbitrated a BAR for it and there is no evidence the function is even
     * decoding.  Refuse before the first read. */
    AppleSdhcConfigNoGrantedAperture = 6,
};

/*
 * Fixed-width REG_BINARY record.
 *
 * 64-bit fields lead so natural alignment inserts no compiler padding, and
 * every offset is pinned by a _Static_assert below.  APPEND ONLY: a version 2
 * adds fields at the END and bumps APPLE_SDHC_TELEMETRY_VERSION; it never
 * inserts, reorders or removes one, because `size` is what a decoder uses to
 * know how much is present and every earlier offset must stay valid.
 */
struct apple_sdhc_start_telemetry_v1 {
    /* The two CM_RESOURCE_LIST pointers PnP handed IRP_MN_START_DEVICE.
     * Published because the whole fix is an edit to the FIRST one, and a NULL
     * here is a completely different fault from a malformed list. */
    uint64_t raw_list_va;
    uint64_t translated_list_va;
    /* u.MessageInterrupt.Raw.Affinity of the descriptor sdbus latches. */
    uint64_t raw_affinity;
    /* u.MessageInterrupt.Translated.Affinity AS GRANTED, before this driver
     * touched anything.  This is the mask sdbus hands
     * IoConnectInterruptEx(CONNECT_FULLY_SPECIFIED). */
    uint64_t translated_affinity;
    /* The same field as it actually read at the instant the START IRP was
     * forwarded down.  It MUST equal translated_affinity unless the pin was
     * deliberately re-enabled; see APPLE_SDHC_POLICY_PIN_AFFINITY. */
    uint64_t translated_affinity_at_forward;
    /* What the narrowing WOULD have written, computed either way so the
     * decision is auditable without the write ever happening. */
    uint64_t pinned_affinity_candidate;
    /* Base of the first CmResourceTypeMemory descriptor in the TRANSLATED
     * list -- the SDHCI aperture, BAR[0]. */
    uint64_t memory_physical;

    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t flags;
    uint32_t driver_revision;
    /* AddDevice invocations for this PDO, including declined ones. */
    uint32_t add_device_calls;
    /* IRP_MN_START_DEVICE count.  ZERO WITH THE RECORD PRESENT IS THE
     * HEADLINE: the filter loaded and attached and PnP never started the
     * device, which is a PnP/ranking problem and not an sdbus problem. */
    uint32_t start_count;
    /* What sdbus.sys actually returned.  The three values this project has
     * measured, in the order they were seen:
     *   0xC0000001 STATUS_UNSUCCESSFUL   the raw-Group gate at sdbus+0x40adc
     *   0xC00000BB STATUS_NOT_SUPPORTED  no filter in the stack, or
     *                                    IoConnectInterruptEx refusing
     *   0xC00000A3 STATUS_DEVICE_NOT_READY -- see below.
     *
     * 0xC00000A3 IS AN SDHCI REGISTER POLL THAT NEVER SATISFIED.  It is NOT a
     * card-level retry loop; an earlier revision of this comment said it was,
     * and the disassembly of the shipped ARM64 sdbus.sys (sha256
     * 0e712f8737aa2d054b5d810221aa2f3b8dc7dc12d709143ae0437756539c6e17, the
     * binary running on the machine) says otherwise.  The literal 0xC00000A3
     * appears at exactly seven places in the image and six of them are the
     * exhaustion exit of the same shape of loop:
     *
     *   .text+0x37dc  cmp w8,#0x64 / b.hs +0x3808   after write 0x02 then 0x04
     *                 to register 0x2F and polling bits 1 and 2 of it
     *   .text+0x1c83c cmp w8,#0x64                  after reading register 0x2C
     *                 and polling bit 1
     *   .text+0x18010, .text+0x19710, .text+0x1cd14  the same pattern
     *
     * Register 0x2F is the SD Host Controller Simplified Specification's
     * SOFTWARE RESET register (bit 0 SRST_ALL, bit 1 SRST_CMD, bit 2
     * SRST_DAT) and register 0x2C is CLOCK CONTROL (bit 1 INTERNAL CLOCK
     * STABLE).  Both are reached through sdbus's own MMIO accessors --
     * .text+0x3050 reads a byte, .text+0x3158 reads a halfword,
     * .text+0x17160 writes a byte -- all of which take the mapped register
     * base from its device extension +0x228, which sdbus fills from
     * MmMapIoSpaceEx(u.Memory.Start, u.Memory.Length, PAGE_READWRITE|
     * PAGE_NOCACHE) over the FIRST CmResourceTypeMemory descriptor whose index
     * matches the slot number (.text+0x1e0cc and .text+0x30e5c).
     *
     * Two consequences worth writing down, because they are what the next
     * capture has to separate:
     *
     *   - the byte reader returns a hardcoded 0xFF when that base is NULL
     *     (.text+0x30b4), and 0xFF has bit 1 set, so a slot whose BAR was
     *     never mapped times the SRST_CMD poll out and reports exactly this
     *     status having issued no bus transaction at all;
     *   - a mapped BAR whose reads come back all-ones does the same thing, and
     *     a mapped BAR whose reads come back zero instead sails through the
     *     reset and times out on INTERNAL CLOCK STABLE.  Both are this status.
     *
     * So this status says "an SDHCI register did not read what sdbus needed",
     * and says nothing about a card.  The sdhci_* fields below are the
     * discriminator; AppleSdhcMmioReadAfterFailedStart exists to obtain
     * them. */
    int32_t lower_start_status;

    /* enum ntasi_sdhc_decision, and the descriptor it judged. */
    uint32_t raw_decision;
    uint32_t raw_descriptor_flags;
    uint32_t raw_group_original;
    uint32_t raw_message_count;
    uint32_t raw_vector;
    int32_t rewrite_applied;
    int32_t rewrite_reverted;

    /* enum ntasi_sdhc_affinity_decision, and the descriptor it judged. */
    uint32_t affinity_decision;
    uint32_t translated_descriptor_flags;
    uint32_t translated_group;
    uint32_t translated_level;
    uint32_t translated_vector;
    int32_t affinity_applied;
    int32_t affinity_reverted;

    /* Bit N set when IRP_MJ_PNP minor function N was dispatched through this
     * filter.  IRP_MN_START_DEVICE is bit 0, IRP_MN_QUERY_RESOURCES bit 10,
     * IRP_MN_FILTER_RESOURCE_REQUIREMENTS bit 13, IRP_MN_REMOVE_DEVICE bit 2.
     * A record with flags=ATTACHED and a mask of 0 means the filter was in the
     * stack and PnP sent it nothing at all. */
    uint32_t pnp_minor_seen_low;
    uint32_t memory_length;

    /* NTSTATUS of the LAST publish attempt, so a record that is present but
     * stale is distinguishable from one that is current. */
    int32_t publish_status;
    uint32_t publish_target; /* enum apple_sdhc_telemetry_target */
    uint32_t publish_count;
    uint32_t policy_flags;

    /* ==================== PCI CONFIG SPACE ====================
     *
     * Read through BUS_INTERFACE_STANDARD.GetBusData, the same path sdbus
     * itself uses for the Slot Information Register at 0x40.  Config space
     * always answers, so this is the safe half of the hardware sample.
     *
     * config_read_bytes is what GetBusData returned for the standard header;
     * ZERO MEANS EVERY config_* FIELD BELOW IS MEANINGLESS, which is why the
     * count is published rather than a boolean.
     */
    uint32_t config_read_bytes;
    uint32_t config_vendor_device;  /* 0x00: expect 0x975517A0 */
    uint32_t config_command_status; /* 0x04: bit 1 is MEMORY_SPACE */
    uint32_t config_bar0;           /* 0x10 */
    /*
     * 0x40, the PCI SD Host Controller SLOT INFORMATION register.  THIS IS THE
     * FIELD TO READ FIRST when lower_start_status is 0xC00000A3.
     *
     * Bits 6:4 are (number of slots - 1) and bits 2:0 are the index of the
     * first BAR.  sdbus reads this byte itself at .text+0x1ecd0 and refuses
     * more than six slots; then, for every slot it created, it maps the
     * CmResourceTypeMemory descriptor whose ordinal equals that slot's number.
     * PnP granted this devnode exactly ONE memory descriptor, so any slot
     * count above 1 leaves the second slot with no BAR, an unmapped register
     * base, 0xFF from every register read, and a software-reset poll that
     * cannot terminate -- STATUS_DEVICE_NOT_READY, from a slot that never
     * touched the bus.  Expect 0x00 (one slot, first BAR 0); anything else is
     * the answer.
     */
    uint32_t config_slot_information; /* 0x40 */
    /*
     * 0x44 PECONF.  Linux's gli_probe_slot_gl9755() sets bit 30 (INVERT_CD)
     * and bit 31 (INVERT_WP) from the device tree's cd-inverted/wp-inverted,
     * and Asahi's t600x-j314-j316.dtsi sets both for this machine (Apple's ADT
     * says card-detect-polarity = 1, write-protect-polarity = 1).  Nothing in
     * the Windows stack writes them, so an empty slot should be expected to
     * report a card and an occupied one to report none.
     *
     * DEMOTED IN 0.8.0.0.  An earlier revision of this comment named PECONF as
     * the first thing to read for a 0xC00000A3, on the theory that a phantom
     * card exhausts a card-initialisation retry loop.  The disassembly above
     * lower_start_status shows the loop that produces this status polls the
     * SOFTWARE RESET and CLOCK CONTROL registers of the HOST CONTROLLER, which
     * no card-detect polarity can influence.  PECONF is still worth reading and
     * still worth repairing -- it will matter the moment the controller starts
     * -- but it is not the current diagnosis.
     */
    uint32_t config_peconf;
    uint32_t config_cfg2;          /* 0x48 */
    uint32_t config_serdes;        /* 0x70 */
    /* 0x800, the vendor write-enable.  Extended config space, so a zero here
     * with a good config_read_bytes means ECAM did not reach it. */
    uint32_t config_vendor_unlock;
    /* config_peconf as it read AFTER any INVERT_CD/WP repair, so the write is
     * provable rather than assumed.  Equal to config_peconf when no write was
     * performed. */
    uint32_t config_peconf_after;

    /* ==================== SDHCI REGISTER BLOCK ====================
     *
     * Sampled only under the gates in enum apple_sdhc_mmio_status, and only
     * after sdbus has finished with the START IRP.  Offsets are the SD Host
     * Controller Simplified Specification's.
     */
    uint32_t mmio_read_status; /* enum apple_sdhc_mmio_status */
    /* +0x24 PRESENT_STATE.  Bit 16 CARD_INSERTED and bit 18 CARD_DETECT_LEVEL
     * are the direct test of the inverted card-detect theory: with an empty
     * slot they must read 0. */
    uint32_t sdhci_present_state;
    uint32_t sdhci_host_control;  /* +0x28 HOST_CTRL1/PWR_CTRL/BLKGAP/WAKEUP */
    uint32_t sdhci_clock_control; /* +0x2c CLK_CTRL/TIMEOUT_CTRL/SW_RESET */
    uint32_t sdhci_int_status;    /* +0x30 NORMAL/ERROR interrupt status */
    uint32_t sdhci_capabilities_low;  /* +0x40 */
    uint32_t sdhci_capabilities_high; /* +0x44 */
    /* +0xfc SLOT_INT_STATUS (low half) and HOST_CONTROLLER_VERSION (high). */
    uint32_t sdhci_slot_int_version;

    /* ==================== VERSION 2 ====================
     *
     * THE FAIL-CLOSED LADDER, AND WHY IT EXISTS.
     *
     * 0.6.0.0's start path stalled CPU 0 and stopped the machine booting --
     * four times, each captured as "HV: Failed to rendezvous, missing CPUs:
     * 0x1", with sdbus in state=StartPending every time.  Every v1 field above
     * describes what was READ; these describe what was REFUSED and why, which
     * on this platform is the more important half.  A transaction the fabric
     * never completes has no return value to record, so the only record that
     * can exist is the one written BEFORE the access is attempted -- or
     * instead of it.
     *
     * Every v1 offset is unchanged; a v1 decoder reads a v2 record correctly
     * and simply does not see this tail.  `size` says how much is present.
     */
    /* enum ntasi_sdhc_liveness, as judged before the START IRP was forwarded.
     * 0 NOT_PROBED is the 0.7.0.0 DEFAULT and means no config read happened. */
    uint32_t liveness;
    /* The same verdict, RE-JUDGED from a fresh sample immediately before the
     * aperture map.  Deliberately separate: the pre-START verdict is stale by
     * exactly the window that matters, because a function driver that fails
     * START can leave the device in D3hot with memory decode off, and 0.6.0.0
     * checked the stale copy. */
    uint32_t liveness_at_aperture;
    /* PCI Express Link Status, high half of the capability's Link Control/
     * Status dword.  Bit 13 is Data Link Layer Link Active. */
    uint32_t config_link_status;
    /* Where the PCI Express capability was found, or 0 if the bounded walk
     * did not find one -- in which case link state is "no evidence", never
     * "link up". */
    uint32_t config_pcie_cap_offset;
    /* enum apple_sdhc_config_status: why config space was or was not read. */
    uint32_t config_probe_status;
    /* APPLE_SDHC_HW_* bitmap: which hardware accesses were actually
     * ATTEMPTED.  Its whole purpose is that a zero here, with a boot that
     * survived, is proof the start path touched nothing. */
    uint32_t hardware_access_flags;
    /* The fresh pre-aperture sample the second verdict was derived from. */
    uint32_t config_vendor_device_at_aperture;
    uint32_t config_command_status_at_aperture;
    /* Bytes the aperture sample needed, versus memory_length granted. */
    uint32_t aperture_required_length;
    /*
     * PCI Express LINK CAPABILITIES, the dword at capability + 0x0c.  READ
     * THIS BEFORE BELIEVING config_link_status.
     *
     * Bit 20 is Data Link Layer Link Active Reporting Capable.  When it is
     * CLEAR the device is permitted to hardwire Link Status bit 13 to zero
     * (PCIe Base r5.0 7.5.3.8), so a clear DL_Active says nothing at all --
     * and the GL9755, being an Endpoint, is such a device.  0.7.0.0 published
     * config_link_status = 0x1012 with no way to tell those two cases apart
     * and the record was read as a dead link, on a boot whose very first
     * config read had already returned 0x975517a0.
     *
     * Occupies what was reserved_v2 in the 0.7.0.0 layout, which was always
     * written as zero: the record size and version are unchanged, and a zero
     * here is still "not sampled".
     */
    uint32_t config_link_capabilities;

    /* ==================== VERSION 3 ====================
     *
     * ACCESS-WIDTH PROBES, AND WHY THEY ARE THE WHOLE POINT OF 0.9.0.0.
     *
     * MEASURED BARE METAL 2026-08-06, from m1n1 with the BAR hand-assigned to
     * bus 0xC2100000 (CPU 0x5C2100000), the bridge window opened and memory
     * decode enabled by hand:
     *
     *   +0x40 caps = 0x396a3281   +0x44 caps_hi = 0x1803057f
     *   +0x24 present = 0x200f0000   +0xfc = 0x00050000
     *   SOFTWARE RESET: SDHCI_RESET_ALL (0x01) clears on the FIRST poll, with
     *   the internal clock off and with NO GLI vendor init of any kind.
     *
     * So the controller is healthy, it resets, and the three candidates that
     * `lower_start_status` names -- an unmapped BAR, an all-ones aperture, and
     * a controller that genuinely will not reset -- are ALL refuted at 32-bit
     * width on the bare metal.  Config 0x40 read 0x00000000, so the multi-slot
     * theory above is dead too: one slot, first BAR 0.
     *
     * What that leaves is the one thing the bare-metal session could NOT test.
     * m1n1's proxy read8/read16 return all-ones at EVERY address, including
     * addresses that read correctly at 32 bits -- an instrument fault, not a
     * device fault, and one that mimicked the predicted failure exactly.  So
     * sub-word READ behaviour against this BAR has never been observed by
     * anything, on either side of the OS boundary.
     *
     * It matters because sdbus polls at sub-word width and nothing else does.
     * .text+0x3050 reads a BYTE, .text+0x3158 reads a HALFWORD, and the two
     * loops that produce 0xC00000A3 poll register 0x2F as a byte and register
     * 0x2C as a halfword.  Every reader in THIS driver, and every read in the
     * m1n1 session, was a ULONG.  If sub-word reads to this aperture return
     * all-ones under Windows' own mapping while ULONG reads return the values
     * above, that is the entire bug, and no amount of 32-bit evidence can see
     * it.
     *
     * The three fields below are read back-to-back with their ULONG
     * counterparts over the SAME mapping in the SAME sample, so the comparison
     * is immune to the device changing state between reads.  The verdict is
     * derived rather than trusted; see enum apple_sdhc_width_verdict.
     */
    /* READ_REGISTER_USHORT at 0x2c.  Compare against the low half of
     * sdhci_clock_control. */
    uint32_t sdhci_clock_control_u16;
    /* READ_REGISTER_UCHAR at 0x2f -- the SOFTWARE RESET byte, the exact
     * register and width whose poll exhausts into 0xC00000A3.  Compare against
     * bits 31:24 of sdhci_clock_control. */
    uint32_t sdhci_software_reset_u8;
    /* READ_REGISTER_USHORT at 0x40.  A second, independent width probe on a
     * register whose ULONG value is known-good and non-trivial (0x396a3281),
     * so a false PASS cannot come from a register that is legitimately zero. */
    uint32_t sdhci_capabilities_u16;
    /* enum ntasi_sdhc_width_verdict, from AppleSdhcCore.h -- the derived
     * answer to "does sub-word MMIO to this BAR agree with 32-bit MMIO".
     * 2 ALL_ONES is the result that closes this investigation. */
    uint32_t sdhci_width_verdict;
};

/* flags bits.  Each one is a gate the driver actually passed, named so that a
 * zero bit is evidence rather than an absence. */
#define APPLE_SDHC_FLAG_DRIVER_ENTRY UINT32_C(0x00000001)
#define APPLE_SDHC_FLAG_ADD_DEVICE_CALLED UINT32_C(0x00000002)
#define APPLE_SDHC_FLAG_HARDWARE_ID_MATCHED UINT32_C(0x00000004)
#define APPLE_SDHC_FLAG_ATTACHED UINT32_C(0x00000008)
#define APPLE_SDHC_FLAG_START_SEEN UINT32_C(0x00000010)
#define APPLE_SDHC_FLAG_START_COMPLETED UINT32_C(0x00000020)
#define APPLE_SDHC_FLAG_RAW_LIST_PRESENT UINT32_C(0x00000040)
#define APPLE_SDHC_FLAG_TRANSLATED_LIST_PRESENT UINT32_C(0x00000080)
#define APPLE_SDHC_FLAG_RAW_DESCRIPTOR_READ UINT32_C(0x00000100)
#define APPLE_SDHC_FLAG_TRANSLATED_DESCRIPTOR_READ UINT32_C(0x00000200)
/*
 * IoAttachDeviceToDeviceStack returned the PDO ITSELF, so there is no function
 * driver underneath this filter.  That would mean sdbus.inf's [SDHost.Services]
 * did not run and the Include/Needs chain failed -- the risk the INX's header
 * comment names explicitly.
 */
#define APPLE_SDHC_FLAG_LOWER_IS_PDO UINT32_C(0x00000400)
/*
 * A second AddDevice for a PDO this driver is already attached to was
 * declined.  Expected exactly once per boot now that the package registers the
 * filter both on the devnode and on the SDHost class: PnP does not de-duplicate
 * the two lists, and two stacked copies of this filter would each rewrite and
 * revert the same two bytes.
 */
#define APPLE_SDHC_FLAG_DUPLICATE_DECLINED UINT32_C(0x00000800)
/* BUS_INTERFACE_STANDARD was obtained from the PDO. */
#define APPLE_SDHC_FLAG_BUS_INTERFACE UINT32_C(0x00001000)
/* The INVERT_CD/INVERT_WP repair was performed and read back changed. */
#define APPLE_SDHC_FLAG_PECONF_WRITTEN UINT32_C(0x00002000)
/* PECONF already carried both bits, so nothing was written. */
#define APPLE_SDHC_FLAG_PECONF_ALREADY_SET UINT32_C(0x00004000)

/* policy_flags bits: which optional behaviours were enabled for this start.
 * All of them are read from the driver software key at AddDevice time, so an
 * operator can flip one with reg.exe plus `pnputil /restart-device` and never
 * rebuild the package.
 *
 * EVERY BIT THAT TOUCHES HARDWARE DEFAULTS TO ZERO FROM 0.7.0.0.  That is not
 * caution for its own sake: 0.6.0.0's start path stalled CPU 0 four boots
 * running, and on this fabric a transaction the root complex does not complete
 * has no error to return and no exception to catch.  The only start path that
 * provably cannot stall a CPU is one that performs no bus access, so that is
 * the default, and each access is re-enabled deliberately, one registry value
 * at a time, on a boot the operator has chosen to spend.
 */
/*
 * NtasiSdhcPinTranslatedAffinity != 0.  DEFAULT OFF, and the reason is a hard
 * one:
 *
 *   IoConnectInterruptEx(CONNECT_FULLY_SPECIFIED) does NOT simply use the
 *   caller's affinity.  ntoskrnl 10.0.26100, IoConnectInterruptEx at rva
 *   0x83a2a0, calls IopGetInterruptConnectionData (rva 0x83add0) at +0x7c and,
 *   when that succeeds, walks the returned INTERRUPT_CONNECTION_DATA looking
 *   for an INTERRUPT_VECTOR_DATA entry matching the caller EXACTLY -- Vector
 *   (+0xc vs params+0x34), Irql (+0x10 vs params+0x38, wildcarded only when
 *   the caller passes 0), Mode (+0x18 vs params+0x3c), TargetProcessors.Group
 *   (+0x28 vs params+0x48) and TargetProcessors.Mask (+0x20 vs params+0x40,
 *   an 8-byte `cmp x12, x13` at +0x10c).  When the walk runs off the end it
 *   frees the table and returns the literal at rva 0x83a54c, which is
 *   0xC00000BB STATUS_NOT_SUPPORTED.
 *
 *   The table is the ARBITER's, built when the resources were granted.  A
 *   filter that narrows the mask sdbus passes therefore guarantees the walk
 *   finds nothing and converts a start that would have succeeded into
 *   STATUS_NOT_SUPPORTED.  The narrowing is kept, tested and reachable because
 *   the 0xA0 reasoning in AppleSdhcCore.h is still sound for the fallback path
 *   (IopConnectInterruptFullySpecified, taken only when
 *   IopGetInterruptConnectionData fails) -- but it must not be on by default.
 *
 * This one touches no hardware; it is off for correctness, not for safety.
 */
#define APPLE_SDHC_POLICY_PIN_AFFINITY UINT32_C(0x00000001)
/*
 * NtasiSdhcInvertCardDetect != 0: perform the PECONF INVERT_CD/INVERT_WP
 * write.  DEFAULT OFF.  Additionally requires NtasiSdhcProbeConfigSpace, and
 * requires the liveness ladder to have answered OK/ERROR_LATCHED/
 * MEMORY_DISABLED/BAR_LOST -- a write is never issued to a function that has
 * not first been shown to be answering AND to be the GL9755.
 */
#define APPLE_SDHC_POLICY_INVERT_CARD_DETECT UINT32_C(0x00000002)
/* The raw-Group rewrite.  DEFAULT ON.  It is a two-byte write into a kernel
 * buffer, not a bus access, and it is the entire reason this driver exists. */
#define APPLE_SDHC_POLICY_REWRITE_RAW_GROUP UINT32_C(0x00000004)
/*
 * NtasiSdhcSampleAperture != 0: map BAR[0] and read the SDHCI register block.
 * DEFAULT OFF -- and the most dangerous switch in the file.  0.6.0.0 did this
 * unconditionally, AFTER sdbus had FAILED IRP_MN_START_DEVICE, judging the
 * memory-decode gate from a config sample taken before the IRP ever went down.
 * A function driver that fails start can leave the device in D3hot with its
 * BAR no longer routed; an MMIO read to it then never completes.
 */
#define APPLE_SDHC_POLICY_SAMPLE_MMIO UINT32_C(0x00000008)
/*
 * NtasiSdhcProbeConfigSpace != 0: read PCI configuration space at all.
 * DEFAULT OFF.  This is the master switch for every config access, including
 * the liveness ladder itself -- so with it clear, `hardware_access_flags`
 * reads 0 and the start path is byte-for-byte the one 0.5.0.0 shipped.
 */
#define APPLE_SDHC_POLICY_PROBE_CONFIG UINT32_C(0x00000010)
/*
 * NtasiSdhcProbeExtendedConfig != 0: additionally read config offset 0x800,
 * the GL9755 vendor write-enable.  SEPARATE FROM THE SWITCH ABOVE, because
 * 0x800 is EXTENDED configuration space: it is reachable only through ECAM,
 * this project has never confirmed that Apple's apcie routes ECAM beyond the
 * 256-byte legacy window for an endpoint, and it is the single most suspect
 * access in 0.6.0.0's start path.  Off even when config probing is on.
 */
#define APPLE_SDHC_POLICY_PROBE_EXTENDED_CONFIG UINT32_C(0x00000020)
/*
 * NtasiSdhcSampleApertureOnFailedStart != 0: take the SDHCI register sample
 * even though sdbus's IRP_MN_START_DEVICE FAILED.  DEFAULT OFF, requires
 * NtasiSdhcSampleAperture and NtasiSdhcProbeConfigSpace, and additionally
 * requires the fresh re-probe to return exactly NTASI_SDHC_LIVENESS_OK -- a
 * strictly higher bar than the succeeding path, which also accepts
 * ERROR_LATCHED.
 *
 * WHY THIS EXISTS.  On this devnode sdbus's START has never succeeded, so gate
 * 2 of AppleSdhcSampleAperture refuses the sample unconditionally and the one
 * measurement that separates the three candidate causes of 0xC00000A3 -- BAR
 * never mapped, BAR mapped but reading all-ones, BAR mapped and reading real
 * values that simply never change -- cannot be taken at all.  A gate whose
 * effect is that the failing case can never be measured is not caution, it is
 * a dead end.
 *
 * WHY IT IS NOT THE ACCESS THAT STALLED CPU 0.  0.6.0.0 read the aperture
 * after a failed start with NO fresh evidence: it judged memory decode from a
 * config sample taken before the IRP went down, and a device dropped to D3hot
 * with its BAR unrouted answers an MMIO read with a transaction the fabric
 * never completes.  The four conditions LIVENESS_OK requires are each a direct
 * contradiction of that state, taken from config space -- which always answers
 * -- microseconds before the read: the function is answering and is the
 * GL9755, PCI_COMMAND.MEMORY_SPACE is set so the BAR is decoding, BAR0 still
 * reads back the base the arbiter granted so the function has not been reset,
 * and no target abort is latched so it has not already refused a transaction
 * addressed to itself.
 */
#define APPLE_SDHC_POLICY_SAMPLE_MMIO_ON_FAILED_START UINT32_C(0x00000040)

/*
 * hardware_access_flags: which accesses were actually ATTEMPTED.  Distinct
 * from policy_flags, which says what was PERMITTED -- a gate that refused
 * shows a policy bit set and a hardware bit clear, and that difference is the
 * whole record of the ladder having done its job.  A boot that survives with
 * this field reading 0 is proof the start path touched no hardware.
 */
#define APPLE_SDHC_HW_CONFIG_FIRST_READ UINT32_C(0x00000001)
#define APPLE_SDHC_HW_CONFIG_HEADER UINT32_C(0x00000002)
#define APPLE_SDHC_HW_CONFIG_CAPABILITY_WALK UINT32_C(0x00000004)
#define APPLE_SDHC_HW_CONFIG_VENDOR UINT32_C(0x00000008)
#define APPLE_SDHC_HW_CONFIG_EXTENDED UINT32_C(0x00000010)
#define APPLE_SDHC_HW_CONFIG_WRITE UINT32_C(0x00000020)
#define APPLE_SDHC_HW_CONFIG_REPROBE UINT32_C(0x00000040)
#define APPLE_SDHC_HW_APERTURE_MAPPED UINT32_C(0x00000080)
#define APPLE_SDHC_HW_APERTURE_READ UINT32_C(0x00000100)

/* GL9755 vendor config-space offsets, from Linux
 * drivers/mmc/host/sdhci-pci-gli.c (gli_probe_slot_gl9755). */
#define APPLE_SDHC_PCI_SLOT_INFORMATION 0x40u
#define APPLE_SDHC_PCI_PECONF 0x44u
#define APPLE_SDHC_PCI_CFG2 0x48u
#define APPLE_SDHC_PCI_SERDES 0x70u
#define APPLE_SDHC_PCI_VENDOR_UNLOCK 0x800u
#define APPLE_SDHC_PECONF_INVERT_CD UINT32_C(0x40000000) /* bit 30 */
#define APPLE_SDHC_PECONF_INVERT_WP UINT32_C(0x80000000) /* bit 31 */
#define APPLE_SDHC_VENDOR_UNLOCK_BIT UINT32_C(0x00000001)

/* SD Host Controller Simplified Specification register offsets. */
#define APPLE_SDHC_MMIO_PRESENT_STATE 0x24u
#define APPLE_SDHC_MMIO_HOST_CONTROL 0x28u
#define APPLE_SDHC_MMIO_CLOCK_CONTROL 0x2cu
#define APPLE_SDHC_MMIO_INT_STATUS 0x30u
#define APPLE_SDHC_MMIO_CAPABILITIES_LOW 0x40u
#define APPLE_SDHC_MMIO_CAPABILITIES_HIGH 0x44u
#define APPLE_SDHC_MMIO_SLOT_INT_VERSION 0xfcu
/* The SOFTWARE RESET byte.  sdbus reads exactly this register at exactly this
 * width in the loop that exhausts into 0xC00000A3. */
#define APPLE_SDHC_MMIO_SOFTWARE_RESET 0x2fu
/* The whole register file is 256 bytes; refuse an aperture shorter than that
 * rather than reading off the end of a mapping. */
#define APPLE_SDHC_MMIO_MINIMUM_LENGTH 0x100u

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
/*
 * Size AND per-field offsets, for the reason recorded in the source-level contract
 * as "Verify struct offsets, not headers": RE'd headers and cached offsets
 * have been wrong repeatedly in this project, so nothing a decoder reads is
 * left to the compiler's layout rules unchecked.
 */
#define APPLE_SDHC_ASSERT_OFFSET(_field, _offset)                             \
    _Static_assert(offsetof(struct apple_sdhc_start_telemetry_v1, _field) ==   \
                       (_offset##u),                                          \
                   "ASDH offset moved: " #_field)

_Static_assert(sizeof(struct apple_sdhc_start_telemetry_v1) == 296u,
               "ASDH ABI size changed without a version bump");
/* v1 was 240 bytes; the v2 tail starts exactly where v1 ended. */
_Static_assert(offsetof(struct apple_sdhc_start_telemetry_v1, liveness) == 240u,
               "the v2 tail must begin at the v1 record size");
/* v2 was 280 bytes; the v3 tail starts exactly where v2 ended, so a v2 decoder
 * reads a v3 record correctly and simply does not see this tail. */
_Static_assert(offsetof(struct apple_sdhc_start_telemetry_v1,
                        sdhci_clock_control_u16) == 280u,
               "the v3 tail must begin at the v2 record size");
APPLE_SDHC_ASSERT_OFFSET(sdhci_clock_control_u16, 280);
APPLE_SDHC_ASSERT_OFFSET(sdhci_software_reset_u8, 284);
APPLE_SDHC_ASSERT_OFFSET(sdhci_capabilities_u16, 288);
APPLE_SDHC_ASSERT_OFFSET(sdhci_width_verdict, 292);

APPLE_SDHC_ASSERT_OFFSET(raw_list_va, 0);
APPLE_SDHC_ASSERT_OFFSET(translated_list_va, 8);
APPLE_SDHC_ASSERT_OFFSET(raw_affinity, 16);
APPLE_SDHC_ASSERT_OFFSET(translated_affinity, 24);
APPLE_SDHC_ASSERT_OFFSET(translated_affinity_at_forward, 32);
APPLE_SDHC_ASSERT_OFFSET(pinned_affinity_candidate, 40);
APPLE_SDHC_ASSERT_OFFSET(memory_physical, 48);
APPLE_SDHC_ASSERT_OFFSET(signature, 56);
APPLE_SDHC_ASSERT_OFFSET(version, 60);
APPLE_SDHC_ASSERT_OFFSET(size, 64);
APPLE_SDHC_ASSERT_OFFSET(flags, 68);
APPLE_SDHC_ASSERT_OFFSET(driver_revision, 72);
APPLE_SDHC_ASSERT_OFFSET(add_device_calls, 76);
APPLE_SDHC_ASSERT_OFFSET(start_count, 80);
APPLE_SDHC_ASSERT_OFFSET(lower_start_status, 84);
APPLE_SDHC_ASSERT_OFFSET(raw_decision, 88);
APPLE_SDHC_ASSERT_OFFSET(raw_descriptor_flags, 92);
APPLE_SDHC_ASSERT_OFFSET(raw_group_original, 96);
APPLE_SDHC_ASSERT_OFFSET(raw_message_count, 100);
APPLE_SDHC_ASSERT_OFFSET(raw_vector, 104);
APPLE_SDHC_ASSERT_OFFSET(rewrite_applied, 108);
APPLE_SDHC_ASSERT_OFFSET(rewrite_reverted, 112);
APPLE_SDHC_ASSERT_OFFSET(affinity_decision, 116);
APPLE_SDHC_ASSERT_OFFSET(translated_descriptor_flags, 120);
APPLE_SDHC_ASSERT_OFFSET(translated_group, 124);
APPLE_SDHC_ASSERT_OFFSET(translated_level, 128);
APPLE_SDHC_ASSERT_OFFSET(translated_vector, 132);
APPLE_SDHC_ASSERT_OFFSET(affinity_applied, 136);
APPLE_SDHC_ASSERT_OFFSET(affinity_reverted, 140);
APPLE_SDHC_ASSERT_OFFSET(pnp_minor_seen_low, 144);
APPLE_SDHC_ASSERT_OFFSET(memory_length, 148);
APPLE_SDHC_ASSERT_OFFSET(publish_status, 152);
APPLE_SDHC_ASSERT_OFFSET(publish_target, 156);
APPLE_SDHC_ASSERT_OFFSET(publish_count, 160);
APPLE_SDHC_ASSERT_OFFSET(policy_flags, 164);
APPLE_SDHC_ASSERT_OFFSET(config_read_bytes, 168);
APPLE_SDHC_ASSERT_OFFSET(config_vendor_device, 172);
APPLE_SDHC_ASSERT_OFFSET(config_command_status, 176);
APPLE_SDHC_ASSERT_OFFSET(config_bar0, 180);
APPLE_SDHC_ASSERT_OFFSET(config_slot_information, 184);
APPLE_SDHC_ASSERT_OFFSET(config_peconf, 188);
APPLE_SDHC_ASSERT_OFFSET(config_cfg2, 192);
APPLE_SDHC_ASSERT_OFFSET(config_serdes, 196);
APPLE_SDHC_ASSERT_OFFSET(config_vendor_unlock, 200);
APPLE_SDHC_ASSERT_OFFSET(config_peconf_after, 204);
APPLE_SDHC_ASSERT_OFFSET(mmio_read_status, 208);
APPLE_SDHC_ASSERT_OFFSET(sdhci_present_state, 212);
APPLE_SDHC_ASSERT_OFFSET(sdhci_host_control, 216);
APPLE_SDHC_ASSERT_OFFSET(sdhci_clock_control, 220);
APPLE_SDHC_ASSERT_OFFSET(sdhci_int_status, 224);
APPLE_SDHC_ASSERT_OFFSET(sdhci_capabilities_low, 228);
APPLE_SDHC_ASSERT_OFFSET(sdhci_capabilities_high, 232);
APPLE_SDHC_ASSERT_OFFSET(sdhci_slot_int_version, 236);
/* Version 2. */
APPLE_SDHC_ASSERT_OFFSET(liveness, 240);
APPLE_SDHC_ASSERT_OFFSET(liveness_at_aperture, 244);
APPLE_SDHC_ASSERT_OFFSET(config_link_status, 248);
APPLE_SDHC_ASSERT_OFFSET(config_pcie_cap_offset, 252);
APPLE_SDHC_ASSERT_OFFSET(config_probe_status, 256);
APPLE_SDHC_ASSERT_OFFSET(hardware_access_flags, 260);
APPLE_SDHC_ASSERT_OFFSET(config_vendor_device_at_aperture, 264);
APPLE_SDHC_ASSERT_OFFSET(config_command_status_at_aperture, 268);
APPLE_SDHC_ASSERT_OFFSET(aperture_required_length, 272);
APPLE_SDHC_ASSERT_OFFSET(config_link_capabilities, 276);
#endif

#endif
