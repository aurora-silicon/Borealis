/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_BLUETOOTH_TELEMETRY_H
#define APPLE_BCM_BLUETOOTH_TELEMETRY_H

/*
 * Structured start-telemetry record, following the magic+versioned binary
 * record pattern used elsewhere in this project (see
 * drivers/AppleNvme/AppleNvmeTelemetry.h). This is portable, host-testable
 * logic: it only ever writes into a caller-owned struct. Windows glue in
 * AppleBcmBluetooth.c is responsible for persisting a snapshot (to the
 * driver's own software registry key, PLUGPLAY_REGKEY_DRIVER, never the
 * device hardware key) and for always logging a write failure rather than
 * silently discarding it -- AppleDisplay's telemetry silently dropped
 * writes to PLUGPLAY_REGKEY_DEVICE for hours before that was noticed.
 */

#include <stddef.h>
#include <stdint.h>

#define APPLE_BCM_BT_TELEMETRY_MAGIC   0x54424241u /* "ABBT" little-endian */
#define APPLE_BCM_BT_TELEMETRY_VERSION 17u

/*
 * v1 was 56 bytes, v2 64, v3 68, v4 124. All four prefixes are FROZEN: every
 * field keeps its offset and meaning, so an offline reader that only knows v1
 * (or v2, or v3, or v4) still decodes everything it knew, and Version/Size
 * discriminate. This is the same discipline AppleDisplayStartTelemetry.h uses
 * for its 112/224/240-byte prefixes.
 */
#define APPLE_BCM_BT_TELEMETRY_V1_SIZE 56u
#define APPLE_BCM_BT_TELEMETRY_V2_SIZE 64u
#define APPLE_BCM_BT_TELEMETRY_V3_SIZE 68u
#define APPLE_BCM_BT_TELEMETRY_V4_SIZE 124u
#define APPLE_BCM_BT_TELEMETRY_V5_SIZE 164u
#define APPLE_BCM_BT_TELEMETRY_V6_SIZE 208u
#define APPLE_BCM_BT_TELEMETRY_V7_SIZE 216u
#define APPLE_BCM_BT_TELEMETRY_V8_SIZE 240u
#define APPLE_BCM_BT_TELEMETRY_V9_SIZE 272u
#define APPLE_BCM_BT_TELEMETRY_V10_SIZE 288u
#define APPLE_BCM_BT_TELEMETRY_V11_SIZE 292u
#define APPLE_BCM_BT_TELEMETRY_V12_SIZE 504u
#define APPLE_BCM_BT_TELEMETRY_V13_SIZE 516u
#define APPLE_BCM_BT_TELEMETRY_V14_SIZE 604u
#define APPLE_BCM_BT_TELEMETRY_V15_SIZE 624u
#define APPLE_BCM_BT_TELEMETRY_V16_SIZE 640u
/*
 * The v17 host-opcode ring's depth. 24 slots covers the deepest burst ever
 * measured through this transport (Settings home: ~15 commands) with headroom,
 * so one capture taken after an Add-a-device click contains the click's whole
 * command tail. Mirrored into the record as a uint16 array; the newest entry
 * is at (HostOpcodeRingCounter - 1) % 24, the same orderability rule the
 * EventTrace ring documents.
 */
#define APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH 24u
/*
 * The host-command latency histogram's depth. This header is deliberately
 * standalone (it does not include AppleBcmBluetoothCore.h), so the bucket
 * count is mirrored here and PINNED to Core's APPLE_BCM_BT_LATENCY_BUCKETS by
 * a _Static_assert in AppleBcmBluetooth.c, the one translation unit that sees
 * both -- the same discipline the BTHX and telemetry enum mirrors use.
 */
#define APPLE_BCM_BT_TELEMETRY_LATENCY_BUCKETS 8u

/*
 * WHICH SHAPE OF START RAN. Mirrors enum APPLE_BCM_BT_START_PATH in
 * AppleBcmBluetoothCore.h; AppleBcmBluetooth.c pins the pair.
 *
 * This is the field the 2026-08-01 warm-restart bug could not be diagnosed
 * without: three versions, every cold boot succeeding and every warm restart
 * failing, and no way to tell from a record which of the two had run.
 */
enum APPLE_BCM_BT_TELEMETRY_START_PATH {
    AppleBcmBtTelemetryStartPathNotProbed = 0,
    AppleBcmBtTelemetryStartPathCold = 1,
    AppleBcmBtTelemetryStartPathWarmQuiesced = 2,
    AppleBcmBtTelemetryStartPathWarmUnconfirmed = 3,
    /* Firmware alive (bootstage 2) with RTI back at 0: the state an orderly
     * 0.23.0.0 teardown leaves. The warm start attempts the RTI handshake
     * against a fresh context instead of refusing outright. */
    AppleBcmBtTelemetryStartPathWarmRtiIdle = 4,
};

/*
 * HOW FAR THE WARM RTI-RECOVERY ATTEMPT GOT. Values are ordered by progress
 * and each is written over the previous, so the record carries the furthest
 * point reached; Stage/LastStatus carry the failure if one ended it.
 *
 * The attempt itself is NOT reference behaviour -- hci_bcm4377.c re-boots a
 * warm controller only through the probe-time pci_reset_function_locked()
 * (:2316), which on this part removes BOTH radios from the bus until PERST
 * (measured; see AppleBcmBtResetFunction) -- so every transition here is a
 * hardware measurement of whether Broadcom's converged-IPC layer re-enters
 * its RTI handshake from idle. RtiReady means it does.
 */
enum APPLE_BCM_BT_TELEMETRY_WARM_RECOVERY {
    AppleBcmBtWarmRecoveryNone = 0,
    /* The probe classified warm-rti-idle and the start proceeded. */
    AppleBcmBtWarmRecoveryAttempted = 1,
    /* Phase 2 re-read bootstage/RTI and they no longer read 2/0. */
    AppleBcmBtWarmRecoveryStateChanged = 2,
    /* The host DMA window was reopened; the RTI handshake was entered. */
    AppleBcmBtWarmRecoveryHostWindowProgrammed = 3,
    /* The running firmware acknowledged RTI state 2 on the fresh context. */
    AppleBcmBtWarmRecoveryRtiReady = 4,
};

/*
 * WHICH PRECONDITION REFUSED THE START.
 *
 * Stage 255 with STATUS_DEVICE_NOT_READY named nothing: that status has
 * fourteen producers in this driver, all of them in the reset and
 * config-restore path, and the record could not say which. This is the
 * AppleNvme pmgr_preflight_status analogue -- refusing stays right, but the
 * refusal now says what it refused on.
 */
enum APPLE_BCM_BT_TELEMETRY_PRECONDITION {
    AppleBcmBtPreconditionNone = 0,
    /* Configuration dword 0x00 reads all-ones before the reset: the function
     * is not answering configuration requests at all. */
    AppleBcmBtPreconditionConfigAllOnes = 1,
    /* The function never returned from the FLR inside the spec's 1 s budget.
     * THE SIGNATURE OF RESETTING A LIVE, DMA-ING CONTROLLER. */
    AppleBcmBtPreconditionResetNoReturn = 2,
    /* Config restored, but COMMAND came back without memory decode. */
    AppleBcmBtPreconditionDecodeNotRestored = 3,
    /* Memory decode is on but BAR0 reads back at a different address. */
    AppleBcmBtPreconditionBarMoved = 4,
    /* Memory decode was off when a BAR was about to be touched. */
    AppleBcmBtPreconditionDecodeOff = 5,
    /* The decode repair was attempted and did not take. */
    AppleBcmBtPreconditionDecodeRepairFailed = 6,
    /*
     * A WARM device with no function-level reset permitted. This driver cannot
     * make it cold and will not adopt a running controller, so it refuses the
     * start WITHOUT TOUCHING IT -- the previous instance's radio is left
     * working. Recover with a cold boot, or opt in to the reset.
     *
     * This is the value 0.14.0.0 needed and did not have: it quiesced such a
     * device and then discovered the reset was default-denied, leaving a
     * half-destroyed controller the firmware boot could not rebuild.
     */
    AppleBcmBtPreconditionWarmStartNeedsReset = 7,
    /* The running controller could not be quiesced before its reset. */
    AppleBcmBtPreconditionQuiesceFailed = 8,
    /*
     * BUS_INTERFACE_STANDARD returned a short configuration access. This was
     * the ONLY unstamped producer of STATUS_DEVICE_NOT_READY in the driver and
     * it is reachable from both callbacks, so a record could show that status
     * with no precondition at all -- which is exactly what the 2026-08-02 warm
     * restart produced and what cost a diagnosis cycle.
     */
    AppleBcmBtPreconditionConfigAccessShort = 9,
    /*
     * The framework connected a LINE-BASED interrupt although the assigned
     * resource was message-signaled. Refusing is right on this part (no
     * maskable/ackable interrupt status register exists), but it shared its
     * status with eight other checks.
     */
    AppleBcmBtPreconditionInterruptNotMessageSignaled = 10,
};

/*
 * WHICH CALLBACK THE START DIED IN.
 *
 * MEASURED 2026-08-02: the devnode reported 0xC000009E
 * (STATUS_DEVICE_POWER_FAILURE) while the record said 0xC00000A3. Both were
 * true and neither was contradictory -- this driver never produces
 * 0xC000009E anywhere. It is the PnP manager's rendering of a POWER IRP that
 * failed, i.e. of EvtDeviceD0EntryPostInterruptsEnabled returning an error,
 * whereas a PrepareHardware failure surfaces as the driver's own status.
 *
 * So the outer status was already telling us which callback failed, and
 * nobody could read it. This field says it outright.
 */
enum APPLE_BCM_BT_TELEMETRY_FAIL_PHASE {
    AppleBcmBtFailPhaseNone = 0,
    AppleBcmBtFailPhasePrepareHardware = 1,
    AppleBcmBtFailPhaseD0EntryPostInterrupts = 2,
};

/*
 * WHICH APERTURE A REFUSED MMIO ACCESS WOULD HAVE TOUCHED.
 *
 * Mirrors enum APPLE_BCM_BT_BAR / APPLE_BCM_BT_BAR_REFUSAL in
 * AppleBcmBluetoothCore.h; AppleBcmBluetooth.c static-asserts the pair. Stored
 * BIASED BY ONE in the record -- 0 means "nothing was ever refused" -- because
 * BAR0 is a legitimate value and a record must not have to be read alongside a
 * separate presence flag to be interpreted.
 */
enum APPLE_BCM_BT_TELEMETRY_BAR {
    AppleBcmBtTelemetryBarNone = 0,
    AppleBcmBtTelemetryBar0 = 1,
    AppleBcmBtTelemetryBar2 = 2,
};

enum APPLE_BCM_BT_TELEMETRY_BAR_REFUSAL {
    AppleBcmBtTelemetryBarRefusalNone = 0,
    AppleBcmBtTelemetryBarRefusalNotMapped = 1,
    AppleBcmBtTelemetryBarRefusalOutOfAperture = 2,
    AppleBcmBtTelemetryBarRefusalWindowNotProgrammed = 3,
};

/*
 * THE INBOX STACK'S VERDICT ON WHAT WE PUBLISHED.
 *
 * Mirrors enum APPLE_BCM_BT_BTHX_CAPS_GATE in AppleBcmBluetoothCore.h
 * value-for-value; AppleBcmBluetooth.c static-asserts the two agree. This
 * header is the one the offline layout generator parses for enumerator names,
 * and it reads only this header, so the mirror has to live here.
 *
 * The values are bthmini.sys's own three predicates on BTHX_CAPABILITIES, in
 * bthmini's evaluation order, transcribed from Fdo::EvtDevicePrepareHardware
 * (10.0.26100.8972, RVA 0xe0a0) -- the single instruction in that image that
 * produces STATUS_DEVICE_CONFIGURATION_ERROR.
 */
enum APPLE_BCM_BT_TELEMETRY_CAPS_GATE {
    AppleBcmBtTelemetryCapsGateOk = 0,
    AppleBcmBtTelemetryCapsGateAclTransferInTooSmall = 1,
    AppleBcmBtTelemetryCapsGateScoSupportNotBypass = 2,
    AppleBcmBtTelemetryCapsGateScoChannelsNotOne = 3,
};

/*
 * TransportDdiCapsGateMask, bit by bit. The verdict field above names only the
 * first predicate bthmini would have stopped on; this names all of them, which
 * is what an operator who has just changed one override needs to see.
 *
 * Restated here rather than referenced from AppleBcmBluetoothCore.h because
 * the offline layout generator reads THIS header and follows no includes, and
 * a bitmask it cannot name renders as a bare hex number. The two definitions
 * are pinned to each other by _Static_assert in AppleBcmBluetooth.c and by the
 * host tests.
 */
#define APPLE_BCM_BT_TELEMETRY_CAPS_GATE_ACL_BIT      0x01u
#define APPLE_BCM_BT_TELEMETRY_CAPS_GATE_SCO_BIT      0x02u
#define APPLE_BCM_BT_TELEMETRY_CAPS_GATE_CHANNELS_BIT 0x04u

/*
 * WHICH LIFECYCLE CALLBACKS THE HCI CHILD DEVNODE ACTUALLY REACHED.
 *
 * MEASURED 2026-08-01, second boot: the child moved from CM_PROB_FAILED_ADD to
 * CM_PROB_FAILED_START (code 10). AddDevice now succeeds; the START does not.
 * v5 recorded `ChildPdoStatus = 0` and `ChildPdoStep = 10` because it only ever
 * described AppleBcmBtCreateChild -- and CreateChild succeeded. The failing
 * status belongs to BthMini, above us, and is not ours to see.
 *
 * What IS ours to see is how far the child's own PnP/power sequence got. The
 * PDO had NO PnP or power callbacks registered at all (the reference transport
 * registers four: serialhcibus/pdo.c:612-619), so the record could not say
 * whether the child ever reached D0. That single bit splits the question:
 *
 *   D0Entry seen  -> our PDO started; the refusal is BthMini's, above us.
 *   D0Entry never -> the START died at or below the PDO, which is ours.
 *
 * A D0Exit/ReleaseHardware immediately after a D0Entry, with no HCI traffic in
 * between, is the fingerprint of "we started, BthMini then failed and PnP tore
 * the devnode straight back down".
 */
#define APPLE_BCM_BT_CHILD_LIFECYCLE_PREPARE_HARDWARE (1u << 0)
#define APPLE_BCM_BT_CHILD_LIFECYCLE_D0_ENTRY         (1u << 1)
#define APPLE_BCM_BT_CHILD_LIFECYCLE_D0_EXIT          (1u << 2)
#define APPLE_BCM_BT_CHILD_LIFECYCLE_RELEASE_HARDWARE (1u << 3)

/*
 * What this driver DECLARED through IOCTL_BTHX_QUERY_CAPABILITIES, recorded
 * because the declaration is now operator-overridable and because a capability
 * value is the most likely thing to stop a start between QUERY_CAPABILITIES and
 * the first read. A record that does not say what was declared cannot be used
 * to compare two boots that declared different things.
 */
#define APPLE_BCM_BT_DECLARED_IDLE_CAPABLE      (1u << 0)
#define APPLE_BCM_BT_DECLARED_WAKE_CAPABLE      (1u << 1)
/* This driver called WdfDeviceSetPowerCapabilities on the child instead of
 * leaving the framework's defaults in place. */
#define APPLE_BCM_BT_DECLARED_CHILD_POWER_CAPS  (1u << 2)
/* The ACL size actually published came from an operator override, not from
 * AppleBcmBtBthxMaxAclTransferInSize(). */
#define APPLE_BCM_BT_DECLARED_ACL_OVERRIDDEN    (1u << 3)

/*
 * WHICH of the manifest sub-failures fired.
 *
 * MEASURED 2026-07-31, and the reason this block exists: a live J414s record
 * read stage=255 last_status=0xC00000A3 (STATUS_DEVICE_NOT_READY) with
 * OtpValid=1 and ManifestResolved=0. That status is written by the
 * `if (!Context->FirmwareVerified)` gate in AppleBcmBtPrepareHardwarePhysical,
 * which is several stages downstream of the actual failure and overwrites the
 * status the manifest step returned. AppleBcmBtResolveFirmwareManifest could
 * fail five distinct ways -- no registry value, unreadable file, schema
 * mismatch, OTP mismatch, blob SHA mismatch -- and all five arrived as that
 * one number. Deciding which had fired took a full offline source audit of the
 * parser against the staged bytes. The record now names it.
 */
enum APPLE_BCM_BT_TELEMETRY_MANIFEST_FAILURE {
    AppleBcmBtManifestFailureNone = 0,
    /* WdfDeviceOpenRegistryKey(PLUGPLAY_REGKEY_DRIVER) failed. */
    AppleBcmBtManifestFailureDriverKeyUnreadable = 1,
    /* "FirmwarePackagePath" is absent -- the expected state before staging. */
    AppleBcmBtManifestFailurePathNotConfigured = 2,
    /* The value is present but directory+"\manifest.json" would not fit. */
    AppleBcmBtManifestFailurePathTooLong = 3,
    /* manifest.json itself could not be opened or read. */
    AppleBcmBtManifestFailureManifestUnreadable = 4,
    /* AppleBcmBtParseManifestEx rejected it; ManifestRejectReason says why. */
    AppleBcmBtManifestFailureSchemaRejected = 5,
    /* Parsed, but its OTP is not this unit's OTP. */
    AppleBcmBtManifestFailureOtpMismatch = 6,
    /* A role's blob could not be opened or read. */
    AppleBcmBtManifestFailureBlobUnreadable = 7,
    /* A role's blob opened but did not match its SHA-256 pin. */
    AppleBcmBtManifestFailureBlobSha256 = 8,
    /*
     * WdfStringCreate failed. This used to be reported as code 1 alongside
     * "the driver key would not open", which are two different repairs: code 1
     * is a security/PnP problem on the key, this one is pool exhaustion.
     */
    AppleBcmBtManifestFailureStringObject = 9,
    /*
     * "FirmwarePackagePath" is present but empty once trailing NULs and
     * separators are removed. Distinct from code 2 ("absent"): the value
     * exists, so the operator believes they configured it.
     */
    AppleBcmBtManifestFailurePathEmpty = 10,
    /*
     * "FirmwarePackagePath" is present and non-empty but is not an NT
     * object-manager path, so ZwCreateFile -- which this driver calls with no
     * RootDirectory -- can never open anything under it. The overwhelmingly
     * likely value is the Win32 form "C:\NTASI\wireless", which is exactly
     * what the generator's install .cmd copies the payload to and therefore
     * what an operator naturally types. Previously this died inside
     * ZwCreateFile and arrived as code 4 with a status that named no cause.
     */
    AppleBcmBtManifestFailurePathNotNtForm = 11,
};

/*
 * WHICH GATE ENDED PrepareHardware / D0Entry.
 *
 * MEASURED 2026-07-31: the live record read stage=255 last_status=0xC00000A3.
 * FOUR separate gates return exactly STATUS_DEVICE_NOT_READY with
 * stage=AppleBcmBtStageFailed, so that pair identifies none of them. The
 * manifest sub-cause block above disambiguates only the firmware gate, and
 * only when a manifest failure was actually recorded; a run that failed at the
 * interrupt gates carries ManifestFailure=0 and is indistinguishable from a
 * run that never reached them. This field is written by every terminal return
 * in the physical bring-up path.
 */
enum APPLE_BCM_BT_TELEMETRY_TERMINAL_GATE {
    AppleBcmBtTerminalGateNone = 0,
    /* No interrupt resource at all was assigned to this function. */
    AppleBcmBtTerminalGateNoInterruptResource = 1,
    /* An interrupt resource was assigned but it is line-based. */
    AppleBcmBtTerminalGateLineBasedResource = 2,
    /* No verified firmware package; see ManifestFailure for which sub-cause. */
    AppleBcmBtTerminalGateFirmwareUnverified = 3,
    /* IoConnectInterruptEx silently connected a line interrupt anyway. */
    AppleBcmBtTerminalGateLineBasedConnect = 4,
    /*
     * The up-front aperture gate refused: an assigned BAR is too small to
     * contain the highest offset this driver touches, so no register access
     * was ever issued. See AppleBcmBtValidateBarCoverage.
     */
    AppleBcmBtTerminalGateBarCoverage = 5,
    /*
     * The per-access choke point refused a specific register access whose
     * offset fell outside the mapped length -- see AppleBcmBtPlanBarAccess.
     * This is the code that means "we were about to freeze the machine and
     * did not". It is distinct from code 5 because 5 fires before any access
     * is attempted while this fires at the access itself, so the two point at
     * completely different repairs.
     */
    AppleBcmBtTerminalGateBarAccessRefused = 6,
    /*
     * The PCI device id is not one this driver has measured constants for.
     * Every offset below (OTP window, BAR2 variant offset, chip id) is
     * per-variant, and applying BCM4388's to another part is exactly how an
     * access lands outside an aperture. See AppleBcmBtGetVariant.
     */
    AppleBcmBtTerminalGateUnsupportedVariant = 7,
};

enum APPLE_BCM_BT_TELEMETRY_TRANSPORT {
    AppleBcmBtTelemetryTransportUnknown = 0,
    AppleBcmBtTelemetryTransportSynthetic = 1,
    AppleBcmBtTelemetryTransportPhysical = 2,
};

/*
 * WHICH FUNCTION-RESET PATH RAN.
 *
 * MEASURED 2026-08-01: stage 5 (AppleBcmBtStageFunctionReset) is recorded with
 * whatever AppleBcmBtResetFunction returned, and that function returns
 * STATUS_SUCCESS for THREE different histories -- the default-deny gate
 * declined to ask for a reset at all, the bus driver's reset interface was
 * unavailable so none happened, and pci.sys actually performed one. All three
 * persist as "stage 5, status 0", so the record could not confirm that the
 * default-deny gate did what it was added to do. On a part where a
 * function-level reset has been measured to take the whole BCM4388 off the
 * PCIe bus until PERST, "was a reset attempted?" is not a question that should
 * need a serial log.
 */
enum APPLE_BCM_BT_TELEMETRY_RESET_PATH {
    /* AppleBcmBtResetFunction was never reached. */
    AppleBcmBtResetPathNotReached = 0,
    /*
     * DEFAULT AND EXPECTED. AllowFunctionLevelReset is absent or not 1, so no
     * reset was requested and none was performed. Config space was still
     * snapshotted for the later intactness checks.
     */
    AppleBcmBtResetPathSkippedByPolicy = 1,
    /* A reset WAS requested but GUID_DEVICE_RESET_INTERFACE_STANDARD could not
     * deliver one, so none was performed. */
    AppleBcmBtResetPathBusDriverUnavailable = 2,
    /* pci.sys performed the function-level reset. */
    AppleBcmBtResetPathBusDriver = 3,
    /* pci.sys performed it and this driver had to repair configuration space
     * afterwards. */
    AppleBcmBtResetPathBusDriverRepaired = 4,
};

/*
 * HOW FAR THE DART CLIENT GOT.
 *
 * A VALUE-FOR-VALUE MIRROR of enum ntasi_dart_client_step in
 * drivers/AppleBcmCommon/AppleDartClientAbi.h, which is the single source of
 * truth. It is mirrored rather than included because this header is the
 * portable, host-tested telemetry contract and is also what the offline layout
 * generator (the telemetry layout contract) parses for enumerator
 * names -- the generator reads only the driver's own directory. The two
 * enums are proven identical by _Static_asserts in AppleBcmBluetooth.c and by
 * the host test, so a divergence is a build failure rather than a silently
 * mislabelled record.
 */
enum APPLE_BCM_BT_TELEMETRY_DART_STEP {
    AppleBcmBtDartStepNotAttempted = 0,
    AppleBcmBtDartStepTargetCreateFailed = 1,
    AppleBcmBtDartStepInterfaceAbsent = 2,
    AppleBcmBtDartStepArrivalTimeout = 3,
    AppleBcmBtDartStepTargetOpenFailed = 4,
    AppleBcmBtDartStepTargetOpen = 5,
    /* The acquire IRP failed and produced NO reply. With DartAcquireStatus
     * 0xC0000010 this is a missing IRP_MJ_INTERNAL_DEVICE_CONTROL route in
     * AppleDart.sys, not a refusal. */
    AppleBcmBtDartStepAcquireTransportFailed = 6,
    AppleBcmBtDartStepAcquireShortReply = 7,
    AppleBcmBtDartStepAcquireMalformedReply = 8,
    /* The provider ANSWERED and refused; DartCoreStatus names the reason
     * (-43 == a client for this RID already exists). */
    AppleBcmBtDartStepAcquireRefused = 9,
    AppleBcmBtDartStepGeometryMismatch = 10,
    AppleBcmBtDartStepAcquired = 11,
};

/*
 * WHICH IRP MAJOR FUNCTION THE BLUETOOTH STACK ACTUALLY USED.
 *
 * MEASURED 2026-08-01: the transport reached Stage 21 (TransportReady) with
 * every gate green, and the child devnode APPLEBCM\BCM4388_HCI still sat at
 * CM_PROB_FAILED_ADD (31) with Problem Status 0xC0000010,
 * STATUS_INVALID_DEVICE_REQUEST -- bth.inf had matched, and BthMini's
 * AddDevice failed. That number is not produced by any code in this driver:
 * it is what FxPkgIo completes a request with when the request type has NO
 * dispatch target, before dispatch, exactly as it did for AppleDart 0.7.0.0.
 *
 * bthxddi.h calls IOCTL_BTHX_* "kernel-level (internal) IOCTLs", so this
 * driver had registered EvtIoInternalDeviceControl and nothing else, while
 * Microsoft's reference transport (Windows-driver-samples/bluetooth/
 * serialhcibus, pdo.c:750 and driver.c:260) registers EvtIoDeviceControl on
 * both its PDO and its FDO and no internal handler at all.
 *
 * The driver now routes BOTH. This field records which one the stack really
 * used, so the next boot answers the question from the record instead of from
 * a sample: Mixed would mean the two are not interchangeable and the routing
 * has to become conditional, DeviceControl confirms the sample, and None with
 * a published child means the request never arrived at all -- a completely
 * different investigation from "it arrived and we refused it".
 */
enum APPLE_BCM_BT_TELEMETRY_DDI_MAJOR {
    AppleBcmBtDdiMajorNone = 0,
    AppleBcmBtDdiMajorDeviceControl = 1,         /* IRP_MJ_DEVICE_CONTROL */
    AppleBcmBtDdiMajorInternalDeviceControl = 2, /* ..._INTERNAL_...      */
    AppleBcmBtDdiMajorMixed = 3,
};

/*
 * WHICH BTHX REQUEST. A VALUE-FOR-VALUE MIRROR of enum
 * APPLE_BCM_BT_BTHX_REQUEST in AppleBcmBluetoothCore.h, which is the single
 * source of truth. Mirrored rather than included for the same reason
 * APPLE_BCM_BT_TELEMETRY_DART_STEP is: the offline layout generator
 * (the telemetry layout contract) parses THIS header for enumerator
 * names and follows no includes. The host test asserts the two enums agree.
 */
enum APPLE_BCM_BT_TELEMETRY_BTHX_REQUEST {
    AppleBcmBtTelemetryBthxUnknown = 0,
    AppleBcmBtTelemetryBthxGetVersion = 1,
    AppleBcmBtTelemetryBthxSetVersion = 2,
    AppleBcmBtTelemetryBthxQueryCapabilities = 3,
    AppleBcmBtTelemetryBthxWriteHci = 4,
    AppleBcmBtTelemetryBthxReadHci = 5,
};

/*
 * HOW FAR THE HCI CHILD PDO GOT.
 *
 * AppleBcmBtCreateChild's failure was logged and deliberately not fatal (a
 * live transport with no child is still worth keeping for diagnosis), which
 * means a failure left NOTHING in the persisted record: Stage stayed 21 and
 * TransportReady stayed 1 whether or not Windows had anything to bind. This
 * names the step, and the pair (step, status) separates "PnP never got a
 * child" from "PnP got a child and bth.inf refused it" without a serial log.
 */
enum APPLE_BCM_BT_TELEMETRY_CHILD_PDO_STEP {
    AppleBcmBtChildStepNotAttempted = 0,
    AppleBcmBtChildStepInitAllocate = 1,
    AppleBcmBtChildStepDeviceId = 2,
    AppleBcmBtChildStepHardwareId = 3,
    AppleBcmBtChildStepCompatibleId = 4,
    AppleBcmBtChildStepInstanceId = 5,
    AppleBcmBtChildStepDeviceText = 6,
    AppleBcmBtChildStepDeviceCreate = 7,
    AppleBcmBtChildStepQueueCreate = 8,
    AppleBcmBtChildStepAddStaticChild = 9,
    /* The PDO exists and has been reported to PnP. */
    AppleBcmBtChildStepPublished = 10,
};

/*
 * Every stage the driver can reach, in the order a successful physical
 * bring-up passes through them (drivers/AppleBcmWifi/README.md
 * "Acceptance sequence"). A partial run's telemetry Stage field is the
 * single most useful greppable marker of how far bring-up got before it
 * stopped or failed.
 */
enum APPLE_BCM_BT_TELEMETRY_STAGE {
    AppleBcmBtStageNotStarted = 0,
    AppleBcmBtStageTransportGateChecked = 1,
    AppleBcmBtStageResourcesClassified = 2,
    AppleBcmBtStageBarsMapped = 3,
    AppleBcmBtStageBusInterfaceAcquired = 4,
    AppleBcmBtStageFunctionReset = 5,
    AppleBcmBtStageConfigWindowsProgrammed = 6,
    AppleBcmBtStageOtpParsed = 7,
    AppleBcmBtStageManifestResolved = 8,
    AppleBcmBtStageFirmwareVerified = 9,
    AppleBcmBtStageInterruptConnected = 10,
    AppleBcmBtStageDartClientAcquired = 11,
    AppleBcmBtStageDartMappingPublished = 12,
    AppleBcmBtStageFirmwareBooted = 13,
    AppleBcmBtStageRtiState1 = 14,
    AppleBcmBtStageRtiState2 = 15,
    AppleBcmBtStageCoreRingsReady = 16,
    AppleBcmBtStageExtendedRingsReady = 17,
    AppleBcmBtStageCalibrationSent = 18,
    AppleBcmBtStagePtbSent = 19,
    AppleBcmBtStageBdAddrChecked = 20,
    AppleBcmBtStageTransportReady = 21,
    AppleBcmBtStageFailed = 0xffu,
};

/*
 * The AddDevice-phase breadcrumb, which is a DIFFERENT record from the one
 * below and deliberately so.
 *
 * MEASURED 2026-08-01: this devnode showed a yellow bang and
 * C:\NTASI\diag.cmd found NO StartTelemetry value anywhere -- not a failure
 * status, no record at all -- while AppleBcmWifi and AppleDart both published
 * theirs on the same boot. That is unreadable evidence, because the record
 * below is first written by AppleBcmBtPrepareHardwarePhysical, and THREE
 * different histories produce exactly the same absence:
 *
 *   1. the INF never bound and AppleBcmBluetooth.sys never loaded;
 *   2. it loaded, but PnP never handed it a devnode (EvtDeviceAdd never ran);
 *   3. EvtDeviceAdd ran and failed, so EvtDevicePrepareHardware never ran.
 *
 * Those three have completely different repairs, and the record below cannot
 * separate them: it needs a WDFDEVICE, and every call in EvtDeviceAdd that
 * can fail before WdfDeviceCreate returns happens before one exists.
 *
 * So the breadcrumb is two plain REG_DWORDs written through
 * WdfDriverOpenParametersRegistryKey, which needs only the WDFDRIVER and
 * therefore works from DriverEntry onwards. AppleBcmWifi added exactly this
 * on 2026-07-31 for the same reason (AppleBcmWifi.c, enum
 * apple_bcm_wifi_add_device_step) and Bluetooth was left without it; that
 * asymmetry is why tonight's boot is ambiguous for one radio and not the
 * other.
 *
 * Reading it back needs no decoder and no NTASI tooling -- stock reg.exe:
 *
 *   reg query HKLM\SYSTEM\CurrentControlSet\Services\AppleBcmBluetooth\Parameters
 *       AppleBcmBluetoothAddDeviceStep    (this enum)
 *       AppleBcmBluetoothAddDeviceStatus  (the NTSTATUS; 0 while in progress)
 *       AppleBcmBluetoothAddDeviceCount   (EvtDeviceAdd calls this load)
 *
 * ABSENT step  -> history 1: the image never ran. Look at the INF/devnode.
 * step == 1    -> history 2: loaded, but no devnode was offered. Look at PCI
 *                 enumeration of function 1, not at this driver.
 * step  > 1    -> history 3: the named call refused; Status says how.
 * Count == 0 with a present DriverEntry step is the same as history 2, and is
 * the one observation that distinguishes "the devnode is gone" from "the
 * devnode is here and we failed it".
 */
enum APPLE_BCM_BT_ADD_DEVICE_STEP {
    /* DriverEntry got past WdfDriverCreate: the image is loaded and bound. */
    AppleBcmBtAddStepDriverEntry = 1,
    AppleBcmBtAddStepEntered = 2,
    AppleBcmBtAddStepDeviceCreate = 3,
    AppleBcmBtAddStepInboundRings = 4,
    AppleBcmBtAddStepDefaultQueue = 5,
    AppleBcmBtAddStepPendingEventQueue = 6,
    AppleBcmBtAddStepPendingAclQueue = 7,
    AppleBcmBtAddStepEventLock = 8,
    AppleBcmBtAddStepRingLock = 9,
    AppleBcmBtAddStepInterruptLock = 10,
    AppleBcmBtAddStepComplete = 11,
};

/*
 * WHO PULLED THE FRAME OUT OF THE CONTROLLER'S COMPLETION RING.
 *
 * This is the field the 2026-08-02 session could not be diagnosed without.
 * Before 0.16.0.0 the completion rings had exactly two drain sites -- the MSI
 * DPC, and the 10 ms poll slice inside AppleBcmBtWaitRouted, which only runs
 * while a synchronous HCI command is outstanding. If MSI does not deliver on
 * this platform (an open question the record could not answer, because
 * InterruptCount was never persisted), then an UNSOLICITED event -- Connection
 * Complete, Inquiry Complete, IO Capability Request, Number Of Completed
 * Packets -- is not read out of the ring until the host happens to write the
 * next command. "Works, but takes seconds, and sometimes the caller gives up
 * first" is the exact shape that produces.
 *
 * Recording the source per drain, and per traced event, decides it: if the
 * events of a live session carry Dpc, MSI works and the latency is elsewhere.
 * If they carry CommandPoll, this was the bug.
 */
enum APPLE_BCM_BT_TELEMETRY_DRAIN_SOURCE {
    AppleBcmBtDrainSourceNone = 0,
    /* The message-signaled interrupt's DPC. The only interrupt-driven one. */
    AppleBcmBtDrainSourceDpc = 1,
    /* AppleBcmBtWaitRouted's poll slice: a command was outstanding. */
    AppleBcmBtDrainSourceCommandPoll = 2,
    /* IOCTL_BTHX_READ_HCI: the Bluetooth stack's own read pump, used as a
     * poll engine so a delivered event costs one read round trip and not one
     * host command. */
    AppleBcmBtDrainSourceReadIoctl = 3,
    /* The periodic poll timer: the only source that runs when the transport is
     * idle, and therefore the bound on how long an unsolicited event can sit
     * unread. */
    AppleBcmBtDrainSourceTimer = 4,
};

/* What the traced completion was, and what happened to it. */
enum APPLE_BCM_BT_TELEMETRY_FRAME_KIND {
    AppleBcmBtFrameKindNone = 0,
    AppleBcmBtFrameKindEvent = 1,
    AppleBcmBtFrameKindAcl = 2,
    /*
     * A completion that matched NEITHER accepted shape. Before 0.16.0.0 this
     * fell out of an if/else chain with no counter, no log and no record: the
     * frame simply ceased to exist. Every inbound ACL frame longer than 260
     * bytes took that path, because the length guard on the ACL branch was the
     * EVENT ring's 260-byte footer size rather than the ACL ring's 1028-byte
     * mapped payload size.
     */
    AppleBcmBtFrameKindMalformed = 3,
};

#define APPLE_BCM_BT_TRACE_FLAG_TRUNCATED   0x01u /* delivered < reported */
#define APPLE_BCM_BT_TRACE_FLAG_ABSORBED    0x02u /* internal command reply */
#define APPLE_BCM_BT_TRACE_FLAG_MISMATCH    0x04u /* reply opcode != pending */
#define APPLE_BCM_BT_TRACE_FLAG_FROM_POOL   0x08u /* read from the ACL pool */
#define APPLE_BCM_BT_TRACE_FLAG_DROPPED     0x10u /* never reached a queue */

#pragma pack(push, 1)
/*
 * One inbound completion, as it was drained. Sixteen bytes, pack(1).
 *
 * ReportedLength vs DeliveredLength is the field pair that names a truncation
 * outright instead of leaving it to be inferred. Any entry where they differ
 * is this driver handing the Bluetooth stack fewer bytes than the controller
 * produced, which is the class of defect that makes a caller fault on a
 * structure it believes is complete.
 *
 * PayloadSlot is the mapped-pool index an ACL frame was read from, or 0xffff
 * when the payload was in the completion footer. It exists because "which
 * buffer did we read" was, on 2026-08-02, the entire bug: inbound ACL was read
 * from the completion footer while the controller had DMA'd it into the
 * mapped pool, so every ACL frame delivered to Windows was stale ring memory.
 *
 * DeltaUs is the gap since the PREVIOUS traced frame, not an absolute time:
 * the record has no epoch an offline reader could anchor to, and the question
 * this ring answers is "were these delivered as a burst behind one poll, or
 * spread out as the controller produced them".
 */
typedef struct _APPLE_BCM_BT_TELEMETRY_EVENT_TRACE {
    /* HCI event code; for ACL, the first data byte. For a MALFORMED entry
     * (Kind 3) this is the completion's raw Flags byte since 0.20.0.0 --
     * bit 0 = payload-mapped, bit 1 = payload-in-footer -- because "which
     * shape did the unplaceable completion claim" was exactly the question
     * the 2026-08-03 record could not answer. */
    uint8_t EventCode;
    uint8_t Source;          /* APPLE_BCM_BT_TELEMETRY_DRAIN_SOURCE */
    uint8_t Kind;            /* APPLE_BCM_BT_TELEMETRY_FRAME_KIND */
    uint8_t Flags;           /* APPLE_BCM_BT_TRACE_FLAG_* */
    uint16_t Opcode;         /* biased +1, and only for 0x0e/0x0f; else 0 */
    uint16_t ReportedLength; /* what the completion entry said */
    uint16_t DeliveredLength;/* what this driver actually handed onward */
    uint16_t PayloadSlot;    /* mapped-pool index, or 0xffff for the footer */
    uint32_t DeltaUs;        /* since the previous traced frame, saturating */
} APPLE_BCM_BT_TELEMETRY_EVENT_TRACE;
#pragma pack(pop)

#define APPLE_BCM_BT_TRACE_DEPTH 8u

#pragma pack(push, 1)
typedef struct _APPLE_BCM_BT_TELEMETRY_RECORD {
    uint32_t Magic;
    uint16_t Version;
    uint16_t Size;
    uint32_t SequenceNumber;
    uint32_t TransportKind;
    uint32_t Stage;
    uint32_t LastStatus;
    uint8_t OtpValid;
    uint8_t BdAddrIsPlaceholder;
    uint8_t ManifestResolved;
    uint8_t FirmwareVerified;
    uint8_t DartClientAcquired;
    uint8_t RtiState;
    uint8_t ExtendedRingsReady;
    uint8_t TransportReady;
    char BluetoothStepping[8];
    char BluetoothVendor[8];
    uint64_t TimestampQpc;
    /* ---- end of the frozen 56-byte v1 prefix; v2 appends only ---- */
    /*
     * The NTSTATUS AppleBcmBtResolveFirmwareManifest actually returned, kept
     * separately from LastStatus because LastStatus is overwritten by every
     * later stage -- including the STATUS_DEVICE_NOT_READY that the firmware
     * gate writes on the way out, which is what made the live record
     * unreadable.
     */
    uint32_t ManifestStatus;
    uint8_t ManifestFailure;       /* APPLE_BCM_BT_TELEMETRY_MANIFEST_FAILURE */
    uint8_t ManifestFailureRole;   /* APPLE_BCM_BT_MANIFEST_ROLE */
    uint8_t ManifestRejectReason;  /* APPLE_BCM_BT_MANIFEST_REJECT_REASON */
    uint8_t Reserved0;
    /* ---- end of the frozen 64-byte v2 prefix; v3 appends only ---- */
    /*
     * The length, in UTF-16 code units, of "FirmwarePackagePath" exactly as
     * WdfRegistryQueryString/WdfStringGetUnicodeString reported it -- BEFORE
     * any trimming. Recorded because it is the one measurement that settles,
     * from the persisted record alone, whether KMDF includes the REG_SZ
     * terminator in the reported length: "\??\C:\NTASI\wireless" is 21 code
     * units, so a 22 here means the terminator was inside it and every
     * "<directory>\manifest.json" this driver ever built contained an embedded
     * NUL. A %wZ log line cannot answer that, because printing stops at the
     * NUL and the wrong path renders identically to the right one.
     */
    uint16_t ManifestDirectoryChars;
    uint8_t ManifestPathFlags;     /* APPLE_BCM_BT_PACKAGE_PATH_FLAG */
    uint8_t TerminalGate;          /* APPLE_BCM_BT_TELEMETRY_TERMINAL_GATE */
    /* ---- end of the frozen 68-byte v3 prefix; v4 appends only ---- */
    /*
     * THE DART BLOCK.
     *
     * MEASURED 2026-08-01 on a live J414s: this record read Stage=255 with
     * LastStatus=0xC0000010 (STATUS_INVALID_DEVICE_REQUEST) and
     * DartClientAcquired=0. That is EVERYTHING v3 could say, and it is not
     * enough to choose between three opposite repairs:
     *
     *   - the provider never saw the request, because AppleDart.sys has no
     *     dispatch route for IRP_MJ_INTERNAL_DEVICE_CONTROL (the defect
     *     AppleDart 0.7.0.0 fixed) -- fix by deploying the provider;
     *   - the provider saw it and rejected the control code -- fix an ABI
     *     mismatch;
     *   - the provider saw it and refused the operation, e.g. because a
     *     client already holds this RID on the shared SID-1 stream -- fix an
     *     ordering/sharing bug in these drivers.
     *
     * Answering that took a full offline audit of both sides, and it needed
     * the PROVIDER's telemetry, which does not exist if the provider never
     * started. These fields put the answer in the consumer's own record:
     * DartStep names the history, DartReplyReceived is the hard discriminator
     * (a provider that refuses ALWAYS answers), DartCoreStatus is the
     * provider's own reason code, and DartIoControlCode is the control code
     * THIS binary issued -- comparable byte-for-byte against the
     * client_expected_ioctl the provider records.
     */
    uint32_t DartIoControlCode;   /* IOCTL_NTASI_DART_CLIENT_REQUEST as built */
    uint32_t DartRequestedRid;    /* 0x101 for Bluetooth */
    uint32_t DartRequestedSid;    /* 1, shared with Wi-Fi */
    uint32_t DartOpenStatus;      /* NTSTATUS from AppleBcmDartClientOpen */
    uint32_t DartAcquireStatus;   /* NTSTATUS from AppleBcmDartClientAcquire */
    int32_t DartCoreStatus;       /* the provider's reply.core_status */
    uint32_t DartProviderFlags;   /* NTASI_DART_CLIENT_PROVIDER_FLAG_* */
    uint64_t DartPartitionBase;   /* usable IOVA window the provider granted */
    uint64_t DartPartitionLength;
    uint64_t DartMsiDoorbellIova;
    uint8_t DartStep;             /* APPLE_BCM_BT_TELEMETRY_DART_STEP */
    uint8_t DartReplyReceived;    /* a full-size reply came back at all */
    uint8_t ResetPath;            /* APPLE_BCM_BT_TELEMETRY_RESET_PATH */
    uint8_t Reserved1;            /* explicit; the record is #pragma pack(1) */
    /* ---- end of the frozen 124-byte v4 prefix; v5 appends only ---- */
    /*
     * THE TRANSPORT-DDI BLOCK.
     *
     * v4's last word on this device was "TransportReady = 1", and that was
     * true and useless: the controller was up, and Windows had no Bluetooth,
     * because the handshake between BthMini and this driver's HCI child PDO
     * failed one layer above everything the record described. The whole block
     * exists to make that handshake visible.
     *
     * The single most valuable field is TransportDdiMajorFunction. If the next
     * boot reports 1 (IRP_MJ_DEVICE_CONTROL) with GetVersion, SetVersion and
     * QueryCapabilities all in TransportDdiSeenMask, the 0xC0000010 is
     * explained and fixed. If it reports 0 with ChildPdoStep = 10, the child
     * was published and BthMini never spoke to it -- which is a bth.inf
     * matching or service question, not a DDI one, and is a different repair.
     */
    uint32_t TransportDdiRequestCount;  /* BTHX requests dispatched to us */
    uint32_t TransportDdiFirstStatus;   /* NTSTATUS returned to the first one */
    uint32_t TransportDdiLastStatus;    /* ..and to the most recent one */
    uint32_t TransportDdiRejectCount;   /* how many we failed */
    uint32_t TransportDdiWriteCount;    /* IOCTL_BTHX_WRITE_HCI accepted */
    uint32_t TransportDdiReadCount;     /* IOCTL_BTHX_READ_HCI accepted */
    uint32_t ChildPdoStatus;            /* NTSTATUS from the step below */
    uint16_t TransportDdiSeenMask;      /* bit (1 << request) per request */
    uint8_t TransportDdiFirstRequest;   /* _TELEMETRY_BTHX_REQUEST */
    uint8_t TransportDdiLastRequest;    /* _TELEMETRY_BTHX_REQUEST */
    uint8_t TransportDdiMajorFunction;  /* _TELEMETRY_DDI_MAJOR */
    uint8_t TransportDdiVersionOffered; /* what GET_VERSION returned */
    uint8_t TransportDdiVersionSet;     /* what SET_VERSION carried */
    uint8_t ChildPdoStep;               /* _TELEMETRY_CHILD_PDO_STEP */
    uint8_t ChildPdoPresent;            /* the PDO exists right now */
    uint8_t Reserved2[3];               /* explicit; the record is pack(1) */
    /* ---- end of the frozen 164-byte v5 prefix; v6 appends only ---- */
    /*
     * THE START-FAILURE BLOCK.
     *
     * MEASURED 2026-08-01 with v5 on live hardware: RequestCount 3, SeenMask
     * 0x0e (GET_VERSION | SET_VERSION | QUERY_CAPABILITIES), RejectCount 0,
     * MajorFunction 1, VersionOffered 1, VersionSet 1, ChildPdoStep 10,
     * ChildPdoPresent 1 -- and WriteCount 0, ReadCount 0, with the devnode at
     * CM_PROB_FAILED_START. The DDI handshake completed and then nothing
     * happened, and v5 cannot distinguish the three histories that produce
     * exactly that record:
     *
     *   1. BthMini never asked for anything more. The refusal is entirely
     *      above us -- a bthport start-time step that has nothing to do with
     *      this driver.
     *   2. BthMini asked for something this driver does not recognise, and the
     *      child PDO's forwarder completed it STATUS_INVALID_PARAMETER without
     *      recording a thing. v5 counts only the five codes it knows, so an
     *      unrecognised sixth is INVISIBLE -- it does not even raise
     *      RejectCount.
     *   3. Everything was answered and BthMini failed its start anyway, e.g.
     *      because a value we DECLARED is out of range.
     *
     * TransportDdiUnknownCount separates (2) from (1) and (3) -- and the raw
     * control codes name exactly what was asked for, which is the one piece of
     * information that would let the contract be extended rather than guessed
     * at. The Child*Count fields separate "our PDO started" from "it did not".
     * The Declared* fields make (3) falsifiable across two boots, because they
     * say what was published rather than what the source says today.
     */
    uint32_t TransportDdiUnknownCount;      /* control codes we did not know */
    uint32_t TransportDdiUnknownCodeFirst;  /* the raw IOCTL, verbatim */
    uint32_t TransportDdiUnknownCodeLast;
    uint32_t ChildD0EntryCount;
    uint32_t ChildD0ExitCount;
    uint32_t ChildPrepareHardwareCount;
    uint32_t ChildReleaseHardwareCount;
    uint32_t DeclaredMaxAclTransferInSize;  /* what QUERY_CAPABILITIES said */
    uint8_t DeclaredScoSupport;             /* BTHX_SCO_SUPPORT as published */
    uint8_t DeclaredMaxScoChannels;
    uint8_t ChildLifecycleMask;             /* APPLE_BCM_BT_CHILD_LIFECYCLE_* */
    uint8_t DeclaredFlags;                  /* APPLE_BCM_BT_DECLARED_* */
    /*
     * The child PDO failing to hand a BTHX request to the transport. This is
     * the ONLY failure the child itself can report, and it is invisible in
     * every other field: the parent never sees such a request, so it raises no
     * RequestCount, no RejectCount and no status. A nonzero count here with
     * WriteCount and ReadCount at zero means the requests were arriving and
     * this driver dropped them on the floor between its own two devices.
     */
    uint32_t ChildForwardFailureCount;
    uint32_t ChildForwardFailureStatus;
    /* ---- end of the frozen 208-byte v6 prefix; v7 appends only ---- */
    /*
     * WHICH IOCTL AND WHICH FIELD THE INBOX STACK REJECTED.
     *
     * v6 recorded what we DECLARED, which made the 2026-08-01
     * CM_PROB_FAILED_START / 0xC0000182 attributable in principle -- but only
     * by someone who already knew bthmini's acceptance rule. The rule is now
     * known exactly (bthmini.sys 10.0.26100.8972, Fdo::EvtDevicePrepareHardware
     * RVA 0xe0a0: MaxAclTransferInSize >= 259, ScoSupport == 2, MaxScoChannels
     * == 1, and the sole 0xC0000182 in the image is the failure arm of those
     * three compares), so this driver evaluates that rule ITSELF on every
     * IOCTL_BTHX_QUERY_CAPABILITIES, against the exact bytes it is about to
     * return, and records the verdict.
     *
     * That turns the next boot from a guess into a decision procedure:
     *
     *   CapsGateChecked 0  -> QUERY_CAPABILITIES never ran. The stop is
     *                         earlier than the capability exchange and none of
     *                         this block applies.
     *   CapsGateField 0    -> we published a set bthmini ACCEPTS. A remaining
     *                         0xC0000182 would then be impossible from bthmini
     *                         and the search moves to bthport, above it.
     *   CapsGateField 1..3 -> THIS field, named by
     *                         AppleBcmBtBthxCapsGateFieldName, is what
     *                         Fdo::EvtDevicePrepareHardware refused, and
     *                         CapsGateIoctl is the control code it refused it
     *                         on. No further inference is required.
     *
     * CapsGateIoctl is stored rather than implied so the record names the
     * control code verbatim, exactly as TransportDdiUnknownCodeFirst does --
     * the field that exists because "which IOCTL?" was, twice, the question a
     * previous record could not answer.
     */
    uint32_t TransportDdiCapsGateIoctl; /* 0x0041040b when the gate ran */
    uint8_t TransportDdiCapsGateField;  /* APPLE_BCM_BT_TELEMETRY_CAPS_GATE */
    uint8_t TransportDdiCapsGateMask;   /* every failing predicate, as bits */
    uint8_t TransportDdiCapsGateChecked; /* the gate was evaluated at all */
    uint8_t Reserved3;                  /* explicit; the record is pack(1) */
    /* ---- end of the frozen 216-byte v7 prefix; v8 appends only ---- */
    /*
     * WHAT MMIO ACCESS THIS DRIVER REFUSED, IF ANY.
     *
     * MEASURED 2026-08-01: a cold boot took a synchronous external abort --
     * ESR 0x92000010, DFSC 0x10, FAR 0x5c20f0408 -- with AppleBcmBluetooth the
     * only driver in StartPending. Everything this record could contribute to
     * attributing it was ONE BIT: TerminalGate == BarAccessRefused, or not.
     * That bit was not set, which was true and useless: "this driver refused
     * nothing" is equally consistent with "this driver issued the access that
     * aborted".
     *
     * (The abort was in fact the sibling Wi-Fi transport's -- BAR0+0x408 is
     * APPLE_BCM_WIFI_AI_IOCTL, the backplane AI wrapper register, read through
     * Wi-Fi's dynamic BAR0 window; this driver has no BAR0 32-bit reader at
     * all. Establishing that took a disassembly of both binaries. It should
     * have taken one field.)
     *
     * So the refusal is now described rather than merely counted: which
     * aperture, at what EFFECTIVE offset (vendor windows and the BAR2 variant
     * offset already folded in, i.e. the number that would have appeared in
     * FAR), for how many bytes, against what granted length, and WHY.
     *
     * FIRST refusal, not last. The first one describes the state the device
     * was actually in; everything after it is downstream. Count still rises,
     * so "one refusal" and "a storm of them" stay distinguishable.
     *
     * BarRefusedStatus is the NTSTATUS every refusal is turned into --
     * STATUS_DEVICE_NOT_READY, the same number the sibling transport uses --
     * so a problem status seen on the devnode can be matched to this block
     * without knowing which driver produced it.
     */
    uint32_t BarRefusedCount;
    uint32_t BarRefusedMappedLength; /* the granted aperture it was judged on */
    uint32_t BarRefusedOffset;       /* EFFECTIVE offset within that aperture */
    uint32_t BarRefusedLength;
    uint32_t BarRefusedStatus;       /* NTSTATUS returned instead of faulting */
    uint8_t BarRefusedBar;           /* APPLE_BCM_BT_TELEMETRY_BAR, biased +1 */
    uint8_t BarRefusedReason;        /* _TELEMETRY_BAR_REFUSAL */
    uint8_t Reserved4[2];            /* explicit; the record is pack(1) */
    /* ---- end of the frozen 240-byte v8 prefix; v9 appends only ---- */
    /*
     * WHICH HCI COMMAND WENT UNANSWERED.
     *
     * MEASURED 2026-08-01, with the radio live, enumerating and listing nearby
     * devices: the System log carried three of
     *
     *     Provider BthMini, Event ID 3:
     *     "A command sent to the adapter has timed out. The adapter did not
     *      respond."
     *
     * in twenty minutes, and the pairing UI closed itself each time. That event
     * names no opcode, so the identity of the hung command existed nowhere --
     * not in the log, not in the record, not on the wire once the stack had
     * torn down. "Some HCI command timed out" is not a fact anyone can act on.
     *
     * HOW TO READ THIS BLOCK.
     *
     *   Written == Completed, Timeouts 0        -> every command was answered.
     *                                              A remaining Event ID 3 is
     *                                              above this driver.
     *   Written  > Completed                    -> LastCommandOpcode is the
     *                                              command with no reply. That
     *                                              is the answer to "which
     *                                              one", by construction.
     *   EventDropCount > 0                      -> an inbound frame was
     *                                              destroyed by THIS driver
     *                                              for want of queue depth.
     *                                              After 0.13.0.0 this is the
     *                                              only frame-loss path left.
     *   NoReaderCount high, drops 0             -> the read pump is being
     *                                              stalled (the sequential
     *                                              queue blocks on writes) but
     *                                              nothing was lost.
     *
     * Opcodes are BIASED BY ONE, so 0 is "none seen" and never a real opcode.
     * Decode as (value - 1): OGF = opcode >> 10, OCF = opcode & 0x3ff.
     */
    uint32_t HciCommandsWritten;
    uint32_t HciCommandsCompleted;
    uint32_t HciCommandTimeouts;
    uint32_t HciEventDropCount;
    uint32_t HciAclDropCount;
    uint32_t HciNoReaderCount;
    uint16_t HciLastCommandOpcode;   /* biased +1 */
    uint16_t HciLastCompletedOpcode; /* biased +1 */
    uint16_t HciInboundQueueDepth;   /* usable slots, so a drop count is
                                      * interpretable without the source */
    uint8_t Reserved5[2];            /* explicit; the record is pack(1) */
    /* ---- end of the frozen 272-byte v9 prefix; v10 appends only ---- */
    /*
     * COLD OR WARM, AND WHAT REFUSED.
     *
     * MEASURED across three versions on this machine: 0.11.0.0 warm restart
     * -> 0xC000009E; 0.12.0.0 COLD BOOT -> stage 21, radio live, scan working;
     * 0.13.0.0 warm restart -> 0xC00000A3, stage 255, zero HCI commands, zero
     * BAR refusals. Every success a cold boot, every warm restart a failure --
     * and no field in the record said which shape had run, so the pattern had
     * to be reconstructed from the operator's memory of how each boot started.
     *
     * StartPath is that field. StartPathWindowMask is the evidence behind it:
     * one bit per vendor config window dword that already held the value this
     * driver writes (0x1f = all five = a previous instance programmed them).
     * Bootstage and RtiStatus are what BAR2 reported, or 0xffffffff when the
     * windows were not ours and reading them would not have been safe.
     *
     * StartPathQuiesced says whether the running controller's host window was
     * successfully revoked and RTI taken down BEFORE the reset. A warm path
     * with Quiesced 0 is the old, failing shape; with Quiesced 1 the reset was
     * issued into a device that was provably no longer a bus master.
     *
     * Precondition names the check that refused, because
     * STATUS_DEVICE_NOT_READY has fourteen producers here and every one of
     * them is in the reset/config-restore path.
     */
    uint8_t StartPath;         /* APPLE_BCM_BT_TELEMETRY_START_PATH */
    uint8_t StartPathPrecondition; /* APPLE_BCM_BT_TELEMETRY_PRECONDITION */
    uint8_t StartPathQuiesced;
    uint8_t Reserved6;         /* explicit; the record is pack(1) */
    uint32_t StartPathWindowMask;
    uint32_t StartPathBootstage;
    uint32_t StartPathRtiStatus;
    /* ---- end of the frozen 288-byte v10 prefix; v11 appends only ---- */
    /*
     * WHICH CALLBACK FAILED, AND WHETHER A RESET WAS EVEN AVAILABLE.
     *
     * The 2026-08-02 warm restart produced StartPath=2, Quiesced=1,
     * Precondition=0 and a devnode status of 0xC000009E. Every one of those was
     * accurate and together they still did not name the fault, because two
     * facts were missing:
     *
     *   - the failure had moved out of PrepareHardware and into the D0-entry
     *     power callback (which is the whole meaning of 0xC000009E, a status
     *     this driver never produces); and
     *   - AppleBcmBtResetFunction is DEFAULT-DENY on this part, so the reset
     *     the quiesce depends on had silently not happened. ResetPath said so,
     *     at offset 122, and nobody looked because nothing tied it to the
     *     warm path.
     *
     * FailPhase supplies the first. ResetAllowed supplies the second WITHOUT
     * requiring the reader to cross-reference ResetPath: a warm start with
     * ResetAllowed 0 is refused before anything is touched, and that is now
     * the whole story of a warm restart on a default-configured devnode.
     */
    uint8_t FailPhase;    /* APPLE_BCM_BT_TELEMETRY_FAIL_PHASE */
    uint8_t ResetAllowed; /* AllowFunctionLevelReset was set on this devnode */
    uint8_t Reserved7[2]; /* explicit; the record is pack(1) */
    /* ---- end of the frozen 292-byte v11 prefix; v12 appends only ---- */
    /*
     * THE RUNTIME BLOCK. Everything above it is written during start and then
     * never changes; everything below it changes while Bluetooth is IN USE.
     *
     * WHY IT EXISTS. On 2026-08-02 the operator read the record before and
     * after a pairing attempt and it was BYTE-IDENTICAL. That is by
     * construction: the record is persisted only when
     * AppleBcmBtTelemetryNoteTransportDdi says something new happened -- a
     * request kind seen for the first time, a first failure, a change of major
     * function -- and after BthMini's first IOCTL_BTHX_WRITE_HCI none of those
     * ever happens again. So the counters in the v9 block were a snapshot of
     * the instant BthMini wrote its first command, and a session that stalled
     * for eight seconds and then succeeded left no trace whatsoever.
     *
     * The 0.16.0.0 poll timer re-persists this block on a throttled schedule
     * (TelemetryPersistIntervalMs, default 1000 ms, and only when something
     * actually changed), so RuntimePersistCount > 1 means the record below
     * describes a LIVE session and not the end of start.
     *
     * HOW TO READ IT, IN ORDER.
     *
     *   1. InterruptCount == 0 && PolledFallbackUsed == 1
     *          MSI never delivered. Every event in this session was drained by
     *          a poll. Confirm with the Drain* counters: DrainFromDpc will be
     *          0 and the traffic will be in DrainFromTimer/DrainFromReadIoctl.
     *      InterruptCount > 0
     *          MSI works. The pre-0.16.0.0 latency theory is FALSIFIED and the
     *          stall is above this driver or in the queueing, not in the drain.
     *
     *   2. MaxEventDeliveryLatencyUs
     *          Longest gap between an inbound frame being enqueued off the ring
     *          and being handed to a reader. Large here => the READ pump is the
     *          bottleneck (see HciNoReaderCount), not the drain.
     *
     *   3. MaxCommandLatencyUs
     *          Longest doorbell-to-reply for a synchronous command. Approaching
     *          APPLE_BCM_BT_TIMEOUT_MS * 1000 means commands are nearly timing
     *          out; combined with HciPendingOpcode it names which.
     *
     *   4. HciPendingOpcode != 0
     *          A command was STILL OUTSTANDING when this record was written.
     *          Biased +1. This is the direct answer to "which command hung".
     *
     *   5. HciReplyMismatchCount > 0
     *          The controller answered with a Command Complete/Status whose
     *          opcode was not the one outstanding. Before 0.16.0.0 the first
     *          0x0e/0x0f seen while a command was pending was consumed as its
     *          reply WITHOUT CHECKING THE OPCODE, so a credit-grant NOP or an
     *          unrelated reply could satisfy -- and corrupt -- a command's
     *          completion. HciLastMismatchOpcode names the last such reply.
     *
     *   6. EventTrace
     *          The last eight inbound events with their drain source and the
     *          gap since the previous one. A run of events all carrying the
     *          same Source with near-zero DeltaUs is a BURST released by one
     *          poll -- i.e. they had been sitting in the ring. That is the
     *          signature the stall diagnosis turns on.
     */
    uint32_t InterruptCount;            /* MSI messages the ISR claimed */
    uint32_t SpuriousInterruptCount;
    uint32_t DrainFromDpc;
    uint32_t DrainFromCommandPoll;
    uint32_t DrainFromReadIoctl;
    uint32_t DrainFromTimer;
    uint32_t InboundEventsDelivered;    /* frames completed to a reader */
    uint32_t InboundAclDelivered;
    /*
     * HciCommandsWritten (offset 240) counts EVERY command this driver placed
     * on the ring, including its own firmware-download and bring-up commands,
     * so that it counts the same population HciCommandsCompleted does and the
     * documented rule "Written > Completed names the unanswered command" is
     * actually true.
     *
     * MEASURED 2026-08-02 on 0.14.0.0, and misread as a field transposition:
     * the record said Written=1, Completed=99. Neither number was wrong and
     * the arguments were in the right order -- Written counted only
     * IOCTL_BTHX_WRITE_HCI (BthMini's HCI_Reset, the one command it had issued
     * when the record was last persisted) while Completed counted all 99
     * replies to this driver's own firmware chunk uploads plus bring-up. Two
     * different populations in a comparison that presented them as one.
     *
     * This field is the host-originated subset, kept separately so the split
     * that caused the confusion stays visible instead of being erased.
     */
    uint32_t HciHostCommandsWritten;
    uint32_t HciReplyMismatchCount;
    uint32_t MaxEventDeliveryLatencyUs; /* enqueue -> completed to a reader */
    uint32_t MaxCommandLatencyUs;       /* doorbell -> routed reply */
    uint32_t RuntimePersistCount;       /* >1 means this block is live */
    /*
     * THE ACL RECEIVE BLOCK -- the 2026-08-02 root cause, made measurable.
     *
     * The BCM4388's ACL device-to-host transfer ring is a MAPPED-PAYLOAD ring:
     * ring creation lends the controller 128 buffers out of a separate pool
     * (AppleBcmBtCreateTransferRingById's D2hBuffersOnly arm, 1028 bytes each,
     * addressed by the entry index carried in the completion's message id) and
     * the controller DMAs each inbound ACL packet into the lent buffer. Its
     * FooterSize is 0: nothing is ever written into the completion entry
     * itself.
     *
     * The drain read it out of the completion footer anyway -- the same
     * expression the HCI EVENT ring correctly uses, because both rings report
     * into completion ring 2. So every inbound ACL frame handed to the Windows
     * Bluetooth stack was 260 bytes of stale completion-ring memory, and the
     * frame the controller actually delivered was never read at all.
     *
     * That is why an iPhone could be paired and a DualSense could not. Secure
     * Simple Pairing is carried entirely in HCI EVENTS -- IO Capability
     * Request/Response, User Confirmation Request, Link Key Notification --
     * which were always delivered correctly. Everything past the bond, and
     * everything a HID peripheral needs (L2CAP signalling, SDP, the HID
     * channels), rides on ACL, which was garbage.
     *
     * AclFromMappedPoolCount rising is the direct proof the mapped-pool read
     * path is running. Since 0.20.0.0 a ZERO here while InboundAclDelivered
     * rises is ALSO a valid state: the controller
     * delivers small inbound ACL frames in the COMPLETION FOOTER with the
     * PAYLOAD_MAPPED flag clear (hci_bcm4377.c:670-683, measured on this
     * machine 2026-08-03 -- eight footer-delivered frames destroyed as
     * malformed by a flags-blind drain), and AclPayloadSource says which
     * source the last delivered frame used.
     *
     * MalformedCompletionCount was structurally unrecordable before 0.16.0.0:
     * a completion that matched neither accepted shape fell out of an if/else
     * with no counter. Because the ACL branch was gated on the EVENT ring's
     * 260-byte footer size, EVERY inbound ACL frame above 260 bytes took that
     * silent path -- which is most of them once a real profile connects.
     */
    uint32_t AclFromMappedPoolCount;
    uint32_t MalformedCompletionCount;
    uint32_t TruncatedFrameCount;       /* delivered fewer bytes than reported */
    uint16_t HciLastMismatchOpcode;     /* biased +1 */
    uint16_t HciPendingOpcode;          /* biased +1; nonzero = outstanding */
    uint16_t PollIntervalMs;            /* 0 = the poll timer is disabled */
    uint16_t EventQueueHighWater;       /* deepest the event ring ever got */
    uint16_t AclQueueHighWater;
    uint16_t MaxAclFrameLength;         /* largest inbound ACL frame seen */
    uint16_t MalformedCompletionRing;   /* transfer ring of the FIRST one */
    uint16_t MalformedCompletionLength; /* and the length it reported */
    uint8_t PolledFallbackUsed;         /* a poll slice had to do the drain */
    uint8_t EventTraceCount;            /* entries ever written, saturating */
    uint8_t AclPayloadSource;           /* 1 mapped pool, 2 footer, 0 none */
    uint8_t Reserved8;                  /* explicit; the record is pack(1) */
    APPLE_BCM_BT_TELEMETRY_EVENT_TRACE EventTrace[APPLE_BCM_BT_TRACE_DEPTH];
    /* ---- end of the frozen 504-byte v12 prefix; v13 appends only ---- */
    /*
     * WHAT THE PERIODIC POLL ACTUALLY COST. Added because 0.16.0.0's poll
     * defaulted to 1 ms and guest-wide latency collapsed in the same window --
     * PowerShell round trips going from ~50 ms to 9 s -- and the record could
     * not say how often the timer had fired or what a tick had done. The
     * correlation was real and the mechanism was plausible and NEITHER was
     * measurable, which is the same shape of gap the rest of this record
     * exists to close.
     *
     * HOW TO READ IT.
     *
     *   PollTicks / (session seconds)  is the actual tick rate. Compare it
     *       against PollIntervalMs and PollIdleIntervalMs: if it is far higher
     *       than 1000/interval, the timer is firing on the clock tick rather
     *       than the requested period.
     *
     *   DrainSkippedIdle / PollTicks   should be very close to 1 on a quiet
     *       radio. Every one of those ticks returned on the lock-free
     *       pre-check without taking a spinlock, raising IRQL or writing the
     *       DART arena -- which is what makes an idle tick affordable at all.
     *       A ratio near 0 means the rings genuinely had work, and the poll is
     *       not the thing costing the guest anything.
     *
     *   PollTimerBackedOff             1 means an interrupt was observed and
     *       the timer demoted itself to PollIdleIntervalMs. Together with
     *       InterruptCount > 0 this says the periodic load is now ~2 wakeups
     *       per second and the poll cannot be the cause of any latency.
     *       0 with InterruptCount 0 means MSI never delivered and the fallback
     *       rate is the one in force for the whole session.
     */
    uint32_t PollTicks;
    uint32_t DrainSkippedIdle;
    uint16_t PollIdleIntervalMs;
    uint8_t PollTimerBackedOff;
    uint8_t Reserved9;              /* explicit; the record is pack(1) */
    /* ---- end of the frozen 516-byte v13 prefix; v14 appends only ---- */
    /*
     * WHERE AN INBOUND HCI EVENT CAME FROM, AND WHAT THE STACK WAS ACTUALLY
     * FED. Added because on 2026-08-05 the record could say that events were
     * delivered, that none were dropped, that no command timed out and that
     * nothing was malformed -- and STILL could not distinguish the histories
     * behind "the Add-a-device modal dies while ordinary pairing works".
     *
     * The four questions it could not answer, and the field that answers each:
     *
     *   "Did anything ever come up the SCO completion ring?" Ring 4's drain
     *       published its completion footer into BthPort's EVENT stream with
     *       no ring-id check, no payload-location check and no HCI event
     *       validation at all -- the only unvalidated injection path left in
     *       this driver, and one the record could not even see. ScoInboundFrames
     *       counts what ring 4 delivered; ScoInboundDropped counts what the
     *       0.21.0.0 validation now refuses. Both zero for a whole session
     *       retires ring 4 as a suspect on evidence rather than on argument.
     *
     *   "Did a ring-2 event ever arrive PAYLOAD_MAPPED?" The event branch read
     *       the completion footer unconditionally while the ACL branch beside
     *       it had been taught (0.20.0.0) that the hardware chooses per frame.
     *       AppleBcmBtHciD2H is lent no payload pool, so the flag SHOULD never
     *       be set on an event -- but "should" had never been observed.
     *       EventPayloadMappedCount is that observation.
     *
     *   "Did classic inquiry and LE scan produce anything?" The Add-a-device
     *       modal is the only surface that starts LE scanning and classic
     *       inquiry at the same time. ExtendedInquiryResults counts HCI event
     *       0x2f and LeMetaEvents counts 0x3e, both as DELIVERED to BthPort.
     *       A session where the modal was opened and both read 0 puts the
     *       fault upstream of this driver; either one rising says the inbound
     *       path carried exactly the traffic the modal depends on.
     *
     *   "What did the last event's completion actually look like?" The raw
     *       Flags byte and the completion ring id of the last event published,
     *       so the shape is read off the record instead of reconstructed from
     *       the reference driver -- the same gap the ACL malformed-trace entry
     *       closed for ACL on 2026-08-03.
     */
    uint32_t ScoInboundFrames;            /* ring 4 completions published as events */
    uint32_t ScoInboundDropped;      /* ring 4 completions refused */
    uint32_t EventPayloadMappedCount;  /* ring 2 events flagged PAYLOAD_MAPPED */
    uint32_t ExtendedInquiryResults;   /* HCI event 0x2f delivered */
    uint32_t LeMetaEvents;             /* HCI event 0x3e delivered */
    uint8_t EventLastCompletionFlags;  /* raw Flags of the last event published */
    uint8_t EventLastCompletionRing;   /* biased +1; 0 = no event published yet */
    uint8_t Reserved10[2];             /* explicit; the record is pack(1) */
    /*
     * HOW LONG A COMMAND *THE BLUETOOTH STACK ISSUED* ACTUALLY TOOK.
     *
     * THE GAP THIS CLOSES, AND IT COST A DIAGNOSIS CYCLE. MaxCommandLatencyUs
     * (offset 336) measures ONLY this driver's own synchronous bring-up
     * commands: it is raised solely under `Context->CommandPending`, and
     * CommandPending and CommandSentQpc are both written solely inside
     * AppleBcmBtSendHciCommand's `if (SuppressPublish)` block. Host commands
     * from IOCTL_BTHX_WRITE_HCI pass SuppressPublish = FALSE, so NOT ONE of
     * them has ever been timed. On 2026-08-05 that field read 329567 -- 329 ms
     * -- and was read as evidence that the Bluetooth stack was waiting a third
     * of a second for a command. It was not: it was the slowest firmware chunk
     * upload during download, before the radio was live, on a path drained by
     * the command's own poll slice rather than by the timer. The number was
     * accurate and described a different population, which is the same shape
     * of error the 0.16.0.0 "Written=1, Completed=99" report had.
     *
     * WHAT THE BLOCK ANSWERS. HostCommandLatencySamples/SumUs give the MEAN
     * and HostCommandLatencyBuckets gives the SHAPE, because a lone outlier
     * and a sustained delay demand opposite responses and a maximum cannot
     * tell them apart. The buckets are log2 milliseconds with the 32 ms poll
     * interval landing exactly on the 5/6 boundary, so the reading is direct:
     * weight confined to buckets 0-5 means replies arrive inside one poll
     * period and latency CANNOT be what a UI is giving up on; weight in 6-7
     * means they do not.
     *
     * HostCommandsUnmatched and HostCommandSlotExhausted keep the sample
     * population honest. A reply this driver could not pair with an
     * outstanding host command is counted rather than silently skipped, so
     * "the latency is fine" can never be an artefact of having measured only
     * the easy ones.
     */
    uint32_t HostCommandLatencySamples;
    uint32_t HostCommandLatencyMaxUs;
    uint64_t HostCommandLatencySumUs;   /* / Samples = the mean */
    uint32_t HostCommandLatencyBuckets[APPLE_BCM_BT_TELEMETRY_LATENCY_BUCKETS];
    uint32_t HostCommandsUnmatched;     /* replies with no outstanding command */
    uint32_t HostCommandSlotExhausted;  /* burst deeper than the tracking table */
    /*
     * THE RESERVED-PHY-BIT ERRATUM, MEASURED RATHER THAN ASSUMED.
     *
     * hci_bcm4377.c:2521 declares .broken_le_ext_adv_report_phy for BCM4388 and
     * :502-505 describes it: the chip stuffs private flags into the reserved
     * bits of Primary_PHY/Secondary_PHY in LE Extended Advertising Reports.
     * Linux discards them in its HCI core (hci_event.c:6524-6528) through a
     * quirk; Windows has no quirk mechanism, so 0.21.0.0 does it in the
     * transport.
     *
     * LeExtAdvReports counts every report walked, LeExtAdvPhyFixups those that
     * actually carried reserved bits. The pair settles three things at once:
     * whether LE extended scanning reached this driver at all (Reports > 0 --
     * only the Add-a-device modal starts it), whether the erratum is real on
     * this part (Fixups > 0), and whether it fires on every report or only
     * some (Fixups vs Reports).
     */
    uint32_t LeExtAdvReports;
    uint32_t LeExtAdvPhyFixups;
    /* ---- end of the frozen 604-byte v14 prefix; v15 appends only ---- */
    /*
     * THE TWO REMAINING UN-PORTED BCM4388 QUIRKS, MEASURED THE SAME WAY.
     *
     * The reference's BCM4388 entry sets THREE host-behavior quirks
     * (hci_bcm4377.c:2520-2522); 0.21.0.0 ported only the ext-adv-PHY fixup
     * above. Each pair below follows the LeExtAdvReports/Fixups companion
     * discipline: Replies counts every successful Command Complete for the
     * opcode that this driver walked on its way to BthPort, Stripped counts
     * the ones that actually carried the false claim -- so one capture
     * separates "the reply never reached the shim" from "the chip does not
     * claim it here" from "the claim was real and BthPort never saw it".
     *
     * LeFeaturesReplies/LeCodedPhyStripped: LE_Read_Local_Supported_Features
     * (0x2003), LE_Features byte 1 bit 0x08 -- the LE Coded PHY claim
     * HCI_QUIRK_BROKEN_LE_CODED exists for (hci_bcm4377.c:2395-2396;
     * hci.h:333-341 "erroneously claim to support it but it causes problems
     * with extended scanning"; upstream commit 41e9cdea9c4a measured "pairing
     * appears to be completely broken" with it enabled on this silicon
     * family). The Add-a-device modal is the only Windows surface that starts
     * LE EXTENDED scanning, so this is the strip aimed at the modal:
     * LeFeaturesReplies > 0 with the modal still dying means BthPort was
     * shown a Coded-free feature set and the fault is elsewhere;
     * LeFeaturesReplies == 0 after a radio restart means the stack never
     * re-read the features and a devnode restart is needed for the strip to
     * take effect.
     *
     * LocalCommandsReplies/MwsSupportStripped: Read_Local_Supported_Commands
     * (0x1002), octet 30 bit 0x08 -- the Get_MWS_Transport_Layer_
     * Configuration support claim HCI_QUIRK_BROKEN_MWS_TRANSPORT_CONFIG
     * suppresses (hci_bcm4377.c:2391-2392, hci_core.h:2080). Init-time
     * parity, not the modal's bug.
     */
    uint32_t LeFeaturesReplies;
    uint32_t LeCodedPhyStripped;
    uint32_t LocalCommandsReplies;
    uint32_t MwsSupportStripped;
    /*
     * EVENT-QUEUE OVERFLOWS RESOLVED BY EVICTING THE STALEST REFRESHABLE
     * FRAME instead of refusing the arriving one (v15 policy change; the
     * arriving frame under a scan flood is preferentially the Command
     * Complete the stack is timing). Every overflow still loses exactly one
     * frame and still raises HciEventDropCount; this says WHICH policy
     * resolved it. Overflows counted in HciEventDropCount but not here (and
     * not oversize/failed-delivery) were arriving frames refused because the
     * queue head was itself a protected Command Complete/Status.
     */
    uint32_t EventOldestEvicted;
    /* ---- end of the frozen 624-byte v15 prefix; v16 appends only ---- */
    /*
     * THE WARM-RESTART BLOCK (v16). Warm restarts have never once worked on
     * this machine (0.14.0.0: 0xC00000A3) and since 0.15.0.0 they are refused
     * outright, because a fresh bcm4377_boot requires bootstage==0 && RTI==0
     * (hci_bcm4377.c:1838-1848), the reference reaches that state only via a
     * probe-time function reset (:2316), and on this part that reset removes
     * BOTH radios from the bus until PERST (measured). 0.23.0.0 adds the two
     * halves that ARE function-scoped -- the reference's hci_close ring
     * teardown on the stop path, and a measured RTI-recovery attempt on the
     * start path -- and this block is their evidence.
     *
     * TeardownRingsAttempted/Destroyed/DestroyStatus: the orderly stop's
     * DESTROY_XFER_RING/DESTROY_COMPLETION_RING control messages
     * (hci_bcm4377.c:1377-1396). Attempted == Destroyed with status 0 is a
     * complete hci_close-equivalent teardown; DestroyStatus holds the first
     * failure and the sequence stops on a timeout rather than paying it up to
     * ten times against a dead controller.
     *
     * TeardownRtiStatus: BAR2 RTI_STATUS read back AFTER the teardown wrote
     * RTI_CONTROL = 0 and settled (0xffffffff = never read). THE decisive
     * bit for the whole warm-restart question: 0 here means the firmware
     * drops its transport to idle and the next start's warm-rti-idle path can
     * exist; 2 means RTI never leaves state 2 without a reset this part does
     * not survive, and the refusal is the permanent answer.
     *
     * WarmRecoveryAttempted/Outcome: whether THIS start took the
     * warm-rti-idle path and how far it got
     * (APPLE_BCM_BT_TELEMETRY_WARM_RECOVERY).
     *
     * ResetCapFlrAdvertised: PCIe DevCap bit 28 from the config snapshot
     * (0xff = not read). Records whether the FLR this part wedges on is even
     * ARCHITECTURALLY advertised -- if 0, the measured wedge was a write to a
     * reserved bit and Linux's pci_reset_function_locked() never used FLR
     * here at all (pcie_reset_flr probes the bit, pci.c:4402-4415).
     * ResetCapPmNoSoftReset: PM capability PMCSR NO_SOFT_RESET bit (0xff = no
     * PM capability found). 0 is the device's own declaration that a
     * D3hot->D0 cycle resets the function internally -- the next method in
     * Linux's reset order (pci_pm_reset, pci.c:4487-4497) and the flagged,
     * deliberately UNIMPLEMENTED candidate if RTI recovery measures dead.
     */
    uint8_t TeardownRingsAttempted;
    uint8_t TeardownRingsDestroyed;
    uint8_t WarmRecoveryAttempted;
    uint8_t WarmRecoveryOutcome;   /* APPLE_BCM_BT_TELEMETRY_WARM_RECOVERY */
    uint32_t TeardownDestroyStatus;
    uint32_t TeardownRtiStatus;
    uint8_t ResetCapFlrAdvertised;
    uint8_t ResetCapPmNoSoftReset;
    uint16_t ReservedV16;
    /* ---- end of the frozen 640-byte v16 prefix; v17 appends only ---- */
    /*
     * THE ADD-A-DEVICE CLICK, MADE VISIBLE IN ONE CAPTURE (v17).
     *
     * WHY. The 0.22.0.0 session ended in a stalemate the record itself
     * created: the modal still failed, the transport was flawless
     * (Written == Completed, zero everything), LeExtAdvReports stayed 0 --
     * and the click could not be resolved into "BthPort issued scan commands
     * that went wrong" versus "BthPort issued NOTHING and the modal died
     * above this driver", because the runtime block re-persists only when
     * dirty and on a throttle, so per-click deltas were unreadable
     * (PollTicks was frozen across captures). Every field below exists to
     * make the NEXT click a decision procedure.
     *
     * HOW TO READ IT, IN ORDER, ONE CAPTURE AFTER A CLICK:
     *
     *   1. HostOpcodeRingCounter vs the pre-click capture. Unchanged =>
     *      BthPort issued NOTHING for the click: the failure is upstream of
     *      this driver (SystemSettings / DeviceAssociationService / BthPort
     *      policy), proved rather than suspected.
     *   2. HostOpcodeRing, newest at (Counter-1) % 24: the exact command
     *      tail the click produced, in order, raw opcodes.
     *   3. LeExtScanParamCmds/LeExtScanEnableCmds vs the Legacy pair: which
     *      scan dialect Windows chose. The modal is the only extended-scan
     *      surface, quick-settings pairing is the proven-working legacy one.
     *   4. LeScanLastCompletionStatus (biased +1): did the chip ACCEPT the
     *      scan command? 1 (= spec status 0) says yes; 0x12 (= spec 0x11,
     *      Unsupported Feature) or 0x13 (= spec 0x12, Invalid Parameters)
     *      says the chip refused the exact command the record names in
     *      LeScanLastCompletedOpcode -- invisible before v17 because a
     *      refusal still counts as "completed".
     *   5. LeExtScanLastPhys: the Scanning_PHYs byte of the last 0x2041.
     *      0x01 = 1M only (the coherent post-strip request); 0x04 set = the
     *      host asked for Coded PHY DESPITE the 0.22.0.0 feature strip, which
     *      would prove BthPort derives scan PHYs from something other than
     *      LE_Read_Local_Supported_Features and reopen the capability audit.
     *
     * The ring and counters are captured at IOCTL_BTHX_WRITE_HCI receipt
     * (before transport acceptance), so a command the transport then refused
     * is still visible -- HciHostCommandsWritten counts only parseable
     * accepted-path commands and can lag the ring counter by the refusals.
     */
    uint32_t HostOpcodeRingCounter; /* total host commands ever; 0 = none */
    uint16_t HostOpcodeRing[APPLE_BCM_BT_TELEMETRY_OPCODE_RING_DEPTH];
    uint32_t LeExtScanParamCmds;    /* 0x2041 received from BthPort */
    uint32_t LeExtScanEnableCmds;   /* 0x2042 */
    uint32_t LeLegacyScanParamCmds; /* 0x200b */
    uint32_t LeLegacyScanEnableCmds;/* 0x200c */
    uint16_t LeScanLastCompletedOpcode; /* unbiased; 0 = no scan reply seen */
    uint8_t LeScanLastCompletionStatus; /* biased +1; 0 = no scan reply seen */
    uint8_t LeExtScanLastPhys;      /* Scanning_PHYs of last 0x2041; 0 = none */
    uint8_t LeScanLastEnable;       /* biased +1; last 0x2042/0x200c enable */
    /*
     * THE FAST-PERSIST DEBUG MODE, ECHOED SO A CAPTURE PROVES ITS OWN
     * FRESHNESS. PersistFastMode = 1 means TelemetryPersistIntervalMs was
     * EXPLICITLY set on the devnode and the poll timer now re-persists every
     * elapsed interval even when nothing is dirty -- so PollTicks and
     * RuntimePersistCount advance between any two captures and "the record
     * did not change" can never again be mistaken for "nothing happened".
     * With the default (absent) knob the dirty gate stands and this reads 0.
     */
    uint8_t PersistFastMode;
    uint16_t PersistIntervalMsEcho; /* interval in force, clamped to 0xffff */
    /*
     * THE LEGACY-SCAN-FORCE A/B LEVER (LeForceLegacyScan REG_DWORD, default
     * 0). When armed, AppleBcmBtMaskLeExtendedScanClaims presents the
     * controller as legacy-scan-only -- extended advertising/periodic
     * advertising cleared from the 0x2003 features reply, the two extended-
     * scan command bits cleared from 0x1002 octet 37 -- so BthPort falls back
     * to the scan dialect quick-settings pairing already proves works.
     * LeExtCapabilityStripped counts the replies actually edited; Mode echoes
     * the knob so a capture from an armed boot can never be read as default.
     */
    uint32_t LeExtCapabilityStripped;
    uint8_t LeForceLegacyScanMode;
    uint8_t ReservedV17[3];
} APPLE_BCM_BT_TELEMETRY_RECORD;
#pragma pack(pop)

void AppleBcmBtTelemetryInit(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                             uint32_t TransportKind);
void AppleBcmBtTelemetrySetStage(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                 uint32_t Stage, uint32_t Status,
                                 uint64_t TimestampQpc);
void AppleBcmBtTelemetrySetOtp(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                               const char *Stepping, const char *Vendor,
                               int Valid);
void AppleBcmBtTelemetrySetManifest(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    int Resolved, int FirmwareVerified);
/*
 * Records exactly one sub-cause. Role and RejectReason are zero when they do
 * not apply. Status is the NTSTATUS the manifest step returned, preserved
 * against the later stages that overwrite LastStatus.
 */
void AppleBcmBtTelemetrySetManifestFailure(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                           uint8_t Failure, uint8_t Role,
                                           uint8_t RejectReason,
                                           uint32_t Status);
/*
 * Records the shape of the raw "FirmwarePackagePath" value. Chars is the
 * length WDF reported, before trimming; Flags is a bitwise OR of
 * APPLE_BCM_BT_PACKAGE_PATH_FLAG describing what had to be trimmed and whether
 * what remained was an NT object-manager path.
 */
void AppleBcmBtTelemetrySetManifestPath(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                        uint16_t Chars, uint8_t Flags);
/*
 * Names the gate that ended bring-up. Four gates return
 * STATUS_DEVICE_NOT_READY with stage=AppleBcmBtStageFailed and are otherwise
 * identical in the record.
 */
void AppleBcmBtTelemetrySetTerminalGate(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                        uint8_t Gate);
/*
 * Names which of the three function-reset histories ran. Written by
 * AppleBcmBtResetFunction at every one of its returns, so "stage 5, status 0"
 * is no longer three states wearing one face.
 */
void AppleBcmBtTelemetrySetResetPath(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     uint8_t Path);
/*
 * Records the whole DART acquire attempt in one call, from the shared client
 * library's own end-state. Called on BOTH outcomes -- a successful acquire is
 * as worth recording as a failed one, because "which partition did the
 * provider actually grant" is the next question after "did it grant one".
 */
void AppleBcmBtTelemetrySetDartOutcome(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                       uint32_t IoControlCode, uint32_t Rid,
                                       uint32_t Sid, uint8_t Step,
                                       int ReplyReceived, int32_t CoreStatus,
                                       uint32_t ProviderFlags,
                                       uint32_t OpenStatus,
                                       uint32_t AcquireStatus);
/* The geometry the provider reported. All zero when nothing was granted. */
void AppleBcmBtTelemetrySetDartPartition(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                         uint64_t Base, uint64_t Length,
                                         uint64_t MsiDoorbellIova);
/*
 * Records one BTHX request as it is completed.
 *
 * MajorFunction is APPLE_BCM_BT_TELEMETRY_DDI_MAJOR for the IRP that carried
 * it (never Mixed -- Mixed is DERIVED here, the moment a second major function
 * shows up). Request is APPLE_BCM_BT_TELEMETRY_BTHX_REQUEST. Status is the
 * NTSTATUS this driver returned.
 *
 * RETURNS NONZERO when the record changed in a way worth persisting: a
 * request kind seen for the first time, the first failure, or a change of
 * major function. HCI traffic is unbounded and a registry write per packet
 * would be its own outage, so the caller persists only on a nonzero return.
 */
int AppleBcmBtTelemetryNoteTransportDdi(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                        uint8_t MajorFunction, uint8_t Request,
                                        uint32_t Status);
/* The DDI version this driver offered through IOCTL_BTHX_GET_VERSION and the
 * one BthMini selected with IOCTL_BTHX_SET_VERSION, kept apart: a stack that
 * sets a version we did not offer is a contract break worth seeing. */
void AppleBcmBtTelemetrySetDdiVersions(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                       uint8_t Offered, uint8_t Set);
/*
 * Names how far AppleBcmBtCreateChild got. Called at every one of its returns,
 * including the successful one, so "the transport is ready" and "Windows has
 * something to bind" stop being the same bit.
 */
void AppleBcmBtTelemetrySetChildPdo(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    uint8_t Step, uint32_t Status,
                                    int Present);
/*
 * Records a control code this driver does NOT recognise, arriving on the BTHX
 * queue. Returns nonzero when the record changed enough to be worth
 * persisting -- the first unknown code, or a code different from the last one
 * seen -- so an unbounded stream of the same rejected code cannot turn the
 * registry into a write loop.
 *
 * This is the field that separates "BthMini never asked for more" from
 * "BthMini asked for something we do not implement": the v5 record counted
 * only the five codes it knew, so an unrecognised sixth left no trace at all.
 */
int AppleBcmBtTelemetryNoteUnknownDdiCode(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                          uint32_t IoControlCode);
/*
 * Folds the child devnode's lifecycle counters into the record. Counters are
 * kept outside the record (as interlocked LONGs in the device context) because
 * they are bumped from callbacks that can run concurrently with the BTHX queue,
 * and the record itself is not lock-protected; this is the one place they are
 * copied in, on the persisting thread.
 */
void AppleBcmBtTelemetrySetChildLifecycle(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                          uint32_t PrepareHardware,
                                          uint32_t D0Entry, uint32_t D0Exit,
                                          uint32_t ReleaseHardware,
                                          uint8_t Mask);
/*
 * What IOCTL_BTHX_QUERY_CAPABILITIES actually published. Recorded because the
 * values are now operator-overridable, so "what does the source say" and "what
 * did this boot declare" are no longer the same question.
 */
void AppleBcmBtTelemetrySetDeclaredCapabilities(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t MaxAclTransferInSize,
    uint8_t ScoSupport, uint8_t MaxScoChannels, uint8_t Flags);
/*
 * The inbox stack's verdict on that publication, evaluated by this driver
 * against bthmini's own rule and stored with the control code it applies to.
 * Called from the IOCTL_BTHX_QUERY_CAPABILITIES handler itself, so a record
 * that has CapsGateChecked set is a record whose transport really did answer
 * that IOCTL on this boot.
 */
void AppleBcmBtTelemetrySetCapabilitiesGate(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t IoControlCode,
    uint8_t Field, uint8_t Mask);
/*
 * Records the FIRST refused MMIO access and raises the count. Bar is biased by
 * one (0 = none), matching the record. Later calls only raise Count, so the
 * described access stays the one that happened first.
 */
void AppleBcmBtTelemetrySetBarRefusal(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                      uint32_t Count, uint8_t BiasedBar,
                                      uint8_t Reason, uint32_t Offset,
                                      uint32_t Length, uint32_t MappedLength,
                                      uint32_t Status);
/*
 * The HCI command/inbound-delivery block. Opcodes arrive BIASED BY ONE (0 =
 * none seen), exactly as the device context holds them, so the bias is applied
 * once at the source rather than at each of the two call sites.
 */
void AppleBcmBtTelemetrySetHciCommandFlow(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t Written,
    uint32_t Completed, uint32_t Timeouts, uint32_t EventDrops,
    uint32_t AclDrops, uint32_t NoReader, uint16_t BiasedLastCommandOpcode,
    uint16_t BiasedLastCompletedOpcode, uint16_t QueueDepth);
/*
 * The v12 runtime block, folded in on the persisting thread exactly as the
 * v9 command-flow block is. Every argument is a snapshot of an interlocked
 * device-context counter, so this never reads live state itself.
 *
 * RuntimePersistCount is raised HERE rather than passed in, because "how many
 * times has this block been refreshed" is a property of the record and not of
 * the driver -- and a record whose count is 1 is a start snapshot no matter
 * what the rest of it says.
 */
void AppleBcmBtTelemetrySetRuntime(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t Interrupts,
    uint32_t SpuriousInterrupts, uint32_t DrainDpc, uint32_t DrainCommandPoll,
    uint32_t DrainReadIoctl, uint32_t DrainTimer, uint32_t EventsDelivered,
    uint32_t AclDelivered, uint32_t HostCommandsWritten,
    uint32_t ReplyMismatches, uint32_t MaxEventLatencyUs,
    uint32_t MaxCommandLatencyUs, uint16_t BiasedLastMismatchOpcode,
    uint16_t BiasedPendingOpcode, uint16_t PollIntervalMs,
    uint16_t EventHighWater, uint16_t AclHighWater, int PolledFallbackUsed);
/*
 * The ACL receive block. Kept separate from the runtime setter above because
 * it answers a different question -- "did the corrected mapped-pool read
 * happen, and did anything get silently discarded" -- and because a future
 * reader must be able to see at a glance which fields are the 2026-08-02
 * regression guard.
 */
void AppleBcmBtTelemetrySetAclReceive(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t FromMappedPool,
    uint32_t Malformed, uint32_t Truncated, uint16_t MaxAclFrameLength,
    uint16_t MalformedRing, uint16_t MalformedLength, uint8_t PayloadSource);
/*
 * Appends one drained inbound event to the rolling trace. Oldest is evicted;
 * the newest entry is always at index (EventTraceCount - 1) % DEPTH once
 * EventTraceCount has saturated, so an offline reader can order them without
 * a separate index field.
 *
 * DeltaUs saturates rather than wrapping: a gap longer than 71 minutes is
 * reported as 0xffffffff, which is still the right answer to "was this a
 * burst".
 */
void AppleBcmBtTelemetryNoteEvent(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                  const APPLE_BCM_BT_TELEMETRY_EVENT_TRACE
                                      *Entry);
const char *AppleBcmBtTelemetryFrameKindName(uint8_t Kind);
/*
 * Copies a caller-owned trace RING verbatim and sets EventTraceCount so that
 * the record's documented rule -- newest entry at (EventTraceCount - 1) %
 * DEPTH -- selects the same slot the driver last wrote.
 *
 * TotalCount is the driver's running total, which is unbounded; the record's
 * count is a uint8_t. The mapping preserves the modulus and keeps "saturated"
 * (> DEPTH) distinguishable from "this many entries exist" (<= DEPTH), which
 * is the whole of what an offline reader needs to order them.
 */
void AppleBcmBtTelemetrySetEventTrace(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record,
    const APPLE_BCM_BT_TELEMETRY_EVENT_TRACE *Ring, uint32_t TotalCount);
/*
 * What the periodic completion-ring poll cost this session. Ticks against
 * SkippedIdle is the whole answer to "is this timer expensive": a tick that
 * skipped took no lock, raised no IRQL and wrote no device memory.
 */
void AppleBcmBtTelemetrySetPollCost(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    uint32_t Ticks, uint32_t SkippedIdle,
                                    uint16_t IdleIntervalMs, int BackedOff);
/*
 * The v14 inbound-source block. LastRing is biased +1 by the CALLER's
 * convention -- 0 must mean "no event has been published yet", because
 * completion ring 0 is a real ring and would otherwise be indistinguishable
 * from an untouched field, which is the same mistake BarRefusedBar exists to
 * avoid.
 */
void AppleBcmBtTelemetrySetInboundSources(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t ScoInboundFrames,
    uint32_t ScoRefused, uint32_t PayloadMapped, uint32_t ExtendedInquiry,
    uint32_t LeMeta, uint8_t LastFlags, uint8_t LastRingBiased);
/*
 * The v14 host-command latency block. Buckets is an 8-entry array and is
 * copied verbatim; passing NULL leaves the histogram untouched so a caller
 * that has nothing to report cannot zero a populated one.
 */
void AppleBcmBtTelemetrySetHostCommandLatency(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t Samples, uint32_t MaxUs,
    uint64_t SumUs, const uint32_t *Buckets, uint32_t Unmatched,
    uint32_t SlotExhausted);
/* The v14 LE extended-advertising erratum counters. */
void AppleBcmBtTelemetrySetLeExtAdv(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    uint32_t Reports, uint32_t PhyFixups);
/*
 * The v15 block: the two capability-claim strips (broken_le_coded /
 * broken_mws_transport_config, each a seen/stripped companion pair) and the
 * event-queue overflow policy evidence.
 */
void AppleBcmBtTelemetrySetFeatureMasking(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                          uint32_t LeFeaturesReplies,
                                          uint32_t LeCodedStripped,
                                          uint32_t LocalCommandsReplies,
                                          uint32_t MwsStripped,
                                          uint32_t OldestEvicted);
/* Names for offline decoding; never returns NULL. */
const char *AppleBcmBtTelemetryDrainSourceName(uint8_t Source);
/*
 * The start-path block. Called once from the probe, and again with a nonzero
 * Precondition by whichever check refuses the start -- so a record always
 * carries the shape that ran alongside the reason it stopped.
 */
void AppleBcmBtTelemetrySetStartPath(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     uint8_t Path, uint8_t Precondition,
                                     uint32_t WindowMask, uint32_t Bootstage,
                                     uint32_t RtiStatus);
void AppleBcmBtTelemetrySetStartPathPrecondition(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint8_t Precondition);
void AppleBcmBtTelemetrySetStartPathQuiesced(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, int Quiesced);
/* Which callback the start died in, and whether a reset was permitted at all.
 * FailPhase is FIRST-write: the callback that failed first is the cause. */
void AppleBcmBtTelemetrySetFailPhase(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     uint8_t Phase);
void AppleBcmBtTelemetrySetResetAllowed(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                        int Allowed);
/*
 * The v16 warm-restart block. SetTeardownRings records the orderly stop's
 * ring-destroy outcome in one call; SetTeardownRtiStatus the RTI_STATUS
 * readback after RTI_CONTROL = 0. SetWarmRecovery marks the attempt AND its
 * furthest outcome (progress-ordered; each call overwrites). SetResetCaps
 * records the two capability facts (0xff = unread/absent) that decide what a
 * reference reset would even be on this part.
 */
void AppleBcmBtTelemetrySetTeardownRings(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                         uint8_t Attempted, uint8_t Destroyed,
                                         uint32_t Status);
void AppleBcmBtTelemetrySetTeardownRtiStatus(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, uint32_t RtiStatus);
void AppleBcmBtTelemetrySetWarmRecovery(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                        uint8_t Outcome);
void AppleBcmBtTelemetrySetResetCaps(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                     uint8_t FlrAdvertised,
                                     uint8_t PmNoSoftReset);
/*
 * The v17 click-visibility block.
 *
 * SetHostOpcodeRing copies the caller's ring verbatim (Ring must hold DEPTH
 * entries) and the monotonic counter; ordering follows the documented
 * (Counter - 1) % DEPTH rule, so the caller must pass the ring EXACTLY as its
 * own writer left it -- the same verbatim-copy discipline SetEventTrace uses.
 * SetLeScanCommands carries the four per-opcode counters and the last-seen
 * scan shape (last completed scan opcode + biased status, last 0x2041
 * Scanning_PHYs, biased last enable byte). SetPersistConfig echoes the
 * persist cadence actually in force and whether the explicit-knob fast mode
 * bypassed the dirty gate. SetLegacyScanForce echoes the A/B knob and how
 * many capability replies it edited.
 */
void AppleBcmBtTelemetrySetHostOpcodeRing(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                          const uint16_t *Ring,
                                          uint32_t Counter);
void AppleBcmBtTelemetrySetLeScanCommands(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                          uint32_t ExtParams,
                                          uint32_t ExtEnable,
                                          uint32_t LegacyParams,
                                          uint32_t LegacyEnable,
                                          uint16_t LastCompletedOpcode,
                                          uint8_t LastStatusBiased,
                                          uint8_t LastExtPhys,
                                          uint8_t LastEnableBiased);
void AppleBcmBtTelemetrySetPersistConfig(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                         int FastMode,
                                         uint32_t IntervalMs);
void AppleBcmBtTelemetrySetLegacyScanForce(
    APPLE_BCM_BT_TELEMETRY_RECORD *Record, int Armed, uint32_t Stripped);
const char *AppleBcmBtTelemetryWarmRecoveryName(uint8_t Outcome);
const char *AppleBcmBtTelemetryFailPhaseName(uint8_t Phase);
/* Names for offline decoding; never returns NULL. */
const char *AppleBcmBtTelemetryCapsGateFieldName(uint8_t Field);
const char *AppleBcmBtTelemetryStartPathName(uint8_t Path);
const char *AppleBcmBtTelemetryPreconditionName(uint8_t Precondition);
const char *AppleBcmBtTelemetryBarRefusalName(uint8_t Reason);
const char *AppleBcmBtTelemetryBthxRequestName(uint8_t Request);
const char *AppleBcmBtTelemetryDdiMajorName(uint8_t MajorFunction);
const char *AppleBcmBtTelemetryChildPdoStepName(uint8_t Step);
const char *AppleBcmBtTelemetryManifestFailureName(uint8_t Failure);
const char *AppleBcmBtTelemetryTerminalGateName(uint8_t Gate);
const char *AppleBcmBtTelemetryResetPathName(uint8_t Path);
const char *AppleBcmBtTelemetryDartStepName(uint8_t Step);
void AppleBcmBtTelemetrySetDartClient(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                      int Acquired);
void AppleBcmBtTelemetrySetRtiState(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                    uint8_t RtiState);
void AppleBcmBtTelemetrySetExtendedRings(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                         int Ready);
void AppleBcmBtTelemetrySetTransportReady(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                          int Ready);
void AppleBcmBtTelemetrySetBdAddr(APPLE_BCM_BT_TELEMETRY_RECORD *Record,
                                  int IsPlaceholder);
int AppleBcmBtTelemetryValidate(const APPLE_BCM_BT_TELEMETRY_RECORD *Record);

#endif
