/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_WIFI_TELEMETRY_H
#define APPLE_BCM_WIFI_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Structured start telemetry for AppleBcmWifi, modeled on the two existing
 * driver conventions in this repository:
 *
 *   - drivers/AppleNvme/AppleNvmeTelemetry.h: a stable magic + versioned
 *     binary record.
 *   - drivers/AppleDisplay/AppleDisplayStartTelemetry.h: a fixed-width
 *     REG_BINARY record written under the device's registry key at each
 *     bring-up stage so a failure is diagnosable without a kernel debugger.
 *
 * AppleBcmWifi is a NetAdapterCx/WiFiCx WDF driver, not a StorPort miniport,
 * so there is no StorPortLogSystemEvent equivalent available to it; the
 * REG_BINARY-under-registry-key shape is the one that fits. Unlike the
 * AppleDisplay implementation, this one is written under PLUGPLAY_REGKEY_DRIVER
 * (the driver's own software key), not PLUGPLAY_REGKEY_DEVICE, and every
 * failure to open the key or write the value is logged via KdPrintEx rather
 * than swallowed by a bare `return;` -- see AppleBcmWifi.c
 * AppleBcmWifiPublishStartTelemetry(). A real defect was found in the
 * AppleDisplay implementation during this work (device-key open failure was
 * silent); this header and its writer are deliberately not a copy of that
 * mistake.
 */

#define APPLE_BCM_WIFI_TELEMETRY_SIGNATURE UINT32_C(0x54574241) /* "ABWT" */
/*
 * Versions 2 and 3 APPEND fields; neither ever moves or removes one. The
 * registry value name is deliberately unchanged so an existing decoder keeps
 * finding the record, and `size` (not the name) is what says how much is
 * there.
 *
 *   v1 = 168 bytes
 *   v2 = 184 bytes  (backplane_detail took over v1's reserved0 IN PLACE, plus
 *                    three appended fields)
 *   v3 = 256 bytes  (the sys_mem RAM-derivation block, appended 2026-08-01
 *                    after a live boot returned backplane_detail 23 with no
 *                    way to tell WHICH half of the check rejected the size)
 *  v33 = 1416 bytes (the post-release SRAM diff, appended 2026-08-06 after
 *                    the first fully clean failure: image verified in SRAM,
 *                    CA7 released with CPUHALT cleared, a full minute of
 *                    waiting, and the top-of-RAM word never moved)
 *  v32 = 1360 bytes (the download step marker, appended 2026-08-06 after the
 *                    backplane route carried the whole image and the record
 *                    still could not say what happened next -- the last
 *                    publish in the download sits 316 lines before its end)
 *  v31 = 1344 bytes (the cold-vs-warm receipt, appended 2026-08-06 after a
 *                    version that completed the download on a live install
 *                    and faulted on the next cold boot -- an asymmetry the
 *                    record could only be told about, never show)
 *  v30 = 1328 bytes (the real CA7 wrapper state either side of the release,
 *                    appended 2026-08-06 after m1n1 proved that wrapper is
 *                    live from cold -- which retires the "not attempted"
 *                    sentinel that had stood in for it since 0.20.0.0)
 *  v29 = 1296 bytes (the three-point BAR2 liveness bisection, appended
 *                    2026-08-06 after bare metal exonerated the device on
 *                    every axis and left "the aperture is closed somewhere
 *                    between the edge and the copy" as the only live claim,
 *                    with no way to say WHERE)
 *  v28 = 1264 bytes (the pre-copy re-edge receipts, appended 2026-08-06
 *                    after 0.41 proved the D0Entry edge completes, the
 *                    backplane reads all 23 banks, decode is proven -- and
 *                    the first BAR2 access still aborts, so the aperture is
 *                    opened and closed again before it is used)
 *  v27 = 1248 bytes (the unconditional sys_mem reset->up edge receipts,
 *                    appended 2026-08-06 after m1n1 measured the aperture
 *                    opening on that edge and proved 0.39's conditional
 *                    deassert performed no transition at all under Windows)
 *  v26 = 1232 bytes (the PCIe2 clock/power-domain sample block and the
 *                    pre-download flush, appended 2026-08-06 after a record
 *                    that stopped at stage 9 with tcm_gate NOT_REACHED turned
 *                    out to be unable to say whether the download had run)
 *  v25 = 1152 bytes (the forced D0 sys_mem decoder-rearm receipt, appended
 *                    2026-08-05 after hardware proved direct BAR2 starts
 *                    unbacked and the non-asserting FGC/CLK pulse plus
 *                    deassertion of an inherited reset restores it)
 *  v24 = 1128 bytes (the post-power-transition native-attach receipt,
 *                    appended 2026-08-05 after TCM worked in PrepareHardware
 *                    and disappeared at the first post-connect read)
 *  v23 = 1112 bytes (the native TCM sizing receipt, appended 2026-08-05 after
 *                    a cold start accepted the full posted firmware copy but
 *                    external-aborted on the first BAR2+RamBase read. The
 *                    required brcmf_pcie_attach() REG_BAR2_CONFIG write-back
 *                    is now unconditional and its exact value/path are
 *                    recorded.)
 *  v18 = 1048 bytes (the EROM address-descriptor capture and the pre-write
 *                    read sweep, appended 2026-08-02. v17 planned a route to
 *                    the firmware RAM from three inferences and no
 *                    measurement of this die; it turned out the die has been
 *                    publishing the answer in its own enumeration table on
 *                    every start, and the walk -- copied line for line from
 *                    brcmfmac -- was discarding it at chip.c:872. Parsing it
 *                    costs no bus transaction at all. The sweep exists
 *                    because two proven words never licensed 736 unproven
 *                    pages of posted writes.)
 *  v17 = 912 bytes  (the BAR-config descriptor and the BAR0 backplane route,
 *                    appended 2026-08-02. v16 settled that BAR2 cannot be
 *                    probed from inside Windows at all -- a read aborts, a
 *                    write wedges -- so this version stops trying to and
 *                    instead reads the endpoint's OWN description of what
 *                    BAR2 decodes (eight dwords, two independent paths, all
 *                    root-complex terminated) and plans a second route to the
 *                    firmware RAM that does not involve BAR2 in any way.)
 *  v16 = 736 bytes  (the teardown breadcrumb, appended 2026-08-01 after a
 *                    clean refusal was followed by an IRQL_NOT_LESS_OR_EQUAL
 *                    during PnP removal. The start path had complete
 *                    evidence and the unwind had none, so the stage had to be
 *                    inferred from a faulting address. Published at every
 *                    unwind step.)
 *  v15 = 704 bytes  (the config-space-only aperture evidence block, appended
 *                    2026-08-01 the same night v14 shipped. v14 proved the
 *                    granted length was never the constraint, and the posted
 *                    -write probe that was supposed to test the aperture HUNG
 *                    the machine -- so the safety property became "cannot
 *                    fail to complete", the probe was removed outright, and
 *                    every remaining observation is a root-complex-terminated
 *                    config read.)
 *  v14 = 664 bytes  (the TCM aperture decision block, appended 2026-08-01.
 *                    Everything needed to settle the BAR2 question in ONE
 *                    boot -- the length Windows granted, config 0x84, the
 *                    computed window, and the exact address the first store
 *                    would have gone to -- all recorded BEFORE any BAR2
 *                    transaction is attempted, and recorded whether or not
 *                    the store is ever issued.)
 *   v4 = 296 bytes  (the sys_mem coreinfo FIELD decode, appended 2026-08-01
 *                    the same day: v3 answered its question in one read --
 *                    coreinfo 0x08171800, a real value from a core that was
 *                    genuinely up -- and the answer was that the bank count
 *                    was being read out of the wrong bits entirely)
 *  v13 = 600 bytes  (the aperture-probe kill switch, appended 2026-08-01.
 *                    It first landed in v12's tail padding, leaving the size
 *                    unchanged at 592 -- which broke the diag generator's
 *                    size-to-version map and blocked every other driver's
 *                    layouts. Padded out to 600 so size and version stay in
 *                    bijection; that map is the tool's invariant.)
 *  v12 = 592 bytes  (the sizing-quirk kill switch, appended 2026-08-01:
 *                    the quirk is default-OFF and its use is recorded, plus a
 *                    cross-restart breadcrumb, because its damage surfaces on
 *                    the NEXT device start rather than the one that ran it)
 *  v11 = 576 bytes  (the TCM aperture sizing quirk, appended 2026-08-01:
 *                    upstream re-arms PCIe2 indirect config 0x4e0 at every
 *                    probe -- "BAR1 window may not be sized properly" -- and
 *                    this driver never did, which is why a 16 MB BAR decoded
 *                    2 MB and died exactly at RamBase)
 *  v10 = 568 bytes  (the posted-write aperture probe, appended 2026-08-01:
 *                    the aperture can be proven WITHOUT reading it, because
 *                    writes are posted and the endpoint records its refusal
 *                    in PCI Status)
 *   v9 = 560 bytes  (the vendor-window set and the image read-back,
 *                    appended 2026-08-01: fn0's BAR2_WINDOW is ZERO, so the
 *                    TCM aperture decodes nothing and the whole firmware
 *                    download was silently swallowed by posted writes)
 *   v8 = 528 bytes  (the BAR2-window block, appended 2026-08-01: the whole
 *                    TCM aperture dies at once after the signed release and
 *                    never returns, which is a lost window rather than
 *                    unmapped memory -- so the vendor config windows are
 *                    snapshotted and compared, and the ARM core's own
 *                    reset state is captured through BAR0, which lives)
 *   v7 = 496 bytes  (the mailbox gate, appended 2026-08-01: the endpoint
 *                    turned out to be ALIVE and target-aborting reads inside
 *                    its own BAR2, so TCM is no longer read without positive
 *                    evidence from a register block that still answers)
 *   v6 = 480 bytes  (the device-liveness block, appended 2026-08-01: v5
 *                    proved the signed path runs, and then the completion
 *                    poll took an external abort because the whole endpoint
 *                    had left the bus -- which v5 reported identically to
 *                    "firmware published nothing")
 *   v5 = 440 bytes  (the signed-boot block, appended 2026-08-01: v4's record
 *                    said "stage 10, firmware_status 0xC0000185" and nothing
 *                    else, and every one of the ten steps in
 *                    drivers/AppleBcmWifi/README.md's "Signed boot"
 *                    section was equally consistent with it. Three of them
 *                    turned out not to be implemented at all. From now on the
 *                    record names the substep, the path taken, every address
 *                    the trailer occupies, and the firmware's own 0x28-byte
 *                    verification area read straight back out of TCM)
 *
 * The v1 and v2 sizes are load-bearing: the telemetry layout contract
 * maps them back to a record version, so a short record is reported as an
 * older driver rather than mis-decoded.
 */
#define APPLE_BCM_WIFI_TELEMETRY_VERSION 33u
#define APPLE_BCM_WIFI_TELEMETRY_VALUE L"AppleBcmWifiStartTelemetryV1"

/*
 * Bring-up stage. Values are monotonically increasing along the sequence in
 * drivers/AppleBcmWifi/README.md; a driver instance that never gets
 * past APPLE_BCM_WIFI_STAGE_TRANSPORT_GATE never touched hardware.
 */
enum apple_bcm_wifi_stage {
    APPLE_BCM_WIFI_STAGE_NONE = 0,
    APPLE_BCM_WIFI_STAGE_DEVICE_ADD = 1,
    APPLE_BCM_WIFI_STAGE_TRANSPORT_GATE = 2,
    APPLE_BCM_WIFI_STAGE_RESOURCES_PARSED = 3,
    APPLE_BCM_WIFI_STAGE_BAR_MAPPED = 4,
    APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED = 5,
    APPLE_BCM_WIFI_STAGE_OTP_READ = 6,
    APPLE_BCM_WIFI_STAGE_MANIFEST_LOADED = 7,
    APPLE_BCM_WIFI_STAGE_DART_CLIENT_ACQUIRED = 8,
    APPLE_BCM_WIFI_STAGE_INTERRUPT_CREATED = 9,
    APPLE_BCM_WIFI_STAGE_FIRMWARE_DOWNLOADED = 10,
    APPLE_BCM_WIFI_STAGE_SHARED_MEMORY_READY = 11,
    APPLE_BCM_WIFI_STAGE_COMMON_RINGS_READY = 12,
    APPLE_BCM_WIFI_STAGE_GET_VERSION_COMPLETE = 13,
    APPLE_BCM_WIFI_STAGE_ADAPTER_CREATED = 14,
    APPLE_BCM_WIFI_STAGE_COMPLETE = 15,
};

/*
 * Sub-cause for a APPLE_BCM_WIFI_STAGE_BACKPLANE_IDENTIFIED failure.
 *
 * AppleBcmWifiHwIdentify() had SEVEN distinct ways to return
 * STATUS_DEVICE_CONFIGURATION_ERROR (0xC0000182) and the record could not
 * tell them apart -- which cost a full diagnosis cycle on 2026-07-31, where
 * the published record said only "stage 5, 0xC0000182" and the actual cause
 * (the EROM walk) had to be re-derived from source. Every exit from that
 * function now stamps one of these first.
 */
enum apple_bcm_wifi_backplane_detail {
    APPLE_BCM_WIFI_BACKPLANE_OK = 0,
    /* The windowed ChipCommon chipid read itself failed. */
    APPLE_BCM_WIFI_BACKPLANE_CHIPID_READ = 1,
    /* chipid decoded, but it is not a BCM4388. */
    APPLE_BCM_WIFI_BACKPLANE_CHIPID_NOT_4388 = 2,
    /* The ChipCommon eromptr register read failed. */
    APPLE_BCM_WIFI_BACKPLANE_EROMPTR_READ = 3,
    /* eromptr read back as 0 or 0xffffffff. */
    APPLE_BCM_WIFI_BACKPLANE_EROMPTR_INVALID = 4,
    /* The windowed bulk read of the EROM snapshot failed. */
    APPLE_BCM_WIFI_BACKPLANE_EROM_READ = 5,
    /* The EROM parsed, but produced no cores at all. */
    APPLE_BCM_WIFI_BACKPLANE_EROM_EMPTY = 6,
    /* The EROM has no ChipCommon (0x800) core. */
    APPLE_BCM_WIFI_BACKPLANE_NO_CHIPCOMMON = 7,
    /* The EROM has no PCIe2 (0x83c) core. */
    APPLE_BCM_WIFI_BACKPLANE_NO_PCIE2 = 8,
    /* The EROM has neither an ARM CA7 (0x847) nor an ARM CR4 (0x83e). */
    APPLE_BCM_WIFI_BACKPLANE_NO_ARM = 9,
    /* The firmware RAM window does not fit inside the assigned BAR2. */
    APPLE_BCM_WIFI_BACKPLANE_RAM_WINDOW = 10,
    /*
     * The EROM parsed but places ChipCommon somewhere other than
     * SI_ENUM_BASE. That is the real evidence that the config-0x80 backplane
     * window is not doing what the driver believes, and it is a far stronger
     * test than the window register's own readback.
     */
    APPLE_BCM_WIFI_BACKPLANE_CHIPCOMMON_BASE_MISMATCH = 11,
    /*
     * ---- Appended 2026-07-31. Enum values only: the record struct below is
     * unchanged, so the v2 ABI (184 bytes, every v1 offset frozen) is
     * untouched and no version bump is warranted. ----
     */
    /*
     * config 0x80 did not read back the page base just written, even after
     * the one rewrite brcmf_pcie_select_core() performs. The access that
     * needed it was NOT issued.
     *
     * brcmfmac proceeds here (pcie.c:640-648) and this driver used to as
     * well. It no longer may: on this platform an MMIO read the endpoint does
     * not answer is an external abort that m1n1 traps, which stops the whole
     * guest. "Probably the right window" is not a basis for an access with
     * that blast radius, so an unverified window is now a refusal with a name
     * instead of a gamble. Bring-up stopping here is recoverable; a frozen
     * guest is not.
     */
    APPLE_BCM_WIFI_BACKPLANE_WINDOW_READBACK = 12,
    /*
     * A windowed access was rejected by AppleBcmWifiPlanWindowedAccess():
     * zero/oversized length, an access straddling the 4 KiB window, or a BAR0
     * shorter than one granule. Refused before any dereference.
     */
    APPLE_BCM_WIFI_BACKPLANE_WINDOW_OUT_OF_RANGE = 13,
    /*
     * This chip has no OTP region in brcmf_pcie_read_otp()'s table --
     * BCM4388 included, which is the expected case on J414s. NOT a failure:
     * bring-up continues with an empty OTP identity, exactly as brcmfmac
     * continues with devinfo->otp.valid == false.
     */
    APPLE_BCM_WIFI_BACKPLANE_OTP_CHIP_UNSUPPORTED = 14,
    /*
     * The chip does have an OTP region, but the core that region lives in was
     * not among the components the EROM walk enumerated, so its base address
     * is unknown. brcmfmac: "No OTP core" -> -ENODEV (pcie.c:2081-2084).
     */
    APPLE_BCM_WIFI_BACKPLANE_OTP_CORE_MISSING = 15,
    /*
     * ---- Appended 2026-08-01. Enum values only, again: the record struct
     * below is unchanged, so the v2 ABI (184 bytes, every v1 offset frozen)
     * is untouched and no version bump is warranted. ----
     *
     * The BAR2/TCM refusals. AppleBcmWifiPlanTcmAccess() is the single choke
     * point every TCM access goes through; these are its verdicts, in the
     * same order and with the same meanings as enum
     * apple_bcm_wifi_tcm_verdict, so a record can be read without the source.
     */
    /* BAR2 was never mapped, so there is no aperture to bound against. */
    APPLE_BCM_WIFI_BACKPLANE_TCM_UNMAPPED = 16,
    /* A zero-length TCM access, or one longer than the whole aperture. */
    APPLE_BCM_WIFI_BACKPLANE_TCM_BAD_LENGTH = 17,
    /*
     * offset + length ran past the BAR2 length PnP granted -- the length taken
     * from the TRANSLATED resource list, not from any constant. Refused before
     * any dereference.
     */
    APPLE_BCM_WIFI_BACKPLANE_TCM_OUT_OF_APERTURE = 18,
    /*
     * A TCM access was attempted before the RAM geometry had been derived from
     * the memory core and the memory core observed up.
     *
     * THIS IS THE 2026-07-31 FREEZE. The driver read TCM+0x4dfffc -- 4.87 MiB
     * inside its own 16 MiB BAR2 -- with the sys_mem core in whatever state
     * iBoot left it. The endpoint claims every address in a BAR it decodes and
     * answers what it does not back with an Unsupported Request, which is a
     * synchronous external abort here, which m1n1 traps, which stops the guest.
     * Fitting inside the aperture never made the access safe.
     */
    APPLE_BCM_WIFI_BACKPLANE_TCM_WINDOW_UNPROVEN = 19,
    /* Inside BAR2, but outside the RAM the memory core says it backs. */
    APPLE_BCM_WIFI_BACKPLANE_TCM_OUT_OF_RAM_WINDOW = 20,
    /*
     * The EROM has no memory core, so the RAM size cannot be derived at all.
     * brcmf_chip_get_raminfo() returns -ENOMEM here (chip.c:785-789).
     */
    APPLE_BCM_WIFI_BACKPLANE_NO_SYS_MEM = 21,
    /*
     * RETIRED at 0.9.0.0, and deliberately still defined: a record carrying
     * 22 dates the driver that wrote it to 0.8.0.0 or earlier. Nothing emits
     * it any more and 22 must never be reused.
     *
     * It meant "the memory core is present but not up (brcmf_chip_ai_iscoreup(),
     * chip.c:264-279), and this driver refuses to bring it up the way
     * brcmfmac does (chip.c:661-662), because fn1 of this device is the
     * Bluetooth controller and a memory-core reset might take it down".
     * That refusal collapsed two very different states into one code and was
     * the single thing blocking Wi-Fi on 2026-08-01. It is replaced by 26/27/28
     * below, which distinguish them. See AppleBcmWifiCore.h,
     * AppleBcmWifiPlanSysMemBringUp(), for the evidence that retired it.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_UP = 22,
    /*
     * The size derived from the memory core's bank registers is zero, or above
     * BRCMF_CHIP_MAX_MEMSIZE -- both of which brcmf_chip_get_raminfo() rejects
     * (chip.c:800-808).
     *
     * NARROWED at 0.10.0.0. Until then this code ALSO absorbed every other way
     * the derivation could fail -- an unreadable wrapper, an unreadable
     * coreinfo, a coreinfo that decoded to zero banks, a failed read inside
     * the bank walk -- because the caller stamped it for any callee failure
     * that had not already named itself. A live boot on 2026-08-01 came back
     * with 23 and no way to tell which of those had happened. They are now
     * 29/30/31/32, and 23 means what it says: the walk COMPLETED and the total
     * it produced was rejected by the bound. Which side of the bound it failed
     * is in ram_size_derived / ram_size_limit, and the whole derivation is in
     * the sys_mem_* fields.
     */
    APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMPLAUSIBLE = 23,
    /*
     * A firmware image carried a ramsize record ("SMAR" at +0x6c,
     * brcmf_pcie_adjust_ramsize(), pcie.c:1595-1614) that does not fit in the
     * granted BAR2. Mainline assigns it unconditionally; here that would be an
     * out-of-aperture write, so the download is refused instead.
     */
    APPLE_BCM_WIFI_BACKPLANE_RAM_SIZE_IMAGE_TOO_BIG = 24,
    /*
     * A latched-window BAR0 access (Pcie2Read32Latched /
     * Pcie2Write32Latched) was refused: the window was not latched, BAR0 was
     * shorter than one 4 KiB granule, or the offset ran past the granule.
     *
     * This code exists because the read used to return 0 on refusal, and 0 is
     * exactly what "no interrupt pending" looks like in MAILBOXINT. A refusal
     * that is indistinguishable from data is a refusal that produces a wrong
     * answer somewhere else, with nothing left pointing back at it.
     */
    APPLE_BCM_WIFI_BACKPLANE_LATCHED_ACCESS_REFUSED = 25,
    /*
     * NOT A FAILURE. The memory core was found HELD IN RESET, this driver
     * brought it up itself the way brcmf_chip_sysmem_ramsize() does
     * (chip.c:661-662), and bring-up succeeded. Stage 5 continued past it.
     *
     * A core in reset is executing nothing, so this bring-up could not have
     * disturbed Bluetooth whatever the die layout is; the reasoning and the
     * evidence are on AppleBcmWifiPlanSysMemBringUp() in AppleBcmWifiCore.h.
     *
     * This is stamped so a later boot can tell "the core came up because we
     * brought it up" apart from "the core was already up" (which leaves the
     * detail at 0). If stage 5 still fails with 26 present, the failure is
     * downstream of the bring-up, not in it.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BROUGHT_UP = 26,
    /*
     * REFUSED, and this is the narrowed successor to 22. The memory core is
     * NOT in reset -- RESET_CTL.RESET reads 0 -- but its IOCTL clock bits are
     * not the up pattern that brcmf_chip_ai_iscoreup() requires
     * ((IOCTL & (FGC|CLK)) == CLK, chip.c:272-273): FGC is forced on, or CLK
     * is gated off.
     *
     * A core out of reset may be serving something, and the mainline sequence
     * would ASSERT reset on it (brcmf_chip_ai_coredisable(), chip.c:363-375)
     * before bringing it back. That is the one shape of this operation that
     * could take Bluetooth's die down underneath a driver this one does not
     * own, so it is refused. Unlike 22 this is a genuinely unproven state, not
     * a blanket policy.
     *
     * If this appears on a real boot it is new information and worth a
     * register dump: iBoot leaving the memory core clock-gated but out of
     * reset has never been observed on this part.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_NOT_IN_RESET = 27,
    /*
     * The bring-up was authorised (the core WAS in reset) and it did not take:
     * either a wrapper write failed, or RESET_CTL would not clear inside the
     * 51 attempts brcmf_chip_ai_resetcore() allows (chip.c:459-467), or the
     * core still did not read as up afterwards.
     *
     * Distinct from 27 because the cause is the silicon or the access path,
     * not the policy: 27 means the driver would not try, 28 means it tried and
     * the core did not respond.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BRING_UP_FAILED = 28,
    /*
     * ---- Appended 2026-08-01, second pass. These four split up what code 23
     * used to swallow; see the note on 23. Enum values only -- but this pass
     * DOES bump the record, because it also appends the sys_mem_* fields
     * below (v2 184 bytes -> v3 256 bytes, every v1 and v2 offset frozen). ----
     */
    /*
     * The sys_mem WRAPPER read failed, so the bring-up decision could not even
     * be made. Nothing was issued to the core. This is an access-path failure
     * (AppleBcmWifiBackplaneRead32 refused or the read returned an error), not
     * a statement about the core.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_WRAPPER_UNREADABLE = 29,
    /*
     * The core is up (already, or after our bring-up) but its coreinfo
     * register at base+0x00 could not be read.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_COREINFO_UNREADABLE = 30,
    /*
     * coreinfo was read and decoded to ZERO SRAM banks, so the walk never ran
     * and the derived size would have been 0 by construction.
     *
     * THIS FIRED ON HARDWARE at 0.10.0.0, and it was right to: sys_mem_coreinfo
     * came back 0x08171800 -- neither 0x00000000 (register block silent) nor
     * 0xffffffff (address not decoded), so "anything else means the field
     * layout is wrong" was the surviving branch, and it was the correct one.
     * The fix is in AppleBcmWifiDecodeSysMemGeometry(). If this code appears
     * again, compare sys_mem_bank_count against sys_mem_bank_count_legacy and
     * sys_mem_core_revision: the layout gate is then what to doubt.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_COUNT_INVALID = 31,
    /*
     * The bank walk started and a bankidx write or bankinfo read failed part
     * way through. sys_mem_banks_read says which bank it died on and
     * sys_mem_bank_total holds the running sum up to that point.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_READ_FAILED = 32,
    /*
     * The bank count decoded to something non-zero, but the last index the
     * walk would use is at or above SYSMEM_BANKIDX_ROM_MASK (0x80,
     * sbsysmem.h:164) -- bit 7 of bankidx is a ROM selector, so such an index
     * does not name a bank, it changes what is being enumerated. Refusing is
     * the only safe reading: a partial walk would produce a plausible total
     * for the wrong memory. sys_mem_rom_bank_count + sys_mem_bank_count says
     * how far over it went.
     */
    APPLE_BCM_WIFI_BACKPLANE_SYS_MEM_BANK_INDEX_OUT_OF_RANGE = 33,
    /*
     * The OTP region resolved and was read, and the TLV walk found no unique
     * SYS_VENDOR section in it. Added with the 4388 OTP window (asahi
     * pcie.c:2429-2433), which until 2026-08-01 was never read at all -- so
     * before that date the only possible OTP outcome on this part was
     * OTP_CHIP_UNSUPPORTED (14), which is exactly what the live record showed
     * alongside empty identity strings.
     *
     * Unlike upstream, this is NOT fatal here; see the comment at the refusal
     * in AppleBcmWifiReadWifiOtp(). Read it together with otp_first_words: an
     * all-ones region did not answer, an all-zero region answered empty.
     */
    APPLE_BCM_WIFI_BACKPLANE_OTP_PARSE_FAILED = 34,
    /*
     * An MMIO access was refused because the address was not naturally
     * aligned for the width being used. Added 2026-08-01 after driver
     * 0.12.0.0 bugchecked the machine at device start with
     * SYSTEM_THREAD_EXCEPTION_NOT_HANDLED (0x7E) /
     * STATUS_DATATYPE_MISALIGNMENT: a 32-bit store to BAR2 + 0x42a697, from
     * TcmZero() clearing the region between the firmware image and the
     * signed-boot trailer. tokara.trx is 2 270 871 bytes, so
     * RamBase + FirmwareLength is odd, and on ARM64 a BAR is Device memory
     * where that is a fault and not a slow access.
     *
     * Either of these appearing at all means a caller computed an address the
     * hardware cannot be asked for; the bring-up stops with a status instead
     * of taking the machine down.
     */
    APPLE_BCM_WIFI_BACKPLANE_ACCESS_MISALIGNED = 35,
    APPLE_BCM_WIFI_BACKPLANE_TCM_MISALIGNED = 36,
    /*
     * A TCM access was refused because nothing has yet PROVEN that the
     * endpoint decodes the address -- as opposed to TCM_WINDOW_UNPROVEN (32),
     * which means the RAM geometry itself was never derived.
     *
     * The distinction is the whole point. The window can be perfectly derived,
     * fit inside the aperture length Windows granted, and still be an address
     * the silicon answers with an Unsupported Request: MEASURED on this unit,
     * BAR2 is granted 16 MB, decodes [0, 0x1fffff], and dies at 0x200000 --
     * exactly RamBase. A read there is a synchronous external abort and a
     * bugcheck; a write there is swallowed silently. So "it fits" is not
     * permission, and this code names the gate that says so.
     *
     * Expected on every start where the posted-write probe is disabled, which
     * is the shipped default. Seeing it is the driver working, not failing.
     */
    APPLE_BCM_WIFI_BACKPLANE_TCM_DECODE_UNPROVEN = 37,
};

/*
 * Which gate the TCM aperture decision stopped at, recorded in tcm_gate.
 *
 * Read this FIRST in any record where firmware_status is non-zero and the
 * question is "why did the radio not start": it names, in one number, whether
 * the driver ever had permission to touch BAR2 and what withheld it.
 */
enum apple_bcm_wifi_tcm_gate {
    /* The download path never ran, so no decision was taken. */
    APPLE_BCM_WIFI_TCM_GATE_NOT_REACHED = 0,
    /* The plan was recorded (granted length, config 0x84, window, first
     * address) and the decision is below. */
    APPLE_BCM_WIFI_TCM_GATE_PLAN_RECORDED = 1,
    /* The RAM window was never derived from the memory core. */
    APPLE_BCM_WIFI_TCM_GATE_WINDOW_UNPROVEN = 2,
    /* The first address the download would write is outside the BAR2 length
     * the PnP arbiter granted. Purely arithmetic, decided with no bus
     * transaction of any kind. */
    APPLE_BCM_WIFI_TCM_GATE_OUTSIDE_GRANT = 3,
    /* The posted-write probe is disabled (the default), so no non-faulting
     * proof that the aperture decodes the window can exist. Refused having
     * touched BAR2 not at all. */
    APPLE_BCM_WIFI_TCM_GATE_PROBE_DISABLED = 4,
    /* The probe ran and the endpoint latched an error: the aperture does not
     * reach the RAM window. */
    APPLE_BCM_WIFI_TCM_GATE_PROBE_FAILED = 5,
    /* The probe ran clean. TCM access is permitted from here on. */
    APPLE_BCM_WIFI_TCM_GATE_DECODE_PROVEN = 6,
    /* Config space stopped answering while the probe was running, so the
     * verdict could not be read. Treated as a refusal. */
    APPLE_BCM_WIFI_TCM_GATE_PROBE_UNREADABLE = 7,
    /*
     * THE SHIPPED TERMINAL STATE from 0.25.0.0 onward. The driver reached the
     * aperture decision, recorded everything config space can tell it, and
     * refused -- because this build contains NO mechanism that could prove the
     * aperture decodes, on purpose.
     *
     * Gates 5, 6 and 7 can no longer occur: they belonged to the posted-write
     * probe, which HUNG the machine on 2026-08-01 (StartPending forever, no
     * bugcheck, power cycle) and was removed rather than defaulted off. They
     * keep their numbers because records carrying them exist.
     */
    APPLE_BCM_WIFI_TCM_GATE_PROBE_REFUTED = 8,
    /*
     * 0.27.0.0. BAR2 is still refused -- nothing changed there -- but the
     * BAR0 backplane route was planned and, if TcmBackplaneRoute was set,
     * probed. Read tcm_backplane_probe_stage next; it names which of the six
     * round-trip steps was reached.
     */
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_PLANNED = 9,
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_DISABLED = 10,
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_UNPLANNABLE = 11,
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_PROBE_FAILED = 12,
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_PROVEN = 13,
    /*
     * 0.28.0.0. The six-access round trip PASSED and then the pre-write read
     * sweep did not: some page of the RAM window between the two proven ends
     * could not be prepared. Read tcm_backplane_sweep_done and
     * tcm_backplane_sweep_last_address -- the download was never issued, and
     * that is the sweep doing its job.
     */
    APPLE_BCM_WIFI_TCM_GATE_BACKPLANE_SWEEP_FAILED = 14,
    /*
     * 0.40.0.0. The direct-BAR2 route was selected by arithmetic and then
     * REFUSED, because nothing has proven the endpoint decodes the address
     * and the registry has not armed the destructive attempt. This is the
     * shipped default and it is a healthy outcome: the devnode gets a
     * problem code, the machine keeps running, and the record is readable
     * over SSH afterwards -- which "external abort at BAR2 + RamBase" is not.
     */
    APPLE_BCM_WIFI_TCM_GATE_DIRECT_NOT_ARMED = 15,
};

/*
 * HOW FAR THE BAR0-WINDOW ROUND TRIP GOT (0.27.0.0).
 *
 * The probe is six accesses in a fixed order, and every one of them is
 * published to the registry BEFORE it is issued. That ordering is the entire
 * point: the second, fourth and sixth accesses are READS, and a
 * BAR0-windowed read of a backplane address nothing answers is a synchronous
 * external abort -- a bugcheck in a driver thread. If this record survives
 * with stage N, the access that killed the boot is stage N+1, and there is no
 * inference from a faulting address involved.
 *
 * SAVED is the pre-probe contents of the word, captured so the probe can put
 * the RAM back exactly as it found it. It is also the first thing to read on
 * a record that reaches READ_LOW_1: a saved value of 0xffffffff on both words
 * means the window was pointing at nothing that answers with data, which is a
 * different diagnosis from a value that simply does not round-trip.
 */
/*
 * HOW FAR THE SIZING QUIRK GOT. Written to the registry BEFORE each access,
 * so the value survives a bugcheck and the NEXT start can say which access
 * killed the previous one. The three accesses are not equally risky and that
 * is the whole reason for the split: steps 1 and 2 are a CONFIGADDR write and
 * a CONFIGDATA read, which AppleBcmWifiHwReadBar2ConfigReadOnly() already
 * performs eight times unconditionally on every start. Step 3, the
 * write-back, is the only genuinely new operation in the whole quirk.
 */
enum apple_bcm_wifi_sizing_quirk_step {
    APPLE_BCM_WIFI_SIZING_STEP_NOT_STARTED = 0,
    APPLE_BCM_WIFI_SIZING_STEP_SELECT_REGISTER = 1,
    APPLE_BCM_WIFI_SIZING_STEP_READ_BEFORE = 2,
    /* THE NEW OPERATION. A record whose prior_step is 3 means the machine
     * died on the write-back and this route should be abandoned. */
    APPLE_BCM_WIFI_SIZING_STEP_WRITE_BACK = 3,
    APPLE_BCM_WIFI_SIZING_STEP_RESELECT_REGISTER = 4,
    APPLE_BCM_WIFI_SIZING_STEP_READ_AFTER = 5,
    APPLE_BCM_WIFI_SIZING_STEP_COMPLETE = 6,
};

/* What TcmApertureSizingQuirk permits. */
enum apple_bcm_wifi_sizing_quirk_level {
    /* THE DEFAULT. Nothing is issued. */
    APPLE_BCM_WIFI_SIZING_LEVEL_OFF = 0,
    /* Select the register and read it. Strictly a subset of what the
     * unconditional read-only pass already does, and therefore the arm that
     * should be provably safe. */
    APPLE_BCM_WIFI_SIZING_LEVEL_PROBE = 1,
    /* Additionally write the value back -- brcmf_pcie_attach()'s actual
     * quirk, and the only genuinely new access. */
    APPLE_BCM_WIFI_SIZING_LEVEL_WRITE_BACK = 2,
};

enum apple_bcm_wifi_backplane_probe_stage {
    /* The probe never ran: either the route is disabled (the default) or the
     * plan did not produce two legal addresses. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_NOT_RUN = 0,
    /* Both addresses planned, telemetry published, nothing issued yet. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_ARMED = 1,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_LOW = 2,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SAVED_HIGH = 3,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_WRITTEN = 4,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN1_READ = 5,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_WRITTEN = 6,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PATTERN2_READ = 7,
    APPLE_BCM_WIFI_BACKPLANE_PROBE_RESTORED = 8,
    /* Both words round-tripped both patterns and were put back. The route is
     * proven for this start only; it is re-proven at every start, because a
     * proof carried across a PnP retry is a proof about a device state that no
     * longer exists. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_PROVEN = 9,
    /* A window move or a config access failed, so no MMIO was issued. This is
     * the harmless failure: it means the driver refused, not that the chip
     * did. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_WINDOW_FAILED = 10,
    /* Every access completed and the data did not match. The backplane
     * answered -- with the wrong value -- so TcmBackplaneBase is wrong or the
     * RAM is not there. Compare the readback fields against the patterns. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_MISMATCH = 11,
    /*
     * 0.28.0.0. The round trip passed and the pre-write read sweep is in
     * flight. A record left at this stage means a page of the RAM window
     * killed the boot with a read -- which is the survivable direction, and
     * tcm_backplane_sweep_last_address names the last page that answered.
     */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SWEEPING = 12,
    /* The sweep was refused by the driver (a window move that would not read
     * back). No MMIO was issued at the failing page. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SWEEP_FAILED = 13,
    /* Every page of the RAM window answered a read. The download may write
     * to pages that are all known to be backed. */
    APPLE_BCM_WIFI_BACKPLANE_PROBE_SWEPT = 14,
};

/*
 * WHERE THE UNWIND GOT TO. Published at EVERY step, so a stop that happens
 * during teardown leaves the last completed step in the registry instead of
 * making it inferable only from a faulting address.
 *
 * WHY THIS EXISTS. 0.24.0.0 refused cleanly, PnP removed the devnode, and the
 * machine then took an IRQL_NOT_LESS_OR_EQUAL (0xA) reading a stale pointer
 * at DISPATCH_LEVEL with the devnode already Removed. The refuse-and-unwind
 * path is newer and far less travelled than the success path, and on this
 * bench it runs constantly, because a devnode restart is the fastest way to
 * exercise the driver -- so it gets the same evidence treatment the start
 * path already has.
 *
 * A record whose teardown_stage is RELEASE_COMPLETE has finished unwinding;
 * anything less names the step that was in progress.
 */
enum apple_bcm_wifi_teardown_stage {
    APPLE_BCM_WIFI_TEARDOWN_NONE = 0,
    /* PrepareHardware's OWN unwind, taken when it refuses. */
    APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNWIND = 1,
    APPLE_BCM_WIFI_TEARDOWN_PREPARE_DART_RELEASED = 2,
    APPLE_BCM_WIFI_TEARDOWN_PREPARE_BUS_RELEASED = 3,
    APPLE_BCM_WIFI_TEARDOWN_PREPARE_UNMAPPED = 4,
    /* EvtDeviceReleaseHardware, which the framework runs AFTER a failed
     * EvtDevicePrepareHardware as well as after a successful one. */
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_ENTERED = 5,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_HW_STOPPED = 6,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_DART_RELEASED = 7,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_BUS_RELEASED = 8,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_UNMAPPED = 9,
    APPLE_BCM_WIFI_TEARDOWN_RELEASE_COMPLETE = 10,
};

/*
 * What was STILL HELD when EvtDeviceReleaseHardware was entered. On the
 * refuse path PrepareHardware has already released everything, so a clean
 * refuse-and-unwind shows zero here; a non-zero value means the two paths
 * disagree about who owns what, which is the bug class that produces a
 * use-after-free during removal.
 */
#define APPLE_BCM_WIFI_TEARDOWN_HELD_BAR0 UINT32_C(0x00000001)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_BAR2 UINT32_C(0x00000002)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_DART UINT32_C(0x00000004)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_BUS_INTERFACE UINT32_C(0x00000008)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT UINT32_C(0x00000010)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_FIRMWARE_READY UINT32_C(0x00000020)
#define APPLE_BCM_WIFI_TEARDOWN_HELD_INTERRUPT_PHASE UINT32_C(0x00000040)

#define APPLE_BCM_WIFI_TELEMETRY_FLAG_SYNTHETIC UINT32_C(0x00000001)
#define APPLE_BCM_WIFI_TELEMETRY_FLAG_FIRMWARE_READY UINT32_C(0x00000002)
#define APPLE_BCM_WIFI_TELEMETRY_FLAG_MANIFEST_PRESENT UINT32_C(0x00000004)
#define APPLE_BCM_WIFI_TELEMETRY_FLAG_DART_CLIENT_ACTIVE UINT32_C(0x00000008)
#define APPLE_BCM_WIFI_TELEMETRY_FLAG_INTERRUPT_CONNECTED UINT32_C(0x00000010)

/*
 * Fixed-width REG_BINARY record. Every field needed to diagnose a bring-up
 * failure offline (from nt!KdPrintCircularBuffer or the registry) without a
 * kernel debugger is explicit; nothing here requires re-deriving state from
 * the live driver object.
 */
struct apple_bcm_wifi_start_telemetry_v1 {
    /* 64-bit fields lead the struct so natural alignment inserts no
     * compiler padding anywhere; every offset below is load-bearing for the
     * _Static_assert and is exercised by the host test that round-trips
     * this struct through a byte buffer. */
    uint64_t bar0_physical_address;
    uint64_t bar2_physical_address;
    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t stage;
    uint32_t flags;
    int32_t terminal_status;
    int32_t gate_status;
    int32_t resources_status;
    int32_t bar_status;
    int32_t backplane_status;
    int32_t otp_status;
    int32_t manifest_status;
    int32_t dart_status;
    int32_t interrupt_status;
    int32_t firmware_status;
    int32_t shared_memory_status;
    int32_t ring_status;
    int32_t get_version_status;
    int32_t adapter_status;
    uint32_t bar0_length;
    uint32_t bar2_length;
    uint32_t chip_id;
    uint32_t chip_revision;
    uint32_t max_flowrings;
    uint32_t shared_memory_version;
    uint32_t last_iovar_command;
    int32_t last_iovar_status;
    uint32_t last_event_code;
    uint32_t event_count;
    char wifi_module[8];
    char wifi_vendor[8];
    char wifi_version[8];
    char antenna_sku[8];
    /*
     * Everything from here down was APPENDED in version 2. Every field above
     * keeps the offset it had in version 1, so a decoder written against V1
     * still reads a V2 record correctly; `size` says how much is present.
     */
    /* enum apple_bcm_wifi_backplane_detail. Occupies what was reserved0. */
    uint32_t backplane_detail;
    /* Cores the EROM walk produced, and the eromptr it walked. Zero here with
     * backplane_detail == EROM_EMPTY means the pointer was readable but the
     * table held nothing. */
    uint32_t erom_core_count;
    uint32_t erom_pointer;
    /*
     * How many times config 0x80 failed to read back the value just written.
     * brcmf_pcie_select_core() (pcie.c:630-653) treats that readback as
     * advisory -- it rewrites once and proceeds -- so this driver does too,
     * and counts it here instead of aborting bring-up on it. A non-zero count
     * with a sane EROM means the readback is unreliable and nothing more.
     */
    uint32_t window_readback_mismatches;
    /* Was version 2's explicit tail padding, so that the struct's 8-byte
     * alignment inserted no IMPLICIT padding a decoder would have to guess at.
     * Version 3 appends past it, so it is now interior; it keeps its offset
     * and its name because a v2 record on disk still has it there. */
    uint32_t reserved1;

    /*
     * ---- Everything from here down was APPENDED in version 3 (2026-08-01).
     * Every field above keeps the offset it had in versions 1 and 2, and the
     * first field here sits at exactly 184 -- version 2's whole size -- which
     * the _Static_assert below pins. ----
     *
     * WHY THIS BLOCK EXISTS. The first live boot of the sys_mem bring-up gate
     * (0.9.0.0, J414s, BCM4388 chip_id 0x10044388 rev 4) got past the gate,
     * brought the memory core up out of reset, and then failed stage 5 with
     * backplane_detail 23 -- RAM_SIZE_IMPLAUSIBLE. That code could not say
     * whether the derived size was 0 or absurdly large, and the two point at
     * completely different fixes. Every input to and intermediate of
     * AppleBcmWifiDeriveSysMemRamSize() is therefore recorded, so ONE live
     * read settles it.
     *
     * All of these are zero unless the derivation actually reached them, and
     * they are written whether it succeeded or failed -- a successful
     * derivation leaves the same trail, which is what makes a later
     * disagreement diagnosable rather than a re-derivation.
     */
    /* The total the bank walk produced, i.e. the exact value the
     * `== 0 || > limit` check was applied to. Zero when the walk did not
     * complete -- use sys_mem_bank_total for the partial sum in that case. */
    uint32_t ram_size_derived;
    /* APPLE_BCM_WIFI_CHIP_MAX_MEMSIZE, the bound it was compared against
     * (BRCMF_CHIP_MAX_MEMSIZE, chip.c:94 and :805-808). Recorded rather than
     * assumed by the decoder, so "the bound itself is wrong" stays a testable
     * proposition instead of a constant nobody can see. */
    uint32_t ram_size_limit;
    /* The sys_mem core addresses ACTUALLY used, as the EROM walk produced
     * them -- not the constants. m1n1's hardware-observed 4388 map says
     * base 0x18024000 / wrapper 0x18124000 (trace_wlan.py:470); a disagreement
     * here means the EROM walk, not the bank decode, is what to look at. */
    uint32_t sys_mem_base_address;
    uint32_t sys_mem_wrapper_address;
    /* The wrapper as first read, before any decision was taken. This is the
     * evidence the bring-up gate acted on: RESET_CTL bit 0 set means the core
     * was held in reset. */
    uint32_t sys_mem_ioctl_pre;
    uint32_t sys_mem_reset_ctl_pre;
    /* The wrapper re-read AFTER the bring-up. brcmf_chip_ai_iscoreup() wants
     * (IOCTL & (FGC|CLK)) == CLK and RESET_CTL.RESET clear (chip.c:271-275),
     * so ioctl_post == 0x1 with reset_ctl_post == 0 is a core that is really
     * up. Left zero when nothing was issued because the core was already up. */
    uint32_t sys_mem_ioctl_post;
    uint32_t sys_mem_reset_ctl_post;
    /* coreinfo as read from sys_mem base+0x00 (SYSMEMREGOFFS(coreinfo)). The
     * single most diagnostic word in this block: 0x00000000 or 0xffffffff mean
     * the register block is not answering with data at all. */
    uint32_t sys_mem_coreinfo;
    /*
     * The SRAM bank count the driver WALKED.
     *
     * The field's meaning -- "the count the walk actually used" -- is the same
     * in every version; the decode behind it is not, and that is the point of
     * recording it. v3 filled it from the SOCRAM SRNB field widened to five
     * bits, which reads 0 out of a real BCM4388 coreinfo. v4 fills it from the
     * sys_mem core's OWN field, selected by that core's revision. See
     * AppleBcmWifiDecodeSysMemGeometry() in AppleBcmWifiCore.h.
     */
    uint32_t sys_mem_bank_count;
    /* The bank count mainline's brcmf_chip_sysmem_ramsize() would have used:
     * (coreinfo & SRCI_SRNB_MASK) >> SRCI_SRNB_SHIFT, i.e. bits [7:4] of a
     * SOCRAM SRCI (chip.c:669). Kept, unchanged in meaning, because on this
     * part it is 0 and that number IS the diagnosis. */
    uint32_t sys_mem_bank_count_mainline;
    /* How many banks were actually read before the walk stopped. Equals
     * sys_mem_bank_count on a completed walk. */
    uint32_t sys_mem_banks_read;
    /* The running total in bytes, valid even for a partial walk. */
    uint32_t sys_mem_bank_total;
    /* The first four raw bankinfo words, exactly as read from base+0x40 after
     * writing the corresponding index to base+0x10. banksize =
     * ((bankinfo & 0x7f) + 1) * 8192 (chip.c:579-591), so 0x0000000f is a
     * 128 KiB bank and 0xffffffff is a register that is not answering. Four is
     * enough to tell a uniform bank array from garbage; the totals above cover
     * the rest. */
    uint32_t sys_mem_bankinfo0;
    uint32_t sys_mem_bankinfo1;
    uint32_t sys_mem_bankinfo2;
    uint32_t sys_mem_bankinfo3;
    /* Was version 3's explicit tail padding. Version 4 appends past it, so it
     * is now interior; it keeps its offset and its name because a v3 record on
     * disk still has it there. */
    uint32_t reserved2;

    /*
     * ---- Everything from here down was APPENDED in version 4. Every field
     * above keeps the offset it had in versions 1, 2 and 3, and the first
     * field here sits at exactly 256 -- version 3's whole size. ----
     *
     * WHY. v3 worked: it said, in one read, that the sys_mem core was up and
     * staying up, sitting where m1n1 said, answering with coreinfo
     * 0x08171800 -- and that both the four-bit and five-bit SOCRAM decodes
     * pulled 0 banks out of it. That falsified the register-not-answering
     * theory and left exactly one possibility: the wrong bits. It was. The
     * sys_mem core's coreinfo has its own layout, selected by ITS OWN
     * revision, and none of its fields overlap SOCRAM's.
     *
     * So the inputs to that selection, and every competing reading of the same
     * word, are recorded from now on. If the rev-12 fields are somehow wrong
     * too, the next record says so without another round of source archaeology.
     */
    /* The sys_mem core's revision, as the EROM walk reported it -- the value
     * that chose the layout (siutils.c:7045). m1n1 observed 12
     * (trace_wlan.py:470); if this reads something else, the layout choice is
     * the first thing to doubt, not the fields. */
    uint32_t sys_mem_core_revision;
    /* ROM banks, from the same coreinfo. They occupy the low bank indices and
     * the SRAM walk starts past them ("SW need to skip the ROM banks",
     * siutils.c:7043-7057). Expected 8 on this part. */
    uint32_t sys_mem_rom_bank_count;
    /* The first bank index the walk actually used, i.e. sys_mem_rom_bank_count.
     * Recorded separately so the record shows the index the hardware saw, not
     * a value a reader has to re-derive. */
    uint32_t sys_mem_first_bank_index;
    /* The same word read with the PRE-rev-12 sys_mem fields (SRNB bits [4:0],
     * ROMNB bits [9:5], sbsysmem.h:115-118). Recorded so the revision gate is
     * checkable from the record: if these are the sane pair and the new ones
     * are not, the gate is inverted. */
    uint32_t sys_mem_bank_count_legacy;
    uint32_t sys_mem_rom_bank_count_legacy;
    /* Four more raw bankinfo words, so eight consecutive banks are visible.
     * Combined with sys_mem_first_bank_index these are banks
     * [first, first+8), which is what shows whether the bank array is uniform
     * and whether the ROM/SRAM boundary landed where the count said. */
    uint32_t sys_mem_bankinfo4;
    uint32_t sys_mem_bankinfo5;
    uint32_t sys_mem_bankinfo6;
    uint32_t sys_mem_bankinfo7;
    /* Was version 4's explicit tail padding. Version 5 appends past it, so it
     * is now interior; it keeps its offset and its name because a v4 record on
     * disk still has it there. */
    uint32_t reserved3;

    /*
     * ---- Everything from here down was APPENDED in version 5 (2026-08-01).
     * Every field above keeps the offset it had in versions 1-4, and the first
     * field here sits at exactly 296 -- version 4's whole size. ----
     *
     * WHY THIS BLOCK EXISTS. The boot that motivated v3 and v4 finally got
     * all the way to stage 10 with gate/resources/bar/backplane/otp/manifest/
     * dart/interrupt all zero, and then failed with firmware_status
     * 0xC0000185 -- STATUS_IO_DEVICE_ERROR, meaning "the image was copied,
     * the CA7 was released, and nothing ever published a shared-info address
     * within 5000 ms".
     *
     * That single status is compatible with every one of the ten steps in
     * drivers/AppleBcmWifi/README.md's "Signed boot" section, and
     * reading the shipped source was the only way to discover that steps 5, 6
     * and 8 were not implemented and step 4 only half was. That is exactly the
     * cost this record exists to avoid, so the whole construction now reports
     * itself: which path ran, which substep refused, where every rTLV landed,
     * and -- the single most informative field here -- what the firmware's own
     * verification area says after the attempt.
     *
     * Everything below is zero on a driver that never reached the download.
     */
    /* enum apple_bcm_wifi_boot_path (AppleBcmWifiSignedBoot.h). 3 == SIGNED is
     * the only value this part should ever report; 2 == SEED_ONLY means the
     * signature was skipped, which is the silent fallback this driver now
     * refuses to make. */
    uint32_t firmware_boot_path;
    /* enum apple_bcm_wifi_signed_boot_step. 18 == COMPLETE on success; any
     * other non-zero value names the substep that refused, and is the first
     * thing to read when firmware_status is non-zero. */
    uint32_t firmware_signed_step;
    /* BCryptGenRandom()'s NTSTATUS. The seed is cryptographic by contract, so
     * a failure here is a refusal, never a weaker fallback. */
    int32_t firmware_seed_status;
    /* The NVRAM file as staged, and the stripped/padded/tokened image that
     * was actually pushed. brcmf_fw_nvram_strip() (firmware.c:395-448) turns
     * "<var>=<value>\n" text into NUL-separated records; before v5 this
     * driver pushed the raw text, so a large difference between these two is
     * expected and correct. */
    uint32_t nvram_source_length;
    uint32_t nvram_stripped_length;
    /* enum apple_bcm_wifi_nvram_detail. */
    uint32_t nvram_detail;
    /* The firmware blob length the memory map advertises as fw.end - fw.start,
     * i.e. what the signature is expected to cover. */
    uint32_t firmware_image_length;
    /* The trailer: its lowest TCM address (upstream's final `address`) and its
     * total length up to the top of RAM. Together with the per-record
     * addresses below this is enough to re-derive the whole layout offline
     * from a TCM dump. */
    uint32_t firmware_trailer_address;
    uint32_t firmware_trailer_length;
    uint32_t firmware_seed_address;
    uint32_t firmware_signature_address;
    uint32_t firmware_signature_length;
    uint32_t firmware_vstatus_address;
    uint32_t firmware_memmap_address;
    /* The bootloader heap window every rTLV was bounds-checked against
     * (pcie.c:1920-1922). A trailer address below heap_end is the refusal
     * APPLE_BCM_WIFI_SIGNED_STEP_HEAP_OVERLAP reports. */
    uint32_t firmware_heap_start;
    uint32_t firmware_heap_end;
    /* The image's first little-endian word. On the signed path it is recorded
     * but deliberately NOT written to TCM offset 0 (pcie.c:2015 and
     * :2252-2259), so a non-zero value here with firmware_boot_path == 3 is
     * correct, not a missed write. */
    uint32_t firmware_reset_vector;
    /* The ramsize-4 word as the host left it (the NVRAM length token) and as
     * the poll last saw it. Equal means the firmware never wrote anything --
     * which is what 0xC0000185 means and is worth having explicitly, because
     * "unchanged" and "changed to something implausible" are different bugs. */
    uint32_t firmware_shared_word_written;
    uint32_t firmware_shared_word_last;
    /* How long the poll actually waited, in milliseconds. */
    uint32_t firmware_wait_ms;
    /*
     * THE SINGLE MOST INFORMATIVE FIELD IN THIS BLOCK. The 0x28-byte
     * verification area (BRCMF_VSTATUS_SIZE, pcie.c:1914) that the host
     * placed zeroed into the trailer, read straight back out of TCM after the
     * CA7 was released. The host wrote zeros; anything non-zero here was
     * written by the signed bootloader and is its verdict on the image. All
     * zero means the bootloader never got as far as recording one.
     */
    uint32_t firmware_vstatus[10];
    /*
     * The Wi-Fi OTP read, which before v5 was never even attempted on this
     * part (the plan table had no 0x4388 entry, so wifi_module/wifi_vendor/
     * wifi_version came back empty and the manifest-vs-OTP cross-check in
     * AppleBcmWifiLoadManifest() silently did not run). otp_detail is an
     * enum apple_bcm_wifi_backplane_detail describing the attempt, and the
     * first four words of the OTP region are recorded raw so a parse failure
     * can be told apart from a region that is not answering at all.
     */
    uint32_t otp_detail;
    uint32_t otp_first_words[4];
    /* Was version 5's explicit tail padding. Version 6 appends past it, so it
     * is now interior; it keeps its offset and its name because a v5 record on
     * disk still has it there. */
    uint32_t reserved4;

    /*
     * ---- Everything from here down was APPENDED in version 6 (2026-08-01).
     * Every field above keeps the offset it had in versions 1-5, and the first
     * field here sits at exactly 440 -- version 5's whole size. ----
     *
     * WHY. v5 did its job: it proved the signed path ran end to end -- trailer
     * built, signature placed, TCM cleared, CA7 released per the signed
     * footer, none of which had ever executed on this hardware. Then the
     * completion poll took a SYNCHRONOUS EXTERNAL ABORT reading the
     * top-of-RAM word (ESR 0x92000010, DFSC 0x10, FAR = Bar2 + 0x4dfffc), and
     * guarded EL2 probes showed BAR0 and BAR2 both dead: the whole endpoint
     * had left the bus.
     *
     * v5 could not tell that apart from "the firmware came up and published
     * nothing" -- both were firmware_status 0xC0000185. These fields exist so
     * the next record answers, from config space alone, whether the DEVICE
     * was still there, and if not, what the last thing it said was.
     */
    /* enum apple_bcm_wifi_device_liveness. The last verdict the poll
     * computed, and the one it acted on. */
    uint32_t firmware_liveness;
    /* The verdict at the moment the poll gave up. Equal to firmware_liveness
     * unless the device came and went. */
    uint32_t firmware_liveness_at_failure;
    /* PCI Express Link Status. Bit 13 is Data Link Layer Link Active; the low
     * bits are the negotiated speed and width, so a link that came back
     * DEGRADED is visible here rather than only "up". Zero means the PCI
     * Express capability could not be read, in which case the link took no
     * part in the verdict. */
    uint32_t firmware_link_status;
    /* Config 0x00 and 0x04 exactly as read, so the verdict above can be
     * re-derived offline instead of trusted. 0xffffffff at 0x00 is the root
     * complex completing an Unsupported Request: the function is gone. */
    uint32_t firmware_config_vendor_device;
    uint32_t firmware_config_command_status;
    /* Config 0x18 -- BAR2's base. A function-level reset reverts it to zero
     * while leaving the OS's mapping pointing at an address nothing decodes,
     * which is the failure this catches before a BAR read finds it the hard
     * way. */
    uint32_t firmware_config_bar2_base;
    /* ChipCommon's chipid read back through the FIXED BAR0 aperture after the
     * release -- the middle rung of the poll's ladder. 0x10044388 means the
     * backplane was answering; 0xffffffff means it was not (or the probe was
     * skipped because config space had already said no). */
    uint32_t firmware_backplane_probe;
    /* How long the driver waited after the CA7 release before touching any
     * BAR at all, and how many poll iterations ran. brcmfmac has no settle;
     * see APPLE_BCM_WIFI_FW_SETTLE_MS for why this one does. */
    uint32_t firmware_settle_ms;
    uint32_t firmware_poll_iterations;
    /* Was version 6's explicit tail padding. Version 7 appends past it, so it
     * keeps its offset and its name: 0.14.0.0 shipped v6 to hardware, so
     * records with reserved5 at 476 exist. */
    uint32_t reserved5;

    /*
     * ---- APPENDED in version 7 (2026-08-01), at exactly 480. ----
     *
     * WHY. v6 asked "is the device still on the bus?" and got "yes" -- and
     * the abort happened anyway, because the device being alive and the
     * address being backed are different propositions. The endpoint was
     * decoding, bus-mastering, holding its BAR, and target-aborting reads of
     * the top of its own SRAM. So TCM is no longer read after the release
     * without positive evidence from a register block that still answers.
     */
    /* MAILBOXINT read through the FIXED BAR0 PCIe2 aperture after the
     * release, and whether it ever indicated anything. TCM is not read until
     * it does -- see APPLE_BCM_WIFI_SIGNED_STEP_NO_COMPLETION_SIGNAL. */
    uint32_t firmware_mailbox_probe;
    uint32_t firmware_mailbox_signalled;
    /* Explicit again, for the same reason reserved1..5 were: with these the
     * struct is 496 bytes, a multiple of its 8-byte alignment. */
    uint32_t reserved6;
    uint32_t reserved7;

    /*
     * ---- APPENDED in version 8 (2026-08-01), at exactly 496. ----
     *
     * WHY. The ladder came back with no boundary at all: the ENTIRE BAR2
     * aperture target-aborts after the signed release -- offset 0 as dead as
     * the top word -- and it never returns for the rest of the boot, while
     * BAR0 keeps answering a real chipid and MAILBOXINT stays 0. A whole
     * aperture dying at once is a lost WINDOW, not unmapped memory, and BAR2
     * on these parts is steered by the Broadcom vendor register at config
     * 0x84 (hci_bcm4377.c bcm4377_init_cfg).
     *
     * So: the windows are snapshotted while the device is provably healthy
     * and compared afterwards, and the backplane state that IS still readable
     * is captured -- because vstatus, the thing that would say why, lives in
     * the aperture that closed.
     */
    /* Config 0x84 (BAR2_WINDOW) and 0x80 (BAR0_WINDOW1) immediately before
     * the CA7 release and again after it. A difference between before and
     * after IS the diagnosis. Equal values falsify the window hypothesis --
     * which is worth as much, and is why both are recorded. */
    uint32_t firmware_bar2_window_before;
    uint32_t firmware_bar2_window_after;
    uint32_t firmware_bar0_window1_before;
    uint32_t firmware_bar0_window1_after;
    /* Non-zero if the driver had to put a window back. */
    uint32_t firmware_vendor_windows_restored;
    /*
     * THE QUESTION VSTATUS CANNOT ANSWER, because vstatus is inside the
     * aperture that closed. Read through BAR0, which stays alive.
     *
     * RESET_CTL bit 0 SET  -> the CA7 is in reset: the ROM rejected the image
     *                         or never started it.
     * RESET_CTL bit 0 CLEAR and IOCTL CPUHALT clear -> it is executing, and
     *                         the silence is the firmware's own.
     *
     * NOT CAPTURED as of 0.21.0.0, and 0xffffffff is the "not attempted"
     * sentinel. The ARM wrapper is reachable ONLY through the dynamic BAR0
     * window, which is measured dead in exactly the state these fields would
     * be read in -- reading it bugchecked 0.20.0.0 (ESR 0x92000010,
     * FAR 0x5c20f0408). There is no fixed aperture for the CA7 and no way to
     * probe a read without risking the abort, so the measurement is dropped
     * rather than the boot. If it is ever needed, it has to be taken while
     * the device is provably healthy -- BEFORE the release, not after.
     */
    uint32_t firmware_arm_ioctl_post;
    uint32_t firmware_arm_reset_ctl_post;
    /* ChipCommon's watchdog counter -- non-zero means something armed it, and
     * a watchdog expiry is one way the aperture could have gone. */
    /* Eight uint32_t bring the struct to exactly 528 bytes, a multiple of its
     * 8-byte alignment, so no explicit tail padding is needed this time. */
    uint32_t firmware_chipcommon_watchdog;

    /*
     * ---- APPENDED in version 9 (2026-08-01), at exactly 528. ----
     *
     * WHY. The window hypothesis was confirmed, and the number was not
     * "changed by the release" -- it was ZERO. fn0's BAR2_WINDOW has
     * apparently never been programmed by anything, so the TCM aperture
     * decodes nothing and 2.2 MB of POSTED writes went nowhere while
     * reporting success. Only reads ever complained.
     *
     * These fields make that state visible from any record, and pin the
     * read-back that should have caught it on day one.
     */
    /* The whole Broadcom vendor window set, as read at snapshot time.
     * MEASURED on fn0: 0x70=18101000, 0x74=0, 0x78=0, 0x88=00080380 --
     * an incompletely programmed set, unlike fn1's. */
    uint32_t firmware_cfg_bar0_window2;
    uint32_t firmware_cfg_core2_window1;
    uint32_t firmware_cfg_core2_window2;
    uint32_t firmware_cfg_subsystem_control;
    /* config 0x84 as read immediately BEFORE the image copy. Zero here means
     * the download was refused (SIGNED_STEP_BAR2_WINDOW_UNSET) rather than
     * swallowed. Compare against firmware_bar2_window_before, which is
     * sampled later, just before the CA7 release: if this is non-zero and
     * that one is zero, the release zeroed it; if BOTH are zero it was never
     * programmed at all. That distinction changes the fix completely. */
    uint32_t firmware_bar2_window_at_download;
    /* The first and last words of the image read straight back out of TCM
     * after the copy, and whether they matched. A window that is present but
     * too SHORT loses the tail while the head lands, so both are checked. */
    uint32_t firmware_image_readback_first;
    uint32_t firmware_image_readback_last;
    uint32_t firmware_image_readback_ok;
    /* PCI Status after two posted probe writes at RamBase and at the last
     * word of the RAM window, and whether it came back clean. This is the
     * aperture test that risks nothing: writes cannot fault, and the verdict
     * is read from config space. Bit 11 (Signaled Target Abort) set here means
     * the endpoint refused the writes -- the aperture does not reach the RAM
     * window, and the download must not proceed. */
    uint32_t firmware_aperture_probe_status;
    uint32_t firmware_aperture_probe_ok;
    /* PCIe2 indirect config register 0x4e0 (REG_BAR2_CONFIG), read before and
     * after the write-back that re-arms the TCM aperture's sizing logic --
     * brcmf_pcie_attach()'s "BAR1 window may not be sized properly"
     * (pcie.c:812-824), which this driver never performed. If the aperture
     * probe passes on a boot where these are non-zero, this was the fix. */
    uint32_t firmware_bar2_config_before;
    uint32_t firmware_bar2_config_after;

    /*
     * ---- APPENDED in version 12 (2026-08-01), at exactly 576. ----
     *
     * WHY. The sizing quirk was convicted by a three-boot A/B with HwIdentify
     * unchanged throughout: without it, identify succeeds and the OTP reads;
     * with it, the NEXT device start takes an external abort reading the
     * windowed BAR0 page. It is now default-OFF behind a registry value so
     * the operator can bisect it in one boot each with no rebuild.
     */
    /* The Parameters value TcmApertureSizingQuirk as read this start
     * (0 = default, off). */
    uint32_t firmware_sizing_quirk_enabled;
    /* 1 if the quirk actually executed during THIS start. */
    uint32_t firmware_sizing_quirk_ran;
    /* TcmApertureSizingQuirkRan as found at the START of this start, i.e.
     * whether the quirk ran during some PREVIOUS one. This is the
     * cross-restart attribution: the quirk's damage never appears in the pass
     * that runs it -- identify has already succeeded by then -- it appears
     * when PnP retries. A record with prior_run = 1 and a failed identify is
     * the quirk, not a new bug. */
    /* Version 12 ended here with a reserved9 pad at 588 and a total of 592. */
    uint32_t firmware_sizing_quirk_prior_run;
    /*
     * The Parameters value TcmAperturePostedProbe as read this start
     * (0 = default, off). Appended in version 13 -- see the header note.
     *
     * WHY IT EXISTS. The posted-write aperture probe is the only thing
     * present in 0.20.0.0, 0.21.0.0 and 0.22.0.0 -- all of which abort in the
     * NEXT start's HwIdentify at the sys_mem wrapper -- and absent from
     * 0.19.0.0, which identifies cleanly. The sizing quirk was ruled out by
     * 0.22.0.0, which had it OFF and failed identically. "Posted writes
     * cannot fault" is true of the writer and says nothing about a target
     * that latches Signaled Target Abort and then stops decoding its own
     * windowed BAR0 page.
     *
     * With this and firmware_sizing_quirk_enabled both zero, the driver
     * reproduces 0.19.0.0 exactly: it refuses on 0x84 == 0 having touched
     * BAR2 not at all.
     */
    uint32_t firmware_aperture_probe_enabled;
    /*
     * RESTORING THE SIZE-TO-VERSION BIJECTION, 2026-08-01.
     *
     * v13 originally spent v12's tail pad on firmware_aperture_probe_enabled,
     * which left the record 592 bytes in BOTH versions. That broke
     * the telemetry layout contract --check outright -- known_sizes
     * maps 592 to 12, the header said 13, and the generator aborts on the
     * Wi-Fi record before it ever reaches Bluetooth's or ANS's, so it blocked
     * every other driver's layout regeneration too.
     *
     * "Teach the decoder to key on version instead" was the alternative and
     * is the wrong trade: that tool exists BECAUSE a size-based gate silently
     * mis-decoded an appended field once already, and the size-to-version map
     * is its invariant, not an implementation detail. Two words of padding
     * are cheaper than an exception to it.
     *
     * So the record grows to 600 and every version keeps a unique size.
     */
    uint32_t reserved9;
    uint32_t reserved10;

    /*
     * ---- APPENDED in version 14 (2026-08-01), at exactly 600. ----
     *
     * THE BAR2 QUESTION, SETTLED IN ONE BOOT.
     *
     * Every field below is filled BEFORE any BAR2 transaction is attempted,
     * from values the driver already holds, and none of them costs a bus
     * access that could fault. Together they answer the four things that were
     * still being inferred across boots:
     *
     *   1. WHAT DID WINDOWS ACTUALLY GRANT?      tcm_granted_length
     *      The translated resource list's BAR2 length, not a constant, not a
     *      config-space BAR read. Also present at offset 457 as bar2_length;
     *      recorded again here because the decision below was taken against
     *      THIS copy, and a decoder should not have to assume they agree.
     *
     *   2. WHAT DOES CONFIG 0x84 READ?           tcm_cfg_bar2_window
     *      Sampled at the decision point on fn0. Measured 0 on this unit,
     *      and 0x19000000 on the working fn1 -- whose BAR2 shows the SAME
     *      2 MB cliff, which is why that value is not copied across.
     *
     *   3. WHAT WINDOW DID THE DRIVER COMPUTE?   tcm_window_base,
     *                                            tcm_window_length
     *      Base is m1n1's observed SRAM_BASE; length is derived from the
     *      sys_mem core's own bank registers. Compare tcm_window_base +
     *      tcm_window_length against tcm_granted_length: if the window fits
     *      and the aperture still dies, the granted length was never the
     *      constraint and the cliff is inside the endpoint.
     *
     *   4. WHERE WOULD IT HAVE WRITTEN FIRST?    tcm_first_write_offset,
     *                                            tcm_first_write_address
     *      The BAR2 offset and the full physical address of the first store
     *      the firmware download would have issued. tcm_first_write_performed
     *      says whether it was ISSUED -- it is 0 whenever the driver refused,
     *      which is the shipped default. The address is recorded either way:
     *      that is the entire point, since the value is what an EL2 probe or
     *      a macOS-side read needs, and obtaining it must not cost a boot.
     */
    /* The BAR2 length the PnP arbiter granted, as the decision used it. */
    uint32_t tcm_granted_length;
    /* Config 0x84 (BAR2_WINDOW) on THIS function, read at the decision
     * point. 0xffffffff means config space did not answer. */
    uint32_t tcm_cfg_bar2_window;
    /* The TCM window the driver computed: RamBase, and the size derived from
     * the memory core (after any image ramsize override). */
    uint32_t tcm_window_base;
    uint32_t tcm_window_length;
    /* The BAR2 offset of the first store the download would issue, and
     * whether that offset plus one word fits inside tcm_granted_length. Zero
     * in the second field means the window itself runs off the end of the
     * aperture the OS granted -- an arithmetic refusal, no bus access. */
    uint32_t tcm_first_write_offset;
    uint32_t tcm_first_write_within_grant;
    /* bar2_physical_address + tcm_first_write_offset, i.e. the address a
     * bus-level probe should be pointed at. Recorded whether or not the write
     * was performed. */
    uint64_t tcm_first_write_address;
    /* 1 only if a store to tcm_first_write_offset was actually ISSUED this
     * start. 0 is the shipped default and is a success, not a failure. */
    uint32_t tcm_first_write_performed;
    /* 1 once a non-faulting proof exists that the endpoint decodes the RAM
     * window. Only the posted-write probe can set it. */
    uint32_t tcm_decode_proven;
    /* enum apple_bcm_wifi_tcm_gate -- which gate the decision stopped at. */
    uint32_t tcm_gate;
    /*
     * The FIRST TCM access the choke point refused this start, as
     * enum apple_bcm_wifi_tcm_verdict plus the offset and length asked for,
     * and how many refusals happened in total. A refusal is the driver
     * working; these fields exist so "which call site wanted what" does not
     * need a kernel debugger. tcm_refusal_verdict is 0xffffffff when the
     * refusal came from the decode gate rather than from the planner.
     */
    uint32_t tcm_refusal_verdict;
    uint32_t tcm_refusal_offset;
    uint32_t tcm_refusal_length;
    uint32_t tcm_refusal_count;
    /* Explicit tail padding, for the same reason reserved1..10 exist: with it
     * the record is 664 bytes, a multiple of its 8-byte alignment, so no
     * IMPLICIT padding is left for a decoder to guess at. */
    uint32_t reserved11;

    /*
     * ---- APPENDED in version 15 (2026-08-01), at exactly 664. ----
     *
     * EVERYTHING THAT DETERMINES WHAT BAR2 DECODES, READ THE ONLY WAY THAT
     * CANNOT WEDGE THE MACHINE.
     *
     * WHY THIS BLOCK EXISTS. v14 answered its question in one boot and the
     * answer eliminated the leading theory: granted length 0x1000000, window
     * [0x200000,0x4e0000), so the window ends 11 MB short of the end of the
     * grant. THE ARBITER WAS NEVER THE CONSTRAINT. The cliff is inside the
     * endpoint, and the registers that place it are all in config space.
     *
     * The same night refuted the technique that was supposed to test the
     * aperture: with the posted-write probe enabled the machine HUNG rather
     * than aborted -- no fault code, no bugcheck, no evidence, power cycle.
     * So the safety property was restated from "cannot fault" to CANNOT FAIL
     * TO COMPLETE, and only root-complex-terminated transactions have it.
     * Every field below comes from one of those: PCI config space, or the
     * fixed BAR0 aperture. Not one of them costs a BAR2 transaction.
     */
    /*
     * The Broadcom vendor window set as read AT THE APERTURE DECISION -- not
     * at the pre-release snapshot, which no longer happens because the driver
     * refuses long before the CA7 release. The v9 firmware_cfg_* fields have
     * the same names and are now always zero; these are the live ones.
     *
     * MEASURED on fn0: 0x70 = 0x18101000, 0x74 = 0, 0x78 = 0, 0x80 =
     * 0x18123000, 0x84 = 0, 0x88 = 0x00080380 -- an incompletely programmed
     * set. fn1, which works, has all of them written by bcm4377_init_cfg().
     */
    uint32_t tcm_cfg_bar0_window1;
    uint32_t tcm_cfg_bar0_window2;
    uint32_t tcm_cfg_core2_window1;
    uint32_t tcm_cfg_core2_window2;
    uint32_t tcm_cfg_subsystem_control;
    /*
     * REG_BAR2_CONFIG (0x4E0) read DIRECTLY from extended config space, as a
     * second opinion on the same register the PCIe2 indirect path reports in
     * firmware_bar2_config_before. Compare them:
     *
     *   agree      -> the value is trustworthy, and it is the endpoint's own
     *                 statement about BAR2's size/enable
     *   disagree   -> one of the two paths is lying, which is the finding
     *   _ok == 0   -> the platform did not serve extended config at all, so
     *                 only the BAR0 indirect value exists. NOT a failure of
     *                 the device.
     */
    uint32_t tcm_bar2_config_ext;
    uint32_t tcm_bar2_config_ext_ok;
    /*
     * APPLE_BCM_WIFI_FN1_BAR2_WINDOW_REFERENCE -- what the WORKING Bluetooth
     * function programs into its own 0x84. Recorded as a constant so the
     * record is self-contained: one glance shows fn0's 0x84 against the value
     * a function that successfully reads BAR2+0x400454 uses. See the block
     * comment on the define for why it is reference and not remedy.
     */
    uint32_t tcm_fn1_reference_window;
    /*
     * 1 in every record this build produces. It says, on the wire, that the
     * posted-write probe is GONE rather than merely off -- so a record showing
     * firmware_aperture_probe_enabled = 1 alongside this means the operator's
     * knob was seen and ignored, not that a probe ran.
     */
    uint32_t tcm_probe_refuted;
    /* Explicit tail padding: with it the record is 704 bytes, a multiple of
     * its 8-byte alignment, and 704 is unique among the shipped sizes. */
    uint32_t reserved12;

    /*
     * ---- APPENDED in version 16 (2026-08-01), at exactly 704. ----
     *
     * THE TEARDOWN BREADCRUMB.
     *
     * WHY. 0.24.0.0's start path did exactly what it was designed to do --
     * refused, returned 0xC00000A3, stayed diagnosable -- and then the
     * machine took an IRQL_NOT_LESS_OR_EQUAL (0xA) reading a stale pointer at
     * DISPATCH_LEVEL with the devnode already Removed. Every field the start
     * path needed was in the record; the unwind had none at all, so the stage
     * had to be inferred from a faulting address. It does not any more.
     *
     * teardown_stage is published at EVERY unwind step, so a stop mid-
     * teardown leaves the last COMPLETED step behind. Read it first: if it is
     * RELEASE_COMPLETE the unwind finished and the fault is downstream of
     * this driver; anything less names the step in progress.
     */
    /* enum apple_bcm_wifi_teardown_stage. */
    uint32_t teardown_stage;
    /* APPLE_BCM_WIFI_TEARDOWN_HELD_* -- what was still held when
     * EvtDeviceReleaseHardware was ENTERED. Zero on a clean refuse-and-unwind
     * (PrepareHardware released everything itself); non-zero means the two
     * unwind paths disagree about ownership. */
    uint32_t teardown_flags;
    /*
     * How many times each callback ran against THIS device object. PnP can
     * retry PrepareHardware without re-running AddDevice, and a count above 1
     * says so -- which changes what "the previous start" even means.
     *
     * These reset when the devnode is removed and re-added, because the
     * context is zeroed then. start_generation below is the one that does
     * not.
     */
    uint32_t prepare_hardware_count;
    uint32_t prepare_hardware_failures;
    uint32_t release_hardware_count;
    /*
     * How many times the telemetry publish REFUSED because it was called
     * above PASSIVE_LEVEL. Registry writes require PASSIVE, and a publish
     * from a DPC would itself be an IRQL_NOT_LESS_OR_EQUAL -- the exact
     * bugcheck this block was added for. Every call site is PASSIVE today;
     * this counts the day one is not, instead of crashing to prove it.
     * Non-zero here is a driver bug, and a benign one, which is the point.
     */
    uint32_t publish_irql_refusals;
    /*
     * A monotonic count of start attempts that SURVIVES device removal,
     * kept in the service Parameters key rather than in the context.
     *
     * On this bench a devnode restart is the fastest way to exercise the
     * driver, so the remove path runs far more often than it would on a
     * normal boot. Without this, every record looks like the first start and
     * a fault that only appears on the fifth cycle is invisible.
     */
    uint32_t start_generation;
    uint32_t reserved13;

    /*
     * ---- APPENDED in version 17 (2026-08-02), at exactly 736. ----
     *
     * TWO BLOCKS, ANSWERING TWO DIFFERENT QUESTIONS. Read them in this order.
     *
     * ==================================================================
     * BLOCK ONE: IS THE BAR2 APERTURE INTERNALLY SIZED TO 2 MB?
     * ==================================================================
     *
     * THE OBSERVATION THAT REFRAMES NINE BOOTS. Every note in this driver
     * describes the measured cliff as "it dies at 0x200000, which is EXACTLY
     * RamBase", and treats that coincidence as the finding. 0x200000 is also
     * EXACTLY 2 MB -- a natural power-of-two aperture size -- and a 2 MB cliff
     * inside a BAR that sizes as 16 MB is the signature of a SIZE FIELD, not
     * of a memory boundary. For BCM4388 those two numbers happen to be the
     * same number for entirely unrelated reasons, and the driver has been
     * reading the coincidence in the less useful direction the whole time.
     *
     * AND UPSTREAM NAMES THE MECHANISM IN SO MANY WORDS. brcmf_pcie_attach()
     * (pcie.c:715-724) is four lines long and its comment is the diagnosis:
     *
     *     / * BAR1 window may not be sized properly * /
     *     brcmf_pcie_select_core(devinfo, BCMA_CORE_PCIE2);
     *     brcmf_pcie_write_reg32(devinfo, ..CONFIGADDR, 0x4e0);
     *     config = brcmf_pcie_read_reg32(devinfo, ..CONFIGDATA);
     *     brcmf_pcie_write_reg32(devinfo, ..CONFIGDATA, config);
     *
     * It is called from brcmf_pcie_setup() (pcie.c:2154) -- AFTER
     * brcmf_chip_attach() has done the watchdog reset, and BEFORE
     * brcmf_chip_get_raminfo() and before the first TCM byte. Unconditional,
     * every part, every probe. This driver has never run it on a boot where it
     * could have helped.
     *
     * AND CONFIG 0x84 IS A RED HERRING FOR fn0, WHICH IS WORTH STATING
     * PLAINLY BECAUSE SO MUCH OF THIS FILE ARGUES ABOUT IT. brcmfmac runs
     * BCM4387 with rambase 0x740000 -- SEVEN AND A QUARTER MEGABYTES into the
     * same BAR1 -- and never writes config 0x84 anywhere in pcie.c. If the
     * power-on default of 0x84 limited this family's aperture to 2 MB, that
     * driver could not work on any part in it. Whatever 0x84 does for the
     * Bluetooth function, it is not what is capping fn0.
     *
     * SO THE BLOCK BELOW READS THE WHOLE FIVE-DWORD-PER-BAR DESCRIPTOR rather
     * than the single dword at 0x4E0, both ways, and records what the re-arm
     * changed. Eight config reads, twice, root-complex terminated, incapable
     * of aborting and incapable of failing to complete.
     *
     * ==================================================================
     * BLOCK TWO: THE BAR0 BACKPLANE ROUTE.
     * ==================================================================
     *
     * The design is on enum apple_bcm_wifi_tcm_backend in AppleBcmWifiCore.h
     * and the operator interface is on APPLE_BCM_WIFI_REG_BACKPLANE_ROUTE in
     * AppleBcmWifiHardware.h. What matters for a decoder is that every field
     * here is filled whether or not the route is enabled: with the knob off
     * the driver still plans both probe addresses and publishes them, so the
     * boot that arms the probe is never the boot that discovers the plan was
     * malformed.
     */

    /*
     * REG_BAR2_CONFIG and its neighbours, 0x4E0..0x4FC, read through the
     * PCIe2 core's CONFIGADDR/CONFIGDATA indirection at the FIXED BAR0+0x2000
     * aperture. Index 0 is 0x4E0 (BRCMF_PCIE_CFGREG_REG_BAR2_CONFIG) and index
     * 5 is 0x4F4 (BRCMF_PCIE_CFGREG_REG_BAR3_CONFIG), so indices 1..4 are the
     * rest of BAR2's descriptor and 6..7 are the start of BAR3's -- which
     * makes BAR3 a free control: a size field should read DIFFERENTLY there.
     */
    uint32_t bar_config_indirect[8];
    /* The same eight registers read straight out of EXTENDED config space.
     * Compare against bar_config_indirect index for index. */
    uint32_t bar_config_ext[8];
    /* Bit N is set when bar_config_ext[N] came from a config read that
     * SUCCEEDED. A zero bit means the platform did not serve that extended
     * dword, which is a fact about the root complex and not about the
     * device. */
    uint32_t bar_config_ext_ok;
    /* 1 only when every dword whose _ok bit is set matched its indirect
     * counterpart. Zero with a full _ok mask means one of the two paths is
     * lying, and that is itself the finding. */
    uint32_t bar_config_paths_agree;

    /* BAR2's own base register (config 0x18/0x1c) as the ENDPOINT holds it,
     * next to the length the arbiter granted in tcm_granted_length. A zero or
     * all-ones low half means Windows' assignment is gone, which would make
     * every other BAR2 conclusion meaningless. */
    uint32_t cfg_bar2_base_lo;
    uint32_t cfg_bar2_base_hi;
    /* Config 0x04 (Command in the low half, Status in the high half) at the
     * aperture decision and again after the sizing re-arm. Status bit 27
     * (Signaled Target Abort) and bit 29 (Received Target Abort) are the
     * endpoint's own record of an access it refused; Command bit 1 is memory
     * decode, without which nothing about BAR2 means anything. */
    uint32_t cfg_command_status_at_plan;
    uint32_t cfg_command_status_after_quirk;

    /* What this build ships as the sizing quirk's default, recorded so a
     * record is self-describing rather than requiring the reader to know
     * which driver version wrote it. */
    uint32_t sizing_quirk_default;
    /*
     * 1 when the quirk was SKIPPED because the previous start ran it and never
     * survived to a subsequent chip identification.
     *
     * THE INTERLOCK, AND WHY IT IS SHAPED THIS WAY. The quirk's damage, if it
     * has any, lands one start LATE -- in the next HwIdentify, at the sys_mem
     * wrapper. A knob alone cannot protect against that, because the boot that
     * would clear the knob is the boot that cannot run. So the breadcrumb
     * TcmApertureSizingQuirkRan is written BEFORE the quirk and cleared only
     * once a LATER start has identified the chip successfully. Finding it
     * still set at the next quirk decision therefore means "the last start
     * that ran this never got far enough to prove the chip survived" -- and
     * the quirk self-disables. Worst case is one damaged start, never two.
     */
    uint32_t sizing_quirk_self_disabled;
    /* 1 when this start found the breadcrumb set AND identified the chip, so
     * the previous quirk-running start is retroactively exonerated. */
    uint32_t sizing_quirk_survived_previous;
    /* 0x4E0 re-read from EXTENDED config after the write-back, to sit beside
     * firmware_bar2_config_after (the indirect path's copy). */
    uint32_t bar2_config_ext_after;
    /* 1 when the re-arm changed the value on either path. A ZERO here with the
     * quirk enabled is the strongest single refutation of the "aperture is
     * mis-sized" hypothesis available without another boot. */
    uint32_t bar2_config_changed;

    /* enum apple_bcm_wifi_tcm_backend -- which route TCM accesses would take
     * this start. 0 (NONE) is the shipped default and is a success. */
    uint32_t tcm_backend;
    /* The TcmBackplaneRoute Parameter as read this start. */
    uint32_t tcm_backplane_enabled;
    /* The TcmBackplaneBase Parameter as read this start (default 0). */
    uint32_t tcm_backplane_base;
    /* The two backplane addresses the round trip would touch: RamBase, and the
     * top-of-RAM word at RamBase + RamSize - 4. Recorded whether or not
     * anything is issued -- that is the point. */
    uint32_t tcm_backplane_low_address;
    uint32_t tcm_backplane_high_address;
    /* enum apple_bcm_wifi_tcm_verdict from AppleBcmWifiPlanTcmBackplaneAccess()
     * for the high address (the stricter of the two). Non-zero means the plan
     * itself was refused and no probe was possible. */
    uint32_t tcm_backplane_plan_verdict;
    /* enum apple_bcm_wifi_backplane_probe_stage. The LAST COMPLETED step. If
     * a boot dies here, the killing access is the next one. */
    uint32_t tcm_backplane_probe_stage;
    /* The round trip, word for word. saved is the pre-probe contents;
     * readback1 and readback2 are what came back after each pattern. */
    uint32_t tcm_backplane_low_saved;
    uint32_t tcm_backplane_low_readback1;
    uint32_t tcm_backplane_low_readback2;
    uint32_t tcm_backplane_high_saved;
    uint32_t tcm_backplane_high_readback1;
    uint32_t tcm_backplane_high_readback2;
    /* The NTSTATUS the probe returned, as an unsigned word. */
    uint32_t tcm_backplane_probe_status;
    /* How many 4 KiB window moves and how many bytes the download issued
     * through this route. Both zero on every refusal, which is the shipped
     * default; non-zero here is the first record in this project's history in
     * which firmware bytes reached the chip. */
    uint32_t tcm_backplane_window_moves;
    uint32_t tcm_backplane_bytes_written;
    /* Explicit tail padding: with it the record is 912 bytes, a multiple of
     * its 8-byte alignment and unique among every shipped size. */
    uint32_t reserved14;

    /*
     * ==================================================================
     * VERSION 18 -- THE ENDPOINT'S OWN ANSWER, AT ZERO BUS COST.
     * ==================================================================
     *
     * Everything above this line about WHERE the firmware RAM lives is
     * inference from other people's source: brcmfmac's rambase table, m1n1's
     * hand-copied version of it, and the Bluetooth function's arithmetic.
     * None of it is a measurement of THIS die.
     *
     * The die has been telling us the whole time. The EROM this driver reads
     * successfully on every start enumerates each core's address regions, and
     * brcmf_chip_dmp_get_regaddr() -- which this driver copied line for line
     * -- throws away every region that is not a 4 KiB or 8 KiB register
     * block (chip.c:870-872), which is precisely the shape a multi-megabyte
     * RAM aperture has. The information was fetched and discarded on every
     * one of the last fifteen boots.
     *
     * These fields are filled by PARSING A BUFFER THAT IS ALREADY IN HOST
     * MEMORY. No window is moved, no register is read, nothing is written.
     * They are therefore present on EVERY start including the default
     * all-knobs-off refusal, which is the point: the next boot answers the
     * backplane-base question whether or not anybody arms anything.
     */

    /* How many address descriptors the walk saw, and whether the table held
     * more than the capture array. */
    uint32_t erom_region_count;
    uint32_t erom_regions_truncated;

    /*
     * THE DECIDING FIELD. 1 when some SLAVE region in the EROM wholly
     * contains [RamBase, RamBase+RamSize) at the backplane base the route is
     * configured for -- i.e. when the chip itself agrees that TCM offset
     * RamBase is backplane TcmBackplaneBase+RamBase.
     *
     *   1 => the backplane route is targeting real, enumerated memory and
     *        TcmBackplaneRoute may be armed.
     *   0 => it is not, and arming the route would be a guess. Read
     *        erom_largest_slave_base instead: that is where the RAM actually
     *        is, and TcmBackplaneBase can be set to reach it without a
     *        rebuild.
     */
    uint32_t erom_ram_region_found;
    uint32_t erom_ram_region_base;
    uint32_t erom_ram_region_size;
    uint32_t erom_ram_region_core;

    /* The largest non-register SLAVE region in the whole table, whichever
     * core owns it. When erom_ram_region_found is 0 this is the answer to
     * "then where is it", and when it is 1 the two should agree. */
    uint32_t erom_largest_slave_found;
    uint32_t erom_largest_slave_base;
    uint32_t erom_largest_slave_size;
    uint32_t erom_largest_slave_core;

    /*
     * Every address descriptor belonging to the sys_mem core (0x849), RAW,
     * as {address descriptor, size descriptor} pairs in EROM order: index
     * 2*k is the k'th region's address descriptor and 2*k+1 is its size
     * descriptor (0 when the region did not carry one). A FLAT array rather
     * than [8][2] because the diag layout generator models one dimension and
     * refuses what it cannot model -- and a decoder that silently guesses at
     * a two-dimensional layout is exactly the failure this project pins
     * offsets to prevent.
     *
     * Raw words rather than decoded ones because this driver has already
     * spent two boots on a sys_mem field-layout mistake, and a raw dword
     * survives a wrong decode. The register block at 0x18024000 will be one
     * of these pairs; anything else is new information.
     */
    uint32_t erom_sysmem_region_count;
    uint32_t erom_sysmem_regions[16];

    /*
     * ==================================================================
     * THE PRE-WRITE READ SWEEP.
     * ==================================================================
     *
     * 0.27.0.0's six-access round trip proves two WORDS -- RamBase and the
     * top-of-RAM word -- and then, if armed, the download writes 2 270 871
     * bytes across 736 pages that nothing has ever touched. Every one of
     * those is a WRITE, and on this fabric a write to an address that does
     * not answer does not abort, it WEDGES (measured 2026-08-01, BAR2,
     * StartPending until a power cycle). Two proven words do not license 736
     * unproven pages.
     *
     * So before the backend is switched, one 32-bit READ is issued at the
     * start of every window granule across the RAM window. A read is the
     * survivable direction: it either completes, or it arrives as a
     * synchronous external abort with a faulting address, on a boot whose
     * record was flushed a moment earlier. The sweep therefore converts the
     * whole download from "736 chances to wedge" into "736 chances to abort",
     * and an abort is a diagnosis.
     */
    uint32_t tcm_backplane_sweep_pages;
    /* Pages that answered. Equal to _pages on success; on a failure this is
     * the count that survived and _last_address is the last GOOD one, so the
     * killing page is _last_address + the window granule. */
    uint32_t tcm_backplane_sweep_done;
    uint32_t tcm_backplane_sweep_last_address;
    /* NTSTATUS as an unsigned word: a driver-side refusal (a window move that
     * would not read back). A sweep killed by the CHIP does not set this --
     * it bugchecks, and _done is the evidence. */
    uint32_t tcm_backplane_sweep_status;
    /* The words read at the first and last swept page, so a sweep that
     * "succeeds" against a region that returns a constant is visible. */
    uint32_t tcm_backplane_sweep_first_word;
    uint32_t tcm_backplane_sweep_last_word;

    /* Was version 18's explicit tail padding. Version 19 appends past it, so
     * it is now interior; it keeps its offset and its name because an
     * 1048-byte record on disk still has it there. */
    uint32_t reserved15;

    /*
     * ---- Appended in version 19 (2026-08-05). Version 18's whole size, 1048,
     * is where this block starts, and the _Static_assert below pins it. ----
     *
     * THE SIZING QUIRK'S PRECONDITION GATE. 0.32.0.0 turned the quirk on by
     * default, which means it now issues MMIO on the ordinary boot path, on
     * the function whose BAR2 access wedged this machine on 2026-08-01. The
     * gate is what makes that defensible, and these two fields are how a boot
     * says which way the gate went -- including on the boot where it refused,
     * which would otherwise be indistinguishable from "the quirk ran and
     * changed nothing".
     */
    /* enum apple_bcm_wifi_sizing_quirk_precondition. 0 = every precondition
     * held and the quirk was issued. */
    uint32_t sizing_quirk_precondition;
    /* PCI config 0x04 (Command/Status) read IMMEDIATELY before the first
     * quirk access, not at plan time. Memory Space Enable is bit 1 of the low
     * half; an all-ones value means the function has left the bus. */
    uint32_t sizing_quirk_command_status;

    /*
     * ---- Appended in version 20 (2026-08-05). ----
     *
     * BRCMF_C_GET_VERSION's reply, as the INTEGER it actually is: the D11
     * chanspec io type (cfg80211.c:8587-8593). 1 = D11N, anything else =
     * D11AC, 0 = never read. It decides how every chanspec this device
     * reports must be decoded, and until 0.32.0.0 this driver logged the
     * bytes as a string and discarded the value.
     */
    uint32_t firmware_io_type;
    uint32_t reserved16;

    /*
     * ---- Appended in version 21 (2026-08-05). ----
     *
     * THE SIZING QUIRK'S STAGED OPT-IN AND ITS CRASH BREADCRUMB.
     *
     * REPORTED (by the operator, 2026-08-05; this project holds no trace that
     * attributes it): the quirk was turned off because it had caused a fault
     * at driver load time. The host archive DOES contain a matching fault --
     * 13 synchronous external aborts, all AppleBcmWifi.sys RVA 0x11084, all
     * FAR 0x5c20f0000 (BAR0 + 0, the dynamic window's page offset 0), all one
     * image (0x7e000), 2026-08-03 20:50 to 2026-08-04 22:03 -- but nothing on
     * the host records which knob was armed at the time, so the attribution
     * to this quirk is REPORTED, not measured.
     *
     * That fault is NOT at the quirk's own addresses (BAR0+0x2120/0x2124, the
     * fixed aperture); it is at the windowed page, which is the first MMIO
     * HwIdentify issues. That is the "damage lands one start LATE" shape the
     * 0.20/0.21 history already describes.
     *
     * sizing_quirk_level  which stage was permitted this start (0 off,
     *                     1 probe-only, 2 full write-back).
     * sizing_quirk_step   how far THIS start got. Written to the registry
     *                     BEFORE each access, so a start that dies mid-quirk
     *                     still says which access killed it.
     * sizing_quirk_prior_step  the same value recovered from the registry at
     *                     the NEXT start. This is the field that names the
     *                     killing access after a bugcheck, because a
     *                     bugcheck loses everything that was only in memory.
     */
    uint32_t sizing_quirk_level;
    uint32_t sizing_quirk_step;
    uint32_t sizing_quirk_prior_step;
    uint32_t reserved17;

    /* ---- Appended in version 22 (2026-08-05). ----
     * The firmware boot interrupt is sampled around the CA7 release. Newer
     * Broadcom firmware may clear MAILBOXINT before an MSI ISR reads it, so
     * the delivery edge itself is the proof; a zero mailbox word is not a
     * spurious interrupt in message-signaled mode. */
    uint32_t firmware_boot_interrupts_before;
    uint32_t firmware_boot_interrupts_after;
    uint32_t firmware_boot_interrupt_observed;
    uint32_t reserved18;

    /* ---- Appended in version 23 (2026-08-05). ----
     * Exact receipt for brcmf_pcie_attach()'s mandatory native TCM sizing
     * transaction. The write is a write-back of the value just read; no BAR
     * geometry constant is invented. windowed_core says config 0x80 selected
     * PCIe2 before the indirect access, which is a required part of the
     * hardware transaction: the fixed +0x2000 alias returns the same register
     * value but was measured not to trigger the sizing side effect. */
    uint32_t tcm_native_size_value;
    uint32_t tcm_native_size_applied;
    uint32_t tcm_native_size_windowed_core;
    uint32_t reserved19;

    /* ---- Appended in version 24 (2026-08-05). ----
     * Persist the KMDF D0 boundary that separates resource preparation from
     * interrupt connection. A machine that dies on the first post-connect TCM
     * read can now prove whether the upstream attach reset ran after the real
     * power transition, what it returned, and which state it entered from. */
    uint32_t d0_entry_count;
    int32_t d0_attach_status;
    uint32_t d0_previous_state;
    uint32_t d0_attach_complete;

    /* ---- Appended in version 25 (2026-08-05). ----
     * A wrapper's architectural up bits are not sufficient proof that the
     * direct BAR2 TCM decoder survived the D0 transition. Record the explicit
     * non-asserting FGC/CLK re-arm that establishes the decoder before the
     * first BAR2 write, including the exact wrapper state on both sides and
     * its terminal status. */
    uint32_t d0_sys_mem_reinit_entered;
    int32_t d0_sys_mem_reinit_status;
    uint32_t d0_sys_mem_ioctl_before;
    uint32_t d0_sys_mem_reset_ctl_before;
    uint32_t d0_sys_mem_ioctl_after;
    uint32_t d0_sys_mem_reset_ctl_after;

    /* ---- Appended in version 26 (2026-08-06). ----
     *
     * THE POWER/CLOCK DOMAIN, WHICH NOTHING IN THIS PROJECT HAS EVER READ.
     *
     * "Wrapper reads up, decode dead" is the signature of a gated power
     * domain: the AI wrapper registers answer from the always-on backplane
     * while the SRAM array and the PCIe2 core's BAR2 claim logic sit behind a
     * gate. m1n1's tracer -- written by watching macOS drive THIS silicon --
     * names the fields at PCIe2 + 0x1e0/0x1e8
     * (m1n1/proxyclient/hv/trace_wlan.py:244-276): CLK_CTL carries
     * FORCEALP/FORCEHT/HAVEHT/BP_ON_HT, PWR_CTL carries PWRON_DMN0-4 and
     * ST_DMN0-4, and config 0xA8 is the CLK_CTL_ST shadow. brcmfmac touches
     * none of them, so this driver inherited a model with no power management
     * in it at all.
     *
     * Four samples, because the question is a DIFFERENCE, not a value:
     *   _prepare      end of PrepareHardware, before any power transition
     *   _d0_pre       EvtDeviceD0Entry, before the native attach reset
     *   _d0_post      EvtDeviceD0Entry, after the reset + sys_mem re-arm
     *   _predownload  immediately before the first BAR2 TCM transaction
     * If ST_DMN0-4 or HAVEHT differ between a live m1n1 read and the
     * _predownload sample,
     * the mechanism is found and the fix is a domain request rather than
     * more reset choreography. If all four are identical to the m1n1 live
     * state, the domain theory is dead and this block says so once and for
     * all.
     *
     * The *_valid words are route receipts, not booleans: see
     * APPLE_BCM_WIFI_POWER_DOMAIN_* below. A refusal must never be
     * indistinguishable from a register that genuinely reads zero.
     */
    uint32_t clk_ctl_prepare;
    uint32_t pwr_ctl_prepare;
    uint32_t cfg_clk_ctl_st_prepare;
    uint32_t power_domain_prepare_valid;

    uint32_t clk_ctl_d0_pre;
    uint32_t pwr_ctl_d0_pre;
    uint32_t cfg_clk_ctl_st_d0_pre;
    uint32_t power_domain_d0_pre_valid;

    uint32_t clk_ctl_d0_post;
    uint32_t pwr_ctl_d0_post;
    uint32_t cfg_clk_ctl_st_d0_post;
    uint32_t power_domain_d0_post_valid;

    uint32_t clk_ctl_predownload;
    uint32_t pwr_ctl_predownload;
    uint32_t cfg_clk_ctl_st_predownload;
    uint32_t power_domain_predownload_valid;

    /*
     * THE PUBLISH THAT CLOSES THE BLIND WINDOW.
     *
     * MEASURED 2026-08-06: the 0.38 record recovered from the guest stopped
     * at stage 9 with tcm_gate NOT_REACHED -- and that was NOT proof the
     * download never ran. Between AppleBcmWifiHwRecordTcmPlan() (which stamps
     * tcm_gate in memory) and the first TCM read there is no publish at all,
     * so a machine that dies inside the copy leaves behind the record
     * EvtDeviceD0Entry flushed, and "died mid-download" is indistinguishable
     * from "never reached the download". This word is stamped and FLUSH
     * published immediately before the first BAR2 transaction, so that
     * ambiguity cannot recur.
     */
    uint32_t download_reached;
#define APPLE_BCM_WIFI_DOWNLOAD_NOT_REACHED 0u
/* The TCM route was evaluated and the direct-BAR2 attempt was REFUSED. The
 * machine survives this; the record below it is complete and readable. */
#define APPLE_BCM_WIFI_DOWNLOAD_REFUSED_UNARMED 1u
/* Armed. The next instruction after the flush is the first BAR2 transaction.
 * A record that stops here means the aperture killed the guest. */
#define APPLE_BCM_WIFI_DOWNLOAD_ARMED 2u
    uint32_t reserved20;
    uint32_t reserved21;
    uint32_t reserved22;

    /* ---- Appended in version 27 (2026-08-06). ----
     * Receipts for the UNCONDITIONAL sys_mem reset->up edge.
     *
     * MEASURED in m1n1 before any driver ran: this core is found HELD IN
     * RESET and the reset->up transition is what arms the BAR2 decoder.
     * Windows inherits it already OUT of reset, so 0.39's "deassert only a
     * reset that was already present" guard skipped the RESET_CTL write
     * entirely, performed no transition, and reported success. These two
     * words are how a future reader tells "the edge happened" apart from
     * "the driver wrote IOCTL twice and called it an edge".
     *
     * d0_sys_mem_reset_asserted is the RAW RESET_CTL read back between the
     * assert and the deassert, not a boolean: a dropped assert must not be
     * able to look like a completed edge.
     */
    uint32_t d0_sys_mem_reset_asserted;
    uint32_t d0_sys_mem_edge_performed;
    uint32_t reserved23;
    uint32_t reserved24;

    /* ---- Appended in version 28 (2026-08-06). ----
     * The SECOND sys_mem edge, run at the last instruction before the
     * firmware copy so that nothing at all sits between the transition and
     * the first BAR2 access.
     *
     * Kept separate from the d0_sys_mem_* block on purpose: both edges are
     * interesting, and a single set of fields would have let the second
     * silently overwrite the first -- which is exactly the ambiguity that
     * made 0.39's "successful" no-op re-arm readable as a real edge.
     */
    uint32_t tcm_reedge_entered;
    int32_t tcm_reedge_status;
    uint32_t tcm_reedge_reset_asserted;
    uint32_t tcm_reedge_performed;

    /* ---- Appended in version 29 (2026-08-06). ----
     *
     * THE BISECTION. Read BAR2 + RamBase at three points and record which
     * reads were ATTEMPTED and which RETURNED.
     *
     * Every one of these reads is the instruction that has taken this machine
     * down eleven times. That is the point. `tcm_probe_attempted` is stamped
     * and FLUSHED *before* each read is issued, and `tcm_probe_succeeded`
     * only after it returns -- so a boot that dies inside a probe leaves a
     * record saying exactly which probe it died in. Attempted-but-not-
     * succeeded is the measurement.
     *
     * The reads are on a path that was going to die at the copy anyway, so
     * they cost nothing and convert "it still faults" into "it faults between
     * point N and point N+1". Skipped entirely when TcmDirectArmed is 0, so a
     * stability boot stays stable.
     */
    uint32_t tcm_probe_attempted;
    uint32_t tcm_probe_succeeded;
    uint32_t tcm_probe_value_d0;
    uint32_t tcm_probe_value_download;
    uint32_t tcm_probe_value_reedge;
    uint32_t reserved25;
    uint32_t reserved26;
    uint32_t reserved27;

    /* ---- Appended in version 30 (2026-08-06). ----
     *
     * THE CA7 WRAPPER, ACTUALLY READ THIS TIME.
     *
     * firmware_arm_ioctl_post / firmware_arm_reset_ctl_post have been
     * HARDCODED to 0xffffffff since 0.20.0.0 -- a "not attempted" sentinel,
     * because reading the ARM wrapper through the dynamic BAR0 window
     * bugchecked that version (ESR 0x92000010, FAR 0x5c20f0408). Anyone
     * reading the record saw all-ones and reasonably concluded the core was
     * unreachable. It was never read.
     *
     * MEASURED 2026-08-06 in m1n1: the CA7 wrapper at 0x18120000 answers
     * from COLD -- IOCTL 0x00000000, RESET_CTL 0x00000001, i.e. present and
     * held in reset. It is also INDEPENDENT of sys_mem: the sys_mem edge
     * that opens BAR2 leaves CA7 at RESET_CTL 1, so "the edge fixes it",
     * true for everything else this week, is false here. And writing
     * IOCTL=0x1 then RESET_CTL=0 releases it cleanly, first try.
     *
     * So the reads are safe and the sentinel is retired. Expect:
     *   before the release   IOCTL 0x00000000  RESET_CTL 0x00000001
     *   after  the release   IOCTL 0x00000001  RESET_CTL 0x00000000
     * Anything else names the problem on the spot: a release that did not
     * land, versus a core that runs and still publishes nothing.
     *
     * arm_state_valid is a receipt, not a boolean -- see
     * APPLE_BCM_WIFI_ARM_STATE_* below. A read that was refused must never
     * be indistinguishable from a register that genuinely reads zero.
     */
    uint32_t arm_ioctl_before;
    uint32_t arm_reset_ctl_before;
    uint32_t arm_ioctl_after;
    uint32_t arm_reset_ctl_after;
    uint32_t arm_state_valid;
    uint32_t arm_wrapper_address;
    uint32_t reserved28;
    uint32_t reserved29;

    /* ---- Appended in version 31 (2026-08-06). ----
     *
     * COLD OR WARM. The single most load-bearing distinction on this part,
     * and until now the record could not express it.
     *
     * MEASURED 2026-08-06: 0.44 survived a live `pnputil /add-driver
     * /install` and wrote the whole 2.27 MB image, then faulted at
     * BAR2 + 0x200000 on the next COLD boot. Same binary, same machine,
     * within the hour. "Direct BAR2 works" is therefore true warm and false
     * cold -- and every record before this one had to have that fact
     * supplied by whoever ran it, from memory, after the fact.
     *
     * KeQueryInterruptTime() is 100 ns units since boot and needs no
     * hardware. A start a few seconds after boot is the cold path; one
     * minutes or hours in is an install or a devnode restart on a system
     * that has been running. That is not a perfect classifier and it is not
     * meant to be -- it is a receipt, so the next reader can tell the two
     * apart without being told.
     */
    uint64_t start_uptime_100ns;
    uint32_t reserved30;
    uint32_t reserved31;

    /* ---- Appended in version 32 (2026-08-06). ----
     *
     * HOW FAR THE DOWNLOAD GOT. Stamped and FLUSHED at each step, so the
     * record can name the last one completed.
     *
     * MEASURED 2026-08-06, 0.48 gen 57: the backplane route carried the whole
     * image -- 555 window moves, 2270871 bytes, both exactly as predicted --
     * and the record still could not say what happened next, because the last
     * publish inside AppleBcmWifiHwDownloadFirmware() sits 316 lines before
     * its end. The read-back, the shared-word zero, the NVRAM placement, the
     * signed trailer and the CA7 release all ran, or did not, invisibly.
     *
     * firmware_image_readback_ok = 0 in that record is therefore NOT evidence
     * the read-back failed: it is the value at a flush that happened before
     * the read-back was attempted. Exactly the trap tcm_first_write_performed
     * set, one stage further down.
     *
     * The deduction that IS available: AppleBcmWifiSetStage(FIRMWARE_
     * DOWNLOADED) runs the instant DownloadFirmware returns, and it
     * publishes. stage stayed 9. So the function never returned -- the guest
     * died inside it, after the pre-read-back flush.
     */
    uint32_t download_step;
    uint32_t reserved32;
    uint32_t reserved33;
    uint32_t reserved34;

    /* ---- Appended in version 33 (2026-08-06). ----
     *
     * IS THE CORE EXECUTING AT ALL?
     *
     * MEASURED 2026-08-06, 0.49 gen 66, FwUpTimeoutMs 60000: the image is
     * written over the backplane route and READ BACK VERIFIED in SRAM, the
     * signed trailer is placed, the CA7 is released -- arm_ioctl 0x21 -> 0x01,
     * CPUHALT cleared on a core already out of reset, all four reads
     * window-verified (arm_state_valid 0xF) -- the driver waits a full minute,
     * and the top-of-RAM word at RamBase+RamSize-4 never moves. The guest
     * stays up throughout. Every host-side responsibility now checks out.
     *
     * That leaves one question the record cannot currently answer: is the
     * core running and writing somewhere we are not looking, or is it not
     * running at all? Those need completely different fixes -- a wrong entry
     * point or load base versus a signed-boot rejection -- and guessing
     * between them costs a cut each.
     *
     * So sample four words BEFORE the release and again AFTER the wait times
     * out, and record which changed:
     *
     *   [0] RamBase                    the first word of the image / entry
     *   [1] RamBase + RamSize - 4      the shared-info word the poll watches
     *   [2] firmware_vstatus_address   the signed bootloader's verdict area
     *   [3] firmware_trailer_address   the rTLV trailer itself
     *
     * ANY bit set in post_release_changed means the core executed. None set,
     * with the image verified beneath it, means it never started -- and then
     * the signed trailer's acceptance is the thing to chase, not the entry
     * point. Both reads go through the selected backend, so on the backplane
     * route this costs no BAR2 transaction and cannot abort.
     */
    uint32_t post_release_offsets[4];
    uint32_t post_release_before[4];
    uint32_t post_release_after[4];
    uint32_t post_release_changed;
    uint32_t post_release_sampled;
};

#define APPLE_BCM_WIFI_POST_RELEASE_SAMPLES 4u
#define APPLE_BCM_WIFI_POST_RELEASE_BEFORE_TAKEN 0x1u
#define APPLE_BCM_WIFI_POST_RELEASE_AFTER_TAKEN 0x2u
/* The signed bootloader's verdict area was actually READ. Without this,
 * firmware_vstatus reading all zeros is ambiguous between "the bootloader
 * wrote nothing" and "the liveness gate skipped the read" -- and MEASURED
 * 2026-08-06, gen 67, it was the second. No ABI bump: this is a new bit in an
 * existing word, which is exactly what the reserved bits are for. */
#define APPLE_BCM_WIFI_POST_RELEASE_VSTATUS_READ 0x4u

/* Ordered: each is stamped and flushed only once its step has COMPLETED, so
 * the record names the last thing that finished, and the failure is in
 * whatever comes next. */
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_NONE 0u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_IMAGE_COPIED 1u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_READBACK_VERIFIED 2u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_SHARED_WORD_ZEROED 3u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_TRAILER_BUILT 4u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_CA7_RELEASE_ISSUED 5u
#define APPLE_BCM_WIFI_DOWNLOAD_STEP_WAIT_ENTERED 6u

#define APPLE_BCM_WIFI_ARM_STATE_BEFORE_READ 0x0001u
#define APPLE_BCM_WIFI_ARM_STATE_AFTER_READ 0x0002u
/* The dynamic window genuinely moved: the windowed page no longer reads the
 * same word as the FIXED PCIe2 alias at BAR0+0x2000. Without this the other
 * words could be the PCIe2 core wearing the ARM core's name. */
#define APPLE_BCM_WIFI_ARM_STATE_BEFORE_WINDOWED 0x0004u
#define APPLE_BCM_WIFI_ARM_STATE_AFTER_WINDOWED 0x0008u
#define APPLE_BCM_WIFI_ARM_STATE_SKIPPED_NO_EDGE 0x8000u

/* Which point in bring-up a BAR2 + RamBase liveness read was taken at. */
#define APPLE_BCM_WIFI_TCM_PROBE_AFTER_D0_EDGE 0x1u
#define APPLE_BCM_WIFI_TCM_PROBE_DOWNLOAD_ENTRY 0x2u
#define APPLE_BCM_WIFI_TCM_PROBE_AFTER_REEDGE 0x4u

/*
 * Route receipts for the power-domain samples. Zero is "the sample never
 * ran", which is why it is not spelled as a flag.
 */
#define APPLE_BCM_WIFI_POWER_DOMAIN_NOT_SAMPLED 0u
#define APPLE_BCM_WIFI_POWER_DOMAIN_CLK_CTL_OK 0x0001u
#define APPLE_BCM_WIFI_POWER_DOMAIN_PWR_CTL_OK 0x0002u
#define APPLE_BCM_WIFI_POWER_DOMAIN_CFG_OK 0x0004u
#define APPLE_BCM_WIFI_POWER_DOMAIN_ROUTE_FIXED 0x0100u
#define APPLE_BCM_WIFI_POWER_DOMAIN_ROUTE_WINDOWED 0x0200u
#define APPLE_BCM_WIFI_POWER_DOMAIN_NO_PCIE2 0x8000u

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct apple_bcm_wifi_start_telemetry_v1) == 1416u,
               "ABWT ABI size changed without a version bump");
/* Version 33 must APPEND at 1360, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        post_release_offsets) == 1360u,
               "version 33 must APPEND at 1360, never insert");
/* Version 32 must APPEND at 1344, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        download_step) == 1344u,
               "version 32 must APPEND at 1344, never insert");
/* Version 31 must APPEND at 1328, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        start_uptime_100ns) == 1328u,
               "version 31 must APPEND at 1328, never insert");
/* Version 30 must APPEND at 1296, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        arm_ioctl_before) == 1296u,
               "version 30 must APPEND at 1296, never insert");
/* Version 29 must APPEND at 1264, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_probe_attempted) == 1264u,
               "version 29 must APPEND at 1264, never insert");
/* Version 28 must APPEND at 1248, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_reedge_entered) == 1248u,
               "version 28 must APPEND at 1248, never insert");
/* Version 27 must APPEND at 1232, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d0_sys_mem_reset_asserted) == 1232u,
               "version 27 must APPEND at 1232, never insert");
/* Version 26 must APPEND at 1152, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        clk_ctl_prepare) == 1152u,
               "version 26 must APPEND at 1152, never insert");
/* Version 25 must APPEND at 1128, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d0_sys_mem_reinit_entered) == 1128u,
               "version 25 must APPEND at 1128, never insert");
/* Version 24 must APPEND at 1112, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        d0_entry_count) == 1112u,
               "version 24 must APPEND at 1112, never insert");
/* Version 23 must APPEND at 1096, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_native_size_value) == 1096u,
               "version 23 must APPEND at 1096, never insert");
/* Version 22 must APPEND at 1080, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_boot_interrupts_before) == 1080u,
               "version 22 must APPEND at 1080, never insert");
/* Version 21 must APPEND at 1064, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        sizing_quirk_level) == 1064u,
               "version 21 must APPEND at 1064, never insert");
/* Version 20 must APPEND at 1056, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_io_type) == 1056u,
               "version 20 must APPEND at 1056, never insert");
/* Version 19 must APPEND at 1048, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        sizing_quirk_precondition) == 1048u,
               "version 19 must APPEND at 1048, never insert");
/* Version 18 must APPEND at 912, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        erom_region_count) == 912u,
               "version 18 must APPEND at 912, never insert");
/* The raw sys_mem descriptor pairs are read by offset by the diag decoder,
 * and a two-dimensional array is the one construct a compiler could pad in
 * front of. Pin it. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        erom_sysmem_regions) == 956u,
               "the raw sys_mem descriptor block moved");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_backplane_sweep_pages) == 1020u,
               "the pre-write sweep block moved");
/* Version 17 must APPEND at 736, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        bar_config_indirect) == 736u,
               "version 17 must APPEND at 736, never insert");
/* The two eight-word blocks are read by offset by the diag decoder, and an
 * array is the one construct a compiler could pad in front of. Pin both. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        bar_config_ext) == 768u,
               "the extended-config copy of the BAR-config block moved");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_backend) == 844u,
               "the backplane-route block moved; the decoder reads it by "
               "offset");
/* Version 16 must APPEND at 704, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        teardown_stage) == 704u,
               "version 16 must APPEND at 704, never insert");
/* Version 15 must APPEND at 664, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_cfg_bar0_window1) == 664u,
               "version 15 must APPEND at 664, never insert");
/* Version 14 must APPEND at 600, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_granted_length) == 600u,
               "version 14 must APPEND at 600, never insert");
/* The one 64-bit field outside the header block. Pinned because a compiler
 * that inserted padding in front of it would silently move every field after
 * it, and the decoder reads them all by offset. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        tcm_first_write_address) == 624u,
               "tcm_first_write_address must sit at 624 with no padding in "
               "front of it");
/* Version 12 must APPEND at 576, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_sizing_quirk_enabled) == 576u,
               "version 12 must APPEND at 576, never insert");
/* Version 11 must APPEND at 568, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_bar2_config_before) == 568u,
               "version 11 must APPEND at 568, never insert");
/* Version 10 must APPEND at 560, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_aperture_probe_status) == 560u,
               "version 10 must APPEND at 560, never insert");
/* Version 9 must APPEND at 528, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_cfg_bar0_window2) == 528u,
               "version 9 must APPEND at 528, never insert");
/* Version 8 must APPEND at 496, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_bar2_window_before) == 496u,
               "version 8 must APPEND at 496, never insert");
/* Version 7 must APPEND at 480, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_mailbox_probe) == 480u,
               "version 7 must APPEND at 480, never insert");
/* Version 6 must APPEND at 440, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_liveness) == 440u,
               "version 6 must APPEND at 440, never insert");
/* Version 4 must APPEND at 256, never insert -- the same property v3 pins
 * at 184. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        sys_mem_core_revision) == 256u,
               "version 4 must APPEND at 256, never insert");
/* Version 5 must APPEND at 296, never insert. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_boot_path) == 296u,
               "version 5 must APPEND at 296, never insert");
/* The signed-boot verdict is read by offset by
 * the telemetry layout contract, so pin it the same way the sys_mem
 * block is pinned. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        firmware_vstatus) == 376u,
               "the verification-status block moved; the decoder reads it by "
               "offset");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        backplane_detail) == 164u,
               "backplane_detail must occupy version 1's reserved0 slot");
/* The append-only property, stated as an offset the compiler checks: version
 * 3's first field must start where version 2's record ended. */
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        ram_size_derived) == 184u,
               "version 3 must APPEND at 184, never insert");
_Static_assert(offsetof(struct apple_bcm_wifi_start_telemetry_v1,
                        sys_mem_coreinfo) == 216u,
               "the sys_mem block moved; the decoder reads it by offset");
#endif

#endif
