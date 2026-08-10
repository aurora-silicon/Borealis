/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SDHC_CORE_H
#define NTASI_APPLE_SDHC_CORE_H

/*
 * Raw-interrupt-descriptor rewrite policy, host-testable seam.
 *
 * WHY THIS EXISTS
 * ---------------
 * On J414s the GL9755 SD host controller (PCI\VEN_17A0&DEV_9755, class
 * 08/05/01, bus 2 behind root port 00:01.0) binds inbox `sdbus.sys` through
 * the compatible ID PCI\CC_080501 and then refuses to start:
 *
 *     PCI\VEN_17A0&DEV_9755&SUBSYS_975517A0&REV_01\4&25e88142&0&0008
 *         service=sdbus problem=10 status=0xc0000001
 *
 * i.e. CM_PROB_FAILED_START / STATUS_UNSUCCESSFUL: PnP granted resources and
 * IRP_MN_START_DEVICE was refused by sdbus.sys itself.  Disassembly of the
 * shipped ARM64 sdbus.sys 10.0.26100.7920 (extracted from this repo's own
 * build/apple-dart-target-winpe-a89498c/boot.wim; image base 0x140000000)
 * pins the exact gate.  Its IRP_MN_START_DEVICE worker at 0x1400402e0 copies
 *
 *   - the first CmResourceTypeInterrupt descriptor of the RAW list to
 *     devext+0x2c8, and
 *   - the first CmResourceTypeInterrupt descriptor of the TRANSLATED list to
 *     devext+0x2dc
 *
 * (the two copies are adjacent, and 0x2dc - 0x2c8 == 20 == sizeof
 * CM_PARTIAL_RESOURCE_DESCRIPTOR).  The mapping is proved by the
 * IoConnectInterruptEx(CONNECT_FULLY_SPECIFIED) at 0x140040ba8, which takes
 * Irql from +0x2e0, Vector from +0x2e4 and Affinity from +0x2e8 -- exactly
 * u.Interrupt.Level/Vector/Affinity of the TRANSLATED copy at +0x2dc.
 *
 * The worker then gates on `ldrh w8, [x19, #0x2cc]` at 0x140040ae4 -- the
 * first USHORT of the RAW descriptor's `u` union -- and returns
 * STATUS_UNSUCCESSFUL when it is zero.  In wdm.h that field is
 *
 *     u.Interrupt.Level              for a LINE-based resource (a GSIV,
 *                                    always non-zero), but
 *     u.MessageInterrupt.Raw.Group   for a MESSAGE-signalled one,
 *
 * and Raw.Group is the processor GROUP index, which is 0 on every
 * single-group machine.  sdbus.sys never tests CM_RESOURCE_INTERRUPT_MESSAGE
 * anywhere, and inbox sdbus.inf sets no MSISupported, so this gate has
 * plausibly never executed with MSI on any machine Microsoft ships.  On
 * J414s, where MSI is the only arbitrable interrupt (Apple's apcie INTx line
 * is masked by m1n1 at PORT_INTMSK and no _PRT can unmask it -- see
 * drivers/AppleSdhc/README.md section 4), it fails closed.
 *
 * sdbus bails BEFORE it maps BAR[0], so SDHCI capabilities, host version and
 * base clock are all irrelevant to this failure.
 *
 * WHAT THIS CORE DECIDES
 * ----------------------
 * Given the RAW CM_RESOURCE_LIST that PnP hands IRP_MN_START_DEVICE, find the
 * descriptor sdbus.sys will latch -- the FIRST CmResourceTypeInterrupt in
 * document order -- and decide whether the single USHORT at its union offset
 * may be temporarily rewritten to a non-zero sentinel.  It is rewritten ONLY
 * when the descriptor is
 *
 *   Type  == CmResourceTypeInterrupt, and
 *   Flags &  CM_RESOURCE_INTERRUPT_MESSAGE, and
 *   the USHORT is currently zero.
 *
 * A line-based descriptor is never touched (its non-zero GSIV lives in that
 * same USHORT and clobbering it would break a working interrupt), the
 * TRANSLATED list is never touched at all (everything sdbus actually connects
 * with comes from there), and anything whose shape is not exactly the above
 * is forwarded untouched.
 *
 * No WDK dependency: the driver supplies the buffer, the core supplies the
 * arithmetic and the policy.  The offsets below mirror wdm.h and are pinned
 * against the real headers by C_ASSERTs in AppleSdhc.h, so a header change
 * fails the build instead of silently rewriting the wrong two bytes.  (This
 * project has been burned by trusted-but-wrong RE'd offsets before; see
 * the source-level contract "verify struct offsets, not headers".)
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * wdm.h layout, ARM64 (identical on x64).  CM_PARTIAL_RESOURCE_DESCRIPTOR is
 * declared inside pshpack4.h/poppack.h, so it is 4-byte packed and 20 bytes
 * wide (4 header bytes + a 16-byte union whose widest arm is
 * ULONG Level, ULONG Vector, KAFFINITY Affinity).  The three enclosing
 * structures are 4-aligned as a consequence and carry no padding.
 */
#define NTASI_SDHC_RESOURCE_LIST_COUNT_OFFSET 0u
#define NTASI_SDHC_RESOURCE_LIST_FIRST_FULL_OFFSET 4u
#define NTASI_SDHC_FULL_PARTIAL_LIST_OFFSET 8u
#define NTASI_SDHC_PARTIAL_LIST_COUNT_OFFSET 4u
#define NTASI_SDHC_PARTIAL_LIST_FIRST_OFFSET 8u
#define NTASI_SDHC_PARTIAL_DESCRIPTOR_SIZE 20u
#define NTASI_SDHC_DESCRIPTOR_TYPE_OFFSET 0u
#define NTASI_SDHC_DESCRIPTOR_FLAGS_OFFSET 2u
#define NTASI_SDHC_DESCRIPTOR_UNION_OFFSET 4u
/*
 * The second USHORT of the union.  `u.Interrupt.Group` /
 * `u.MessageInterrupt.Translated.Group` when NT_PROCESSOR_GROUPS is defined,
 * and the high half of the ULONG `Level` when it is not.  Either way it must
 * read zero on this single-group machine, and that is the only thing the
 * affinity policy below asks of it.
 */
#define NTASI_SDHC_DESCRIPTOR_GROUP_OFFSET 6u
/*
 * KAFFINITY Affinity, at union offset 8 under BOTH spellings of the union:
 *   NT_PROCESSOR_GROUPS   USHORT Level; USHORT Group; ULONG Vector; -> 8
 *   otherwise             ULONG  Level;               ULONG Vector; -> 8
 * and identically for MessageInterrupt.Translated.  8 bytes wide on ARM64.
 */
#define NTASI_SDHC_DESCRIPTOR_AFFINITY_OFFSET 12u
#define NTASI_SDHC_DESCRIPTOR_AFFINITY_SIZE 8u

/* wdm.h: CmResourceTypeInterrupt, CM_RESOURCE_INTERRUPT_MESSAGE. */
#define NTASI_SDHC_RESOURCE_TYPE_INTERRUPT 2u
#define NTASI_SDHC_INTERRUPT_MESSAGE 0x0002u

/*
 * wdm.h: CmResourceTypeMemory, and the two fields of its arm of the same
 * union.  PHYSICAL_ADDRESS is a LARGE_INTEGER, so Start occupies union+0..7
 * and the ULONG Length follows at union+8 -- the same eight-byte boundary the
 * interrupt arm puts KAFFINITY on, which is why the two constants agree.
 *
 * This exists only so the filter can publish WHERE the SDHCI aperture is and
 * sample it after sdbus has finished with the START IRP.  Nothing here is ever
 * written; the memory descriptor is read-only evidence.
 */
#define NTASI_SDHC_RESOURCE_TYPE_MEMORY 3u
#define NTASI_SDHC_DESCRIPTOR_MEMORY_START_OFFSET 4u
#define NTASI_SDHC_DESCRIPTOR_MEMORY_LENGTH_OFFSET 12u

/*
 * A CM_RESOURCE_LIST is self-describing -- the WDM contract is that every
 * driver walks it with no separate length, because the PnP arbiter built it.
 * These caps exist so a corrupt Count can never turn the walk into an
 * unbounded read; they are far above anything a single PCI function can be
 * granted (the GL9755's whole requirement list is one BAR plus one message).
 */
#define NTASI_SDHC_MAX_FULL_DESCRIPTORS 32u
#define NTASI_SDHC_MAX_PARTIAL_DESCRIPTORS 256u
#define NTASI_SDHC_MAX_RESOURCE_LIST_BYTES 65536u

/*
 * The value written into u.MessageInterrupt.Raw.Group for the duration of
 * sdbus.sys' START processing.
 *
 * Any non-zero value satisfies the gate; sdbus reads the field exactly once
 * (0x140040adc) and only compares it against zero, so the value itself is
 * never consumed.  There is no truthful non-zero choice -- on a single-group
 * machine the honest answer is group 0 -- which is precisely why the filter
 * restores the original on the way back out rather than leaving the lie
 * behind in the devnode's live resource list.
 */
#define NTASI_SDHC_GROUP_SENTINEL 1u

/*
 * Explicit values: these are published as REG_DWORD telemetry on the
 * devnode's driver key, so an operator reading a captured hive can tell
 * exactly which branch ran.  Never renumber.
 */
enum ntasi_sdhc_decision {
    /* No list at all: Parameters.StartDevice.AllocatedResources was NULL. */
    NTASI_SDHC_DECISION_ABSENT = 0,
    /* A well-formed list that grants no partial descriptors. */
    NTASI_SDHC_DECISION_EMPTY = 1,
    /* Self-description ran past the caller's cap: refuse, do not guess. */
    NTASI_SDHC_DECISION_MALFORMED = 2,
    /* Descriptors exist, none of them CmResourceTypeInterrupt. */
    NTASI_SDHC_DECISION_NO_INTERRUPT = 3,
    /* Line-based interrupt: that USHORT is a live GSIV.  Never touch it. */
    NTASI_SDHC_DECISION_LINE_BASED = 4,
    /* Message-signalled, but Raw.Group is already non-zero: nothing to do. */
    NTASI_SDHC_DECISION_GROUP_ALREADY_SET = 5,
    /* Message-signalled with Raw.Group == 0: the sdbus.sys failure shape. */
    NTASI_SDHC_DECISION_REWRITE = 6,
};

enum ntasi_sdhc_result {
    NTASI_SDHC_OK = 0,
    NTASI_SDHC_ERR_ARGUMENT = -1,
    NTASI_SDHC_ERR_REFUSED = -2,
};

/*
 * Everything the driver needs to apply, and later undo, one rewrite.  Offsets
 * are byte offsets from the start of the CM_RESOURCE_LIST, so the plan stays
 * valid across the START IRP without holding a second pointer.
 */
struct ntasi_sdhc_rewrite_plan {
    enum ntasi_sdhc_decision decision;
    /* Offset of the descriptor sdbus.sys will latch, or 0 if none. */
    size_t descriptor_offset;
    /* Offset of the USHORT at 0x2cc in sdbus.sys' copy, or 0 if none. */
    size_t group_offset;
    /* Descriptor Flags as planned, re-checked before any write. */
    uint16_t flags;
    /* The value found there when the plan was made. */
    uint16_t original_group;
};

/*
 * Locate the descriptor sdbus.sys latches and classify it.  `limit` bounds
 * every read; pass the exact buffer size in tests, and
 * NTASI_SDHC_MAX_RESOURCE_LIST_BYTES from the driver.  `plan` is always fully
 * initialised, including on the failure paths.  Returns plan->decision.
 */
enum ntasi_sdhc_decision ntasi_sdhc_plan_group_rewrite(
    const uint8_t *list, size_t limit, struct ntasi_sdhc_rewrite_plan *plan);

/*
 * Write `sentinel` into the planned USHORT.  Refuses (writing nothing) unless
 * the plan says REWRITE, the sentinel is non-zero, and the buffer STILL has
 * the exact shape that was planned -- same type, same flags, same value.
 * That re-check is what makes it safe to plan and apply as two steps.
 */
int ntasi_sdhc_apply_group_rewrite(uint8_t *list, size_t limit,
                                   const struct ntasi_sdhc_rewrite_plan *plan,
                                   uint16_t sentinel);

/*
 * Put the original value back.  Refuses (writing nothing) unless the field
 * still holds exactly `sentinel`, so a rewrite by anyone else in the window
 * is preserved rather than clobbered.
 */
int ntasi_sdhc_revert_group_rewrite(
    uint8_t *list, size_t limit, const struct ntasi_sdhc_rewrite_plan *plan,
    uint16_t sentinel);

/* True only for the one decision that authorises a write. */
bool ntasi_sdhc_decision_rewrites(enum ntasi_sdhc_decision decision);

/* ==========================================================================
 * TRANSLATED interrupt affinity: the 0xA0 INTERNAL_POWER_ERROR
 *
 * WHAT HAPPENED
 * -------------
 * With only the raw-Group rewrite above, sdbus.sys cleared its gate, ran on to
 * `IoConnectInterruptEx(CONNECT_FULLY_SPECIFIED)` at 0x140040ba8 -- and the
 * machine bugchecked, twice, with identical parameters:
 *
 *     INTERNAL_POWER_ERROR (0xA0)
 *     Arg1 0x0000000000004001   Arg2 0x0000000000000102
 *     Arg3 <pointer, differs per boot>
 *     Arg4 0x00000000c00000bb   STATUS_NOT_SUPPORTED
 *
 * That is not a power-pageable mismatch and not a filter-contract bug.  It is
 * one specific site in the kernel.  Disassembly of the shipped ARM64
 * ntoskrnl.exe 10.0.26100 in this repo
 * (build/m2-pro-readiness/crash-0x109-20260727/, image base 0xfffff8002f200000,
 * paired ntkrnlmp.pdb):
 *
 *   KiIntSteerSetDestination+0x68 (rva 0x294870):
 *       ldr  w0, =0xc00000bb          ; STATUS_NOT_SUPPORTED, a LITERAL
 *       sxtw x4, w0                   ; Arg4
 *       mov  w0, #0xa0                ; bugcheck code
 *       mov  x3, x19                  ; Arg3 = the steering line object
 *       mov  x2, #0x102               ; Arg2
 *       mov  x1, #0x4001              ; Arg1
 *       bl   KeBugCheckEx
 *
 * A whole-image scan for `movz x1, #0x4001` finds exactly four sites
 * (KiIntSteerSetDestination x2, KiTurnOnFrozenProcessorInternal,
 * IntPartCriticalFailure); only this one pairs 0x4001 with 0x102, and Arg3 is
 * the 0xE0-byte 'Itrk'-tagged pool block KiIntSteerConnect allocates -- which
 * is why Arg3 is the only parameter that moves between boots.  Arg1 0x4001 is
 * the interrupt-steering family; steering is a core-parking feature, which is
 * why an interrupt fault is reported as INTERNAL_POWER_ERROR.
 *
 * THE CHAIN, EACH LINK READ OUT OF THE BINARY
 * -------------------------------------------
 *  1. IopConnectInterruptFullySpecified (rva 0x83ac30) copies the caller's
 *     GROUP_AFFINITY *verbatim* into INTERRUPT_VECTOR_DATA.TargetProcessors:
 *         ldr q16, [x12]            ; x12 = caller's {ProcessorEnableMask,Group}
 *         str q16, [sp, #0x50]      ; = &Vectors[0] + 0x18 = TargetProcessors
 *     For CONNECT_FULLY_SPECIFIED there is no HAL re-arbitration in between.
 *     sdbus takes that mask from the TRANSLATED descriptor (devext+0x2e8).
 *  2. KeConnectInterrupt+0x1b8 calls KiIntSteerConnect with `x2 = x19 + 8`,
 *     i.e. INTERRUPT_CONNECTION_DATA.Vectors[0].
 *  3. KiIntSteerConnect -> KiIntSteerChooseInitialTargetProcessors (0x2937b0)
 *     -> KeIntSteerGetSteeringMode (0x293228) -> IntPartIsInterruptSteerable
 *     (0x454b38), which is the whole decision:
 *         if (TargetProcessors.Group != 0) *Steerable = FALSE;
 *         else *Steerable = (TargetProcessors.Mask == <all CPUs in group 0>);
 *  4. Steerable => mode 1 or 3 => KiIntSteerConnect+0x2f4 calls
 *     KiIntSteerSetDestination, which calls HalPrivateDispatchTable+0x2d8
 *     (HalpInterruptSetDestination).  On this platform that returns
 *     STATUS_NOT_SUPPORTED, and `tbnz w0, #31` at 0x29485c turns the failure
 *     into the bugcheck above.  A driver may not decline this; the kernel
 *     treats "cannot steer an interrupt I decided is steerable" as fatal.
 *     Not steerable => mode 0 => the `cbnz w8` at 0x293b58 is not taken and
 *     KiIntSteerSetDestination is never reached.
 *
 * WHY ONLY THIS DEVICE
 * --------------------
 * Every other Aurora Silicon driver is KMDF and connects CONNECT_MESSAGE_BASED, where
 * the HAL assigns each message its own single-processor target, so the mask is
 * a proper subset and step 3 answers FALSE.  sdbus is the one consumer here
 * that uses CONNECT_FULLY_SPECIFIED and hands the *whole granted* affinity
 * through.  Note that the repo-wide INF convention
 * `Interrupt Management\Affinity Policy\DevicePolicy = 3`
 * (IrqPolicyAllProcessorsInMachine, used by AppleNvme, AppleBcmWifi,
 * AppleBcmBluetooth, AppleMtpHid, AppleXhciAffinity) is exactly the value that
 * produces the all-CPUs mask -- correct for a message-based KMDF client,
 * fatal for this one.  AppleSdhc.inx therefore asks for
 * IrqPolicyOneCloseProcessor (2) instead.
 *
 * WHAT THIS CORE DECIDES
 * ----------------------
 * Given the TRANSLATED CM_RESOURCE_LIST, find the same descriptor sdbus will
 * latch -- the FIRST CmResourceTypeInterrupt in document order -- and narrow
 * its KAFFINITY to a single processor (the lowest granted one) for the
 * duration of the START IRP, restoring it before the IRP is completed upward,
 * exactly as the raw Group is handled.  One bit is always a proper subset of
 * any machine's processor set, so step 3 answers FALSE whatever the core
 * count, without this code needing to know it.
 *
 * The registry policy and this rewrite are deliberately BOTH present: this
 * project has already observed an INF AddReg failing to land on a devnode
 * (drivers/AppleBcmWifi/README.md, gate1-policy), and a boot costs more
 * than twenty lines of C.  When the policy does land, the mask arrives with
 * one bit already set and this core reports ALREADY_PINNED and writes nothing.
 *
 * THE DRIVER NO LONGER PERFORMS THIS WRITE BY DEFAULT (0.6.0.0).  Nothing
 * below is retracted -- every step of the 0xA0 chain above still reads out of
 * ntoskrnl exactly as described -- but that chain begins at
 * IopConnectInterruptFullySpecified, which IoConnectInterruptEx reaches ONLY
 * when IopGetInterruptConnectionData (rva 0x83add0) fails.  When it succeeds,
 * IoConnectInterruptEx instead searches the arbiter's own recorded
 * INTERRUPT_VECTOR_DATA table for an entry whose Vector, Irql, Mode,
 * TargetProcessors.Group AND 8-byte TargetProcessors.Mask all equal the
 * caller's, and returns the literal at rva 0x83a54c -- 0xC00000BB
 * STATUS_NOT_SUPPORTED -- when none does.  A narrowed mask cannot match a
 * table this filter did not write, so on that path the narrowing is not merely
 * unnecessary (README.md section 9.5: the arbiter's default grant here is
 * already ONE processor, 0x200) but actively fatal.  See README.md section
 * 9.13 for the instruction-level derivation.  The behaviour survives behind
 * the driver-key REG_DWORD NtasiSdhcPinTranslatedAffinity, so it can be turned
 * back on live if the fallback path ever becomes the live one.
 * ========================================================================== */

/*
 * Explicit values: published as REG_DWORD telemetry.  Never renumber.
 */
enum ntasi_sdhc_affinity_decision {
    /* No list at all: AllocatedResourcesTranslated was NULL. */
    NTASI_SDHC_AFFINITY_ABSENT = 0,
    /* A well-formed list that grants no partial descriptors. */
    NTASI_SDHC_AFFINITY_EMPTY = 1,
    /* Self-description ran past the caller's cap: refuse, do not guess. */
    NTASI_SDHC_AFFINITY_MALFORMED = 2,
    /* Descriptors exist, none of them CmResourceTypeInterrupt. */
    NTASI_SDHC_AFFINITY_NO_INTERRUPT = 3,
    /* Exactly one processor already: IntPartIsInterruptSteerable says FALSE. */
    NTASI_SDHC_AFFINITY_ALREADY_PINNED = 4,
    /* Group halfword non-zero: not the single-group machine this reasons
     * about.  Steering is already refused for a non-zero group, so leaving it
     * alone is both safe and correct. */
    NTASI_SDHC_AFFINITY_FOREIGN_GROUP = 5,
    /* Two or more processors granted: the 0xA0 shape.  Narrow to the lowest. */
    NTASI_SDHC_AFFINITY_PIN = 6,
    /* Mask is zero.  Nothing to pin to; forwarded untouched. */
    NTASI_SDHC_AFFINITY_NO_TARGET = 7,
};

/*
 * Everything the driver needs to apply, and later undo, one narrowing.
 * Offsets are byte offsets from the start of the CM_RESOURCE_LIST.
 */
struct ntasi_sdhc_affinity_plan {
    enum ntasi_sdhc_affinity_decision decision;
    /* Offset of the descriptor sdbus.sys will latch, or 0 if none. */
    size_t descriptor_offset;
    /* Offset of that descriptor's KAFFINITY, or 0 if none. */
    size_t affinity_offset;
    /* Descriptor Flags as planned, re-checked before any write. */
    uint16_t flags;
    /* The union's second USHORT (the processor group), re-checked too. */
    uint16_t group;
    /* The mask found there when the plan was made. */
    uint64_t original_affinity;
    /* The single-bit mask that will replace it, or 0 if none. */
    uint64_t pinned_affinity;
};

/*
 * Locate the descriptor sdbus.sys latches in the TRANSLATED list and classify
 * its affinity.  `limit` bounds every read.  `plan` is always fully
 * initialised, including on the failure paths.  Returns plan->decision.
 */
enum ntasi_sdhc_affinity_decision ntasi_sdhc_plan_affinity_pin(
    const uint8_t *list, size_t limit, struct ntasi_sdhc_affinity_plan *plan);

/*
 * Write plan->pinned_affinity over the planned KAFFINITY.  Refuses (writing
 * nothing) unless the plan says PIN and the buffer STILL has the exact shape
 * that was planned -- same type, same flags, same group, same mask.
 */
int ntasi_sdhc_apply_affinity_pin(uint8_t *list, size_t limit,
                                  const struct ntasi_sdhc_affinity_plan *plan);

/*
 * Put the original mask back.  Refuses (writing nothing) unless the field
 * still holds exactly plan->pinned_affinity, so a rewrite by anyone else in
 * the window is preserved rather than clobbered.
 */
int ntasi_sdhc_revert_affinity_pin(uint8_t *list, size_t limit,
                                   const struct ntasi_sdhc_affinity_plan *plan);

/* True only for the one decision that authorises a write. */
bool ntasi_sdhc_affinity_decision_pins(enum ntasi_sdhc_affinity_decision d);

/* ==========================================================================
 * Read-only observation, for telemetry
 *
 * The two planners above answer "may I write here?".  These two answer "what
 * is actually there?", which is a different question and the one an operator
 * reading a captured hive needs.  Neither writes anything.
 * ========================================================================== */

/*
 * Every field of one CM_PARTIAL_RESOURCE_DESCRIPTOR's union, decoded without
 * committing to which arm of it is meant.  `union_first` and `union_second`
 * are the two USHORTs at union+0 and union+2 -- Raw.Group/Raw.MessageCount for
 * a message-signalled descriptor, Interrupt.Level/Interrupt.Group for a
 * line-based or translated one.  Publishing both halves raw is what lets a
 * decoder apply either reading offline instead of the driver picking one.
 */
struct ntasi_sdhc_descriptor_view {
    uint16_t flags;
    uint16_t union_first;
    uint16_t union_second;
    uint32_t vector;
    uint64_t affinity;
};

/*
 * Decode the descriptor at `descriptor_offset`, which must be an offset a
 * planner returned.  Returns false (leaving *view zeroed) when the offset is
 * not a bounded CmResourceTypeInterrupt descriptor.
 */
bool ntasi_sdhc_read_interrupt_view(const uint8_t *list, size_t limit,
                                    size_t descriptor_offset,
                                    struct ntasi_sdhc_descriptor_view *view);

/*
 * Locate the FIRST CmResourceTypeMemory descriptor -- the SDHCI aperture,
 * BAR[0] -- and report its physical base and length.  Returns false, leaving
 * both outputs zero, when the list has none.
 */
bool ntasi_sdhc_find_memory_aperture(const uint8_t *list, size_t limit,
                                     uint64_t *base, uint32_t *length);

/* ==========================================================================
 * LIVENESS: may this driver touch the hardware at all?
 *
 * WHY THIS EXISTS, and it is the most expensive lesson in this file.
 *
 * 0.6.0.0 was the FIRST build of this filter that ever executed its START
 * path on the J414s -- 0.5.0.0 and earlier never attached, so every line of
 * hardware access in them was untested.  0.6.0.0 attached, and Windows stopped
 * booting.  Four consecutive failures, each captured as
 *
 *     HV: Failed to rendezvous, missing CPUs: 0x1 (current: 2 / 4)
 *
 * i.e. m1n1's EL2 rendezvous with CPU 0 not answering.  That is not a
 * bugcheck and has no stop code: a CPU that stops responding is a CPU stalled
 * on a bus access.  sdbus was in state=StartPending at every panic -- exactly
 * what it looks like when a filter above it stalls BEFORE forwarding the
 * START IRP.  The operator then eliminated ANS, the wireless DART handoff,
 * AppleAgxGpu, the xHCI instrumentation and AppleBcmBluetooth one at a time by
 * direct experiment; disabling AppleSdhc was what let the machine reach a
 * stable desktop.
 *
 * THE PLATFORM FACT THAT MAKES THIS DIFFERENT FROM x86.  A PCI transaction
 * that a root complex answers with an Unsupported Request does NOT necessarily
 * come back as 0xffffffff here.  It can be taken as an external abort, or the
 * fabric can simply never complete it -- and an access that never completes is
 * a core that never retires the load.  There is no return value to check and
 * no exception to catch.  The ONLY defence is positive evidence gathered
 * before the access, which is what this classifier is, and a default of not
 * touching the hardware at all, which is what 0.7.0.0 ships.
 *
 * The SD reader is the worst case for this on the whole machine.  Its rail is
 * `power-gate-with-media` (README.md section 3): macOS keeps the GL9755's
 * power and PCIe port 1 DOWN until a card is physically inserted, and nothing
 * in a cold Windows boot chain asserts it.  So "the devnode enumerated, so the
 * link is up" is not a safe inference at driver-start time.
 *
 * Modelled directly on AppleBcmWifiClassifyDeviceLiveness()
 * (drivers/AppleBcmWifi/AppleBcmWifiCore.c:1104), whose 0.24.0.0 fail-closed
 * ladder was proven on hardware the same night: it refused, returned a clean
 * status, and the machine stayed alive.  That is the bar.
 * ========================================================================== */

/*
 * Explicit values: published as telemetry.  Never renumber.  Ordered so that
 * a larger value is strictly more evidence of a live function.
 */
enum ntasi_sdhc_liveness {
    /* No probe was performed.  The 0.7.0.0 DEFAULT. */
    NTASI_SDHC_LIVENESS_NOT_PROBED = 0,
    /* The bus interface could not be obtained, or the first read failed. */
    NTASI_SDHC_LIVENESS_CONFIG_UNREADABLE = 1,
    /* Vendor ID reads all-ones or zero: nothing is answering. */
    NTASI_SDHC_LIVENESS_FUNCTION_GONE = 2,
    /* Something IS answering and it is not PCI\VEN_17A0&DEV_9755.  Refuse
     * everything: PECONF is a vendor register and writing it into another
     * vendor's config space is not a diagnostic, it is damage. */
    NTASI_SDHC_LIVENESS_WRONG_FUNCTION = 3,
    /* PCI Express Link Status says Data Link Layer Link Active is clear. */
    NTASI_SDHC_LIVENESS_LINK_DOWN = 4,
    /* PCI_COMMAND.MEMORY_SPACE is clear, so every BAR access is an
     * Unsupported Request -- on this platform an abort, not an 0xffffffff. */
    NTASI_SDHC_LIVENESS_MEMORY_DISABLED = 5,
    /* BAR0 does not read back the base the OS assigned: the function was
     * reset underneath us and its BARs reverted. */
    NTASI_SDHC_LIVENESS_BAR_LOST = 6,
    /* Signaled Target Abort latched: this function has already refused a
     * transaction addressed to it.  Fail-closed, unlike the other status
     * bits, because the second attempt is the one that does not return. */
    NTASI_SDHC_LIVENESS_TARGET_ABORT = 7,
    /* Some other error bit is latched.  Not fatal; the aperture is allowed. */
    NTASI_SDHC_LIVENESS_ERROR_LATCHED = 8,
    /* Everything checks out. */
    NTASI_SDHC_LIVENESS_OK = 9,
};

/* The only function this driver may ever touch, as the config dword at 0x00
 * reads it: (DeviceId << 16) | VendorId. */
#define NTASI_SDHC_PCI_VENDOR_DEVICE 0x975517a0u
#define NTASI_SDHC_PCI_COMMAND_MEMORY_SPACE 0x0002u
/* PCI Status, in the high half of the dword at 0x04. */
#define NTASI_SDHC_PCI_STATUS_SIGNALED_TARGET_ABORT 0x0800u
#define NTASI_SDHC_PCI_STATUS_ERROR_MASK 0xf900u
/* PCI Express Link Status, Data Link Layer Link Active. */
#define NTASI_SDHC_PCIE_LINK_ACTIVE 0x2000u
/*
 * PCI Express Link Capabilities, bit 20: Data Link Layer Link Active
 * Reporting Capable.
 *
 * THIS BIT IS WHY 0.7.0.0 MISREAD A WORKING LINK AS A DEAD ONE.  PCIe Base
 * r5.0 section 7.5.3.6 makes DL Link Active *reporting* optional, and section
 * 7.5.3.8 says of the Link Status bit: "This bit must be implemented if the
 * corresponding Data Link Layer Link Active Reporting Capable bit is
 * implemented.  Otherwise, this bit is permitted to be hardwired to 0b."
 * Downstream Ports that are hot-plug capable must implement it; an Endpoint's
 * Upstream Port generally does not, and hardwires it to zero.
 *
 * The GL9755 is an Endpoint.  A capture taken with NtasiSdhcProbeConfigSpace=1
 * and an adapter inserted read config 0x00 as 0x975517a0 -- the classifier
 * cannot reach LINK_DOWN at all unless that exact dword came back, and it
 * cannot come back over a link that is not in DL_Active -- and then read Link
 * Status 0x1012: current speed 5.0 GT/s, negotiated width x1, Slot Clock
 * Configuration set, DL Link Active clear.  The speed and width are exactly
 * what /arm-io/apcie/pci-bridge1's ADT declares (expected-link-speed = 2, a
 * one-lane port), which a link that never trained cannot report.  The one
 * clear bit was the only one the device is allowed to hardwire.
 *
 * So Link Status bit 13 is evidence ONLY when this bit says the device
 * implements it.  Gating on it cannot mask a genuine failure: a part that
 * does report DL_Active still gets judged exactly as before.
 */
#define NTASI_SDHC_PCIE_LINK_DLL_ACTIVE_REPORTING 0x00100000u

/*
 * Does this function's Link Capabilities dword promise that Link Status bit 13
 * means anything?  Pure predicate so the rule above is pinned by a host test
 * rather than by a comment at one call site.
 */
bool ntasi_sdhc_link_status_is_evidence(uint32_t link_capabilities);

/*
 * Classify one config-space sample.  Pure arithmetic over values the caller
 * has already read, so the whole ladder is host-testable without a PCI bus.
 * `expected_bar0` is what the OS assigned, or 0 to skip that comparison;
 * `link_status_valid` is 0 when no PCI Express capability was found, OR when
 * the function does not implement DL Link Active reporting -- see
 * ntasi_sdhc_link_status_is_evidence().  In either case a clear DL_Active bit
 * is not treated as evidence either way.
 */
uint32_t ntasi_sdhc_classify_liveness(uint32_t vendor_device,
                                      uint32_t command_status, uint32_t bar0,
                                      uint32_t expected_bar0,
                                      uint32_t link_status,
                                      int link_status_valid);

/*
 * Does sub-word MMIO to the SDHCI aperture agree with 32-bit MMIO?
 *
 * WHY THIS EXISTS.  Bare metal on 2026-08-06 cleared the controller of every
 * other suspicion: with the BAR hand-assigned from m1n1 the capabilities read
 * 0x396a3281, SDHCI_RESET_ALL cleared on the first poll with no internal clock
 * and no GLI vendor init, and PCI config 0x40 read 0 (one slot).  All of those
 * reads were 32-bit, because m1n1's proxy returns all-ones for EVERY sub-word
 * read -- an instrument fault that happens to mimic the failure exactly.
 *
 * sdbus is the only consumer here that polls at sub-word width: a byte read of
 * SOFTWARE RESET (0x2f) and a halfword read of CLOCK CONTROL (0x2c) are the
 * two loops that exhaust into STATUS_DEVICE_NOT_READY.  If those widths return
 * all-ones while ULONG reads do not, the SRST bits look permanently set and
 * the loop cannot terminate -- and no 32-bit measurement can ever see it.
 *
 * The ULONG values are passed in alongside the sub-word ones so the verdict is
 * derived from agreement rather than from any single read: a register that is
 * legitimately 0xffff at both widths must not be reported as a fault, and an
 * aperture that is dead at ALL widths is a different diagnosis entirely.
 */
enum ntasi_sdhc_width_verdict {
    /* No aperture sample ran, so nothing was compared. */
    NTASI_SDHC_WIDTH_NOT_PROBED = 0,
    /* Every sub-word read matched the corresponding slice of its ULONG.
     * Sub-word MMIO is sound and the 0xC00000A3 diagnosis lies elsewhere. */
    NTASI_SDHC_WIDTH_CONSISTENT = 1,
    /* Sub-word reads are all-ones while their ULONG counterparts are not.
     * THE HEADLINE RESULT: sdbus polls a register that can only ever read
     * 0xff, so its SRST_CMD/SRST_DAT bits never appear to clear. */
    NTASI_SDHC_WIDTH_ALL_ONES = 2,
    /* Sub-word reads disagree with the ULONG slices but are not all-ones:
     * byte lanes are being mangled rather than dropped. */
    NTASI_SDHC_WIDTH_MISMATCH = 3,
    /* The ULONG reads were themselves all-ones, so the sub-word reads prove
     * nothing.  This is the dead-aperture case, not a width case. */
    NTASI_SDHC_WIDTH_ULONG_DEAD = 4,
};

/*
 * `clock_control_u32` is the ULONG at 0x2c (whose low half is CLOCK CONTROL
 * and whose top byte is SOFTWARE RESET) and `capabilities_u32` the ULONG at
 * 0x40; the remaining three are the sub-word reads of the same registers.
 */
uint32_t ntasi_sdhc_classify_width(uint32_t clock_control_u32,
                                   uint32_t capabilities_u32,
                                   uint32_t clock_control_u16,
                                   uint32_t software_reset_u8,
                                   uint32_t capabilities_u16);

/* True only for the verdicts that permit touching the BAR aperture. */
bool ntasi_sdhc_liveness_permits_aperture(uint32_t liveness);

/* True only for the verdicts that permit a further CONFIG access -- which is
 * a strictly weaker bar, because config space answers while memory decode is
 * off and while the BARs have reverted. */
bool ntasi_sdhc_liveness_permits_config(uint32_t liveness);

/*
 * May `required` bytes be read at the start of an aperture the arbiter granted
 * as [base, base + length)?  Refuses a zero base, a zero requirement, and
 * anything the grant does not fully cover.  This is the "never dereference an
 * aperture without checking the granted length" rule, expressed once so it can
 * be tested once.
 */
bool ntasi_sdhc_aperture_permits(uint64_t base, uint32_t length,
                                 uint32_t required);

/*
 * Walk the PCI capability list for the PCI Express capability (ID 0x10) and
 * report its offset.  `read` is a caller-supplied dword reader returning false
 * when the read did not happen; the walk is bounded to
 * NTASI_SDHC_MAX_CAPABILITY_HOPS and validates every pointer before following
 * it, so a corrupt or all-ones list terminates instead of looping.
 */
#define NTASI_SDHC_MAX_CAPABILITY_HOPS 48u
#define NTASI_SDHC_PCI_CAPABILITY_ID_EXPRESS 0x10u
/* Within the PCI Express capability: Link Capabilities is the dword at +0x0c,
 * Link Control (low half) / Link Status (high half) share the one at +0x10. */
#define NTASI_SDHC_PCIE_CAP_LINK_CAPABILITIES 0x0cu
#define NTASI_SDHC_PCIE_CAP_LINK_CONTROL_STATUS 0x10u

bool ntasi_sdhc_find_pcie_capability(bool (*read)(void *context,
                                                  uint32_t offset,
                                                  uint32_t *value),
                                     void *context, uint32_t *offset);

#endif
